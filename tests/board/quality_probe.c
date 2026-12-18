/* Board-only sink witness, with a separate coreelements-only fixture route. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <gst/gst.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>

static const char *equipment(int leg) {
  return g_getenv(leg ? "QUALITY_DEVICE_1" : "QUALITY_DEVICE_0");
}

static gboolean current_device(const char *root, const char *record, const char *locator) {
  g_auto(GStrv) d = g_strsplit(record, ",", -1);
  if (g_strv_length(d) != 8 || !g_regex_match_simple("^[1-9][0-9]*-[0-9]+(\\.[0-9]+)*$", d[1], 0, 0) ||
      !g_regex_match_simple("^bus:[1-9][0-9]{0,2}:[1-9][0-9]{0,2}$", d[0], 0, 0) ||
      (locator && strcmp(locator, d[0])))
    return FALSE;
  g_auto(GStrv) bus = g_strsplit(d[0], ":", -1);
  const char *names[] = {"busnum", "devnum", "idVendor", "idProduct", "serial", "bcdDevice", "speed"};
  const char *values[] = {bus[1], bus[2], d[2], d[3], d[4], d[5], d[6]};
  for (size_t i = 0; i < G_N_ELEMENTS(names); i++) {
    g_autofree char *path = g_build_filename(root, d[1], names[i], NULL);
    g_autofree gchar *bytes = NULL;
    gsize len;
    struct stat attribute;
    if (!strcmp(names[i], "serial") && lstat(path, &attribute) < 0 && errno == ENOENT) {
      g_autofree char *absent = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guint8 *)"", 0);
      if (strcmp(absent, values[i]))
        return FALSE;
      continue;
    }
    if (!g_file_get_contents(path, &bytes, &len, NULL) || !len || strlen(bytes) != len)
      return FALSE;
    if (!strcmp(names[i], "serial")) {
      g_autofree char *digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (guint8 *)bytes, len);
      if (strcmp(digest, values[i]))
        return FALSE;
    } else if (strcmp(g_strchomp(bytes), values[i]))
      return FALSE;
  }
  for (int i = 0; i < 2; i++) {
    g_autofree char *path = g_strdup_printf("%s/%s:1.%d/driver", root, d[1], i);
    char resolved[PATH_MAX];
    if (!realpath(path, resolved))
      return FALSE;
    g_autofree char *driver = g_path_get_basename(resolved);
    if (strcmp(driver, d[7]))
      return FALSE;
  }
  return TRUE;
}

static gboolean current_legs(int argc, char **argv) {
  for (int i = 4; i < argc; i++)
    if (!current_device("/sys/bus/usb/devices", equipment(i-4), argv[i]))
      return FALSE;
  return TRUE;
}

/* The external custodian writes the exact launch grant. Keep the inherited
 * open file description locked until exit, even if the wrapper disappears. */
static gboolean authorized(int argc, char **argv) {
  const char *descriptor = g_getenv("QUALITY_LOCK_FD");
  const char *run = g_getenv("QUALITY_CUSTODY");
  const char *cell = g_getenv("QUALITY_CELL");
  const char *library = g_getenv("QUALITY_LIBRARY");
  if (!descriptor || !run || !cell || !library ||
      !g_regex_match_simple("^[a-f0-9]{64}$", run, 0, 0) ||
      !g_regex_match_simple(argc == 5 ? "^(rock|orange)-single$" : "^(rock|orange)-dual$",
                            cell, 0, 0))
    return FALSE;
  int fd = atoi(descriptor);
  struct stat held, grant;
  if (fd < 3 || fstat(fd, &held) || lstat("/run/uvc-quality.lock", &grant) ||
      !S_ISREG(grant.st_mode) || grant.st_uid || (grant.st_mode & 022) ||
      held.st_dev != grant.st_dev || held.st_ino != grant.st_ino ||
      grant.st_size <= 0 || grant.st_size > 16384)
    return FALSE;
  /* An independent open must conflict, while our inherited fd must already
   * own the same exclusive lock as the supervisor. */
  int other = open("/run/uvc-quality.lock", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (other < 0)
    return FALSE;
  gboolean busy = flock(other, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK;
  close(other);
  if (!busy || flock(fd, LOCK_EX | LOCK_NB))
    return FALSE;
  char record[16384];
  if (pread(fd, record, grant.st_size, 0) != grant.st_size)
    return FALSE;
  g_autoptr(GString) expected = g_string_new(NULL);
  g_string_append_printf(expected, "%s\n%s\n", run, cell);
  for (int i = 0; i < argc; i++) {
    if (strchr(argv[i], '\n') || (i >= 4 &&
        !g_regex_match_simple("^bus:[1-9][0-9]{0,2}:[1-9][0-9]{0,2}$", argv[i], 0, 0)))
      return FALSE;
    g_string_append_printf(expected, "%s\n", argv[i]);
  }
  g_string_append_printf(expected, "%s\n", library);
  const char *paths[] = {"/proc/self/exe", argv[1], library};
  for (size_t i = 0; i < G_N_ELEMENTS(paths); i++) {
    g_autofree char *bytes = NULL;
    gsize len;
    if (!g_file_get_contents(paths[i], &bytes, &len, NULL))
      return FALSE;
    g_autofree char *hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (guint8 *)bytes, len);
    g_string_append_printf(expected, "%s\n", hash);
  }
  for (int i = 4; i < argc; i++) {
    const char *device = equipment(i-4);
    if (!device || strchr(device, '\n'))
      return FALSE;
    g_string_append_printf(expected, "%s\n", device);
  }
  return expected->len == (gsize)grant.st_size && !memcmp(record, expected->str, expected->len);
}

static GstPadProbeReturn observe(GstPad *pad, GstPadProbeInfo *info, gpointer leg) {
  (void)pad;
  GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
  GstMapInfo map;
  gint64 now = g_get_monotonic_time() * 1000;
  if (!gst_buffer_map(buf, &map, GST_MAP_READ))
    g_error("cannot map probe buffer");
  gchar *sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, map.data, map.size);
  printf("{\"leg\":%d,\"output\":%" PRId64 ",\"offset\":%" PRIu64
         ",\"pts\":%" PRIu64 ",\"duration\":%" PRIu64 ",\"dts\":%" PRIu64
         ",\"size\":%zu,\"sha256\":\"%s\"}\n", GPOINTER_TO_INT(leg), now,
         GST_BUFFER_OFFSET(buf), GST_BUFFER_PTS(buf), GST_BUFFER_DURATION(buf),
         GST_BUFFER_DTS(buf), map.size, sum);
  g_free(sum);
  gst_buffer_unmap(buf, &map);
  return GST_PAD_PROBE_OK;
}

