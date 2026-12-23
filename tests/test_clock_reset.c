/* Pause the real callback at clock, allocation and queue boundaries. */
#include <gst/check/gstcheck.h>
#include <gst/check/gsttestclock.h>

#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"

#define OLD (100 * GST_SECOND)
#define INTERVAL (GST_SECOND / 30)
#define IDR "\0\0\1\x26\1\x81"
#define TRAIL "\0\0\1\0\1\x82\0\0\1\0\1\x42"
#define PAIR IDR TRAIL

static GstLibuvcH264Src *src;
static GstClock *original;
static GAsyncQueue *events, *commands;
static GThread *worker;
enum point { DONE = 1, CLOCK, BASE, ALLOCATE, PUSH };
static _Thread_local enum point stop_at;

GstClockTime __real_gst_clock_get_time (GstClock *);
GstClockTime __real_gst_element_get_base_time (GstElement *);
GstBuffer *__real_gst_buffer_new_allocate (GstAllocator *, gsize, GstAllocationParams *);
void __real_g_async_queue_push (GAsyncQueue *, gpointer);

static void
pause_at (enum point point)
{
  if (stop_at != point)
    return;
  __real_g_async_queue_push (events, GINT_TO_POINTER (point));
  stop_at = GPOINTER_TO_INT (g_async_queue_timeout_pop (commands, 5 * G_TIME_SPAN_SECOND));
  g_assert (stop_at != 0);
}

GstClockTime
__wrap_gst_clock_get_time (GstClock *clock)
{
  GstClockTime time = __real_gst_clock_get_time (clock);
  pause_at (CLOCK);
  return time;
}

GstClockTime
__wrap_gst_element_get_base_time (GstElement *element)
{
  GstClockTime base = __real_gst_element_get_base_time (element);
  pause_at (BASE);
  return base;
}

GstBuffer *
__wrap_gst_buffer_new_allocate (GstAllocator *allocator, gsize size,
    GstAllocationParams *params)
{
  GstBuffer *buf = __real_gst_buffer_new_allocate (allocator, size, params);
  pause_at (ALLOCATE);
  return buf;
}

void
__wrap_g_async_queue_push (GAsyncQueue *queue, gpointer data)
{
  pause_at (PUSH);
  __real_g_async_queue_push (queue, data);
}

static void
deliver (const char *data, gsize size)
{
  uvc_frame_t frame = { .data = (void *) data, .data_bytes = size,
    .frame_format = UVC_FRAME_FORMAT_H265 };
  frame_callback (&frame, src);
}
#define SEND(bytes) deliver (bytes, sizeof (bytes) - 1)

static gpointer
feed (gpointer point)
{
  stop_at = GPOINTER_TO_INT (point);
  SEND (PAIR);
  __real_g_async_queue_push (events, GINT_TO_POINTER (DONE));
  return NULL;
}

static void
advance_to (enum point point)
{
  if (worker)
    g_async_queue_push (commands, GINT_TO_POINTER (point));
  else
    worker = g_thread_new ("pictures", feed, GINT_TO_POINTER (point));
  gint actual = GPOINTER_TO_INT (g_async_queue_timeout_pop (events, 5 * G_TIME_SPAN_SECOND));
  fail_unless_equals_int (actual, point);
  if (point == DONE) {
    g_thread_join (worker);
    worker = NULL;
  }
}

static void
replace_clock (GstClockTime running)
{
  GstClock *clock = gst_test_clock_new_with_start_time (running + 2 * GST_SECOND);
  gst_element_set_base_time (GST_ELEMENT (src), 2 * GST_SECOND);
  fail_unless (gst_element_set_clock (GST_ELEMENT (src), clock));
  gst_object_unref (clock);
}

static void
setup (void)
{
  events = g_async_queue_new ();
  commands = g_async_queue_new ();
  src = g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL);
  src->frame_format = UVC_FRAME_FORMAT_H265;
  src->sps_length = src->pps_length = 0;
  src->frame_interval = INTERVAL;
  original = gst_test_clock_new_with_start_time (OLD);
  gst_element_set_base_time (GST_ELEMENT (src), 0);
  fail_unless (gst_element_set_clock (GST_ELEMENT (src), original));
}

static void
teardown (void)
{
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  fail_unless (gst_element_set_clock (GST_ELEMENT (src), NULL));
  gst_object_unref (original);
  gst_object_unref (src);
  g_async_queue_unref (events);
  g_async_queue_unref (commands);
}

