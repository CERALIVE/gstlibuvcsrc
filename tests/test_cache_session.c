#include <gst/check/gstcheck.h>
#include <string.h>
#include <unistd.h>
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"
#include "mock_libuvc.h"
#include "spspps_path.h"

#define AVC UVC_FRAME_FORMAT_H264
#define HEVC UVC_FRAME_FORMAT_H265
#define A "serial:CAM-A"
#define B "serial:CAM-B"
#define BUS "bus:01:07"
#define AVC_DEFAULTS "\0\0\0\1\x67\x64\0\x34\xac\x4d\0\xf0\x04\x4f\xcb\x35\x01\x01\x01\x40" \
    "\0\0\xfa\0\0\x3a\x98\x03\xc7\x0c\xa8\0\0\0\1\x68\xee\x3c\xb0"
/* The same sets without a frame rate, made by hand: test_session_builtin_no_rate. */
#define AVC_NO_RATE "\0\0\0\1\x67\x64\0\x34\xac\x4d\0\xf0\x04\x4f\xcb\x35\x01\x01\x01\x07" \
    "\x8e\x19\x50\0\0\0\1\x68\xee\x3c\xb0"
#define AVC_SETS "\0\0\0\1\x67\xab\0\0\0\1\x68\xcd"
#define VPS_A "\0\0\0\1\x40\x01\xa1"
#define VPS_B "\0\0\0\1\x40\x01\xb1"
#define SETS_A VPS_A "\0\0\0\1\x42\x01\xa2\0\0\0\1\x44\x01\xa3"
#define SETS_B VPS_B "\0\0\0\1\x42\x01\xb2\0\0\0\1\x44\x01\xb3"
#define AUD "\0\0\0\1\x46\x01\x10"
#define IDR "\0\0\0\1\x26\x01\x80"
#define AVC_IDR "\0\0\0\1\x65\x88"
#define AVC_P "\0\0\0\1\x41\x9a"
/* Real bytes of a DJI Osmo Pocket 3 (2ca3:0023), captured on the ROCK on 2026-12-21. Name
 * and SHA-256 of each file in tests/corpus/pocket3; tests/README.md says where it was cut. */
#define SETS_2160 "pocket3-2160-sets.h264", \
    "2a37621424d5be8fe301a178b86ce386c5f3be27cf76abe146fa9ae22bbfa5db"
#define IDR_2160 "pocket3-2160-idr.h264", \
    "0023b1e2a25a930585adaebe97017159cd3207bac8cd589f48b08e0b1f5048e3"
#define AU_1080 "pocket3-1080-au.h264", \
    "d29b9a5950b431bbeb57e4ab50a24b074f9d7ff126900ce803d0ae2ad6e95da0"
#define INTERVAL_30 333333u
#define INTERVAL_25 400000u
#define INTERVAL_24 416666u
#define INTERVAL_2997 333667u
#define INTERVAL_50 200000u
#define INTERVAL_5994 166833u
#define INTERVAL_60 166666u

/* The camera's first access unit in each of the 13 H.264 modes it opens, from the board
 * captures of 2026-12-21 (firmware 01.06.10.04), cut where its encoder restarted: its SPS and
 * PPS as sent, POCKET3_SETS bytes, then the first 64 bytes of the IDR behind them. */
#define POCKET3_SETS 39
typedef struct
{
  gint width, height;
  guint32 interval;
  guint fps;
  const char *name, *sha256;
} Pocket3Mode;

static const Pocket3Mode pocket3_modes[] = {
  {1280, 720, INTERVAL_30, 30, "pocket3-1280x720-30-au.h264",
      "779fa5d3fc8c4f9a82a87f09d607f74b8bc15bc6a9b8411099e8dfa6c348e618"},
  {1280, 720, INTERVAL_25, 25, "pocket3-1280x720-25-au.h264",
      "d66b8c385fbf8921543bb0d11c169acef6d8184a2275be21d813dd850926b01a"},
  {1920, 1080, INTERVAL_30, 30, "pocket3-1920x1080-30-au.h264",
      "bb989a2841897a091b46eb4ebe016b21b019d8202386ff7eb8ac7b9a55699302"},
  {1920, 1080, INTERVAL_25, 25, "pocket3-1920x1080-25-au.h264",
      "10e68cd80d4cdff159d1bb7bc8e68ab5da39e6bf6b0cb12910ec25a11d3d1321"},
  {1920, 1080, INTERVAL_24, 24, "pocket3-1920x1080-24-au.h264",
      "11d03322baf2a40e4b3b87070a7ac579f099b4fc2ce5fda5e5c9141b054878f7"},
  {720, 1280, INTERVAL_30, 30, "pocket3-720x1280-30-au.h264",
      "087c104d7c1a0c3bb9a671732266f72c22b68454ca5907d61136b495e8895a6d"},
  {720, 1280, INTERVAL_25, 25, "pocket3-720x1280-25-au.h264",
      "31b41ac90f69708d25958db3bd18769b409ee88a1d4f364a0bf1ca8e69a55e15"},
  {1080, 1920, INTERVAL_30, 30, "pocket3-1080x1920-30-au.h264",
      "d578e38a17a2e56d0a319d35216734ff965e577f959df3008992233f91873241"},
  {1080, 1920, INTERVAL_25, 25, "pocket3-1080x1920-25-au.h264",
      "df4465c468d3d02ed2ed46fd07696c18a0c132de0e72a4ea6e3b0bf251236bcb"},
  {1080, 1920, INTERVAL_24, 24, "pocket3-1080x1920-24-au.h264",
      "ffaa8d3104b0a90f68fd91231002166133cebb7881814238f047cd85a3eab159"},
  {3840, 2160, INTERVAL_30, 30, "pocket3-3840x2160-30-au.h264",
      "a6176b5f2d9cbe3e57615edd104e0cf81cff541ab228c17c2e099d367a2e11d3"},
  {3840, 2160, INTERVAL_25, 25, "pocket3-3840x2160-25-au.h264",
      "6b35fbadf5f25a9153c29a1aad6ae53489beca8264fc8bdf1d9d70b1a9047cb9"},
  {3840, 2160, INTERVAL_24, 24, "pocket3-3840x2160-24-au.h264",
      "2c4f9b49bf2a53b9aa87b754596af0903bea12813bbee58656f68bba60196822"},
};

static GstLibuvcH264Src *self;
static GstBaseSrc *src;
static GstBaseSrcClass *klass;
static char path_a[4096], path_b[4096], path_small[4096], path_bus[4096];
static char path_avc[4096];
static gchar *home, *old_home;
static guint warnings;
static gboolean start_fails;    /* the next uvc_start_streaming(), once */
static GBytes *leftover;        /* sent as soon as a stream starts, if set */
static GBytes *first_picture;   /* sent after it, if set */
static gboolean hold_ends;      /* the wait for the camera's own sets is over between the two */

static void
cache_path (char *path, const char *index, int height)
{
  fail_unless (spspps_build_path (path, 4096, g_getenv ("HOME"), index,
          1, 1920, height) > 0);
}

static gint64
no_delay (GstLibuvcH264Src *s, gint attempt, guint seconds)
{
  (void) s;
  (void) attempt;
  (void) seconds;
  return 0;
}

static void
new_source (void)
{
  self = g_object_new (GST_TYPE_LIBUVC_H264_SRC, "index", A, NULL);
  src = GST_BASE_SRC (self);
  klass = GST_BASE_SRC_GET_CLASS (src);
  /* Negotiation needs a pad that takes caps. An inactive one refuses them. */
  GST_PAD_MODE (GST_BASE_SRC_PAD (src)) = GST_PAD_MODE_PUSH;
  GST_PAD_UNSET_FLUSHING (GST_BASE_SRC_PAD (src));
  self->clock = gst_system_clock_obtain ();
}

