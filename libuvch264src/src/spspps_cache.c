#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"
#include "spspps_cache.h"
#include "spspps_path.h"

#define DIRBUFLEN 4096

enum cache_issue {
    NO_HOME, BAD_KEY, BAD_PATH, DIRECTORY, TEMP_FILE, TEMP_STREAM, OPEN_READ,
    READ_FAILED, CLOSE_READ, WRITE_FAILED, CLOSE_WRITE, PUBLISH, CLEANUP,
    BAD_FILE
};

static void warn_once(GstLibuvcH264Src *self, enum cache_issue issue,
                      const char *reason, int error) {
    guint bit = 1u << issue;
    guint previous = g_atomic_int_or(&self->cache_warnings, bit);
    if (!(previous & bit))
        GST_WARNING_OBJECT(self, "SPS/PPS cache: %s%s%s", reason,
                           error ? ": " : "", error ? g_strerror(error) : "");
}

/* Copy the cache-key fields out of the instance under GST_OBJECT_LOCK. This is
 * the writer-vs-reader handshake for self->index: set_property(PROP_INDEX) takes
 * the same lock to g_free()/replace it, so copying it here turns the historical
 * callback-thread use-after-free into a plain value copy. The lock is dropped
 * before any file I/O - it must NEVER be held across fopen/fread/fwrite. */
void spspps_key_snapshot(GstLibuvcH264Src *self, spspps_key_t *key) {
    GST_OBJECT_LOCK(self);
    /* Only direct callers without an open handle use the pending property. */
    const gchar *index = self->opened_index ? self->opened_index : self->index;
    key->have_index = index &&
        g_strlcpy(key->index, index, sizeof(key->index)) < sizeof(key->index);
    if (!key->have_index)
        key->index[0] = '\0';
    key->is_h265 = (self->frame_format == UVC_FRAME_FORMAT_H265);
    key->width = self->negotiated_width;
    key->height = self->negotiated_height;
    GST_OBJECT_UNLOCK(self);
}

/* Check lexical depth only. Never probe the filesystem or rewrite a valid HOME. */
static gboolean usable_home(const char *home) {
    if (!home || home[0] != '/') return FALSE;

    size_t depth = 0;
    const char *p = home;
    while (*p) {
        p += strspn(p, "/");
        size_t len = strcspn(p, "/");
        if (len == 2 && p[0] == '.' && p[1] == '.') {
            if (depth) depth--;
        } else if (len && !(len == 1 && p[0] == '.')) {
            depth++;
        }
        p += len;
    }
    return depth != 0;
}

static gboolean cache_path(GstLibuvcH264Src *self, const spspps_key_t *key,
                           char path[DIRBUFLEN]) {
    const char *home = getenv("HOME");
    if (!usable_home(home)) {
        warn_once(self, NO_HOME, "HOME must be an absolute path other than root", 0);
        return FALSE;
    }
    if (!key->have_index) {
        warn_once(self, BAD_KEY, "missing or truncated selector", 0);
        return FALSE;
    }
    if (spspps_build_path(path, DIRBUFLEN, home, key->index, key->is_h265,
                          key->width, key->height) < 0 ||
        strlen(strrchr(path, '/') + 1) > NAME_MAX) {
        warn_once(self, BAD_PATH, "path or escaped filename too long", 0);
        return FALSE;
    }
    return TRUE;
}

/* A saved header file counts only as a whole: every set the codec needs, once each and in
 * order. The scanner's spans touch each other and the last one runs to the end, so a start
 * code at byte 0 and the right number of units leave no byte unchecked.
 * parameter_set_is_complete() needs such a span: it takes the start code and the type as
 * already read. Zero bytes after a set are legal padding. The writer leaves them out, but
 * older releases saved them, so they must load. */
static gboolean parse_saved_file(enum uvc_frame_format format, unsigned char *buf, gsize size,
                                 nal_unit_t sets[3]) {
    static const nal_unit_type_t order[] = { UNIT_VPS, UNIT_SPS, UNIT_PPS };
    const gsize first = (format == UVC_FRAME_FORMAT_H265) ? 0 : 1;
    const gsize count = G_N_ELEMENTS(order) - first;

    if (count_nal_units(format, buf, size) != count) return FALSE;
    parse_nal_units(format, sets + first, count, buf, size);
    if (sets[first].ptr != buf) return FALSE;
    for (gsize i = first; i < G_N_ELEMENTS(order); i++)
        if (sets[i].type != order[i] || !parameter_set_is_complete(format, &sets[i]))
            return FALSE;
    return TRUE;
}

