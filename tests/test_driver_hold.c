#include <gst/check/gstcheck.h>
#include <pthread.h>
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "mock_libuvc.h"

/* Hold a native call until AFTER NULL and destruction. The watchdog only
 * releases a broken implementation, so it can report the actual Stop time. */
static GMutex lock;
static GCond changed;
static int attempts, exits, pictures, hold_at, finished;
static gboolean held, released, watchdog, refuse, discovery;
static int lookups;
static gboolean reuse_address;
static _Thread_local gboolean watch_wait;
static gboolean watch_lookup;
static int waiting, returned;

static void signal_change(void) {
  g_cond_broadcast(&changed);
  g_mutex_unlock(&lock);
}

/* Find the second start at its wait, not by sleeping and hoping it ran.
 * For different selectors the collision is only visible after lookup. */
int __real_pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
int __wrap_pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                                  const struct timespec *until) {
  if (watch_wait) {
    watch_wait = FALSE;
    g_mutex_lock(&lock);
    waiting = TRUE;
    signal_change();
  }
  return __real_pthread_cond_timedwait(cond, mutex, until);
}

/* uvc_exit returns before the reservation can be released. Wait for the
 * held thread itself, not a guessed delay after the close. */
static void worker_finished(gpointer unused) {
  (void) unused;
  g_mutex_lock(&lock);
  finished++;
  signal_change();
}
static GPrivate witness = G_PRIVATE_INIT(worker_finished);

static gboolean driver(void) {
  g_mutex_lock(&lock);
  gboolean fail_open = FALSE;
  if (++attempts == hold_at) {
    g_private_set(&witness, &finished);
    held = TRUE;
    g_cond_broadcast(&changed);
    gint64 end = g_get_monotonic_time() + 6 * G_TIME_SPAN_SECOND;
    while (!released && g_cond_wait_until(&changed, &lock, end)) {}
    watchdog = !released;
    fail_open = refuse;
  }
  g_mutex_unlock(&lock);
  return fail_open;
}

uvc_error_t __real_uvc_open(uvc_device_t *, uvc_device_handle_t **);
uvc_error_t __wrap_uvc_open(uvc_device_t *dev, uvc_device_handle_t **handle) {
  if (!discovery && driver())
    return UVC_ERROR_BUSY;
  return __real_uvc_open(dev, handle);
}

uvc_error_t __real_uvc_get_device_list(uvc_context_t *, uvc_device_t ***);
uvc_error_t __wrap_uvc_get_device_list(uvc_context_t *ctx, uvc_device_t ***list) {
  if (!reuse_address)
    return __real_uvc_get_device_list(ctx, list);
  int n = g_atomic_int_add(&lookups, 1) + 1;
  if (n == 2) {
    mock_uvc_set_device_count(0);
    driver();
  } else if (n == 3) {
    mock_uvc_set_device_count(1);
    mock_uvc_set_device_descriptor(0, 0x5678, 0xabcd, "replacement", 1, 8);
    mock_uvc_set_frame_mode(MOCK_UVC_FRAME_VALID);
    mock_uvc_set_max_frames(0);
  }
  return __real_uvc_get_device_list(ctx, list);
}

uvc_error_t __real_uvc_find_devices(uvc_context_t *, uvc_device_t ***, int, int, const char *);
uvc_error_t __wrap_uvc_find_devices(uvc_context_t *ctx, uvc_device_t ***list,
                                    int v, int p, const char *sn) {
  if (watch_lookup)
    watch_wait = TRUE;
  if (discovery)
    driver();
  return __real_uvc_find_devices(ctx, list, v, p, sn);
}

void __real_uvc_exit(uvc_context_t *);
void __wrap_uvc_exit(uvc_context_t *ctx) {
  __real_uvc_exit(ctx);
  g_mutex_lock(&lock);
  exits++;
  signal_change();
}

static GstPadProbeReturn picture(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
  (void) pad; (void) info; (void) data;
  g_mutex_lock(&lock);
  pictures++;
  signal_change();
  return GST_PAD_PROBE_OK;
}

