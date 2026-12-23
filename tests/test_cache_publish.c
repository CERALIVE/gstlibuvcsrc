/* Real frame_callback and disk I/O. Only this executable wraps cache faults. */
#include <gst/check/gstcheck.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"
#include "spspps_cache.h"
#include "spspps_path.h"

static const char *scenario;
static char path[4096];
static GstLibuvcH264Src *other;
static int faults, accesses, warnings;
static gboolean saw_old, saw_other, private_temp;
static _Thread_local gboolean active;
static GstLibuvcH264Src *writer;
static gint64 now = G_TIME_SPAN_SECOND;

gint64 __wrap_g_get_monotonic_time (void) { return now; }

static void
check_unlocked (void)
{
  if (active) {
    fail_unless (GST_OBJECT_TRYLOCK (writer), "cache I/O under object lock");
    GST_OBJECT_UNLOCK (writer);
  }
}

static gboolean
testing (const char *name)
{
  return active && strcmp (scenario, name) == 0;
}

/* Both sets change, so a mixed result cannot equal either writer's blob. */
static void
feed (GstLibuvcH264Src *self, guint8 marker)
{
  guint8 au[] = { 0,0,0,1,0x67,marker, 0,0,0,1,0x68,marker, 0,0,0,1,0x65,0x80 };
  uvc_frame_t frame = { .data = au, .data_bytes = sizeof au,
      .frame_format = UVC_FRAME_FORMAT_H264 };
  frame_callback (&frame, self);
}

static gboolean
matches (guint8 marker)
{
  guint8 expected[] = { 0,0,0,1,0x67,marker, 0,0,0,1,0x68,marker };
  gchar *bytes = NULL;
  gsize len;
  gboolean ok = g_file_get_contents (path, &bytes, &len, NULL)
      && len == sizeof expected && memcmp (bytes, expected, len) == 0;
  g_free (bytes);
  return ok;
}

static gpointer
compete (gpointer data)
{
  feed (data, 0x33);
  return NULL;
}

FILE *__real_fopen (const char *, const char *);
FILE *
__wrap_fopen (const char *name, const char *mode)
{
  check_unlocked ();
  if (active) {
    accesses++;
    if (testing ("root") || !strncmp (name, "/.spspps/", 9)) {
      errno = EACCES;
      return NULL;
    }
    if (testing ("denied") && mode[0] == 'w') {
      faults++;
      errno = EACCES;
      return NULL;
    }
  }
  return __real_fopen (name, mode);
}

int __real_mkdir (const char *, mode_t);
int
__wrap_mkdir (const char *dir, mode_t mode)
{
  check_unlocked ();
  if (active)
    accesses++;
  if (testing ("root") || testing ("mkdir_failure") || !strcmp (dir, "/.spspps")) {
    errno = EACCES;
    return -1;
  }
  return __real_mkdir (dir, mode);
}

int __real_stat (const char *, struct stat *);
int
__wrap_stat (const char *name, struct stat *st)
{
  if (active)
    accesses++;
  if (testing ("root") || !strcmp (name, "/.spspps")) {
    errno = EACCES;
    return -1;
  }
  return __real_stat (name, st);
}

int __real_g_mkstemp_full (char *, int, int);
int
__wrap_g_mkstemp_full (char *name, int flags, int mode)
{
  check_unlocked ();
  if (active)
    accesses++;
  if (testing ("root") || testing ("denied") || !strncmp (name, "/.spspps/", 9)) {
    faults++;
    errno = EACCES;
    return -1;
  }
  int fd = __real_g_mkstemp_full (name, flags, mode);
  if (testing ("atomic") && fd >= 0) {
    struct stat st;
    const char *leaf = strrchr (name, '/');
    private_temp = leaf && leaf - name == strrchr (path, '/') - path
        && g_str_has_prefix (leaf, "/.tmp-uvc-")
        && !strncmp (name, path, leaf - name) && strlen (leaf + 1) <= 16
        && !fstat (fd, &st) && (st.st_mode & 0777) == 0600;
  }
  return fd;
}

