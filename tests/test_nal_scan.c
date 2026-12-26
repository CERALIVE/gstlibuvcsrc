/* Each delivery is scanned once, however many units it has, and is lost as a whole when there
 * is no memory to list them. Real callback and a test clock, no device. */
#include <gst/check/gstcheck.h>
#include <gst/check/gsttestclock.h>
#include <string.h>
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"

#define ARRIVAL (2 * GST_SECOND)

typedef struct
{
  const char *data;
  gsize len;
} Bytes;
#define X(s) { s, sizeof (s) - 1 }

typedef struct
{
  Bytes in;
  guint units;
  Bytes out[3];
} Step;

#define S7 "\0\0\0\1\x67\xa1"
#define P7 "\0\0\1\x68\xa2"
#define I7 "\0\0\1\x65\x81"
#define MORE7 "\0\0\0\1\x65\x41"
#define D7 "\0\0\1\x41\x82"
#define AUD7 "\0\0\0\1\x09\x10"
#define EOS7 "\0\0\1\x0a\x80"
#define END7 "\0\0\0\1\x0b\x80"
#define V "\0\0\0\1\x40\1\xa1"
#define S "\0\0\1\x42\1\xa2"
#define P "\0\0\0\1\x44\1\xa3"
#define I "\0\0\1\x26\1\x81"
#define MORE "\0\0\0\1\x26\1\x41"
#define D "\0\0\1\x02\1\x82"
#define SEI "\0\0\1\x4e\1\x91"
#define EOS "\0\0\0\1\x48\1\x80"
#define END "\0\0\1\x4a\1\x80"

static const Step split_avc[] = {
  /* The first IDR slice starts across deliveries. Its second slice cannot open the gate. */
  {.in = X (S7 P7 "\0\0\0"), .units = 2},
  {.in = X ("\1\x65\x81" MORE7), .units = 1},
  {.in = X (D7), .units = 1},
  {X (I7), 1, {X (S7 P7 "\0\0\0" I7)}},
  {.in = X ("\0\0")},
  /* Hold dependent pictures in this delivery and the next until an IDR. */
  {.in = X ("\1\x41\x82\0\0\1\x41\x41" D7), .units = 2},
  {.in = X (D7), .units = 1},
  {X (I7 D7), 2, {X (I7), X (D7)}},
  /* Headers after a lost picture still belong to the next one. */
  {.in = X ("\0\0")},
  {.in = X ("\1\x41\x82\0\0\1\x41\x41" S7 P7), .units = 3},
  {X (I7), 1, {X (S7 P7 I7)}},
};

static const Step avc[] = {
  {X (S7 P7 I7 MORE7 D7 AUD7 D7), 7, {X (S7 P7 I7 MORE7), X (D7), X (AUD7 D7)}},
  {X ("\xff\xee" D7), 1, {X (D7)}},     /* bytes before the first start code */
  {X ("\0\0\0\0\0\1\x41\x84"), 1, {X ("\0\0\0\1\x41\x84")}},
  {X ("\0\0\0\0\0\1\x41\x41"), 1, {X ("\0\0\0\1\x41\x41")}},
  {X (D7 "\0\0\0\1"), 1, {X (D7 "\0\0\0\1")}},  /* a start code without a header */
  {X (D7 "\0\0\1" D7), 3, {X (D7), X ("\0\0\1" D7)}},   /* one right after another */
  {.in = X ("\1\2\3\4\5")},
  {.in = X ("\0\0\1")},
  {.in = X (S7), .units = 1},
  {.in = X (P7), .units = 1},
  {X (I7 MORE7), 2, {X (S7 P7 I7 MORE7)}},
  {X (D7 EOS7), 2, {X (D7)}},
  {X (END7 D7), 2, {X (D7)}},
  {X (EOS7 D7 END7), 3, {X (D7)}},
  {.in = X (END7 EOS7), .units = 2},
  {X (D7), 1, {X (D7)}},
};

