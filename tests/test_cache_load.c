/* The real reader, writer and IDR path. Only the file call named by the case
 * misbehaves, on a file that is whole. */
#include <gst/check/gstcheck.h>
#include <string.h>
#include <unistd.h>
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"
#include "spspps_cache.h"
#include "spspps_path.h"

#define S "\0\0\1\x67\xaa"
#define P "\0\0\0\1\x68\xab"
#define A S P
#define CHANGED S "\0\0\0\1\x68\xac"
#define PADDED S "\0" P "\0"
#define HALF_B "\0\0\1\x67\xba"
#define B HALF_B "\0\0\0\1\x68\xbb"
#define IDR "\0\0\0\1\x65\x81"
#define V "\0\0\1\x40\1\xa1"
#define T "\0\0\1\x42\1\xa2"
#define Q "\0\0\1\x44\1\xa3"
#define H V T Q
#define I "\0\0\1\x26\1\x81"
#define BYTES(x) x, sizeof (x) - 1

static char path[4096];
static spspps_key_t key;
static GstLibuvcH264Src *writer;
enum { NORMAL, READ_ERROR, CLOSE_ERROR, NO_END, OVERLAP };
static int fault, hits, changed;

static GstLibuvcH264Src *
source (void)
{
  GstLibuvcH264Src *src = g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL);
  src->frame_format = key.is_h265 ? UVC_FRAME_FORMAT_H265 : UVC_FRAME_FORMAT_H264;
  src->negotiated_width = 1920;
  src->negotiated_height = 1080;
  return src;
}

static void
picture (GstLibuvcH264Src *src, const char *input, gsize size, const char *want, gsize len)
{
  uvc_frame_t frame = { .data = (void *) input, .data_bytes = size,
    .frame_format = src->frame_format };
  src->clock = gst_system_clock_obtain ();
  frame_callback (&frame, src);
  gst_object_unref (src->clock);
  src->clock = NULL;
  GstBuffer *out = g_async_queue_try_pop (src->frame_queue);
  fail_unless (out && gst_buffer_get_size (out) == len &&
      !gst_buffer_memcmp (out, 0, want, len), "wrong picture");
  gst_buffer_unref (out);
}

static void
save (const char *data, gsize len)
{
  fail_unless (g_file_set_contents (path, data, len, NULL));
}

static void
saved (const char *want, gsize len)
{
  g_autofree gchar *bytes = NULL;
  gsize n;
  fail_unless (g_file_get_contents (path, &bytes, &n, NULL));
  fail_unless (n == len && !memcmp (bytes, want, len), "wrong saved header file");
}

/* A new source loads the file and puts its sets in front of a bare IDR. */
static void
restart (const char *want, gsize len)
{
  GstLibuvcH264Src *src = source ();
  load_spspps (src, &key);
  picture (src, key.is_h265 ? I : IDR, key.is_h265 ? sizeof I - 1 : sizeof IDR - 1, want, len);
  gst_object_unref (src);
}

static gboolean
failing (int call)
{
  hits += fault == call;
  return fault == call;
}

FILE *__real_fopen (const char *, const char *);
FILE *
__wrap_fopen (const char *name, const char *mode)
{
  FILE *fp = __real_fopen (name, mode);
  if (failing (OVERLAP)) {
    /* Reader one has A open, unread. B replaces it and reader two finishes. */
    fault = NORMAL;
    picture (writer, BYTES (B IDR), BYTES (B IDR));
    saved (BYTES (B));
    restart (BYTES (B IDR));
  }
  return fp;
}

int __real_ferror (FILE *);
int __wrap_ferror (FILE *fp) { return failing (READ_ERROR) ? 1 : __real_ferror (fp); }
int __real_feof (FILE *);
int __wrap_feof (FILE *fp) { return failing (NO_END) ? 0 : __real_feof (fp); }
int __real_fclose (FILE *);
int
__wrap_fclose (FILE *fp)
{
  int rc = __real_fclose (fp);
  return failing (CLOSE_ERROR) ? EOF : rc;
}

/* The file must change nothing in the source, and stay as it is. */
static void
miss (GstLibuvcH264Src *src, const char *data, gsize len, const char *label)
{
  guint8 old[SPSPPSBUFSZ];
  memset (old, 0x55, sizeof old);
  memcpy (src->vps, old, sizeof old);
  memcpy (src->sps, old, sizeof old);
  memcpy (src->pps, old, sizeof old);
  src->vps_length = 1;
  src->sps_length = 2;
  src->pps_length = 3;
  save (data, len);
  hits = 0;
  load_spspps (src, &key);
  fail_unless (hits == (fault != NORMAL), "the reader never checked for fault %d", fault);
  fault = NORMAL;
  saved (data, len);
  gboolean same = src->vps_length == 1 && src->sps_length == 2 && src->pps_length == 3 &&
      !memcmp (src->vps, old, sizeof old) && !memcmp (src->sps, old, sizeof old) &&
      !memcmp (src->pps, old, sizeof old);
  g_print ("%s: %s (%zu bytes)\n", same ? "ignored" : "LOADED", label, len);
  changed += !same;
}

#define MISS(x) miss (src, BYTES (x), #x)