static void
setup (void)
{
  mock_uvc_reset ();
  warnings = 0;
  hold_ends = FALSE;
  mock_uvc_set_device_count (2);
  mock_uvc_set_device_descriptor (0, 1, 2, "CAM-A", 1, 7);
  mock_uvc_set_device_descriptor (1, 1, 2, "CAM-B", 1, 8);
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_SILENT);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (no_delay);
  new_source ();
  old_home = g_strdup (g_getenv ("HOME"));
  home = g_dir_make_tmp ("cache-session-XXXXXX", NULL);
  fail_unless (home && g_setenv ("HOME", home, TRUE));
  cache_path (path_a, A, 1080);
  cache_path (path_b, B, 1080);
  cache_path (path_small, A, 720);
  cache_path (path_bus, BUS, 1080);
  fail_unless (spspps_build_path (path_avc, sizeof path_avc, home, A,
          0, 1920, 1080) > 0);
  g_autofree gchar *dir = g_path_get_dirname (path_a);
  fail_unless (g_mkdir_with_parents (dir, 0700) == 0);
}

static void
count_warnings (GstDebugCategory * category, GstDebugLevel level,
    const gchar * file, const gchar * function, gint line, GObject * object,
    GstDebugMessage * message, gpointer data)
{
  (void) category, (void) file, (void) function, (void) line, (void) message;
  if (object == data && level == GST_LEVEL_WARNING)
    warnings++;
}

/* Device 0 streams width x height at one frame interval from now on, and warnings are counted. */
static void
geometry (gint width, gint height, guint32 interval)
{
  mock_uvc_set_format_mode (MOCK_UVC_FORMAT_CUSTOM_GEOMETRY);
  mock_uvc_set_geometry (width, height, interval);
  gst_debug_set_active (TRUE);
  gst_debug_set_threshold_for_name ("libuvch264src", GST_LEVEL_WARNING);
  gst_debug_add_log_function (count_warnings, self, NULL);
}

static void
pocket3 (gint width, gint height, guint32 interval)
{
  mock_uvc_set_device_descriptor (0, 0x2ca3, 0x0023, "CAM-A", 1, 7);
  geometry (width, height, interval);
}

static GBytes *
fixture (const char *name, const char *sha256)
{
  g_autofree gchar *path = g_build_filename (POCKET3_FIXTURES, name, NULL);
  gchar *data = NULL;
  gsize len = 0;
  fail_unless (g_file_get_contents (path, &data, &len, NULL), "cannot read %s", path);
  g_autofree gchar *sum = g_compute_checksum_for_data (G_CHECKSUM_SHA256,
      (const guchar *) data, len);
  fail_unless (g_str_equal (sum, sha256), "%s is not the sealed fixture: %s", name, sum);
  return g_bytes_new_take (data, len);
}

static GBytes *
pocket3_au (gint width, gint height, guint fps)
{
  for (gsize i = 0; i < G_N_ELEMENTS (pocket3_modes); i++) {
    const Pocket3Mode *m = &pocket3_modes[i];
    if (m->width == width && m->height == height && m->fps == fps)
      return fixture (m->name, m->sha256);
  }
  fail ("no Pocket 3 fixture at %dx%d and %u fps", width, height, fps);
  return NULL;
}

/* The camera's SPS and PPS at the head of one of those access units. */
static GBytes *
sets_of (GBytes * au)
{
  return g_bytes_new_from_bytes (au, 0, POCKET3_SETS);
}

/* The IDR behind them, alone. */
static GBytes *
idr_of (GBytes * au)
{
  GBytes *idr = g_bytes_new_from_bytes (au, POCKET3_SETS, g_bytes_get_size (au) - POCKET3_SETS);
  fail_unless (!memcmp (g_bytes_get_data (idr, NULL), "\0\0\0\1\x65", 5), "no IDR behind the sets");
  return idr;
}

typedef struct
{
  const guint8 *bytes;
  gsize len, bit;
} Bits;

static guint
read_bits (Bits * r, guint n)
{
  guint value = 0;
  while (n--) {
    fail_unless (r->bit < r->len * 8, "SPS ends early");
    value = value << 1 | ((r->bytes[r->bit / 8] >> (7 - r->bit % 8)) & 1);
    r->bit++;
  }
  return value;
}

static guint
read_golomb (Bits * r)
{
  guint zeros = 0;
  while (!read_bits (r, 1))
    zeros++;
  return (1u << zeros) - 1 + read_bits (r, zeros);
}

/* What an SPS says, and its payload without emulation prevention, up to the stop bit. */
typedef struct
{
  guint8 rbsp[64];
  gsize bits;
  gsize timing_flag;            /* where timing_info_present_flag stands */
  gboolean timing;
  guint units, scale;           /* 0 without timing */
  guint profile, level, refs, width, height, reorder, buffered;
} Sps;

/* The SPS at the head of an access unit, read to its stop bit as a decoder reads it (H.264
 * 7.3.2.1.1, E.1.1). Only as much of the syntax as these High profile, 4:2:0, progressive
 * sets without scaling lists or HRD use; anything else fails the test. */
static void
read_sps (GBytes * au, Sps * sps)
{
  gsize len = 0;
  const guint8 *p = g_bytes_get_data (au, &len);
  fail_unless (len > 5 && !memcmp (p, "\0\0\0\1\x67", 5), "no SPS in front");
  memset (sps, 0, sizeof *sps);
  guint8 *rbsp = sps->rbsp;
  gsize n = 0;
  guint zeros = 0;
  for (gsize i = 5; i < len && !(zeros >= 2 && p[i] <= 1); i++) {
    if (zeros >= 2 && p[i] == 3) {
      zeros = 0;                /* emulation prevention byte */
      continue;
    }
    fail_unless (n < sizeof sps->rbsp);
    zeros = p[i] ? 0 : zeros + 1;
    rbsp[n++] = p[i];
  }
  sps->bits = n * 8;
  while (sps->bits && !((rbsp[(sps->bits - 1) / 8] >> (7 - (sps->bits - 1) % 8)) & 1))
    sps->bits--;                /* alignment, and zeros of the next start code */
  fail_unless (sps->bits > 0, "no stop bit");
  sps->bits--;
  Bits r = { rbsp, n, 0 };
  sps->profile = read_bits (&r, 8);
  fail_unless (sps->profile == 100);
  read_bits (&r, 8);            /* constraint flags */
  sps->level = read_bits (&r, 8);
  read_golomb (&r);             /* seq_parameter_set_id */
  fail_unless (read_golomb (&r) == 1);  /* chroma_format_idc 4:2:0 */
  read_golomb (&r);             /* bit depths */
  read_golomb (&r);
  read_bits (&r, 1);            /* qpprime_y_zero_transform_bypass_flag */
  fail_unless (!read_bits (&r, 1));     /* seq_scaling_matrix_present_flag */
  read_golomb (&r);             /* log2_max_frame_num_minus4 */
  fail_unless (read_golomb (&r) == 2);  /* pic_order_cnt_type with no fields */
  sps->refs = read_golomb (&r);
  read_bits (&r, 1);            /* gaps_in_frame_num_value_allowed_flag */
  guint mbs_wide = read_golomb (&r) + 1, mbs_high = read_golomb (&r) + 1;
  fail_unless (read_bits (&r, 1));      /* frame_mbs_only_flag */
  read_bits (&r, 1);            /* direct_8x8_inference_flag */
  guint crop[4] = { 0 };
  if (read_bits (&r, 1))
    for (guint i = 0; i < 4; i++)
      crop[i] = read_golomb (&r);
  sps->width = mbs_wide * 16 - 2 * (crop[0] + crop[1]);
  sps->height = mbs_high * 16 - 2 * (crop[2] + crop[3]);
  fail_unless (read_bits (&r, 1));      /* vui_parameters_present_flag */
  if (read_bits (&r, 1) && read_bits (&r, 8) == 255)    /* aspect_ratio_info_present_flag */
    read_bits (&r, 32);
  if (read_bits (&r, 1))        /* overscan_info_present_flag */
    read_bits (&r, 1);
  if (read_bits (&r, 1)) {      /* video_signal_type_present_flag */
    read_bits (&r, 4);
    if (read_bits (&r, 1))      /* colour_description_present_flag */
      read_bits (&r, 24);
  }
  if (read_bits (&r, 1)) {      /* chroma_loc_info_present_flag */
    read_golomb (&r);
    read_golomb (&r);
  }
  sps->timing_flag = r.bit;
  sps->timing = read_bits (&r, 1);
  if (sps->timing) {
    sps->units = read_bits (&r, 32);
    sps->scale = read_bits (&r, 32);
    read_bits (&r, 1);          /* fixed_frame_rate_flag */
  }
  fail_unless (!read_bits (&r, 2));     /* no NAL and no VCL HRD */
  read_bits (&r, 1);            /* pic_struct_present_flag */
  fail_unless (read_bits (&r, 1));      /* bitstream_restriction_flag */
  read_bits (&r, 1);            /* motion_vectors_over_pic_boundaries_flag */
  for (guint i = 0; i < 4; i++)
    read_golomb (&r);           /* bytes per picture, bits per macroblock, vector lengths */
  sps->reorder = read_golomb (&r);
  sps->buffered = read_golomb (&r);
  fail_unless (r.bit == sps->bits, "SPS read to bit %zu, its stop bit is %zu", r.bit, sps->bits);
}

