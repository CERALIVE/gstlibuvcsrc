/* Parameter sets on their way to the pictures and to the saved file, through the real
 * callback, open and cache. Mock camera only. Each row of the table is one ctest case. */
#include <gst/check/gstcheck.h>
#include <string.h>
#include <unistd.h>
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"
#include "mock_libuvc.h"
#include "spspps_path.h"

/* A is saved before every row starts, B is the update. First HEVC, then AVC. */
#define V "\0\0\1\x40\1\xa1"
#define S "\0\0\1\x42\1\xa2"
#define P "\0\0\1\x44\1\xa3"
#define A V S P
#define W "\0\0\0\1\x40\1\xb1"
#define T "\0\0\0\1\x42\1\xb2"
#define Q "\0\0\0\1\x44\1\xb3"
#define B W T Q
#define Q3 "\0\0\1\x44\1\xb3"
#define I "\0\0\1\x26\1\x81"
#define D "\0\0\1\x2\1\x82"
#define AUD "\0\0\1\x46\1\x10"
#define SEI "\0\0\1\x4e\1\x91"
#define S7 "\0\0\1\x67\xa1"
#define P7 "\0\0\1\x68\xa2"
#define T7 "\0\0\0\1\x67\xb1"
#define Q7 "\0\0\0\1\x68\xb2"
#define Q73 "\0\0\1\x68\xb2"
#define I7 "\0\0\1\x65\x81"
#define D7 "\0\0\1\x41\x82"
#define F64 "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define F256 F64 F64 F64 F64
#define F1017 F256 F256 F256 F64 F64 F64 "0123456789abcdef0123456789abcdef0123456789abcdef" "012345678"
#define FULL T F1017
/* PPS of 1024 bytes, start code of three. After a padded SPS the file would read as 1025. */
#define LONG "\0\0\1\x44\1\xb4" F1017 "9"
#define LONG7 "\0\0\1\x68\xb4" F1017 "90"
#define FULL7 T7 F1017 "9"
#define Z16 "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"
#define Z256 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16 Z16
#define Z1024 Z256 Z256 Z256 Z256

typedef struct
{
  const char *data;
  gsize len;
} Bytes;
#define X(s) { s, sizeof (s) - 1 }

/* What happens first, one delivery, the pictures that come out, what is saved after it. */
typedef struct
{
  const char *event;
  Bytes in, out[2], saved;
} Step;

typedef struct
{
  const char *name;
  Step step[6];
} Row;

/* A broken set instead of a good one, then next to it. Neither is a whole update. */
#define BROKEN(name, set) { name, {{.in = X (W set Q I), .out = {X (W Q I)}}, \
          {.in = X (W set T Q I), .out = {X (B I)}}} }

