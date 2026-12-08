#include "app_control.h"
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
static char log_text[8192];
void test_log(const char *format, ...) {
  size_t used = strlen(log_text);
  va_list args;
  va_start(args, format);
  vsnprintf(log_text + used, sizeof(log_text) - used, format, args);
  va_end(args);
}
int main(void) {
  assert(app_control_request_capture());
  for (unsigned i = 0; i < RMS_BUFFER_SIZE; ++i) {
    const float adc_r = 1.68f + (i % 2 ? 0.05f : -0.05f);
    assert(app_control_store_sample(2048, &adc_r) ==
           (i + 1 == RMS_BUFFER_SIZE));
  }
  float current;
  assert(app_control_calc_rms_report(&current, true) && current == 0);
  float mean, rms, noise;
  const char *raw = strstr(log_text, "ADC R:");
  assert(raw && sscanf(raw, "ADC R: media=%f RMS=%f V; desvio_padrao=%f", &mean,
                       &rms, &noise) == 3);
  assert(fabsf(mean - 1.68f) < 1e-5f);
  assert(fabsf(rms - hypotf(1.68f, 0.05f)) < 1e-5f);
  assert(fabsf(noise - 50) < 0.01f);
  assert(!strstr(log_text, "FIR R"));
  assert(!strstr(log_text, "ADC S:"));
  assert(!strstr(log_text, "Compensacao estimada S:") &&
         !strstr(log_text, "Compensacao estimada T:"));
  const char *comp = strstr(log_text, "Compensacao estimada R:");
  assert(comp &&
         sscanf(comp, "Compensacao estimada R: Icomp_mean=%f Icomp_rms=%f A",
                &mean, &rms) == 2);
  assert(mean == 0 && rms == 0);
  const char *dac = strstr(log_text, "DAC R (estimado):");
  assert(dac &&
         sscanf(dac, "DAC R (estimado): media=%f RMS=%f V", &mean, &rms) == 2);
  assert(fabsf(mean - DAC_REFERENCE_V * 0.5f) < 1e-5f);
  log_text[0] = '\0';
  const float nominal = 1.68f;
  assert(app_control_request_capture());
  for (unsigned i = 0; i < RMS_BUFFER_SIZE; ++i)
    (void)app_control_store_sample(2592, &nominal);
  assert(app_control_calc_rms(&current));
  assert(!strstr(log_text, "ADC R:") && !strstr(log_text, "DAC R"));
  comp = strstr(log_text, "Compensacao estimada R:");
  assert(comp &&
         sscanf(comp, "Compensacao estimada R: Icomp_mean=%f Icomp_rms=%f A",
                &mean, &rms) == 2);
  assert(fabsf(mean - app_control_dac_to_primary_current(2592)) < 1e-5f);
  assert(fabsf(mean - rms) < 1e-5f);
  // Verify the AC-only field independently from DC and total RMS.
  log_text[0] = '\0';
  assert(app_control_request_capture());
  for (unsigned i = 0; i < RMS_BUFFER_SIZE; ++i) {
    (void)app_control_store_sample(i % 2 ? 2560 : 2304, &nominal);
  }
  assert(app_control_calc_rms(&current));
  comp = strstr(log_text, "Compensacao estimada R:");
  float ac;
  assert(comp && sscanf(comp,
                        "Compensacao estimada R: Icomp_mean=%f Icomp_rms=%f A; "
                        "Icomp_ac_rms=%f A",
                        &mean, &rms, &ac) == 3);
  const float low = app_control_dac_to_primary_current(2304);
  const float high = app_control_dac_to_primary_current(2560);
  assert(fabsf(mean - (high + low) * 0.5f) < 1e-5f);
  assert(fabsf(ac - (high - low) * 0.5f) < 1e-5f);
  assert(fabsf(rms - hypotf(mean, ac)) < 1e-5f);
  puts("Single-phase ADC/current/DAC capture and reporting passed");
}
