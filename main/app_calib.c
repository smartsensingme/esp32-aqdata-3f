#include "app_calib.h"

#include "app_control.h"
#include "app_diagnostics.h"
#include "app_identify.h"
#include "app_offsets.h"
#include "app_polarity.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "app_calib";

/* External calibration LED is active-low (GPIO48 sinks current). */
#define OFFSET_LED_ON_LEVEL 0
#define OFFSET_LED_OFF_LEVEL 1
#define CALIB_DAC_CHANNELS 2U

_Static_assert(CALIB_DAC_STEP_CODES > 0 &&
                   CALIB_DAC_STEP_CODES <= DAC_MAX_CODE - DAC_NEUTRAL_CODE,
               "Polarity step must fit above the DAC midpoint");
_Static_assert(CALIB_ID_DAC_STEP_CODES > 0 &&
                   CALIB_ID_DAC_STEP_CODES <= DAC_MAX_CODE - DAC_NEUTRAL_CODE,
               "Identification step must fit above the DAC midpoint");

typedef enum {
  DMA_OWNER_CLOSED_LOOP = 0,
  DMA_OWNER_OFFSET = 1,
  DMA_OWNER_IDENTIFY = 2,
} calib_dma_owner_t;

// Calibration owner and ADC ISR are both on Core 1.
static DRAM_ATTR volatile calib_dma_owner_t s_dma_owner = DMA_OWNER_CLOSED_LOOP;
static DRAM_ATTR volatile bool offset_dma_overflow = false;

bool IRAM_ATTR app_calib_isr_on_conv_done(void) {
  const calib_dma_owner_t owner = s_dma_owner;
  if (owner == DMA_OWNER_CLOSED_LOOP) {
    return false;
  }
  if (owner == DMA_OWNER_IDENTIFY) {
    app_identify_isr_on_conv_done();
  }
  return true;
}

bool IRAM_ATTR app_calib_isr_on_pool_overflow(void) {
  const calib_dma_owner_t owner = s_dma_owner;
  if (owner == DMA_OWNER_CLOSED_LOOP) {
    return false;
  }
  if (owner == DMA_OWNER_OFFSET) {
    offset_dma_overflow = true;
  } else if (owner == DMA_OWNER_IDENTIFY) {
    app_identify_isr_on_pool_overflow();
  }
  return true;
}