static const Row rows[] = {
  {"late", {{.in = X (AUD A SEI I B), .out = {X (AUD SEI A I)}},
          {.in = X (I AUD D), .out = {X (B I), X (AUD D)}, .saved = X (B)}}},
  {"split", {{.in = X (W)}, {.in = X (Q)}, {.in = X (T T)},
          {.in = X (AUD SEI I), .out = {X (AUD SEI B I)}, .saved = X (B)}}},
  {"partial", {{.in = X (A D), .out = {X (D)}}, {.in = X (Q D), .out = {X (Q D)}},
          {.in = X (I), .out = {X (I)}}, {.in = X (Q I), .out = {X (Q I)}}}},
  {"delta", {{.in = X (AUD B D I), .out = {X (AUD B D), X (I)}}}},
  {"conflict", {{.in = X (W S T Q I), .out = {X (W S T Q I)}}}},
  {"carry", {{.in = X (W S)}, {.in = X (T Q I), .out = {X (W S T Q I)}},
          {.in = X (P)}, {.in = X (Q)}, {.in = X (I), .out = {X (Q I)}}}},
  {"repeat", {{.in = X (A D), .out = {X (D)}}, {.in = X (I), .out = {X (A I)}},
          {.in = X (V "\0\0\1\xc2\1\xa2" P I), .out = {X (A I)}}}},
  {"gate", {{"restart"}, {.in = X (B D)}, {.in = X (I), .out = {X (B I)}, .saved = X (B)}}},
  /* The same set with another start code or padded with a zero is no new set. Q and P are. */
  {"start4", {{"restart", X ("\0" P I), {X (A I)}}, {.in = X (A "\0" P I), .out = {X (A I)}},
          {.in = X ("\0" V "\0" S "\0" P I), .out = {X ("\0" V "\0" S "\0" P I)}},
          {.in = X (P "\0\0" I), .out = {X (A "\0" I)}}, {"restart", X (Q I), {X (Q I)}}}},
  {"start3", {{.in = X (B I), .out = {X (B I)}, .saved = X (B)},
          {"restart", X (Q3 I), {X (B I)}}, {"restart", X (P I), {X (P I)}}}},
  /* One set changes and another just loses its padding: the whole update is saved. */
  {"cold", {{.in = X (W T "\0" Q I), .out = {X (W T "\0" Q I)}, .saved = X (W T Q)},
          {.in = X (W T LONG I), .out = {X (W T LONG I)}, .saved = X (W T LONG)},
          {"cold", X (I), {X (W T LONG I)}}}},
  /* Padding goes out as it came, but is never saved: it would lengthen the next start code. */
  {"twice", {{.in = X ("\0" V "\0" S Q I), .out = {X ("\0" V "\0" S Q I)}, .saved = X ("\0" V "\0" S Q)},
          {.in = X (W T "\0\0\0" T LONG I), .out = {X (W T "\0\0\0" LONG I)}, .saved = X (W T LONG)},
          {"restart", X (I), {X (W T LONG I)}}, {"cold", X (I), {X (W T LONG I)}}}},
  {"long_first", {{.in = X (W LONG T "\0\0" I), .out = {X (W T "\0" LONG "\0" I)}, .saved = X (W T LONG)},
          {"restart", X (I), {X (W T LONG I)}}, {"cold", X (I), {X (W T LONG I)}}}},
  BROKEN ("forbidden", "\0\0\1\xc2\1\xb2"),
  BROKEN ("temporal", "\0\0\1\x42\x8\xb2"),
  BROKEN ("short", "\0\0\1\x42"),
  BROKEN ("empty", "\0\0\1\x42\1"),
  BROKEN ("zero", "\0\0\1\x42\1\0"),
  {"tail", {{.in = X (W T "\0\0\0\1")}, {.in = X (Q I), .out = {X (W Q I)}}}},
  {"limit", {{.in = X (W FULL "x" Q I), .out = {X (W Q I)}}, {.in = X (W FULL)},
          {.in = X (Q I), .out = {X (W FULL Q I)}, .saved = X (W FULL Q)}}},
  /* Padding does not count toward the limit, here with sets of exactly 1024 bytes without it. */
  {"padded", {{.in = X (W "\0\0" FULL "\0" Q "\0\0\0" I), .out = {X (W "\0\0" FULL "\0" Q "\0\0\0" I)},
              .saved = X (W FULL Q)},
          {"restart", X (I), {X (W FULL Q I)}}, {"cold", X (I), {X (W FULL Q I)}}}},
  {"padded_split", {{.in = X (W T)}, {.in = X (LONG Z1024)},
          {.in = X (AUD SEI I), .out = {X (AUD SEI W T LONG Z1024 I)}, .saved = X (W T LONG)},
          {.in = X (Q3 Z1024)}, {.in = X (D), .out = {X (Q3 Z1024 D)}}, {"cold", X (I), {X (W T LONG I)}}}},
  {"padded_twice", {{.in = X (W T T "\0" Q3 Z1024 I), .out = {X (W T Q Z1024 I)}, .saved = X (W T Q)},
          {"cold", X (I), {X (W T Q I)}}}},
  {"padded_first", {{.in = X (LONG "\0\0" W T "\0\0" I), .out = {X (W T "\0" LONG "\0\0" "\0" I)},
              .saved = X (W T LONG)}, {"cold", X (I), {X (W T LONG I)}}}},
  /* One byte too many that is no padding, then nothing but padding. The last is no set at all. */
  {"over", {{.in = X (W "\0\0" FULL "x\0" Q I), .out = {X (W "\0\0" Q I)}},
          {"oversized", X (W T LONG "9" Z1024 I), {X (W T "\0" I)}},
          {.in = X (W "\0\0\1\x42\1" Z1024 Q I), .out = {X (W Q I)}},
          {.in = X (W "\0\0\1\x42" Z1024 Q I), .out = {X (W Q I)}}, {.in = X (Z1024)},
          {"oversized", X (W "\0\0\1" Z1024 T Q I), {X ("\0\0\1" Z1024 B I)}, X (B)}}},
  {"avc", {{.in = X (Q7 I7), .out = {X (Q7 I7)}},
          {.in = X ("\0\0\1\xe7\xb1" Q7 I7), .out = {X (Q7 I7)}},
          {.in = X ("\0\0\1\x67" Q7 I7), .out = {X (Q7 I7)}}}},
  {"avc_start4", {{"restart", X ("\0" P7 I7), {X (S7 P7 I7)}}, {"restart", X (Q7 I7), {X (Q7 I7)}}}},
  {"avc_start3", {{.in = X (T7 Q7 I7), .out = {X (T7 Q7 I7)}, .saved = X (T7 Q7)},
          {"restart", X (Q73 I7), {X (T7 Q7 I7)}}, {"restart", X (P7 I7), {X (P7 I7)}}}},
  {"avc_cold", {{.in = X (T7 "\0" Q7 I7), .out = {X (T7 "\0" Q7 I7)}, .saved = X (T7 Q7)},
          {.in = X (T7 LONG7 I7), .out = {X (T7 LONG7 I7)}, .saved = X (T7 LONG7)},
          {"cold", X (I7), {X (T7 LONG7 I7)}}}},
  {"avc_twice", {{.in = X ("\0" S7 Q7 I7), .out = {X ("\0" S7 Q7 I7)}, .saved = X ("\0" S7 Q7)},
          {.in = X (T7 "\0\0\0" T7 LONG7 I7), .out = {X (T7 "\0\0\0" LONG7 I7)}, .saved = X (T7 LONG7)},
          {"restart", X (I7), {X (T7 LONG7 I7)}}, {"cold", X (I7), {X (T7 LONG7 I7)}}}},
  {"avc_long_first", {{.in = X (LONG7 T7 "\0\0" I7), .out = {X (T7 "\0" LONG7 "\0" I7)}, .saved = X (T7 LONG7)},
          {"restart", X (I7), {X (T7 LONG7 I7)}}, {"cold", X (I7), {X (T7 LONG7 I7)}}}},
  {"avc_padded", {{.in = X (FULL7 "\0" Q7 "\0\0\0" I7), .out = {X (FULL7 "\0" Q7 "\0\0\0" I7)}, .saved = X (FULL7 Q7)},
          {"restart", X (I7), {X (FULL7 Q7 I7)}}, {"cold", X (I7), {X (FULL7 Q7 I7)}}}},
  {"avc_padded_split", {{.in = X (T7)}, {.in = X (LONG7 Z1024)},
          {.in = X (I7), .out = {X (T7 LONG7 Z1024 I7)}, .saved = X (T7 LONG7)},
          {.in = X (Q73 Z1024)}, {.in = X (D7), .out = {X (Q73 Z1024 D7)}}, {"cold", X (I7), {X (T7 LONG7 I7)}}}},
  {"avc_padded_twice", {{.in = X (T7 T7 "\0" Q73 Z1024 I7), .out = {X (T7 Q7 Z1024 I7)}, .saved = X (T7 Q7)},
          {"cold", X (I7), {X (T7 Q7 I7)}}}},
  {"avc_padded_first", {{.in = X (LONG7 "\0\0" T7 "\0\0" I7), .out = {X (T7 "\0" LONG7 "\0\0" "\0" I7)},
              .saved = X (T7 LONG7)}, {"cold", X (I7), {X (T7 LONG7 I7)}}}},
  {"avc_over", {{.in = X (FULL7 "x\0" Q7 I7), .out = {X (Q7 I7)}},
          {"oversized", X (T7 "\0\0" LONG7 "9" Z1024 I7), {X (T7 "\0" "\0" I7)}},
          {.in = X ("\0\0\1\x67" Z1024 Q7 I7), .out = {X (Q7 I7)}}, {.in = X (Z1024)},
          {"oversized", X (T7 "\0\0\1" Z1024 Q7 I7), {X ("\0\0\1" Z1024 T7 Q7 I7)}, X (T7 Q7)}}},
  {"flush", {{.in = X (W T)}, {"flush", X (Q I), {X (Q I)}}}},
  {"gap", {{.in = X (W T)}, {"gap", X (Q I), {X (Q I)}}}},
  {"restart", {{.in = X (Q I), .out = {X (Q I)}}, {.in = X (W T)}, {"restart", X (I), {X (A I)}}}},
  {"reopen", {{.in = X (Q I), .out = {X (Q I)}}, {.in = X (W T)}, {"reopen", X (I), {X (A I)}}}},
  {"alloc", {{"alloc", X (B I)}, {.in = X (D), .out = {X (B D)}}, {.in = X (I), .out = {X (I)}}}},
  {"map", {{"restart"}, {"map", X (B I)}, {.in = X (D)},
          {.in = X (I), .out = {X (B I)}, .saved = X (B)}}},
  {"fill", {{"restart"}, {"fill", X (B I)}, {.in = X (D)},
          {.in = X (I), .out = {X (B I)}, .saved = X (B)}}},
  {"cancel", {{"restart"}, {"cancel", X (B I)}, {.in = X (D)}, {.in = X (I), .out = {X (A I)}}}},
  {"sibling", {{"sibling", X (I D), {X (I)}}, {.in = X (D), .out = {X (D)}}}},
  {"overtaken", {{"overtaken", X (I B I)}, {.in = X (D), .out = {X (D)}}}},
};

