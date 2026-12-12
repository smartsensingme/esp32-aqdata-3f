#include "app_identify.h"

#include <math.h>
#include <string.h>

#define APP_IDENTIFY_MAX_STATS 64U
#define APP_IDENTIFY_MAX_BINS 512U
#define APP_IDENTIFY_T63_TARGET 0.63212056f
#define APP_IDENTIFY_OUTLIER_MIN (-0.35f)
#define APP_IDENTIFY_OUTLIER_MAX 1.35f
#define APP_IDENTIFY_NLLS_HUBER_DELTA 0.15f

bool app_identify_compute_stats(const float *values, size_t count,
                                app_identify_stats_t *out) {
  if (values == NULL || out == NULL || count == 0) {
    return false;
  }

  float sorted[APP_IDENTIFY_MAX_STATS];
  size_t n = 0;
  double sum = 0.0;

  for (size_t i = 0; i < count && n < APP_IDENTIFY_MAX_STATS; ++i) {
    if (!isfinite(values[i])) {
      continue;
    }
    const float v = values[i];
    size_t j = n;
    while (j > 0 && sorted[j - 1] > v) {
      sorted[j] = sorted[j - 1];
      --j;
    }
    sorted[j] = v;
    sum += (double)v;
    ++n;
  }

  if (n == 0) {
    return false;
  }

  out->count = n;
  out->mean = (float)(sum / (double)n);
  out->min = sorted[0];
  out->max = sorted[n - 1];
  if ((n & 1U) != 0U) {
    out->median = sorted[n / 2U];
  } else {
    out->median = 0.5f * (sorted[n / 2U - 1U] + sorted[n / 2U]);
  }
  return true;
}

float app_identify_dac_step_volts(uint32_t step_codes, float vref_v) {
  return vref_v * ((float)step_codes / 4096.0f);
}

bool app_identify_compute_k_total(float delta_v_adc, float delta_v_dac,
                                  float *out_k_total) {
  if (out_k_total == NULL || !isfinite(delta_v_adc) || !isfinite(delta_v_dac) ||
      delta_v_dac <= 0.0f) {
    return false;
  }
  *out_k_total = fabsf(delta_v_adc / delta_v_dac);
  return isfinite(*out_k_total);
}

bool app_identify_adc_conv_time_us(uint32_t source_freq_hz, uint32_t div_num,
                                   uint32_t div_a, uint32_t div_b,
                                   uint32_t sar_clk_div, float *out_t_adc_us) {
  if (out_t_adc_us == NULL || source_freq_hz == 0 || div_b == 0 ||
      sar_clk_div == 0) {
    return false;
  }
  const double clkm_div =
      (double)div_num + ((double)div_a / (double)div_b) + 1.0;
  if (clkm_div <= 0.0) {
    return false;
  }
  const double digadc_clk_hz = (double)source_freq_hz / clkm_div;
  const double sar_clk_hz = digadc_clk_hz / (double)sar_clk_div;
  if (sar_clk_hz <= 0.0) {
    return false;
  }
  // ESP32-S3 TRM Section 39.3.7.1: 25 DIGADC_SARCLK cycles per conversion.
  *out_t_adc_us = (float)((25.0 / sar_clk_hz) * 1.0e6);
  return isfinite(*out_t_adc_us);
}

bool app_identify_analyze_step_response(const float *y_bins,
                                        const uint16_t *bin_counts,
                                        size_t num_bins, float bin_dt_us,
                                        float tau_in_nom_us,
                                        app_identify_step_fit_t *out) {
  if (y_bins == NULL || bin_counts == NULL || out == NULL || num_bins < 4 ||
      num_bins > APP_IDENTIFY_MAX_BINS || !isfinite(bin_dt_us) ||
      bin_dt_us <= 0.0f || !isfinite(tau_in_nom_us)) {
    return false;
  }

  memset(out, 0, sizeof(*out));

  float y[APP_IDENTIFY_MAX_BINS];
  size_t valid_bins = 0;
  for (size_t i = 0; i < num_bins; ++i) {
    if (bin_counts[i] > 0 && isfinite(y_bins[i])) {
      y[i] = y_bins[i];
      ++valid_bins;
    } else {
      y[i] = NAN;
    }
  }
  if (valid_bins < 4) {
    return false;
  }

  // Linearly interpolate any empty bins using (t=0, y=0) as left anchor.
  for (size_t i = 0; i < num_bins; ++i) {
    if (isfinite(y[i])) {
      continue;
    }
    const float t_i = ((float)i + 0.5f) * bin_dt_us;
    float t_left = 0.0f;
    float y_left = 0.0f;
    for (size_t l = i; l > 0; --l) {
      if (isfinite(y[l - 1])) {
        t_left = ((float)(l - 1) + 0.5f) * bin_dt_us;
        y_left = y[l - 1];
        break;
      }
    }
    bool found_right = false;
    float t_right = 0.0f;
    float y_right = 0.0f;
    for (size_t r = i + 1; r < num_bins; ++r) {
      if (isfinite(y[r])) {
        t_right = ((float)r + 0.5f) * bin_dt_us;
        y_right = y[r];
        found_right = true;
        break;
      }
    }
    if (found_right && t_right > t_left) {
      const float alpha = (t_i - t_left) / (t_right - t_left);
      y[i] = y_left + alpha * (y_right - y_left);
    } else {
      y[i] = y_left;
    }
  }

  // 1. Extract t_63.2% by linear interpolation at the first crossing.
  bool found_t63 = false;
  float prev_t = 0.0f;
  float prev_y = 0.0f;
  for (size_t i = 0; i < num_bins; ++i) {
    const float t = ((float)i + 0.5f) * bin_dt_us;
    if (y[i] >= APP_IDENTIFY_T63_TARGET) {
      const float dy = y[i] - prev_y;
      if (dy > 1e-6f) {
        const float frac = (APP_IDENTIFY_T63_TARGET - prev_y) / dy;
        out->t63_us = prev_t + frac * (t - prev_t);
      } else {
        out->t63_us = t;
      }
      found_t63 = true;
      break;
    }
    prev_t = t;
    prev_y = y[i];
  }
  if (!found_t63) {
    return false;
  }

  out->tau2_fast_us = out->t63_us - tau_in_nom_us;

  // 2. Method of Moments (cap01_modelagem.tex Eqs. 432-440):
  //    I1 = integral(1 - y(t)) dt = tau_in + tau_2
  //    I2 = integral(t * (1 - y(t))) dt = tau_in^2 + tau_in*tau_2 + tau_2^2
  //    tau_in, tau_2 = (I1 +/- sqrt(4*I2 - 3*I1^2)) / 2
  double i1 = 0.0;
  double i2 = 0.0;
  double pt = 0.0;
  double pc = 1.0;
  double ptc = 0.0;
  for (size_t i = 0; i < num_bins; ++i) {
    const double t = ((double)i + 0.5) * (double)bin_dt_us;
    const double c = 1.0 - (double)y[i];
    const double tc = t * c;
    const double dt = t - pt;
    i1 += 0.5 * (pc + c) * dt;
    i2 += 0.5 * (ptc + tc) * dt;
    pt = t;
    pc = c;
    ptc = tc;
  }

  out->i1_us = (float)i1;
  out->i2_us2 = (float)i2;
  if (i1 <= 0.0) {
    return false;
  }

  const double disc = 4.0 * i2 - 3.0 * i1 * i1;
  if (disc >= 0.0) {
    const double root = sqrt(disc);
    out->tau_in_us = (float)(0.5 * (i1 + root));
    out->tau2_us = (float)(0.5 * (i1 - root));
    out->moments_clamped = false;
  } else {
    out->tau_in_us = (float)(0.5 * i1);
    out->tau2_us = (float)(0.5 * i1);
    out->moments_clamped = true;
  }

  if (out->tau2_us < 0.0f) {
    out->tau2_us = 0.0f;
    out->moments_clamped = true;
  }

  out->valid = true;
  return true;
}