static const Step split_hevc[] = {
  {.in = X (V S P "\0\0\0"), .units = 3},
  {.in = X ("\1\x28\1\x81\0\0\1\x28\1\x41"), .units = 1},
  {.in = X (D), .units = 1},
  {X (I), 1, {X (V S P "\0\0\0" I)}},
  {.in = X ("\0")},
  {.in = X ("\0\1\x02\1\x82\0\0\1\x02\1\x41" D), .units = 2},
  {.in = X (D), .units = 1},
  /* A CRA can end the hold, but its RASL picture still needs the lost picture. */
  {X ("\0\0\1\x2a\1\x80\0\0\1\x10\1\x80" D), 3, {X ("\0\0\1\x2a\1\x80"), X (D)}},
};

static const Step hevc[] = {
  {X (V S P I MORE D SEI D), 8, {X (V S P I MORE), X (D), X (SEI D)}},
  {X (D "\0\0\1\x02\1"), 2, {X (D "\0\0\1\x02\1")}},    /* a slice without data */
  {X ("\xff" D "\0\0\0\1"), 1, {X (D "\0\0\0\1")}},
  {X ("\0\0\0\0\0\1\x02\1\x41"), 1, {X ("\0\0\0\1\x02\1\x41")}},
  {.in = X ("\0\0\0\1")},
  {.in = X ("\1\2\3\4\5")},
  {.in = X (V), .units = 1},
  {.in = X (S), .units = 1},
  {.in = X (P), .units = 1},
  {X (I MORE), 2, {X (V S P I MORE)}},
  {X (D EOS), 2, {X (D)}},
  {X (END D), 2, {X (D)}},
  {X (D EOS SEI END D), 5, {X (D), X (SEI D)}},
  {.in = X (EOS END), .units = 2},
  {X (D), 1, {X (D)}},
};

static GstLibuvcH264Src *src;
static guint64 offset;
static guint finds, grows, fault;

/* This executable is built with -finstrument-functions. One scan looks for the next unit
 * once from each start code and once from the beginning. */
#define PLAIN __attribute__ ((no_instrument_function))
PLAIN void __cyg_profile_func_enter (void *, void *);
PLAIN void __cyg_profile_func_exit (void *, void *);
void
__cyg_profile_func_enter (void *function, void *caller)
{
  (void) caller;
  finds += function == (void *) find_nal_unit;
}

void
__cyg_profile_func_exit (void *function, void *caller)
{
  (void) function, (void) caller;
}

gpointer __real_g_try_realloc_n (gpointer, gsize, gsize);
gpointer
__wrap_g_try_realloc_n (gpointer mem, gsize count, gsize size)
{
  return ++grows == fault ? NULL : __real_g_try_realloc_n (mem, count, size);
}

static void
setup (void)
{
  src = g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL);
  src->frame_format = UVC_FRAME_FORMAT_H265;
  src->negotiated_width = 1920;
  src->negotiated_height = 1080;
  src->sps_length = src->pps_length = 0;
  src->base_time = GST_SECOND;
  src->clock = gst_test_clock_new_with_start_time (ARRIVAL + GST_SECOND);
  offset = 0;
}

static void
teardown (void)
{
  fail_unless (g_async_queue_length (src->frame_queue) == 0, "extra buffer");
  gst_clear_object (&src->clock);
  gst_object_unref (src);
}

static void
deliver (const void *data, gsize len)
{
  /* Exact allocation puts the last byte against the ASan redzone. */
  uvc_frame_t frame = {.data = g_memdup2 (data, len), .data_bytes = len };
  finds = grows = 0;
  frame_callback (&frame, src);
  memset (frame.data, 0xcc, len);
  g_free (frame.data);
}

static void
expect (const void *data, gsize len)
{
  GstBuffer *buf = g_async_queue_try_pop (src->frame_queue);
  fail_unless (buf != NULL, "missing picture");
  fail_unless (gst_buffer_get_size (buf) == len && !gst_buffer_memcmp (buf, 0, data, len),
      "wrong bytes in picture %" G_GUINT64_FORMAT, offset);
  fail_unless_equals_uint64 (GST_BUFFER_OFFSET (buf), offset);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (buf), ARRIVAL + offset++);
  gst_buffer_unref (buf);
}