static const Step old_sets[] = { {.in = X (A I), .out = {X (A I)}, .saved = X (A)},
  {.in = X (S7 P7 I7), .out = {X (S7 P7 I7)}, .saved = X (S7 P7)} };
static const Step new_sets[] = { {.in = X (B I), .out = {X (B I)}, .saved = X (B)},
  {.in = X (T7 Q7 I7), .out = {X (T7 Q7 I7)}, .saved = X (T7 Q7)} };

static GstLibuvcH264Src *self;
static GstBaseSrc *src;
static GstBaseSrcClass *klass;
static char path[4096];
static Bytes saved;
static guint sequence, offset, writes, expected_writes, fills_to_fault;
static const char *fault = "";

#define IS(text, other) (g_strcmp0 (text, other) == 0)

static void
start (void)
{
  fail_unless (klass->start (src) && klass->negotiate (src));
  fail_unless (spspps_build_path (path, sizeof path, g_getenv ("HOME"), "0",
          self->frame_format == UVC_FRAME_FORMAT_H265, 1920, 1080) > 0);
}

static void
flush (void)
{
  fail_unless (klass->unlock (src) && klass->unlock_stop (src));
}

/* Saving must neither hold the lock nor repeat itself. */
int __real_rename (const char *, const char *);
int
__wrap_rename (const char *from, const char *to)
{
  fail_unless (IS (to, path) && GST_OBJECT_TRYLOCK (self));
  GST_OBJECT_UNLOCK (self);
  writes++;
  return __real_rename (from, to);
}