static void
picture (guint64 offset, GstClockTime pts, gsize size)
{
  GstBuffer *buf = g_async_queue_try_pop (src->frame_queue);
  fail_unless (buf != NULL);
  g_print ("offset=%" G_GUINT64_FORMAT " pts=%" G_GUINT64_FORMAT "\n",
      GST_BUFFER_OFFSET (buf), GST_BUFFER_PTS (buf));
  fail_unless_equals_uint64 (gst_buffer_get_size (buf), size);
  fail_unless_equals_uint64 (GST_BUFFER_OFFSET (buf), offset);
  fail_unless_equals_uint64 (GST_BUFFER_OFFSET_END (buf), offset + 1);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (buf), pts);
  fail_unless_equals_uint64 (GST_BUFFER_DTS (buf), pts);
  fail_unless_equals_uint64 (GST_BUFFER_DURATION (buf), INTERVAL);
  gst_buffer_unref (buf);
}

static void
expect_pair_and_next (GstClockTime first_pts, GstClockTime next_pts)
{
  picture (0, first_pts, sizeof (IDR) - 1);
  picture (1, first_pts + 1, sizeof (TRAIL) - 1);
  SEND (TRAIL);
  picture (2, next_pts, sizeof (TRAIL) - 1);
}

GST_START_TEST (test_clock_reset_normal)
{
  SEND (PAIR);
  expect_pair_and_next (OLD, OLD + 2);
  replace_clock (200 * GST_SECOND);
  SEND (TRAIL);
  picture (3, 200 * GST_SECOND, sizeof (TRAIL) - 1);
  replace_clock (GST_SECOND);
  SEND (TRAIL);
  picture (4, GST_SECOND, sizeof (TRAIL) - 1);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_latch)
{
  advance_to (BASE);
  replace_clock (GST_SECOND);
  advance_to (DONE);
  expect_pair_and_next (GST_SECOND, GST_SECOND + 2);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_commit)
{
  advance_to (ALLOCATE);
  replace_clock (GST_SECOND);
  advance_to (DONE);
  expect_pair_and_next (GST_SECOND, GST_SECOND + 2);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_resume)
{
  advance_to (ALLOCATE);
  gst_element_set_base_time (GST_ELEMENT (src), OLD - GST_SECOND);
  fail_unless (GST_ELEMENT_GET_CLASS (src)->change_state (GST_ELEMENT (src),
          GST_STATE_CHANGE_PAUSED_TO_PLAYING) != GST_STATE_CHANGE_FAILURE);
  advance_to (DONE);
  expect_pair_and_next (GST_SECOND, GST_SECOND + 2);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_repeat)
{
  advance_to (CLOCK);
  replace_clock (200 * GST_SECOND);
  advance_to (CLOCK);
  /* Back to the same pointer, but neither its time nor the base is the same. */
  gst_test_clock_set_time (GST_TEST_CLOCK (original), OLD + GST_SECOND);
  gst_element_set_base_time (GST_ELEMENT (src), OLD);
  fail_unless (gst_element_set_clock (GST_ELEMENT (src), original));
  advance_to (DONE);
  expect_pair_and_next (GST_SECOND, GST_SECOND + 2);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_remove)
{
  advance_to (ALLOCATE);
  fail_unless (gst_element_set_clock (GST_ELEMENT (src), NULL));
  advance_to (DONE);
  SEND (PAIR);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  replace_clock (GST_SECOND);
  SEND (TRAIL); /* The cancelled IDR must not have opened the gate. */
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  SEND (IDR);
  picture (0, GST_SECOND, sizeof (IDR) - 1);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_reserved)
{
  advance_to (PUSH);
  replace_clock (GST_SECOND);
  advance_to (DONE);
  /* The first timestamp was already committed. Its sibling belongs with it,
     but neither may set the baseline for the next delivery. */
  expect_pair_and_next (OLD, GST_SECOND);
}
GST_END_TEST;

static void
flush (void)
{
  GstBaseSrcClass *klass = GST_BASE_SRC_GET_CLASS (src);
  fail_unless (klass->unlock (GST_BASE_SRC (src)));
  fail_unless (klass->unlock_stop (GST_BASE_SRC (src)));
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
}

