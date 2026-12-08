#include "app_control.h"
#include "app_diagnostics.h"
#include "app_offsets.h"
#include "app_polarity.h"
#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_continuous.h"
#include "esp_clk_tree.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_mcp4922.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/apb_saradc_struct.h"
#include "soc/clk_tree_defs.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "main";

#define NUM_CHIPS 1

// ADC Channel (using ADC1 on ESP32-S3: GPIO4, single phase R)
#define ADC_CHAN_R ADC_CHANNEL_3

static mcp4922_context_t dac_ctx;

static TaskHandle_t control_task_handle = NULL;

// ADC Handles
static adc_continuous_handle_t adc_handle = NULL;
static adc_cali_handle_t adc_cali_handle = NULL;
static bool do_calibration = false;

// Calibration Lookup Table (16KB) to bypass FreeRTOS mutexes during 14.4kHz
// loop
static float adc_cali_lut[4096];
// Initialized once before starting DMA; read only by the control task.
static float phase_offset_r;
// Calibration owner and ADC ISR are both on Core 1.
static volatile bool offset_dma_active, offset_dma_overflow;

// 14.4 kHz for the single channel (phase R) gives exactly 240 samples per
// 60 Hz cycle (1 conversion per frame).
#define ADC_CONVERSIONS_PER_FRAME 1U
#define ADC_TARGET_FRAME_FREQ_HZ ((float)APP_CONTROL_FRAME_RATE_HZ)
#define ADC_TARGET_CONVERSION_FREQ_HZ                                          \
  ((uint32_t)(ADC_TARGET_FRAME_FREQ_HZ * ADC_CONVERSIONS_PER_FRAME))

// Startup polarity check takes precedence over TEST_IS_ON and offset
// calibration.
#define CALIB_IS_ON 0
#define CALIB_DAC_STEP_CODES 128U

#if CALIB_IS_ON != 0 && CALIB_IS_ON != 1
#error "CALIB_IS_ON must be either 0 or 1"
#endif

_Static_assert(CALIB_DAC_STEP_CODES > 0 &&
                   CALIB_DAC_STEP_CODES <= DAC_MAX_CODE - DAC_NEUTRAL_CODE,
               "Polarity step must fit above the DAC midpoint");

// Se a malha de controle estiver fechada, faça TEST_IS_ON = 0
#define TEST_IS_ON 0

#if TEST_IS_ON != 0 && TEST_IS_ON != 1
#error "TEST_IS_ON must be either 0 or 1"
#endif

#if TEST_IS_ON
#define TEST_SINE_POINTS 240U

static uint16_t test_sine_lut[TEST_SINE_POINTS];

static void test_sine_lut_init(void) {
  for (uint32_t i = 0; i < TEST_SINE_POINTS; i++) {
    const float angle =
        (2.0f * (float)M_PI * (float)i) / (float)TEST_SINE_POINTS;
    test_sine_lut[i] =
        (uint16_t)((sinf(angle) + 1.0f) * ((float)DAC_MAX_CODE / 2.0f) + 0.5f);
  }
}
#endif

/**
 * @brief Reads the ESP32-S3 ADC digital-controller registers and calculates
 *        the configured conversion rate.
 *
 * The continuous-mode ADC is clocked by a source selected in
 * APB_SARADC.apb_adc_clkm_conf. That source is divided by the fractional
 * CLKM divider and then by twice the trigger interval in ctrl2.timer_target.
 * This reports the rate programmed in hardware, relative to its clock source.
 */