GstBuffer *__real_gst_buffer_new_allocate (GstAllocator *, gsize, GstAllocationParams *);
GstBuffer *
__wrap_gst_buffer_new_allocate (GstAllocator *allocator, gsize size, GstAllocationParams *params)
{
  if (!IS (fault, "alloc") || !fills_to_fault)
    return __real_gst_buffer_new_allocate (allocator, size, params);
  fills_to_fault = 0;
  return NULL;
}

gsize __real_gst_buffer_fill (GstBuffer *, gsize, gconstpointer, gsize);
gsize
__wrap_gst_buffer_fill (GstBuffer *buf, gsize at, gconstpointer bytes, gsize size)
{
  if (!fills_to_fault || --fills_to_fault)
    return __real_gst_buffer_fill (buf, at, bytes, size);
  if (IS (fault, "cancel") || IS (fault, "overtaken"))
    flush ();
  else if (IS (fault, "map"))
    return 0;                   /* what GStreamer returns without a writable mapping */
  else
    size--;
  return __real_gst_buffer_fill (buf, at, bytes, size);
}

static void
prepare (const char *event)
{
  if (IS (event, "flush")) {
    flush ();
  } else if (IS (event, "gap")) {
    sequence++;
  } else if (IS (event, "restart") || IS (event, "cold")) {
    klass->stop (src);
    if (IS (event, "cold"))
      g_clear_pointer (&self->header_index, g_free);    /* read the file like a new process */
    start ();
    offset = 0;
  } else if (IS (event, "reopen")) {
    fail_unless (gst_libuvc_h264_src_reconnect (self));
  } else if (IS (event, "oversized")) {
    fail_unless_equals_int (self->header_warnings, 1);  /* SET_OVERSIZED and nothing else */
  } else if (event) {
    fault = event;
    fills_to_fault = IS (event, "sibling") || IS (event, "overtaken") ? 2 : 1;
    offset += IS (event, "overtaken");  /* the first picture counts, then goes in the flush */
  }
}