GST_START_TEST (test_clock_reset_flush)
{
  SEND (PAIR);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 2);
  advance_to (CLOCK);
  flush ();
  advance_to (DONE);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  gst_element_set_base_time (GST_ELEMENT (src), OLD - GST_SECOND);
  SEND (IDR);
  picture (2, GST_SECOND, sizeof (IDR) - 1);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_publish)
{
  advance_to (PUSH);
  advance_to (PUSH);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 1);
  flush ();
  advance_to (DONE);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  SEND (IDR);
  picture (2, OLD, sizeof (IDR) - 1);
}
GST_END_TEST;

static void
count_warning (GstDebugCategory *cat, GstDebugLevel level, const gchar *file,
    const gchar *function, gint line, GObject *object, GstDebugMessage *message,
    gpointer data)
{
  (void) cat; (void) file; (void) function; (void) line; (void) message;
  if (object == G_OBJECT (src) && level == GST_LEVEL_WARNING)
    (*(guint *) data)++;
}

static void
watch_warnings (guint *count)
{
  gst_debug_set_threshold_for_name ("libuvch264src", GST_LEVEL_WARNING);
  gst_debug_add_log_function (count_warning, count, NULL);
}

GST_START_TEST (test_clock_reset_early)
{
  guint warnings = 0;
  watch_warnings (&warnings);
  gst_element_set_base_time (GST_ELEMENT (src), OLD + 2);
  SEND (PAIR);
  gst_test_clock_set_time (GST_TEST_CLOCK (original), OLD + 1002);
  SEND (TRAIL);
  gst_debug_remove_log_function (count_warning);
  picture (0, 0, sizeof (IDR) - 1);
  picture (1, 1, sizeof (TRAIL) - 1);
  picture (2, 1000, sizeof (TRAIL) - 1);
  fail_unless_equals_int (warnings, 1);
}
GST_END_TEST;

#define LAST_START (GST_CLOCK_TIME_NONE - 1 - INTERVAL)

static void
check_last_three (GstClockTime arrival, guint expected_warnings)
{
  guint warnings = 0;
  gst_test_clock_set_time (GST_TEST_CLOCK (original), arrival);
  watch_warnings (&warnings);
  SEND (PAIR TRAIL);
  gst_debug_remove_log_function (count_warning);
  picture (0, LAST_START - 2, sizeof (IDR) - 1);
  picture (1, LAST_START - 1, sizeof (TRAIL) - 1);
  picture (2, LAST_START, sizeof (TRAIL) - 1);
  fail_unless_equals_int (warnings, expected_warnings);
}

GST_START_TEST (test_clock_reset_range)
{
  check_last_three (G_MAXUINT64 - 1, 1);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_limit)
{
  check_last_three (LAST_START - 2, 0);
}
GST_END_TEST;

GST_START_TEST (test_clock_reset_exhausted)
{
  guint warnings = 0;
  GstClockTime previous = LAST_START - __i__; /* equality for a pair at LAST_START - 1 */
  gst_test_clock_set_time (GST_TEST_CLOCK (original), previous);
  SEND (IDR);
  picture (0, previous, sizeof (IDR) - 1);
  watch_warnings (&warnings);
  SEND (PAIR);
  gst_test_clock_set_time (GST_TEST_CLOCK (original), previous + 1000);
  SEND (TRAIL);
  gst_debug_remove_log_function (count_warning);
  picture (1, 0, sizeof (IDR) - 1);
  picture (2, 1, sizeof (TRAIL) - 1);
  picture (3, 1000, sizeof (TRAIL) - 1);
  fail_unless_equals_int (warnings, 1);
}
GST_END_TEST;

static Suite *
clock_reset_suite (void)
{
  Suite *s = suite_create ("clock_reset");
  TCase *tc = tcase_create ("callback");
  tcase_add_checked_fixture (tc, setup, teardown);
  tcase_add_test (tc, test_clock_reset_normal);
  tcase_add_test (tc, test_clock_reset_latch);
  tcase_add_test (tc, test_clock_reset_commit);
  tcase_add_test (tc, test_clock_reset_resume);
  tcase_add_test (tc, test_clock_reset_repeat);
  tcase_add_test (tc, test_clock_reset_remove);
  tcase_add_test (tc, test_clock_reset_reserved);
  tcase_add_test (tc, test_clock_reset_flush);
  tcase_add_test (tc, test_clock_reset_publish);
  tcase_add_test (tc, test_clock_reset_early);
  tcase_add_test (tc, test_clock_reset_range);
  tcase_add_test (tc, test_clock_reset_limit);
  tcase_add_loop_test (tc, test_clock_reset_exhausted, 0, 2);
  suite_add_tcase (s, tc);
  return s;
}
GST_CHECK_MAIN (clock_reset);
