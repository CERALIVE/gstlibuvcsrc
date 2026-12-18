/* Test-only driver. No device enumeration or source state transition in replay. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gst/check/gsttestclock.h>
#include "gstlibuvch264src_internal.h"
#include "mock_libuvc.h"

static void digest(const guint8 *bytes, gsize length) {
  char *sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, bytes, length);
  printf("\"%s\"", sum);
  g_free(sum);
}

static void report_buffer(GstBuffer *buffer, guint64 output) {
  GstMapInfo map;
  if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
    exit(3);
  printf("{\"output\":%" PRIu64 ",\"offset\":%" PRIu64 ",\"end\":%" PRIu64
         ",\"pts\":%" PRIu64 ",\"dts\":%" PRIu64 ",\"duration\":%" PRIu64
         ",\"size\":%zu,\"sha256\":", output, GST_BUFFER_OFFSET(buffer),
         GST_BUFFER_OFFSET_END(buffer), GST_BUFFER_PTS(buffer), GST_BUFFER_DTS(buffer),
         GST_BUFFER_DURATION(buffer), map.size);
  digest(map.data, map.size);
  printf("}");
  gst_buffer_unmap(buffer, &map);
}

static int replay(GstLibuvcH264Src *src, uvc_frame_callback_t *callback) {
  char line[4096], path[2048];
  uint32_t sequence;
  uint64_t arrival, delay;
  int damaged;
  src->base_time = 0;
  src->clock = gst_test_clock_new_with_start_time(0);
  GstTestClock *clock = GST_TEST_CLOCK(src->clock);
  while (fgets(line, sizeof(line), stdin)) {
    if (sscanf(line, "%" SCNu32 " %" SCNu64 " %" SCNu64 " %d %2047s",
               &sequence, &arrival, &delay, &damaged, path) != 5)
      return 2;
    uvc_frame_t frame = {0};
    frame.sequence = sequence;
    frame.frame_format = src->frame_format;
    frame.width = src->negotiated_width;
    frame.height = src->negotiated_height;
    frame.data = mock_uvc_load_es(path, &frame.data_bytes);
    if (!frame.data)
      return 3;
    gst_test_clock_set_time(clock, arrival);
    printf("{\"sequence\":%u,\"arrival\":%" PRIu64 ",\"packet_error\":%s,\"sha256\":",
           frame.sequence, gst_clock_get_time(src->clock), damaged ? "true" : "false");
    digest(frame.data, frame.data_bytes);
    gst_test_clock_set_time(clock, arrival + delay);
    printf(",\"callback\":%" PRIu64 ",\"aus\":[", gst_clock_get_time(src->clock));
    /* Packet errors model a missing publication BEFORE the callback. */
    if (!damaged)
      callback(&frame, src);
    memset(frame.data, 0xa5, frame.data_bytes);
    free(frame.data);
    GstBuffer *buffer;
    int count = 0;
    while ((buffer = g_async_queue_try_pop(src->frame_queue))) {
      if (count++)
        printf(",");
      report_buffer(buffer, gst_clock_get_time(src->clock));
      gst_buffer_unref(buffer);
    }
    puts("]}");
  }
  gst_object_unref(src->clock);
  src->clock = NULL;
  return ferror(stdin) ? 4 : 0;
}

static void publication(uvc_frame_t *frame, void *user) {
  unsigned *calls = user;
  if (getenv("MOCK_UVC_ES_FILE") && (frame->data_bytes != 6 ||
      memcmp(frame->data, "\0\0\0\1\x65\x88", 6)))
    g_error("explicit replay replaced by synthetic data");
  ++*calls;
}

int main(int argc, char **argv) {
  if (argc != 3 && argc != 6)
    return 2;
  if (argc == 3 && !strcmp(argv[1], "feeder")) {
    unsigned calls = 0;
    if (!g_str_has_suffix(argv[2], "/default") && setenv("MOCK_UVC_ES_FILE", argv[2], 1))
      return 3;
    if (!mock_uvc_feed_once(publication, &calls))
      return 4;
    printf("JOINED callbacks=%u\n", calls);
    return 0;
  }
  void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!plugin) {
    fprintf(stderr, "%s\n", dlerror());
    return 2;
  }
  Dl_info lib, module;
  void *entry = dlsym(plugin, "frame_callback");
  GType (*type)(void) = dlsym(plugin, "gst_libuvc_h264_src_get_type");
  if (!entry || !type || !dladdr(entry, &module) ||
      !dladdr(dlsym(plugin, "uvc_init"), &lib))
    return 2;
  puts(lib.dli_fname);
  if (argc == 3)
    return strcmp(argv[2], "identify") != 0;
  puts(module.dli_fname);
  gst_init(NULL, NULL);
  GTypeQuery query;
  g_type_query(type(), &query);
  if (query.instance_size != sizeof(GstLibuvcH264Src))
    return 2;
  GstLibuvcH264Src *src = g_object_new(type(), NULL);
  src->frame_format = !strcmp(argv[2], "h265") ? UVC_FRAME_FORMAT_H265 : UVC_FRAME_FORMAT_H264;
  src->negotiated_width = atoi(argv[3]);
  src->negotiated_height = atoi(argv[4]);
  src->frame_interval = g_ascii_strtoll(argv[5], NULL, 10);
  int rc = replay(src, entry);
  gst_object_unref(src);
  gst_deinit();
  if (!rc)
    puts("RUN_COMPLETE");
  return rc;
}
