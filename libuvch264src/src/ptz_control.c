#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <errno.h>
#include "gstlibuvch264src_internal.h"
#include "ptz_control.h"
#include "gstlibuvch264src_error.h"

static char* gst_libuvc_h264_src_process_control_command(GstLibuvcH264Src *self, const char *command);

/* Per-process counter so two elements in one process derive distinct default
 * socket paths - the pid is shared, only this disambiguates them (M9). */
static gint control_socket_seq = 0;

/* Names one start may try. Crash leftovers are never removed here, so a pid that
 * came round again can meet a run of them; give up rather than walk it all. */
#define CONTROL_AUTO_CANDIDATES 16

/* Remove path only while it is still the node this element bound. Call it BEFORE
 * closing the listening fd: the open socket holds that inode, so nobody else's
 * file can carry its number yet. The directory is trusted - lstat() and unlink()
 * are two steps, which a hostile writer in it could get between. */
static void control_socket_remove(GstLibuvcH264Src *self, const gchar *path,
                                  dev_t dev, ino_t ino) {
    struct stat st;

    if (lstat(path, &st) < 0 || !S_ISSOCK(st.st_mode) ||
        st.st_dev != dev || st.st_ino != ino) {
        GST_WARNING_OBJECT(self, "%s is no longer this element's control socket; "
                           "leaving it alone", path);
        return;
    }
    if (unlink(path) < 0)
        GST_WARNING_OBJECT(self, "Failed to remove control socket %s: %s", path,
                           g_strerror(errno));
}