int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "identity-fixture")) {
    if (!current_device(argv[2], argv[3], NULL)) {
      fputs("FAIL: device identity\n", stderr);
      return 2;
    }
    puts("MATCH");
    return 0;
  }
  gboolean synthetic = argc == 2 && !strcmp(argv[1], "fixture");
  if (!synthetic && ((argc != 5 && argc != 6) ||
      g_strcmp0(g_getenv("CERALIVE_BOARD_TEST"), "1") != 0 || !authorized(argc, argv))) {
    fputs("FAIL: native custody\n", stderr);
    return 2;
  }
  if (!synthetic && !current_legs(argc, argv))
    return 2;
  gst_init(NULL, NULL);
  GstPlugin *core = gst_plugin_load_file(QUALITY_CORE, NULL);
  if (!core)
    return 3;
  gst_object_unref(core);
  GstElement *pipeline = gst_pipeline_new(NULL);
  if (!synthetic) {
    GstPlugin *plugin = gst_plugin_load_file(argv[1], NULL);
    void *handle = dlopen(argv[1], RTLD_NOW | RTLD_NOLOAD);
    Dl_info library;
    if (!plugin || !handle || !dladdr(dlsym(handle, "uvc_init"), &library))
      return 4;
    char *resolved = realpath(library.dli_fname, NULL);
    if (!resolved || g_strcmp0(resolved, g_getenv("QUALITY_LIBRARY")) != 0)
      return 4;
    free(resolved);
    puts(gst_plugin_get_filename(plugin));
    puts(library.dli_fname);
    gst_object_unref(plugin);
    dlclose(handle);
  }
  for (int i = 0; i < (synthetic ? 2 : argc - 4); i++) {
    GstElement *src = gst_element_factory_make(synthetic ? "fakesrc" : "libuvcsrc", NULL);
    GstElement *sink = gst_element_factory_make("fakesink", NULL);
    if (!src || !sink)
      return 5;
    g_object_set(sink, "sync", FALSE, NULL);
    gst_bin_add_many(GST_BIN(pipeline), src, sink, NULL);
    if (synthetic) {
      g_object_set(src, "num-buffers", 2, "sizetype", 2, "sizemax", 16, "filltype", 2, NULL);
      if (!gst_element_link(src, sink))
        return 6;
    } else {
      g_object_set(src, "index", argv[i+4], "num-buffers", atoi(argv[3]),
                   "auto-port-reset", FALSE, NULL);
      GstCaps *caps = gst_caps_from_string(argv[2]);
      if (!caps || !gst_element_link_filtered(src, sink, caps))
        return 6;
      gst_caps_unref(caps);
    }
    GstPad *pad = gst_element_get_static_pad(sink, "sink");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, observe, GINT_TO_POINTER(i), NULL);
    gst_object_unref(pad);
  }
  /* Last check before the NULL -> PLAYING transition opens capture. */
  if (!synthetic && !current_legs(argc, argv))
    return 2;
  if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    return 7;
  GstBus *bus = gst_element_get_bus(pipeline);
  GstMessage *msg = gst_bus_timed_pop_filtered(bus, 170 * GST_SECOND,
                                              GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
  gboolean ok = msg && GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS;
  if (msg)
    gst_message_unref(msg);
  gst_object_unref(bus);
  if (gst_element_set_state(pipeline, GST_STATE_NULL) == GST_STATE_CHANGE_FAILURE)
    ok = FALSE;
  gst_object_unref(pipeline);
  gst_deinit();
  if (!synthetic && !current_legs(argc, argv))
    return 2;
  if (!ok)
    return 8;
  puts("RUN_COMPLETE");
  return 0;
}