/* Takes over every set of the file or none. Call it before the feeder starts, with the
 * caps negotiated. What it loads fits the selector, codec and size. That does not prove
 * that the camera still encodes with it, so live sets always win. */
void load_spspps(GstLibuvcH264Src *self, const spspps_key_t *key) {
    char path[DIRBUFLEN];
    if (!cache_path(self, key, path)) return;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errno != ENOENT)
            warn_once(self, OPEN_READ, "cannot open for reading", errno);
        return;
    }

    /* One byte more than a whole file can have, so that a longer one shows. */
    unsigned char buf[3 * SPSPPSBUFSZ + 1];
    const gsize limit = (key->is_h265 ? 3 : 2) * SPSPPSBUFSZ;
    errno = 0;
    gsize size = fread(buf, 1, limit + 1, fp);
    int error = ferror(fp) ? (errno ? errno : EIO) : 0;
    gboolean ended = feof(fp) != 0;
    int closed = fclose(fp);
    if (closed != 0)
        warn_once(self, CLOSE_READ, "read close failed", errno);
    if (error)
        warn_once(self, READ_FAILED, "read failed", error);
    if (error || closed != 0) return;

    nal_unit_t sets[3];
    if (!ended || size > limit ||
        !parse_saved_file(key->is_h265 ? UVC_FRAME_FORMAT_H265 : UVC_FRAME_FORMAT_H264,
                          buf, size, sets)) {
        warn_once(self, BAD_FILE, "ignored an incomplete or wrong saved header file", 0);
        return;
    }

    if (key->is_h265) {
        memcpy(self->vps, sets[0].ptr, sets[0].len);
        self->vps_length = (gint)sets[0].len;
    }
    memcpy(self->sps, sets[1].ptr, sets[1].len);
    self->sps_length = (gint)sets[1].len;
    memcpy(self->pps, sets[2].ptr, sets[2].len);
    self->pps_length = (gint)sets[2].len;
}

static gboolean write_set(FILE *fp, const unsigned char *data, gint length) {
    gsize size = spspps_clamp_len(length);
    if (!size || size != (gsize)length) {
        errno = EINVAL;
        return FALSE;
    }
    return fwrite(data, 1, size, fp) == size && !ferror(fp);
}

void store_spspps(GstLibuvcH264Src *self, const spspps_key_t *key) {
    char path[DIRBUFLEN], temp[DIRBUFLEN];
    if (!cache_path(self, key, path)) return;

    /* Replace the leaf, never append to a possibly NAME_MAX-sized filename. */
    size_t dir_len = strrchr(path, '/') - path;
    const char suffix[] = "/.tmp-XXXXXX";
    if (dir_len + sizeof(suffix) > sizeof(temp)) {
        warn_once(self, BAD_PATH, "temporary path too long", 0);
        return;
    }
    memcpy(temp, path, dir_len);
    temp[dir_len] = '\0';
    if (mkdir(temp, 0700) && errno != EEXIST) {
        warn_once(self, DIRECTORY, "cannot create directory", errno);
        return;
    }
    memcpy(temp + dir_len, suffix, sizeof(suffix));
    int fd = g_mkstemp_full(temp, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        warn_once(self, TEMP_FILE, "cannot create temporary file", errno);
        return;
    }
    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        warn_once(self, TEMP_STREAM, "cannot open temporary stream", errno);
        if (close(fd))
            warn_once(self, CLOSE_WRITE, "temporary close failed", errno);
    } else {
        errno = 0;
        gboolean ok = (!key->is_h265 || write_set(fp, self->vps, self->vps_length)) &&
                      write_set(fp, self->sps, self->sps_length) &&
                      write_set(fp, self->pps, self->pps_length);
        if (!ok)
            warn_once(self, WRITE_FAILED, "write failed", errno ? errno : EIO);
        if (fclose(fp) != 0)
            warn_once(self, CLOSE_WRITE, "write close failed", errno);
        else if (ok) {
            if (rename(temp, path) == 0) return;
            warn_once(self, PUBLISH, "rename failed", errno);
        }
    }
    if (unlink(temp))
        warn_once(self, CLEANUP, "temporary cleanup failed", errno);
}
