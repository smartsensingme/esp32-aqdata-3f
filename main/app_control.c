#include "app_control.h"
#include "app_signal_stats.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include <math.h>
#include <stdatomic.h>

#if CONFIG_APP_RMS_LOG_ENABLE
static const char *TAG = "app_control";
#define LOG_COLOR_CYAN_BOLD "\033[1;36m"
#define LOG_COLOR_YELLOW "\033[0;33m"
#define LOG_COLOR_RED_BOLD "\033[1;31m"
#define LOG_COLOR_WHITE_BOLD "\033[1;37m"
#define LOG_COLOR_MAGENTA_BOLD "\033[1;35m"
#define LOG_COLOR_RESET "\033[0m"
#endif

DRAM_ATTR app_parallel_t pr_fase_r;

// Coeficientes em RAM interna; estado da fase R.
static DRAM_ATTR esp_pr_model_t pr_model;

/* Control task owns the index and writes samples. The RMS worker publishes
 * requests and only reads buffers after the release/acquire READY handoff. */
enum { CAPTURE_IDLE, CAPTURE_REQUESTED, CAPTURE_FILLING, CAPTURE_READY };
static _Atomic uint32_t capture_state;
static uint32_t capture_idx;
_Static_assert(__atomic_always_lock_free(sizeof(uint32_t), 0),
               "Capture handoff must use lock-free 32-bit atomics");
static uint16_t dac_history_r[RMS_BUFFER_SIZE];
static float adc_history_r[RMS_BUFFER_SIZE];
static bool signal_capture_valid;

void app_control_init(void) {
  app_control_init_with_limit(CONFIG_APP_CONTROL_LIMIT_MV / 1000.0f);
}

void app_control_init_with_limit(float limit) {
  ESP_ERROR_CHECK(isfinite(limit) && limit > 0.0f &&
                          limit <= CONTROL_OUTPUT_MAX_V
                      ? ESP_OK
                      : ESP_ERR_INVALID_ARG);
  // Banco de 5 controladores ressonantes (h=1,2,3,5,7) com avanço de fase,
  // discretizado por SOGI-Tustin prewarped a 14.4 kHz.
  const unsigned orders[] = {1, 2, 3, 5, 7};
  const float gains[] = {APP_CONTROL_KR60, APP_CONTROL_KR120, APP_CONTROL_KR180,
                         APP_CONTROL_KR300, APP_CONTROL_KR420};
  const float damping[] = {
      APP_CONTROL_PR_DAMPING_HZ, APP_CONTROL_PR_DAMPING_HZ,
      APP_CONTROL_PR_DAMPING_HZ, APP_CONTROL_PR_DAMPING_HZ,
      APP_CONTROL_PR_DAMPING_HZ};
  const float phase_lead_rad[] = {
      APP_CONTROL_PHI60_RAD, APP_CONTROL_PHI120_RAD, APP_CONTROL_PHI180_RAD,
      APP_CONTROL_PHI300_RAD, APP_CONTROL_PHI420_RAD};
  enum { RESONATOR_COUNT = sizeof(orders) / sizeof(orders[0]) };
  esp_pr_resonator_config_t branches[RESONATOR_COUNT];
  ESP_ERROR_CHECK(esp_pr_make_harmonics(branches, RESONATOR_COUNT, 60.0f,
                                        orders, gains, damping,
                                        phase_lead_rad));
  const esp_pr_config_t config = {
      .sample_rate_hz = 14400.0f,
      .kp = APP_CONTROL_KP,
      .output_min = -limit,
      .output_max = limit,
      .anti_windup_tracking_time_s =
          CONFIG_APP_PR_TRACKING_TIME_US / 1000000.0f,
      .tracking_mode = ESP_PR_TRACKING_EXTERNAL,
      .resonators = branches,
      .resonator_count = RESONATOR_COUNT,
  };
  ESP_ERROR_CHECK(esp_pr_prepare(&pr_model, &config));
  ESP_ERROR_CHECK(
      app_parallel_init(&pr_fase_r, &pr_model, APP_CONTROL_KI, limit));
}

float IRAM_ATTR app_control_process_phase(app_parallel_t *controller,
                                          float error) {
  float output = 0.0f;
  if (app_parallel_update(controller, error, &output) != ESP_OK) {
    // Falha numerica: recupera apenas esta fase e comanda 0 V bipolar.
    app_parallel_reset(controller);
    return 0.0f;
  }
  return output;
}

uint16_t IRAM_ATTR app_control_voltage_to_dac(float control_voltage) {
  if (!isfinite(control_voltage)) {
    control_voltage = 0.0f;
  }
  if (control_voltage > CONTROL_OUTPUT_MAX_V) {
    control_voltage = CONTROL_OUTPUT_MAX_V;
  } else if (control_voltage < CONTROL_OUTPUT_MIN_V) {
    control_voltage = CONTROL_OUTPUT_MIN_V;
  }

  const float normalized = (control_voltage - CONTROL_OUTPUT_MIN_V) /
                           (CONTROL_OUTPUT_MAX_V - CONTROL_OUTPUT_MIN_V);
  return (uint16_t)(normalized * (float)DAC_MAX_CODE + 0.5f);
}

bool app_control_request_capture(void) {
  uint32_t expected = CAPTURE_IDLE;
  return atomic_compare_exchange_strong_explicit(
      &capture_state, &expected, CAPTURE_REQUESTED, memory_order_release,
      memory_order_relaxed);
}

