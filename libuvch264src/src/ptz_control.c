#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <poll.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <errno.h>
#include "gstlibuvch264src_internal.h"
#include "ptz_control.h"

static char* gst_libuvc_h264_src_process_control_command(GstLibuvcH264Src *self, const char *command);
static void ptz_snapshot(GstLibuvcH264Src *self, GstLibuvcPtzState *ptz);
static gboolean ptz_query(GstLibuvcH264Src *self, GstLibuvcPtzState *ptz);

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
    g_autofree gchar *path = NULL;
    const gchar *runtime = g_getenv("XDG_RUNTIME_DIR");

    if (configured == NULL && (runtime == NULL || !g_path_is_absolute(runtime))) {
        GST_ERROR_OBJECT(self, "XDG_RUNTIME_DIR is unset or not absolute; refusing "
                         "to bind the control socket in an unknown location");
        return FALSE;
    }

    /* Another thread can change cwd even between bind and the first lstat.
     * Keep the same absolute spelling through chmod, publication and removal. */
    if (configured && !g_path_is_absolute(configured)) {
        char cwd[sizeof(addr.sun_path)];
        if (!getcwd(cwd, sizeof(cwd))) {
            GST_WARNING_OBJECT(self, "Cannot resolve control socket %s: %s",
                               configured, g_strerror(errno));
            return FALSE;
        }
        path = g_build_filename(cwd, configured, NULL);
    } else {
        path = g_strdup(configured);
    }

    /* Build both fds on LOCALS until they are fully ready, then publish them under
     * control_mutex, so a half-built socket is never visible. */
    int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (wake < 0 || fd < 0) {
        GST_ERROR_OBJECT(self, "Failed to create control socket");
        goto fail;
    }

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

        int client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (client_fd < 0) {
            /* A queued client keeps the listener readable. Wait for Stop
             * alone before retrying instead of spinning until a slot opens. */
            if (errno == EMFILE || errno == ENFILE) {
                GST_WARNING_OBJECT(self, "Cannot accept control client: %s", g_strerror(errno));
                if (control_wait(self, wake_fd, -1) < 0)
                    break;
            }
            continue;
        }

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

/* Every request goes through the same helpers as the properties and set-ptz. They
 * take control_mutex themselves, so it must not be held here. */
static char* gst_libuvc_h264_src_process_control_command(GstLibuvcH264Src *self, const char *command) {
    GstLibuvcPtzState ptz[GST_LIBUVC_PTZ_AXES];
    const GstLibuvcPtzState *pan = &ptz[GST_LIBUVC_PTZ_PAN];
    const GstLibuvcPtzState *tilt = &ptz[GST_LIBUVC_PTZ_TILT];
    const GstLibuvcPtzState *zoom = &ptz[GST_LIBUVC_PTZ_ZOOM];
    gint values[2];

    if (sscanf(command, "PAN_TILT %d %d", &values[0], &values[1]) == 2) {
        switch (gst_libuvc_h264_src_ptz_move(self, GST_LIBUVC_PTZ_PAN,
                                             GST_LIBUVC_PTZ_TILT, values)) {
        case GST_LIBUVC_PTZ_UNSUPPORTED:
            return g_strdup("ERROR: pan/tilt not supported");
        case GST_LIBUVC_PTZ_FAILED:
            return g_strdup("ERROR: pan/tilt transfer failed");
        default:
            ptz_snapshot(self, ptz);
            return g_strdup_printf("OK pan=%d tilt=%d", pan->cur, tilt->cur);
        }
    }
    else if (sscanf(command, "ZOOM %d", &values[0]) == 1) {
        switch (gst_libuvc_h264_src_ptz_move(self, GST_LIBUVC_PTZ_ZOOM,
                                             GST_LIBUVC_PTZ_ZOOM, values)) {
        case GST_LIBUVC_PTZ_UNSUPPORTED:
            return g_strdup("ERROR: zoom not supported");
        case GST_LIBUVC_PTZ_FAILED:
            return g_strdup("ERROR: zoom transfer failed");
        default:
            ptz_snapshot(self, ptz);
            return g_strdup_printf("OK zoom=%d", zoom->cur);
        }
    }
    else if (strcmp(command, "GET_POSITION") == 0) {
        if (!ptz_query(self, ptz) || !pan->known || !zoom->known)
            return g_strdup("ERROR: camera did not report its position");
        return g_strdup_printf("OK pan=%d tilt=%d zoom=%d", pan->cur, tilt->cur, zoom->cur);
    }
    else if (strcmp(command, "GET_CAPABILITIES") == 0) {
        if (!ptz_query(self, ptz))
            return g_strdup("ERROR: camera did not report its capabilities");

        GString *caps = g_string_new("CAPABILITIES:");
        if (pan->supported) g_string_append_printf(caps, " pan=[%d,%d]", pan->min, pan->max);
        if (tilt->supported) g_string_append_printf(caps, " tilt=[%d,%d]", tilt->min, tilt->max);
        if (zoom->supported) g_string_append_printf(caps, " zoom=[%d,%d]", zoom->min, zoom->max);
        return g_string_free(caps, FALSE);
    }

    return g_strdup("ERROR: Unknown command");
}

