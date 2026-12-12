#include "app_identify.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static bool near(float a, float b, float tol) {
  return fabsf(a - b) <= tol;
}

static void test_stats(void) {
  const float odd[] = {5.0f, 1.0f, 3.0f, 4.0f, 2.0f};
  app_identify_stats_t st;
  assert(app_identify_compute_stats(odd, 5, &st));
  assert(st.count == 5);
  assert(near(st.mean, 3.0f, 1e-5f));
  assert(near(st.median, 3.0f, 1e-5f));
  assert(near(st.min, 1.0f, 1e-5f));
  assert(near(st.max, 5.0f, 1e-5f));

  const float even_with_nan[] = {10.0f, NAN, 2.0f, 4.0f, INFINITY, 8.0f};
  assert(app_identify_compute_stats(even_with_nan, 6, &st));
  assert(st.count == 4);
  assert(near(st.mean, 6.0f, 1e-5f));
  assert(near(st.median, 6.0f, 1e-5f));
  assert(near(st.min, 2.0f, 1e-5f));
  assert(near(st.max, 10.0f, 1e-5f));

  assert(!app_identify_compute_stats(odd, 0, &st));
  assert(!app_identify_compute_stats(NULL, 5, &st));
}

static void test_k_total_and_dac_step(void) {
  const float dv_dac = app_identify_dac_step_volts(128U, 3.36f);
  assert(near(dv_dac, 0.105f, 1e-5f));

  float k = 0.0f;
  // Negative feedback: DAC increases, ADC decreases.
  assert(app_identify_compute_k_total(-0.05418f, dv_dac, &k));
  assert(near(k, 0.516f, 1e-4f));

  // Invalid inputs rejected.
  assert(!app_identify_compute_k_total(-0.05f, 0.0f, &k));
  assert(!app_identify_compute_k_total(NAN, dv_dac, &k));
}

static void test_adc_conv_time(void) {
  // ESP32-S3 14.4 kHz config: APB=80 MHz, CLKM=22 + 4/27 + 1 = 625/27
  // DIGADC_CLK = 3.456 MHz -> 25 / 3.456 MHz = 7.233796 us
  float t_adc = 0.0f;
  assert(app_identify_adc_conv_time_us(80000000U, 22U, 4U, 27U, 1U, &t_adc));
  assert(near(t_adc, 7.2338f, 1e-3f));

  assert(app_identify_adc_conv_time_us(80000000U, 22U, 4U, 27U, 2U, &t_adc));
  assert(near(t_adc, 14.4676f, 1e-3f));

  assert(!app_identify_adc_conv_time_us(80000000U, 22U, 4U, 0U, 1U, &t_adc));
  assert(!app_identify_adc_conv_time_us(80000000U, 22U, 4U, 27U, 0U, &t_adc));
}

static void test_second_order_step_fit(void) {
  // Exact overdamped 2nd-order step response (cap01_modelagem.tex Eq. 415):
  // tau_in = 33.0 us, tau_2 = 18.0 us, window = 360 us, bin = 2 us (180 bins).
  const float tau_in = 33.0f;
  const float tau_2 = 18.0f;
  const float dt = 2.0f;
  const size_t n = 180;
  float y[180];
  uint16_t cnt[180];

  for (size_t i = 0; i < n; ++i) {
    const float t = ((float)i + 0.5f) * dt;
    y[i] = 1.0f - (tau_in * expf(-t / tau_in) - tau_2 * expf(-t / tau_2)) /
                      (tau_in - tau_2);
    cnt[i] = 10U;
  }

  app_identify_step_fit_t fit;
  assert(app_identify_analyze_step_response(y, cnt, n, dt, 33.0f, &fit));
  assert(fit.valid);
  assert(!fit.moments_clamped);
  // I1 = tau_in + tau_2 = 51.0 us (small finite-window truncation < 0.1 us).
  assert(near(fit.i1_us, 51.0f, 0.25f));
  assert(near(fit.tau_in_us, tau_in, 0.8f));
  assert(near(fit.tau2_us, tau_2, 0.8f));
  // t_63.2% for (33, 18) is ~53.7 us, close to tau_in + tau_2.
  assert(fit.t63_us > 50.0f && fit.t63_us < 56.0f);

  // Drop several bins to verify linear interpolation recovery.
  cnt[0] = 0;
  cnt[5] = 0;
  cnt[25] = 0;
  cnt[26] = 0;
  assert(app_identify_analyze_step_response(y, cnt, n, dt, 33.0f, &fit));
  assert(fit.valid);
  assert(near(fit.tau_in_us, tau_in, 1.0f));
  assert(near(fit.tau2_us, tau_2, 1.0f));
}

