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
#define AVC_SETS "\0\0\0\1\x67\xab\0\0\0\1\x68\xcd"
#define VPS_A "\0\0\0\1\x40\x01\xa1"
#define VPS_B "\0\0\0\1\x40\x01\xb1"
#define SETS_A VPS_A "\0\0\0\1\x42\x01\xa2\0\0\0\1\x44\x01\xa3"
#define SETS_B VPS_B "\0\0\0\1\x42\x01\xb2\0\0\0\1\x44\x01\xb3"
#define AUD "\0\0\0\1\x46\x01\x10"
#define IDR "\0\0\0\1\x26\x01\x80"
#define AVC_IDR "\0\0\0\1\x65\x88"
/* Real bytes of a DJI Osmo Pocket 3 (2ca3:0023), captured on the ROCK on 2026-12-21. Name
 * and SHA-256 of each file in tests/corpus/pocket3; tests/README.md says where it was cut. */
#define SETS_2160 "pocket3-2160-sets.h264", \
    "2a37621424d5be8fe301a178b86ce386c5f3be27cf76abe146fa9ae22bbfa5db"
#define IDR_2160 "pocket3-2160-idr.h264", \
    "0023b1e2a25a930585adaebe97017159cd3207bac8cd589f48b08e0b1f5048e3"
#define AU_1080 "pocket3-1080-au.h264", \
    "d29b9a5950b431bbeb57e4ab50a24b074f9d7ff126900ce803d0ae2ad6e95da0"

static GstLibuvcH264Src *self;
static GstBaseSrc *src;
static GstBaseSrcClass *klass;
static char path_a[4096], path_b[4096], path_small[4096], path_bus[4096];
static char path_avc[4096];
static gchar *home, *old_home;
static guint warnings;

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
setup (void)
{
  mock_uvc_reset ();
  mock_uvc_set_device_count (2);
  mock_uvc_set_device_descriptor (0, 1, 2, "CAM-A", 1, 7);
  mock_uvc_set_device_descriptor (1, 1, 2, "CAM-B", 1, 8);
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_SILENT);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (no_delay);
  self = g_object_new (GST_TYPE_LIBUVC_H264_SRC, "index", A, NULL);
  src = GST_BASE_SRC (self);
  klass = GST_BASE_SRC_GET_CLASS (src);
  /* Negotiation needs a pad that takes caps. An inactive one refuses them. */
  GST_PAD_MODE (GST_BASE_SRC_PAD (src)) = GST_PAD_MODE_PUSH;
  GST_PAD_UNSET_FLUSHING (GST_BASE_SRC_PAD (src));
  self->clock = gst_system_clock_obtain ();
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

/* Device 0 streams width x height at 30 fps from now on, and warnings are counted. */
static void
geometry (gint width, gint height)
{
  mock_uvc_set_format_mode (MOCK_UVC_FORMAT_CUSTOM_GEOMETRY);
  mock_uvc_set_geometry (width, height, 333333);
  gst_debug_set_active (TRUE);
  gst_debug_set_threshold_for_name ("libuvch264src", GST_LEVEL_WARNING);
  gst_debug_add_log_function (count_warnings, self, NULL);
}