static bool adc_get_configured_conversion_freq(float *out_freq_hz) {
  const uint32_t clk_sel = APB_SARADC.apb_adc_clkm_conf.clk_sel;
  soc_module_clk_t clock_source;

  // adc_ll_digi_clk_sel() encodes PLL_D2 as 1 and APB as 2 on ESP32-S3.
  if (clk_sel == 1) {
    clock_source = SOC_MOD_CLK_PLL_D2;
  } else if (clk_sel == 2) {
    clock_source = SOC_MOD_CLK_APB;
  } else {
    ESP_LOGW(TAG, "ADC clock source selection %lu is unsupported", clk_sel);
    return false;
  }

  uint32_t source_freq_hz = 0;
  if (esp_clk_tree_src_get_freq_hz(clock_source,
                                   ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
                                   &source_freq_hz) != ESP_OK) {
    ESP_LOGW(TAG, "Unable to read ADC clock source frequency");
    return false;
  }

  const uint32_t div_num = APB_SARADC.apb_adc_clkm_conf.clkm_div_num;
  const uint32_t div_a = APB_SARADC.apb_adc_clkm_conf.clkm_div_a;
  const uint32_t div_b = APB_SARADC.apb_adc_clkm_conf.clkm_div_b;
  const uint32_t interval = APB_SARADC.ctrl2.timer_target;

  if (div_b == 0 || interval == 0) {
    ESP_LOGW(TAG, "Invalid ADC clock configuration (div_b=%lu, interval=%lu)",
             div_b, interval);
    return false;
  }

  const double clock_divider =
      (double)div_num + ((double)div_a / (double)div_b) + 1.0;
  const double conversion_freq_hz =
      (double)source_freq_hz / (clock_divider * 2.0 * (double)interval);

  *out_freq_hz = (float)conversion_freq_hz;
  ESP_LOGI(TAG,
           "ADC registers: src=%lu Hz, CLKM=%lu + %lu/%lu + 1, interval=%lu",
           source_freq_hz, div_num, div_a, div_b, interval);
  return true;
}

/**
 * @brief Apply the ADC controller registers for the selected target rate.
 *
 * APB = 80 MHz, CLKM = 22 + 4/27 + 1 = 625/27, timer_target = 120:
 * 80 MHz / (625/27) / (2 * 120) = 14.4 kHz.
 *
 * This must run after adc_continuous_start(), because that ESP-IDF call
 * programs the controller registers from its high-level configuration.
 */
static void adc_apply_target_frame_rate(void) {
  APB_SARADC.apb_adc_clkm_conf.clk_sel = 2; // ADC_DIGI_CLK_SRC_APB
  APB_SARADC.apb_adc_clkm_conf.clkm_div_num = 22;
  APB_SARADC.apb_adc_clkm_conf.clkm_div_b = 27;
  APB_SARADC.apb_adc_clkm_conf.clkm_div_a = 4;
  APB_SARADC.ctrl2.timer_target = 120;
}

// ADC_ATTEN_DB_0 (0 dB):
//      Fator: Nenhuma atenuação (o sinal passa direto para o núcleo de 1.1V).
//      Faixa mensurável recomendada: ~0 mV a 950 mV (0,95 V).
// ADC_ATTEN_DB_2_5 (2,5 dB):
//      Fator: Atenuação leve (reduz o sinal em um fator de aprox. 1,33x).
//      Faixa mensurável recomendada: ~0 mV a 1250 mV (1,25 V).
// ADC_ATTEN_DB_6 (6 dB):
//      Fator: Atenuação média (reduz o sinal pela metade, fator de aprox. 2x).
//      Faixa mensurável recomendada: ~0 mV a 1750 mV (1,75 V).
// ADC_ATTEN_DB_12 (12 dB):
//      Fator: Atenuação máxima (reduz o sinal em um fator de aprox. 3,16x).
//      Faixa mensurável recomendada: ~0 mV a 3100 mV (3,1 V).
#define ADC_ATTENUATION ADC_ATTEN_DB_12

/*
 * ============================================================================
 * CRITICAL ARCHITECTURE WARNING (ISR vs FPU)
 * ============================================================================
 * Do NOT perform floating-point calculations (float/double) inside this ISR!
 *
 * On the ESP32 (Xtensa architecture), the C compiler (GCC) automatically
 * translates ANY `float` operation into hardware FPU instructions (e.g.,
 * mul.s). To minimize interrupt latency, the ESP-IDF FreeRTOS port DOES NOT
 * save the FPU register states (f0-f15) when entering an ISR.
 *
 * If this ISR interrupts a Task that was in the middle of a floating-point
 * calculation, and you do a `float` operation here, the FPU registers will be
 * overwritten ("dirtied"). When the ISR returns, the original Task will read
 * corrupted math data, leading to catastrophic and hard-to-debug system
 * crashes.
 *
 * GOLDEN RULE: The ISR must only clear flags and wake up a High-Priority Task
 * (Deferred Interrupt Pattern). All PI/PID control loops and heavy math MUST
 * be executed inside `control_loop_task`.
 * ============================================================================
 */