static void test_equal_poles_clamping(void) {
  // Critically damped (tau_in == tau_2 == 25 us): y(t) = 1 - (1 + t/tau)*e^(-t/tau)
  const float tau = 25.0f;
  const float dt = 2.0f;
  const size_t n = 180;
  float y[180];
  uint16_t cnt[180];

  for (size_t i = 0; i < n; ++i) {
    const float t = ((float)i + 0.5f) * dt;
    y[i] = 1.0f - (1.0f + t / tau) * expf(-t / tau);
    cnt[i] = 5U;
  }

  app_identify_step_fit_t fit;
  assert(app_identify_analyze_step_response(y, cnt, n, dt, 33.0f, &fit));
  assert(fit.valid);
  assert(near(fit.i1_us, 50.0f, 0.3f));
  assert(near(fit.tau_in_us, 25.0f, 1.5f));
  assert(near(fit.tau2_us, 25.0f, 1.5f));
}

static void test_nlls_fit_and_outliers(void) {
  const float tau_in = 33.0f;
  const float tau_2 = 18.0f;
  const float dt = 2.0f;
  const size_t n = 160;
  float y[160];
  uint16_t cnt[160];

  for (size_t i = 0; i < n; ++i) {
    const float t = ((float)i + 0.5f) * dt;
    y[i] = 1.0f - (tau_in * expf(-t / tau_in) - tau_2 * expf(-t / tau_2)) /
                      (tau_in - tau_2);
    cnt[i] = 10U;
  }

  app_identify_nlls_fit_t nlls;
  assert(app_identify_fit_nlls(y, cnt, n, dt, tau_in, &nlls));
  assert(nlls.valid);
  assert(nlls.bins_used == n);
  assert(near(nlls.tau_in_us, tau_in, 1e-5f));
  assert(near(nlls.tau2_us, tau_2, 0.05f));
  assert(nlls.rmse < 1e-3f);

  // Inject severe outliers (like PCB spikes reaching y=2.5) and missing bins.
  y[10] = 2.50f;
  y[40] = 2.54f;
  y[70] = -1.20f;
  y[110] = 2.10f;
  cnt[15] = 0;
  cnt[50] = 0;
  assert(app_identify_fit_nlls(y, cnt, n, dt, tau_in, &nlls));
  assert(nlls.valid);
  assert(nlls.bins_used == n - 6U);
  assert(near(nlls.tau_in_us, tau_in, 1e-5f));
  assert(near(nlls.tau2_us, tau_2, 0.05f));

  // Critically damped equal poles (tau_in == tau_2 == 25 us).
  for (size_t i = 0; i < n; ++i) {
    const float t = ((float)i + 0.5f) * dt;
    y[i] = 1.0f - (1.0f + t / 25.0f) * expf(-t / 25.0f);
    cnt[i] = 8U;
  }
  assert(app_identify_fit_nlls(y, cnt, n, dt, 25.0f, &nlls));
  assert(nlls.valid);
  assert(near(nlls.tau_in_us, 25.0f, 1e-5f));
  assert(near(nlls.tau2_us, 25.0f, 0.05f));

  // Fast secondary pole (tau_in = 33 us, tau_2 = 5 us).
  for (size_t i = 0; i < n; ++i) {
    const float t = ((float)i + 0.5f) * dt;
    y[i] = 1.0f - (33.0f * expf(-t / 33.0f) - 5.0f * expf(-t / 5.0f)) / 28.0f;
    cnt[i] = 10U;
  }
  assert(app_identify_fit_nlls(y, cnt, n, dt, 33.0f, &nlls));
  assert(nlls.valid);
  assert(near(nlls.tau2_us, 5.0f, 0.05f));
}

int main(void) {
  test_stats();
  test_k_total_and_dac_step();
  test_adc_conv_time();
  test_second_order_step_fit();
  test_equal_poles_clamping();
  test_nlls_fit_and_outliers();
  printf("All bench identification unit tests passed!\n");
  return 0;
}