/* The picture size and frame rate it describes. */
static void
sps_mode (GBytes * au, guint * width, guint * height, guint * fps)
{
  Sps sps;
  read_sps (au, &sps);
  *width = sps.width;
  *height = sps.height;
  fail_unless (sps.timing, "the SPS states no frame rate");
  fail_unless (sps.units && sps.scale % (2 * sps.units) == 0,
      "time_scale %u, num_units_in_tick %u", sps.scale, sps.units);
  *fps = sps.scale / (2 * sps.units);
}

static void
teardown (void)
{
  klass->stop (src);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
  gst_object_unref (self->clock);
  self->clock = NULL;
  gst_object_unref (self);
  gst_debug_remove_log_function (count_warnings);
  if (old_home)
    g_setenv ("HOME", old_home, TRUE);
  else
    g_unsetenv ("HOME");
  g_free (old_home);
  unlink (path_a);
  unlink (path_b);
  unlink (path_bus);
  unlink (path_small);
  unlink (path_avc);
  g_autofree gchar *dir = g_path_get_dirname (path_a);
  fail_unless (rmdir (dir) == 0 && rmdir (home) == 0);
  g_free (home);
}

static void
start (enum uvc_frame_format format)
{
  mock_uvc_set_frame_format (format);
  fail_unless (klass->start (src) && klass->negotiate (src));
  fail_unless (self->frame_format == format);
}

/* The camera's next open, by a new element as in the engine. */
static void
next_open (gint width, gint height)
{
  klass->stop (src);
  gst_clear_object (&self->clock);
  gst_object_unref (self);
  new_source ();
  mock_uvc_set_geometry (width, height, INTERVAL_30);
  start (AVC);
}

static void
send_frame (const void *data, gsize size)
{
  uvc_frame_t frame = { .data = (void *) data, .data_bytes = size,
    .frame_format = self->frame_format };
  frame_callback (&frame, self);
}

/* The bytes of `buf`, which is released. */
static GBytes *
take_bytes (GstBuffer * buf)
{
  gint more = g_async_queue_length (self->frame_queue);
  fail_unless (buf && !more, "%d more pictures came out", more);
  GstMapInfo map;
  fail_unless (gst_buffer_map (buf, &map, GST_MAP_READ));
  GBytes *au = g_bytes_new (map.data, map.size);
  gst_buffer_unmap (buf, &map);
  gst_buffer_unref (buf);
  return au;
}

/* One delivery in, the one access unit it gives out. */
static GBytes *
deliver (const void *data, gsize size)
{
  send_frame (data, size);
  return take_bytes (g_async_queue_try_pop (self->frame_queue));
}

uvc_error_t __real_uvc_start_streaming (uvc_device_handle_t *, uvc_stream_ctrl_t *,
    uvc_frame_callback_t *, void *, uint8_t);
uvc_error_t
__wrap_uvc_start_streaming (uvc_device_handle_t * devh, uvc_stream_ctrl_t * ctrl,
    uvc_frame_callback_t * cb, void *user, uint8_t flags)
{
  if (start_fails) {
    start_fails = FALSE;
    return UVC_ERROR_NO_MEM;
  }
  uvc_error_t res = __real_uvc_start_streaming (devh, ctrl, cb, user, flags);
  if (leftover && self->resize_deadline)
    self->resize_deadline = G_MAXINT64; /* a slow machine cannot end the wait before it */
  if (res == UVC_SUCCESS && leftover)
    send_frame (g_bytes_get_data (leftover, NULL), g_bytes_get_size (leftover));
  if (hold_ends)
    self->resize_deadline = g_get_monotonic_time ();
  if (res == UVC_SUCCESS && first_picture)
    send_frame (g_bytes_get_data (first_picture, NULL), g_bytes_get_size (first_picture));
  return res;
}

/* The one access unit create() gives out when the camera sends `old`, if any, and then `in` as
 * soon as it has started. */
static GBytes *
first_out (GBytes * old, GBytes * in)
{
  GstBuffer *buf = NULL;
  leftover = old;
  first_picture = in;
  GstFlowReturn flow = GST_PUSH_SRC_GET_CLASS (src)->create (GST_PUSH_SRC (src), &buf);
  leftover = first_picture = NULL;
  fail_unless (flow == GST_FLOW_OK && !start_fails, "%s", gst_flow_get_name (flow));
  return take_bytes (buf);
}

/* The same when the first start fails and the retry starts the camera. */
static GBytes *
retried_start (GBytes * in)
{
  start_fails = TRUE;
  return first_out (NULL, in);
}

static void
picture (const char *data, gsize size, const char *expected, gsize length)
{
  g_autoptr (GBytes) au = deliver (data, size);
  gsize got = 0;
  const guint8 *bytes = g_bytes_get_data (au, &got);
  gboolean match = got == length && !memcmp (bytes, expected, length);
  g_print ("device=%d size=%zu expected=%zu exact=%d\n",
      mock_uvc_opened_device_index (), got, length, match);
  fail_unless (match, "wrong access unit for opened session");
}

#define CHECK_AU(data, expected) picture (data, sizeof (data) - 1, expected, sizeof (expected) - 1)

/* `au` is `front` (NULL: nothing) followed by `in` itself. */
static void
expect_front (GBytes * au, GBytes * in, GBytes * front)
{
  gsize len = 0, n = 0;
  const guint8 *picture = g_bytes_get_data (in, &len);
  g_autoptr (GByteArray) want = g_byte_array_new ();
  if (front) {
    const guint8 *sets = g_bytes_get_data (front, &n);
    g_byte_array_append (want, sets, (guint) n);
  }
  g_byte_array_append (want, picture, (guint) len);
  gboolean match = g_bytes_get_size (au) == want->len &&
      !memcmp (g_bytes_get_data (au, NULL), want->data, want->len);
  g_print ("device=%d size=%zu expected=%u exact=%d\n",
      mock_uvc_opened_device_index (), g_bytes_get_size (au), want->len, match);
  fail_unless (match, "wrong headers in front of the picture");
}

/* Delivers `in` and expects `front` in front of it. */
static GBytes *
check_front (GBytes * in, GBytes * front)
{
  GBytes *au = deliver (g_bytes_get_data (in, NULL), g_bytes_get_size (in));
  expect_front (au, in, front);
  return au;
}

#define CHECK_FRONT(in, front) g_bytes_unref (check_front (in, front))

/* A whole update from the camera: its sets, then the picture. */
static GBytes *
after_sets (GBytes * sets, GBytes * picture)
{
  GByteArray *both = g_byte_array_new ();
  g_byte_array_append (both, g_bytes_get_data (sets, NULL), (guint) g_bytes_get_size (sets));
  g_byte_array_append (both, g_bytes_get_data (picture, NULL),
      (guint) g_bytes_get_size (picture));
  return g_byte_array_free_to_bytes (both);
}

GST_START_TEST (test_session_avc)
{
  start (AVC);
  CHECK_AU (AVC_IDR, AVC_DEFAULTS AVC_IDR);
  klass->stop (src);
  start (HEVC);
  CHECK_AU (SETS_A IDR, SETS_A IDR);
  klass->stop (src);
  start (AVC);
  CHECK_AU (AVC_IDR, AVC_DEFAULTS AVC_IDR);
  fail_unless (self->vps_length == 0);
}
GST_END_TEST;