static bool IRAM_ATTR adc_on_conv_done(adc_continuous_handle_t handle,
                                       const adc_continuous_evt_data_t *edata,
                                       void *user_data) {
  BaseType_t high_task_awoken = pdFALSE;
  if (!offset_dma_active)
    app_diagnostics_frame_generated();
  // Sempre que o hardware fecha 1 Frame de 1 leitura (fase R), ele dispara
  // automaticamente a interrupção adc_on_conv_done cravada a 14.4 kHz.
  // O único trabalho dela é dar um "cutucão" (Notify) na sua Task de controle.
  vTaskNotifyGiveFromISR(control_task_handle, &high_task_awoken);
  return (high_task_awoken == pdTRUE);
}

static bool IRAM_ATTR
adc_on_pool_overflow(adc_continuous_handle_t handle,
                     const adc_continuous_evt_data_t *edata, void *user_data) {
  (void)handle;
  (void)edata;
  (void)user_data;
  if (offset_dma_active)
    offset_dma_overflow = true;
  else
    app_diagnostics_pool_overflow();
  return false;
}

static bool init_adc_calibration(adc_unit_t unit, adc_atten_t atten,
                                 adc_cali_handle_t *out_handle) {
  esp_err_t ret = ESP_FAIL;
  bool calibrated = false;

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
  if (!calibrated) {
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = unit,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ret = adc_cali_create_scheme_curve_fitting(&cali_config, out_handle);
    if (ret == ESP_OK) {
      calibrated = true;
      ESP_LOGI(TAG, "Calibration scheme: Curve Fitting");
    }
  }
#endif

#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
  if (!calibrated) {
    adc_cali_line_fitting_config_t cali_config = {
        .unit_id = unit,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ret = adc_cali_create_scheme_line_fitting(&cali_config, out_handle);
    if (ret == ESP_OK) {
      calibrated = true;
      ESP_LOGI(TAG, "Calibration scheme: Line Fitting");
    }
  }
#endif

  if (!calibrated) {
    ESP_LOGW(TAG, "eFuse not burnt, skip software calibration");
  }
  return calibrated;
}

/* Run from the pinned peripheral owner, before enabling acquisition. GDMA
 * allocates its interrupt during adc_continuous_new_handle(), not start(). */
static void init_adc_continuous(void) {
  // Configure ADC1 Continuous Mode (DMA)
  // Define a configuração inicial de 14.400 Hz e o tamanho de um
  // "Frame" (quadro) é de 1 conversão (fase R).
  adc_continuous_handle_cfg_t adc_config = {
      // Multiplo exato do frame de 4 bytes: 80/4=20 frames de folga.
      .max_store_buf_size = 80,
      .conv_frame_size = ADC_CONVERSIONS_PER_FRAME *
                         SOC_ADC_DIGI_RESULT_BYTES, // 1 frame = 1 channel
  };
  ESP_ERROR_CHECK(adc_continuous_new_handle(&adc_config, &adc_handle));

  adc_continuous_config_t dig_cfg = {
      // Initial value required by the high-level driver. The exact 14.4 kHz
      // setting is applied from the ADC registers after the controller starts.
      .sample_freq_hz = ADC_TARGET_CONVERSION_FREQ_HZ,
      .conv_mode = ADC_CONV_SINGLE_UNIT_1,
  };

  adc_digi_pattern_config_t adc_pattern[1] = {0};
  // Define a configuração do canal do ADC (fase R)
  adc_pattern[0].atten = ADC_ATTENUATION; // Faixa de tensão de entrada
  adc_pattern[0].channel = ADC_CHAN_R;    // Canal conectado ao ADC
  adc_pattern[0].unit = ADC_UNIT_1;       // ADC1
  adc_pattern[0].bit_width = SOC_ADC_DIGI_MAX_BITWIDTH; // Resolução: 12 bits

  dig_cfg.pattern_num = 1;
  dig_cfg.adc_pattern = adc_pattern;
  ESP_ERROR_CHECK(adc_continuous_config(adc_handle, &dig_cfg));

  // Register DMA Callback
  adc_continuous_evt_cbs_t cbs = {
      // Função chamada quando um frame completo do A/D estiver no buffer
      .on_conv_done = adc_on_conv_done,
      // Função chamada quando o buffer do A/D estiver cheio
      .on_pool_ovf = adc_on_pool_overflow,
  };
  ESP_ERROR_CHECK(
      adc_continuous_register_event_callbacks(adc_handle, &cbs, NULL));

  ESP_LOGI(TAG, "ADC driver initialized on Core %d", xPortGetCoreID());
}

/* External calibration LED is active-low (GPIO48 sinks current). */
#define OFFSET_LED_ON_LEVEL 0
#define OFFSET_LED_OFF_LEVEL 1

/* Startup-only user handshake. ADC remains stopped and the owning task has
 * already written neutral to every DAC channel. Each new level must remain
 * stable for one second; bounce restarts that interval. No catch-up polling. */
static esp_err_t wait_offset_adjustment(void) {
  const gpio_config_t led = {
      .pin_bit_mask = 1ULL << 48,
      .mode = GPIO_MODE_OUTPUT,
      .intr_type = GPIO_INTR_DISABLE,
  };
  esp_err_t result = gpio_config(&led);
  if (result != ESP_OK)
    return result;

  ESP_LOGW(TAG,
           "DAC neutral: release GPIO%d, adjust offsets, then press again; "
           "hold each level for at least 1 s",
           CONFIG_APP_OFFSET_CAL_GPIO);
  const TickType_t stable_ticks = pdMS_TO_TICKS(1000);
  const TickType_t blink_ticks = pdMS_TO_TICKS(250);
  TickType_t changed = xTaskGetTickCount();
  TickType_t blink = changed;
  int previous = gpio_get_level(CONFIG_APP_OFFSET_CAL_GPIO);
  int expected = 1;
  int led_level = OFFSET_LED_ON_LEVEL;
  result = gpio_set_level(GPIO_NUM_48, led_level);
  if (result != ESP_OK)
    return result;

  while (true) {
    vTaskDelay(pdMS_TO_TICKS(20));
    const TickType_t now = xTaskGetTickCount();
    const int level = gpio_get_level(CONFIG_APP_OFFSET_CAL_GPIO);
    if (level != previous) {
      previous = level;
      changed = now;
    }
    if (level == expected && (TickType_t)(now - changed) >= stable_ticks) {
      if (expected == 0)
        return gpio_set_level(GPIO_NUM_48, OFFSET_LED_ON_LEVEL);
      expected = 0;
      changed = now;
      ESP_LOGW(TAG,
               "GPIO released: adjust offset; press again to capture R");
    }
    if ((TickType_t)(now - blink) >= blink_ticks) {
      blink = now;
      led_level = !led_level;
      result = gpio_set_level(GPIO_NUM_48, led_level);
      if (result != ESP_OK)
        return result;
    }
  }
}

/* Startup calibration preserves DMA/LUT and neutral SPI writes.
 * Discarded controller actions are not calculated. Settling is split into
 * one-second acquisition blocks with ADC stopped before an Idle opportunity;
 * the final 100 ms capture is contiguous. No NVS writes with ADC running. */
static esp_err_t calibrate_offsets_dma(void) {
  float *raw_samples =
      heap_caps_malloc(APP_OFFSET_SAMPLE_COUNT * sizeof(float),
                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!raw_samples)
    return ESP_ERR_NO_MEM;
  uint16_t neutral[NUM_CHIPS * 2] = {DAC_NEUTRAL_CODE, DAC_NEUTRAL_CODE};
  const unsigned discard_frames =
      144000U; // 10 s at operating workload before zero capture
  bool dac_failed = false;
  bool adc_running = false;
  const char *failure = "none";
  unsigned max_pending = 0;
  offset_dma_overflow = false;
  offset_dma_active = true;
  ESP_LOGW(TAG,
           "Calibrating offset: 10 x 1 s settling blocks + 100 ms contiguous "
           "capture; ADC/SPI active, controller bypassed; channel=R");
  esp_err_t result = adc_continuous_start(adc_handle);
  if (result != ESP_OK) {
    offset_dma_active = false;
    free(raw_samples);
    return result;
  }
  adc_running = true;
  adc_apply_target_frame_rate();
  for (unsigned frame = 0; frame < discard_frames + APP_OFFSET_SAMPLE_COUNT;
       ++frame) {
    const unsigned pending = ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(100));
    if (pending > max_pending)
      max_pending = pending;
    if (pending == 0 || pending > 4 || offset_dma_overflow) {
      failure = offset_dma_overflow ? "DMA pool overflow"
                : pending == 0      ? "ADC frame timeout"
                                    : "ADC backlog >4 frames";
      result = ESP_ERR_INVALID_RESPONSE;
      break;
    }
    uint8_t buffer[ADC_CONVERSIONS_PER_FRAME * SOC_ADC_DIGI_RESULT_BYTES];
    uint32_t collected = 0;
    while (collected < sizeof(buffer)) {
      uint32_t got = 0;
      result = adc_continuous_read(adc_handle, buffer + collected,
                                   sizeof(buffer) - collected, &got, 0);
      if (result != ESP_OK || got == 0 || got > sizeof(buffer) - collected) {
        failure = "ADC read/partial frame";
        result = ESP_ERR_INVALID_RESPONSE;
        break;
      }
      collected += got;
    }
    if (result != ESP_OK)
      break;
    const adc_digi_output_data_t *sample =
        (const adc_digi_output_data_t *)buffer;
    const unsigned ch = sample->type2.channel;
    const unsigned raw = sample->type2.data;
    if (ch != ADC_CHAN_R) {
      failure = "unexpected ADC channel";
      result = ESP_ERR_INVALID_RESPONSE;
      break;
    }
    if (raw == 0 || raw == 4095) {
      failure = "ADC at rail (phase R)";
      result = ESP_ERR_INVALID_RESPONSE;
      break;
    }
    if (frame >= discard_frames) {
      raw_samples[frame - discard_frames] = adc_cali_lut[raw];
    }
    // Preserve analog SPI activity, without calculating unused PR/PID actions.
    result = mcp4922_ll_write_channels(&dac_ctx, neutral);
    if (result != ESP_OK) {
      dac_failed = true;
      failure = "DAC transaction";
      break;
    }
    // Only settling may be interrupted. Never pause/drop frames inside the
    // final capture, and never sleep with acquisition accumulating a backlog.
    if (frame + 1U < discard_frames &&
        (frame + 1U) % APP_CONTROL_FRAME_RATE_HZ == 0) {
      result = adc_continuous_stop(adc_handle);
      if (result != ESP_OK) {
        failure = "ADC settling stop";
        break;
      }
      adc_running = false;
      (void)ulTaskNotifyTake(pdTRUE, 0);
      result = adc_continuous_flush_pool(adc_handle);
      if (result != ESP_OK) {
        failure = "ADC settling flush";
        break;
      }
      vTaskDelay(1); // IDLE1 can execute; taskYIELD would not ensure that.
      result = adc_continuous_start(adc_handle);
      if (result != ESP_OK) {
        failure = "ADC settling restart";
        break;
      }
      adc_running = true;
      adc_apply_target_frame_rate();
    }
  }
  const esp_err_t stop = adc_running ? adc_continuous_stop(adc_handle) : ESP_OK;
  offset_dma_active = false;
  if (result == ESP_OK && stop != ESP_OK) {
    failure = "ADC final stop";
    result = stop;
  }
  (void)ulTaskNotifyTake(pdTRUE, 0);
  if (result == ESP_OK)
    result = adc_continuous_flush_pool(adc_handle);
  if (result == ESP_OK && offset_dma_overflow) {
    failure = "DMA pool overflow at capture end";
    result = ESP_ERR_INVALID_RESPONSE;
  }
  if (result != ESP_OK)
    ESP_LOGE(TAG,
             "Offset capture rejected: %s; max_pending=%u pool_overflow=%u; "
             "NVS unchanged",
             failure, max_pending, (unsigned)offset_dma_overflow);
  else
    ESP_LOGI(TAG, "Offset capture completed; max_pending=%u; ADC stopped",
             max_pending);
  if (result == ESP_OK)
    result = app_offsets_commit_calibration(raw_samples, &phase_offset_r);
  free(raw_samples);
  if (dac_failed)
    ESP_LOGE(TAG, "Calibration DAC fault; context retained, reset required");
  if (result == ESP_OK) {
    app_control_init();
  }
  return result;
}