static gint reset(GstLibuvcH264Src *self) {
  (void) self;
  return 0;
}

static gint64 skip(GstLibuvcH264Src *self, gint attempt, guint seconds) {
  (void) self; (void) attempt; (void) seconds;
  return 0;
}

static GstElement *pipeline(gboolean ladder, guint budget) {
  GstElement *bin = gst_pipeline_new(NULL);
  GstElement *src = g_object_new(GST_TYPE_LIBUVC_H264_SRC, "index",
      discovery ? "serial:chosen" : "bus:1:8", "reconnect", ladder,
      "reset-settle-max-ms", budget, NULL);
  GstElement *sink = gst_element_factory_make("fakesink", NULL);
  fail_unless(sink != NULL);
  g_object_set(sink, "sync", FALSE, NULL);
  gst_bin_add_many(GST_BIN(bin), src, sink, NULL);
  fail_unless(gst_element_link(src, sink));
  gst_pad_add_probe(GST_BASE_SRC_PAD(src), GST_PAD_PROBE_TYPE_BUFFER, picture, NULL, NULL);
  return bin;
}

static void setup(void) {
  GstPlugin *core = gst_plugin_load_file(g_getenv("GST_COREELEMENTS_PLUGIN"), NULL);
  fail_unless(core != NULL);
  gst_object_unref(core);
  mock_uvc_reset();
  mock_uvc_set_device_count(2);
  mock_uvc_set_device_descriptor(0, 1, 2, "other", 1, 7);
  mock_uvc_set_device_descriptor(1, 1, 2, "chosen", 1, 8);
  mock_uvc_set_frame_mode(MOCK_UVC_FRAME_LOST);
  mock_uvc_set_max_frames(1);
  gst_libuvc_h264_src_set_reset_device_hook(reset);
  gst_libuvc_h264_src_set_reconnect_backoff_hook(skip);
  attempts = exits = pictures = finished = 0;
  held = released = watchdog = refuse = discovery = FALSE;
  lookups = 0;
  reuse_address = FALSE;
  watch_lookup = waiting = returned = FALSE;
  hold_at = 2;
}

static void wait_for(int *value, int minimum) {
  gint64 end = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
  g_mutex_lock(&lock);
  while (*value < minimum && g_cond_wait_until(&changed, &lock, end)) {}
  int actual = *value;
  g_mutex_unlock(&lock);
  fail_unless(actual >= minimum, "wanted %d, saw %d", minimum, actual);
}

static void finish(GstElement *bin) {
  fail_unless(gst_element_set_state(bin, GST_STATE_NULL) != GST_STATE_CHANGE_FAILURE);
  gst_object_unref(bin);
}

