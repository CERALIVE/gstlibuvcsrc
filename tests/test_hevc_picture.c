/* HEVC picture boundaries and timing through the real callback, without a device. */
#include <gst/check/gstcheck.h>
#include <gst/check/gsttestclock.h>
#include <string.h>
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"

#define SETS "\0\0\0\1\x40\1\xa1\0\0\0\1\x42\1\xa2\0\0\0\1\x44\1\xa3"
#define IDR19 "\0\0\0\1\x26\1\x81"
#define IDR20 "\0\0\0\1\x28\1\x82"
#define TRAIL_N "\0\0\0\1\0\1\x83\0\0\1\0\1\x43"
#define TRAIL_R "\0\0\1\x02\1\x84"
#define CRA "\0\0\1\x2a\1\x85"
#define AUD "\0\0\0\1\x46\1\x10"
#define SEI "\0\0\1\x4e\1\x91"
#define SECOND SEI "\0\0\1\0\1\x86\0\0\0\1\0\1\x46"
#define RESERVED "\0\0\1\x14\1\x80\0\0\1\x1e\1\x80\0\0\1\x2c\1\x80\0\0\1\x3e\1\x80"
#define ARRIVAL (2 * GST_SECOND)
#define INTERVAL (GST_SECOND / 30)

static GstLibuvcH264Src *src;

static void
setup (void)
{
  src = g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL);
  src->frame_format = UVC_FRAME_FORMAT_H265;
  src->negotiated_width = 1920;
  src->negotiated_height = 1080;
  src->sps_length = src->pps_length = 0; /* No AVC defaults after HEVC negotiation. */
  src->frame_interval = INTERVAL;
  src->base_time = GST_SECOND;
  src->clock = gst_test_clock_new_with_start_time (ARRIVAL + GST_SECOND);
}

static void
teardown (void)
{
  fail_unless (g_async_queue_length (src->frame_queue) == 0, "extra buffer");
  gst_object_unref (src->clock);
  src->clock = NULL;
  gst_object_unref (src);
}

static void
deliver (const char *data, gsize length)
{
  /* Exact allocation puts the final header against the ASan redzone. */
  uvc_frame_t frame = { .data = g_malloc (length), .data_bytes = length,
    .frame_format = src->frame_format };
  memcpy (frame.data, data, length);
  frame_callback (&frame, src);
  g_free (frame.data);
}

static void
expect_buffer (const char *bytes, gsize length, guint64 offset, GstClockTime pts)
{
  GstBuffer *buf = g_async_queue_try_pop (src->frame_queue);
  fail_unless (buf != NULL, "missing buffer at offset %" G_GUINT64_FORMAT, offset);
  GstMapInfo map;
  fail_unless (gst_buffer_map (buf, &map, GST_MAP_READ));
  gboolean exact = map.size == length && !memcmp (map.data, bytes, length);
  g_print ("offset=%" G_GUINT64_FORMAT " size=%zu expected=%zu exact=%d pts=%"
      G_GUINT64_FORMAT "\n", GST_BUFFER_OFFSET (buf), map.size, length, exact,
      GST_BUFFER_PTS (buf));
  gst_buffer_unmap (buf, &map);
  fail_unless (exact, "wrong access unit at offset %" G_GUINT64_FORMAT, offset);
  fail_unless_equals_uint64 (GST_BUFFER_OFFSET (buf), offset);
  fail_unless_equals_uint64 (GST_BUFFER_OFFSET_END (buf), offset + 1);
  fail_unless_equals_uint64 (GST_BUFFER_PTS (buf), pts);
  fail_unless_equals_uint64 (GST_BUFFER_DTS (buf), pts);
  fail_unless_equals_uint64 (GST_BUFFER_DURATION (buf),
      pts == GST_CLOCK_TIME_NONE ? GST_CLOCK_TIME_NONE : INTERVAL);
  gst_buffer_unref (buf);
}

#define SEND(data) deliver (data, sizeof (data) - 1)
#define EXPECT(data, offset, pts) expect_buffer (data, sizeof (data) - 1, offset, pts)