size_t __real_fwrite (const void *, size_t, size_t, FILE *);
size_t
__wrap_fwrite (const void *p, size_t size, size_t count, FILE *fp)
{
  check_unlocked ();
  if (testing ("short") && size == 1 && count > 4 && ((const guint8 *) p)[4] == 0x68) {
    faults++;
    size_t n = __real_fwrite (p, size, count - 1, fp);
    errno = ENOSPC;
    return n;
  }
  size_t n = __real_fwrite (p, size, count, fp);
  if (testing ("snapshot") && !faults++) {
    GST_OBJECT_LOCK (writer);
    writer->pps[5] = 0x66;
    GST_OBJECT_UNLOCK (writer);
  }
  if (testing ("atomic") && !faults) {
    faults++;
    /* Pause after the SPS, force it out of stdio and let a second writer
     * finish before this one writes its PPS. No sleeps or scheduler races. */
    saw_old = !fflush (fp) && matches (0x11);
    /* Startup cleanup must not remove our half-written file. */
    spspps_key_t key;
    spspps_key_snapshot (other, &key);
    load_spspps (other, &key);
    g_thread_join (g_thread_new ("compete", compete, other));
    saw_other = matches (0x33);
  }
  return n;
}

int __real_fclose (FILE *);
int
__wrap_fclose (FILE *fp)
{
  check_unlocked ();
  int rc = __real_fclose (fp);
  if (testing ("close")) {
    faults++;
    errno = EIO;
    return EOF;
  }
  return rc;
}

int __real_rename (const char *, const char *);
int
__wrap_rename (const char *from, const char *to)
{
  check_unlocked ();
  if (testing ("root") || testing ("rename")) {
    faults++;
    errno = EIO;
    return -1;
  }
  return __real_rename (from, to);
}

static void
log_cache (GstDebugCategory *cat, GstDebugLevel level, const gchar *file,
    const gchar *function, gint line, GObject *object, GstDebugMessage *message,
    gpointer data)
{
  (void) cat; (void) function; (void) line; (void) message;
  if (object == data && level == GST_LEVEL_WARNING && strstr (file, "spspps_cache.c"))
    warnings++;
}

static GstLibuvcH264Src *
source (const char *index)
{
  GstLibuvcH264Src *self = g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL);
  g_free (self->index);
  self->index = g_strdup (index);
  self->frame_format = UVC_FRAME_FORMAT_H264;
  self->negotiated_width = 1920;
  self->negotiated_height = 1080;
  self->clock = gst_system_clock_obtain ();
  self->base_time = 0;
  return self;
}

static void
check_frames (GstLibuvcH264Src *self, guint count)
{
  for (guint i = 0; i < count; i++) {
    GstBuffer *b = g_async_queue_try_pop (self->frame_queue);
    fail_unless (b && GST_BUFFER_OFFSET (b) == i, "missing offset %u", i);
    gst_buffer_unref (b);
  }
  gst_object_unref (self->clock);
  self->clock = NULL;
  gst_object_unref (self);
}