static void IRAM_ATTR control_loop_task(void *arg) {
  ESP_LOGI(TAG, "Entering DMA Control Loop on Core %d", xPortGetCoreID());
  init_adc_continuous();

  // Acquire bus permanently for ultra-fast writing
  // O ESP32-S3 possui dois barramentos SPI. Para o laço de controle não ter que
  // pedir acesso ao barramento a cada interrupção, nós adquirimos um barramento
  // aqui e não o liberamos mais. Qualquer task extra vai ter que usar o
  // barramento SPI.
  ESP_ERROR_CHECK(spi_device_acquire_bus(dac_ctx.spi_handle, portMAX_DELAY));
  uint16_t val[NUM_CHIPS * 2];
  for (unsigned i = 0; i < NUM_CHIPS * 2; ++i) {
    val[i] = app_control_voltage_to_dac(0.0f);
  }

  // Send a dummy transaction using the high-level API to properly configure the
  // SPI hardware
  ESP_ERROR_CHECK(mcp4922_write_channels(&dac_ctx, val));

  if (app_offsets_calibration_requested()) {
    esp_err_t calibration = wait_offset_adjustment();
    if (calibration == ESP_OK)
      calibration = calibrate_offsets_dma();
    if (calibration != ESP_OK) {
      ESP_LOGE(TAG, "DMA calibration failed: %s; control stopped",
               esp_err_to_name(calibration));
      vTaskSuspend(NULL);
    }
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_48, OFFSET_LED_OFF_LEVEL));
  }

