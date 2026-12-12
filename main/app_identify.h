#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef APP_IDENTIFY_HOST_TEST
#include "driver/gpio.h"
#include "esp_adc/adc_continuous.h"
#include "esp_err.h"
#include "esp_mcp4922.h"
#endif

typedef struct {
  float mean;
  float median;
  float min;
  float max;
  size_t count;
} app_identify_stats_t;

typedef struct {
  float t63_us;
  float tau2_fast_us;
  float i1_us;
  float i2_us2;
  float tau_in_us;
  float tau2_us;
  bool moments_clamped;
  bool valid;
} app_identify_step_fit_t;

typedef struct {
  float tau_in_us;
  float tau2_us;
  float rmse;
  size_t bins_used;
  bool valid;
} app_identify_nlls_fit_t;

/* Pure math/statistics helpers (unit-testable on host). */

/**
 * @brief Computes mean, median, min, and max of an array of finite floats.
 *
 * Non-finite entries are ignored. Does not modify the input array (uses a
 * bounded internal copy up to 64 elements; if count > 64, only the first 64
 * finite samples are used).
 */
bool app_identify_compute_stats(const float *values, size_t count,
                                app_identify_stats_t *out);

/**
 * @brief Computes theoretical DAC voltage step (V) from code delta and Vref.
 *
 * MCP4922 12-bit transfer: V_DAC = Vref * code / 4096.
 */
float app_identify_dac_step_volts(uint32_t step_codes, float vref_v);

/**
 * @brief Computes static plant gain K_total = |delta_v_adc / delta_v_dac|.
 *
 * Returns false if delta_v_dac is non-positive or inputs are non-finite.
 */
bool app_identify_compute_k_total(float delta_v_adc, float delta_v_dac,
                                  float *out_k_total);

/**
 * @brief Computes ESP32-S3 SAR ADC conversion time (us) from register values.
 *
 * ESP32-S3 TRM Section 39.3.7.1: 25 cycles of DIGADC_SARCLK per conversion,
 * where DIGADC_CLK = source_freq_hz / (div_num + div_a / div_b + 1) and
 * DIGADC_SARCLK = DIGADC_CLK / sar_clk_div.
 */
bool app_identify_adc_conv_time_us(uint32_t source_freq_hz, uint32_t div_num,
                                   uint32_t div_a, uint32_t div_b,
                                   uint32_t sar_clk_div, float *out_t_adc_us);

/**
 * @brief Extracts t_63.2%, fast tau_2, and simultaneous (tau_in, tau_2) via
 *        the Method of Moments from a uniformly binned normalized step curve.
 *
 * Bin i corresponds to time t_i = (i + 0.5) * bin_dt_us. Bins with counts[i]==0
 * are linearly interpolated from neighboring valid bins before analysis.
 */
bool app_identify_analyze_step_response(const float *y_bins,
                                        const uint16_t *bin_counts,
                                        size_t num_bins, float bin_dt_us,
                                        float tau_in_nom_us,
                                        app_identify_step_fit_t *out);

/**
 * @brief Extracts tau_2 > 0 via 1D Nonlinear Least Squares (Huber loss + bin
 *        outlier rejection) with known fixed tau_in_us from a uniformly binned
 *        normalized step response curve.
 *
 * Uses only measured bins (bin_counts[i] > 0) within valid normalized bounds.
 * Intended to run outside the real-time acquisition loop (between batteries).
 */
bool app_identify_fit_nlls(const float *y_bins, const uint16_t *bin_counts,
                           size_t num_bins, float bin_dt_us, float tau_in_us,
                           app_identify_nlls_fit_t *out);

#ifndef APP_IDENTIFY_HOST_TEST

typedef struct {
  adc_continuous_handle_t adc_handle;
  mcp4922_context_t *dac_ctx;
  const float *adc_cali_lut;
  uint32_t adc_channel;
  float phase_offset_r;
  void (*apply_target_frame_rate)(void);
  gpio_num_t exit_button_gpio;
  gpio_num_t td_gpio;
  uint32_t dac_step_codes;
  uint32_t cycles;
  uint32_t settle_ms;
  uint32_t steady_ms;
  float tau_in_nom_us;
  uint32_t ets_step_us;
  uint32_t ets_window_us;
  uint32_t ets_settle_us;
  uint32_t ets_sweeps;
} app_identify_config_t;

/**
 * @brief ISR hook invoked by app_calib when bench identification owns the ADC.
 */
void app_identify_isr_on_conv_done(void);

/**
 * @brief ISR hook invoked by app_calib on DMA pool overflow during bench ID.
 */
void app_identify_isr_on_pool_overflow(void);

/**
 * @brief Runs continuous bench identification on Core 1 using an existing
 *        stopped ADC continuous handle and an exclusively acquired DAC bus.
 *
 * Repeats batteries of Phase 1 (K_total, t_lat, T_d + td_gpio pulse) and
 * Phase 2 (ETS for t_63.2%, tau_2_fast, and Method-of-Moments tau_in/tau_2),
 * printing mean/median summaries after each battery, until exit_button_gpio
 * is released (if still held) and pressed again. Restores DAC to neutral and
 * stops/flushes the ADC before returning ESP_OK.
 */
esp_err_t app_identify_run_until_button(const app_identify_config_t *cfg);

#endif