static void
check_publish (const char *root_home)
{
  faults = accesses = warnings = 0;
  gboolean atomic = !strcmp (scenario, "atomic");
  /* 240 safe bytes plus "_h264_1920x1080" fills a 255-byte component. */
  char index[241];
  memset (index, 'A', sizeof index);
  index[atomic ? 240 : 1] = 0;
  GstLibuvcH264Src *self = source (index);
  writer = self;
  const char *home = getenv ("HOME");
  gchar *dir = g_build_filename (home, ".spspps", NULL);
  gchar *foreign = g_build_filename (dir, ".tmp-KEEP", NULL);
  fail_unless (spspps_build_path (path, sizeof path, home, index, 0, 1920, 1080) > 0);
  feed (self, 0x11);
  fail_unless (matches (0x11), "failed to seed old headers");
  fail_unless (g_file_set_contents (foreign, "keep", 4, NULL));
  if (atomic)
    other = source (index);

  gboolean no_io = TRUE;
  if (root_home) {
    fail_unless (setenv ("HOME", root_home, 1) == 0);
  } else if (!strcmp (scenario, "empty")) {
    fail_unless (setenv ("HOME", "", 1) == 0);
  } else if (!strcmp (scenario, "unset")) {
    fail_unless (unsetenv ("HOME") == 0);
  } else if (!strcmp (scenario, "relative")) {
    fail_unless (setenv ("HOME", ".", 1) == 0);
  } else if (!strcmp (scenario, "selector") || !strcmp (scenario, "component")) {
    g_free (self->index);
    self->index = !strcmp (scenario, "selector") ? g_strnfill (299, 'A')
                                                : g_strnfill (81, ':');
  } else
    no_io = FALSE;

  gst_debug_set_active (TRUE);
  gst_debug_set_threshold_for_name ("libuvch264src", GST_LEVEL_WARNING);
  gst_debug_add_log_function (log_cache, self, NULL);
  active = TRUE;
  if (no_io) {
    spspps_key_t key;
    spspps_key_snapshot (self, &key);
    fail_if (testing ("selector") && key.have_index, "truncated selector accepted");
    load_spspps (self, &key);
  }
  feed (self, 0x22);
  gboolean first = matches (atomic ? 0x22 : 0x11);
  if (testing ("relative")) {
    spspps_key_t key;
    fail_unless (setenv ("HOME", "rel/dir", 1) == 0);
    spspps_key_snapshot (self, &key);
    load_spspps (self, &key);
  }
  if (!atomic) {
    feed (self, 0x22);
    feed (self, 0x44);
  }
  active = FALSE;
  gboolean second = matches (atomic ? 0x22 : 0x11);
  int initial_warnings = warnings, initial_faults = faults;
  gboolean distinct = !strcmp (scenario, "short");
  if (distinct) {
    scenario = "rename";
    active = TRUE;
    feed (self, 0x55);
    active = FALSE;
    scenario = "short";
  }
  gst_debug_remove_log_function (log_cache);
  check_frames (self, atomic ? 2 : distinct ? 5 : 4);
  if (atomic)
    check_frames (other, 1);
  g_print ("%s: faults=%d accesses=%d warnings=%d old=%d competing=%d first=%d\n",
      root_home ? root_home : scenario, faults, accesses, warnings, saw_old, saw_other, first);
  if (atomic) {
    fail_unless (saw_old, "reader observed incomplete replacement");
    fail_unless (saw_other && first, "overlapping writers mixed or lost headers");
    fail_unless (private_temp && faults == 1);
    fail_unless (warnings == 0);
  } else {
    fail_unless (first && second && matches (0x11), "old cache was replaced on %s", scenario);
    if (no_io)
      fail_unless (accesses == 0, "invalid key or HOME reached filesystem");
    else
      fail_unless (initial_faults == 2, "expected two failed updates, got %d", initial_faults);
    fail_unless (initial_warnings == 1, "expected one warning, got %d", initial_warnings);
    if (distinct) {
      fail_unless (warnings == 2 && faults == 3, "different failure was suppressed");
      other = source (index);
      writer = other;
      gst_debug_add_log_function (log_cache, other, NULL);
      active = TRUE;
      feed (other, 0x66);
      active = FALSE;
      gst_debug_remove_log_function (log_cache);
      check_frames (other, 1);
      fail_unless (warnings == 3 && faults == 4 && matches (0x11),
          "another instance lost its warning or modified the cache");
    }
  }
  fail_unless (!unlink (path) && !unlink (foreign) && !rmdir (dir),
      "foreign file removed or temporary leaked");
  g_free (dir);
  g_free (foreign);
}

