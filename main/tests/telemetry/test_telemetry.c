#include "app_control.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

static atomic_bool stop;

static void check_rms(void) {
  float r = -1.0f;
  assert(app_control_calc_rms(&r));
  assert(fabsf(r - 3.38539043f) < 0.002f);
}

static void *producer(void *unused) {
  (void)unused;
  while (!atomic_load_explicit(&stop, memory_order_relaxed))
    app_control_store_telemetry(0);
  return NULL;
}

int main(void) {
  float untouched = -1.0f;
  assert(!app_control_calc_rms(&untouched));
  assert(untouched == -1.0f);
  assert(!app_control_store_telemetry(0));

  assert(app_control_request_capture());
  assert(!app_control_request_capture());
  for (unsigned i = 0; i < RMS_BUFFER_SIZE - 1; ++i)
    assert(!app_control_store_telemetry(0));
  assert(!app_control_calc_rms(NULL));
  assert(app_control_store_telemetry(0));
  assert(!app_control_request_capture());

  /* A ready buffer must remain intact until the consumer releases it. */
  for (unsigned i = 0; i < RMS_BUFFER_SIZE; ++i)
    assert(!app_control_store_telemetry(2048));
  check_rms();
  assert(!app_control_calc_rms(NULL));

  /* Exercise request/completion handoffs with concurrent producer/consumer. */
  pthread_t thread;
  assert(pthread_create(&thread, NULL, producer, NULL) == 0);
  for (unsigned capture = 0; capture < 500; ++capture) {
    assert(app_control_request_capture());
    float r;
    while (!app_control_calc_rms(&r))
      sched_yield();
    assert(fabsf(r - 3.38539043f) < 0.002f);
  }
  atomic_store_explicit(&stop, true, memory_order_relaxed);
  assert(pthread_join(thread, NULL) == 0);
  return 0;
}