GST_START_TEST (test_session_hevc)
{
  start (HEVC);
  CHECK_AU (AUD IDR, AUD IDR);
}
GST_END_TEST;

GST_START_TEST (test_session_codec)
{
  start (AVC);
  CHECK_AU (AVC_SETS AVC_IDR, AVC_SETS AVC_IDR);
  klass->stop (src);
  start (HEVC);
  CHECK_AU (IDR, IDR);
}
GST_END_TEST;

GST_START_TEST (test_session_selector)
{
  start (HEVC);
  CHECK_AU (SETS_A IDR, SETS_A IDR);
  klass->stop (src);
  g_object_set (self, "index", B, NULL);
  start (HEVC);
  fail_unless (mock_uvc_opened_device_index () == 1);
  CHECK_AU (IDR, IDR);
}
GST_END_TEST;

GST_START_TEST (test_session_geometry)
{
  start (HEVC);
  CHECK_AU (SETS_A IDR, SETS_A IDR);
  klass->stop (src);
  mock_uvc_set_format_mode (MOCK_UVC_FORMAT_CUSTOM_GEOMETRY);
  mock_uvc_set_geometry (1280, 1080, 333333);
  start (HEVC);
  CHECK_AU (IDR, IDR);
  klass->stop (src);
  mock_uvc_set_geometry (1920, 1080, 333333);
  start (HEVC);
  CHECK_AU (IDR, SETS_A IDR);
  klass->stop (src);
  mock_uvc_set_geometry (1920, 720, 333333);
  fail_unless (g_file_set_contents (path_small, VPS_B, sizeof VPS_B - 1, NULL));
  start (HEVC);
  CHECK_AU (AUD IDR, AUD IDR);
  /* Each size reads its own file: A for 1080 lines, now a whole B for 720. */
  fail_unless (g_file_set_contents (path_small, SETS_B, sizeof SETS_B - 1, NULL));
  klass->stop (src);
  mock_uvc_set_geometry (1920, 1080, 333333);
  start (HEVC);
  CHECK_AU (AUD IDR, AUD SETS_A IDR);
  klass->stop (src);
  mock_uvc_set_geometry (1920, 720, 333333);
  start (HEVC);
  CHECK_AU (AUD IDR, AUD SETS_B IDR);
}
GST_END_TEST;

GST_START_TEST (test_session_reopen)
{
  start (HEVC);
  CHECK_AU (SETS_A IDR, SETS_A IDR);
  fail_unless (unlink (path_a) == 0);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  CHECK_AU (AUD IDR, AUD SETS_A IDR);
}
GST_END_TEST;

GST_START_TEST (test_session_restart)
{
  start (HEVC);
  CHECK_AU (IDR, IDR);
  klass->stop (src);
  fail_unless (self->opened_index == NULL);
  fail_unless (g_file_set_contents (path_a, SETS_B, sizeof SETS_B - 1, NULL));
  start (HEVC);
  CHECK_AU (IDR, SETS_B IDR);
  CHECK_AU (SETS_A IDR, SETS_A IDR);
  klass->stop (src);
  fail_unless (g_file_set_contents (path_a, SETS_B, sizeof SETS_B - 1, NULL));
  start (HEVC);
  CHECK_AU (AUD IDR, AUD SETS_A IDR);
}
GST_END_TEST;

GST_START_TEST (test_session_reload)
{
  start (HEVC);
  CHECK_AU (SETS_A IDR, SETS_A IDR);
  fail_unless (g_file_set_contents (path_b, SETS_B, sizeof SETS_B - 1, NULL));
  g_object_set (self, "index", B, NULL);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  fail_unless (mock_uvc_opened_device_index () == 1);
  CHECK_AU (AUD IDR, AUD SETS_B IDR);
}
GST_END_TEST;

static gpointer
edit_index (gpointer data)
{
  g_object_set (data, "index", B, NULL);
  return NULL;
}

static void
check_write (const char *path)
{
  CHECK_AU (SETS_A IDR, SETS_A IDR);
  g_autofree gchar *bytes = NULL;
  gsize len;
  gboolean saved = g_file_get_contents (path, &bytes, &len, NULL);
  gboolean redirected = access (path_b, F_OK) == 0;
  g_print ("opened=%d pending=%d\n", saved, redirected);
  fail_unless (saved && !redirected, "cache write followed pending index");
  fail_unless (len == sizeof SETS_A - 1 && !memcmp (bytes, SETS_A, len));
}

GST_START_TEST (test_session_setter)
{
  mock_uvc_set_frame_format (HEVC);
  fail_unless (klass->start (src) && mock_uvc_opened_device_index () == 0);
  /* Force the setter between selection and the first cache read. */
  g_thread_join (g_thread_new ("edit-index", edit_index, self));
  fail_unless (g_file_set_contents (path_a, SETS_B, sizeof SETS_B - 1, NULL));
  fail_unless (klass->negotiate (src));
  CHECK_AU (IDR, SETS_B IDR);
  fail_unless (unlink (path_a) == 0);
  check_write (path_a);
}
GST_END_TEST;

GST_START_TEST (test_session_bus)
{
  g_object_set (self, "index", BUS, NULL);
  start (HEVC);
  g_thread_join (g_thread_new ("edit-index", edit_index, self));
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  fail_unless (mock_uvc_opened_device_index () == 0);
  check_write (path_bus);
}
GST_END_TEST;

static gint64
edit_during_reopen (GstLibuvcH264Src *s, gint attempt, guint seconds)
{
  g_thread_join (g_thread_new ("edit-index", edit_index, s));
  return no_delay (s, attempt, seconds);
}

GST_START_TEST (test_session_pending)
{
  g_object_set (self, "index", "0", NULL);
  start (HEVC);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (edit_during_reopen);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  fail_unless (mock_uvc_opened_device_index () == 0);
  char ordinal[4096];
  cache_path (ordinal, "0", 1080);
  check_write (ordinal);
  fail_unless (unlink (ordinal) == 0);
}
GST_END_TEST;

/* The camera's own 4K sets, never the 1080p ones, when it sends none at 3840x2160. A reopen
 * chooses them again from what negotiation read, without reading a descriptor for it. */
GST_START_TEST (test_session_builtin_2160)
{
  g_autoptr (GBytes) sets = fixture (SETS_2160);
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  /* Every open enumerates both cameras, one read each. Only negotiation adds a read. */
  const int cameras = 2;
  g_object_set (self, "index", "0", NULL);
  hold_ends = TRUE;
  pocket3 (3840, 2160, INTERVAL_30);
  start (AVC);
  fail_unless (mock_uvc_descriptor_open_count () == cameras + 1, "%d descriptor reads to start",
      mock_uvc_descriptor_open_count ());
  g_autoptr (GBytes) au = deliver (g_bytes_get_data (idr, NULL), g_bytes_get_size (idr));
  guint width = 0, height = 0, fps = 0;
  sps_mode (au, &width, &height, &fps);
  g_print ("SPS describes %ux%u at %u fps\n", width, height, fps);
  fail_unless (width == 3840 && height == 2160 && fps == 30, "SPS describes %ux%u at %u fps",
      width, height, fps);
  expect_front (au, idr, sets);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  CHECK_FRONT (idr, sets);
  fail_unless (mock_uvc_descriptor_open_count () == 2 * cameras + 1,
      "%d descriptor reads after the reopen", mock_uvc_descriptor_open_count ());
  fail_unless (warnings == 0);
}
GST_END_TEST;