static void
check_edges (void)
{
  g_autofree gchar *home = g_strdup (g_getenv ("HOME"));
  g_autofree gchar *dir = g_build_filename (home, ".spspps", NULL);
  g_autofree gchar *link = g_build_filename (home, "root-link", NULL);
  g_autofree gchar *up = g_build_filename (dir, "..", NULL);
  g_autofree gchar *temp = g_build_filename (dir, ".tmp-uvc-AbC123", NULL);
  fail_unless (g_mkdir_with_parents (dir, 0700) == 0);
  writer = source ("A");
  spspps_key_t key;
  spspps_key_snapshot (writer, &key);
  fail_unless (spspps_build_path (path, sizeof path, home, "A", 0, 1920, 1080) > 0);
  guint frames = 0;
  active = TRUE;
  if (testing ("directory_link")) {
    g_autofree gchar *storage = g_build_filename (home, "storage", NULL);
    g_autofree gchar *target = g_build_filename (storage, "keep", NULL);
    fail_unless (!rename (dir, storage) && !symlink (storage, dir));
    feed (writer, 0x22);
    fail_unless (matches (0x22) && !g_file_test (path, G_FILE_TEST_IS_SYMLINK),
        "save through linked directory did not publish a regular file");
    fail_unless (g_file_set_contents (temp, "partial", 7, NULL) && !chmod (temp, 0600));
    load_spspps (writer, &key);
    fail_unless (access (temp, F_OK) && errno == ENOENT, "linked directory skipped cleanup");
    fail_unless (!rename (path, target) && !symlink (target, path));
    feed (writer, 0x33);
    frames += 2;
    fail_unless (g_file_test (path, G_FILE_TEST_IS_SYMLINK) && matches (0x22),
        "linked leaf was replaced or its target changed");
    fail_unless (!unlink (path) && !unlink (target) && !unlink (dir));
    fail_unless (!rename (storage, dir));
  } else if (testing ("directory_warnings")) {
    int fd = open (dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    fail_unless (fd >= 0 && !flock (fd, LOCK_EX | LOCK_NB));
    gst_debug_set_active (TRUE);
    gst_debug_set_threshold_for_name ("libuvch264src", GST_LEVEL_WARNING);
    gst_debug_add_log_function (log_cache, writer, NULL);
    feed (writer, 0x22);
    feed (writer, 0x33);
    fail_unless (warnings == 1 && !close (fd) && !rmdir (dir));
    scenario = "mkdir_failure";
    feed (writer, 0x44);
    feed (writer, 0x55);
    gst_debug_remove_log_function (log_cache);
    frames += 4;
    fail_unless (warnings == 2, "lock contention suppressed the directory creation warning");
    fail_unless (!__real_mkdir (dir, 0700));
  } else if (testing ("root_link")) {
      scenario = "root"; /* refuse even an attempted access under root */
      fail_unless (!symlink ("/", link) && !setenv ("HOME", link, 1));
      load_spspps (writer, &key);
      feed (writer, 0x22);
      frames++;
      fail_unless (accesses == 0 && writer->cache_warnings);
      fail_unless (!unlink (link));
  } else if (testing ("parent")) {
      fail_unless (!setenv ("HOME", up, 1));
      feed (writer, 0x22);
      frames++;
      fail_unless (matches (0x22));
  } else if (testing ("retry")) {
      scenario = "short";
      feed (writer, 0x22);
      fail_unless (faults == 1 && access (path, F_OK));
      scenario = "retry";
      now += 2 * G_TIME_SPAN_SECOND;
      feed (writer, 0x22);
      frames += 2;
      fail_unless (matches (0x22), "identical update never retried");
  } else if (testing ("orphan")) {
      g_autofree gchar *foreign = g_build_filename (dir, ".tmp-AbC123", NULL);
      fail_unless (g_file_set_contents (foreign, "keep", 4, NULL) && !chmod (foreign, 0600));
      fail_unless (g_file_set_contents (temp, "partial", 7, NULL) && !chmod (temp, 0600));
      load_spspps (writer, &key);
      fail_unless (access (temp, F_OK) && errno == ENOENT, "orphan left behind");
      fail_unless (!unlink (foreign));
  } else if (testing ("symlink")) {
      fail_unless (!symlink ("absent", path));
      feed (writer, 0x22);
      frames++;
      fail_unless (g_file_test (path, G_FILE_TEST_IS_SYMLINK));
  } else if (testing ("partial")) {
      key.is_h265 = TRUE;
      store_spspps (writer, &key);
      fail_unless (!writer->cache_warnings && accesses == 0,
          "incomplete sets spent the write warning");
  } else if (testing ("snapshot")) {
      feed (writer, 0x22);
      frames++;
      fail_unless (faults && matches (0x22), "saved sets torn during I/O");
  } else {
      fail_unless (testing ("limits"));
      g_free (writer->index);
      writer->index = g_strnfill (256, 'A');
      spspps_key_snapshot (writer, &key);
      fail_unless (!key.have_index && !key.index[0]);
      writer->index[241] = 0; /* 241 + 15 = 256 */
      spspps_key_snapshot (writer, &key);
      fail_unless (key.have_index);
      load_spspps (writer, &key);
      feed (writer, 0x22);
      frames++;
      fail_unless (!accesses && writer->cache_warnings);
  }
  active = FALSE;
  fail_unless (!setenv ("HOME", home, 1));
  check_frames (writer, frames);
  unlink (path);
  fail_unless (!rmdir (dir));
}

GST_START_TEST (test_cache_publish)
{
  scenario = getenv ("CACHE_CASE");
  fail_unless (scenario != NULL);
  if (!strcmp (scenario, "root")) {
    const char *homes[] = { "//", "/", "///", "/.", "//./", "/../", "/a/./b/../.." };
    gchar *saved = g_strdup (getenv ("HOME"));
    for (guint i = 0; i < G_N_ELEMENTS (homes); i++) {
      /* Seed and inspect only the private fixture. During the invalid HOME
       * probe the wrappers refuse all paths, regardless of their spelling. */
      check_publish (homes[i]);
      fail_unless (setenv ("HOME", saved, 1) == 0);
    }
    g_free (saved);
  } else if (g_strv_contains ((const gchar *[]) { "root_link", "parent", "retry",
          "orphan", "symlink", "partial", "snapshot", "limits",
          "directory_link", "directory_warnings", NULL }, scenario)) {
    check_edges ();
  } else {
    check_publish (NULL);
  }
}
GST_END_TEST;

static Suite *
cache_publish_suite (void)
{
  Suite *s = suite_create ("cache-publication");
  TCase *tc = tcase_create ("publication");
  tcase_add_test (tc, test_cache_publish);
  suite_add_tcase (s, tc);
  return s;
}

GST_CHECK_MAIN (cache_publish);