static inline float second_order_step_model(float t_us, float tau_in_us,
                                            float tau2_us) {
  const float diff = tau_in_us - tau2_us;
  if (fabsf(diff) <= 1e-3f) {
    const float tau = 0.5f * (tau_in_us + tau2_us);
    const float x = t_us / tau;
    return 1.0f - (1.0f + x) * expf(-x);
  }
  return 1.0f - (tau_in_us * expf(-t_us / tau_in_us) -
                 tau2_us * expf(-t_us / tau2_us)) /
                    diff;
}

static float nlls_huber_cost(const float *t_pts, const float *y_pts, size_t n,
                             float tau_in_us, float tau2_us) {
  double cost = 0.0;
  const float delta = APP_IDENTIFY_NLLS_HUBER_DELTA;
  for (size_t i = 0; i < n; ++i) {
    const float r =
        y_pts[i] - second_order_step_model(t_pts[i], tau_in_us, tau2_us);
    const float ar = fabsf(r);
    if (ar <= delta) {
      cost += 0.5 * (double)r * (double)r;
    } else {
      cost += (double)delta * ((double)ar - 0.5 * (double)delta);
    }
  }
  return (float)cost;
}

bool app_identify_fit_nlls(const float *y_bins, const uint16_t *bin_counts,
                           size_t num_bins, float bin_dt_us, float tau_in_us,
                           app_identify_nlls_fit_t *out) {
  if (y_bins == NULL || bin_counts == NULL || out == NULL || num_bins < 4 ||
      num_bins > APP_IDENTIFY_MAX_BINS || !isfinite(bin_dt_us) ||
      bin_dt_us <= 0.0f || !isfinite(tau_in_us) || tau_in_us <= 0.0f) {
    return false;
  }

  memset(out, 0, sizeof(*out));

  float t_pts[APP_IDENTIFY_MAX_BINS];
  float y_pts[APP_IDENTIFY_MAX_BINS];
  size_t n = 0;

  for (size_t i = 0; i < num_bins; ++i) {
    if (bin_counts[i] > 0 && isfinite(y_bins[i]) &&
        y_bins[i] >= APP_IDENTIFY_OUTLIER_MIN &&
        y_bins[i] <= APP_IDENTIFY_OUTLIER_MAX) {
      t_pts[n] = ((float)i + 0.5f) * bin_dt_us;
      y_pts[n] = y_bins[i];
      ++n;
    }
  }
  if (n < 4) {
    return false;
  }

  const float tau2_min = 0.1f;
  const float tau2_max = fmaxf(160.0f, 0.75f * (float)num_bins * bin_dt_us);

  // 1D coarse grid search over tau_2 > 0 with tau_in fixed.
  static const float kGrid[] = {
      0.1f,  0.5f,  1.0f,  2.0f,  3.5f,  5.0f,  7.0f,  9.0f,  11.0f, 13.5f,
      16.0f, 18.5f, 21.0f, 24.0f, 28.0f, 33.0f, 40.0f, 50.0f, 65.0f, 85.0f,
      110.0f, 140.0f};
  const size_t grid_n = sizeof(kGrid) / sizeof(kGrid[0]);

  float best_t2 = 17.0f;
  float best_cost = INFINITY;

  for (size_t i = 0; i < grid_n; ++i) {
    const float t2 = kGrid[i];
    if (t2 > tau2_max) {
      continue;
    }
    const float c = nlls_huber_cost(t_pts, y_pts, n, tau_in_us, t2);
    if (c < best_cost) {
      best_cost = c;
      best_t2 = t2;
    }
  }

  // 1D multi-scale refinement down to ~0.015 us resolution.
  float step = 4.0f;
  for (unsigned scale = 0; scale < 9U; ++scale) {
    for (unsigned iter = 0; iter < 8U; ++iter) {
      bool improved = false;
      const float cur_t2 = best_t2;
      for (int d = -1; d <= 1; d += 2) {
        const float cand_t2 = cur_t2 + (float)d * step;
        if (cand_t2 < tau2_min || cand_t2 > tau2_max) {
          continue;
        }
        const float c = nlls_huber_cost(t_pts, y_pts, n, tau_in_us, cand_t2);
        if (c < best_cost) {
          best_cost = c;
          best_t2 = cand_t2;
          improved = true;
        }
      }
      if (!improved) {
        break;
      }
    }
    step *= 0.5f;
  }

  double sq_err = 0.0;
  for (size_t i = 0; i < n; ++i) {
    const float r =
        y_pts[i] - second_order_step_model(t_pts[i], tau_in_us, best_t2);
    sq_err += (double)r * (double)r;
  }

  out->tau_in_us = tau_in_us;
  out->tau2_us = best_t2;
  out->rmse = (float)sqrt(sq_err / (double)n);
  out->bins_used = n;
  out->valid = isfinite(best_t2) && isfinite(out->rmse);
  return out->valid;
}