#if TEST_IS_ON
  uint16_t test_val[NUM_CHIPS * 2] = {DAC_NEUTRAL_CODE, DAC_NEUTRAL_CODE};
  uint32_t test_sine_index = 0;
#endif

  /*
   * Inicie o ADC somente depois que todo o estado do controle estiver pronto.
   * adc_continuous_start() reprograma os registradores, portanto a cadencia
   * exata ainda precisa ser aplicada logo depois dele. Nao deve haver logs ou
   * inicializacao adicional entre esse ponto e a espera pelo primeiro frame.
   */
  app_diagnostics_start();
  ESP_ERROR_CHECK(adc_continuous_start(adc_handle));
  adc_apply_target_frame_rate();

  while (1) {
    /*
     * Consume somente um evento. Se mais frames chegaram enquanto a task
     * estava ocupada, o contador permanece positivo e a proxima iteracao
     * comeca imediatamente, preservando a relacao 1:1 entre notificacao,
     * frame ADC e atualizacao do controle.
     */
#if CONFIG_ESP_RT_DIAGNOSTICS_ENABLE
    // Continue reporting empty windows if the ADC stops delivering frames.
    const uint32_t pending_frames = ulTaskNotifyTake(
        pdFALSE, pdMS_TO_TICKS(CONFIG_ESP_RT_DIAGNOSTICS_WINDOW_MS));
    if (pending_frames == 0) {
      app_diagnostics_idle();
      continue;
    }
#else
    const uint32_t pending_frames = ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
#endif
    app_diagnostics_cycle_begin(pending_frames);

    // 1. Read one complete ADC frame (1 channel * 4 bytes).
    uint8_t result_buf[ADC_CONVERSIONS_PER_FRAME * SOC_ADC_DIGI_RESULT_BYTES];
    uint32_t bytes_collected = 0;
    bool read_failed = false;

    /*
     * O driver usa um byte ring buffer e pode devolver somente o trecho
     * contiguo ate o fim do buffer. Nessa situacao um frame de 4 bytes chega
     * em duas leituras. Nunca avance o controle com um frame parcial.
     */
    while (bytes_collected < sizeof(result_buf)) {
      uint32_t ret_num = 0;
      const uint32_t bytes_remaining = sizeof(result_buf) - bytes_collected;
      esp_err_t ret =
          adc_continuous_read(adc_handle, result_buf + bytes_collected,
                              bytes_remaining, &ret_num, 0);

      if (ret != ESP_OK || ret_num == 0 || ret_num > bytes_remaining) {
        read_failed = true;
        break;
      }

      if (ret_num < bytes_remaining) {
        app_diagnostics_event(APP_DIAG_PARTIAL_READS);
      }
      bytes_collected += ret_num;
    }

    if (read_failed) {
      app_diagnostics_event(APP_DIAG_READ_ERRORS);
      app_diagnostics_cycle_end(false);
      continue;
    }

    app_diagnostics_stage_end(APP_DIAG_ADC);

    // Parse the DMA frame (ESP32-S3 uses type2 format)
    const adc_digi_output_data_t *p =
        (const adc_digi_output_data_t *)result_buf;
    if (p->type2.channel != ADC_CHAN_R) {
      app_diagnostics_event(APP_DIAG_READ_ERRORS);
      app_diagnostics_cycle_end(false);
      continue;
    }

    // Protect against out-of-bounds just in case
    const int raw_r = p->type2.data & 0x0FFF;

    // 2. Conditioning (FPU Single Precision) - Physical Error in Volts
    // Use the pre-computed Calibration LUT to bypass slow mutexes.
    // Sem filtragem FIR: o erro bruto da fase R alimenta diretamente o
    // controlador.
    const float adc_volt_r = adc_cali_lut[raw_r];
    const float err_r = adc_volt_r - phase_offset_r;

    // 3. esp_pr: controlador da fase R, saturacao e anti-windup.
    // app_control_process_phase chama esp_anti_windup_update e trata falhas
    // numericas.
    const float control_action_r =
        app_control_process_phase(&pr_fase_r, err_r);

    // 4. Map [-6 V, +6 V] to the unsigned 12-bit DAC range (phase R on ch 0).
    val[0] = app_control_voltage_to_dac(control_action_r);
    val[1] = DAC_NEUTRAL_CODE;

    app_diagnostics_stage_end(APP_DIAG_COMPUTE);

    // 5. Write either the controller output or the single-phase test signal.
#if TEST_IS_ON
    test_val[0] = test_sine_lut[test_sine_index];
    test_val[1] = DAC_NEUTRAL_CODE;
    esp_err_t dac_result = mcp4922_ll_write_channels(&dac_ctx, test_val);

    test_sine_index++;
    if (test_sine_index >= TEST_SINE_POINTS) {
      test_sine_index = 0;
    }
#else
    esp_err_t dac_result = mcp4922_ll_write_channels(&dac_ctx, val);
#endif

    if (dac_result != ESP_OK) {
      ESP_ERROR_CHECK(adc_continuous_stop(adc_handle));
      app_diagnostics_cycle_end(false);
      /* A failed transaction may still be active. Retain the context and bus
       * reservation, stop acquisition and require an explicit system reset. */
      ESP_LOGE(TAG, "DAC fault: %s; acquisition stopped, reset required",
               esp_err_to_name(dac_result));
      vTaskSuspend(NULL);
    }
    app_diagnostics_stage_end(APP_DIAG_DAC);

    // Telemetry records the code actually sent to DAC channel 0 and raw ADC R.
    /* Publish READY atomically; the Core 0 worker polls without a kernel
     * notification from this timing-sensitive path. */
#if TEST_IS_ON
    (void)app_control_store_sample(test_val[0], &adc_volt_r);
#else
    (void)app_control_store_sample(val[0], &adc_volt_r);
#endif

    app_diagnostics_cycle_end(true);
  }
}