GST_START_TEST (test_au_hevc_trail)
{
  /* Prefix SEI belongs to the second TRAIL_N picture, not the first. */
  SEND (IDR19 TRAIL_N SECOND);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 3);
  EXPECT (IDR19, 0, ARRIVAL);
  EXPECT (TRAIL_N, 1, ARRIVAL + 1);
  EXPECT (SECOND, 2, ARRIVAL + 2);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_aud)
{
  SEND (SETS);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  /* The final AUD must cut even with a clear first-slice bit. */
  SEND (AUD SEI IDR20 AUD TRAIL_N AUD "\0\0\1\x02\1\x44");
  EXPECT (AUD SEI SETS IDR20, 0, ARRIVAL);
  EXPECT (AUD TRAIL_N, 1, ARRIVAL + 1);
  EXPECT (AUD "\0\0\1\x02\1\x44", 2, ARRIVAL + 2);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_gate)
{
  SEND (TRAIL_N);
  SEND (CRA);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  /* Even in the delivery containing the first IDR, do not leak leading slices. */
  SEND (TRAIL_N CRA IDR19);
  EXPECT (IDR19, 0, ARRIVAL);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_types)
{
  /* TSA, STSA, RADL, RASL, BLA and CRA. Each starts a new picture. */
  static const char pictures[] =
      "\0\0\1\x04\1\x80\0\0\1\x06\1\x81\0\0\1\x08\1\x82\0\0\1\x0a\1\x83"
      "\0\0\1\x0c\1\x84\0\0\1\x0e\1\x85\0\0\1\x10\1\x86\0\0\1\x12\1\x87"
      "\0\0\1\x20\1\x88\0\0\1\x22\1\x89\0\0\1\x24\1\x8a" CRA;
  SEND (pictures);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  SEND (IDR19);
  EXPECT (IDR19, 0, ARRIVAL);
  gst_test_clock_set_time (GST_TEST_CLOCK (src->clock), 5 * GST_SECOND);
  SEND (pictures);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 12);
  for (guint i = 0; i < 12; i++)
    expect_buffer (pictures + 6 * i, 6, i + 1, 4 * GST_SECOND + i);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_short_idr)
{
  SEND ("\0\0\1\x26");
  SEND ("\0\0\0\1\x28\1");
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  SEND (IDR19);
  EXPECT (IDR19, 0, ARRIVAL);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_tails)
{
  SEND (IDR20);
  EXPECT (IDR20, 0, ARRIVAL);
  /* Forward reserved types 10, 15, 22 and 31 and short tails without timing. */
  SEND (AUD SEI RESERVED);
  EXPECT (AUD SEI RESERVED, 1, GST_CLOCK_TIME_NONE);
  SEND ("\0\0\1\0");
  EXPECT ("\0\0\1\0", 2, GST_CLOCK_TIME_NONE);
  SEND ("\0\0\0\1\x02\1");
  EXPECT ("\0\0\0\1\x02\1", 3, GST_CLOCK_TIME_NONE);
  SEND (TRAIL_R);
  EXPECT (TRAIL_R, 4, ARRIVAL + 1);
  SEND ("\0\0\1\0\0\1");
  EXPECT ("\0\0\1\0\0\1", 5, GST_CLOCK_TIME_NONE);
  /* Unlike HEVC, AVC non-IDR units keep their historical timing. */
  src->frame_format = UVC_FRAME_FORMAT_H264;
  SEND ("\0\0\1\x41");
  EXPECT ("\0\0\1\x41", 6, ARRIVAL + 2);
}
GST_END_TEST;

#define START3 "\0\0\1"
#define START4 "\0\0\0\1"
#define EMPTY_IDR START3 "\x26\1"
#define EMPTY_TRAIL START3 "\x02\1"

GST_START_TEST (test_au_hevc_gate3)
{
  SEND (EMPTY_IDR START3);
  SEND (TRAIL_R);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  SEND (IDR19 START3);
  EXPECT (IDR19 START3, 0, ARRIVAL);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_gate4)
{
  SEND (EMPTY_IDR START4);
  SEND (TRAIL_N);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  SEND (IDR20 START4);
  EXPECT (IDR20 START4, 0, ARRIVAL);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_time3)
{
  SEND (IDR19);
  EXPECT (IDR19, 0, ARRIVAL);
  SEND (EMPTY_TRAIL START3);
  EXPECT (EMPTY_TRAIL START3, 1, GST_CLOCK_TIME_NONE);
  SEND (TRAIL_R START3);
  EXPECT (TRAIL_R START3, 2, ARRIVAL + 1);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_time4)
{
  SEND (IDR20);
  EXPECT (IDR20, 0, ARRIVAL);
  SEND (EMPTY_TRAIL START4);
  EXPECT (EMPTY_TRAIL START4, 1, GST_CLOCK_TIME_NONE);
  SEND (TRAIL_R START4);
  EXPECT (TRAIL_R START4, 2, ARRIVAL + 1);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_gate0)
{
  SEND (EMPTY_IDR "\0");
  SEND (TRAIL_R);
  SEND (EMPTY_IDR "\0\0");
  SEND (TRAIL_R);
  SEND (EMPTY_IDR "\0\0\0\0\0");
  SEND (TRAIL_R);
  fail_unless_equals_int (g_async_queue_length (src->frame_queue), 0);
  SEND (IDR19 "\0\0");
  EXPECT (IDR19 "\0\0", 0, ARRIVAL);
}
GST_END_TEST;

GST_START_TEST (test_au_hevc_time0)
{
  SEND (IDR19 "\0\0\0" START4);
  EXPECT (IDR19 "\0\0\0" START4, 0, ARRIVAL);
  SEND (START3 "\0\1\0");
  EXPECT (START3 "\0\1\0", 1, GST_CLOCK_TIME_NONE);
  SEND (START3 "\0\1\0\0");
  EXPECT (START3 "\0\1\0\0", 2, GST_CLOCK_TIME_NONE);
  SEND (EMPTY_TRAIL "\0\0\0" START4);
  EXPECT (EMPTY_TRAIL "\0\0\0" START4, 3, GST_CLOCK_TIME_NONE);
  SEND (TRAIL_R "\0\0");
  EXPECT (TRAIL_R "\0\0", 4, ARRIVAL + 1);
}
GST_END_TEST;

static Suite *
hevc_picture_suite (void)
{
  Suite *s = suite_create ("hevc_picture");
  TCase *tc = tcase_create ("callback");
  tcase_add_checked_fixture (tc, setup, teardown);
  tcase_add_test (tc, test_au_hevc_trail);
  tcase_add_test (tc, test_au_hevc_aud);
  tcase_add_test (tc, test_au_hevc_gate);
  tcase_add_test (tc, test_au_hevc_types);
  tcase_add_test (tc, test_au_hevc_short_idr);
  tcase_add_test (tc, test_au_hevc_tails);
  tcase_add_test (tc, test_au_hevc_gate3);
  tcase_add_test (tc, test_au_hevc_gate4);
  tcase_add_test (tc, test_au_hevc_time3);
  tcase_add_test (tc, test_au_hevc_time4);
  tcase_add_test (tc, test_au_hevc_gate0);
  tcase_add_test (tc, test_au_hevc_time0);
  suite_add_tcase (s, tc);
  return s;
}

GST_CHECK_MAIN (hevc_picture);