/* 1080p goes out as before: the camera's own sets are the built-in ones byte for byte. */
GST_START_TEST (test_session_builtin_1080)
{
  g_autoptr (GBytes) au = fixture (AU_1080);
  g_autoptr (GBytes) sets = g_bytes_new_from_bytes (au, 0, sizeof AVC_DEFAULTS - 1);
  g_autoptr (GBytes) idr = g_bytes_new_from_bytes (au, sizeof AVC_DEFAULTS - 1,
      g_bytes_get_size (au) - (sizeof AVC_DEFAULTS - 1));
  fail_unless (!memcmp (g_bytes_get_data (sets, NULL), AVC_DEFAULTS, sizeof AVC_DEFAULTS - 1));
  pocket3 (1920, 1080, INTERVAL_30);
  start (AVC);
  g_autoptr (GBytes) first = check_front (idr, sets);
  guint width = 0, height = 0, fps = 0;
  sps_mode (first, &width, &height, &fps);
  fail_unless (width == 1920 && height == 1080 && fps == 30, "SPS describes %ux%u at %u fps",
      width, height, fps);
  CHECK_FRONT (au, NULL);
  fail_unless (warnings == 0);
}
GST_END_TEST;

/* No entry for the size and rate: nothing in front, and one warning per start, not per reopen.
 * The camera's 720p entries are at 30 and 25 fps. At 1920x1080 a rate it has no entry for gets
 * the shared sets that state no rate, and no warning. */
GST_START_TEST (test_session_builtin_unmatched)
{
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  hold_ends = TRUE;
  pocket3 (1280, 720, INTERVAL_24);
  start (AVC);
  fail_unless (warnings == 1, "%u warnings after the start", warnings);
  CHECK_FRONT (idr, NULL);
  CHECK_FRONT (idr, NULL);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  CHECK_FRONT (idr, NULL);
  fail_unless (warnings == 1, "%u warnings after the reopen", warnings);
  klass->stop (src);
  start (AVC);
  CHECK_FRONT (idr, NULL);
  fail_unless (warnings == 2, "%u warnings after the second start", warnings);
  klass->stop (src);
  mock_uvc_set_geometry (1280, 720, INTERVAL_50);
  start (AVC);
  CHECK_FRONT (idr, NULL);
  fail_unless (warnings == 3, "%u warnings at 1280x720 and 50 fps", warnings);
  klass->stop (src);
  mock_uvc_set_geometry (1920, 1080, INTERVAL_50);
  start (AVC);
  g_autoptr (GBytes) no_rate = g_bytes_new_static (AVC_NO_RATE, sizeof AVC_NO_RATE - 1);
  CHECK_FRONT (idr, no_rate);
  fail_unless (warnings == 3, "%u warnings at 1920x1080 and 50 fps", warnings);
}
GST_END_TEST;

/* A camera without a row gets the shared sets only at 1920x1080: never at another size, also
 * not at one that shares only the width or only the height with it or is turned on its side, at
 * no rate, and never a Pocket 3 entry of another size. */
GST_START_TEST (test_session_builtin_other)
{
  static const struct
  {
    gint width, height;
    guint32 interval;
  } modes[] = {
    {3840, 2160, INTERVAL_30}, {1920, 1200, INTERVAL_30}, {1440, 1080, INTERVAL_30},
    {1280, 720, INTERVAL_30}, {3840, 2160, INTERVAL_25}, {1920, 1200, INTERVAL_60},
    {1440, 1080, INTERVAL_50}, {1080, 1920, INTERVAL_2997},
  };
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  geometry (modes[0].width, modes[0].height, modes[0].interval);
  for (guint i = 0; i < G_N_ELEMENTS (modes); i++) {
    if (i) {
      klass->stop (src);
      mock_uvc_set_geometry (modes[i].width, modes[i].height, modes[i].interval);
    }
    start (AVC);
    g_print ("%dx%d, frame interval %u\n", modes[i].width, modes[i].height, modes[i].interval);
    CHECK_FRONT (idr, NULL);
    fail_unless (warnings == i + 1, "%u warnings at %dx%d, frame interval %u", warnings,
        modes[i].width, modes[i].height, modes[i].interval);
  }
}
GST_END_TEST;

static GstStaticPadTemplate asks_7013_234 = GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK,
    GST_PAD_ALWAYS, GST_STATIC_CAPS ("video/x-h264, framerate=(fraction)7013/234"));

static const struct
{
  guint16 vid, pid;
  guint32 interval;
  GstStaticPadTemplate *asks;   /* NULL: downstream takes any rate */
  gint num, den;
  guint captured;               /* fps of the captured sets, 0: the ones without a rate */
} shared_modes[] = {
#define SHARED_RATES(vid, pid) \
  {vid, pid, INTERVAL_30, NULL, 30, 1, 30}, {vid, pid, INTERVAL_25, NULL, 25, 1, 25}, \
  {vid, pid, INTERVAL_24, NULL, 24, 1, 24}, {vid, pid, INTERVAL_2997, NULL, 30000, 1001, 0}, \
  {vid, pid, INTERVAL_2997, &asks_7013_234, 7013, 234, 0}, \
  {vid, pid, INTERVAL_50, NULL, 50, 1, 0}, {vid, pid, INTERVAL_5994, NULL, 60000, 1001, 0}, \
  {vid, pid, INTERVAL_60, NULL, 60, 1, 0}
  SHARED_RATES (1, 2),
  SHARED_RATES (0x2ca3, 0x0023),
#undef SHARED_RATES
};

/* At 1920x1080 every camera gets sets, a Pocket 3 at a rate it has no entry for included: the
 * captured ones at 30, 25 and 24 fps, and at any other rate the ones that state none. The rate
 * is the one the caps publish, so 29.97 is there in both spellings: the engine asks for
 * 7013/234. One camera and rate per loop index, and no start warns. */
GST_START_TEST (test_session_builtin_shared)
{
  const guint captured = shared_modes[__i__].captured;
  GstStaticPadTemplate *asks = shared_modes[__i__].asks;
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  g_autoptr (GBytes) au = captured ? pocket3_au (1920, 1080, captured) : NULL;
  g_autoptr (GBytes) sets = au ? sets_of (au) :
      g_bytes_new_static (AVC_NO_RATE, sizeof AVC_NO_RATE - 1);
  mock_uvc_set_device_descriptor (0, shared_modes[__i__].vid, shared_modes[__i__].pid, "CAM-A",
      1, 7);
  geometry (1920, 1080, shared_modes[__i__].interval);
  if (asks)
    gst_pad_set_active (gst_check_setup_sink_pad (GST_ELEMENT (self), asks), TRUE);
  start (AVC);
  g_autoptr (GstCaps) caps = gst_pad_get_current_caps (GST_BASE_SRC_PAD (src));
  if (asks)
    gst_check_teardown_sink_pad (GST_ELEMENT (self));
  gint num = 0, den = 0;
  fail_unless (caps && gst_structure_get_fraction (gst_caps_get_structure (caps, 0),
          "framerate", &num, &den));
  g_print ("%04x:%04x at %d/%d fps\n", shared_modes[__i__].vid, shared_modes[__i__].pid, num, den);
  fail_unless (num == shared_modes[__i__].num && den == shared_modes[__i__].den,
      "caps say %d/%d fps", num, den);
  CHECK_FRONT (idr, sets);
  fail_unless (warnings == 0, "%u warnings", warnings);
}
GST_END_TEST;

/* The sets that state no rate are the shared 1080p30 ones minus the rate, both read from what
 * goes in front of a picture: timing_info_present_flag is 0, the 65 bits it announces
 * (num_units_in_tick, time_scale and fixed_frame_rate_flag) are gone, and every other bit of
 * the SPS and the whole PPS are the same. */