GST_START_TEST (test_cache_load)
{
  const char *name = g_getenv ("LOAD_CASE");
  fail_unless (name != NULL);
  g_autofree gchar *home = g_dir_make_tmp ("cache-load-XXXXXX", NULL);
  fail_unless (home && g_setenv ("HOME", home, TRUE));
  key.is_h265 = !strcmp (name, "hevc") || !strcmp (name, "limit");
  GstLibuvcH264Src *src = source ();
  spspps_key_snapshot (src, &key);
  fail_unless (spspps_build_path (path, sizeof path, home, key.index,
          key.is_h265, 1920, 1080) > 0);
  g_autofree gchar *dir = g_path_get_dirname (path);
  fail_unless (g_mkdir_with_parents (dir, 0700) == 0);

  if (!strcmp (name, "avc")) {
    load_spspps (src, &key);
    fail_unless (!src->cache_warnings && access (path, F_OK), "a missing file is normal");
    MISS (""); MISS (H); MISS (P); MISS (S); MISS (P S); MISS (S S);
    MISS ("x" A); MISS (A P); MISS (A IDR); MISS (A "\0\0\1");
    MISS ("\0\0\1\xe7\xaa" P); MISS (S "\0\0\1\x68");
    MISS (S "\0\0\1\x09\x10");
    char full[2 * SPSPPSBUFSZ + 1];
    memset (full, 0xbb, sizeof full);
    memcpy (full, BYTES (S));
    memcpy (full + SPSPPSBUFSZ, BYTES (P));
    miss (src, full, sizeof full, "one byte over");
    save (full, sizeof full - 1);
    load_spspps (src, &key);
    fail_unless (src->sps_length + src->pps_length == 2 * SPSPPSBUFSZ);
    fail_unless (src->vps_length == 1 && src->vps[0] == 0x55, "H.264 changed the VPS");
    /* A damaged payload that still looks like one is not detectable. */
    save (BYTES (CHANGED)); restart (BYTES (CHANGED IDR));
    /* Older releases saved zero padding too. It loads, but is not saved again. */
    save (BYTES (PADDED)); restart (BYTES (PADDED IDR));
    writer = source ();
    picture (writer, BYTES (PADDED IDR), BYTES (PADDED IDR));
    saved (BYTES (A));
    restart (BYTES (A IDR));
  } else if (!strcmp (name, "hevc")) {
    MISS (A); MISS (V); MISS (T Q); MISS (V Q T); MISS (H I);
    MISS (H "\0\0\0\1"); MISS (V T "\0\0\1\x44\0\xaa");
    MISS (V "\0\0\1\x42" Q); MISS (V T "\0\0\1\x44\1\0");
    /* A whole live update still replaces an unusable file. */
    picture (src, BYTES (H I), BYTES (H I));
    saved (BYTES (H));
    restart (BYTES (H I));
  } else if (!strcmp (name, "limit")) {
    char full[3 * SPSPPSBUFSZ + 1];
    memset (full, 0xaa, sizeof full);
    memcpy (full, BYTES (V));
    memcpy (full + SPSPPSBUFSZ, BYTES (T));
    memcpy (full + 2 * SPSPPSBUFSZ, BYTES (Q));
    miss (src, full, sizeof full, "one byte over");
    g_autofree char *large = g_strnfill (4 * SPSPPSBUFSZ, 'x');
    memcpy (large, full, sizeof full);
    miss (src, large, 4 * SPSPPSBUFSZ, "well over");
    save (full, sizeof full - 1);
    load_spspps (src, &key);
    fail_unless (src->vps_length + src->sps_length + src->pps_length == 3 * SPSPPSBUFSZ);
    full[SPSPPSBUFSZ] = full[SPSPPSBUFSZ - 1];
    memcpy (full + SPSPPSBUFSZ + 1, BYTES (T));
    miss (src, full, sizeof full - 1, "oversized VPS");
  } else if (!strcmp (name, "io")) {
    fault = READ_ERROR; MISS (A);
    fault = CLOSE_ERROR; MISS (A);
    fault = NO_END; MISS (A);
    picture (src, BYTES (B IDR), BYTES (B IDR));
    saved (BYTES (B));
  } else {
    fail_unless (!strcmp (name, "readers"));
    writer = source ();
    picture (writer, BYTES (A IDR), BYTES (A IDR));
    saved (BYTES (A));
    fault = OVERLAP;
    load_spspps (src, &key);
    fail_unless (hits == 1);
    /* Older releases rewrote the file in place. A reader that catches half
     * of B must not mix it with A. */
    save (BYTES (HALF_B));
    load_spspps (src, &key);
    picture (src, BYTES (IDR), BYTES (A IDR));
  }
  guint warnings = src->cache_warnings;
  gst_object_unref (src);
  g_clear_object (&writer);
  fail_unless (!unlink (path) && !rmdir (dir) && !rmdir (home));
  fail_unless (!changed, "%d unusable files changed the headers", changed);
  fail_unless (warnings, "an unusable file was not logged");
}
GST_END_TEST;

static Suite *
cache_load_suite (void)
{
  Suite *s = suite_create ("cache-load");
  TCase *tc = tcase_create ("load");
  tcase_add_test (tc, test_cache_load);
  suite_add_tcase (s, tc);
  return s;
}

GST_CHECK_MAIN (cache_load);
