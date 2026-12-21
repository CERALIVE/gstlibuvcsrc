#include <sys/stat.h>
#include <sys/file.h>
#include <dirent.h>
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
#define TEMP_PREFIX ".tmp-uvc-"

enum cache_issue {
    NO_HOME, BAD_KEY, BAD_PATH, DIRECTORY, TEMP_FILE, TEMP_STREAM, OPEN_READ,
    READ_FAILED, CLOSE_READ, WRITE_FAILED, CLOSE_WRITE, PUBLISH, CLEANUP,
    BAD_FILE, LINK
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
    char resolved[PATH_MAX];
    if (!realpath(home, resolved) || !usable_home(resolved)) {
        warn_once(self, NO_HOME, "cannot resolve HOME to a non-root directory", 0);
        return FALSE;
    }
    struct stat st;
    if (!lstat(path, &st) && S_ISLNK(st.st_mode)) {
        warn_once(self, LINK, "ignoring a symbolic link at the cache file", 0);
        return FALSE;
    }
    return TRUE;
}

/* Writers share the directory lock from before creation through rename. A
 * restart may reap abandoned private files only when no writer holds it. */
static void clean_temps(const char *path) {
    g_autofree gchar *parent = g_path_get_dirname(path);
    int fd = open(parent, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return;
    }
    if (!flock(fd, LOCK_EX | LOCK_NB)) {
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            const char *name = entry->d_name;
            if (!g_str_has_prefix(name, TEMP_PREFIX)) continue;
            const char *p = name + sizeof(TEMP_PREFIX) - 1;
            if (strlen(p) != 6) continue;
            while (g_ascii_isalnum(*p)) p++;
            struct stat st;
            if (!*p && !fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) &&
                S_ISREG(st.st_mode) && st.st_uid == geteuid() && st.st_nlink == 1 &&
                (st.st_mode & 0777) == 0600)
                unlinkat(fd, name, 0);
        }
    }
    closedir(dir);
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
    clean_temps(path);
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

    GST_OBJECT_LOCK(self);
    if (key->is_h265) {
        memcpy(self->vps, sets[0].ptr, sets[0].len);
        self->vps_length = (gint)sets[0].len;
    }
    memcpy(self->sps, sets[1].ptr, sets[1].len);
    self->sps_length = (gint)sets[1].len;
    memcpy(self->pps, sets[2].ptr, sets[2].len);
    self->pps_length = (gint)sets[2].len;
    self->have_headers = TRUE;
    GST_OBJECT_UNLOCK(self);
}

static gboolean publish_file(GstLibuvcH264Src *self, const spspps_key_t *key) {
    unsigned char sets[3][SPSPPSBUFSZ];
    guint first = key->is_h265 ? 0 : 1;
    GST_OBJECT_LOCK(self);
    const unsigned char *data[] = {self->vps, self->sps, self->pps};
    gint lengths[] = {self->vps_length, self->sps_length, self->pps_length};
    for (guint i = first; i < G_N_ELEMENTS(data); i++) {
        gsize size = spspps_clamp_len(lengths[i]);
        if (!size || size != (gsize)lengths[i]) {
            GST_OBJECT_UNLOCK(self);
            return FALSE;
        }
        memcpy(sets[i], data[i], size);
    }
    GST_OBJECT_UNLOCK(self);

    char path[DIRBUFLEN], temp[DIRBUFLEN];
    if (!cache_path(self, key, path)) return FALSE;

    /* Replace the leaf, never append to a possibly NAME_MAX-sized filename. */
    size_t dir_len = strrchr(path, '/') - path;
    const char suffix[] = "/" TEMP_PREFIX "XXXXXX";
    if (dir_len + sizeof(suffix) > sizeof(temp)) {
        warn_once(self, BAD_PATH, "temporary path too long", 0);
        return FALSE;
    }
    memcpy(temp, path, dir_len);
    temp[dir_len] = '\0';
    if (mkdir(temp, 0700) && errno != EEXIST) {
        warn_once(self, DIRECTORY, "cannot create directory", errno);
        return FALSE;
    }
    int dir = open(temp, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0 || flock(dir, LOCK_SH | LOCK_NB)) {
        warn_once(self, DIRECTORY, "cannot lock cache directory", errno);
        if (dir >= 0) close(dir);
        return FALSE;
    }
    memcpy(temp + dir_len, suffix, sizeof(suffix));
    int fd = g_mkstemp_full(temp, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        warn_once(self, TEMP_FILE, "cannot create temporary file", errno);
        close(dir);
        return FALSE;
    }
    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        warn_once(self, TEMP_STREAM, "cannot open temporary stream", errno);
        if (close(fd))
            warn_once(self, CLOSE_WRITE, "temporary close failed", errno);
    } else {
        errno = 0;
        gboolean ok = TRUE;
        for (guint i = first; ok && i < G_N_ELEMENTS(sets); i++) {
            gsize size = lengths[i];
            ok = fwrite(sets[i], 1, size, fp) == size && !ferror(fp);
        }
        if (!ok)
            warn_once(self, WRITE_FAILED, "write failed", errno ? errno : EIO);
        if (fclose(fp) != 0)
            warn_once(self, CLOSE_WRITE, "write close failed", errno);
        else if (ok) {
            if (rename(temp, path) == 0) {
                close(dir);
                return TRUE;
            }
            warn_once(self, PUBLISH, "rename failed", errno);
        }
    }
    if (unlink(temp))
        warn_once(self, CLEANUP, "temporary cleanup failed", errno);
    close(dir);
    return FALSE;
}

void store_spspps(GstLibuvcH264Src *self, const spspps_key_t *key) {
    self->retry_save_at = publish_file(self, key) ? 0 :
                          g_get_monotonic_time() + G_TIME_SPAN_SECOND;
}