static void
pocket3 (gint width, gint height)
{
  mock_uvc_set_device_descriptor (0, 0x2ca3, 0x0023, "CAM-A", 1, 7);
  geometry (width, height);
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

/* The picture size the SPS at the head of an access unit describes, read as a decoder
 * reads it (H.264 7.3.2.1.1). Only as much of the syntax as these High profile, 4:2:0,
 * progressive sets without scaling lists use; anything else fails the test. */
static void
sps_size (GBytes * au, guint * width, guint * height)
{
  gsize len = 0;
  const guint8 *p = g_bytes_get_data (au, &len);
  fail_unless (len > 5 && !memcmp (p, "\0\0\0\1\x67", 5), "no SPS in front");
  guint8 rbsp[64];
  gsize n = 0;
  guint zeros = 0;
  for (gsize i = 5; i < len && !(zeros >= 2 && p[i] <= 1); i++) {
    if (zeros >= 2 && p[i] == 3) {
      zeros = 0;                /* emulation prevention byte */
      continue;
    }
    fail_unless (n < sizeof rbsp);
    zeros = p[i] ? 0 : zeros + 1;
    rbsp[n++] = p[i];
  }
  Bits r = { rbsp, n, 0 };
  fail_unless (read_bits (&r, 8) == 100);       /* profile_idc */
  read_bits (&r, 16);           /* constraint flags, level_idc */
  read_golomb (&r);             /* seq_parameter_set_id */
  fail_unless (read_golomb (&r) == 1);  /* chroma_format_idc 4:2:0 */
  read_golomb (&r);             /* bit depths */
  read_golomb (&r);
  read_bits (&r, 1);            /* qpprime_y_zero_transform_bypass_flag */
  fail_unless (!read_bits (&r, 1));     /* seq_scaling_matrix_present_flag */
  read_golomb (&r);             /* log2_max_frame_num_minus4 */
  fail_unless (read_golomb (&r) == 2);  /* pic_order_cnt_type with no fields */
  read_golomb (&r);             /* max_num_ref_frames */
  read_bits (&r, 1);            /* gaps_in_frame_num_value_allowed_flag */
  guint mbs_wide = read_golomb (&r) + 1, mbs_high = read_golomb (&r) + 1;
  fail_unless (read_bits (&r, 1));      /* frame_mbs_only_flag */
  read_bits (&r, 1);            /* direct_8x8_inference_flag */
  guint crop[4] = { 0 };
  if (read_bits (&r, 1))
    for (guint i = 0; i < 4; i++)
      crop[i] = read_golomb (&r);
  *width = mbs_wide * 16 - 2 * (crop[0] + crop[1]);
  *height = mbs_high * 16 - 2 * (crop[2] + crop[3]);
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

/* One delivery in, the one access unit it gives out. */
static GBytes *
deliver (const void *data, gsize size)
{
  uvc_frame_t frame = { .data = (void *) data, .data_bytes = size,
    .frame_format = self->frame_format };
  frame_callback (&frame, self);
  GstBuffer *buf = g_async_queue_try_pop (self->frame_queue);
  fail_unless (buf && !g_async_queue_length (self->frame_queue));
  GstMapInfo map;
  fail_unless (gst_buffer_map (buf, &map, GST_MAP_READ));
  GBytes *au = g_bytes_new (map.data, map.size);
  gst_buffer_unmap (buf, &map);
  gst_buffer_unref (buf);
  return au;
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
  pocket3 (3840, 2160);
  start (AVC);
  fail_unless (mock_uvc_descriptor_open_count () == cameras + 1, "%d descriptor reads to start",
      mock_uvc_descriptor_open_count ());
  g_autoptr (GBytes) au = deliver (g_bytes_get_data (idr, NULL), g_bytes_get_size (idr));
  guint width = 0, height = 0;
  sps_size (au, &width, &height);
  g_print ("SPS describes %ux%u\n", width, height);
  fail_unless (width == 3840 && height == 2160, "SPS describes %ux%u", width, height);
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
  pocket3 (1920, 1080);
  start (AVC);
  g_autoptr (GBytes) first = check_front (idr, sets);
  guint width = 0, height = 0;
  sps_size (first, &width, &height);
  fail_unless (width == 1920 && height == 1080, "SPS describes %ux%u", width, height);
  CHECK_FRONT (au, NULL);
  fail_unless (warnings == 0);
}
GST_END_TEST;

/* No entry for the size: nothing in front, and one warning per start, not per reopen. */
GST_START_TEST (test_session_builtin_unmatched)
{
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  pocket3 (1280, 720);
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
}
GST_END_TEST;

/* A camera without a row never gets the 1080p sets at another size, also not at one that
 * shares only the width or only the height with 1920x1080. */
GST_START_TEST (test_session_builtin_other)
{
  static const gint sizes[][2] = { {3840, 2160}, {1920, 1200}, {1440, 1080} };
  g_autoptr (GBytes) idr = fixture (IDR_2160);
  geometry (sizes[0][0], sizes[0][1]);
  for (guint i = 0; i < G_N_ELEMENTS (sizes); i++) {
    if (i) {
      klass->stop (src);
      mock_uvc_set_geometry (sizes[i][0], sizes[i][1], 333333);
    }
    start (AVC);
    g_print ("%dx%d\n", sizes[i][0], sizes[i][1]);
    CHECK_FRONT (idr, NULL);
    fail_unless (warnings == i + 1, "%u warnings at %dx%d", warnings, sizes[i][0], sizes[i][1]);
  }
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
  pocket3 (3840, 2160);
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
  pocket3 (3840, 2160);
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

/* A size without a table entry still gets a saved file in front, and a start that loads one
 * does not warn. No 720p capture exists, so the sets are made up. */
GST_START_TEST (test_session_builtin_file)
{
  g_autoptr (GBytes) sets = g_bytes_new_static (AVC_SETS, sizeof AVC_SETS - 1);
  g_autoptr (GBytes) idr = g_bytes_new_static (AVC_IDR, sizeof AVC_IDR - 1);
  g_autoptr (GBytes) update = after_sets (sets, idr);
  char path_720[4096];
  fail_unless (spspps_build_path (path_720, sizeof path_720, home, A, 0, 1280, 720) > 0);
  pocket3 (1280, 720);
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
  tcase_add_test (tc, test_session_builtin_live);
  tcase_add_test (tc, test_session_builtin_nocache);
  tcase_add_test (tc, test_session_builtin_file);
  suite_add_tcase (suite, tc);
  return suite;
}

GST_CHECK_MAIN (cache_session);