#ifndef APP_IDENTIFY_HOST_TEST

#include "app_control.h"
#include "app_diagnostics.h"
#include "esp_clk_tree.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/esp_clk.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/gpio_ll.h"
#include "soc/apb_saradc_struct.h"
#include "soc/clk_tree_defs.h"
#include "soc/gpio_struct.h"
#include <stdatomic.h>

static const char *TAG = "identify";

#define ID_ISR_RING_SIZE 32U
#define ID_ISR_RING_MASK (ID_ISR_RING_SIZE - 1U)
#define ID_ETS_CAPTURE_FRAMES 8U
#define ID_ETS_TAIL_FRAMES 10U

_Static_assert((ID_ISR_RING_SIZE & ID_ISR_RING_MASK) == 0,
               "ISR ring size must be a power of two");

static DRAM_ATTR uint32_t s_isr_cycles[ID_ISR_RING_SIZE];
static DRAM_ATTR _Atomic uint32_t s_isr_write = 0;
static uint32_t s_isr_read = 0;
static DRAM_ATTR volatile bool s_pool_overflow = false;
static DRAM_ATTR volatile bool s_pulse_td_gpio = false;
static DRAM_ATTR gpio_num_t s_td_gpio = GPIO_NUM_NC;

void IRAM_ATTR app_identify_isr_on_conv_done(void) {
  const uint32_t now = esp_cpu_get_cycle_count();
  if (s_pulse_td_gpio && s_td_gpio >= 0) {
    gpio_ll_set_level(&GPIO, s_td_gpio, 1);
  }
  const uint32_t w = atomic_load_explicit(&s_isr_write, memory_order_relaxed);
  s_isr_cycles[w & ID_ISR_RING_MASK] = now;
  atomic_store_explicit(&s_isr_write, w + 1U, memory_order_release);
}

void IRAM_ATTR app_identify_isr_on_pool_overflow(void) {
  s_pool_overflow = true;
}

typedef struct {
  gpio_num_t gpio;
  bool armed;
  int last_level;
  TickType_t changed_tick;
} exit_button_t;

static void exit_button_init(exit_button_t *btn, gpio_num_t gpio) {
  btn->gpio = gpio;
  btn->last_level = (gpio >= 0) ? gpio_get_level(gpio) : 1;
  btn->armed = (btn->last_level == 1);
  btn->changed_tick = xTaskGetTickCount();
}

/* Requires observing a released level (HIGH) for >= 50 ms before arming, then
 * a pressed level (LOW) stable for >= 100 ms to request exit. */
static bool exit_button_poll(exit_button_t *btn) {
  if (btn->gpio < 0) {
    return false;
  }
  const TickType_t now = xTaskGetTickCount();
  const int level = gpio_get_level(btn->gpio);
  if (level != btn->last_level) {
    btn->last_level = level;
    btn->changed_tick = now;
    return false;
  }
  const TickType_t held = (TickType_t)(now - btn->changed_tick);
  if (!btn->armed) {
    if (level == 1 && held >= pdMS_TO_TICKS(50)) {
      btn->armed = true;
    }
    return false;
  }
  return (level == 0 && held >= pdMS_TO_TICKS(100));
}

static bool id_read_hardware_t_adc_us(float *out_t_adc_us) {
  const uint32_t clk_sel = APB_SARADC.apb_adc_clkm_conf.clk_sel;
  soc_module_clk_t src;
  if (clk_sel == 1) {
    src = SOC_MOD_CLK_PLL_D2;
  } else if (clk_sel == 2) {
    src = SOC_MOD_CLK_APB;
  } else {
    return false;
  }

  uint32_t src_hz = 0;
  if (esp_clk_tree_src_get_freq_hz(src, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
                                   &src_hz) != ESP_OK) {
    return false;
  }

  const uint32_t div_num = APB_SARADC.apb_adc_clkm_conf.clkm_div_num;
  const uint32_t div_a = APB_SARADC.apb_adc_clkm_conf.clkm_div_a;
  const uint32_t div_b = APB_SARADC.apb_adc_clkm_conf.clkm_div_b;
  const uint32_t sar_div = APB_SARADC.ctrl.sar_clk_div;
  return app_identify_adc_conv_time_us(src_hz, div_num, div_a, div_b,
                                       sar_div > 0 ? sar_div : 1U,
                                       out_t_adc_us);
}