static void
play (const Step *step, guint count)
{
  for (; count--; step++) {
    deliver (step->in.data, step->in.len);
    g_print ("%u units: %u searches\n", step->units, finds);
    for (guint i = 0; i < 3 && step->out[i].len; i++)
      expect (step->out[i].data, step->out[i].len);
    fail_unless (!g_async_queue_length (src->frame_queue), "unexpected picture");
    fail_unless_equals_int (finds, step->units + 1);
  }
}

GST_START_TEST (test_nal_scan_avc)
{
  src->frame_format = UVC_FRAME_FORMAT_H264;
  if (__i__ == 0)
    play (avc, G_N_ELEMENTS (avc));
  else
    play (split_avc, G_N_ELEMENTS (split_avc));
}
GST_END_TEST;

GST_START_TEST (test_nal_scan_hevc)
{
  if (__i__ == 0)
    play (hevc, G_N_ELEMENTS (hevc));
  else
    play (split_hevc, G_N_ELEMENTS (split_hevc));
}
GST_END_TEST;

/* One IDR of `slices` slices, each with its own last byte. */
static GByteArray *
picture (const char *sets, gsize len, guint slices)
{
  GByteArray *data = g_byte_array_append (g_byte_array_new (), (const guint8 *) sets, len);
  for (guint i = 0; i < slices; i++) {
    const guint8 slice[] = { 0, 0, 0, 1, 0x26, 1, i ? 0x41 : 0x81, i + 1 };
    g_byte_array_append (data, slice + i % 2, sizeof (slice) - i % 2);
  }
  return data;
}

GST_START_TEST (test_nal_scan_growth)
{
  static const guint slices[] = { 1, 15, 16, 17, 32, 33, 64, 65, 200 };
  for (guint i = 0; i < G_N_ELEMENTS (slices); i++) {
    g_autoptr (GByteArray) data = picture ("", 0, slices[i]);
    deliver (data->data, data->len);
    g_print ("%u slices: %u searches, array grown %u times\n", slices[i], finds, grows);
    expect (data->data, data->len);
    fail_unless_equals_int (finds, slices[i] + 1);
    fail_unless (grows <= 5, "grown for too few units at a time");
  }
}
GST_END_TEST;

/* The array cannot be made, or cannot grow when it is full for the first or second time. */
GST_START_TEST (test_nal_scan_refused)
{
  g_autoptr (GByteArray) data = picture (V S P, sizeof (V S P) - 1, 40);

  deliver (V, sizeof (V) - 1);
  fault = __i__;
  deliver (data->data, data->len);
  fail_unless_equals_int (grows, fault);
  fault = 0;
  fail_unless (!g_async_queue_length (src->frame_queue), "part of a picture went out");
  fail_unless (!src->had_idr && !src->frame_offset && !GST_CLOCK_TIME_IS_VALID (src->prev_pts),
      "state moved without a picture");

  /* The lost frame may have had sets, so the VPS from before it no longer counts. */
  deliver (S P I, sizeof (S P I) - 1);
  expect (S P I, sizeof (S P I) - 1);
  deliver (data->data, data->len);
  expect (data->data, data->len);
}
GST_END_TEST;

static Suite *
nal_scan_suite (void)
{
  Suite *s = suite_create ("nal_scan");
  TCase *tc = tcase_create ("callback");
  tcase_add_checked_fixture (tc, setup, teardown);
  tcase_add_loop_test (tc, test_nal_scan_avc, 0, 2);
  tcase_add_loop_test (tc, test_nal_scan_hevc, 0, 2);
  tcase_add_test (tc, test_nal_scan_growth);
  tcase_add_loop_test (tc, test_nal_scan_refused, 1, 4);
  suite_add_tcase (s, tc);
  return s;
}

GST_CHECK_MAIN (nal_scan);
