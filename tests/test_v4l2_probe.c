/* Observe attempts even if /dev/videoN is absent; never open a host camera. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <gst/check/gstcheck.h>
#include <gst/base/gstbasesrc.h>
#include "gstlibuvch264src.h"
#include "mock_libuvc.h"

static guint video_opens;
static int rejection;

int __real_open(const char *path, int flags, ...);

int __wrap_open(const char *path, int flags, ...) {
  if (g_str_has_prefix(path, "/dev/video")) {
    video_opens++;
    errno = rejection;
    return -1;
  }
  if (flags & O_CREAT) {
    va_list args;
    va_start(args, flags);
    int mode = va_arg(args, int);
    va_end(args);
    return __real_open(path, flags, mode);
  }
  return __real_open(path, flags);
}

static void start_without_video_node(const gchar *selector, int node_error,
                                     int selected_index) {
  mock_uvc_reset();
  mock_uvc_set_device_count(2);
  mock_uvc_set_device_descriptor(0, 0x2222, 0x1001, "123456789ABCDEF", 1, 7);
  mock_uvc_set_device_descriptor(1, 0x2222, 0x1001, "123456789ABCDEF", 3, 7);
  rejection = node_error;
  video_opens = 0;
  GstBaseSrc *src = g_object_new(GST_TYPE_LIBUVC_H264_SRC, NULL);
  if (selector)
    g_object_set(src, "index", selector, NULL);
  GstBaseSrcClass *klass = GST_BASE_SRC_GET_CLASS(src);
  gboolean started = klass->start(src);
  klass->stop(src);
  gst_object_unref(src);
  fail_unless(started && mock_uvc_opened_device_index() == selected_index,
              "selected USB camera %d must open", selected_index);
  fail_unless(video_opens == 0, "attempted %u V4L2 node opens", video_opens);
}

GST_START_TEST(test_exact_usb_does_not_open_video_node)
{
  start_without_video_node("bus:3:7", EACCES, 1);
}
GST_END_TEST;

GST_START_TEST(test_default_usb_does_not_need_video_node)
{
  start_without_video_node(NULL, ENOENT, 0);
}
GST_END_TEST;

static Suite *v4l2_probe_suite(void) {
  Suite *suite = suite_create("capture-without-v4l2-probe");
  TCase *tc = tcase_create("start");
  tcase_add_test(tc, test_exact_usb_does_not_open_video_node);
  tcase_add_test(tc, test_default_usb_does_not_need_video_node);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(v4l2_probe);