static esp_err_t id_read_one_frame(adc_continuous_handle_t adc,
                                   uint32_t expected_ch, const float *lut,
                                   float *out_v, uint32_t *out_isr_cycles,
                                   uint32_t *out_pending,
                                   uint32_t *io_rail_hits) {
  const uint32_t pending = ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(100));
  if (pending == 0 || s_pool_overflow) {
    return ESP_ERR_TIMEOUT;
  }

  uint8_t buf[SOC_ADC_DIGI_RESULT_BYTES];
  uint32_t collected = 0;
  while (collected < sizeof(buf)) {
    uint32_t got = 0;
    esp_err_t err = adc_continuous_read(adc, buf + collected,
                                        sizeof(buf) - collected, &got, 0);
    if (err != ESP_OK || got == 0 || got > sizeof(buf) - collected) {
      return ESP_ERR_INVALID_RESPONSE;
    }
    collected += got;
  }

  const uint32_t c_isr = s_isr_cycles[s_isr_read & ID_ISR_RING_MASK];
  s_isr_read++;

  const adc_digi_output_data_t *p = (const adc_digi_output_data_t *)buf;
  if (p->type2.channel != expected_ch) {
    return ESP_ERR_INVALID_RESPONSE;
  }

  const uint32_t raw = p->type2.data & 0x0FFFU;
  if ((raw == 0 || raw == 4095) && io_rail_hits != NULL) {
    (*io_rail_hits)++;
  }

  *out_v = lut[raw];
  *out_isr_cycles = c_isr;
  *out_pending = pending;
  return ESP_OK;
}

static esp_err_t id_run_plateau_phase1(const app_identify_config_t *cfg,
                                       uint16_t dac_code,
                                       uint32_t settle_frames,
                                       uint32_t steady_frames,
                                       uint32_t cpu_freq_hz, float *out_mean_v,
                                       double *io_lat_sum_us,
                                       uint32_t *io_lat_cnt,
                                       float *io_lat_max_us,
                                       uint32_t *io_rail_hits) {
  uint16_t out_val[2] = {dac_code, DAC_NEUTRAL_CODE};
  double v_sum = 0.0;
  const uint32_t total = settle_frames + steady_frames;

  for (uint32_t f = 0; f < total; ++f) {
    float adc_v = 0.0f;
    uint32_t c_isr = 0;
    uint32_t pending = 0;
    esp_err_t err = id_read_one_frame(cfg->adc_handle, cfg->adc_channel,
                                      cfg->adc_cali_lut, &adc_v, &c_isr,
                                      &pending, io_rail_hits);
    if (err != ESP_OK) {
      if (s_td_gpio >= 0) {
        gpio_ll_set_level(&GPIO, s_td_gpio, 0);
      }
      return err;
    }

    // Exercise the real PR+I control computation to match closed-loop t_calc.
    const float err_r = adc_v - cfg->phase_offset_r;
    volatile float unused_action =
        app_control_process_phase(&pr_fase_r, err_r);
    (void)unused_action;

    err = mcp4922_ll_write_channels(cfg->dac_ctx, out_val);
    const uint32_t c_end = esp_cpu_get_cycle_count();
    if (s_td_gpio >= 0) {
      gpio_ll_set_level(&GPIO, s_td_gpio, 0);
    }
    if (err != ESP_OK) {
      return err;
    }

    if (pending == 1U) {
      const uint32_t dt_cycles = c_end - c_isr;
      const float sw_lat_us =
          ((float)dt_cycles * 1.0e6f) / (float)cpu_freq_hz;
      *io_lat_sum_us += (double)sw_lat_us;
      (*io_lat_cnt)++;
      if (sw_lat_us > *io_lat_max_us) {
        *io_lat_max_us = sw_lat_us;
      }
    }

    if (f >= settle_frames) {
      v_sum += (double)adc_v;
    }
  }

  *out_mean_v = (float)(v_sum / (double)steady_frames);
  return ESP_OK;
}

