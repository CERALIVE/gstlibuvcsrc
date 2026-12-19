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
    BAD_VPS, BAD_SPS, BAD_PPS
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

static gboolean cache_path(GstLibuvcH264Src *self, const spspps_key_t *key,
                           char path[DIRBUFLEN]) {
    const char *home = getenv("HOME");
    if (!home || home[0] != '/') {
        warn_once(self, NO_HOME, "HOME must be an absolute path", 0);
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

// Must only be called after the caps have been negotiated and the format is known
void load_spspps(GstLibuvcH264Src *self, const spspps_key_t *key) {
    char path[DIRBUFLEN];
    if (!cache_path(self, key, path)) return;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errno != ENOENT)
            warn_once(self, OPEN_READ, "cannot open for reading", errno);
    } else {
        unsigned char buf[SPSPPSBUFSZ*3];
        gsize read_bytes = fread(buf, 1, sizeof(buf), fp);
        int error = ferror(fp) ? (errno ? errno : EIO) : 0;
        int closed = fclose(fp);
        if (closed != 0)
            warn_once(self, CLOSE_READ, "read close failed", errno);
        if (error)
            warn_once(self, READ_FAILED, "read failed", error);
        if (error || closed != 0) return;

        #define MAX_UNITS_LOAD 3
        nal_unit_t units[MAX_UNITS_LOAD];
        gsize c = parse_nal_units(self->frame_format, units, MAX_UNITS_LOAD, buf, read_bytes);

        for (gsize i = 0; i < c; i++) {
            switch (units[i].type) {
                case UNIT_VPS:
                    if (units[i].len == 0 || units[i].len > SPSPPSBUFSZ) {
                        warn_once(self, BAD_VPS, "invalid cached VPS length", 0);
                        break;
                    }
                    memcpy(self->vps, units[i].ptr, units[i].len);
                    self->vps_length = units[i].len;
                    break;
                case UNIT_SPS:
                    if (units[i].len == 0 || units[i].len > SPSPPSBUFSZ) {
                        warn_once(self, BAD_SPS, "invalid cached SPS length", 0);
                        break;
                    }
                    memcpy(self->sps, units[i].ptr, units[i].len);
                    self->sps_length = units[i].len;
                    break;
                case UNIT_PPS:
                    if (units[i].len == 0 || units[i].len > SPSPPSBUFSZ) {
                        warn_once(self, BAD_PPS, "invalid cached PPS length", 0);
                        break;
                    }
                    memcpy(self->pps, units[i].ptr, units[i].len);
                    self->pps_length = units[i].len;
                    break;
                default:
                    // We shouldn't have other types; but ignore them if we do
                    break;
            }
        }
    }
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