static void ptz_snapshot(GstLibuvcH264Src *self, GstLibuvcPtzState *ptz) {
    GST_OBJECT_LOCK(self);
    for (gint a = 0; a < GST_LIBUVC_PTZ_AXES; a++)
        ptz[a] = self->ptz[a];
    GST_OBJECT_UNLOCK(self);
}

static void ptz_assign(GstLibuvcH264Src *self, uvc_device_handle_t *devh) {
    GST_OBJECT_LOCK(self);
    self->ptz_devh = devh;
    for (gint a = 0; a < GST_LIBUVC_PTZ_AXES; a++)
        self->ptz[a].ranged = self->ptz[a].known = FALSE;
    GST_OBJECT_UNLOCK(self);
}

void gst_libuvc_h264_src_ptz_withdraw(GstLibuvcH264Src *self) {
    ptz_assign(self, NULL);
}

void gst_libuvc_h264_src_ptz_set_handle(GstLibuvcH264Src *self,
                                        uvc_device_handle_t *devh) {
    /* A command looks the handle up for every transfer, so with the old one gone
     * control_mutex is free after at most the one that is running. */
    ptz_assign(self, NULL);
    g_mutex_lock(&self->control_mutex);
    ptz_assign(self, devh);
    g_mutex_unlock(&self->control_mutex);
}

static uvc_device_handle_t *ptz_handle(GstLibuvcH264Src *self) {
    GST_OBJECT_LOCK(self);
    uvc_device_handle_t *devh = self->ptz_devh;
    GST_OBJECT_UNLOCK(self);
    return devh;
}

/* One transfer for the control axis belongs to: pan and tilt are a single one. v
 * has a slot for every axis. Call with control_mutex held. */
static uvc_error_t ptz_transfer(GstLibuvcH264Src *self, gint axis,
                                enum uvc_req_code req, int32_t *v) {
    uvc_device_handle_t *devh = ptz_handle(self);
    const gboolean is_zoom = axis == GST_LIBUVC_PTZ_ZOOM;

    if (devh == NULL)
        return UVC_ERROR_NO_DEVICE;
    /* The unit these requests are addressed to. A camera without one has no such
     * controls, and libuvc before 0.0.10 crashes when asked for them. */
    const uvc_input_terminal_t *terminal = uvc_get_camera_terminal(devh);
    if (terminal == NULL)
        return UVC_ERROR_NOT_SUPPORTED;
    if (req == UVC_SET_CUR)
        return is_zoom ? uvc_set_zoom_abs(devh, (uint16_t) v[GST_LIBUVC_PTZ_ZOOM])
                       : uvc_set_pantilt_abs(devh, v[GST_LIBUVC_PTZ_PAN],
                                             v[GST_LIBUVC_PTZ_TILT]);

    /* Not the typed getters: depending on its version libuvc reports an empty answer
     * as success or as a failed transfer. The byte count tells the two apart. */
    uint8_t data[8];
    const int len = is_zoom ? 2 : 8;
    int got = uvc_get_ctrl(devh, terminal->bTerminalID,
                           is_zoom ? UVC_CT_ZOOM_ABSOLUTE_CONTROL
                                   : UVC_CT_PANTILT_ABSOLUTE_CONTROL,
                           data, len, req);
    if (got < 0)
        return got;
    /* An empty zoom answer leaves the value alone. Clamping does not use the step. */
    if (got == 0 && (is_zoom || req == UVC_GET_RES))
        return UVC_SUCCESS;
    if (got != len)
        return req == UVC_GET_CUR ? UVC_ERROR_IO : UVC_ERROR_NOT_SUPPORTED;
    if (is_zoom) {
        v[GST_LIBUVC_PTZ_ZOOM] = GST_READ_UINT16_LE(data);
    } else {
        v[GST_LIBUVC_PTZ_PAN] = (int32_t) GST_READ_UINT32_LE(data);
        v[GST_LIBUVC_PTZ_TILT] = (int32_t) GST_READ_UINT32_LE(data + 4);
    }
    return UVC_SUCCESS;
}