/* Continuous mode only: runs once from the Core 0 reporter with ADC active. */
static void report_adc_rate(void) {
  float rate = 0.0f;
  if (adc_get_configured_conversion_freq(&rate)) {
    ESP_LOGI(TAG, "ADC configurado: %.3f Hz por conversao, %.3f Hz por frame",
             (double)rate, (double)(rate / ADC_CONVERSIONS_PER_FRAME));
  } else {
    ESP_LOGW(TAG, "Could not estimate ADC sampling rate from registers");
  }
}

static void rms_calc_task(void *arg) {
  TickType_t next_report = xTaskGetTickCount();
  unsigned report_number = 0;
  while (1) {
    vTaskDelayUntil(&next_report, pdMS_TO_TICKS(10000));

    if (!app_control_request_capture()) {
      ESP_LOGE(TAG,
               "RMS capture request rejected: previous capture still owned");
      continue;
    }

    float rms_r = 0.0f;
    /* A failed read only checks READY, leaving the output/buffer untouched.
     * Sleep one tick (10 ms at 100 Hz), preserving CPU time for Core 0 Idle.
     * Polling adds up to one nominal tick, plus scheduling latency. */
    while (!app_control_calc_rms_report(&rms_r, (report_number + 1) % 6 == 0)) {
      vTaskDelay(1);
    }

    ++report_number;
  }
}