esp_err_t app_identify_run_until_button(const app_identify_config_t *cfg) {
  if (cfg == NULL || cfg->adc_handle == NULL || cfg->dac_ctx == NULL ||
      cfg->adc_cali_lut == NULL || cfg->apply_target_frame_rate == NULL ||
      cfg->dac_step_codes == 0 ||
      cfg->dac_step_codes > DAC_MAX_CODE - DAC_NEUTRAL_CODE ||
      cfg->ets_step_us == 0 || cfg->ets_window_us < cfg->ets_step_us * 4U) {
    ESP_LOGE(TAG, "Invalid bench identification configuration");
    return ESP_ERR_INVALID_ARG;
  }

  const size_t num_bins = cfg->ets_window_us / cfg->ets_step_us;
  if (num_bins > APP_IDENTIFY_MAX_BINS) {
    ESP_LOGE(TAG, "ETS bin count (%u) exceeds maximum (%u)",
             (unsigned)num_bins, (unsigned)APP_IDENTIFY_MAX_BINS);
    return ESP_ERR_INVALID_ARG;
  }

  const uint32_t cycles =
      cfg->cycles > APP_IDENTIFY_MAX_STATS ? APP_IDENTIFY_MAX_STATS
      : cfg->cycles == 0                   ? 1U
                                           : cfg->cycles;
  const uint32_t sweeps =
      cfg->ets_sweeps > APP_IDENTIFY_MAX_STATS ? APP_IDENTIFY_MAX_STATS
      : cfg->ets_sweeps == 0                   ? 1U
                                               : cfg->ets_sweeps;

  s_td_gpio = cfg->td_gpio;
  if (s_td_gpio >= 0) {
    const gpio_config_t io_cfg = {
        .pin_bit_mask = 1ULL << (uint32_t)s_td_gpio,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t io_err = gpio_config(&io_cfg);
    if (io_err != ESP_OK) {
      return io_err;
    }
    gpio_ll_set_level(&GPIO, s_td_gpio, 0);
  }

  // Allocate ETS accumulation buffers in internal RAM once before the loop.
  float *sweep_sum = heap_caps_malloc(num_bins * sizeof(float),
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  uint16_t *sweep_cnt = heap_caps_malloc(num_bins * sizeof(uint16_t),
                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  float *sweep_y = heap_caps_malloc(num_bins * sizeof(float),
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  float *ens_sum = heap_caps_malloc(num_bins * sizeof(float),
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  uint16_t *ens_cnt = heap_caps_malloc(num_bins * sizeof(uint16_t),
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!sweep_sum || !sweep_cnt || !sweep_y || !ens_sum || !ens_cnt) {
    free(sweep_sum);
    free(sweep_cnt);
    free(sweep_y);
    free(ens_sum);
    free(ens_cnt);
    ESP_LOGE(TAG, "Failed to allocate ETS buffers");
    return ESP_ERR_NO_MEM;
  }

  uint16_t neutral_val[2] = {DAC_NEUTRAL_CODE, DAC_NEUTRAL_CODE};
  uint16_t high_val[2] = {(uint16_t)(DAC_NEUTRAL_CODE + cfg->dac_step_codes),
                          DAC_NEUTRAL_CODE};

  const uint32_t cpu_freq_hz = (uint32_t)esp_clk_cpu_freq();
  const float ts_us = 1.0e6f / (float)APP_CONTROL_FRAME_RATE_HZ;
  const float delta_v_dac =
      app_identify_dac_step_volts(cfg->dac_step_codes, DAC_REFERENCE_V);
  const uint32_t settle_frames =
      (cfg->settle_ms * APP_CONTROL_FRAME_RATE_HZ + 999U) / 1000U;
  const uint32_t steady_frames =
      (cfg->steady_ms * APP_CONTROL_FRAME_RATE_HZ + 999U) / 1000U;
  const uint32_t ets_offsets =
      (uint32_t)ceilf(ts_us / (float)cfg->ets_step_us);
  const uint32_t ets_hold_frames =
      (uint32_t)ceilf((float)cfg->ets_settle_us / ts_us) >
              (ID_ETS_CAPTURE_FRAMES + ID_ETS_TAIL_FRAMES)
          ? (uint32_t)ceilf((float)cfg->ets_settle_us / ts_us)
          : (ID_ETS_CAPTURE_FRAMES + ID_ETS_TAIL_FRAMES);

  exit_button_t exit_btn;
  exit_button_init(&exit_btn, cfg->exit_button_gpio);

  ESP_LOGW(TAG,
           "BENCH IDENTIFICATION started on Core %d | DAC step: %u -> %u "
           "(dV_DAC=%.4f V @ Vref=%.2f V) | Td GPIO=%d",
           xPortGetCoreID(), (unsigned)DAC_NEUTRAL_CODE, (unsigned)high_val[0],
           (double)delta_v_dac, (double)DAC_REFERENCE_V, (int)s_td_gpio);
  ESP_LOGW(TAG,
           "Keep primary current I(t)=0. Steps repeat continuously; press "
           "GPIO%d again when finished to enter closed-loop.",
           (int)cfg->exit_button_gpio);

  unsigned battery = 0;
  bool exit_requested = false;
  esp_err_t final_err = ESP_OK;

  while (!exit_requested) {
    ++battery;

    float k_samples[APP_IDENTIFY_MAX_STATS];
    float dv_adc_samples[APP_IDENTIFY_MAX_STATS];
    float t_lat_samples[APP_IDENTIFY_MAX_STATS];
    float t_d_samples[APP_IDENTIFY_MAX_STATS];
    size_t k_count = 0;
    size_t lat_count = 0;
    float max_sw_lat_us = 0.0f;
    float t_adc_us = 0.0f;

    s_pool_overflow = false;
    atomic_store(&s_isr_write, 0);
    s_isr_read = 0;
    (void)ulTaskNotifyTake(pdTRUE, 0);
    s_pulse_td_gpio = true;

    esp_err_t err = adc_continuous_start(cfg->adc_handle);
    if (err != ESP_OK) {
      final_err = err;
      break;
    }
    cfg->apply_target_frame_rate();

    if (!id_read_hardware_t_adc_us(&t_adc_us)) {
      t_adc_us = 7.234f;
    }

    // --- PHASE 1: K_total, t_lat, T_d at 14.4 kHz ---
    uint32_t p1_rail_hits = 0;
    uint32_t p2_rail_hits = 0;
    uint32_t p2_outliers = 0;
    float v_before = 0.0f;
    double init_lat_sum = 0.0;
    uint32_t init_lat_cnt = 0;
    esp_err_t phase1_err = id_run_plateau_phase1(
        cfg, DAC_NEUTRAL_CODE, settle_frames, steady_frames, cpu_freq_hz,
        &v_before, &init_lat_sum, &init_lat_cnt, &max_sw_lat_us,
        &p1_rail_hits);

    for (uint32_t c = 0; c < cycles && phase1_err == ESP_OK; ++c) {
      if (exit_button_poll(&exit_btn)) {
        exit_requested = true;
        break;
      }

      float v_high = 0.0f;
      float v_after = 0.0f;
      double cyc_lat_sum = 0.0;
      uint32_t cyc_lat_cnt = 0;

      phase1_err = id_run_plateau_phase1(
          cfg, high_val[0], settle_frames, steady_frames, cpu_freq_hz, &v_high,
          &cyc_lat_sum, &cyc_lat_cnt, &max_sw_lat_us, &p1_rail_hits);
      if (phase1_err != ESP_OK) {
        break;
      }

      phase1_err = id_run_plateau_phase1(
          cfg, DAC_NEUTRAL_CODE, settle_frames, steady_frames, cpu_freq_hz,
          &v_after, &cyc_lat_sum, &cyc_lat_cnt, &max_sw_lat_us,
          &p1_rail_hits);
      if (phase1_err != ESP_OK) {
        break;
      }

      const float dv_adc = v_high - 0.5f * (v_before + v_after);
      float k_val = 0.0f;
      if (app_identify_compute_k_total(dv_adc, delta_v_dac, &k_val)) {
        dv_adc_samples[k_count] = dv_adc;
        k_samples[k_count] = k_val;
        ++k_count;
      }

      if (cyc_lat_cnt > 0) {
        const float sw_lat_mean = (float)(cyc_lat_sum / (double)cyc_lat_cnt);
        const float t_lat = t_adc_us + sw_lat_mean;
        t_lat_samples[lat_count] = t_lat;
        t_d_samples[lat_count] = 0.5f * ts_us + t_lat;
        ++lat_count;
      }

      v_before = v_after;
    }

    s_pulse_td_gpio = false;
    if (s_td_gpio >= 0) {
      gpio_ll_set_level(&GPIO, s_td_gpio, 0);
    }

    // --- PHASE 2: Equivalent-Time Sampling for t_63.2%, tau_in, tau_2 ---
    float t63_samples[APP_IDENTIFY_MAX_STATS];
    float tau2_fast_samples[APP_IDENTIFY_MAX_STATS];
    float tau_in_samples[APP_IDENTIFY_MAX_STATS];
    float tau2_mom_samples[APP_IDENTIFY_MAX_STATS];
    size_t ets_valid_sweeps = 0;

    memset(ens_sum, 0, num_bins * sizeof(float));
    memset(ens_cnt, 0, num_bins * sizeof(uint16_t));

    esp_err_t phase2_err = phase1_err;
    for (uint32_t s = 0;
         s < sweeps && phase2_err == ESP_OK && !exit_requested; ++s) {
      if (exit_button_poll(&exit_btn)) {
        exit_requested = true;
        break;
      }

      memset(sweep_sum, 0, num_bins * sizeof(float));
      memset(sweep_cnt, 0, num_bins * sizeof(uint16_t));

      for (uint32_t o = 0; o < ets_offsets && phase2_err == ESP_OK; ++o) {
        float low_tail[ID_ETS_TAIL_FRAMES];
        size_t low_tail_n = 0;
        uint32_t c_isr_ref = 0;
        for (uint32_t f = 0; f < ets_hold_frames; ++f) {
          float adc_v = 0.0f;
          uint32_t c_isr = 0;
          uint32_t pending = 0;
          phase2_err = id_read_one_frame(cfg->adc_handle, cfg->adc_channel,
                                         cfg->adc_cali_lut, &adc_v, &c_isr,
                                         &pending, &p2_rail_hits);
          if (phase2_err != ESP_OK) {
            break;
          }
          if (f == 0) {
            phase2_err = mcp4922_ll_write_channels(cfg->dac_ctx, neutral_val);
            if (phase2_err != ESP_OK) {
              break;
            }
          }
          if (f >= ets_hold_frames - ID_ETS_TAIL_FRAMES &&
              low_tail_n < ID_ETS_TAIL_FRAMES) {
            low_tail[low_tail_n++] = adc_v;
          }
          c_isr_ref = c_isr;
        }
        if (phase2_err != ESP_OK) {
          break;
        }

        app_identify_stats_t low_st;
        if (!app_identify_compute_stats(low_tail, low_tail_n, &low_st)) {
          continue;
        }
        const float v_low = low_st.median;

        const uint32_t delay_cycles =
            (uint32_t)(((double)(o * cfg->ets_step_us) * (double)cpu_freq_hz) /
                       1.0e6);
        while ((uint32_t)(esp_cpu_get_cycle_count() - c_isr_ref) <
               delay_cycles) {
        }

        phase2_err = mcp4922_ll_write_channels(cfg->dac_ctx, high_val);
        const uint32_t c_ldac = esp_cpu_get_cycle_count();
        if (phase2_err != ESP_OK) {
          break;
        }

        float cap_t[ID_ETS_CAPTURE_FRAMES];
        float cap_v[ID_ETS_CAPTURE_FRAMES];
        size_t cap_n = 0;
        float high_tail[ID_ETS_TAIL_FRAMES];
        size_t high_tail_n = 0;

        for (uint32_t f = 0; f < ets_hold_frames; ++f) {
          float adc_v = 0.0f;
          uint32_t c_isr = 0;
          uint32_t pending = 0;
          phase2_err = id_read_one_frame(cfg->adc_handle, cfg->adc_channel,
                                         cfg->adc_cali_lut, &adc_v, &c_isr,
                                         &pending, &p2_rail_hits);
          if (phase2_err != ESP_OK) {
            break;
          }

          if (cap_n < ID_ETS_CAPTURE_FRAMES) {
            const int32_t dt_cyc = (int32_t)(c_isr - c_ldac);
            const float t_us =
                ((float)dt_cyc * 1.0e6f) / (float)cpu_freq_hz - t_adc_us;
            if (t_us >= 0.0f && t_us < (float)cfg->ets_window_us) {
              cap_t[cap_n] = t_us;
              cap_v[cap_n] = adc_v;
              ++cap_n;
            }
          }

          if (f >= ets_hold_frames - ID_ETS_TAIL_FRAMES &&
              high_tail_n < ID_ETS_TAIL_FRAMES) {
            high_tail[high_tail_n++] = adc_v;
          }
        }
        if (phase2_err != ESP_OK) {
          break;
        }

        app_identify_stats_t high_st;
        if (!app_identify_compute_stats(high_tail, high_tail_n, &high_st)) {
          continue;
        }
        const float v_high = high_st.median;
        const float dv = v_high - v_low;
        if (fabsf(dv) > 0.005f) {
          for (size_t k = 0; k < cap_n; ++k) {
            const size_t bin = (size_t)(cap_t[k] / (float)cfg->ets_step_us);
            if (bin < num_bins) {
              const float y_norm = (cap_v[k] - v_low) / dv;
              if (y_norm >= APP_IDENTIFY_OUTLIER_MIN &&
                  y_norm <= APP_IDENTIFY_OUTLIER_MAX) {
                sweep_sum[bin] += y_norm;
                sweep_cnt[bin]++;
                ens_sum[bin] += y_norm;
                ens_cnt[bin]++;
              } else {
                ++p2_outliers;
              }
            }
          }
        }
      }

      if (phase2_err == ESP_OK) {
        for (size_t b = 0; b < num_bins; ++b) {
          sweep_y[b] =
              sweep_cnt[b] > 0 ? (sweep_sum[b] / (float)sweep_cnt[b]) : NAN;
        }
        app_identify_step_fit_t fit;
        if (app_identify_analyze_step_response(sweep_y, sweep_cnt, num_bins,
                                               (float)cfg->ets_step_us,
                                               cfg->tau_in_nom_us, &fit)) {
          t63_samples[ets_valid_sweeps] = fit.t63_us;
          tau2_fast_samples[ets_valid_sweeps] = fit.tau2_fast_us;
          tau_in_samples[ets_valid_sweeps] = fit.tau_in_us;
          tau2_mom_samples[ets_valid_sweeps] = fit.tau2_us;
          ++ets_valid_sweeps;
        }
      }
    }

    // Restore DAC neutral and stop/flush ADC before printing or exiting.
    (void)mcp4922_ll_write_channels(cfg->dac_ctx, neutral_val);
    const esp_err_t stop_err = adc_continuous_stop(cfg->adc_handle);
    (void)ulTaskNotifyTake(pdTRUE, 0);
    const esp_err_t flush_err = adc_continuous_flush_pool(cfg->adc_handle);
    if (stop_err != ESP_OK || flush_err != ESP_OK) {
      final_err = (stop_err != ESP_OK) ? stop_err : flush_err;
      break;
    }

    if (cfg->dac_ctx->faulted) {
      ESP_LOGE(TAG, "DAC fault latched; identification halted, reset required");
      final_err = ESP_FAIL;
      break;
    }

    if (exit_requested) {
      break;
    }

    if (phase1_err != ESP_OK || phase2_err != ESP_OK) {
      ESP_LOGE(TAG,
               "[Battery %u] Acquisition/DAC error (p1=%s, p2=%s, ovf=%u); "
               "retrying (press GPIO%d to exit)",
               battery, esp_err_to_name(phase1_err),
               esp_err_to_name(phase2_err), (unsigned)s_pool_overflow,
               (int)cfg->exit_button_gpio);
    } else {
      for (size_t b = 0; b < num_bins; ++b) {
        sweep_y[b] = ens_cnt[b] > 0 ? (ens_sum[b] / (float)ens_cnt[b]) : NAN;
      }
      app_identify_step_fit_t ens_fit;
      const bool ens_ok = app_identify_analyze_step_response(
          sweep_y, ens_cnt, num_bins, (float)cfg->ets_step_us,
          cfg->tau_in_nom_us, &ens_fit);
      app_identify_nlls_fit_t nlls_fit;
      const bool nlls_ok = app_identify_fit_nlls(
          sweep_y, ens_cnt, num_bins, (float)cfg->ets_step_us,
          cfg->tau_in_nom_us, &nlls_fit);

      app_identify_stats_t k_st, dv_st, lat_st, td_st;
      app_identify_stats_t t63_st, tau2f_st, tau_in_st, tau2m_st;

      ESP_LOGI(TAG, "================ BENCH ID BATTERY %u ================",
               battery);
      if (p1_rail_hits > 0 || p2_rail_hits > 0 || p2_outliers > 0) {
        ESP_LOGW(TAG,
                 "[Battery %u] ADC rail/outlier samples: p1_rail=%lu, "
                 "p2_rail=%lu, p2_outliers_rejected=%lu; continuing",
                 battery, (unsigned long)p1_rail_hits,
                 (unsigned long)p2_rail_hits, (unsigned long)p2_outliers);
      }
      if (app_identify_compute_stats(k_samples, k_count, &k_st) &&
          app_identify_compute_stats(dv_adc_samples, k_count, &dv_st)) {
        ESP_LOGI(TAG,
                 "K_total   (n=%u): mean=%.4f  median=%.4f  [min=%.4f, "
                 "max=%.4f] | dV_ADC_mean=%+.2f mV (dV_DAC=%.2f mV)",
                 (unsigned)k_st.count, (double)k_st.mean, (double)k_st.median,
                 (double)k_st.min, (double)k_st.max,
                 (double)(dv_st.mean * 1e3f), (double)(delta_v_dac * 1e3f));
      }

      if (app_identify_compute_stats(t_lat_samples, lat_count, &lat_st) &&
          app_identify_compute_stats(t_d_samples, lat_count, &td_st)) {
        ESP_LOGI(TAG,
                 "t_lat     (n=%u): mean=%.2f us  median=%.2f us  "
                 "(t_ADC=%.2f us, sw_max=%.2f us)",
                 (unsigned)lat_st.count, (double)lat_st.mean,
                 (double)lat_st.median, (double)t_adc_us,
                 (double)max_sw_lat_us);
        ESP_LOGI(TAG,
                 "T_d       (n=%u): mean=%.2f us  median=%.2f us  "
                 "[min=%.2f, max=%.2f] (0.5*Ts=%.2f us)",
                 (unsigned)td_st.count, (double)td_st.mean,
                 (double)td_st.median, (double)td_st.min, (double)td_st.max,
                 (double)(0.5f * ts_us));
      }

      if (app_identify_compute_stats(t63_samples, ets_valid_sweeps, &t63_st) &&
          app_identify_compute_stats(tau2_fast_samples, ets_valid_sweeps,
                                     &tau2f_st)) {
        ESP_LOGI(TAG,
                 "t_63.2%%   (n=%u): mean=%.2f us  median=%.2f us  "
                 "[min=%.2f, max=%.2f]",
                 (unsigned)t63_st.count, (double)t63_st.mean,
                 (double)t63_st.median, (double)t63_st.min,
                 (double)t63_st.max);
        ESP_LOGI(TAG,
                 "tau2_fast (n=%u): mean=%.2f us  median=%.2f us  "
                 "(t63 - %.1f us)",
                 (unsigned)tau2f_st.count, (double)tau2f_st.mean,
                 (double)tau2f_st.median, (double)cfg->tau_in_nom_us);
      }

      if (app_identify_compute_stats(tau_in_samples, ets_valid_sweeps,
                                     &tau_in_st) &&
          app_identify_compute_stats(tau2_mom_samples, ets_valid_sweeps,
                                     &tau2m_st)) {
        ESP_LOGI(TAG,
                 "Moments/sweep (n=%u): tau_in mean=%.2f median=%.2f us | "
                 "tau_2 mean=%.2f median=%.2f us",
                 (unsigned)tau_in_st.count, (double)tau_in_st.mean,
                 (double)tau_in_st.median, (double)tau2m_st.mean,
                 (double)tau2m_st.median);
      }

      if (nlls_ok) {
        ESP_LOGI(TAG,
                 "NLLS-1D (Meth 1): tau_in=%.2f us (fixed) | tau_2=%.2f us | "
                 "RMSE=%.4f (bins=%u/%u)",
                 (double)nlls_fit.tau_in_us, (double)nlls_fit.tau2_us,
                 (double)nlls_fit.rmse, (unsigned)nlls_fit.bins_used,
                 (unsigned)num_bins);
      } else {
        ESP_LOGW(TAG, "NLLS-1D (Meth 1) fit failed (insufficient valid bins)");
      }

      if (ens_ok) {
        ESP_LOGI(TAG,
                 "Moments (Meth 2): t63=%.2f us | I1=%.2f us | "
                 "tau_in=%.2f us | tau_2=%.2f us%s",
                 (double)ens_fit.t63_us, (double)ens_fit.i1_us,
                 (double)ens_fit.tau_in_us, (double)ens_fit.tau2_us,
                 ens_fit.moments_clamped ? " (disc<0 clamped)" : "");
      } else {
        size_t valid_bins = 0;
        float y_first = NAN, y_last = NAN, y_min = INFINITY, y_max = -INFINITY;
        for (size_t b = 0; b < num_bins; ++b) {
          if (ens_cnt[b] > 0 && isfinite(sweep_y[b])) {
            if (valid_bins == 0) {
              y_first = sweep_y[b];
            }
            y_last = sweep_y[b];
            if (sweep_y[b] < y_min) {
              y_min = sweep_y[b];
            }
            if (sweep_y[b] > y_max) {
              y_max = sweep_y[b];
            }
            ++valid_bins;
          }
        }
        ESP_LOGW(TAG,
                 "ETS ensemble fit failed (bins=%u/%u, y_first=%.3f, "
                 "y_last=%.3f, y_range=[%.3f, %.3f], t63=%.2f us, I1=%.2f us)",
                 (unsigned)valid_bins, (unsigned)num_bins, (double)y_first,
                 (double)y_last, (double)y_min, (double)y_max,
                 (double)ens_fit.t63_us, (double)ens_fit.i1_us);
      }
      ESP_LOGW(TAG,
               "Waiting for GPIO%d press to finish and enter closed-loop "
               "(continuing bench steps...)",
               (int)cfg->exit_button_gpio);
      ESP_LOGI(TAG, "=====================================================");
    }

    // 500 ms pause between batteries while polling exit button every 20 ms.
    for (unsigned step = 0; step < 25U; ++step) {
      vTaskDelay(pdMS_TO_TICKS(20));
      if (exit_button_poll(&exit_btn)) {
        exit_requested = true;
        break;
      }
    }
  }

  free(sweep_sum);
  free(sweep_cnt);
  free(sweep_y);
  free(ens_sum);
  free(ens_cnt);

  if (final_err == ESP_OK) {
    app_control_init();
    ESP_LOGW(TAG,
             "GPIO%d pressed: exiting bench identification and entering "
             "closed-loop",
             (int)cfg->exit_button_gpio);
  }
  return final_err;
}

#endif // APP_IDENTIFY_HOST_TEST
