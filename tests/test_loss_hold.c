/* What goes out after a picture that libuvc dropped, on a counted clock and without a device.
 * A gap in frame->sequence is how libuvc shows a loss. */
#include <gst/check/gstcheck.h>
#include <gst/check/gsttestclock.h>
#include <libusb-1.0/libusb.h>
#include <string.h>
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"
#include "mock_libuvc.h"

#define MS G_TIME_SPAN_MILLISECOND
#define HOLD (2500 * MS)
#define FRAME (33 * MS)

static GstLibuvcH264Src *src;
static GstBaseSrcClass *klass;
static gint64 now;
static guint32 sequence;
static guint64 offset;
static guint waits, resets;
static gboolean no_memory;
static void (*camera) (void);   /* what the camera does while create() waits a second */

gint64
__wrap_g_get_monotonic_time (void)
{
  return now;
}

gpointer __real_g_try_realloc_n (gpointer, gsize, gsize);
gpointer
__wrap_g_try_realloc_n (gpointer memory, gsize count, gsize size)
{
  return no_memory ? NULL : __real_g_try_realloc_n (memory, count, size);
}

gpointer
__wrap_g_async_queue_timeout_pop (GAsyncQueue *queue, guint64 timeout)
{
  gpointer item = g_async_queue_try_pop (queue);
  if (item)
    return item;
  fail_unless (++waits < 100, "create() never returns");
  if (camera)
    camera ();
  item = g_async_queue_try_pop (queue);
  now += item ? 0 : (gint64) timeout;
  return item;
}

/* The real one would wait for the host's clock to reach the counted one. */
gboolean
__wrap_g_cond_wait_until (GCond *cond, GMutex *mutex, gint64 end)
{
  (void) cond, (void) mutex;
  fail_unless (end <= now, "a wait that nothing ends");
  return FALSE;
}

static gint
refuse_reset (GstLibuvcH264Src *self)
{
  (void) self;
  resets++;
  return LIBUSB_ERROR_NO_DEVICE;
}

static gint64
no_delay (GstLibuvcH264Src *self, gint attempt, guint seconds)
{
  (void) self, (void) attempt, (void) seconds;
  return 0;
}

static void
setup (void)
{
  mock_uvc_reset ();
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_SILENT);
  now = 1000 * G_TIME_SPAN_SECOND;
  sequence = 0;
  offset = 0;
  waits = resets = 0;
  no_memory = FALSE;
  camera = NULL;
  gst_libuvc_h264_src_set_reset_device_hook (refuse_reset);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (no_delay);
  src = g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL);
  klass = GST_BASE_SRC_GET_CLASS (src);
  src->frame_format = UVC_FRAME_FORMAT_H264;
  src->sps_length = src->pps_length = 0;        /* only the bytes that the camera sent */
  src->base_time = 0;
  src->clock = gst_test_clock_new_with_start_time (GST_SECOND);
}

static void
teardown (void)
{
  fail_unless (!g_async_queue_length (src->frame_queue), "extra picture");
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
  gst_clear_object (&src->clock);
  gst_object_unref (src);
}

static void
deliver (const char *data, gsize length)
{
  uvc_frame_t frame = { .data = g_memdup2 (data, length), .data_bytes = length,
    .frame_format = src->frame_format, .sequence = ++sequence };
  now += FRAME;
  frame_callback (&frame, src);
  g_free (frame.data);
}

static void
expect (const char *what, const char *data, gsize length)
{
  GstBuffer *buffer = g_async_queue_try_pop (src->frame_queue);
  fail_unless (buffer != NULL, "%s was held back", what);
  fail_unless (gst_buffer_get_size (buffer) == length &&
      !gst_buffer_memcmp (buffer, 0, data, length), "another picture instead of %s", what);
  fail_unless_equals_uint64 (GST_BUFFER_OFFSET (buffer), offset++);
  gst_buffer_unref (buffer);
}

