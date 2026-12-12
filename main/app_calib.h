#pragma once

#include "driver/gpio.h"
#include "esp_adc/adc_continuous.h"
#include "esp_err.h"
#include "esp_mcp4922.h"
#include <stdbool.h>
#include <stdint.h>

// Startup polarity check takes precedence over TEST_IS_ON and offset
// calibration:
//   0: normal closed-loop (or TEST_IS_ON sine wave); GPIO4 low at boot runs
//      offset calibration followed by continuous bench identification
//   1: automatic polarity test (phase R)
#define CALIB_IS_ON 0
#define CALIB_DAC_STEP_CODES 128U

// Bench identification parameters (runs after GPIO4 offset calibration)
#define CALIB_ID_TD_GPIO GPIO_NUM_10
#define CALIB_ID_DAC_STEP_CODES 1024U
#define CALIB_ID_CYCLES 15U
#define CALIB_ID_SETTLE_MS 10U
#define CALIB_ID_STEADY_MS 100U
#define CALIB_ID_TAU_IN_NOM_US 33.0f
#define CALIB_ID_ETS_STEP_US 2U
#define CALIB_ID_ETS_WINDOW_US 320U
#define CALIB_ID_ETS_SETTLE_US 1500U
#define CALIB_ID_ETS_SWEEPS 15U

#if CALIB_IS_ON != 0 && CALIB_IS_ON != 1
#error "CALIB_IS_ON must be either 0 or 1"
#endif

typedef struct {
  adc_continuous_handle_t adc_handle;
  mcp4922_context_t *dac_ctx;
  const float *adc_cali_lut;
  uint32_t adc_channel;
  void (*apply_target_frame_rate)(void);
} app_calib_offset_ctx_t;

/**
 * @brief Runs the compile-time startup polarity check (CALIB_IS_ON == 1).
 *
 * Call once from app_main() after DAC and ADC calibration LUT initialization.
 *
 * @return true if polarity test ran (closed-loop must not start);
 *         false when CALIB_IS_ON == 0 so normal operation proceeds.
 */
bool app_calib_run_startup_mode(mcp4922_context_t *dac_ctx,
                                const float *adc_cali_lut);

/**
 * @brief Runs startup GPIO4 offset calibration and continuous bench
 *        identification if GPIO4 was held low at boot.
 *
 * Sequence when requested:
 *  1. DAC neutral, GPIO48 LED blinks; wait for GPIO4 release (>= 1 s) so user
 *     can adjust the physical offset potentiometer.
 *  2. Wait for GPIO4 press (>= 1 s); LED turns solid on.
 *  3. Capture and commit phase R offset to NVS.
 *  4. Continuously run bench identification (K_total, t_lat, T_d + GPIO10
 *     pulse, t_63.2%, tau_in, tau_2) printing mean/median to the terminal
 *     until the user presses GPIO4 again.
 *  5. Turn off LED and return ESP_OK so closed-loop starts.
 */
esp_err_t app_calib_run_offset_if_requested(const app_calib_offset_ctx_t *ctx,
                                            float *phase_offset_r);

/**
 * @brief ISR hook called from adc_on_conv_done on Core 1.
 * @return true if calibration currently owns the ADC frame (caller should skip
 *         closed-loop diagnostics); false in normal closed-loop operation.
 */
bool app_calib_isr_on_conv_done(void);

/**
 * @brief ISR hook called from adc_on_pool_overflow on Core 1.
 * @return true if calibration currently owns the ADC pool; false otherwise.
 */
bool app_calib_isr_on_pool_overflow(void);
