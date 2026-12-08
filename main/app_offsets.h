#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#define APP_OFFSET_SAMPLE_COUNT 1440U
#define APP_OFFSET_DEFAULT_V 1.65f

/* Population statistics in volts, computed after stopping DMA. */
typedef struct {
  float mean, rms, standard_deviation, minimum, maximum;
} app_offset_signal_report_t;
/* NVS calibration_v3 blob: native little-endian uint32/IEEE float, version=3,
 * sample count, phase R offset, then raw ADC report for phase R.
 * All fields are persisted in ONE blob. Older records are ignored;
 * missing/invalid v3 uses defaults.
 */
typedef struct {
  uint32_t version, sample_count;
  float offset;
  app_offset_signal_report_t raw;
} app_offset_record_t;

/* Boot-only: load v3/default and debounce active-low calibration GPIO.
 * No acquisition or NVS writes. DAC must already be neutral. */
esp_err_t app_offsets_init(const float *adc_voltage_lut, float *offset);
bool app_offsets_calibration_requested(void);
/* Phase R, zero primary current, ADC stopped. Validates samples, computes/logs
 * full-population statistics, sorts samples in place and uses a 10%-per-tail
 * trimmed mean as the offset. Writes one versioned NVS blob; RAM offset
 * changes only after successful commit.
 * No call from a periodic loop; caller owns buffer through return.
 */
esp_err_t
app_offsets_commit_calibration(float raw[APP_OFFSET_SAMPLE_COUNT],
                               float *offset);