void app_main(void) {
  ESP_LOGI(TAG, "Starting Digital Control Loop Architecture (ESP32-S3)");

  // Configure MCP4922 (single chip)
  gpio_num_t cs_pins[NUM_CHIPS] = {CONFIG_MCP4922_CS1_PIN};

  mcp4922_config_t dac_config = {.host_id = SPI2_HOST,
                                 .mosi_io_num = CONFIG_MCP4922_MOSI_PIN,
                                 .sck_io_num = CONFIG_MCP4922_SCK_PIN,
                                 .ldac_io_num = CONFIG_MCP4922_LDAC_PIN,
                                 .num_chips = NUM_CHIPS,
                                 .cs_pins = cs_pins,
                                 .gain_2x = false,
                                 .vref_buffered = true};

  esp_err_t ret = mcp4922_init(&dac_config, &dac_ctx);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to initialize MCP4922");
    return;
  }

  // Hold every output at bipolar zero throughout startup and calibration.
  uint16_t startup_values[NUM_CHIPS * 2];
  for (unsigned i = 0; i < NUM_CHIPS * 2; ++i) {
    startup_values[i] = app_control_voltage_to_dac(0.0f);
  }
  ESP_ERROR_CHECK(mcp4922_write_channels(&dac_ctx, startup_values));

  // Lê os dados de calibração na flash, se houver. Caso contrário, devolve
  // false e usa a calibração padrão. (A calibração padrão é usada apenas em
  // versões antigas do ESP32. Para o ESP32-S3 o dados de calibração sempre
  // estarão lá.)
  do_calibration =
      init_adc_calibration(ADC_UNIT_1, ADC_ATTENUATION, &adc_cali_handle);

  // Popula o LUT de calibração para acesso em O(1) sem Mutex
  ESP_LOGI(TAG, "Pre-computing ADC Calibration LUT...");
  for (int i = 0; i < 4096; i++) {
    int mv = 0;
    if (do_calibration) {
      adc_cali_raw_to_voltage(adc_cali_handle, i, &mv);
    } else {
      mv = (i * 3300) / 4095;
    }
    adc_cali_lut[i] = mv / 1000.0f; // Armazena diretamente em Volts
  }