/* Ask the camera for whatever this handle has not answered yet about the control
 * axis belongs to. Call with control_mutex held. */
static uvc_error_t ptz_refresh(GstLibuvcH264Src *self, gint axis) {
    const gint first = axis == GST_LIBUVC_PTZ_ZOOM ? axis : GST_LIBUVC_PTZ_PAN;
    const gint last = axis == GST_LIBUVC_PTZ_ZOOM ? axis : GST_LIBUVC_PTZ_TILT;
    GstLibuvcPtzState ptz[GST_LIBUVC_PTZ_AXES];
    int32_t min[GST_LIBUVC_PTZ_AXES] = {0}, max[GST_LIBUVC_PTZ_AXES] = {0};
    int32_t step[GST_LIBUVC_PTZ_AXES], v[GST_LIBUVC_PTZ_AXES] = {0};
    uvc_error_t res = UVC_SUCCESS;

    ptz_snapshot(self, ptz);
    if (!ptz[axis].ranged) {
        res = ptz_transfer(self, axis, UVC_GET_MIN, min);
        if (res == UVC_SUCCESS) res = ptz_transfer(self, axis, UVC_GET_MAX, max);
        if (res == UVC_SUCCESS) res = ptz_transfer(self, axis, UVC_GET_RES, step);
        /* A refusal or a malformed answer means the camera has no such control.
         * Anything else is no answer: ask again with the next command instead of
         * giving the control up. */
        if (res < 0 && res != UVC_ERROR_PIPE && res != UVC_ERROR_NOT_SUPPORTED &&
            res != UVC_ERROR_OVERFLOW)
            return res;

        gboolean moves = res == UVC_SUCCESS &&
                         (min[first] < max[first] || min[last] < max[last]);
        GST_OBJECT_LOCK(self);
        for (gint a = first; a <= last; a++) {
            GstLibuvcPtzState *state = &self->ptz[a];
            /* An axis with an empty range is fixed: never driven, only sent back. */
            state->supported = moves && min[a] < max[a];
            state->min = min[a];
            state->max = max[a];
            state->ranged = TRUE;
            state->known = !moves; /* then there is no position to ask for */
            if (!moves) state->cur = 0;
        }
        GST_OBJECT_UNLOCK(self);
        ptz_snapshot(self, ptz);
    }
    if (ptz[axis].known)
        return UVC_SUCCESS;

    res = ptz_transfer(self, axis, UVC_GET_CUR, v);
    if (res != UVC_SUCCESS)
        return res;
    GST_OBJECT_LOCK(self);
    for (gint a = first; a <= last; a++) {
        self->ptz[a].cur = v[a];
        self->ptz[a].known = TRUE;
    }
    GST_OBJECT_UNLOCK(self);
    return UVC_SUCCESS;
}

/* Refresh everything and copy it. FALSE while a control has not answered, or when
 * the camera went away meanwhile. */
static gboolean ptz_query(GstLibuvcH264Src *self, GstLibuvcPtzState *ptz) {
    g_mutex_lock(&self->control_mutex);
    ptz_refresh(self, GST_LIBUVC_PTZ_PAN);
    ptz_refresh(self, GST_LIBUVC_PTZ_ZOOM);
    ptz_snapshot(self, ptz);
    gboolean here = ptz_handle(self) != NULL;
    g_mutex_unlock(&self->control_mutex);
    return here && ptz[GST_LIBUVC_PTZ_PAN].ranged && ptz[GST_LIBUVC_PTZ_ZOOM].ranged;
}

gint gst_libuvc_h264_src_ptz_position(GstLibuvcH264Src *self, GstLibuvcPtzAxis axis) {
    GstLibuvcPtzState ptz[GST_LIBUVC_PTZ_AXES];
    ptz_snapshot(self, ptz);
    return ptz[axis].cur;
}

void gst_libuvc_h264_src_ptz_probe_capabilities(GstLibuvcH264Src *self) {
    GstLibuvcPtzState ptz[GST_LIBUVC_PTZ_AXES];

    gst_libuvc_h264_src_ptz_set_handle(self, self->uvc_devh);
    ptz_query(self, ptz);

    GST_INFO_OBJECT(self, "PTZ probe: pan=%s[%d,%d] tilt=%s[%d,%d] zoom=%s[%d,%d]",
                    ptz[0].supported ? "on" : "off", ptz[0].min, ptz[0].max,
                    ptz[1].supported ? "on" : "off", ptz[1].min, ptz[1].max,
                    ptz[2].supported ? "on" : "off", ptz[2].min, ptz[2].max);
}