GST_START_TEST (test_session_builtin_no_rate)
{
  const gsize timing_bits = 32 + 32 + 1;
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  Sps with, without;
  geometry (1920, 1080, INTERVAL_30);
  start (AVC);
  g_autoptr (GBytes) at_30 = deliver (g_bytes_get_data (idr, NULL), g_bytes_get_size (idr));
  read_sps (at_30, &with);
  fail_unless (with.timing && with.units == 1000 && with.scale == 60000,
      "30 fps states %u/%u", with.scale, with.units);
  klass->stop (src);
  mock_uvc_set_geometry (1920, 1080, INTERVAL_60);
  start (AVC);
  g_autoptr (GBytes) at_60 = deliver (g_bytes_get_data (idr, NULL), g_bytes_get_size (idr));
  read_sps (at_60, &without);
  g_print ("%ux%u, profile %u, level %u, %u reference, %u reordered, %u buffered, timing %d\n",
      without.width, without.height, without.profile, without.level, without.refs,
      without.reorder, without.buffered, without.timing);
  fail_unless (!without.timing, "60 fps states %u/%u", without.scale, without.units);
  fail_unless (without.width == 1920 && without.height == 1080 && without.profile == 100 &&
      without.level == 52 && without.refs == 1 && without.reorder == 0 &&
      without.buffered == 1);
  fail_unless (without.timing_flag == with.timing_flag &&
      without.bits + timing_bits == with.bits, "%zu bits, %zu at 30 fps", without.bits,
      with.bits);
  for (gsize i = 0; i < without.bits; i++) {
    Bits here = { without.rbsp, sizeof without.rbsp, i };
    Bits there = { with.rbsp, sizeof with.rbsp, i > with.timing_flag ? i + timing_bits : i };
    if (i != with.timing_flag)
      fail_unless (read_bits (&here, 1) == read_bits (&there, 1), "payload bit %zu differs", i);
  }
  /* What follows the SPS: the PPS and the picture. */
  const gsize sps_30 = sizeof AVC_DEFAULTS - 1 - 8, sps_60 = sizeof AVC_NO_RATE - 1 - 8;
  g_autoptr (GBytes) rest_30 = g_bytes_new_from_bytes (at_30, sps_30,
      g_bytes_get_size (at_30) - sps_30);
  g_autoptr (GBytes) rest_60 = g_bytes_new_from_bytes (at_60, sps_60,
      g_bytes_get_size (at_60) - sps_60);
  fail_unless (g_bytes_equal (rest_30, rest_60), "another PPS");
}
GST_END_TEST;

/* A camera that sent no sets yet gets the ones that state no rate again after each reopen. */
GST_START_TEST (test_session_builtin_no_rate_reopen)
{
  g_autoptr (GBytes) no_rate = g_bytes_new_static (AVC_NO_RATE, sizeof AVC_NO_RATE - 1);
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  geometry (1920, 1080, INTERVAL_60);
  start (AVC);
  CHECK_FRONT (idr, no_rate);
  for (guint i = 0; i < 2; i++) {
    fail_unless (gst_libuvc_h264_src_reconnect (self));
    CHECK_FRONT (idr, no_rate);
  }
  fail_unless (warnings == 0, "%u warnings", warnings);
}
GST_END_TEST;

/* The sets that state no rate do not outlive their rate as the camera's own would: at 1920x1080
 * a reopen that the camera answers with 25 fps, and a restart at 30 fps, get the captured sets. */
GST_START_TEST (test_session_builtin_no_rate_change)
{
  const char *modes = "1920x1080@166666,400000";
  g_autoptr (GBytes) no_rate = g_bytes_new_static (AVC_NO_RATE, sizeof AVC_NO_RATE - 1);
  g_autoptr (GBytes) au25 = pocket3_au (1920, 1080, 25);
  g_autoptr (GBytes) sets25 = sets_of (au25);
  g_autoptr (GBytes) au30 = pocket3_au (1920, 1080, 30);
  g_autoptr (GBytes) sets30 = sets_of (au30);
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  geometry (1920, 1080, INTERVAL_60);
  mock_uvc_set_camera (modes, 0, 0);
  start (AVC);
  fail_unless (self->negotiated_interval == INTERVAL_60, "the camera runs at %u",
      self->negotiated_interval);
  CHECK_FRONT (idr, no_rate);
  mock_uvc_set_camera (modes, INTERVAL_25, 0);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  fail_unless (self->negotiated_interval == INTERVAL_25, "the camera runs at %u",
      self->negotiated_interval);
  CHECK_FRONT (idr, sets25);
  klass->stop (src);
  mock_uvc_set_camera (modes, 0, 0);
  start (AVC);
  CHECK_FRONT (idr, no_rate);
  klass->stop (src);
  mock_uvc_set_camera ("1920x1080@333333", 0, 0);
  start (AVC);
  CHECK_FRONT (idr, sets30);
  fail_unless (warnings == 0, "%u warnings", warnings);
}
GST_END_TEST;

/* At a rate that gets the sets without one, those the camera sends go out as sent and win from
 * then on: after a reopen and a restart, and from the saved file in a new process. */
GST_START_TEST (test_session_builtin_shared_live)
{
  g_autoptr (GBytes) no_rate = g_bytes_new_static (AVC_NO_RATE, sizeof AVC_NO_RATE - 1);
  g_autoptr (GBytes) sets = g_bytes_new_static (AVC_SETS, sizeof AVC_SETS - 1);
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  g_autoptr (GBytes) update = after_sets (sets, idr);
  geometry (1920, 1080, INTERVAL_60);
  start (AVC);
  CHECK_FRONT (idr, no_rate);
  CHECK_FRONT (update, NULL);
  CHECK_FRONT (idr, NULL);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  CHECK_FRONT (idr, sets);
  klass->stop (src);
  start (AVC);
  CHECK_FRONT (idr, sets);
  klass->stop (src);
  g_clear_pointer (&self->header_index, g_free);        /* read the file like a new process */
  start (AVC);
  CHECK_FRONT (idr, sets);
  fail_unless (warnings == 0, "%u warnings", warnings);
}
GST_END_TEST;

/* Sets the camera sent in this session, and the file saved from them, win over the table. */
GST_START_TEST (test_session_builtin_live)
{
  g_autoptr (GBytes) sets = g_bytes_new_static (AVC_SETS, sizeof AVC_SETS - 1);
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  g_autoptr (GBytes) update = after_sets (sets, idr);
  char path_2160[4096];
  fail_unless (spspps_build_path (path_2160, sizeof path_2160, home, A, 0, 3840, 2160) > 0);
  hold_ends = TRUE;
  pocket3 (3840, 2160, INTERVAL_30);
  start (AVC);
  CHECK_FRONT (update, NULL);
  CHECK_FRONT (idr, NULL);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  CHECK_FRONT (idr, sets);
  klass->stop (src);
  start (AVC);
  CHECK_FRONT (idr, sets);
  klass->stop (src);
  g_clear_pointer (&self->header_index, g_free);        /* read the file like a new process */
  start (AVC);
  CHECK_FRONT (idr, sets);
  fail_unless (warnings == 0);
  fail_unless (unlink (path_2160) == 0);
}
GST_END_TEST;

/* As the engine runs: no usable HOME, so no saved file. The table's sets go in front until the
 * camera sends its own; then those win after a reopen and a restart, from memory alone. */
GST_START_TEST (test_session_builtin_nocache)
{
  g_autoptr (GBytes) table = fixture (SETS_2160);
  g_autoptr (GBytes) sets = g_bytes_new_static (AVC_SETS, sizeof AVC_SETS - 1);
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  g_autoptr (GBytes) update = after_sets (sets, idr);
  char path_2160[4096];
  fail_unless (spspps_build_path (path_2160, sizeof path_2160, home, A, 0, 3840, 2160) > 0);
  g_unsetenv ("HOME");
  hold_ends = TRUE;
  pocket3 (3840, 2160, INTERVAL_30);
  start (AVC);
  CHECK_FRONT (idr, table);
  CHECK_FRONT (update, NULL);
  CHECK_FRONT (idr, NULL);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  CHECK_FRONT (idr, sets);
  klass->stop (src);
  start (AVC);
  CHECK_FRONT (idr, sets);
  fail_unless (access (path_2160, F_OK) != 0, "the sets went to a file");
}
GST_END_TEST;

/* A mode without a table entry still gets a saved file in front, and a start that loads one
 * does not warn. The camera has no 720p mode at 24 fps, and the sets are made up. */