gboolean gst_libuvc_h264_src_control_socket_bind(GstLibuvcH264Src *self,
                                                 const gchar *configured) {
    struct sockaddr_un addr;
    struct stat st;
    g_autofree gchar *path = g_strdup(configured);
    const gchar *runtime = g_getenv("XDG_RUNTIME_DIR");

    if (configured == NULL && (runtime == NULL || !g_path_is_absolute(runtime))) {
        GST_ERROR_OBJECT(self, "XDG_RUNTIME_DIR is unset or not absolute; refusing "
                         "to bind the control socket in an unknown location");
        return FALSE;
    }

    /* Build both fds on LOCALS until they are fully ready, then publish them under
     * control_mutex, so a half-built socket is never visible. */
    int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (wake < 0 || fd < 0) {
        GST_ERROR_OBJECT(self, "Failed to create control socket");
        goto fail;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;

    /* bind() itself decides whether a name is free. Never unlink first and never
     * probe by connecting: an owner between its bind() and listen() refuses
     * connections exactly as a crash leftover does. Only an automatic name may
     * move on to the next one; an explicit path gets a single attempt. */
    int err = EADDRINUSE;
    for (int i = 0; err == EADDRINUSE &&
                    i < (configured ? 1 : CONTROL_AUTO_CANDIDATES); i++) {
        if (configured == NULL) {
            /* A restart tries this instance's previous name first. */
            if (i > 0 || self->control_auto_id < 0)
                self->control_auto_id = g_atomic_int_add(&control_socket_seq, 1);
            g_free(path);
            path = g_strdup_printf("%s/libuvch264src-%d-%u.sock", runtime,
                                   (int) getpid(), (guint) self->control_auto_id);
        }
        if (g_strlcpy(addr.sun_path, path, sizeof(addr.sun_path)) >=
            sizeof(addr.sun_path))
            err = ENAMETOOLONG;
        else
            err = bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ? errno : 0;
    }
    if (err != 0) {
        GST_WARNING_OBJECT(self, "Failed to bind control socket at %s: %s", path,
                           g_strerror(err));
        goto fail;
    }

    if (lstat(path, &st) < 0 || !S_ISSOCK(st.st_mode)) {
        GST_WARNING_OBJECT(self, "Cannot identify the control socket just bound at "
                           "%s; leaving it alone", path);
        goto fail;
    }

    /* Owner-only: the socket carries unauthenticated PTZ control, so restrict it
     * to this user on top of the already-0700 $XDG_RUNTIME_DIR (M9). */
    if (chmod(path, S_IRUSR | S_IWUSR) < 0 || listen(fd, 5) < 0) {
        GST_ERROR_OBJECT(self, "Failed to make control socket %s private and "
                         "listen on it: %s", path, g_strerror(errno));
        control_socket_remove(self, path, st.st_dev, st.st_ino);
        goto fail;
    }

    g_mutex_lock(&self->control_mutex);
    self->control_socket = fd;
    self->control_wake = wake;
    g_mutex_unlock(&self->control_mutex);

    GST_INFO_OBJECT(self, "Control socket listening on %s", path);
    self->control_bound_dev = st.st_dev;
    self->control_bound_ino = st.st_ino;
    GST_OBJECT_LOCK(self);
    self->control_bound_path = g_steal_pointer(&path);
    GST_OBJECT_UNLOCK(self);
    return TRUE;

fail:
    if (fd >= 0)
        close(fd);
    if (wake >= 0)
        close(wake);
    return FALSE;
}

void gst_libuvc_h264_src_control_socket_unbind(GstLibuvcH264Src *self) {
    GST_OBJECT_LOCK(self);
    g_autofree gchar *path = g_steal_pointer(&self->control_bound_path);
    GST_OBJECT_UNLOCK(self);

    if (path != NULL)
        control_socket_remove(self, path, self->control_bound_dev,
                              self->control_bound_ino);

    /* stop() has already joined the control thread, so nothing is waiting on
     * either fd; the lock pairs with the snapshot the thread took. */
    g_mutex_lock(&self->control_mutex);
    if (self->control_socket >= 0) {
        close(self->control_socket);
        close(self->control_wake);
        self->control_socket = -1;
        self->control_wake = -1;
    }
    g_mutex_unlock(&self->control_mutex);
}

/* Wait up to one second for fd to become readable: 1 when it is, 0 when the second
 * is over, -1 when stop() asked for the thread or the wait failed. stop() writes
 * to wake_fd once and nobody drains it, so every later wait also returns at once. */
static int control_wait(GstLibuvcH264Src *self, int wake_fd, int fd) {
    struct pollfd fds[] = {
        { .fd = wake_fd, .events = POLLIN },
        { .fd = fd, .events = POLLIN },
    };
    gint64 deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
    int ready;

    do {
        gint64 left = MAX(deadline - g_get_monotonic_time(), 0);
        ready = poll(fds, G_N_ELEMENTS(fds), (int) ((left + 999) / 1000));
    } while (ready < 0 && errno == EINTR);

    if (ready < 0)
        GST_WARNING_OBJECT(self, "Poll error in control thread: %s",
                           g_strerror(errno));
    return ready > 0 && fds[0].revents != 0 ? -1 : ready;
}

// Control socket accept loop. The socket is already created, bound and listening
// (gst_libuvc_h264_src_control_socket_bind, run in start()), which closes the old
// race where the listening fd was assigned from inside this thread.
gpointer gst_libuvc_h264_src_control_thread(gpointer data) {
    GstLibuvcH264Src *self = (GstLibuvcH264Src *)data;
    char buffer[256];

    /* Both fds outlive this thread: stop() joins it before unbind() closes them. */
    g_mutex_lock(&self->control_mutex);
    int listen_fd = self->control_socket;
    int wake_fd = self->control_wake;
    g_mutex_unlock(&self->control_mutex);

    /* stop() clears control_running (atomically) and then signals wake_fd; the one
     * second bound re-reads the flag should that signal ever be missed. */
    while (g_atomic_int_get(&self->control_running)) {
        int ready = control_wait(self, wake_fd, listen_fd);
        if (ready < 0)
            break;
        if (ready == 0)
            continue;

        int client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0)
            continue;

        /* Clients are served one at a time, so one that connects and sends
         * nothing is dropped after the bound instead of holding up the rest. */
        ssize_t len = 0;
        if (control_wait(self, wake_fd, client_fd) > 0)
            len = recv(client_fd, buffer, sizeof(buffer) - 1, MSG_DONTWAIT);
        if (len > 0) {
            /* Explicit framing: the command runs from buffer[0] up to the first
             * line terminator (LF/CR) or embedded NUL, whichever comes first.
             * This strips the trailing newline a line-oriented client sends and
             * bounds the token strcmp()/sscanf() inspect to clean bytes. */
            size_t cmd_len = 0;
            while (cmd_len < (size_t) len &&
                   buffer[cmd_len] != '\n' &&
                   buffer[cmd_len] != '\r' &&
                   buffer[cmd_len] != '\0') {
                cmd_len++;
            }
            gboolean terminated = (cmd_len < (size_t) len);

            char *response;
            if (!terminated && len == (ssize_t) (sizeof(buffer) - 1)) {
                /* The read filled the buffer with no terminator in sight: the
                 * command is longer than we accept (or unframed garbage). Reject
                 * it cleanly instead of letting sscanf() latch onto a valid
                 * prefix of an unbounded blob and drive the device. */
                response = g_strdup("ERROR: command too long");
            } else {
                /* NUL-terminate at the ACTUAL framed length, never at
                 * sizeof(buffer)-1, so a non-terminated or embedded-NUL read can
                 * never run strcmp()/sscanf() past the command's real bytes. */
                buffer[cmd_len] = '\0';
                GST_INFO_OBJECT(self, "Received control command: %s", buffer);
                response = gst_libuvc_h264_src_process_control_command(self, buffer);
                if (response == NULL)
                    response = g_strdup("OK");
            }

            /* The one short reply always fits a new connection's buffer, so never
             * wait for a client that is slow to read. MSG_NOSIGNAL: one that has
             * already disconnected must not raise SIGPIPE. */
            if (send(client_fd, response, strlen(response),
                     MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
                GST_WARNING_OBJECT(self, "Failed to write response to control socket");
            g_free(response);
        }
        close(client_fd);
    }

    GST_DEBUG_OBJECT(self, "Control thread exiting");
    return NULL;
}

/* Routes through the shared Task-12 PTZ helpers (one clamp/gate/lock path for
 * both properties and socket). The setters lock control_mutex internally, so
 * they MUST be called without it held; GET_* snapshots cached state separately. */
static char* gst_libuvc_h264_src_process_control_command(GstLibuvcH264Src *self, const char *command) {
    int pan, tilt, zoom;

    if (sscanf(command, "PAN_TILT %d %d", &pan, &tilt) == 2) {
        gboolean any = FALSE, ok = TRUE;
        if (self->pan_supported) {
            any = TRUE;
            ok = gst_libuvc_h264_src_ptz_set_pan(self, pan) && ok;
        }
        if (self->tilt_supported) {
            any = TRUE;
            ok = gst_libuvc_h264_src_ptz_set_tilt(self, tilt) && ok;
        }
        if (!any) return g_strdup("ERROR: pan/tilt not supported");
        if (!ok) return g_strdup("ERROR: pan/tilt transfer failed");

        g_mutex_lock(&self->control_mutex);
        gint p = self->pan_cur, t = self->tilt_cur;
        g_mutex_unlock(&self->control_mutex);
        return g_strdup_printf("OK pan=%d tilt=%d", p, t);
    }
    else if (sscanf(command, "ZOOM %d", &zoom) == 1) {
        if (!self->zoom_supported) return g_strdup("ERROR: zoom not supported");
        if (!gst_libuvc_h264_src_ptz_set_zoom(self, zoom))
            return g_strdup("ERROR: zoom transfer failed");

        g_mutex_lock(&self->control_mutex);
        gint z = self->zoom_cur;
        g_mutex_unlock(&self->control_mutex);
        return g_strdup_printf("OK zoom=%d", z);
    }
    else if (strcmp(command, "GET_POSITION") == 0) {
        g_mutex_lock(&self->control_mutex);
        gint p = self->pan_cur, t = self->tilt_cur, z = self->zoom_cur;
        g_mutex_unlock(&self->control_mutex);
        return g_strdup_printf("OK pan=%d tilt=%d zoom=%d", p, t, z);
    }
    else if (strcmp(command, "GET_CAPABILITIES") == 0) {
        g_mutex_lock(&self->control_mutex);
        gboolean ps = self->pan_supported, ts = self->tilt_supported, zs = self->zoom_supported;
        gint pmin = self->pan_min, pmax = self->pan_max;
        gint tmin = self->tilt_min, tmax = self->tilt_max;
        gint zmin = self->zoom_min, zmax = self->zoom_max;
        g_mutex_unlock(&self->control_mutex);

        GString *caps = g_string_new("CAPABILITIES:");
        if (ps) g_string_append_printf(caps, " pan=[%d,%d]", pmin, pmax);
        if (ts) g_string_append_printf(caps, " tilt=[%d,%d]", tmin, tmax);
        if (zs) g_string_append_printf(caps, " zoom=[%d,%d]", zmin, zmax);
        return g_string_free(caps, FALSE);
    }

    return g_strdup("ERROR: Unknown command");
}

static gint ptz_clamp(gint value, gint lo, gint hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

void gst_libuvc_h264_src_ptz_probe_capabilities(GstLibuvcH264Src *self) {
    /* M6: start every axis gated off with zeroed ranges; only a fully-checked
     * probe re-enables one, so an unchecked GET_* value is never stored. */
    self->pan_supported = FALSE;
    self->tilt_supported = FALSE;
    self->zoom_supported = FALSE;
    self->ptz_supported = FALSE;
    self->pan_min = self->pan_max = self->pan_cur = 0;
    self->tilt_min = self->tilt_max = self->tilt_cur = 0;
    self->zoom_min = self->zoom_max = self->zoom_cur = 0;

    if (!self->uvc_devh) return;

    g_mutex_lock(&self->control_mutex);

    /* PanTilt is one UVC control carrying both axes. Trust the range only when
     * MIN, MAX and RES all succeed; an axis counts as supported only if its own
     * range is non-degenerate, so a device with a fixed axis stays gated off. */
    int32_t pan_min = 0, pan_max = 0, pan_res = 0;
    int32_t tilt_min = 0, tilt_max = 0, tilt_res = 0;
    uvc_error_t pt_min = uvc_get_pantilt_abs(self->uvc_devh, &pan_min, &tilt_min, UVC_GET_MIN);
    uvc_error_t pt_max = uvc_get_pantilt_abs(self->uvc_devh, &pan_max, &tilt_max, UVC_GET_MAX);
    uvc_error_t pt_res = uvc_get_pantilt_abs(self->uvc_devh, &pan_res, &tilt_res, UVC_GET_RES);

    if (pt_min == UVC_SUCCESS && pt_max == UVC_SUCCESS && pt_res == UVC_SUCCESS) {
        if (pan_min < pan_max) {
            self->pan_supported = TRUE;
            self->pan_min = pan_min;
            self->pan_max = pan_max;
        }
        if (tilt_min < tilt_max) {
            self->tilt_supported = TRUE;
            self->tilt_min = tilt_min;
            self->tilt_max = tilt_max;
        }
        int32_t pan_cur = 0, tilt_cur = 0;
        if (uvc_get_pantilt_abs(self->uvc_devh, &pan_cur, &tilt_cur, UVC_GET_CUR) == UVC_SUCCESS) {
            self->pan_cur = pan_cur;
            self->tilt_cur = tilt_cur;
        }
    }

    uint16_t zoom_min = 0, zoom_max = 0, zoom_res = 0;
    uvc_error_t z_min = uvc_get_zoom_abs(self->uvc_devh, &zoom_min, UVC_GET_MIN);
    uvc_error_t z_max = uvc_get_zoom_abs(self->uvc_devh, &zoom_max, UVC_GET_MAX);
    uvc_error_t z_res = uvc_get_zoom_abs(self->uvc_devh, &zoom_res, UVC_GET_RES);

    if (z_min == UVC_SUCCESS && z_max == UVC_SUCCESS && z_res == UVC_SUCCESS &&
        zoom_min < zoom_max) {
        self->zoom_supported = TRUE;
        self->zoom_min = zoom_min;
        self->zoom_max = zoom_max;
        uint16_t zoom_cur = 0;
        if (uvc_get_zoom_abs(self->uvc_devh, &zoom_cur, UVC_GET_CUR) == UVC_SUCCESS) {
            self->zoom_cur = zoom_cur;
        }
    }

    self->ptz_supported =
        self->pan_supported || self->tilt_supported || self->zoom_supported;

    g_mutex_unlock(&self->control_mutex);

    /* Only stored (checked) fields are logged; unsupported axes read back 0. */
    GST_INFO_OBJECT(self, "PTZ probe: pan=%s[%d,%d] tilt=%s[%d,%d] zoom=%s[%d,%d]",
                    self->pan_supported ? "on" : "off", self->pan_min, self->pan_max,
                    self->tilt_supported ? "on" : "off", self->tilt_min, self->tilt_max,
                    self->zoom_supported ? "on" : "off", self->zoom_min, self->zoom_max);
}

gboolean gst_libuvc_h264_src_ptz_set_pan(GstLibuvcH264Src *self, gint value) {
    if (!self->uvc_devh || !self->pan_supported) return FALSE;

    g_mutex_lock(&self->control_mutex);
    gint pan = ptz_clamp(value, self->pan_min, self->pan_max);
    /* Re-send the current tilt: pan and tilt are one control transfer. */
    uvc_error_t res = uvc_set_pantilt_abs(self->uvc_devh, pan, self->tilt_cur);
    if (res == UVC_SUCCESS) self->pan_cur = pan;
    g_mutex_unlock(&self->control_mutex);

    if (res != UVC_SUCCESS) {
        gst_libuvc_h264_src_post_error(GST_ELEMENT(self), res, "setting pan");
        return FALSE;
    }
    GST_DEBUG_OBJECT(self, "Pan set to %d", pan);
    return TRUE;
}

gboolean gst_libuvc_h264_src_ptz_set_tilt(GstLibuvcH264Src *self, gint value) {
    if (!self->uvc_devh || !self->tilt_supported) return FALSE;

    g_mutex_lock(&self->control_mutex);
    gint tilt = ptz_clamp(value, self->tilt_min, self->tilt_max);
    uvc_error_t res = uvc_set_pantilt_abs(self->uvc_devh, self->pan_cur, tilt);
    if (res == UVC_SUCCESS) self->tilt_cur = tilt;
    g_mutex_unlock(&self->control_mutex);

    if (res != UVC_SUCCESS) {
        gst_libuvc_h264_src_post_error(GST_ELEMENT(self), res, "setting tilt");
        return FALSE;
    }
    GST_DEBUG_OBJECT(self, "Tilt set to %d", tilt);
    return TRUE;
}

gboolean gst_libuvc_h264_src_ptz_set_zoom(GstLibuvcH264Src *self, gint value) {
    if (!self->uvc_devh || !self->zoom_supported) return FALSE;

    g_mutex_lock(&self->control_mutex);
    gint zoom = ptz_clamp(value, self->zoom_min, self->zoom_max);
    uvc_error_t res = uvc_set_zoom_abs(self->uvc_devh, (uint16_t)zoom);
    if (res == UVC_SUCCESS) self->zoom_cur = zoom;
    g_mutex_unlock(&self->control_mutex);

    if (res != UVC_SUCCESS) {
        gst_libuvc_h264_src_post_error(GST_ELEMENT(self), res, "setting zoom");
        return FALSE;
    }
    GST_DEBUG_OBJECT(self, "Zoom set to %d", zoom);
    return TRUE;
}