static void
play (const Step *step)
{
  prepare (step->event);
  GAsyncQueue *queue = self->frame_queue;
  GstClockTime base = self->base_time, last = self->prev_pts;
  gboolean open = self->had_idr;
  if (step->in.len) {
    uvc_frame_t frame = {.data = g_memdup2 (step->in.data, step->in.len),
      .data_bytes = step->in.len, .frame_format = self->frame_format, .sequence = ++sequence };
    frame_callback (&frame, self);
    memset (frame.data, 0xcc, step->in.len);    /* libuvc reuses its buffer */
    g_free (frame.data);
  }
  fail_unless (!fills_to_fault, "fault not reached");

  guint count = 0;
  for (; count < 2 && step->out[count].len; count++) {
    const Bytes *want = &step->out[count];
    GstBuffer *buf = g_async_queue_try_pop (self->frame_queue);
    fail_unless (buf != NULL, "missing picture");
    g_print ("picture %" G_GUINT64_FORMAT ": %zu bytes, expected %u: %zu\n",
        GST_BUFFER_OFFSET (buf), gst_buffer_get_size (buf), offset, want->len);
    fail_unless (gst_buffer_get_size (buf) == want->len &&
        !gst_buffer_memcmp (buf, 0, want->data, want->len), "wrong bytes in a picture");
    fail_unless_equals_uint64 (GST_BUFFER_OFFSET (buf), offset++);
    gst_buffer_unref (buf);
  }
  fail_unless (!g_async_queue_length (self->frame_queue), "unexpected picture");

  if (step->saved.len && step->saved.data != saved.data) {
    saved = step->saved;
    expected_writes++;
  }
  g_autofree gchar *file = NULL;
  gsize len = 0;
  g_file_get_contents (path, &file, &len, NULL);
  fail_unless (len == saved.len && (!len || !memcmp (file, saved.data, len)), "wrong sets saved");
  fail_unless_equals_int (writes, expected_writes);
  fail_unless (count || queue != self->frame_queue || (base == self->base_time &&
          last == self->prev_pts && open == self->had_idr), "state moved without a picture");
}

static gint64
no_delay (GstLibuvcH264Src *element, gint attempt, guint seconds)
{
  (void) element, (void) attempt, (void) seconds;
  return 0;
}

GST_START_TEST (test_live_headers)
{
  const Row *row = rows;
  while (!IS (row->name, g_getenv ("HEADER_CASE")))
    fail_unless (++row < rows + G_N_ELEMENTS (rows), "no such row");
  gboolean avc = g_str_has_prefix (row->name, "avc");
  g_autofree gchar *home = g_dir_make_tmp ("live-headers-XXXXXX", NULL);
  fail_unless (home && g_setenv ("HOME", home, TRUE));
  mock_uvc_reset ();
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_SILENT);
  mock_uvc_set_frame_format (avc ? UVC_FRAME_FORMAT_H264 : UVC_FRAME_FORMAT_H265);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (no_delay);
  self = g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL);
  self->clock = gst_system_clock_obtain ();
  src = GST_BASE_SRC (self);
  klass = GST_BASE_SRC_GET_CLASS (src);
  GST_PAD_MODE (GST_BASE_SRC_PAD (src)) = GST_PAD_MODE_PUSH;
  GST_PAD_UNSET_FLUSHING (GST_BASE_SRC_PAD (src));
  start ();

  /* Twice each: repeated sets are not written again. */
  play (&old_sets[avc]);
  play (&old_sets[avc]);
  for (const Step *step = row->step; step < row->step + G_N_ELEMENTS (row->step) &&
      (step->event || step->in.len); step++)
    play (step);
  play (&new_sets[avc]);
  play (&new_sets[avc]);

  klass->stop (src);
  gst_clear_object (&self->clock);
  gst_object_unref (self);
  g_autofree gchar *dir = g_path_get_dirname (path);
  fail_unless (!unlink (path) && !rmdir (dir) && !rmdir (home));
}
GST_END_TEST;

static Suite *
live_headers_suite (void)
{
  Suite *s = suite_create ("live-headers");
  TCase *tc = tcase_create ("callback");
  tcase_add_test (tc, test_live_headers);
  suite_add_tcase (s, tc);
  return s;
}

GST_CHECK_MAIN (live_headers);