#define SEND(data) deliver (data, sizeof (data) - 1)
#define SHOWN(data) G_STMT_START { SEND (data); \
    expect (#data, data, sizeof (data) - 1); } G_STMT_END
#define HELD(data) G_STMT_START { SEND (data); \
    fail_unless (!g_async_queue_length (src->frame_queue), #data " went out"); } G_STMT_END
#define LOSE() (sequence++)

/* H.264 */
#define IDR "\0\0\0\1\x65\x88\1"
#define P1 "\0\0\0\1\x41\x9a\1"
#define P2 "\0\0\0\1\x41\x9a\2"
#define SEI "\0\0\0\1\x06\5\1\x80"

/* H.265, each one picture */
#define NAL(byte) "\0\0\1" byte "\1\x80"
#define TRAIL NAL ("\x02")
#define RADL_N NAL ("\x0c")
#define RADL_R NAL ("\x0e")
#define RASL_N NAL ("\x10")
#define RASL_R NAL ("\x12")
#define CRA NAL ("\x2a")

GST_START_TEST (test_loss_hold_avc)
{
  SHOWN (IDR);
  SHOWN (P1);
  LOSE ();
  HELD (P1);
  HELD (SEI);
  HELD (P2);
  SHOWN (IDR);
  SHOWN (P1);
  SHOWN (SEI);

  /* The numbers wrap around, which is no loss. */
  sequence = src->last_sequence = G_MAXUINT32 - 1;
  SHOWN (P1);
  SHOWN (P2);
  SHOWN (P1);
  LOSE ();
  HELD (P2);
  SHOWN (IDR);
}
GST_END_TEST;

GST_START_TEST (test_loss_hold_hevc)
{
  /* BLA_W_LP, BLA_W_RADL, BLA_N_LP, IDR_W_RADL, IDR_N_LP and CRA */
  static const char irap[] = NAL ("\x20") NAL ("\x22") NAL ("\x24") NAL ("\x26") NAL ("\x28") CRA;
  src->frame_format = UVC_FRAME_FORMAT_H265;
  SHOWN (NAL ("\x26"));
  for (guint i = 0; i < 6; i++) {
    SHOWN (TRAIL);
    LOSE ();
    HELD (TRAIL);
    HELD (RADL_R);
    deliver (irap + 6 * i, 6);
    expect ("a key picture", irap + 6 * i, 6);
  }
}
GST_END_TEST;

/* RASL pictures follow a CRA but also need one from before it. */
GST_START_TEST (test_loss_hold_leading)
{
  src->frame_format = UVC_FRAME_FORMAT_H265;
  SHOWN (NAL ("\x26"));
  SHOWN (CRA);
  SHOWN (RASL_N);
  LOSE ();
  HELD (RASL_R);
  SHOWN (CRA);
  HELD (RASL_N);
  HELD (RASL_R);
  SHOWN (RADL_N);
  SHOWN (RADL_R);
  SHOWN (TRAIL);
  SHOWN (CRA);
  SHOWN (RASL_N);
  SHOWN (RASL_R);
}
GST_END_TEST;

/* A camera without another key picture, or with one only now and then. */
GST_START_TEST (test_loss_hold_bound)
{
  SHOWN (IDR);
  SHOWN (P1);
  LOSE ();
  HELD (P1);
  gint64 end = now + HOLD;
  while (now + FRAME < end) {
    LOSE ();                    /* more losses must not make it longer */
    HELD (P2);
  }
  now = end - FRAME;
  SHOWN (P1);

  /* It showed that it sends none in time, so later losses do not stop it again. */
  for (guint i = 0; i < 100; i++) {
    LOSE ();
    SHOWN (P2);
  }

  /* A key picture ends that. */
  SHOWN (IDR);
  LOSE ();
  HELD (P1);
  now += HOLD - FRAME - 1;
  HELD (P1);                    /* a microsecond before the bound */
  SHOWN (P2);
}
GST_END_TEST;

/* Losses before the first picture change nothing, and a reopened camera starts afresh. */
GST_START_TEST (test_loss_hold_start)
{
  GST_PAD_MODE (GST_BASE_SRC_PAD (src)) = GST_PAD_MODE_PUSH;
  GST_PAD_UNSET_FLUSHING (GST_BASE_SRC_PAD (src));
  fail_unless (klass->start (GST_BASE_SRC (src)) && klass->negotiate (GST_BASE_SRC (src)));
  src->sps_length = src->pps_length = 0;

  for (guint expired = 0; expired < 3; expired++) {
    LOSE ();
    HELD (P1);
    now += 2 * HOLD;
    LOSE ();
    HELD (P1);                  /* however long: there is nothing to show yet */
    LOSE ();
    SHOWN (IDR);
    SHOWN (P1);
    LOSE ();
    HELD (P1);
    if (expired == 1) {
      now += HOLD;
      SHOWN (P1);
    }
    fail_unless (gst_libuvc_h264_src_reconnect (src));
    src->sps_length = src->pps_length = 0;
    sequence = 0;               /* as libuvc does */
  }
}
GST_END_TEST;

/* The first picture after the loss is a key picture, alone or among others. */
GST_START_TEST (test_loss_hold_next)
{
  SHOWN (IDR);
  LOSE ();
  SHOWN (IDR);
  SHOWN (P1);
  LOSE ();
  SEND (P1 IDR P2);
  expect ("the key picture", IDR, sizeof (IDR) - 1);
  expect ("the picture after it", P2, sizeof (P2) - 1);
  SHOWN (P1);
}
GST_END_TEST;

/* A picture that this element drops for want of memory is as lost as one libuvc drops. */
GST_START_TEST (test_loss_hold_memory)
{
  SHOWN (IDR);
  no_memory = TRUE;
  HELD (P1);
  no_memory = FALSE;
  HELD (P2);
  SHOWN (IDR);
  SHOWN (P1);
}
GST_END_TEST;

static void
held_pictures (void)
{
  if (waits < 5)
    return;                     /* silent for four seconds, then back after a loss */
  if (waits == 5)
    LOSE ();
  SEND (P1);
  if (waits == 7)
    SEND (IDR);
}

/* Held pictures are no silence, or a loss after a pause would reset the camera. */
GST_START_TEST (test_loss_hold_silence)
{
  GstBuffer *buffer = NULL;
  SHOWN (IDR);
  src->streaming = TRUE;
  camera = held_pictures;
  GstFlowReturn flow = GST_PUSH_SRC_GET_CLASS (src)->create (GST_PUSH_SRC (src), &buffer);
  fail_unless (flow == GST_FLOW_OK && !resets, "a hold counted as a lost camera");
  fail_unless_equals_int (waits, 7);
  gst_buffer_unref (buffer);

  /* A camera that is gone afterwards is noticed as fast as ever. */
  waits = 0;
  camera = NULL;
  flow = GST_PUSH_SRC_GET_CLASS (src)->create (GST_PUSH_SRC (src), &buffer);
  fail_unless_equals_int (flow, GST_FLOW_ERROR);
  fail_unless_equals_int (waits, 5);
  fail_unless_equals_int (resets, 1);
}
GST_END_TEST;

/* libuvc reports an unplug with a NULL frame. A hold must not delay the answer to it. */
GST_START_TEST (test_loss_hold_unplug)
{
  GstBuffer *buffer = NULL;
  SHOWN (IDR);
  LOSE ();
  HELD (P1);
  src->streaming = TRUE;
  gint64 unplugged = now;
  frame_callback (NULL, src);
  GstFlowReturn flow = GST_PUSH_SRC_GET_CLASS (src)->create (GST_PUSH_SRC (src), &buffer);
  fail_unless_equals_int (flow, GST_FLOW_ERROR);
  fail_unless (buffer == NULL, "a held picture went out");
  fail_unless_equals_int (waits, 0);
  fail_unless_equals_int64 (now, unplugged);
  fail_unless_equals_int (resets, 1);
}
GST_END_TEST;

static Suite *
loss_hold_suite (void)
{
  Suite *s = suite_create ("loss_hold");
  TCase *tc = tcase_create ("callback");
  tcase_add_checked_fixture (tc, setup, teardown);
  tcase_add_test (tc, test_loss_hold_avc);
  tcase_add_test (tc, test_loss_hold_hevc);
  tcase_add_test (tc, test_loss_hold_leading);
  tcase_add_test (tc, test_loss_hold_bound);
  tcase_add_test (tc, test_loss_hold_start);
  tcase_add_test (tc, test_loss_hold_next);
  tcase_add_test (tc, test_loss_hold_memory);
  tcase_add_test (tc, test_loss_hold_silence);
  tcase_add_test (tc, test_loss_hold_unplug);
  suite_add_tcase (s, tc);
  return s;
}

GST_CHECK_MAIN (loss_hold);