static void release_and_rejoin(void) {
  int before = pictures;
  int questions = mock_uvc_question_count();
  for (int i = 0; i < 3; i++) {
    GstBaseSrc *retry = g_object_new(GST_TYPE_LIBUVC_H264_SRC, "index",
        discovery ? "serial:chosen" : "bus:01:08", NULL);
    fail_if(GST_BASE_SRC_GET_CLASS(retry)->start(retry));
    gst_object_unref(retry);
  }
  g_mutex_lock(&lock);
  int calls = attempts;
  int pending = mock_uvc_init_count() - exits;
  released = TRUE;
  signal_change();
  wait_for(&finished, 1);
  fail_unless(exits == mock_uvc_init_count());
  fail_unless(calls == hold_at && pending == 1 && !watchdog);
  fail_unless(mock_uvc_question_count() == questions);
  fail_unless(mock_uvc_open_count() == mock_uvc_close_count());
  fail_unless(mock_uvc_device_lists_outstanding() == 0);
  fail_unless(mock_uvc_start_count() == before);
  g_print("late: calls=%d pending=%d questions=%d starts=%d exits=%d\n",
      calls, pending, questions, mock_uvc_start_count(), exits);

  mock_uvc_set_frame_mode(MOCK_UVC_FRAME_VALID);
  mock_uvc_set_max_frames(0);
  GstElement *back = pipeline(FALSE, 8000);
  fail_unless(gst_element_set_state(back, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
  wait_for(&pictures, before + 3);
  finish(back);
  fail_unless(mock_uvc_opened_device_index() == 1);
  fail_unless(mock_uvc_question_count() == questions + 1);
  fail_unless(mock_uvc_open_count() == mock_uvc_close_count());
  fail_unless(mock_uvc_init_count() == exits);
  g_print("rejoined camera 1: pictures=%d opens=%d closes=%d contexts=%d exits=%d\n",
      pictures - before, mock_uvc_open_count(), mock_uvc_close_count(),
      mock_uvc_init_count(), exits);
}

GST_START_TEST(test_driver_hold_stop) {
  refuse = __i__ == 1;
  discovery = __i__ == 2;
  GstElement *bin = pipeline(refuse, 8000);
  fail_unless(gst_element_set_state(bin, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
  wait_for(&held, TRUE);
  fail_unless(pictures == 1 && mock_uvc_question_count() == 1);
  gint64 start = g_get_monotonic_time();
  finish(bin);
  gint64 elapsed = g_get_monotonic_time() - start;
  g_print("Stop: case=%d elapsed_us=%" G_GINT64_FORMAT " questions=%d\n",
      __i__, elapsed, mock_uvc_question_count());
  fail_unless(elapsed < G_TIME_SPAN_SECOND, "Stop waited for the driver");
  release_and_rejoin();
}
GST_END_TEST;

GST_START_TEST(test_driver_hold_start) {
  hold_at = 1;
  GstElement *bin = pipeline(FALSE, 8000);
  gint64 start = g_get_monotonic_time();
  GstStateChangeReturn state = gst_element_set_state(bin, GST_STATE_PAUSED);
  gint64 elapsed = g_get_monotonic_time() - start;
  finish(bin);
  g_print("Start: elapsed_us=%" G_GINT64_FORMAT " questions=%d\n",
      elapsed, mock_uvc_question_count());
  fail_unless(state == GST_STATE_CHANGE_FAILURE && elapsed < 5 * G_TIME_SPAN_SECOND);
  fail_unless(held && mock_uvc_question_count() == 0);
  release_and_rejoin();
}
GST_END_TEST;

GST_START_TEST(test_driver_hold_deadline) {
  GstElement *bin = pipeline(FALSE, 300);
  fail_unless(gst_element_set_state(bin, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
  wait_for(&held, TRUE);
  GstBus *bus = gst_element_get_bus(bin);
  GstMessage *msg = gst_bus_timed_pop_filtered(bus, GST_SECOND, GST_MESSAGE_ERROR);
  gst_object_unref(bus);
  finish(bin);
  fail_unless(msg != NULL, "recovery ignored the remaining budget");
  g_autoptr(GError) error = NULL;
  gst_message_parse_error(msg, &error, NULL);
  fail_unless(g_error_matches(error, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_READ));
  gst_message_unref(msg);
  release_and_rejoin();
}
GST_END_TEST;

GST_START_TEST(test_driver_hold_resume) {
  GstElement *bin = pipeline(FALSE, 8000);
  fail_unless(gst_element_set_state(bin, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
  wait_for(&held, TRUE);
  mock_uvc_set_frame_mode(MOCK_UVC_FRAME_VALID);
  mock_uvc_set_max_frames(0);
  g_mutex_lock(&lock);
  released = TRUE;
  signal_change();
  wait_for(&pictures, 4);
  finish(bin);
  fail_unless(!watchdog && mock_uvc_question_count() == 2);
  fail_unless(mock_uvc_open_count() == 2 && mock_uvc_close_count() == 2);
  fail_unless(mock_uvc_init_count() == exits && mock_uvc_opened_device_index() == 1);
  g_print("within budget: pictures=%d opens=2 closes=2\n", pictures);
}
GST_END_TEST;

GST_START_TEST(test_driver_hold_address) {
  /* First open counts as attempt one. Hold the next list beyond the open
   * limit, but not the reset budget. Only a fresh Start may see list three. */
  reuse_address = TRUE;
  GstElement *bin = pipeline(FALSE, 8000);
  GstBus *bus = gst_element_get_bus(bin);
  fail_unless(gst_element_set_state(bin, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
  wait_for(&held, TRUE);
  GstMessage *msg = gst_bus_timed_pop_filtered(bus, 4200 * GST_MSECOND, GST_MESSAGE_ERROR);
  g_mutex_lock(&lock);
  released = TRUE;
  signal_change();
  wait_for(&finished, 1);
  if (!msg)
    msg = gst_bus_timed_pop_filtered(bus, GST_SECOND, GST_MESSAGE_ERROR);
  finish(bin);
  gst_object_unref(bus);
  g_print("address reuse: error=%d lists=%d camera=%d starts=%d buffers=%d\n",
      msg != NULL, lookups, mock_uvc_opened_device_index(), mock_uvc_start_count(), pictures);
  fail_unless(msg && !watchdog && lookups == 2 && mock_uvc_opened_device_index() == 1);
  g_autoptr(GError) error = NULL;
  gst_message_parse_error(msg, &error, NULL);
  gst_message_unref(msg);
  fail_unless(g_error_matches(error, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_READ));
  fail_unless(mock_uvc_start_count() == 1 && pictures == 1 && mock_uvc_question_count() == 1);
  fail_unless(mock_uvc_open_count() == 1 && mock_uvc_close_count() == 1);

  bin = pipeline(FALSE, 8000);
  fail_unless(gst_element_set_state(bin, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
  wait_for(&pictures, 4);
  finish(bin);
  fail_unless(lookups == 3 && mock_uvc_opened_device_index() == 0);
  fail_unless(mock_uvc_start_count() == 2 && mock_uvc_question_count() == 2);
  fail_unless(mock_uvc_open_count() == 2 && mock_uvc_close_count() == 2);
  fail_unless(mock_uvc_init_count() == exits && mock_uvc_device_lists_outstanding() == 0);
}
GST_END_TEST;

static gpointer start(gpointer data) {
  GstBaseSrc *src = data;
  return GINT_TO_POINTER(GST_BASE_SRC_GET_CLASS(src)->start(src));
}

static gpointer second_start(gpointer data) {
  watch_wait = !watch_lookup;
  gpointer result = start(data);
  g_mutex_lock(&lock);
  returned = TRUE;
  signal_change();
  return result;
}

GST_START_TEST(test_driver_hold_concurrent) {
  gboolean alias = __i__ == 2;
  gboolean cancel_second = __i__ == 3;
  gboolean cancel_first = __i__ == 4;
  GstBaseSrc *a = g_object_new(GST_TYPE_LIBUVC_H264_SRC, "index",
      __i__ == 0 ? "1" : "bus:1:8", NULL);
  GstBaseSrc *b = g_object_new(GST_TYPE_LIBUVC_H264_SRC, "index",
      __i__ == 0 ? "1" : alias ? "serial:chosen" : "bus:01:08", NULL);
  hold_at = 1;
  GThread *first = g_thread_new("first", start, a);
  wait_for(&held, TRUE);
  watch_lookup = alias;
  GThread *second = g_thread_new("second", second_start, b);
  gint64 end = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
  g_mutex_lock(&lock);
  while (!waiting && !returned && g_cond_wait_until(&changed, &lock, end)) {}
  gboolean queued = waiting && !returned && attempts == 1;
  g_mutex_unlock(&lock);

  if (cancel_first || cancel_second) {
    GstBaseSrc *cancel = cancel_first ? a : b;
    GST_BASE_SRC_GET_CLASS(cancel)->unlock(cancel);
    GST_BASE_SRC_GET_CLASS(cancel)->unlock_stop(cancel);
    wait_for(&returned, TRUE);
  }
  g_mutex_lock(&lock);
  int before = attempts;
  released = TRUE;
  signal_change();
  gboolean one = GPOINTER_TO_INT(g_thread_join(first));
  gboolean two = GPOINTER_TO_INT(g_thread_join(second));
  wait_for(&finished, 1);
  g_print("concurrent %d: queued=%d before=%d starts=%d/%d attempts=%d\n",
      __i__, queued, before, one, two, attempts);
  GST_BASE_SRC_GET_CLASS(a)->stop(a);
  GST_BASE_SRC_GET_CLASS(b)->stop(b);
  gst_object_unref(a);
  gst_object_unref(b);
  fail_unless(queued && !watchdog && before == 1);
  fail_unless(one == !cancel_first && two == !(cancel_first || cancel_second));
  fail_unless(attempts == 1 + two && mock_uvc_question_count() == one + two);
  fail_unless(mock_uvc_opened_device_index() == 1);
  fail_unless(mock_uvc_open_count() == mock_uvc_close_count());
  fail_unless(mock_uvc_init_count() == exits && mock_uvc_device_lists_outstanding() == 0);
}
GST_END_TEST;

GST_START_TEST(test_driver_hold_interrupt) {
  GstBaseSrc *src = g_object_new(GST_TYPE_LIBUVC_H264_SRC, "index", "bus:1:8", NULL);
  GstBaseSrcClass *klass = GST_BASE_SRC_GET_CLASS(src);
  for (int i = 1; i <= 3; i++) {
    hold_at = attempts + 1;
    held = released = FALSE;
    GThread *caller = g_thread_new("start", start, src);
    wait_for(&held, TRUE);
    klass->unlock(src);
    klass->unlock_stop(src);
    fail_unless(g_thread_join(caller) == NULL);
    fail_if(klass->start(src));
    fail_unless(attempts == hold_at && !GST_LIBUVC_H264_SRC(src)->uvc_devh);

    /* Another camera still starts. Its answer is the only one this round. */
    g_object_set(src, "index", "bus:1:7", NULL);
    fail_unless(klass->start(src) && mock_uvc_opened_device_index() == 0);
    g_mutex_lock(&lock);
    released = TRUE;
    signal_change();
    wait_for(&finished, i);
    fail_unless(!watchdog && mock_uvc_question_count() == i);
    fail_unless(GST_LIBUVC_H264_SRC(src)->uvc_devh != NULL);
    fail_unless_equals_string(GST_LIBUVC_H264_SRC(src)->opened_index, "bus:1:7");
    klass->stop(src);
    g_object_set(src, "index", "bus:1:8", NULL);
  }
  fail_unless(klass->start(src) && mock_uvc_opened_device_index() == 1);
  klass->stop(src);
  gst_object_unref(src);
  fail_unless(mock_uvc_open_count() == 7 && mock_uvc_close_count() == 7);
  fail_unless(mock_uvc_init_count() == exits && mock_uvc_device_lists_outstanding() == 0);
  g_print("three interruptions: opens=7 closes=7 exits=%d\n", exits);
}
GST_END_TEST;

static Suite *driver_hold_suite(void) {
  Suite *s = suite_create("driver-hold");
  TCase *tc = tcase_create("driver");
  tcase_set_timeout(tc, 30);
  tcase_add_checked_fixture(tc, setup, NULL);
  tcase_add_loop_test(tc, test_driver_hold_stop, 0, 3);
  tcase_add_test(tc, test_driver_hold_start);
  tcase_add_test(tc, test_driver_hold_deadline);
  tcase_add_test(tc, test_driver_hold_resume);
  tcase_add_test(tc, test_driver_hold_interrupt);
  tcase_add_test(tc, test_driver_hold_address);
  tcase_add_loop_test(tc, test_driver_hold_concurrent, 0, 5);
  suite_add_tcase(s, tc);
  return s;
}
GST_CHECK_MAIN(driver_hold);
