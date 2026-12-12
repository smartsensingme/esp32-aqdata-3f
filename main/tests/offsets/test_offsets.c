#include "app_offsets.h"
#include "fakes.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static app_offset_record_t stored, pending;
static bool present, low, fail_commit, fail_init;
static unsigned commits;
static float lut[4096], raw[APP_OFFSET_SAMPLE_COUNT];

esp_err_t gpio_config(const gpio_config_t *cfg) {
  assert(cfg->pin_bit_mask == (1ULL << CONFIG_APP_OFFSET_CAL_GPIO) &&
         cfg->pull_up_en == GPIO_PULLUP_ENABLE);
  return ESP_OK;
}
int gpio_get_level(int pin) {
  assert(pin == CONFIG_APP_OFFSET_CAL_GPIO);
  return !low;
}
void vTaskDelay(unsigned ticks) { assert(ticks > 0); }
esp_err_t nvs_flash_init(void) { return fail_init ? ESP_FAIL : ESP_OK; }
esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *h) {
  assert(!strcmp(name, "adc_offsets"));
  (void)mode;
  *h = 1;
  return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *data,
                       size_t *len) {
  (void)h;
  assert(!strcmp(key, "calibration_v3"));
  if (!present)
    return ESP_ERR_NVS_NOT_FOUND;
  if (*len < sizeof stored)
    return ESP_ERR_NVS_INVALID_LENGTH;
  memcpy(data, &stored, sizeof stored);
  *len = sizeof stored;
  return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *data,
                       size_t len) {
  (void)h;
  assert(!strcmp(key, "calibration_v3") && len == sizeof pending);
  memcpy(&pending, data, len);
  return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) {
  (void)h;
  ++commits;
  if (fail_commit)
    return ESP_FAIL;
  stored = pending;
  present = true;
  return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
static void fill(void) {
  for (unsigned i = 0; i < APP_OFFSET_SAMPLE_COUNT; ++i) {
    raw[i] = 1.5f + (i % 2 ? 0.05f : -0.05f);
  }
}
int main(void) {
  float offset = 0.0f;
  assert(app_offsets_init(lut, &offset) == ESP_OK && commits == 0);
  assert(offset == 1.65f);
  low = true;
  assert(app_offsets_init(lut, &offset) == ESP_OK &&
         app_offsets_calibration_requested());
  fill();
  assert(app_offsets_commit_calibration(raw, &offset) == ESP_OK &&
         commits == 1);
  assert(!app_offsets_calibration_requested());
  assert(stored.version == 3 && stored.sample_count == 1440);
  assert(fabsf(offset - 1.5f) < 1e-4f);
  assert(fabsf(stored.raw.mean - 1.5f) < 1e-5f);
  assert(fabsf(stored.raw.rms - hypotf(1.5f, 0.05f)) < 1e-5f);
  assert(fabsf(stored.raw.standard_deviation - 0.05f) < 1e-5f);
  assert(fabsf(stored.raw.minimum - 1.45f) < 1e-5f);
  low = false;
  offset = 0.0f;
  assert(app_offsets_init(lut, &offset) == ESP_OK &&
         !app_offsets_calibration_requested());
  assert(fabsf(offset - 1.5f) < 1e-4f);
  const float previous = offset;
  fill();
  fail_commit = true;
  assert(app_offsets_commit_calibration(raw, &offset) == ESP_FAIL);
  assert(offset == previous && stored.offset == previous);
  fail_commit = false;
  raw[0] = NAN;
  assert(app_offsets_commit_calibration(raw, &offset) ==
         ESP_ERR_INVALID_RESPONSE);
  assert(commits == 2 && offset == previous);
  // A single rail spike is trimmed away and allowed; an all-rail capture is
  // still rejected because the trimmed mean itself is out of range.
  fill();
  raw[0] = 0.0f;
  assert(app_offsets_commit_calibration(raw, &offset) == ESP_OK &&
         fabsf(offset - 1.5f) < 1e-4f);
  for (unsigned i = 0; i < APP_OFFSET_SAMPLE_COUNT; ++i)
    raw[i] = 0.0f;
  assert(app_offsets_commit_calibration(raw, &offset) ==
         ESP_ERR_INVALID_RESPONSE);
  fill();
  // Outliers affect full statistics; trimmed mean still estimates the zero.
  for (unsigned i = 0; i < 100; ++i)
    raw[i] = 0.1f;
  for (unsigned i = APP_OFFSET_SAMPLE_COUNT - 100; i < APP_OFFSET_SAMPLE_COUNT;
       ++i)
    raw[i] = 3.0f;
  assert(app_offsets_commit_calibration(raw, &offset) == ESP_OK);
  assert(fabsf(offset - 1.5f) < 1e-4f && stored.raw.standard_deviation > 0.1f);
  present = false;
  assert(app_offsets_init(lut, &offset) == ESP_OK && offset == 1.65f);
  present = true;
  stored.version = 2;
  assert(app_offsets_init(lut, &offset) == ESP_OK && offset == 1.65f);
  stored.version = 3;
  stored.offset = NAN;
  assert(app_offsets_init(lut, &offset) == ESP_OK && offset == 1.65f);
  fail_init = true;
  assert(app_offsets_init(lut, &offset) == ESP_FAIL);
  puts("Single-phase ADC offset statistics, persistence and defaults passed");
}