static GstLibuvcPtzResult ptz_move_axis(GstLibuvcH264Src *self, gint axis, gint value) {
    static const gchar *const name[] = { "pan", "tilt", "zoom" };
    GstLibuvcPtzState ptz[GST_LIBUVC_PTZ_AXES];
    const GstLibuvcPtzState *state = &ptz[axis];
    int32_t v[GST_LIBUVC_PTZ_AXES] = {0};

    g_mutex_lock(&self->control_mutex);
    if (ptz_handle(self) == NULL) {
        g_mutex_unlock(&self->control_mutex);
        GST_WARNING_OBJECT(self, "Could not set %s: %s (%d)", name[axis],
                           uvc_strerror(UVC_ERROR_NO_DEVICE), UVC_ERROR_NO_DEVICE);
        return GST_LIBUVC_PTZ_FAILED;
    }
    uvc_error_t res = ptz_refresh(self, axis);
    ptz_snapshot(self, ptz);
    /* Pan and tilt go out together, so the one that was not asked for is sent back
     * where the camera has it. Not knowing that, send neither. */
    gboolean ready = state->ranged && (state->known || axis == GST_LIBUVC_PTZ_ZOOM);
    if (ready && state->supported) {
        for (gint a = 0; a < GST_LIBUVC_PTZ_AXES; a++)
            v[a] = ptz[a].cur;
        v[axis] = CLAMP(value, state->min, state->max);
        res = ptz_transfer(self, axis, UVC_SET_CUR, v);
        if (res == UVC_SUCCESS) {
            GST_OBJECT_LOCK(self);
            self->ptz[axis].cur = v[axis];
            self->ptz[axis].known = TRUE;
            GST_OBJECT_UNLOCK(self);
        }
    }
    /* The camera answered, but its handle was taken away meanwhile: nothing was sent,
     * and the answer's success must not pass for the movement's. */
    if (!ready && res == UVC_SUCCESS)
        res = UVC_ERROR_NO_DEVICE;
    g_mutex_unlock(&self->control_mutex);

    if (state->ranged && !state->supported)
        return GST_LIBUVC_PTZ_UNSUPPORTED;
    if (res != UVC_SUCCESS) {
        /* Only a control failed. The capture has its own error reporting. */
        GST_WARNING_OBJECT(self, "Could not set %s: %s (%d)%s", name[axis],
                           uvc_strerror(res), res,
                           ready ? "" : "; its range or position is not known");
        return GST_LIBUVC_PTZ_FAILED;
    }
    GST_DEBUG_OBJECT(self, "Set %s to %d", name[axis], v[axis]);
    return GST_LIBUVC_PTZ_DONE;
}

GstLibuvcPtzResult gst_libuvc_h264_src_ptz_move(GstLibuvcH264Src *self,
                                                GstLibuvcPtzAxis first,
                                                GstLibuvcPtzAxis last,
                                                const gint *values) {
    GstLibuvcPtzResult result = GST_LIBUVC_PTZ_UNSUPPORTED;
    for (gint axis = first; axis <= (gint) last; axis++) {
        GstLibuvcPtzResult moved = ptz_move_axis(self, axis, values[axis - first]);
        result = MAX(result, moved); /* a failure outranks a success */
    }
    return result;
}

gboolean gst_libuvc_h264_src_ptz_set_pan(GstLibuvcH264Src *self, gint value) {
    return gst_libuvc_h264_src_ptz_move(self, GST_LIBUVC_PTZ_PAN, GST_LIBUVC_PTZ_PAN,
                                        &value) == GST_LIBUVC_PTZ_DONE;
}

gboolean gst_libuvc_h264_src_ptz_set_tilt(GstLibuvcH264Src *self, gint value) {
    return gst_libuvc_h264_src_ptz_move(self, GST_LIBUVC_PTZ_TILT, GST_LIBUVC_PTZ_TILT,
                                        &value) == GST_LIBUVC_PTZ_DONE;
}

gboolean gst_libuvc_h264_src_ptz_set_zoom(GstLibuvcH264Src *self, gint value) {
    return gst_libuvc_h264_src_ptz_move(self, GST_LIBUVC_PTZ_ZOOM, GST_LIBUVC_PTZ_ZOOM,
                                        &value) == GST_LIBUVC_PTZ_DONE;
}
