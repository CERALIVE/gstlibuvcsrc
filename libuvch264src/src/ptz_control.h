#ifndef GST_LIBUVC_H264_SRC_PTZ_CONTROL_H
#define GST_LIBUVC_H264_SRC_PTZ_CONTROL_H

#include <glib.h>
#include "gstlibuvch264src_internal.h"

G_BEGIN_DECLS

/* Create, bind (mode 0600) and listen on the opt-in control socket. configured is
 * the caller's snapshot of the requested path: tried once and never redirected.
 * NULL picks a free per-instance name under $XDG_RUNTIME_DIR. An occupied path is
 * never removed. Run in start() before the control thread spawns, so the
 * listening fd exists before any accept(). Returns FALSE, with no socket open, on
 * failure; the media path runs on regardless. */
gboolean gst_libuvc_h264_src_control_socket_bind(GstLibuvcH264Src *self,
                                                 const gchar *configured);

/* Remove the bound path if it is still this element's socket, then close the fds.
 * Call after joining the control thread. Safe when the socket was never bound. */
void gst_libuvc_h264_src_control_socket_unbind(GstLibuvcH264Src *self);

gpointer gst_libuvc_h264_src_control_thread(gpointer data);

/* Stop commands from starting another transfer, without waiting for one that is
 * running: a port reset is what ends a transfer the camera never answers. */
G_GNUC_INTERNAL
void gst_libuvc_h264_src_ptz_withdraw(GstLibuvcH264Src *self);

/* Let commands use devh and forget what the previous handle answered. Call with
 * NULL before closing a handle: on return no command uses it any more. Asks the
 * camera nothing; the first command on a new handle does that. */
G_GNUC_INTERNAL
void gst_libuvc_h264_src_ptz_set_handle(GstLibuvcH264Src *self,
                                        uvc_device_handle_t *devh);

/* Hand the freshly started device to the commands and ask it right away for its
 * ranges and position, so the properties can be read before the first command. */
void gst_libuvc_h264_src_ptz_probe_capabilities(GstLibuvcH264Src *self);

typedef enum {
  GST_LIBUVC_PTZ_UNSUPPORTED, /* the camera has none of the axes */
  GST_LIBUVC_PTZ_DONE,
  GST_LIBUVC_PTZ_FAILED /* no camera, or a warning names the axis and the error */
} GstLibuvcPtzResult;

/* Move the axes first..last, one transfer each, to values[0..], clamped to the
 * camera's range. Unsupported axes are skipped. Never posts a bus error. */
G_GNUC_INTERNAL
GstLibuvcPtzResult gst_libuvc_h264_src_ptz_move(GstLibuvcH264Src *self,
                                                GstLibuvcPtzAxis first,
                                                GstLibuvcPtzAxis last,
                                                const gint *values);

/* The last position the camera reported or accepted. Talks to no camera. */
G_GNUC_INTERNAL
gint gst_libuvc_h264_src_ptz_position(GstLibuvcH264Src *self,
                                      GstLibuvcPtzAxis axis);

/* Move a single axis. TRUE only when the camera accepted it. */
gboolean gst_libuvc_h264_src_ptz_set_pan(GstLibuvcH264Src *self, gint value);
gboolean gst_libuvc_h264_src_ptz_set_tilt(GstLibuvcH264Src *self, gint value);
gboolean gst_libuvc_h264_src_ptz_set_zoom(GstLibuvcH264Src *self, gint value);

G_END_DECLS

#endif /* GST_LIBUVC_H264_SRC_PTZ_CONTROL_H */
