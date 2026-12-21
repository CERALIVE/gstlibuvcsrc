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

static GstLibuvcH264Src *self;
static GstBaseSrc *src;
static GstBaseSrcClass *klass;
static char path_a[4096], path_b[4096], path_small[4096], path_bus[4096];
static char path_avc[4096];
static gchar *home, *old_home;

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
teardown (void)
{
  klass->stop (src);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
  gst_object_unref (self->clock);
  self->clock = NULL;
  gst_object_unref (self);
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

static void
picture (const char *data, gsize size, const char *expected, gsize length)
{
  uvc_frame_t frame = { .data = (void *) data, .data_bytes = size,
    .frame_format = self->frame_format };
  frame_callback (&frame, self);
  GstBuffer *buf = g_async_queue_try_pop (self->frame_queue);
  fail_unless (buf && !g_async_queue_length (self->frame_queue));
  GstMapInfo map;
  fail_unless (gst_buffer_map (buf, &map, GST_MAP_READ));
  gboolean match = map.size == length && !memcmp (map.data, expected, length);
  g_print ("device=%d size=%zu expected=%zu exact=%d\n",
      mock_uvc_opened_device_index (), map.size, length, match);
  gst_buffer_unmap (buf, &map);
  gst_buffer_unref (buf);
  fail_unless (match, "wrong access unit for opened session");
}

#define CHECK_AU(data, expected) picture (data, sizeof (data) - 1, expected, sizeof (expected) - 1)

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
  suite_add_tcase (suite, tc);
  return suite;
}

GST_CHECK_MAIN (cache_session);