bool IRAM_ATTR app_control_store_telemetry(uint16_t r) {
  return app_control_store_sample(r, NULL);
}

bool IRAM_ATTR app_control_store_sample(uint16_t command_r,
                                        const float *adc_r) {
  uint32_t state = atomic_load_explicit(&capture_state, memory_order_acquire);
  if (state == CAPTURE_REQUESTED) {
    capture_idx = 0;
    signal_capture_valid = adc_r != NULL;
    atomic_store_explicit(&capture_state, CAPTURE_FILLING,
                          memory_order_relaxed);
  } else if (state != CAPTURE_FILLING) {
    return false;
  }

  dac_history_r[capture_idx] = command_r;
  if (adc_r != NULL) {
    adc_history_r[capture_idx] = *adc_r;
  } else {
    signal_capture_valid = false;
  }
  if (++capture_idx == RMS_BUFFER_SIZE) {
    atomic_store_explicit(&capture_state, CAPTURE_READY, memory_order_release);
    return true;
  }
  return false;
}

bool app_control_calc_rms_report(float *out_rms_r, bool detailed) {
  if (atomic_load_explicit(&capture_state, memory_order_acquire) !=
      CAPTURE_READY)
    return false;

  float sum_sq_r = 0.0f;

  for (int i = 0; i < RMS_BUFFER_SIZE; i++) {
    const float i_r = app_control_dac_to_primary_current(dac_history_r[i]);
    sum_sq_r += i_r * i_r;
  }

  float rms_r = sqrtf(sum_sq_r / RMS_BUFFER_SIZE);

#if CONFIG_APP_RMS_LOG_ENABLE
  if (detailed)
    ESP_LOGI(TAG,
             "Relatorio R: N=%u janela=100 ms; media=DC; RMS total inclui DC; "
             "desvio populacional=RMS AC",
             (unsigned)RMS_BUFFER_SIZE);
  app_signal_stats_t current = {0}, dac = {0};
  uint16_t code_min = DAC_MAX_CODE, code_max = 0;
  for (unsigned i = 0; i < RMS_BUFFER_SIZE; ++i) {
    const uint16_t code = dac_history_r[i];
    app_signal_stats_add(&current, app_control_dac_to_primary_current(code));
    app_signal_stats_add(&dac, (float)code * (DAC_REFERENCE_V / 4096.0f));
    if (code < code_min)
      code_min = code;
    if (code > code_max)
      code_max = code;
  }
  ESP_LOGI(TAG,
           LOG_COLOR_CYAN_BOLD
           "Compensacao estimada R: Icomp_mean=%+.6f Icomp_rms=%.6f A; "
           "Icomp_ac_rms=%.6f A" LOG_COLOR_RESET,
           current.mean, rms_r, app_signal_ac_rms(&current));
  if (detailed) {
    const bool dac_saturated = (code_min == 0 || code_max == DAC_MAX_CODE);
    ESP_LOGI(TAG,
             "%sDAC R (estimado): media=%.6f RMS=%.6f V; code_min=%u "
             "code_max=%u%s",
             dac_saturated ? LOG_COLOR_RED_BOLD : LOG_COLOR_YELLOW, dac.mean,
             app_signal_rms(&dac), (unsigned)code_min, (unsigned)code_max,
             LOG_COLOR_RESET);
    if (signal_capture_valid) {
      app_signal_stats_t raw = {0};
      float raw_min = INFINITY, raw_max = -INFINITY;
      for (unsigned i = 0; i < RMS_BUFFER_SIZE; ++i) {
        app_signal_stats_add(&raw, adc_history_r[i]);
        raw_min = fminf(raw_min, adc_history_r[i]);
        raw_max = fmaxf(raw_max, adc_history_r[i]);
      }
      ESP_LOGI(TAG,
               LOG_COLOR_WHITE_BOLD
               "ADC R: media=%.6f RMS=%.6f V; desvio_padrao=%.3f mV"
               LOG_COLOR_RESET,
               raw.mean, app_signal_rms(&raw),
               1000.0f * app_signal_ac_rms(&raw));
      ESP_LOGI(TAG, "R min/max: ADC=%.6f/%.6f V", raw_min, raw_max);
      const unsigned harmonic_hz[] = {60, 120, 180, 300, 420};
      for (unsigned h = 0; h < 5; ++h) {
        const float raw_h = app_signal_harmonic_rms(
            adc_history_r, RMS_BUFFER_SIZE, raw.mean, (float)harmonic_hz[h],
            14400.0f);
        if (harmonic_hz[h] == 60) {
          ESP_LOGI(TAG,
                   LOG_COLOR_MAGENTA_BOLD "Harm R %uHz: ADC_rms=%.6f mV"
                   LOG_COLOR_RESET,
                   harmonic_hz[h], 1000.0f * raw_h);
        } else {
          ESP_LOGI(TAG, "Harm R %uHz: ADC_rms=%.6f mV", harmonic_hz[h],
                   1000.0f * raw_h);
        }
      }
    }
  }
#else
  (void)detailed;
#endif

  if (out_rms_r)
    *out_rms_r = rms_r;

  /* The next request cannot be accepted until the consumer is finished. */
  atomic_store_explicit(&capture_state, CAPTURE_IDLE, memory_order_release);
  return true;
}

/* Compatibility entry point for numerical consumers; periodic reporting uses
 * the explicit detail flag so log cadence does not depend on call count. */
bool app_control_calc_rms(float *r) {
  return app_control_calc_rms_report(r, false);
}