bool app_calib_run_startup_mode(mcp4922_context_t *dac_ctx,
                                const float *adc_cali_lut) {
#if CALIB_IS_ON == 1
  app_polarity_run(dac_ctx, adc_cali_lut, CALIB_DAC_STEP_CODES);
  return true;
#else
  (void)dac_ctx;
  (void)adc_cali_lut;
  return false;
#endif
}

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
static esp_err_t calibrate_offsets_dma(const app_calib_offset_ctx_t *ctx,
                                       float *phase_offset_r) {
  float *raw_samples =
      heap_caps_malloc(APP_OFFSET_SAMPLE_COUNT * sizeof(float),
                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!raw_samples)
    return ESP_ERR_NO_MEM;
  uint16_t neutral[CALIB_DAC_CHANNELS] = {DAC_NEUTRAL_CODE, DAC_NEUTRAL_CODE};
  const unsigned discard_frames =
      144000U; // 10 s at operating workload before zero capture
  bool dac_failed = false;
  bool adc_running = false;
  const char *failure = "none";
  unsigned max_pending = 0;
  unsigned rail_hits = 0;
  offset_dma_overflow = false;
  s_dma_owner = DMA_OWNER_OFFSET;
  ESP_LOGW(TAG,
           "Calibrating offset: 10 x 1 s settling blocks + 100 ms contiguous "
           "capture; ADC/SPI active, controller bypassed; channel=R");
  esp_err_t result = adc_continuous_start(ctx->adc_handle);
  if (result != ESP_OK) {
    s_dma_owner = DMA_OWNER_CLOSED_LOOP;
    free(raw_samples);
    return result;
  }
  adc_running = true;
  ctx->apply_target_frame_rate();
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
    uint8_t buffer[SOC_ADC_DIGI_RESULT_BYTES];
    uint32_t collected = 0;
    while (collected < sizeof(buffer)) {
      uint32_t got = 0;
      result = adc_continuous_read(ctx->adc_handle, buffer + collected,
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
    if (ch != ctx->adc_channel) {
      failure = "unexpected ADC channel";
      result = ESP_ERR_INVALID_RESPONSE;
      break;
    }
    if (raw == 0 || raw == 4095) {
      ++rail_hits;
    }
    if (frame >= discard_frames) {
      raw_samples[frame - discard_frames] = ctx->adc_cali_lut[raw];
    }
    // Preserve analog SPI activity, without calculating unused PR/PID actions.
    result = mcp4922_ll_write_channels(ctx->dac_ctx, neutral);
    if (result != ESP_OK) {
      dac_failed = true;
      failure = "DAC transaction";
      break;
    }
    // Only settling may be interrupted. Never pause/drop frames inside the
    // final capture, and never sleep with acquisition accumulating a backlog.
    if (frame + 1U < discard_frames &&
        (frame + 1U) % APP_CONTROL_FRAME_RATE_HZ == 0) {
      result = adc_continuous_stop(ctx->adc_handle);
      if (result != ESP_OK) {
        failure = "ADC settling stop";
        break;
      }
      adc_running = false;
      (void)ulTaskNotifyTake(pdTRUE, 0);
      result = adc_continuous_flush_pool(ctx->adc_handle);
      if (result != ESP_OK) {
        failure = "ADC settling flush";
        break;
      }
      vTaskDelay(1); // IDLE1 can execute; taskYIELD would not ensure that.
      result = adc_continuous_start(ctx->adc_handle);
      if (result != ESP_OK) {
        failure = "ADC settling restart";
        break;
      }
      adc_running = true;
      ctx->apply_target_frame_rate();
    }
  }
  const esp_err_t stop =
      adc_running ? adc_continuous_stop(ctx->adc_handle) : ESP_OK;
  s_dma_owner = DMA_OWNER_CLOSED_LOOP;
  if (result == ESP_OK && stop != ESP_OK) {
    failure = "ADC final stop";
    result = stop;
  }
  (void)ulTaskNotifyTake(pdTRUE, 0);
  if (result == ESP_OK)
    result = adc_continuous_flush_pool(ctx->adc_handle);
  if (result == ESP_OK && offset_dma_overflow) {
    failure = "DMA pool overflow at capture end";
    result = ESP_ERR_INVALID_RESPONSE;
  }
  if (result != ESP_OK)
    ESP_LOGE(TAG,
             "Offset capture rejected: %s; max_pending=%u pool_overflow=%u; "
             "NVS unchanged",
             failure, max_pending, (unsigned)offset_dma_overflow);
  else {
    if (rail_hits > 0) {
      ESP_LOGW(TAG,
               "Offset capture saw %u rail samples (raw=0/4095); continuing "
               "with trimmed mean",
               rail_hits);
    }
    ESP_LOGI(TAG, "Offset capture completed; max_pending=%u; ADC stopped",
             max_pending);
  }
  if (result == ESP_OK)
    result = app_offsets_commit_calibration(raw_samples, phase_offset_r);
  free(raw_samples);
  if (dac_failed)
    ESP_LOGE(TAG, "Calibration DAC fault; context retained, reset required");
  if (result == ESP_OK) {
    app_control_init();
  }
  return result;
}

esp_err_t app_calib_run_offset_if_requested(const app_calib_offset_ctx_t *ctx,
                                            float *phase_offset_r) {
  if (!app_offsets_calibration_requested()) {
    return ESP_OK;
  }
  if (ctx == NULL || ctx->adc_handle == NULL || ctx->dac_ctx == NULL ||
      ctx->adc_cali_lut == NULL || ctx->apply_target_frame_rate == NULL ||
      phase_offset_r == NULL) {
    return ESP_ERR_INVALID_ARG;
  }

  esp_err_t calibration = wait_offset_adjustment();
  if (calibration == ESP_OK) {
    calibration = calibrate_offsets_dma(ctx, phase_offset_r);
  }
  if (calibration != ESP_OK) {
    ESP_LOGE(TAG, "DMA calibration failed: %s; control stopped",
             esp_err_to_name(calibration));
    return calibration;
  }

  // Offset is safely persisted in NVS. Now run continuous bench identification
  // until the user presses GPIO4 again to proceed into closed-loop.
  const app_identify_config_t id_cfg = {
      .adc_handle = ctx->adc_handle,
      .dac_ctx = ctx->dac_ctx,
      .adc_cali_lut = ctx->adc_cali_lut,
      .adc_channel = ctx->adc_channel,
      .phase_offset_r = *phase_offset_r,
      .apply_target_frame_rate = ctx->apply_target_frame_rate,
      .exit_button_gpio = (gpio_num_t)CONFIG_APP_OFFSET_CAL_GPIO,
      .td_gpio = CALIB_ID_TD_GPIO,
      .dac_step_codes = CALIB_ID_DAC_STEP_CODES,
      .cycles = CALIB_ID_CYCLES,
      .settle_ms = CALIB_ID_SETTLE_MS,
      .steady_ms = CALIB_ID_STEADY_MS,
      .tau_in_nom_us = CALIB_ID_TAU_IN_NOM_US,
      .ets_step_us = CALIB_ID_ETS_STEP_US,
      .ets_window_us = CALIB_ID_ETS_WINDOW_US,
      .ets_settle_us = CALIB_ID_ETS_SETTLE_US,
      .ets_sweeps = CALIB_ID_ETS_SWEEPS,
  };

  s_dma_owner = DMA_OWNER_IDENTIFY;
  calibration = app_identify_run_until_button(&id_cfg);
  s_dma_owner = DMA_OWNER_CLOSED_LOOP;
  if (calibration != ESP_OK) {
    ESP_LOGE(TAG, "Bench identification failed: %s; control stopped",
             esp_err_to_name(calibration));
    return calibration;
  }

  return gpio_set_level(GPIO_NUM_48, OFFSET_LED_OFF_LEVEL);
}