GST_START_TEST (test_session_builtin_file)
{
  g_autoptr (GBytes) sets = g_bytes_new_static (AVC_SETS, sizeof AVC_SETS - 1);
  g_autoptr (GBytes) idr = g_bytes_new_static (AVC_IDR, sizeof AVC_IDR - 1);
  g_autoptr (GBytes) update = after_sets (sets, idr);
  char path_720[4096];
  fail_unless (spspps_build_path (path_720, sizeof path_720, home, A, 0, 1280, 720) > 0);
  pocket3 (1280, 720, INTERVAL_24);
  start (AVC);
  fail_unless (warnings == 1, "%u warnings after a start without a file", warnings);
  CHECK_FRONT (update, NULL);
  fail_unless (access (path_720, F_OK) == 0, "the camera's sets were not saved");
  klass->stop (src);
  g_clear_pointer (&self->header_index, g_free);        /* read the file like a new process */
  start (AVC);
  CHECK_FRONT (idr, sets);
  fail_unless (warnings == 1, "%u warnings after a start with a saved file", warnings);
  fail_unless (unlink (path_720) == 0);
}
GST_END_TEST;

/* Each mode the Pocket 3 opens, one per loop index: its own SPS and PPS for that size and rate
 * go in front of the first IDR, the SPS reads back as that size and rate, and the camera's whole
 * first access unit, sets included, then goes out as it was sent. */
GST_START_TEST (test_session_builtin_modes)
{
  const Pocket3Mode *m = &pocket3_modes[__i__];
  g_print ("%dx%d at %u fps\n", m->width, m->height, m->fps);
  g_autoptr (GBytes) au = fixture (m->name, m->sha256);
  g_autoptr (GBytes) sets = sets_of (au);
  g_autoptr (GBytes) idr = idr_of (au);
  pocket3 (m->width, m->height, m->interval);
  start (AVC);
  g_autoptr (GBytes) first = check_front (idr, sets);
  guint width = 0, height = 0, fps = 0;
  sps_mode (first, &width, &height, &fps);
  fail_unless (width == (guint) m->width && height == (guint) m->height && fps == m->fps,
      "SPS describes %ux%u at %u fps", width, height, fps);
  CHECK_FRONT (au, NULL);
  fail_unless (warnings == 0, "%u warnings", warnings);
}
GST_END_TEST;

/* One size at its three rates, one start each: every start puts the sets of its own rate in
 * front, and the 30 fps ones are the shared 1080p sets byte for byte. Sets the camera sends
 * still win: at 24 fps it sends other ones, and a reopen puts those in front, not the table's. */
GST_START_TEST (test_session_builtin_rate)
{
  static const guint32 intervals[] = { INTERVAL_30, INTERVAL_25, INTERVAL_24 };
  static const guint rates[] = { 30, 25, 24 };
  GBytes *aus[G_N_ELEMENTS (rates)];
  hold_ends = TRUE;
  pocket3 (1920, 1080, intervals[0]);
  for (guint i = 0; i < G_N_ELEMENTS (rates); i++) {
    aus[i] = pocket3_au (1920, 1080, rates[i]);
    if (i) {
      klass->stop (src);
      mock_uvc_set_geometry (1920, 1080, intervals[i]);
    }
    start (AVC);
    g_print ("1920x1080 at %u fps\n", rates[i]);
    g_autoptr (GBytes) sets = sets_of (aus[i]);
    g_autoptr (GBytes) idr = idr_of (aus[i]);
    CHECK_FRONT (idr, sets);
  }
  fail_unless (!memcmp (g_bytes_get_data (aus[0], NULL), AVC_DEFAULTS, POCKET3_SETS));
  g_autoptr (GBytes) idr = idr_of (aus[2]);
  g_autoptr (GBytes) sent = sets_of (aus[1]);
  CHECK_FRONT (aus[1], NULL);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  CHECK_FRONT (idr, sent);
  fail_unless (warnings == 0, "%u warnings", warnings);
  for (guint i = 0; i < G_N_ELEMENTS (rates); i++)
    g_bytes_unref (aus[i]);
}
GST_END_TEST;

/* The camera answers another rate of the size than the one asked for, at the start and again at
 * a reopen: each time the sets of the rate it then runs at go in front. */
GST_START_TEST (test_session_builtin_answer)
{
  const char *modes = "1920x1080@333333,400000,416666";
  g_autoptr (GBytes) au25 = pocket3_au (1920, 1080, 25);
  g_autoptr (GBytes) au24 = pocket3_au (1920, 1080, 24);
  g_autoptr (GBytes) sets25 = sets_of (au25);
  g_autoptr (GBytes) idr25 = idr_of (au25);
  g_autoptr (GBytes) sets24 = sets_of (au24);
  g_autoptr (GBytes) idr24 = idr_of (au24);
  hold_ends = TRUE;
  pocket3 (1920, 1080, INTERVAL_30);
  mock_uvc_set_camera (modes, INTERVAL_25, 0);
  start (AVC);
  fail_unless (self->negotiated_interval == INTERVAL_25, "the camera runs at %u",
      self->negotiated_interval);
  CHECK_FRONT (idr25, sets25);
  mock_uvc_set_camera (modes, INTERVAL_24, 0);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  fail_unless (self->negotiated_interval == INTERVAL_24, "the camera runs at %u",
      self->negotiated_interval);
  CHECK_FRONT (idr24, sets24);
  fail_unless (warnings == 0, "%u warnings", warnings);
}
GST_END_TEST;

/* The first start fails with a max-payload hint in effect, and the camera answers the retry
 * without it at 25 fps instead of 30: the caps change, and the sets of 25 fps, not those chosen
 * at negotiation, go in front of the first keyframe. The retry of a start that had no entry
 * does not log that a second time: the other warning each time is the failed start's own. */
GST_START_TEST (test_session_builtin_retry)
{
  const char *modes = "3840x2160@333333,400000";
  g_autoptr (GBytes) au = pocket3_au (3840, 2160, 25);
  g_autoptr (GBytes) sets = sets_of (au);
  g_autoptr (GBytes) idr = idr_of (au);
  g_object_set (self, "max-payload", 32768u, NULL);
  hold_ends = TRUE;
  pocket3 (3840, 2160, INTERVAL_30);
  mock_uvc_set_camera (modes, 0, 0);
  start (AVC);
  fail_unless (self->negotiated_interval == INTERVAL_30, "negotiated %u",
      self->negotiated_interval);
  mock_uvc_set_camera (modes, INTERVAL_25, 0);
  g_autoptr (GBytes) first = retried_start (idr);
  g_autoptr (GstCaps) caps = gst_pad_get_current_caps (GST_BASE_SRC_PAD (src));
  gint num = 0, den = 0;
  fail_unless (caps && gst_structure_get_fraction (gst_caps_get_structure (caps, 0),
          "framerate", &num, &den));
  fail_unless (num == 25 && den == 1, "caps say %d/%d fps", num, den);
  guint width = 0, height = 0, fps = 0;
  sps_mode (first, &width, &height, &fps);
  fail_unless (width == 3840 && height == 2160 && fps == 25,
      "caps say %d/%d fps, SPS describes %ux%u at %u fps", num, den, width, height, fps);
  expect_front (first, idr, sets);
  fail_unless (warnings == 1, "%u warnings after the retry", warnings);
  klass->stop (src);
  mock_uvc_set_camera ("1280x720@200000", 0, 0);
  start (AVC);
  g_autoptr (GBytes) bare = retried_start (idr);
  expect_front (bare, idr, NULL);
  fail_unless (warnings == 3, "%u warnings after the retry without an entry", warnings);
}
GST_END_TEST;

/* Opens the Pocket 3 at `width` x `height`, where it sends its own sets, and gives out that
 * first access unit. */
static GBytes *
open_pocket3 (gint width, gint height)
{
  GBytes *au = pocket3_au (width, height, 30);
  pocket3 (width, height, INTERVAL_30);
  start (AVC);
  g_autoptr (GBytes) first = first_out (NULL, au);
  expect_front (first, au, NULL);
  return au;
}

/* What the Pocket 3 can send first after a size change: an IDR and a P picture of the old one,
 * without sets. */
static GBytes *
leftover_of (GBytes * au)
{
  g_autoptr (GBytes) idr = idr_of (au);
  g_autoptr (GBytes) p = g_bytes_new_static (AVC_P, sizeof AVC_P - 1);
  return after_sets (idr, p);
}

/* Pictures of the old size never go out, because they would get the sets of the new one: the
 * first picture is the camera's own start at the new size, as it came. Opened again at that
 * size the camera sends no sets, and its first picture does not wait. */