#if CALIB_IS_ON
  app_polarity_run(&dac_ctx, adc_cali_lut, CALIB_DAC_STEP_CODES);
  return;
#endif

  app_control_init();
  ESP_LOGI(TAG,
           "Control gains: PR Kp=%.3g Kr60=%.3g Kr120=%.3g Kr180=%.3g "
           "Kr300=%.3g Kr420=%.3g; PID Kp=0 Ki=%.3g Kd=0; "
           "phase=R; FIR=off; normal limit=%.3f Vsoft",
           (double)APP_CONTROL_KP, (double)APP_CONTROL_KR60,
           (double)APP_CONTROL_KR120, (double)APP_CONTROL_KR180,
           (double)APP_CONTROL_KR300, (double)APP_CONTROL_KR420,
           (double)APP_CONTROL_KI,
           (double)(CONFIG_APP_CONTROL_LIMIT_MV / 1000.0f));
#if TEST_IS_ON
  test_sine_lut_init();
  ESP_LOGW(TAG,
           "DAC test mode enabled: outputting single-phase 60 Hz sine wave");
#endif

  // All flash access and temporary oneshot ownership end before DMA starts.
  ESP_ERROR_CHECK(app_offsets_init(adc_cali_lut, &phase_offset_r));

  // Create Tasks
  xTaskCreatePinnedToCore(rms_calc_task, "rms_calc", 8192, NULL, 5, NULL,
                          0);            // Core 0
  app_diagnostics_init(report_adc_rate); // Reporter proprio no Core 0
  xTaskCreatePinnedToCore(control_loop_task, "control_loop", 8192, NULL,
                          configMAX_PRIORITIES - 1, &control_task_handle,
                          1); // Core 1
}