GST_START_TEST (test_session_resize)
{
  g_autoptr (GBytes) small = open_pocket3 (1280, 720);
  g_autoptr (GBytes) old = leftover_of (small);
  g_autoptr (GBytes) au = pocket3_au (3840, 2160, 30);
  g_autoptr (GBytes) sets = sets_of (au);
  g_autoptr (GBytes) idr = idr_of (au);
  next_open (3840, 2160);
  g_autoptr (GBytes) first = first_out (old, au);
  expect_front (first, au, NULL);
  CHECK_FRONT (idr, NULL);
  next_open (3840, 2160);
  g_autoptr (GBytes) again = first_out (NULL, idr);
  expect_front (again, idr, sets);
}
GST_END_TEST;

/* From 4K to 720p the Pocket 3 can send one 1080p picture in between, with its own 1080p sets.
 * Neither that picture nor its sets go out. */
GST_START_TEST (test_session_resize_between)
{
  g_autoptr (GBytes) large = open_pocket3 (3840, 2160);
  g_autoptr (GBytes) between = pocket3_au (1920, 1080, 30);
  g_autoptr (GBytes) au = pocket3_au (1280, 720, 30);
  next_open (1280, 720);
  g_autoptr (GBytes) first = first_out (between, au);
  expect_front (first, au, NULL);
}
GST_END_TEST;

/* A camera that never sends its own sets waits 1.2 s at most. Then the next IDR goes out with
 * the built-in ones, as it does without a size change. */
GST_START_TEST (test_session_resize_bound)
{
  const gint64 limit = 1200 * G_TIME_SPAN_MILLISECOND;
  g_autoptr (GBytes) small = open_pocket3 (1280, 720);
  g_autoptr (GBytes) old = leftover_of (small);
  g_autoptr (GBytes) au = pocket3_au (3840, 2160, 30);
  g_autoptr (GBytes) sets = sets_of (au);
  g_autoptr (GBytes) idr = idr_of (au);
  next_open (3840, 2160);
  hold_ends = TRUE;
  g_autoptr (GBytes) first = first_out (old, idr);
  hold_ends = FALSE;
  expect_front (first, idr, sets);
  next_open (1280, 720);
  gint64 before = g_get_monotonic_time ();
  g_autoptr (GBytes) back = first_out (NULL, small);
  fail_unless (self->resize_deadline >= before + limit &&
      self->resize_deadline <= g_get_monotonic_time () + limit, "another limit");
}
GST_END_TEST;

/* A first start that fails does not count as the camera's last size: the retry still waits. */
GST_START_TEST (test_session_resize_retry)
{
  g_autoptr (GBytes) small = open_pocket3 (1280, 720);
  g_autoptr (GBytes) old = leftover_of (small);
  g_autoptr (GBytes) au = pocket3_au (3840, 2160, 30);
  next_open (3840, 2160);
  klass->stop (src);
  g_object_set (self, "max-payload", 32768u, NULL);
  start (AVC);
  start_fails = TRUE;
  g_autoptr (GBytes) first = first_out (old, au);
  expect_front (first, au, NULL);
}
GST_END_TEST;

/* The first open in a process does not know the last size, and neither does one at a USB address
 * that is new to it. Pictures of another size are held back there too, but only for 0.65 s:
 * mostly the size is the same, and then the camera sends no sets. A first start that fails
 * leaves the size unknown: the retry still waits. */
GST_START_TEST (test_session_resize_unknown)
{
  const gint64 limit = 650 * G_TIME_SPAN_MILLISECOND;
  g_autoptr (GBytes) small = pocket3_au (1280, 720, 30);
  g_autoptr (GBytes) old = leftover_of (small);
  g_autoptr (GBytes) au = pocket3_au (3840, 2160, 30);
  g_autoptr (GBytes) sets = sets_of (au);
  g_autoptr (GBytes) idr = idr_of (au);
  pocket3 (3840, 2160, INTERVAL_30);
  start (AVC);
  g_autoptr (GBytes) first = first_out (old, au);
  expect_front (first, au, NULL);
  mock_uvc_set_device_descriptor (0, 0x2ca3, 0x0023, "CAM-A", 1, 9);
  next_open (3840, 2160);
  hold_ends = TRUE;
  g_autoptr (GBytes) same = first_out (old, idr);
  hold_ends = FALSE;
  expect_front (same, idr, sets);
  mock_uvc_set_device_descriptor (0, 0x2ca3, 0x0023, "CAM-A", 1, 8);
  next_open (3840, 2160);
  gint64 before = g_get_monotonic_time ();
  g_autoptr (GBytes) again = first_out (NULL, au);
  fail_unless (self->resize_deadline >= before + limit &&
      self->resize_deadline <= g_get_monotonic_time () + limit, "another limit");
  mock_uvc_set_device_descriptor (0, 0x2ca3, 0x0023, "CAM-A", 1, 10);
  next_open (3840, 2160);
  klass->stop (src);
  g_object_set (self, "max-payload", 32768u, NULL);
  start (AVC);
  start_fails = TRUE;
  g_autoptr (GBytes) retried = first_out (old, au);
  expect_front (retried, au, NULL);
}
GST_END_TEST;

/* Nothing waits on a camera that is not known to restart: the first IDR goes out with the
 * built-in sets. */
GST_START_TEST (test_session_resize_other)
{
  g_autoptr (GBytes) au = pocket3_au (1920, 1080, 30);
  g_autoptr (GBytes) sets = sets_of (au);
  g_autoptr (GBytes) idr = idr_of (au);
  geometry (1280, 720, INTERVAL_30);
  start (AVC);
  g_autoptr (GBytes) small = first_out (NULL, idr);
  expect_front (small, idr, NULL);
  next_open (1920, 1080);
  g_autoptr (GBytes) other = first_out (NULL, idr);
  expect_front (other, idr, sets);
}
GST_END_TEST;

static Suite *
cache_session_suite (void)
{
  Suite *suite = suite_create ("cache-session");
  TCase *tc = tcase_create ("session");
  tcase_add_checked_fixture (tc, setup, teardown);
  tcase_add_test (tc, test_session_avc);
  tcase_add_test (tc, test_session_hevc);
  tcase_add_test (tc, test_session_codec);
  tcase_add_test (tc, test_session_selector);
  tcase_add_test (tc, test_session_geometry);
  tcase_add_test (tc, test_session_reopen);
  tcase_add_test (tc, test_session_restart);
  tcase_add_test (tc, test_session_reload);
  tcase_add_test (tc, test_session_setter);
  tcase_add_test (tc, test_session_bus);
  tcase_add_test (tc, test_session_pending);
  tcase_add_test (tc, test_session_builtin_2160);
  tcase_add_test (tc, test_session_builtin_1080);
  tcase_add_test (tc, test_session_builtin_unmatched);
  tcase_add_test (tc, test_session_builtin_other);
  tcase_add_loop_test (tc, test_session_builtin_shared, 0, G_N_ELEMENTS (shared_modes));
  tcase_add_test (tc, test_session_builtin_no_rate);
  tcase_add_test (tc, test_session_builtin_no_rate_reopen);
  tcase_add_test (tc, test_session_builtin_no_rate_change);
  tcase_add_test (tc, test_session_builtin_shared_live);
  tcase_add_test (tc, test_session_builtin_live);
  tcase_add_test (tc, test_session_builtin_nocache);
  tcase_add_test (tc, test_session_builtin_file);
  tcase_add_loop_test (tc, test_session_builtin_modes, 0, G_N_ELEMENTS (pocket3_modes));
  tcase_add_test (tc, test_session_builtin_rate);
  tcase_add_test (tc, test_session_builtin_answer);
  tcase_add_test (tc, test_session_builtin_retry);
  tcase_add_test (tc, test_session_resize);
  tcase_add_test (tc, test_session_resize_between);
  tcase_add_test (tc, test_session_resize_bound);
  tcase_add_test (tc, test_session_resize_retry);
  tcase_add_test (tc, test_session_resize_unknown);
  tcase_add_test (tc, test_session_resize_other);
  suite_add_tcase (suite, tc);
  return suite;
}

GST_CHECK_MAIN (cache_session);
