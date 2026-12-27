#include <sys/eventfd.h>
#include <pthread.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include "gstlibuvch264src.h"
#include "gstlibuvch264src_internal.h"
#include "gstlibuvch264src_error.h"
#include "frame_pipeline.h"
#include "spspps_cache.h"
#include "ptz_control.h"
#include "quirks.h"
#include <gst/gst.h>
#include <libuvc/libuvc.h>
#include <libusb-1.0/libusb.h>

GST_DEBUG_CATEGORY(gst_libuvc_h264_src_debug);

enum {
  PROP_0,
  PROP_INDEX,
  PROP_PAN,
  PROP_TILT,
  PROP_ZOOM,
  PROP_CONTROL_SOCKET,
  PROP_CONTROL_SOCKET_PATH,
  PROP_RECONNECT,
  PROP_MAX_PAYLOAD,
  PROP_TRANSFER_BUFFERS,
  PROP_RESET_SETTLE_MAX_MS,
  PROP_RESET_REARM_FRAMES,
  PROP_AUTO_PORT_RESET,
  PROP_DEEP_PORT_RECOVERY,
  PROP_DELIVERABLE_CAPS,
  PROP_LAST
};

/* Sustained-silence disconnect detection. Every stream asks libuvc for its
 * lost-stream notice, which ends the wait at once; a loss libuvc cannot see,
 * such as a camera that stops sending, still shows only as silence. So create()
 * also infers a disconnect after this many consecutive TIMEOUT_DURATION (1 s)
 * pop timeouts with no frame. */
#define DISCONNECT_TIMEOUT_COUNT 5

/* How long pictures of the camera's last size are held back after a start at another one. On
 * the ROCK every decoder reset after a size change began within 1.17 s of the open. More would
 * eat into the 2 s in which the engine wants a picture from a camera it checks. */
#define RESIZE_HOLD_MS 1200

/* Opt-in in-element reconnect: bounded exponential backoff 1,2,4,8,16 s. */
#define RECONNECT_MAX_RETRIES 5
/* Frames a port-reset recovery must deliver before the one-shot re-arms
 * (PROP_RESET_REARM_FRAMES default). Enough to distinguish a device that
 * genuinely came back from one that emits a frame and immediately re-wedges
 * (which would otherwise reset the port forever). */
#define RESET_REARM_FRAMES_DEFAULT 30
#define RESET_REARM_FRAMES_MIN 1
#define RESET_REARM_FRAMES_MAX 100000
/* Upper BOUND on the whole reset-to-advancing-frames recovery
 * (PROP_RESET_SETTLE_MAX_MS default) - a budget, not a delay. The recovery
 * spends only as long as the device actually needs: it polls re-enumeration,
 * reopens, and requires a real frame, finishing the instant that succeeds. No
 * per-device settle constant is encoded anywhere; a device that comes back in
 * 200 ms recovers in 200 ms, and one that needs seconds still gets them. */
#define RESET_SETTLE_MAX_MS_DEFAULT 8000
#define RESET_SETTLE_MAX_MS_MAX 120000
/* Micro-backoff for the re-enumeration poll: start tight so a fast return is
 * detected almost immediately, then ease off so a long absence costs few
 * syscalls. Generic polling geometry - neither value is derived from any
 * device's measured behavior. */
#define RESET_POLL_INITIAL_MS 25
#define RESET_POLL_MAX_MS 200
#define RECONNECT_BACKOFF_INITIAL_S 1
/* The first video request has its own limit inside the worker. Stop during
 * recovery cancels handoff without waiting for the answer or late close. */
#define ANSWER_LIMIT_MS 2000
/* How long the deep rung holds a port disabled between its two writes. The
 * kernel's own inter-retry cycle only holds power off for 2 * bPwrOn2PwrGood
 * (40 ms on the measured board) and demonstrably does not clear this state, so
 * a longer hold is the only variable worth changing; a second is far past every
 * hub's power-good window and still small next to the settle budget it is
 * charged against. Not device-derived - no camera's timing is encoded here. */
#define DEEP_RECOVERY_PORT_HOLD_MS 1000

/* Opt-in USB payload override (Task 12, gated on bmaxpayload-analysis.md §5).
 * MAX_PAYLOAD_DEFAULT is the sentinel: 0 = "use the device-negotiated value",
 * so the unset default leaves negotiation byte-for-byte unchanged. A nonzero
 * request is clamped to [MAX_PAYLOAD_MIN_LEGAL, MAX_PAYLOAD_MAX]: the floor keeps
 * it legal on a USB2 high-speed bulk endpoint (512 B packet), and the ceiling
 * caps the bulk transfer pool (LIBUVC_NUM_TRANSFER_BUFS x payload ~= 100 x
 * payload) well under a constrained Rockchip CMA/DMA budget and usbfs's 16 MB
 * single-buffer limit - a few MB per buffer at most, never tens of MB. */
#define MAX_PAYLOAD_DEFAULT 0u
#define MAX_PAYLOAD_MIN_LEGAL 512u
#define MAX_PAYLOAD_MAX (4u * 1024u * 1024u)

/* Opt-in USB transfer-buffer count override (Task 11, fork A2
 * uvc_set_transfer_buffers). TRANSFER_BUFFERS_DEFAULT is the sentinel: 0 = "leave
 * libuvc's default transfer-buffer count unchanged", so the unset default never
 * touches the fork API. A nonzero request is clamped to the fork's own
 * [TRANSFER_BUFFERS_MIN, TRANSFER_BUFFERS_MAX] band in the apply helper (NOT the
 * param spec, whose range stays the full 0..255 uint8 so an in-range set never
 * trips a GObject range warning). */
#define TRANSFER_BUFFERS_DEFAULT 0u
#define TRANSFER_BUFFERS_MIN 2u
#define TRANSFER_BUFFERS_MAX 100u
#define TRANSFER_BUFFERS_SPEC_MAX 255u

/* UVC counts frame intervals in ticks of 100 ns. */
#define TICKS_PER_SECOND 10000000u

#define H264_CAPS "video/x-h264," \
                  "stream-format=(string)byte-stream," \
                  "alignment=(string)au"
#define H265_CAPS "video/x-h265," \
                  "stream-format=(string)byte-stream," \
                  "alignment=(string)au"

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE(
  "src",
  GST_PAD_SRC,
  GST_PAD_ALWAYS,
  GST_STATIC_CAPS(H264_CAPS "; " H265_CAPS)
);

G_DEFINE_TYPE_WITH_CODE(GstLibuvcH264Src, gst_libuvc_h264_src, GST_TYPE_PUSH_SRC,
  GST_DEBUG_CATEGORY_INIT(gst_libuvc_h264_src_debug, "libuvch264src", 0, "libuvch264src element"));

static gboolean gst_libuvc_h264_negotiate(GstBaseSrc * basesrc);
static gboolean gst_libuvc_h264_src_query(GstBaseSrc *basesrc, GstQuery *query);
static void gst_libuvc_h264_src_set_property(GObject *object, guint prop_id,
                                             const GValue *value, GParamSpec *pspec);
static void gst_libuvc_h264_src_get_property(GObject *object, guint prop_id,
                                             GValue *value, GParamSpec *pspec);
static gboolean gst_libuvc_h264_set_clock(GstElement *element, GstClock *clock);
static GstStateChangeReturn gst_libuvc_h264_src_change_state(GstElement *element,
                                                             GstStateChange transition);
static gboolean gst_libuvc_h264_src_start(GstBaseSrc *src);
static gboolean gst_libuvc_h264_src_stop(GstBaseSrc *src);
static gboolean gst_libuvc_h264_src_unlock(GstBaseSrc *src);
static gboolean gst_libuvc_h264_src_unlock_stop(GstBaseSrc *src);
static GstFlowReturn gst_libuvc_h264_src_create(GstPushSrc *src, GstBuffer **buf);
static void gst_libuvc_h264_src_finalize(GObject *object);
static gboolean gst_libuvc_h264_src_set_ptz(GstLibuvcH264Src *self,
                                            gint pan, gint tilt, gint zoom);
static GstCaps *gst_libuvc_h264_src_filter_deliverable_caps(GstLibuvcH264Src *self,
                                            GstCaps *advertised,
                                            guint vendor_id, guint product_id);
static void gst_libuvc_h264_src_apply_transfer_buffers(GstLibuvcH264Src *self);

/* GAsyncQueue forbids NULL payloads, so create() can never receive a NULL
 * "no more frames" marker. unlock() instead pushes this dedicated address to
 * wake a blocked create(); its value is irrelevant, only its identity matters. */
static const gchar flush_sentinel = 0;
#define FLUSH_SENTINEL ((gpointer) &flush_sentinel)

static void release_frame(gpointer item) {
  if (item != FLUSH_SENTINEL && item != LOSS_NOTICE)
    gst_buffer_unref(item);
}

static GAsyncQueue *ref_frame_queue(GstLibuvcH264Src *self) {
  GST_OBJECT_LOCK(self);
  GAsyncQueue *queue = g_async_queue_ref(self->frame_queue);
  GST_OBJECT_UNLOCK(self);
  return queue;
}

static gboolean queue_flushed(GstLibuvcH264Src *self, GAsyncQueue *queue) {
  GST_OBJECT_LOCK(self);
  gboolean flushed = queue != self->frame_queue || g_atomic_int_get(&self->flushing);
  GST_OBJECT_UNLOCK(self);
  return flushed;
}

static void gst_libuvc_h264_src_drain_queue(GstLibuvcH264Src *self) {
  g_autoptr(GAsyncQueue) queue = ref_frame_queue(self);
  gpointer item;
  while ((item = g_async_queue_try_pop(queue)) != NULL)
    release_frame(item);
}

static GstLibuvcResetPollHook gst_libuvc_reset_poll_hook = NULL;

/* Park until end on reconnect_cond instead of sleeping, so unlock() - which
 * sets flushing and broadcasts the cond - wakes every waiter at once and a
 * NULL/PAUSED transition never blocks out a full wait window. Returns FALSE
 * when a flush asked us to bail. */
static gboolean gst_libuvc_h264_src_interruptible_wait(GstLibuvcH264Src *self,
                                                       gint64 end) {
  g_mutex_lock(&self->reconnect_lock);
  while (!g_atomic_int_get(&self->flushing)) {
    if (!g_cond_wait_until(&self->reconnect_cond, &self->reconnect_lock, end)) {
      break;
    }
  }
  g_mutex_unlock(&self->reconnect_lock);
  return !g_atomic_int_get(&self->flushing);
}

/* A recovery deadline is a monotonic time; 0 means there is none. */
static gboolean deadline_passed(gint64 deadline) {
  return deadline != 0 && g_get_monotonic_time() >= deadline;
}

/* The time to stop waiting: wait_us from now, or an earlier deadline. A fixed end
 * stays right however late the wait itself begins. The clock counts microseconds since
 * boot and a wait is at most minutes, so adding or subtracting these cannot wrap. */
static gint64 end_of_wait(gint64 deadline, gint64 wait_us) {
  gint64 end = g_get_monotonic_time() + wait_us;
  return deadline != 0 ? MIN(deadline, end) : end;
}

static void gst_libuvc_h264_src_class_init(GstLibuvcH264SrcClass *klass) {
  GObjectClass *gobject_class = G_OBJECT_CLASS(klass);
  GstElementClass *element_class = GST_ELEMENT_CLASS(klass);
  GstBaseSrcClass *base_src_class = GST_BASE_SRC_CLASS(klass);
  GstPushSrcClass *push_src_class = GST_PUSH_SRC_CLASS(klass);

  base_src_class->negotiate = GST_DEBUG_FUNCPTR(gst_libuvc_h264_negotiate);
  base_src_class->query = GST_DEBUG_FUNCPTR(gst_libuvc_h264_src_query);
  gobject_class->set_property = gst_libuvc_h264_src_set_property;
  gobject_class->get_property = gst_libuvc_h264_src_get_property;

  g_object_class_install_property(gobject_class, PROP_INDEX,
    g_param_spec_string("index", "Index",
                        "Device selector: ordinal \"0\", \"vid:pid\" (hex, e.g. "
                        "\"1234:5678\"), \"serial:<sn>\", or \"bus:<bus>:<addr>\"",
                        DEFAULT_DEVICE_INDEX, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* Native PTZ properties. Param-spec bounds cover the UVC arcsecond / focal
   * domain; the real per-device range is enforced at set time, and a set on an
   * axis the device does not report is silently ignored (capability-gated). */
  g_object_class_install_property(gobject_class, PROP_PAN,
    g_param_spec_int("pan", "Pan", "Absolute pan position in UVC arcseconds",
                     -648000, 648000, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property(gobject_class, PROP_TILT,
    g_param_spec_int("tilt", "Tilt", "Absolute tilt position in UVC arcseconds",
                     -648000, 648000, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property(gobject_class, PROP_ZOOM,
    g_param_spec_int("zoom", "Zoom", "Absolute zoom as a UVC focal length",
                     0, 65535, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* Opt-in PTZ control socket (M9). Default OFF: the legacy world-accessible
   * /tmp/libuvc_control is gone, so nothing binds unless asked. */
  g_object_class_install_property(gobject_class, PROP_CONTROL_SOCKET,
    g_param_spec_boolean("control-socket", "Control socket",
                         "Enable the Unix-domain PTZ control socket",
                         FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property(gobject_class, PROP_CONTROL_SOCKET_PATH,
    g_param_spec_string("control-socket-path", "Control socket path",
                        "Explicit control socket path; empty selects a "
                        "per-instance path under $XDG_RUNTIME_DIR",
                        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* Opt-in in-element auto-reconnect (Task 18). Default OFF: a mid-stream
   * disconnect always posts a RESOURCE/READ error; only with this enabled does
   * the element first attempt a bounded-backoff teardown/reopen before erroring. */
  g_object_class_install_property(gobject_class, PROP_RECONNECT,
    g_param_spec_boolean("reconnect", "Reconnect",
                         "Attempt bounded in-element auto-reconnect when the "
                         "device disconnects mid-stream",
                         FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* Opt-in USB payload override (Task 12, gated on bmaxpayload-analysis.md).
   * Default 0 is the "leave the device-negotiated value unchanged" sentinel, so
   * the negotiation is byte-for-byte identical to before unless set. A nonzero
   * value is clamped to the conservative band and applied via probe/commit with
   * read-back; a device that refuses it falls back to the device-negotiated
   * value. Read-back reports the effective committed value. */
  g_object_class_install_property(gobject_class, PROP_MAX_PAYLOAD,
    g_param_spec_uint("max-payload", "Max payload transfer size",
                      "USB payload transfer size hint in bytes "
                      "(dwMaxPayloadTransferSize). 0 = use the device-negotiated "
                      "value (default; negotiation unchanged). A nonzero value is "
                      "clamped to [512, 4194304], applied via probe/commit with "
                      "read-back, and falls back to the device-negotiated value "
                      "if the device refuses it. Read-back reports the effective "
                      "committed value.",
                      0, MAX_PAYLOAD_MAX, MAX_PAYLOAD_DEFAULT,
                      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* Opt-in USB transfer-buffer count override (Task 11, fork A2). Default 0 is
   * the "leave libuvc's default count unchanged" sentinel. The param-spec range
   * is the full 0..255 uint8 domain; the conservative [2, 100] clamp is applied
   * at streaming-start time in the apply helper, NOT here, so a value inside the
   * spec never trips a GObject range warning (which gst-check would turn into a
   * longjmp). A read-back reports the effective committed value. */
  g_object_class_install_property(gobject_class, PROP_TRANSFER_BUFFERS,
    g_param_spec_uint("transfer-buffers", "USB transfer buffer count",
                      "Number of USB transfer buffers libuvc submits per stream. "
                      "0 = use the library default (default; unchanged). A "
                      "nonzero value is clamped to [2, 100] and applied via the "
                      "fork's uvc_set_transfer_buffers() right before streaming "
                      "starts; a read-back reports the effective value. Requires "
                      "the CeraLive libuvc fork.",
                      0, TRANSFER_BUFFERS_SPEC_MAX, TRANSFER_BUFFERS_DEFAULT,
                      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* Bounds of the wedged-device recovery (Task 14). The recovery is
   * readiness-driven, not timed: these cap how long it may keep trying and how
   * much delivered video it demands as proof, so no device's settle time is
   * baked into the element. */
  g_object_class_install_property(gobject_class, PROP_RESET_SETTLE_MAX_MS,
    g_param_spec_uint("reset-settle-max-ms", "Reset settle budget",
                      "Budget in milliseconds for the element's OWN readiness "
                      "loop after a port reset: re-enumeration polling, the "
                      "reopen retries and the wait for the first real frame. It "
                      "is a budget, not a delay - the recovery returns as soon "
                      "as frames are actually flowing, and stops starting new "
                      "attempts once it is spent. It does NOT bound the "
                      "underlying libuvc/libusb teardown: uvc_stop_streaming() "
                      "and uvc_close() are synchronous and expose no "
                      "interruption seam, and on a device that is still "
                      "re-enumerating they can occasionally push the total well "
                      "past this value (measured ~22 s against an 8 s budget). "
                      "Size it for the fast path; do not treat it as a "
                      "worst-case guarantee.",
                      0, RESET_SETTLE_MAX_MS_MAX, RESET_SETTLE_MAX_MS_DEFAULT,
                      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property(gobject_class, PROP_RESET_REARM_FRAMES,
    g_param_spec_uint("reset-rearm-frames", "Reset re-arm pictures",
                      "Pictures the device must deliver after recovery before "
                      "the one-shot port reset re-arms for a later wedge. "
                      "Buffers without slice data do not count.",
                      RESET_REARM_FRAMES_MIN, RESET_REARM_FRAMES_MAX,
                       RESET_REARM_FRAMES_DEFAULT,
                       G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* Safety opt-out for the otherwise always-on wedge recovery. Default TRUE
   * preserves the shipped behavior; FALSE falls through to the normal
   * disconnect/error path without issuing a USB port reset. */
  g_object_class_install_property(gobject_class, PROP_AUTO_PORT_RESET,
    g_param_spec_boolean("auto-port-reset", "Automatic USB port reset",
                         "Issue one USB port reset when a present device goes "
                         "silent; disable to use normal disconnect handling",
                         TRUE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* Default FALSE, and it stays FALSE until a board proves it RECOVERS - not
   * merely that it fires. On the measured board the port cycle demonstrably
   * regenerates a connect-change (PORTSC drops to Powered-off/Not-connected and
   * comes back with C_CONNECTION set, and the kernel re-runs enumeration with a
   * fresh address) yet the device still failed `error -71` on 3/3 attempts.
   * Shipping it on by default would spend seconds of a recovery budget on an
   * escalation with no evidence behind it, and would write root-only sysfs on
   * every wedge. See task-11-board-proof.md. */
  g_object_class_install_property(gobject_class, PROP_DEEP_PORT_RECOVERY,
    g_param_spec_boolean("deep-port-recovery", "Deep port recovery",
                         "After a port reset AND its reopen retries have both "
                         "failed, escalate once to a USB sysfs re-probe: "
                         "device-level `authorized` while the device object "
                         "survives, else a port-level `disable` cycle. Needs "
                         "privilege to write USB sysfs and never runs on a hub "
                         "carrying another device",
                         FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* The mode ladder negotiate() actually selects from, i.e. what this element
   * will ACCEPT - not what the device advertises. NULL until a device has been
   * negotiated. Read it to publish honest options to an operator instead of the
   * raw descriptor ladder, which for a quirked camera contains modes
   * negotiation is guaranteed to refuse. */
  g_object_class_install_property(gobject_class, PROP_DELIVERABLE_CAPS,
    g_param_spec_boxed("deliverable-caps", "Deliverable caps",
                       "Post-quirk mode ladder negotiation selects from; "
                       "NULL before a device is negotiated",
                       GST_TYPE_CAPS,
                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  /* The same filter, without a device.
   *
   * A consumer enumerating cameras already holds the advertised ladder (from
   * v4l2) and the vid:pid, and must NOT open the camera to learn which of those
   * modes are real - opening one through libuvc detaches uvcvideo and destroys
   * /dev/videoN. This applies uvc_quirks_filter_caps() to a caller-supplied
   * ladder, so the enumeration answer and the negotiation answer come from one
   * implementation. Pure caps arithmetic: no device I/O. */
  g_signal_new_class_handler("filter-deliverable-caps", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION,
    G_CALLBACK(gst_libuvc_h264_src_filter_deliverable_caps), NULL, NULL, NULL,
    GST_TYPE_CAPS, 3, GST_TYPE_CAPS, G_TYPE_UINT, G_TYPE_UINT);

  /* Action signal driving all three axes in one emission; each axis is applied
   * only when the device supports it (gated in ptz_control.c). */
  g_signal_new_class_handler("set-ptz", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION,
    G_CALLBACK(gst_libuvc_h264_src_set_ptz), NULL, NULL, NULL,
    G_TYPE_BOOLEAN, 3, G_TYPE_INT, G_TYPE_INT, G_TYPE_INT);

  gst_element_class_set_static_metadata(element_class,
    "UVC H.264 / H.265 Video Source", "Source/Video",
    "Captures H.264 or H.265 video from a UVC device", "Name");

  gst_element_class_add_pad_template(element_class,
    gst_static_pad_template_get(&src_template));

  element_class->set_clock = gst_libuvc_h264_set_clock;
  element_class->change_state = gst_libuvc_h264_src_change_state;
  base_src_class->start = gst_libuvc_h264_src_start;
  base_src_class->stop = gst_libuvc_h264_src_stop;
  base_src_class->unlock = gst_libuvc_h264_src_unlock;
  base_src_class->unlock_stop = gst_libuvc_h264_src_unlock_stop;
  push_src_class->create = gst_libuvc_h264_src_create;
  gobject_class->finalize = gst_libuvc_h264_src_finalize;
}

/* NULL holds no SPS or PPS. */
static void hold_builtin_headers(GstLibuvcH264Src *self, const uvc_quirk_header_t *header) {
  self->sps_length = header ? (gint)header->sps_length : 0;
  self->pps_length = header ? (gint)header->pps_length : 0;
  if (header) {
    memcpy(self->sps, header->sps, header->sps_length);
    memcpy(self->pps, header->pps, header->pps_length);
  }
}

/* vid:pid of the open camera. FALSE when its descriptor cannot be read. */
static gboolean gst_libuvc_h264_src_device_ids(GstLibuvcH264Src *self,
                                               guint16 *vid, guint16 *pid) {
  if (self->exact_bus_session) {
    libusb_device_handle *handle = uvc_get_libusb_handle(self->uvc_devh);
    struct libusb_device_descriptor desc;
    if (!handle ||
        libusb_get_device_descriptor(libusb_get_device(handle), &desc) != LIBUSB_SUCCESS)
      return FALSE;
    *vid = desc.idVendor;
    *pid = desc.idProduct;
    return TRUE;
  }
  uvc_device_descriptor_t *desc = NULL;
  if (uvc_get_device_descriptor(self->uvc_dev, &desc) != UVC_SUCCESS || !desc)
    return FALSE;
  *vid = desc->idVendor;
  *pid = desc->idProduct;
  uvc_free_device_descriptor(desc);
  return TRUE;
}

/* Run before starting the feeder. Compare the full selector even if it is
 * too long for disk caching. A same-key reopen keeps the latest live sets.
 * Otherwise H.264 holds the built-in header for this camera at this size and
 * rate, then a saved file replaces it. A start without either says so once. */
static void prepare_headers(GstLibuvcH264Src *self, gboolean starting) {
  const guint16 vid = self->negotiated_vid, pid = self->negotiated_pid;
  const gint num = self->negotiated_rate_num, den = self->negotiated_rate_den;
  const uvc_quirk_header_t *builtin = self->frame_format == UVC_FRAME_FORMAT_H264
      ? uvc_quirks_builtin_header(vid, pid, self->negotiated_width, self->negotiated_height,
                                  num, den)
      : NULL;

  GST_OBJECT_LOCK(self);
  if (self->have_headers && self->header_format == self->frame_format &&
      self->header_width == self->negotiated_width &&
      self->header_height == self->negotiated_height &&
      g_strcmp0(self->header_index, self->opened_index) == 0) {
    GST_OBJECT_UNLOCK(self);
    return;
  }

  g_free(self->header_index);
  self->header_index = g_strdup(self->opened_index);
  self->have_headers = FALSE;
  self->retry_save_at = 0;
  self->header_format = self->frame_format;
  self->header_width = self->negotiated_width;
  self->header_height = self->negotiated_height;
  self->vps_length = 0;
  hold_builtin_headers(self, builtin);
  GST_OBJECT_UNLOCK(self);
  if (builtin)
    GST_INFO_OBJECT(self, "Built-in H.264 header for %04x:%04x at %dx%d, %d/%d fps%s",
                    vid, pid, builtin->width, builtin->height, num, den,
                    builtin->rate_num ? "" : ", which states no frame rate");

  spspps_key_t key;
  spspps_key_snapshot(self, &key);
  load_spspps(self, &key);

  GST_OBJECT_LOCK(self);
  gboolean none = self->frame_format == UVC_FRAME_FORMAT_H264 && self->sps_length == 0;
  GST_OBJECT_UNLOCK(self);
  if (starting && none)
    GST_WARNING_OBJECT(self, "No built-in or saved H.264 header for %04x:%04x at %dx%d, "
                       "%d/%d fps: no SPS/PPS goes in front of the pictures until the camera "
                       "sends its own", vid, pid, self->negotiated_width,
                       self->negotiated_height, num, den);
}

/* Run before starting the feeder. Only the saved headers outlive the last stream. */
static void reset_stream_state(GstLibuvcH264Src *self) {
  self->had_idr = FALSE;
  self->send_sps_pps = FALSE;
  self->saved_outdated = FALSE;
  self->header_warnings = 0;
  self->hold_deadline = 0;
  self->hold_expired = FALSE;
  self->skip_leading = FALSE;
  g_atomic_int_set(&self->pictures_held, FALSE);
  GST_OBJECT_LOCK(self);
  clear_header_update(&self->pending);
  reset_clock_locked(self);
  GST_OBJECT_UNLOCK(self);
}

static void gst_libuvc_h264_src_init(GstLibuvcH264Src *self) {
  self->index = g_strdup(DEFAULT_DEVICE_INDEX);
  self->uvc_ctx = NULL;
  self->uvc_dev = NULL;
  self->uvc_devh = NULL;
  self->deliverable_caps = NULL;
  self->clock = NULL;
  self->frame_queue = g_async_queue_new_full(release_frame);
  self->streaming = FALSE;
  self->flushing = 0;
  self->consecutive_timeouts = 0;
  self->reset_recovery_used = FALSE;
  self->frames_since_reset = 0;
  self->deep_port_recovery = FALSE;
  self->deep_recovery_used = FALSE;
  g_atomic_int_set(&self->reconnect_enabled, FALSE);
  self->max_payload = MAX_PAYLOAD_DEFAULT;
  self->max_payload_effective = 0;
  self->transfer_buffers = TRANSFER_BUFFERS_DEFAULT;
  self->transfer_buffers_effective = 0;
  self->reset_settle_max_ms = RESET_SETTLE_MAX_MS_DEFAULT;
  self->reset_rearm_frames = RESET_REARM_FRAMES_DEFAULT;
  self->auto_port_reset = TRUE;
  memset(&self->recovery_target, 0, sizeof self->recovery_target);
  self->frame_offset = 0;
  GST_OBJECT_LOCK(self);
  reset_clock_locked(self);
  GST_OBJECT_UNLOCK(self);
  
  // Control socket initialization
  self->control_socket_enabled = FALSE;
  self->control_socket_path = NULL;
  self->control_bound_path = NULL;
  self->control_auto_id = -1;
  self->control_socket = -1;
  self->control_wake = -1;
  self->control_thread = NULL;
  self->control_running = FALSE;
  g_mutex_init(&self->control_mutex);
  g_mutex_init(&self->reconnect_lock);
  g_cond_init(&self->reconnect_cond);

  /* No camera is open yet. Hold what every camera gets at 1920x1080 and 30 fps, as
   * always; prepare_headers() picks by camera, size and rate before any stream starts. */
  hold_builtin_headers(self, uvc_quirks_builtin_header(0, 0, 1920, 1080, 30, 1));

  gst_base_src_set_live(GST_BASE_SRC(self), TRUE);
  gst_base_src_set_format(GST_BASE_SRC(self), GST_FORMAT_TIME);
}

static enum uvc_frame_format codec_of(const uvc_format_desc_t *format_desc) {
  if (memcmp(format_desc->fourccFormat, "H264", 4) == 0)
    return UVC_FRAME_FORMAT_H264;
  if (memcmp(format_desc->fourccFormat, "H265", 4) == 0)
    return UVC_FRAME_FORMAT_H265;
  return UVC_FRAME_FORMAT_UNKNOWN;
}

/* Whether the camera has this interval: a list names it, a range has its minimum and
 * every whole step above that. libuvc writes 1 for a listed interval that was left
 * empty, and rates below 1 fps were never negotiated here. */
static gboolean frame_offers(const uvc_frame_desc_t *frame, guint32 interval) {
  if (interval < 2 || interval > TICKS_PER_SECOND)
    return FALSE;

  if (frame->intervals) {
    const uint32_t *listed = frame->intervals;
    while (*listed != 0 && *listed != interval)
      listed++;
    return *listed != 0;
  }

  if (frame->dwMinFrameInterval == 0 || interval < frame->dwMinFrameInterval ||
      interval > frame->dwMaxFrameInterval)
    return FALSE;
  guint32 offset = interval - frame->dwMinFrameInterval;
  return offset == 0 || (frame->dwFrameIntervalStep != 0 &&
                         offset % frame->dwFrameIntervalStep == 0);
}

/* Resolve the preset only for camera arithmetic, never in the caps. */
static void canonical_rate(gint *num, gint *den) {
  if (*num == 7013 && *den == 234) {
    *num = 30000;
    *den = 1001;
  }
}

static gboolean named_rate(gint num, gint den) {
  return (den == 1 && num > 0 && num <= 1000) ||
         (den == 1001 && (num == 24000 || num == 30000 || num == 60000 || num == 120000));
}

/* Only whole and broadcast names allow rounding. Pick the nearest offered
 * interval within one tick, rejecting ties. The products below stay under
 * 2^63: intervals have 32 bits, rate terms 31 and a second 24. */
static guint32 rate_to_interval(const uvc_frame_desc_t *frame, gint num, gint den) {
  if (num <= 0 || den <= 0)
    return 0;
  canonical_rate(&num, &den);
  guint64 second = (guint64) TICKS_PER_SECOND * (guint64) den; /* in 1/num ticks */
  guint64 period = second / (guint64) num;
  if (period == 0 || period > TICKS_PER_SECOND)
    return 0;

  guint32 found = 0;
  guint64 tolerance = named_rate(num, den) ? (guint64) num : 0;
  guint64 nearest = G_MAXUINT64;
  for (guint32 interval = (guint32) period - 1; interval <= period + 1; interval++) {
    guint64 length = (guint64) interval * (guint64) num;
    guint64 error = length > second ? length - second : second - length;
    if (error > tolerance || error > nearest || !frame_offers(frame, interval))
      continue;
    found = error < nearest ? interval : 0;
    nearest = error;
  }
  return found;
}

/* The rate to publish for an interval: the whole or broadcast rate that means it, or
 * else its exact fraction. Above 1000 fps whole rates are too close to tell apart. */
static void interval_to_rate(const uvc_frame_desc_t *frame, guint32 interval,
                             gint *num, gint *den) {
  const gint names[][2] = {
    { (gint) ((TICKS_PER_SECOND + interval / 2) / interval), 1 },
    { 24000, 1001 }, { 30000, 1001 }, { 60000, 1001 }, { 120000, 1001 },
  };

  for (guint i = 0; interval >= TICKS_PER_SECOND / 1000 && i < G_N_ELEMENTS(names); i++) {
    if (rate_to_interval(frame, names[i][0], names[i][1]) == interval) {
      *num = names[i][0];
      *den = names[i][1];
      return;
    }
  }
  *num = (gint) TICKS_PER_SECOND;
  *den = (gint) interval;
}

/* The interval that libuvc's whole-rate call asks for, looked up the way libuvc does:
 * the first one that comes to fps when the fraction is cut off. 0 if there is none. */
static guint32 whole_rate_interval(uvc_device_handle_t *devh, enum uvc_frame_format format,
                                   gint width, gint height, gint fps) {
  if (fps <= 0)
    return 0;
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    if (codec_of(f) != format)
      continue;
    for (const uvc_frame_desc_t *frame = f->frame_descs; frame; frame = frame->next) {
      if (frame->wWidth != width || frame->wHeight != height)
        continue;
      if (!frame->intervals && frame_offers(frame, TICKS_PER_SECOND / (guint32) fps))
        return TICKS_PER_SECOND / (guint32) fps;
      for (const uint32_t *i = frame->intervals; i && *i; i++) {
        if (TICKS_PER_SECOND / *i == (guint32) fps)
          return *i;
      }
    }
  }
  return 0;
}

/* The frame that a request for this interval goes to. libuvc takes the first as well. */
static const uvc_frame_desc_t *find_frame(uvc_device_handle_t *devh,
                                          enum uvc_frame_format format, gint width,
                                          gint height, guint32 interval) {
  for (const uvc_format_desc_t *f = uvc_get_format_descs(devh); f; f = f->next) {
    if (codec_of(f) != format)
      continue;
    for (const uvc_frame_desc_t *frame = f->frame_descs; frame; frame = frame->next) {
      if (frame->wWidth == width && frame->wHeight == height && frame_offers(frame, interval))
        return frame;
    }
  }
  return NULL;
}

/* Ask for one interval. The whole-rate call stays in use wherever it finds that one: it
 * takes the first of several like streams, where the exact call refuses to choose. An
 * answer without an interval leaves the rate open, so the request stands. */
static uvc_error_t request_interval(uvc_device_handle_t *devh, uvc_stream_ctrl_t *ctrl,
                                    enum uvc_frame_format format, gint width, gint height,
                                    gint framerate, guint32 interval) {
  uvc_error_t res;

  if (whole_rate_interval(devh, format, width, height, framerate) == interval)
    res = uvc_get_stream_ctrl_format_size(devh, ctrl, format, width, height, framerate);
  else
    res = uvc_get_stream_ctrl_format_size_interval(devh, ctrl, format, width, height, interval);

  if (res == UVC_SUCCESS && ctrl->dwFrameInterval == 0)
    ctrl->dwFrameInterval = interval;
  return res;
}

typedef enum {
    PROBE_POLICY_SINGLE,
    PROBE_POLICY_DOUBLE,
    PROBE_POLICY_RETRY,
} GstLibuvcProbePolicy;

static int gst_libuvc_h264_src_probe_stream_ctrl(GstLibuvcH264Src *self,
        uvc_stream_ctrl_t *ctrl, enum uvc_frame_format format,
        gint width, gint height, gint framerate, guint32 interval,
        GstLibuvcProbePolicy policy, gint64 deadline) {
    int res;

    /* Discard any previous payload hint before negotiating this mode. Both
     * libuvc helpers clear all but the interface number before each optional
     * GET_MAX, so a retry never reuses the previous reply. Both accept a
     * larger payload than GET_MAX. */
    *ctrl = (uvc_stream_ctrl_t) {0};

    if (policy == PROBE_POLICY_DOUBLE) {
        request_interval(self->uvc_devh, ctrl, format, width, height, framerate, interval);
    }

    res = request_interval(self->uvc_devh, ctrl, format, width, height, framerate, interval);
    if (policy == PROBE_POLICY_RETRY && res == UVC_ERROR_INVALID_MODE &&
        !deadline_passed(deadline)) {
        GST_INFO_OBJECT(self,
            "Retrying stream-control probe after %s (%d) for %dx%d@%d",
            uvc_strerror(res), res, width, height, framerate);
        /* Writing that line can have taken the rest of the time. */
        if (!deadline_passed(deadline))
            res = request_interval(self->uvc_devh, ctrl, format, width, height,
                                   framerate, interval);
    }

    return res;
}

/* Negotiate the same mode CLEAN (NO payload override), so ctrl holds the
 * device-negotiated dwMaxPayloadTransferSize. This is the graceful fallback
 * target whenever an override is refused or wedges stream start
 * (bmaxpayload-analysis.md §5.4): the stream comes up on the device value rather
 * than failing. Returns libuvc's error if the clean re-negotiation itself fails (a
 * genuine device error, not a payload mismatch), or UVC_ERROR_TIMEOUT if the
 * deadline (0 = none) leaves no time for it; ctrl is then not a mode the device
 * agreed to, and the caller must not start on it. */
static uvc_error_t gst_libuvc_h264_src_negotiate_clean_payload(GstLibuvcH264Src *self,
        uvc_stream_ctrl_t *ctrl, enum uvc_frame_format format,
        gint width, gint height, gint fps, guint32 interval, gint64 deadline) {
  if (deadline_passed(deadline))
    return UVC_ERROR_TIMEOUT;
  int res = gst_libuvc_h264_src_probe_stream_ctrl(self, ctrl, format, width, height, fps,
                                                  interval, PROBE_POLICY_RETRY, deadline);
  if (res < 0) {
    GST_WARNING_OBJECT(self, "max-payload fallback: clean re-negotiation failed: %s",
                       uvc_strerror(res));
    return res;
  }
  return UVC_SUCCESS;
}

/* Apply the opt-in max-payload override to the just-negotiated stream control
 * (bmaxpayload-analysis.md §5). Called right after uvc_get_stream_ctrl_format_size
 * in both negotiate() and the reconnect re-arm. Unset (0) is the sentinel: it
 * leaves the device-negotiated value byte-for-byte unchanged (ZERO extra device
 * writes). A nonzero request is clamped to the conservative band, written into
 * the control block, and RE-PROBED so the device write-back (GET_CUR) is observed
 * - never trusting the read-back-free SET_CUR inside uvc_stream_start (the
 * silent-divergence trap). On any re-probe failure or read-back mismatch it
 * reverts to the device-negotiated value (graceful fallback); a refused hint alone
 * never fails the stream. One that comes back with another frame interval counts as
 * refused: it must not cost the rate either. Returns the fallback's error when that
 * fails as well, or UVC_ERROR_TIMEOUT when the deadline (0 = none) leaves no time to
 * probe. hinted tells whether ctrl carries an accepted override. */
static uvc_error_t gst_libuvc_h264_src_apply_max_payload(GstLibuvcH264Src *self,
        uvc_stream_ctrl_t *ctrl, enum uvc_frame_format format,
        gint width, gint height, gint fps, guint32 interval, gint64 deadline,
        gboolean *hinted) {
  GST_OBJECT_LOCK(self);
  guint requested = self->max_payload;
  GST_OBJECT_UNLOCK(self);

  *hinted = FALSE;
  if (requested == 0)
    return UVC_SUCCESS;

  guint clamped = requested;
  if (clamped < MAX_PAYLOAD_MIN_LEGAL)
    clamped = MAX_PAYLOAD_MIN_LEGAL;
  if (clamped > MAX_PAYLOAD_MAX)
    clamped = MAX_PAYLOAD_MAX;
  if (clamped != requested)
    GST_WARNING_OBJECT(self, "max-payload %u out of range [%u, %u]; clamped to %u",
                       requested, MAX_PAYLOAD_MIN_LEGAL, MAX_PAYLOAD_MAX, clamped);
  /* The lock and the warning can have taken the rest of the time. */
  if (deadline_passed(deadline))
    return UVC_ERROR_TIMEOUT;

  guint32 device_default = ctrl->dwMaxPayloadTransferSize;
  guint32 agreed = ctrl->dwFrameInterval;

  ctrl->dwMaxPayloadTransferSize = clamped;
  uvc_error_t res = uvc_probe_stream_ctrl(self->uvc_devh, ctrl);
  guint32 committed = ctrl->dwMaxPayloadTransferSize;
  if (ctrl->dwFrameInterval == 0)
    ctrl->dwFrameInterval = agreed;

  if (res < 0 || committed != clamped || ctrl->dwFrameInterval != agreed) {
    GST_WARNING_OBJECT(self,
        "max-payload %u not honored by device (re-probe %s, device committed %u); "
        "falling back to device-negotiated payload %u",
        clamped, res < 0 ? uvc_strerror(res) : "read-back mismatch",
        committed, device_default);
    return gst_libuvc_h264_src_negotiate_clean_payload(self, ctrl, format, width, height,
                                                       fps, interval, deadline);
  }

  GST_INFO_OBJECT(self,
      "max-payload applied: requested %u, device committed %u (was %u)",
      clamped, committed, device_default);
  *hinted = TRUE;
  return UVC_SUCCESS;
}

/* Make ctrl what the next start uses. */
static void gst_libuvc_h264_src_commit_ctrl(GstLibuvcH264Src *self,
                                            const uvc_stream_ctrl_t *ctrl,
                                            gboolean hinted) {
  self->uvc_ctrl = *ctrl;
  self->max_payload_hinted = hinted;
  self->ctrl_accepted = TRUE;
}

/* Only a started stream puts a payload into effect, so only here is it recorded
 * for read-back. */
static void gst_libuvc_h264_src_record_payload(GstLibuvcH264Src *self) {
  GST_OBJECT_LOCK(self);
  self->max_payload_effective = self->uvc_ctrl.dwMaxPayloadTransferSize;
  GST_OBJECT_UNLOCK(self);
}

/* Close the open handle. What was applied to it goes with it, so both hints read
 * back as requested until something is applied to the next one. */
static void gst_libuvc_h264_src_close_handle(GstLibuvcH264Src *self) {
  uvc_close(self->uvc_devh);
  self->uvc_devh = NULL;
  self->ctrl_accepted = FALSE;
  GST_OBJECT_LOCK(self);
  self->max_payload_effective = 0;
  self->transfer_buffers_effective = 0;
  GST_OBJECT_UNLOCK(self);
}

/* Apply the opt-in transfer-buffers override to the open device handle, called
 * right before uvc_start_streaming() in both the initial start and the reconnect
 * re-arm (the fork rejects the setter mid-stream, so it must precede start).
 * Unset (0) is the sentinel: it never calls the fork API, leaving libuvc's
 * default transfer-buffer count byte-for-byte unchanged (ZERO extra device
 * writes). A nonzero request is clamped to [TRANSFER_BUFFERS_MIN,
 * TRANSFER_BUFFERS_MAX] and pushed via uvc_set_transfer_buffers(); the committed
 * (clamped) value is recorded for read-back. A device that refuses it keeps
 * libuvc's default (graceful; the stream never fails because of the hint). */
static void gst_libuvc_h264_src_apply_transfer_buffers(GstLibuvcH264Src *self) {
  GST_OBJECT_LOCK(self);
  guint requested = self->transfer_buffers;
  GST_OBJECT_UNLOCK(self);

  if (requested == 0)
    return;

  guint clamped = requested;
  if (clamped < TRANSFER_BUFFERS_MIN)
    clamped = TRANSFER_BUFFERS_MIN;
  if (clamped > TRANSFER_BUFFERS_MAX)
    clamped = TRANSFER_BUFFERS_MAX;
  if (clamped != requested)
    GST_WARNING_OBJECT(self, "transfer-buffers %u out of range [%u, %u]; "
                       "clamped to %u", requested, TRANSFER_BUFFERS_MIN,
                       TRANSFER_BUFFERS_MAX, clamped);

  uvc_error_t res = uvc_set_transfer_buffers(self->uvc_devh, (uint8_t) clamped);
  if (res < 0) {
    GST_WARNING_OBJECT(self,
        "transfer-buffers %u not applied by libuvc (%s); using the library "
        "default count", clamped, uvc_strerror(res));
    return;
  }

  GST_INFO_OBJECT(self, "transfer-buffers applied: requested %u, applied %u",
                  requested, clamped);
  GST_OBJECT_LOCK(self);
  self->transfer_buffers_effective = clamped;
  GST_OBJECT_UNLOCK(self);
}

/* Log a full inventory of every format/frame descriptor the device advertises.
 * Called from negotiate() right before the no-H264/H265 bus error so field
 * triage (GST_DEBUG=libuvch264src:3) can see WHAT the camera actually offered -
 * fourcc/guid plus each frame's resolution and interval range - when it exposes
 * no codec the element can stream. */
static void gst_libuvc_h264_src_log_format_inventory(GstLibuvcH264Src *self) {
    for (const uvc_format_desc_t *format_desc = uvc_get_format_descs(self->uvc_devh);
         format_desc; format_desc = format_desc->next)
    {
        const guint8 *g = format_desc->guidFormat;
        GST_WARNING_OBJECT(self,
            "  format fourcc '%.4s' guid "
            "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            format_desc->fourccFormat,
            g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7],
            g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);

        for (const uvc_frame_desc_t *frame_desc = format_desc->frame_descs;
             frame_desc; frame_desc = frame_desc->next)
        {
            GST_WARNING_OBJECT(self,
                "    %ux%u frame interval [%u..%u] (100ns units)",
                frame_desc->wWidth, frame_desc->wHeight,
                frame_desc->dwMinFrameInterval, frame_desc->dwMaxFrameInterval);
        }
    }
}

static void append_rate(GValue *rates, gint num, gint den) {
  GValue rate = G_VALUE_INIT;
  g_value_init(&rate, GST_TYPE_FRACTION);
  gst_value_set_fraction(&rate, num, den);
  gst_value_list_append_and_take_value(rates, &rate);
}

/* One mode of the camera as caps, with the rates of these intervals, or of all that its
 * range has without a list. NULL if none of them can be asked for. */
static GstCaps *gst_libuvc_h264_src_mode_caps(enum uvc_frame_format format,
        const uvc_frame_desc_t *frame,
        const uint32_t *intervals) {
  const uint32_t shortest[] = { frame->dwMinFrameInterval, 0 };
  guint32 longest = MIN(frame->dwMaxFrameInterval, TICKS_PER_SECOND);
  GValue rates = G_VALUE_INIT;
  gint num, den;

  /* A range with no second step offers only its minimum. Its two
   * endpoints can even have the same rate name, which is not a range. */
  if (intervals == NULL && frame->dwFrameIntervalStep != 0 && longest > shortest[0] &&
      frame->dwFrameIntervalStep <= longest - shortest[0] &&
      frame_offers(frame, shortest[0])) {
    gint low_num, low_den;
    interval_to_rate(frame, longest, &low_num, &low_den);
    interval_to_rate(frame, shortest[0], &num, &den);
    g_value_init(&rates, GST_TYPE_FRACTION_RANGE);
    gst_value_set_fraction_range_full(&rates, low_num, low_den, num, den);
  } else {
    g_value_init(&rates, GST_TYPE_LIST);
    for (const uint32_t *i = intervals ? intervals : shortest; *i; i++) {
      if (frame_offers(frame, *i)) {
        interval_to_rate(frame, *i, &num, &den);
        append_rate(&rates, num, den);
      }
    }
    if (gst_value_list_get_size(&rates) == 0) {
      g_value_unset(&rates);
      return NULL;
    }
  }

  GstCaps *caps = gst_caps_from_string(format == UVC_FRAME_FORMAT_H264 ? H264_CAPS : H265_CAPS);
  gst_caps_set_simple(caps, "width", G_TYPE_INT, frame->wWidth,
                      "height", G_TYPE_INT, frame->wHeight, NULL);
  gst_caps_set_value(caps, "framerate", &rates);
  g_value_unset(&rates);
  return caps;
}

/* The longest interval with a rate inside a range of them. Only a camera whose own
 * intervals are a range with a step gets here. 0 if none of its steps is inside. */
static guint32 lowest_rate_interval(const uvc_frame_desc_t *frame, const GValue *range) {
  const GValue *low = gst_value_get_fraction_range_min(range);
  guint32 step = frame->dwFrameIntervalStep;
  gint n = gst_value_get_fraction_numerator(low);
  gint d = gst_value_get_fraction_denominator(low);
  if (!step || n < 0 || d <= 0 || !frame_offers(frame, frame->dwMinFrameInterval))
    return 0;
  guint64 period = n ? (guint64) TICKS_PER_SECOND * (guint64) d / (guint64) n
                     : TICKS_PER_SECOND;
  guint64 longest = MIN(period + 1, MIN(frame->dwMaxFrameInterval, TICKS_PER_SECOND));

  /* A named rate moves the published period by at most one tick. Start
   * one tick above the floor; by the third grid point even rounding up
   * cannot put the rate below the minimum. Shorter steps only raise it. */
  for (gint tries = 0; tries < 3 && longest >= frame->dwMinFrameInterval; tries++) {
    guint32 interval = (guint32) (longest - (longest - frame->dwMinFrameInterval) % step);
    GValue rate = G_VALUE_INIT;
    gint num, den;
    interval_to_rate(frame, interval, &num, &den);
    g_value_init(&rate, GST_TYPE_FRACTION);
    gst_value_set_fraction(&rate, num, den);
    if (gst_value_intersect(NULL, &rate, range))
      return interval;
    longest = interval - 1;
  }
  return 0;
}

static gboolean is_2997(const GValue *rate) {
  return gst_value_get_fraction_numerator(rate) == 30000 &&
         gst_value_get_fraction_denominator(rate) == 1001;
}

/* cerastream spells 29.97 as 7013/234, a hair above 30000/1001. That means the same
 * interval, so a camera with it takes either and downstream gets the one it asked for. */
static void accept_both_2997(GstCaps *offer) {
  GstStructure *s = gst_caps_get_structure(offer, 0);
  const GValue *rates = gst_structure_get_value(s, "framerate");
  GValue both = G_VALUE_INIT;

  g_value_init(&both, G_VALUE_TYPE(rates));
  g_value_copy(rates, &both);
  if (GST_VALUE_HOLDS_LIST(rates)) {
    for (guint i = 0; i < gst_value_list_get_size(rates); i++) {
      if (is_2997(gst_value_list_get_value(rates, i)))
        append_rate(&both, 7013, 234);
    }
  } else if (is_2997(gst_value_get_fraction_range_max(rates))) {
    const GValue *low = gst_value_get_fraction_range_min(rates);
    gst_value_set_fraction_range_full(&both, gst_value_get_fraction_numerator(low),
                                      gst_value_get_fraction_denominator(low), 7013, 234);
  }
  gst_structure_take_value(s, "framerate", &both);
}

/* Settle on one of the rates that the quirk row and downstream leave of a mode: the
 * highest, or the lowest where the choice is still a continuous range, as such cameras
 * have always had here. Returns caps with that rate, or NULL if none can be asked for. */
static GstCaps *gst_libuvc_h264_src_choose_rate(GstLibuvcH264Src *self,
        enum uvc_frame_format format, const uvc_frame_desc_t *frame,
        const GstCaps *deliverable, GstCaps *downstream, guint32 *interval,
        gboolean choosing_request) {
  if (gst_caps_is_empty(deliverable))
    return NULL;

  GstCaps *best = NULL;
  GstCaps *offer = gst_caps_copy(deliverable);
  accept_both_2997(offer);
  GstCaps *allowed = gst_caps_intersect(downstream, offer);
  gst_caps_unref(offer);

  for (guint i = 0; i < gst_caps_get_size(allowed); i++) {
    const GValue *rates = gst_structure_get_value(gst_caps_get_structure(allowed, i), "framerate");
    gboolean list = GST_VALUE_HOLDS_LIST(rates);

    for (guint k = 0; k < (list ? gst_value_list_get_size(rates) : 1); k++) {
      const GValue *rate = list ? gst_value_list_get_value(rates, k) : rates;
      guint32 candidate;
      gint num = 0, den = 1;
      if (GST_VALUE_HOLDS_FRACTION_RANGE(rate)) {
        candidate = lowest_rate_interval(frame, rate);
        if (candidate != 0)
          interval_to_rate(frame, candidate, &num, &den);
      } else {
        num = gst_value_get_fraction_numerator(rate);
        den = gst_value_get_fraction_denominator(rate);
        candidate = rate_to_interval(frame, num, den);
      }
      /* For a range the whole-rate call divides down, not to nearest.
       * At 60 fps this asks for 166666 even when 166667 is closer. */
      if (choosing_request && !frame->intervals && candidate && den == 1 && named_rate(num, den)) {
        guint32 whole = TICKS_PER_SECOND / (guint32) num;
        if (frame_offers(frame, whole) &&
            whole_rate_interval(self->uvc_devh, format, frame->wWidth, frame->wHeight, num) == whole)
          candidate = whole;
      }
      if (candidate == 0 || (best != NULL && candidate >= *interval))
        continue;
      *interval = candidate;
      gst_caps_take(&best, gst_caps_copy_nth(allowed, i));
      gst_caps_set_simple(best, "framerate", GST_TYPE_FRACTION, num, den, NULL);
    }
  }
  gst_caps_unref(allowed);
  return best;
}

/* What this element could output and downstream takes. */
static GstCaps *gst_libuvc_h264_src_downstream_caps(GstLibuvcH264Src *self) {
    GstPad *pad = GST_BASE_SRC_PAD(self);
    GstCaps *thiscaps = gst_pad_query_caps(pad, NULL);
    GST_INFO_OBJECT(self, "caps of src: %" GST_PTR_FORMAT, thiscaps);

    GstCaps *peercaps = gst_pad_peer_query_caps(pad, NULL);
    GST_INFO_OBJECT(self, "caps of peer: %" GST_PTR_FORMAT, peercaps);

    GstCaps *caps = NULL;
    if (peercaps) {
        caps = gst_caps_intersect(peercaps, thiscaps);
        gst_caps_unref(thiscaps);
        gst_caps_unref(peercaps);
    } else {
        caps = thiscaps;
    }

    GST_INFO_OBJECT(self, "caps intersection: %" GST_PTR_FORMAT, caps);
    return caps;
}

/* vid:pid quirk seam (A14). A device with no row gets zeroed limits, which impose
 * nothing. */
static gboolean gst_libuvc_h264_src_quirk_limits(GstLibuvcH264Src *self,
                                             uvc_quirk_limits_t *limits) {
    *limits = (uvc_quirk_limits_t) {0};
    guint16 vid, pid;
    if (!gst_libuvc_h264_src_device_ids(self, &vid, &pid))
        return FALSE;
    uvc_quirks_limits(vid, pid, limits);
    return TRUE;
}

/* The camera runs at the interval it answered with, whatever it was asked for. If that
 * is another one, *interval and *caps become it, as long as the camera lists it and its
 * quirk row and downstream allow it. FALSE if not: ctrl must not be started then. */
static gboolean gst_libuvc_h264_src_accept_answer(GstLibuvcH264Src *self,
        const uvc_stream_ctrl_t *ctrl, enum uvc_frame_format format,
        gint width, gint height, guint32 *interval, GstCaps **caps) {
  const uint32_t answer[] = { ctrl->dwFrameInterval, 0 };
  guint32 asked = *interval;

  if (answer[0] == asked)
    return TRUE;

  const uvc_frame_desc_t *frame = find_frame(self->uvc_devh, format, width, height, asked);
  /* A listed neighbor is a separate rate. A range camera may round the
   * whole call the other way. Keep the request for reopen and the actual
   * ticks in ctrl for start, provided both describe the rate in the caps. */
  if (frame && (!frame->intervals || !frame_offers(frame, answer[0])) &&
      MAX(answer[0], asked) - MIN(answer[0], asked) == 1 &&
      answer[0] >= 2 && answer[0] <= TICKS_PER_SECOND) {
    g_autoptr(GstCaps) active = *caps ? gst_caps_ref(*caps) :
        gst_pad_get_current_caps(GST_BASE_SRC_PAD(self));
    gint num = 0, den = 1;
    if (active)
      gst_structure_get_fraction(gst_caps_get_structure(active, 0), "framerate", &num, &den);
    canonical_rate(&num, &den);
    if (named_rate(num, den)) {
      guint64 length = (guint64) answer[0] * (guint64) num;
      guint64 second = (guint64) TICKS_PER_SECOND * (guint64) den;
      if (MAX(length, second) - MIN(length, second) <= (guint64) num)
        return TRUE;
    }
  }
  if (!frame)
    return FALSE;
  GstCaps *mode = gst_libuvc_h264_src_mode_caps(format, frame, answer);
  GstCaps *chosen = NULL;
  if (mode != NULL) {
    uvc_quirk_limits_t limits;
    gst_libuvc_h264_src_quirk_limits(self, &limits);
    GstCaps *deliverable = uvc_quirks_filter_caps(&limits, mode);
    GstCaps *downstream = gst_libuvc_h264_src_downstream_caps(self);
    chosen = gst_libuvc_h264_src_choose_rate(self, format, frame, deliverable, downstream,
                                             interval, FALSE);
    gst_caps_unref(downstream);
    gst_caps_unref(deliverable);
    gst_caps_unref(mode);
  }
  if (chosen == NULL || *interval != answer[0]) {
    gst_clear_caps(&chosen);
    GST_WARNING_OBJECT(self, "Asked for a frame interval of %u, the camera answered %u "
        "(100 ns units), which it does not list or which is not allowed here",
        asked, answer[0]);
    return FALSE;
  }

  GST_INFO_OBJECT(self, "Asked for a frame interval of %u, the camera runs at %u "
      "(100 ns units)", asked, answer[0]);
  gst_caps_take(caps, chosen);
  return TRUE;
}

/* A sticky caps event can be stored even when the peer refuses it. */
static gboolean peer_accepts(GstLibuvcH264Src *self, GstCaps *caps) {
  GstPad *pad = GST_BASE_SRC_PAD(self);
  if (!gst_pad_is_linked(pad) || (caps && gst_pad_peer_query_accept_caps(pad, caps)))
    return TRUE;
  GST_WARNING_OBJECT(self, "Peer refused caps: %" GST_PTR_FORMAT, caps);
  return FALSE;
}

/* Other threads change a pad's flags under its lock, for example when they shut it down. */
static gboolean pad_has_flag(GstPad *pad, guint flag) {
  GST_OBJECT_LOCK(pad);
  gboolean set = GST_OBJECT_FLAG_IS_SET(pad, flag);
  GST_OBJECT_UNLOCK(pad);
  return set;
}

/* Whether the peer still lacks the pad's caps event. Pushing one succeeds even if the
 * peer's event function refuses it. It then stays pending here, as do events that only go
 * out after the caps, so look at the peer: its pad keeps just the events that it took.
 * With a pad offset those are copies, which have the number of the original.
 * A peer that is flushing has not refused anything. */
static gboolean caps_outstanding(GstPad *pad) {
  g_autoptr(GstPad) peer = gst_pad_get_peer(pad);
  if (peer == NULL || pad_has_flag(peer, GST_PAD_FLAG_FLUSHING) ||
      !pad_has_flag(pad, GST_PAD_FLAG_PENDING_EVENTS))
    return FALSE;
  g_autoptr(GstEvent) sent = gst_pad_get_sticky_event(pad, GST_EVENT_CAPS, 0);
  g_autoptr(GstEvent) taken = gst_pad_get_sticky_event(peer, GST_EVENT_CAPS, 0);
  if (!sent || !taken)
    return sent != taken;
  return gst_event_get_seqnum(sent) != gst_event_get_seqnum(taken);
}

/* Send caps, or make sure that downstream has them if the pad does already: the base class
 * does not send those again. If they are refused, the pad goes back to the caps it had. A
 * reopen relies on them, and downstream gets them again before it can start. */
static gboolean send_caps(GstLibuvcH264Src *self, GstCaps *caps) {
  GstPad *pad = GST_BASE_SRC_PAD(self);
  g_autoptr(GstCaps) previous = gst_pad_get_current_caps(pad);
  gboolean sent = TRUE;

  if (!previous || !gst_caps_is_equal(previous, caps))
    sent = gst_base_src_set_caps(GST_BASE_SRC(self), caps);
  else if (caps_outstanding(pad))
    sent = gst_pad_push_event(pad, gst_event_new_caps(caps));
  if (sent && !caps_outstanding(pad))
    return TRUE;

  GST_WARNING_OBJECT(self, "Caps refused: %" GST_PTR_FORMAT, caps);
  if (previous) {
    g_autoptr(GstEvent) event = gst_event_new_caps(previous);
    gst_pad_store_sticky_event(pad, event);
  }
  return FALSE;
}

/* Send caps and put their rate in force for durations and the latency. That comes first,
 * because downstream may ask for the latency while it handles them. */
static gboolean gst_libuvc_h264_src_publish_caps(GstLibuvcH264Src *self, GstCaps *caps) {
  gint num = 0, den = 1;
  if (!gst_structure_get_fraction(gst_caps_get_structure(caps, 0), "framerate", &num, &den)
      || num <= 0 || den <= 0 || !peer_accepts(self, caps))
    return FALSE;

  GST_OBJECT_LOCK(self);
  gint64 previous_interval = self->frame_interval;
  self->frame_interval = (gint64) gst_util_uint64_scale_int(GST_SECOND, den, num);
  GST_OBJECT_UNLOCK(self);

  if (send_caps(self, caps))
    return TRUE;

  GST_OBJECT_LOCK(self);
  self->frame_interval = previous_interval;
  GST_OBJECT_UNLOCK(self);
  return FALSE;
}

/* `caps` are the published caps of that interval, which have a fixed rate. */
static void gst_libuvc_h264_src_set_rate(GstLibuvcH264Src *self, guint32 interval,
                                         GstCaps *caps) {
  self->negotiated_interval = interval;
  self->negotiated_framerate = (gint) (TICKS_PER_SECOND / interval);
  gst_structure_get_fraction(gst_caps_get_structure(caps, 0), "framerate",
                             &self->negotiated_rate_num, &self->negotiated_rate_den);
}

/* Check the answer of a camera that was asked again for the mode in force. A new rate
 * goes downstream before the camera starts, so ahead of every picture that has it. */
static gboolean gst_libuvc_h264_src_follow_answer(GstLibuvcH264Src *self,
                                                  const uvc_stream_ctrl_t *ctrl) {
  guint32 interval = self->negotiated_interval;
  GstCaps *caps = NULL;

  if (!gst_libuvc_h264_src_accept_answer(self, ctrl, self->frame_format,
          self->negotiated_width, self->negotiated_height, &interval, &caps))
    return FALSE;
  if (caps == NULL) {
    g_autoptr(GstCaps) current = gst_pad_get_current_caps(GST_BASE_SRC_PAD(self));
    /* The same ordinal can now be a different camera. Avoid a descriptor
     * read on recovery when every known camera permits these caps. */
    if (current && uvc_quirks_may_exclude(current)) {
      uvc_quirk_limits_t limits;
      if (!gst_libuvc_h264_src_quirk_limits(self, &limits))
        return FALSE;
      g_autoptr(GstCaps) allowed = uvc_quirks_filter_caps(&limits, current);
      if (gst_caps_is_empty(allowed))
        return FALSE;
    }
    return peer_accepts(self, current) && (!current || send_caps(self, current));
  }

  gboolean accepted = gst_libuvc_h264_src_publish_caps(self, caps);
  if (accepted) {
    gst_libuvc_h264_src_set_rate(self, interval, caps);
    gst_element_post_message(GST_ELEMENT(self), gst_message_new_latency(GST_OBJECT(self)));
  }
  gst_caps_unref(caps);
  return accepted;
}

static void gst_libuvc_h264_src_publish_ladder(GstLibuvcH264Src *self,
                                               GstCaps *ladder) {
    GST_OBJECT_LOCK(self);
    gst_caps_replace(&self->deliverable_caps, ladder);
    GST_OBJECT_UNLOCK(self);
    gst_caps_unref(ladder);
}

/* Downstream asked again while the camera runs. Its mode, payload and buffer
 * count only change when it is started, so it is not asked anything here and
 * edited requests wait for that start. All that matters is whether downstream
 * still takes what the camera delivers. */
static gboolean gst_libuvc_h264_src_renegotiate_running(GstLibuvcH264Src *self) {
    GstPad *pad = GST_BASE_SRC_PAD(self);
    GstCaps *active = gst_pad_get_current_caps(pad);
    GstCaps *peer = gst_pad_peer_query_caps(pad, NULL);
    gboolean accepted = gst_caps_can_intersect(active, peer);

    if (!accepted)
        GST_WARNING_OBJECT(self, "Downstream no longer takes %" GST_PTR_FORMAT
            ", and a running camera cannot change mode", active);
    gst_caps_unref(active);
    gst_caps_unref(peer);
    return accepted;
}

static gboolean gst_libuvc_h264_negotiate(GstBaseSrc * basesrc) {
    GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(basesrc);

    if (self->streaming)
        return gst_libuvc_h264_src_renegotiate_running(self);

    // Recovery gave up and closed the camera. Only a new start opens it again.
    if (self->uvc_devh == NULL) {
        gst_libuvc_h264_src_post_error(GST_ELEMENT(self), UVC_ERROR_NO_DEVICE,
            "negotiating caps");
        return FALSE;
    }

    GstCaps *caps = gst_libuvc_h264_src_downstream_caps(self);

    gint width = -1, height = -1, rate_num = 0, rate_den = 1;
    guint64 best_area = 1; /* 65535x65535 does not fit an int. A mode without area never wins. */
    guint32 interval = 0;
    enum uvc_frame_format frame_format = UVC_FRAME_FORMAT_UNKNOWN;
    GstCaps *best_caps = NULL;
    gboolean result = FALSE;
    gboolean found_codec_format = FALSE;

    /* Every mode that survives the quirk filter, accumulated as it is selected
     * from and published on "deliverable-caps". This is the list an enumerating
     * consumer needs and could not see before. */
    GstCaps *ladder = gst_caps_new_empty();

    // Resolved BEFORE the selection loop because a quirk can rule
    // advertised-but-undeliverable modes OUT of the selection, not just change how the
    // winning mode is probed.
    // The ids also pick the built-in header once the mode is chosen. Unreadable ones
    // leave no limits and only the header every camera shares.
    guint16 vid = 0, pid = 0;
    uvc_quirk_limits_t quirk_limits = {0};
    if (gst_libuvc_h264_src_device_ids(self, &vid, &pid))
        uvc_quirks_limits(vid, pid, &quirk_limits);

    // Enumerate supported H264 / H265 resolutions and framerates
    // And select the highest compatible resolution, at the highest supported framerate
    for (const uvc_format_desc_t *format_desc = uvc_get_format_descs(self->uvc_devh);
         format_desc; format_desc = format_desc->next)
    {
        enum uvc_frame_format codec = codec_of(format_desc);

        if (codec == UVC_FRAME_FORMAT_UNKNOWN) continue;
        found_codec_format = TRUE;

        for (const uvc_frame_desc_t *frame_desc = format_desc->frame_descs;
             frame_desc; frame_desc = frame_desc->next)
        {
            guint64 area = (guint64) frame_desc->wWidth * frame_desc->wHeight;

            GstCaps *mode = gst_libuvc_h264_src_mode_caps(codec, frame_desc,
                                                          frame_desc->intervals);
            if (mode == NULL) {
                GST_WARNING_OBJECT(self, "Skipping %ux%u: no usable frame interval in [%u..%u]",
                    frame_desc->wWidth, frame_desc->wHeight,
                    frame_desc->dwMinFrameInterval, frame_desc->dwMaxFrameInterval);
                continue;
            }

            // A quirked device advertises rates it cannot deliver. The exclusion
            // lives in ONE function, which the "deliverable-caps" property and the
            // "filter-deliverable-caps" signal publish too, so the modes offered to
            // an operator are by construction the modes this loop can accept.
            GstCaps *deliverable = uvc_quirks_filter_caps(&quirk_limits, mode);
            gst_caps_unref(mode);
            if (gst_caps_is_empty(deliverable)) {
                gst_caps_unref(deliverable);
                continue;
            }
            gst_caps_append(ladder, gst_caps_copy(deliverable));

            // Modes of one size compete by the rate each would really run at here.
            guint32 candidate = 0;
            GstCaps *chosen = gst_libuvc_h264_src_choose_rate(self, codec, frame_desc,
                                                              deliverable, caps, &candidate, TRUE);
            gst_caps_unref(deliverable);
            if (chosen == NULL)
                continue;

            gint num = 0, den = 1;
            gst_structure_get_fraction(gst_caps_get_structure(chosen, 0), "framerate", &num, &den);
            if (area > best_area
                || (area == best_area
                    && gst_util_fraction_compare(num, den, rate_num, rate_den) > 0)) {
                best_area = area;
                width = frame_desc->wWidth;
                height = frame_desc->wHeight;
                frame_format = codec;
                interval = candidate;
                rate_num = num;
                rate_den = den;
                gst_caps_replace(&best_caps, chosen);
            }
            gst_caps_unref(chosen);

        } // for frame_desc
    } // for format_desc

    if (!found_codec_format) {
        // The device exposes no H264/H265 format descriptor at all, so there is
        // nothing to stream. Log a full inventory of what it DID advertise first
        // (field triage), then post a bus ERROR (not just a debug log) so
        // downstream consumers (cerastream/CeraUI) can react, instead of falling
        // through with uninitialized width/height/interval.
        GST_WARNING_OBJECT(self,
            "device exposes no H264/H265 format; advertised formats follow:");
        gst_libuvc_h264_src_log_format_inventory(self);
        gst_libuvc_h264_src_post_error(GST_ELEMENT(self), UVC_ERROR_NOT_SUPPORTED,
            "negotiating caps: device exposes no H264/H265 format");
        goto out;
    }

    if (!best_caps) {
        GST_ERROR_OBJECT(self, "Unable to negotiate common caps");
        goto out;
    }

    /* Rule G's G1 hardware verdict made the error-triggered policy universal:
     * a healthy device still costs one probe, while INVALID_MODE gets one and
     * only one retry. The compile-gated override remains the drill seam. */
    GstLibuvcProbePolicy probe_policy = PROBE_POLICY_RETRY;
#ifdef LIBUVCH264SRC_PROBE_POLICY_OVERRIDE
    const gchar *probe_policy_override = g_getenv("LIBUVCH264SRC_PROBE_POLICY");
    if (probe_policy_override != NULL) {
        if (g_str_equal(probe_policy_override, "single")) {
            probe_policy = PROBE_POLICY_SINGLE;
        } else if (g_str_equal(probe_policy_override, "double")) {
            probe_policy = PROBE_POLICY_DOUBLE;
        } else if (g_str_equal(probe_policy_override, "retry")) {
            probe_policy = PROBE_POLICY_RETRY;
        } else {
            GST_WARNING_OBJECT(self,
                "Ignoring invalid LIBUVCH264SRC_PROBE_POLICY value '%s'",
                probe_policy_override);
        }
    }
#endif

    /* The session keeps its own settings until every step below has worked. */
    uvc_stream_ctrl_t ctrl;
    gboolean hinted;
    gint framerate = (gint) (TICKS_PER_SECOND / interval);
    uvc_error_t res = gst_libuvc_h264_src_probe_stream_ctrl(self, &ctrl, frame_format,
                                                            width, height, framerate,
                                                            interval, probe_policy, 0);
    if (res < 0) {
        GST_ERROR_OBJECT(self, "Unable to get stream control: %s", uvc_strerror(res));
        gst_libuvc_h264_src_post_error(GST_ELEMENT(self), res, "negotiating caps");
        goto out;
    }

    // Opt-in max-payload override (Task 12). Unset leaves negotiation unchanged;
    // a set value is probe/committed with read-back and falls back gracefully.
    uvc_error_t refusal = gst_libuvc_h264_src_apply_max_payload(self, &ctrl, frame_format,
        width, height, framerate, interval, 0, &hinted);
    if (refusal != UVC_SUCCESS) {
        gst_libuvc_h264_src_post_error(GST_ELEMENT(self), refusal, "negotiating caps");
        goto out;
    }

    if (!gst_libuvc_h264_src_accept_answer(self, &ctrl, frame_format, width, height,
                                           &interval, &best_caps)
        || !gst_libuvc_h264_src_publish_caps(self, best_caps)) {
        goto out;
    }

    gst_libuvc_h264_src_commit_ctrl(self, &ctrl, hinted);
    self->frame_format = frame_format;
    /* Persist the negotiated resolution so the SPS/PPS cache key (L5) reflects
     * the active format; load_spspps/store_spspps read these. The rate is also
     * kept so a reopen can ask for the same mode again. */
    self->negotiated_width = width;
    self->negotiated_height = height;
    self->negotiated_vid = vid;
    self->negotiated_pid = pid;
    gst_libuvc_h264_src_set_rate(self, interval, best_caps);

    GST_INFO_OBJECT(basesrc, "Negotiated caps: %" GST_PTR_FORMAT, best_caps);

    prepare_headers(self, TRUE);

    result = TRUE;

out:
    // Single cleanup path: the working caps and the chosen caps are owned locals.
    // gst_base_src_set_caps() takes its own reference, so best_caps must be freed
    // here on success too, and both must be freed on every error path.
    // The ladder is published on EVERY path, including the failures: a device
    // that could not negotiate is exactly when a consumer needs to know which
    // modes were on offer.
    gst_libuvc_h264_src_publish_ladder(self, ladder);
    if (caps)
        gst_caps_unref(caps);
    if (best_caps)
        gst_caps_unref(best_caps);
    return result;
}

static gboolean gst_libuvc_h264_src_query(GstBaseSrc *basesrc, GstQuery *query) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(basesrc);

  if (GST_QUERY_TYPE(query) == GST_QUERY_LATENCY) {
    /* A live source delivers a frame only once it has been fully captured, so
       the minimum latency is one frame interval; report it explicitly rather
       than leaving downstream sinks with the GstBaseSrc default of zero. max ==
       min: the element does not buffer ahead. Read frame_interval under the
       same lock that publish_caps() uses to set it. Until an interval is
       available, defer to the base class. */
    GstClockTime latency;
    GST_OBJECT_LOCK(self);
    latency = self->frame_interval > 0
              ? (GstClockTime) self->frame_interval : GST_CLOCK_TIME_NONE;
    GST_OBJECT_UNLOCK(self);

    if (GST_CLOCK_TIME_IS_VALID(latency)) {
      gst_query_set_latency(query, TRUE, latency, latency);
      return TRUE;
    }
  }

  return GST_BASE_SRC_CLASS(gst_libuvc_h264_src_parent_class)->query(basesrc, query);
}

static void gst_libuvc_h264_src_set_property(GObject *object, guint prop_id,
                                             const GValue *value, GParamSpec *pspec) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(object);

  switch (prop_id) {
    case PROP_INDEX:
      /* Selection snapshots this request before parsing or enumerating. */
      GST_OBJECT_LOCK(self);
      g_free(self->index);
      self->index = g_value_dup_string(value);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_PAN:
      gst_libuvc_h264_src_ptz_set_pan(self, g_value_get_int(value));
      break;
    case PROP_TILT:
      gst_libuvc_h264_src_ptz_set_tilt(self, g_value_get_int(value));
      break;
    case PROP_ZOOM:
      gst_libuvc_h264_src_ptz_set_zoom(self, g_value_get_int(value));
      break;
    case PROP_CONTROL_SOCKET:
      /* Both socket properties are requests for the next start. */
      GST_OBJECT_LOCK(self);
      self->control_socket_enabled = g_value_get_boolean(value);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_CONTROL_SOCKET_PATH: {
      const gchar *path = g_value_get_string(value);
      GST_OBJECT_LOCK(self);
      g_free(self->control_socket_path);
      self->control_socket_path = (path && *path) ? g_strdup(path) : NULL;
      GST_OBJECT_UNLOCK(self);
      break;
    }
    case PROP_RECONNECT:
      g_atomic_int_set(&self->reconnect_enabled, g_value_get_boolean(value));
      break;
    case PROP_MAX_PAYLOAD:
      /* Read on the negotiate/reconnect streaming thread by the apply helper;
       * mutate under the object lock so the write and that read form a proper
       * happens-before. Stored verbatim (the conservative clamp is applied at
       * negotiation time, where the device-default is known for the fallback). */
      GST_OBJECT_LOCK(self);
      self->max_payload = g_value_get_uint(value);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_TRANSFER_BUFFERS:
      /* Stored verbatim (the [2,100] clamp is applied at streaming-start time in
       * the apply helper). Read on the negotiate/reconnect streaming thread, so
       * mutate under the object lock for a proper happens-before, mirroring
       * max-payload. */
      GST_OBJECT_LOCK(self);
      self->transfer_buffers = g_value_get_uint(value);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_RESET_SETTLE_MAX_MS:
      /* Read on the streaming thread by the recovery policy; mutate under the
       * object lock so the write and that read form a happens-before. */
      GST_OBJECT_LOCK(self);
      self->reset_settle_max_ms = g_value_get_uint(value);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_RESET_REARM_FRAMES:
      GST_OBJECT_LOCK(self);
      self->reset_rearm_frames = g_value_get_uint(value);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_AUTO_PORT_RESET:
      GST_OBJECT_LOCK(self);
      self->auto_port_reset = g_value_get_boolean(value);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_DEEP_PORT_RECOVERY:
      GST_OBJECT_LOCK(self);
      self->deep_port_recovery = g_value_get_boolean(value);
      GST_OBJECT_UNLOCK(self);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
      break;
  }
}

static void gst_libuvc_h264_src_get_property(GObject *object, guint prop_id,
                                             GValue *value, GParamSpec *pspec) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(object);

  switch (prop_id) {
    case PROP_INDEX:
      GST_OBJECT_LOCK(self);
      g_value_set_string(value, self->index);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_PAN:
      g_value_set_int(value, gst_libuvc_h264_src_ptz_position(self, GST_LIBUVC_PTZ_PAN));
      break;
    case PROP_TILT:
      g_value_set_int(value, gst_libuvc_h264_src_ptz_position(self, GST_LIBUVC_PTZ_TILT));
      break;
    case PROP_ZOOM:
      g_value_set_int(value, gst_libuvc_h264_src_ptz_position(self, GST_LIBUVC_PTZ_ZOOM));
      break;
    case PROP_CONTROL_SOCKET:
      GST_OBJECT_LOCK(self);
      g_value_set_boolean(value, self->control_socket_enabled);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_CONTROL_SOCKET_PATH:
      /* Where the running socket is, else what the next start will ask for. */
      GST_OBJECT_LOCK(self);
      g_value_set_string(value, self->control_bound_path
                                ? self->control_bound_path
                                : self->control_socket_path);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_RECONNECT:
      g_value_set_boolean(value, g_atomic_int_get(&self->reconnect_enabled));
      break;
    case PROP_MAX_PAYLOAD:
      GST_OBJECT_LOCK(self);
      g_value_set_uint(value, self->max_payload_effective > 0
                              ? self->max_payload_effective
                              : self->max_payload);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_TRANSFER_BUFFERS:
      GST_OBJECT_LOCK(self);
      g_value_set_uint(value, self->transfer_buffers_effective > 0
                              ? self->transfer_buffers_effective
                              : self->transfer_buffers);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_RESET_SETTLE_MAX_MS:
      GST_OBJECT_LOCK(self);
      g_value_set_uint(value, self->reset_settle_max_ms);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_RESET_REARM_FRAMES:
      GST_OBJECT_LOCK(self);
      g_value_set_uint(value, self->reset_rearm_frames);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_AUTO_PORT_RESET:
      GST_OBJECT_LOCK(self);
      g_value_set_boolean(value, self->auto_port_reset);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_DEEP_PORT_RECOVERY:
      GST_OBJECT_LOCK(self);
      g_value_set_boolean(value, self->deep_port_recovery);
      GST_OBJECT_UNLOCK(self);
      break;
    case PROP_DELIVERABLE_CAPS:
      GST_OBJECT_LOCK(self);
      gst_value_set_caps(value, self->deliverable_caps);
      GST_OBJECT_UNLOCK(self);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
      break;
  }
}

/* "filter-deliverable-caps" action handler. Stateless: it reads the quirk table
 * for the caller's vid:pid and runs the caller's ladder through the SAME filter
 * negotiate() uses. `self` is only the emission target - no device is touched,
 * so this is safe to call per enumeration on an element that was never started. */
static GstCaps *gst_libuvc_h264_src_filter_deliverable_caps(GstLibuvcH264Src *self,
                                                            GstCaps *advertised,
                                                            guint vendor_id,
                                                            guint product_id) {
    g_return_val_if_fail(advertised != NULL, NULL);

    uvc_quirk_limits_t limits = {0};
    uvc_quirks_limits((guint16)vendor_id, (guint16)product_id, &limits);

    GstCaps *deliverable = uvc_quirks_filter_caps(&limits, advertised);
    GST_DEBUG_OBJECT(self,
        "filter-deliverable-caps %04x:%04x: %" GST_PTR_FORMAT
        " -> %" GST_PTR_FORMAT, vendor_id, product_id, advertised, deliverable);
    return deliverable;
}

/* "set-ptz" action handler: apply pan, tilt and zoom in one call. Each axis is
 * driven only when the device reports it; returns TRUE only if at least one
 * supported axis was driven and every attempted set succeeded. */
static gboolean gst_libuvc_h264_src_set_ptz(GstLibuvcH264Src *self,
                                            gint pan, gint tilt, gint zoom) {
  const gint values[] = { pan, tilt, zoom };

  return gst_libuvc_h264_src_ptz_move(self, GST_LIBUVC_PTZ_PAN, GST_LIBUVC_PTZ_ZOOM,
                                      values) == GST_LIBUVC_PTZ_DONE;
}

static gboolean gst_libuvc_h264_set_clock(GstElement *element, GstClock *clock) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(element);

  GST_OBJECT_LOCK(self);

  GstClock *old = self->clock;
  self->clock = clock ? gst_object_ref(clock) : NULL;
  reset_clock_locked(self);
  GST_OBJECT_UNLOCK(self);
  if (old)
    gst_object_unref(old);

  return GST_ELEMENT_CLASS(gst_libuvc_h264_src_parent_class)->set_clock(element, clock);
}

/* On PAUSED->PLAYING the pipeline (re)assigns the element's base_time without
 * start() running (e.g. a pause/resume cycle that never passes through NULL), so
 * the cached self->base_time and running PTS would otherwise be stale. Reset both
 * latch sentinels here so the next frame re-latches the new running-time baseline
 * (base_time) and is not clamped against the old PTS (prev_pts) by the
 * frame_callback() monotonicity guard. Mirrors the set_clock() rebaseline. */
static GstStateChangeReturn
gst_libuvc_h264_src_change_state(GstElement *element, GstStateChange transition) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(element);

  if (transition == GST_STATE_CHANGE_PAUSED_TO_PLAYING) {
    GST_OBJECT_LOCK(self);
    reset_clock_locked(self);
    GST_OBJECT_UNLOCK(self);
  }

  return GST_ELEMENT_CLASS(gst_libuvc_h264_src_parent_class)->change_state(element, transition);
}

/* The `index` property selects ONE device from the libuvc enumeration. It stays
 * a string (cerastream passes a bare ordinal via `i.to_string()`), but now also
 * accepts richer, hardware-stable selectors. Parsed ONCE at start():
 *   "N"            ordinal into the enumerated list (UNCHANGED, the default)
 *   "vid:pid"      hex vendor:product id, e.g. "1234:5678"
 *   "serial:<sn>"  exact USB serial-number string
 *   "bus:<b>:<a>"  decimal USB bus number and device address */
typedef enum {
  UVC_SEL_ORDINAL,
  UVC_SEL_VID_PID,
  UVC_SEL_SERIAL,
  UVC_SEL_BUS_ADDR,
} GstLibuvcSelectorType;

typedef struct {
  GstLibuvcSelectorType type;
  const gchar *index;    /* borrows the caller's snapshot through all retries */
  long ordinal;
  guint16 vid, pid;
  const gchar *serial;   /* borrows the index string, not owned */
  guint8 bus, addr;
} GstLibuvcDeviceSelector;

/* Parse one integer token that MUST consume the whole string (no trailing junk,
 * no overflow, within [min,max]). base 10 or 16. Mirrors the Task-6 strtol
 * validation so the ordinal path is byte-for-byte as strict as before. */
static gboolean
gst_libuvc_h264_src_parse_uint(const gchar *s, int base, long min, long max,
                               long *out) {
  if (s == NULL || *s == '\0')
    return FALSE;
  errno = 0;
  char *end = NULL;
  long v = strtol(s, &end, base);
  if (end == s || *end != '\0' || errno != 0 || v < min || v > max)
    return FALSE;
  *out = v;
  return TRUE;
}

/* Parse the `index` property into a selector. Returns FALSE with a human-readable
 * reason in *errmsg on a malformed selector (caller maps it to RESOURCE/SETTINGS).
 * A bare, non-negative decimal is the ordinal — anything that is not one of the
 * three prefixed forms falls back to the ordinal parse and so still fails loudly
 * (the old atoi()-silently-selects-0 trap stays closed). */
static gboolean
gst_libuvc_h264_src_parse_selector(const gchar *index,
                                   GstLibuvcDeviceSelector *sel,
                                   const gchar **errmsg) {
  sel->index = index;
  if (index == NULL) {
    *errmsg = "index is NULL";
    return FALSE;
  }

  if (g_str_has_prefix(index, "serial:")) {
    const gchar *sn = index + strlen("serial:");
    if (*sn == '\0') {
      *errmsg = "serial selector requires a non-empty serial number";
      return FALSE;
    }
    sel->type = UVC_SEL_SERIAL;
    sel->serial = sn;
    return TRUE;
  }

  if (g_str_has_prefix(index, "bus:")) {
    const gchar *rest = index + strlen("bus:");
    const gchar *colon = strchr(rest, ':');
    if (colon == NULL) {
      *errmsg = "bus selector requires \"bus:<bus>:<addr>\"";
      return FALSE;
    }
    gchar *bus_str = g_strndup(rest, (gsize)(colon - rest));
    long bus_v = 0, addr_v = 0;
    gboolean ok = gst_libuvc_h264_src_parse_uint(bus_str, 10, 0, 255, &bus_v) &&
                  gst_libuvc_h264_src_parse_uint(colon + 1, 10, 0, 255, &addr_v);
    g_free(bus_str);
    if (!ok) {
      *errmsg = "bus selector requires \"bus:<bus>:<addr>\" (decimal 0..255 each)";
      return FALSE;
    }
    sel->type = UVC_SEL_BUS_ADDR;
    sel->bus = (guint8)bus_v;
    sel->addr = (guint8)addr_v;
    return TRUE;
  }

  /* A colon with no recognised prefix is the hex vid:pid form. */
  const gchar *colon = strchr(index, ':');
  if (colon != NULL) {
    gchar *vid_str = g_strndup(index, (gsize)(colon - index));
    long vid_v = 0, pid_v = 0;
    gboolean ok = gst_libuvc_h264_src_parse_uint(vid_str, 16, 0, 0xFFFF, &vid_v) &&
                  gst_libuvc_h264_src_parse_uint(colon + 1, 16, 0, 0xFFFF, &pid_v);
    g_free(vid_str);
    if (!ok) {
      *errmsg = "vid:pid selector requires hex \"<vid>:<pid>\" (0000..ffff each)";
      return FALSE;
    }
    sel->type = UVC_SEL_VID_PID;
    sel->vid = (guint16)vid_v;
    sel->pid = (guint16)pid_v;
    return TRUE;
  }

  long ord = 0;
  if (!gst_libuvc_h264_src_parse_uint(index, 10, 0, INT_MAX, &ord)) {
    *errmsg = "index must be a non-negative integer ordinal, \"vid:pid\", "
              "\"serial:<sn>\", or \"bus:<bus>:<addr>\"";
    return FALSE;
  }
  sel->type = UVC_SEL_ORDINAL;
  sel->ordinal = ord;
  return TRUE;
}

/* Test one enumerated device against the parsed selector. `ordinal` is the
 * device's position in the libuvc list. vid:pid and serial reads go through the
 * libuvc descriptor (freed before returning); bus/addr read the cached topology.
 * A device whose descriptor cannot be read simply does not match. */
static gboolean
gst_libuvc_h264_src_selector_matches(const GstLibuvcDeviceSelector *sel,
                                     uvc_device_t *dev, int ordinal) {
  switch (sel->type) {
    case UVC_SEL_ORDINAL:
      return (long)ordinal == sel->ordinal;
    case UVC_SEL_VID_PID: {
      uvc_device_descriptor_t *desc = NULL;
      if (uvc_get_device_descriptor(dev, &desc) != UVC_SUCCESS || desc == NULL)
        return FALSE;
      gboolean ok = (desc->idVendor == sel->vid && desc->idProduct == sel->pid);
      uvc_free_device_descriptor(desc);
      return ok;
    }
    case UVC_SEL_SERIAL: {
      uvc_device_descriptor_t *desc = NULL;
      if (uvc_get_device_descriptor(dev, &desc) != UVC_SUCCESS || desc == NULL)
        return FALSE;
      gboolean ok = (desc->serialNumber != NULL &&
                     g_strcmp0(desc->serialNumber, sel->serial) == 0);
      uvc_free_device_descriptor(desc);
      return ok;
    }
    case UVC_SEL_BUS_ADDR:
      return (uvc_get_bus_number(dev) == sel->bus &&
              uvc_get_device_address(dev) == sel->addr);
  }
  return FALSE;
}

static gchar *selection_snapshot(GstLibuvcH264Src *self) {
  /* Exact bus recovery stays pinned to Start, including the original spelling. */
  GST_OBJECT_LOCK(self);
  gchar *index = g_strdup(self->exact_bus_session ? self->opened_index : self->index);
  GST_OBJECT_UNLOCK(self);
  return index;
}

static void set_opened_index(GstLibuvcH264Src *self, const gchar *index) {
  GST_OBJECT_LOCK(self);
  g_free(self->opened_index);
  self->opened_index = g_strdup(index);
  GST_OBJECT_UNLOCK(self);
}

/* The driver can hold open/claim before the first timed video request. The
 * worker owns the entire context until the caller takes it back. Never give
 * it an element reference: even finalization must not wait for the driver.
 * The engine builds a new element for a retry, so reservations span elements. */
enum { OPEN_INIT_FAILED = -2, OPEN_NO_MATCH = -1 };
typedef struct {
  GstLibuvcDeviceSelector selector;
  guint address; /* bus:address + 1, zero until a legacy selector resolves */
  GstLibuvcH264Src *waiter; /* identity only, cleared before the caller leaves */
  pthread_cond_t changed;
  gboolean admitted, ready, cancelled;
  gint64 deadline, wait_until;
  uvc_context_t *ctx;
  uvc_device_t *dev;
  uvc_device_handle_t *handle;
  long ordinal;
  gboolean end_exact_reset; /* protected by open_lock, including during lookup */
  uvc_error_t result;
} CameraOpen;

static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;
static GSList *opening;

static gint64 open_clock(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (gint64) now.tv_sec * G_USEC_PER_SEC + now.tv_nsec / 1000;
}

static CameraOpen *reservation_owner(CameraOpen *job, guint address) {
  const GstLibuvcDeviceSelector *a = &job->selector;
  for (GSList *entry = opening; entry; entry = entry->next) {
    CameraOpen *other = entry->data;
    if (other == job || !other->admitted)
      continue;
    const GstLibuvcDeviceSelector *b = &other->selector;
    if ((address && other->address == address) ||
        (a->type == b->type && a->type != UVC_SEL_BUS_ADDR &&
         a->ordinal == b->ordinal && a->vid == b->vid && a->pid == b->pid &&
         g_strcmp0(a->serial, b->serial) == 0))
      return other;
  }
  return NULL;
}

static struct timespec open_end(gint64 until) {
  return (struct timespec) { .tv_sec = until / G_USEC_PER_SEC,
                             .tv_nsec = (until % G_USEC_PER_SEC) * 1000 };
}

/* Under open_lock. Two healthy starts can overlap. Serialize just the
 * conflicting opens, using the same deadline as the handoff. A cancelled
 * owner may never return, so refuse rather than queue behind its cleanup. */
static gboolean reserve_open(CameraOpen *job, guint address) {
  struct timespec end = open_end(job->wait_until);
  CameraOpen *owner;
  while ((owner = reservation_owner(job, address))) {
    if (owner->cancelled || job->cancelled ||
        pthread_cond_timedwait(&job->changed, &open_lock, &end) != 0)
      return FALSE;
  }
  if (job->cancelled || open_clock() >= job->wait_until)
    return FALSE;
  job->admitted = TRUE;
  job->address = address;
  return TRUE;
}

/* A worker waiting for a resolved address and its caller waiting for
 * handoff can both be asleep on the same condition. */
static void wake_open_waiters(void) {
  for (GSList *entry = opening; entry; entry = entry->next) {
    CameraOpen *job = entry->data;
    pthread_cond_broadcast(&job->changed);
  }
}

static gboolean expired(CameraOpen *job) {
  pthread_mutex_lock(&open_lock);
  gboolean cancelled = job->cancelled;
  pthread_mutex_unlock(&open_lock);
  return cancelled || open_clock() >= job->wait_until || deadline_passed(job->deadline);
}

static void find_and_open(CameraOpen *job) {
  const GstLibuvcDeviceSelector *sel = &job->selector;
  job->ordinal = OPEN_NO_MATCH;
  if (!job->ctx && (job->result = uvc_init(&job->ctx, NULL)) < 0) {
    job->ordinal = OPEN_INIT_FAILED;
    job->ctx = NULL;
    return;
  }
  if (expired(job))
    return;
  /* uvc_find_devices opens candidates for strings, even without filters. */
  uvc_device_t **list = NULL;
  job->result = sel->type == UVC_SEL_BUS_ADDR
      ? uvc_get_device_list(job->ctx, &list)
      : uvc_find_devices(job->ctx, &list, 0, 0, NULL);
  gboolean readable = job->result >= 0 && list != NULL;
  if (readable) {
    for (int i = 0; list[i] && !expired(job); i++) {
      if (gst_libuvc_h264_src_selector_matches(sel, list[i], i)) {
        job->ordinal = i;
        job->dev = list[i];
        uvc_ref_device(job->dev);
        break;
      }
    }
  }
  if (sel->type == UVC_SEL_BUS_ADDR) {
    /* Publish the list verdict before open can block. A read error permits
     * another look; a readable list without the address never does. */
    pthread_mutex_lock(&open_lock);
    job->end_exact_reset = readable && !job->dev;
    pthread_mutex_unlock(&open_lock);
  }
  if (job->result >= 0 && (!list || !list[0]))
    job->result = UVC_ERROR_NO_DEVICE;
  if (list)
    uvc_free_device_list(list, 1);
  if (!job->dev)
    return;

  guint address = 1u + 256u * uvc_get_bus_number(job->dev) + uvc_get_device_address(job->dev);
  pthread_mutex_lock(&open_lock);
  gboolean busy = !reserve_open(job, address);
  pthread_mutex_unlock(&open_lock);
  if (busy || expired(job)) {
    job->result = busy ? UVC_ERROR_BUSY : UVC_ERROR_TIMEOUT;
    return;
  }
  job->result = uvc_open(job->dev, &job->handle);
  if (job->result < 0) {
    job->handle = NULL;
    return;
  }
  /* Only a timeout is silence. Leave refusals to the next request. */
  if (expired(job) || uvc_check_response(job->handle, ANSWER_LIMIT_MS) == UVC_ERROR_TIMEOUT) {
    uvc_close(job->handle);
    job->handle = NULL;
    job->result = UVC_ERROR_TIMEOUT;
  }
}

static gpointer open_worker(gpointer data) {
  CameraOpen *job = data;
  /* Take the reservation lock before touching the caller's context. */
  pthread_mutex_lock(&open_lock);
  gboolean cancelled = job->cancelled;
  pthread_mutex_unlock(&open_lock);
  if (!cancelled && open_clock() < job->wait_until)
    find_and_open(job);
  if (job->dev && !job->handle)
    uvc_unref_device(g_steal_pointer(&job->dev));
  pthread_mutex_lock(&open_lock);
  job->ready = TRUE;
  pthread_cond_signal(&job->changed);
  /* The caller either takes the resources or leaves them all here. */
  while (job->waiter)
    pthread_cond_wait(&job->changed, &open_lock);
  pthread_mutex_unlock(&open_lock);

  if (job->handle)
    uvc_close(job->handle);
  if (job->dev)
    uvc_unref_device(job->dev);
  if (job->ctx)
    uvc_exit(job->ctx);
  pthread_mutex_lock(&open_lock);
  opening = g_slist_remove(opening, job);
  wake_open_waiters();
  pthread_mutex_unlock(&open_lock);
  pthread_cond_destroy(&job->changed);
  g_free((gchar *) job->selector.serial);
  g_free(job);
  return NULL;
}

/* A separate monotonic wait bounds the native call, not the retry schedule.
 * Leave a second of the engine's five for the state change itself. */
static uvc_error_t open_once(GstLibuvcH264Src *self, const GstLibuvcDeviceSelector *sel,
                            gint64 deadline, long *ordinal, gboolean *gone) {
  const gint64 limit = 4 * G_TIME_SPAN_SECOND;
  gint64 left = deadline ? deadline - g_get_monotonic_time() : limit;
  if (left <= 0)
    return UVC_ERROR_TIMEOUT;
  gint64 until = open_clock() + MIN(left, limit);
  struct timespec end = open_end(until);

  CameraOpen *job = g_new0(CameraOpen, 1);
  job->selector = *sel;
  job->selector.index = NULL;
  job->selector.serial = g_strdup(sel->serial);
  /* If we detach before the verdict, the missing list could show an
   * unplug. A later occupant of this address needs a fresh Start. */
  job->end_exact_reset = sel->type == UVC_SEL_BUS_ADDR;
  job->deadline = deadline;
  job->wait_until = until;
  job->waiter = self;
  job->ctx = self->uvc_ctx;
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  pthread_cond_init(&job->changed, &attr);
  pthread_condattr_destroy(&attr);

  pthread_mutex_lock(&open_lock);
  guint address = sel->type == UVC_SEL_BUS_ADDR ? 1u + 256u * sel->bus + sel->addr : 0;
  /* Register before waiting so unlock can cancel even a queued Start. */
  opening = g_slist_prepend(opening, job);
  gboolean busy = g_atomic_int_get(&self->flushing) || !reserve_open(job, address);
  GThread *thread = busy ? NULL : g_thread_try_new("uvc-open", open_worker, job, NULL);
  if (!thread) {
    opening = g_slist_remove(opening, job);
    pthread_mutex_unlock(&open_lock);
    pthread_cond_destroy(&job->changed);
    g_free((gchar *) job->selector.serial);
    g_free(job);
    return busy ? UVC_ERROR_BUSY : UVC_ERROR_NO_MEM;
  }
  self->uvc_ctx = NULL;
  while (!job->ready && !job->cancelled) {
    if (pthread_cond_timedwait(&job->changed, &open_lock, &end) != 0)
      break;
  }
  job->waiter = NULL;
  job->cancelled |= !job->ready || open_clock() >= until || g_atomic_int_get(&self->flushing);
  *gone = job->end_exact_reset;
  if (job->cancelled) {
    wake_open_waiters();
    pthread_mutex_unlock(&open_lock);
    g_thread_unref(thread);
    return UVC_ERROR_TIMEOUT;
  }
  pthread_cond_signal(&job->changed);
  self->uvc_ctx = g_steal_pointer(&job->ctx);
  self->uvc_devh = g_steal_pointer(&job->handle);
  if (self->uvc_devh)
    self->uvc_dev = g_steal_pointer(&job->dev);
  *ordinal = job->ordinal;
  uvc_error_t result = job->result;
  pthread_mutex_unlock(&open_lock);
  g_thread_join(thread);
  return result;
}

/* Resolve `selector` against a fresh enumeration and open the match.
 *
 * With deadline == 0 this is the single-shot lookup start() and the reconnect
 * ladder have always done. With a nonzero deadline it keeps re-enumerating on a
 * micro-backoff until the device appears or the deadline passes, and never looks
 * again after it. libuvc exposes no "the device has finished re-enumerating" API,
 * so a successful list match IS that readiness signal after a port reset. Polling
 * for it is what lets the recovery cost only as long as the device actually
 * takes, instead of a fixed settle sized for the slowest device anyone measured.
 *
 * strict also stops reading candidates at the deadline, because reading one opens it.
 * start() does without: its deadline ends the polling, never a look it has begun.
 *
 * out_gone, if passed, ends exact polling when the address is absent or the
 * lookup is still pending at cancellation: a camera that comes back, plugged in
 * again or re-enumerated by the reset, is a new device for a new start to look up, and
 * the old address can by then be another one's. A list that could not be read says
 * nothing about the camera.
 *
 * out_error says why nothing was found: libuvc's error when the search failed,
 * UVC_ERROR_NO_DEVICE when it listed no camera, and UVC_SUCCESS when it listed some
 * and none matched. */
static gboolean gst_libuvc_h264_src_open_camera(
    GstLibuvcH264Src *self, const GstLibuvcDeviceSelector *selector,
    gint64 deadline, gboolean strict, long *out_ordinal,
    uvc_error_t *out_error, gboolean *out_gone) {
  guint interval_ms = RESET_POLL_INITIAL_MS;
  gint attempt = 0;

  for (;;) {
    long ordinal = -1;
    gboolean gone = FALSE;
    uvc_error_t rc = open_once(self, selector, strict ? deadline : 0, &ordinal, &gone);
    if (out_error)
      *out_error = rc;
    if (out_ordinal)
      *out_ordinal = ordinal;
    if (out_gone != NULL && gone) {
      *out_gone = TRUE;
      return FALSE;
    }
    if (ordinal >= 0 || !self->uvc_ctx)
      return self->uvc_devh != NULL;

    if (deadline == 0 || deadline_passed(deadline)) {
      return FALSE;
    }

    gint64 wait_us = (gint64) interval_ms * G_TIME_SPAN_MILLISECOND;
    if (gst_libuvc_reset_poll_hook != NULL) {
      wait_us = gst_libuvc_reset_poll_hook(self, attempt, interval_ms);
    }
    attempt++;
    interval_ms = MIN(interval_ms * 2, (guint) RESET_POLL_MAX_MS);
    if (!gst_libuvc_h264_src_interruptible_wait(self, end_of_wait(deadline, wait_us))
        || deadline_passed(deadline)) {
      return FALSE;
    }
  }
}

static gboolean gst_libuvc_h264_src_start(GstBaseSrc *src) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(src);

  GST_DEBUG_OBJECT(self, "Starting libuvc source");

  // Check if we need to cleanup a previous session
  gboolean forced_cleanup = FALSE;
  if (self->uvc_ctx != NULL || self->uvc_devh != NULL) {
    GST_WARNING_OBJECT(self, "Previous session not fully cleaned up, forcing cleanup");
    gst_libuvc_h264_src_stop(src);
    forced_cleanup = TRUE;
  }

  // Reset per-session frame state so a restart never forwards stale non-IDR
  // frames (or a stale PTS baseline) before a fresh IDR re-establishes the
  // stream. had_idr/send_sps_pps gate NAL forwarding in frame_callback(), and
  // prev_pts/base_time use G_MAXUINT64 as the "latch on first frame" sentinel
  // that frame_callback() and create() test for.
  reset_stream_state(self);
  self->frame_offset = 0;
  self->consecutive_timeouts = 0;
  self->reconnect_attempts = 0;
  self->reset_recovery_used = FALSE;
  self->frames_since_reset = 0;
  self->deep_recovery_used = FALSE;
  self->exact_bus_session = FALSE;
  usb_recovery_target_clear(&self->recovery_target);

  // Resolve the device selector up-front, before touching libuvc, so a
  // malformed index fails loudly here instead of silently selecting device 0.
  GstLibuvcDeviceSelector selector = {0};
  const gchar *parse_err = NULL;
  g_autofree gchar *index = selection_snapshot(self);
  if (!gst_libuvc_h264_src_parse_selector(index, &selector, &parse_err)) {
    GST_ELEMENT_ERROR(self, RESOURCE, SETTINGS,
        ("Invalid device index \"%s\"", index ? index : "(null)"),
        ("%s", parse_err));
    return FALSE;
  }
  long device_ordinal = -1;

  // A restart after a forced cleanup can race the bus: the previous session's
  // handle has only just closed, and the device may not be enumerable again for
  // a moment. Poll for it within the recovery budget rather than sleeping a
  // fixed second and hoping it was long enough. A NORMAL start stays single-shot,
  // so a genuinely absent device still fails immediately, exactly as before.
  gint64 resolve_deadline = 0;
  if (forced_cleanup) {
    guint budget_ms;
    GST_OBJECT_LOCK(self);
    budget_ms = self->reset_settle_max_ms;
    GST_OBJECT_UNLOCK(self);
    resolve_deadline = g_get_monotonic_time()
        + (gint64) budget_ms * G_TIME_SPAN_MILLISECOND;
  }

  uvc_error_t search_error = UVC_SUCCESS;
  if (!gst_libuvc_h264_src_open_camera(self, &selector, resolve_deadline, FALSE,
                                       &device_ordinal, &search_error, NULL)) {
    if (device_ordinal == OPEN_INIT_FAILED) {
      gst_libuvc_h264_src_post_error(GST_ELEMENT(self), search_error, "Failed to initialize libuvc");
    } else if (device_ordinal >= 0) {
      g_autofree gchar *context =
          g_strdup_printf("Unable to open UVC device at index %ld", device_ordinal);
      gst_libuvc_h264_src_post_error(GST_ELEMENT(self), search_error, context);
    } else if (search_error != UVC_SUCCESS) {
      gst_libuvc_h264_src_post_error(GST_ELEMENT(self), search_error,
          self->uvc_ctx ? "Searching for UVC devices" : "Preparing to open UVC device");
    } else {
      GST_ELEMENT_ERROR(self, RESOURCE, NOT_FOUND,
          ("No UVC device matching \"%s\"", index),
          ("selector matched none of the enumerated UVC devices"));
    }
    if (self->uvc_ctx)
      uvc_exit(g_steal_pointer(&self->uvc_ctx));
    return FALSE;
  }

  self->exact_bus_session = selector.type == UVC_SEL_BUS_ADDR;
  set_opened_index(self, index);

  // Probe PTZ ranges so only axes the device actually exposes are driven (M6).
  gst_libuvc_h264_src_ptz_probe_capabilities(self);

  // Opt-in control socket (M9): bind here BEFORE the thread so the listening fd
  // exists before any accept(); a bind failure is non-fatal to the media path.
  GST_OBJECT_LOCK(self);
  gboolean control_enabled = self->control_socket_enabled;
  g_autofree gchar *control_path = g_strdup(self->control_socket_path);
  GST_OBJECT_UNLOCK(self);
  if (control_enabled) {
    if (gst_libuvc_h264_src_control_socket_bind(self, control_path)) {
      /* Atomic so the control thread sees TRUE before it ever runs (g_thread_new
       * is the publish edge) and observes the stop() FALSE without a data race. */
      g_atomic_int_set(&self->control_running, TRUE);
      self->control_thread = g_thread_new("uvc-control",
                                          gst_libuvc_h264_src_control_thread,
                                          self);
    } else {
      GST_WARNING_OBJECT(self, "Control socket enabled but bind failed; "
                         "continuing without it");
    }
  }

  GST_DEBUG_OBJECT(self, "Libuvc source started successfully");
  return TRUE;
}

// Teardown: stop streaming, drain the frame queue, then let uvc_close() own the
// single libusb_close() (libuvc's native release path). Runs on every restart
// and is re-entered from start()'s cleanup path, so it must stay idempotent.
static gboolean gst_libuvc_h264_src_stop(GstBaseSrc *src) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(src);

  GST_DEBUG_OBJECT(self, "Stopping libuvc source");

  // Withdraw before joining or taking control_mutex: a running command must
  // not start another transfer while Stop waits for the current one.
  gst_libuvc_h264_src_ptz_withdraw(self);
  if (g_atomic_int_get(&self->control_running)) {
    GST_DEBUG_OBJECT(self, "Stopping control thread");
    g_atomic_int_set(&self->control_running, FALSE);

    // Ends whichever wait the thread is in, for a connection or for an accepted
    // client's command, without touching the socket's path.
    eventfd_write(self->control_wake, 1);

    if (self->control_thread) {
      g_thread_join(self->control_thread);
      self->control_thread = NULL;
    }
  }

  // Remove the path this session bound, if any, and close the socket.
  gst_libuvc_h264_src_control_socket_unbind(self);

  usb_recovery_target_clear(&self->recovery_target);

  // Stop streaming. uvc_stop_streaming() is synchronous: it clears running,
  // broadcasts cb_cond, and pthread_join()s the callback thread before it
  // returns (Task 4 spike, reconnect-spike.md §2/§3), so no post-stop settle
  // delay is needed - the old usleep(100ms) here was unnecessary.
  if (self->streaming && self->uvc_devh) {
    GST_DEBUG_OBJECT(self, "Stopping UVC streaming");
    uvc_stop_streaming(self->uvc_devh);
    self->streaming = FALSE;
  }

  // Clear frame queue
  gst_libuvc_h264_src_drain_queue(self);

  // Let uvc_close() own the single libusb_close(). libuvc's native teardown
  // (uvc_close -> uvc_release_if -> libusb_release_interface, then exactly one
  // libusb_close) releases the interfaces and closes the handle once. Do NOT
  // call a bare libusb_close()/interface release before this: the Task 4 spike
  // (reconnect-spike.md §3) proved that double-closes the libusb handle (heap
  // corruption). This mirrors the reconnect path's native teardown.
  if (self->uvc_devh) {
    GST_DEBUG_OBJECT(self, "Closing UVC device handle");
    gst_libuvc_h264_src_ptz_set_handle(self, NULL);
    gst_libuvc_h264_src_close_handle(self);
  }

  // Unreference UVC device
  if (self->uvc_dev) {
    uvc_unref_device(self->uvc_dev);
    self->uvc_dev = NULL;
  }

  // Exit UVC context
  if (self->uvc_ctx) {
    uvc_exit(self->uvc_ctx);
    self->uvc_ctx = NULL;
  }
  set_opened_index(self, NULL);

  // control_mutex is NOT cleared here: stop() runs on every restart and is even
  // re-entered from start()'s cleanup path, so clearing it would leave the
  // control thread locking a destroyed mutex. It is cleared once in finalize().

  GST_DEBUG_OBJECT(self, "Libuvc source fully stopped");
  return TRUE;
}

// Interrupt a create() that is blocked waiting for a frame (e.g. on disconnect
// or shutdown), so state changes and teardown never deadlock on a silent source.
static gboolean gst_libuvc_h264_src_unlock(GstBaseSrc *src) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(src);

  GST_DEBUG_OBJECT(self, "Unlock: interrupting create()");

  GST_OBJECT_LOCK(self);
  g_atomic_int_set(&self->flushing, 1);
  clear_header_update(&self->pending);
  reset_clock_locked(self);
  g_autoptr(GAsyncQueue) queue = g_async_queue_ref(self->frame_queue);
  GST_OBJECT_UNLOCK(self);
  g_async_queue_push(queue, FLUSH_SENTINEL);

  pthread_mutex_lock(&open_lock);
  for (GSList *entry = opening; entry; entry = entry->next) {
    CameraOpen *job = entry->data;
    if (job->waiter == self) {
      job->cancelled = TRUE;
      pthread_cond_broadcast(&job->changed);
    }
  }
  pthread_mutex_unlock(&open_lock);

  // Wake a reconnect backoff parked in g_cond_wait_until() (Task 7). The flag is
  // set before the broadcast and re-checked by the waiter under reconnect_lock,
  // so the broadcast is serialised by the lock and no wakeup is lost.
  g_mutex_lock(&self->reconnect_lock);
  g_cond_broadcast(&self->reconnect_cond);
  g_mutex_unlock(&self->reconnect_lock);

  return TRUE;
}

static gboolean gst_libuvc_h264_src_unlock_stop(GstBaseSrc *src) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(src);

  GST_DEBUG_OBJECT(self, "Unlock stop: resuming create()");

  /* Draining alone misses a callback already between timestamp and push.
     Its reference keeps the old queue alive, but never visible to a new create. */
  GAsyncQueue *fresh = g_async_queue_new_full(release_frame);
  GST_OBJECT_LOCK(self);
  GAsyncQueue *old = self->frame_queue;
  self->frame_queue = fresh;
  g_atomic_int_set(&self->flushing, 0);
  GST_OBJECT_UNLOCK(self);
  g_async_queue_unref(old);

  return TRUE;
}

static GstLibuvcReconnectBackoffHook gst_libuvc_reconnect_backoff_hook = NULL;

void gst_libuvc_h264_src_set_reconnect_backoff_hook(
    GstLibuvcReconnectBackoffHook hook) {
  gst_libuvc_reconnect_backoff_hook = hook;
}

static GstLibuvcResetDeviceHook gst_libuvc_reset_device_hook = NULL;

void gst_libuvc_h264_src_set_reset_device_hook(GstLibuvcResetDeviceHook hook) {
  gst_libuvc_reset_device_hook = hook;
}

void gst_libuvc_h264_src_set_reset_poll_hook(GstLibuvcResetPollHook hook) {
  gst_libuvc_reset_poll_hook = hook;
}

/* Clear a WEDGED device: still enumerated, still answering every control
 * transfer (descriptors, probe/commit, PTZ), yet delivering nothing on the
 * streaming endpoint. Measured on a DJI Osmo Pocket 3 (2ca3:0023) after the
 * holding process died without uvc_close(): the interface's alternate setting is
 * never wound back, so the device stays armed for a host that is gone and
 * refuses to stream for the next one. Reproduced identically through libuvc AND
 * through the kernel uvcvideo driver, which is what proves it is device state
 * rather than anything in this element.
 *
 * A close/reopen does NOT clear it (measured). A USB port reset does, every
 * time. libusb_reset_device() issues exactly that, so the recovery needs no
 * sysfs write and no privilege this process does not already have.
 *
 * LIBUSB_ERROR_NOT_FOUND counts as a SUCCESS here: libusb returns it when the
 * reset re-enumerated the device, and the caller must reopen from a fresh
 * enumeration. libusb also returns it for a device that was unplugged a moment
 * ago, before it has seen the removal itself, so only that enumeration tells the
 * two apart. Any other status means the port reset itself did not happen, so the
 * device really is unreachable. */
gboolean gst_libuvc_h264_src_reset_silent_device(GstLibuvcH264Src *self) {
  gint rc;

  GST_INFO_OBJECT(self, "About to issue USB port reset for silent-but-present device");

  if (gst_libuvc_reset_device_hook != NULL) {
    rc = gst_libuvc_reset_device_hook(self);
  } else {
    if (self->uvc_devh == NULL) {
      return FALSE;
    }
    libusb_device_handle *usb_devh = uvc_get_libusb_handle(self->uvc_devh);
    if (usb_devh == NULL) {
      GST_DEBUG_OBJECT(self, "No libusb handle; cannot port-reset a silent device");
      return FALSE;
    }
    rc = libusb_reset_device(usb_devh);
  }

  if (rc != LIBUSB_SUCCESS && rc != LIBUSB_ERROR_NOT_FOUND) {
    GST_WARNING_OBJECT(self, "USB port reset failed (%d); device is unreachable", rc);
    return FALSE;
  }

  GST_INFO_OBJECT(self, "USB port reset issued on a silent-but-present device%s",
                  rc == LIBUSB_ERROR_NOT_FOUND ? " (re-enumerated)" : "");
  return TRUE;
}

/* Note the picture size a camera starts at and return the one before, 0 if unknown. Kept for
 * the process, because the engine makes a new element for every open. The key is the USB
 * address. It may keep its number, and then the plugin can hold the first pictures after the
 * replug: for 1.2 s, then until the next key picture. */
static guint swap_last_size(guint camera, guint size) {
  static GMutex lock;
  static GHashTable *sizes;

  g_mutex_lock(&lock);
  if (!sizes)
    sizes = g_hash_table_new(NULL, NULL);
  guint last = GPOINTER_TO_UINT(g_hash_table_lookup(sizes, GUINT_TO_POINTER(camera)));
  g_hash_table_insert(sizes, GUINT_TO_POINTER(camera), GUINT_TO_POINTER(size));
  g_mutex_unlock(&lock);
  return last;
}

/* With the notice, frame_callback() hands create() a lost stream at once. A camera that
 * restarts for another picture size gets the deadline for that before its first picture. */
static uvc_error_t gst_libuvc_h264_src_start_once(GstLibuvcH264Src *self) {
  const gboolean restarts = (uvc_quirks_lookup(self->negotiated_vid, self->negotiated_pid) &
                             QUIRK_RESTARTS_ON_RESIZE) != 0;
  const guint camera = (guint) uvc_get_bus_number(self->uvc_dev) << 8 |
                       uvc_get_device_address(self->uvc_dev);
  const guint size = (guint) self->negotiated_width << 16 | (guint) self->negotiated_height;
  const guint last = restarts ? swap_last_size(camera, size) : 0;

  self->resize_deadline = last && last != size
      ? g_get_monotonic_time() + RESIZE_HOLD_MS * G_TIME_SPAN_MILLISECOND : 0;
  uvc_error_t res = uvc_start_streaming(self->uvc_devh, &self->uvc_ctrl, frame_callback, self,
                                        UVC_STREAM_NOTIFY_LOSS);
  if (res < 0 && restarts)
    swap_last_size(camera, last);  /* it never ran at the new one */
  return res;
}

/* A camera can accept the hint but fail to start on this link. Give each
 * handle one clean retry, within the original recovery budget. */
static uvc_error_t gst_libuvc_h264_src_start_stream(GstLibuvcH264Src *self,
                                                    gint64 deadline) {
  uvc_error_t res = gst_libuvc_h264_src_start_once(self);
  if (res >= 0 || !self->max_payload_hinted)
    return res;

  uvc_stream_ctrl_t ctrl;
  if (gst_libuvc_h264_src_negotiate_clean_payload(self, &ctrl,
          self->frame_format, self->negotiated_width,
          self->negotiated_height, self->negotiated_framerate,
          self->negotiated_interval, deadline) != UVC_SUCCESS
      || deadline_passed(deadline)
      || !gst_libuvc_h264_src_follow_answer(self, &ctrl))
    return res;

  GST_WARNING_OBJECT(self,
      "stream start failed with max-payload override (%s); retrying with "
      "device-negotiated payload", uvc_strerror(res));
  gst_libuvc_h264_src_commit_ctrl(self, &ctrl, FALSE);
  // The camera can answer another rate, which has another built-in header.
  prepare_headers(self, FALSE);
  return deadline_passed(deadline) ? res : gst_libuvc_h264_src_start_once(self);
}

/* Opt-in in-element reconnect (Task 18), gated on the Task 4 spike verdict.
 *
 * Runs on the streaming thread from inside create() after a sustained-silence
 * disconnect is detected, so it never races stop() (GstBaseSrc serialises them;
 * unlock() only sets the flushing flag). Tears the dead handle down with the
 * spike's verified NATIVE sequence and re-resolves the `index` selector against
 * a fresh enumeration (bus/address can change across a replug), then reopens and
 * restarts streaming with bounded exponential backoff. Returns TRUE once
 * streaming has resumed, FALSE if every retry was exhausted or a concurrent
 * unlock() asked us to bail.
 *
 * CRITICAL: tear the dead handle down with the native sequence ONLY
 * (uvc_stop_streaming()->uvc_close()->uvc_unref_device()); uvc_close() owns the
 * single libusb_close(). Never reintroduce a bare libusb_close()/interface
 * release before uvc_close() — the Task 4 spike proved that double-closes the
 * libusb handle. */
/* One reopen: resolve the selector, open, re-run the negotiated geometry,
 * re-arm the stream state and restart streaming. Shared verbatim by the
 * reconnect ladder (resolve_deadline 0, one shot per backoff interval) and by
 * the wedge recovery (resolve_deadline = its budget, so the resolve step polls
 * for re-enumeration). Returns TRUE only once uvc_start_streaming() succeeded -
 * which is NOT by itself proof the device is delivering; see
 * gst_libuvc_h264_src_await_first_picture().
 *
 * `gone` is open_camera()'s out_gone; the ladder passes NULL and keeps its rungs.
 *
 * `deadline` (0 = none) bounds the WHOLE call, not just the resolve: libuvc's
 * open and format negotiation are synchronous USB control transfers with their
 * own timeouts, and on a device that is still re-enumerating they can each block
 * for seconds. Checking before every one of them, the optional payload ones
 * included, caps the overrun at one such call instead of letting a full reopen
 * sequence run minutes past its budget. */
static gboolean gst_libuvc_h264_src_reopen_once(
    GstLibuvcH264Src *self, const GstLibuvcDeviceSelector *selector,
    gint64 deadline, gboolean *gone) {
  if (!gst_libuvc_h264_src_open_camera(self, selector, deadline, TRUE, NULL, NULL, gone)) {
    return FALSE;
  }

  // Re-apply the opt-in max-payload override idempotently (Task 12). A post-replug
  // link that came back as USB2 or a device that now refuses the value falls back
  // to the device-negotiated payload here. Only when the device will not negotiate
  // the mode without the hint either, or only at a rate that is not allowed, does the
  // reopen fail, before any start.
  uvc_stream_ctrl_t ctrl;
  gboolean hinted;
  if (deadline_passed(deadline)
      || gst_libuvc_h264_src_probe_stream_ctrl(self, &ctrl, self->frame_format,
          self->negotiated_width, self->negotiated_height, self->negotiated_framerate,
          self->negotiated_interval, PROBE_POLICY_RETRY, deadline) < 0
      || deadline_passed(deadline)
      || gst_libuvc_h264_src_apply_max_payload(self, &ctrl, self->frame_format,
          self->negotiated_width, self->negotiated_height, self->negotiated_framerate,
          self->negotiated_interval, deadline, &hinted) != UVC_SUCCESS
      || deadline_passed(deadline)
      || !gst_libuvc_h264_src_follow_answer(self, &ctrl)) {
    gst_libuvc_h264_src_close_handle(self);
    uvc_unref_device(self->uvc_dev);
    self->uvc_dev = NULL;
    return FALSE;
  }
  gst_libuvc_h264_src_commit_ctrl(self, &ctrl, hinted);

  // Re-arm the stream state BEFORE the feeder spawns so frame_callback sees the
  // reset (pthread_create in uvc_start_streaming is the happens-before edge):
  // re-latch the PTS baseline and re-engage the IDR gate after the gap.
  set_opened_index(self, selector->index);
  prepare_headers(self, FALSE);
  reset_stream_state(self);

  // The reopened handle starts at the library default, so the opt-in
  // transfer-buffers count must be re-armed here like max-payload (Task 11).
  gst_libuvc_h264_src_apply_transfer_buffers(self);

  if (deadline_passed(deadline) || gst_libuvc_h264_src_start_stream(self, deadline) < 0) {
    gst_libuvc_h264_src_close_handle(self);
    uvc_unref_device(self->uvc_dev);
    self->uvc_dev = NULL;
    return FALSE;
  }

  self->streaming = TRUE;
  gst_libuvc_h264_src_record_payload(self);
  // Last, so no failure above has to take it back, and without asking the camera
  // anything: pictures must not wait for its optional controls.
  gst_libuvc_h264_src_ptz_set_handle(self, self->uvc_devh);
  return TRUE;
}

/* Stop streaming, close the handle, then release the device reference.
 * uvc_close() owns the single libusb_close(). */
static void gst_libuvc_h264_src_teardown_handle(GstLibuvcH264Src *self) {
  if (self->uvc_devh) {
    uvc_stop_streaming(self->uvc_devh);
    self->streaming = FALSE;
    gst_libuvc_h264_src_ptz_set_handle(self, NULL);
    gst_libuvc_h264_src_close_handle(self);
  }
  if (self->uvc_dev) {
    uvc_unref_device(self->uvc_dev);
    self->uvc_dev = NULL;
  }
}

/* Climb the ladder from *attempt until a reopen starts streaming. Every wait that
 * ran out costs an attempt, whatever the reopen after it came to, so a caller that
 * gets no picture can come back for the rest of the same ladder. */
static gboolean gst_libuvc_h264_src_climb_ladder(GstLibuvcH264Src *self,
                                                 gint *attempt) {
  GstLibuvcDeviceSelector selector = {0};
  const gchar *parse_err = NULL;
  g_autofree gchar *index = selection_snapshot(self);
  if (!gst_libuvc_h264_src_parse_selector(index, &selector, &parse_err)) {
    GST_ERROR_OBJECT(self, "Reconnect: invalid index \"%s\": %s",
                     index ? index : "(null)", parse_err);
    return FALSE;
  }

  gst_libuvc_h264_src_teardown_handle(self);
  gst_libuvc_h264_src_drain_queue(self);

  while (*attempt < RECONNECT_MAX_RETRIES) {
    guint backoff_s = RECONNECT_BACKOFF_INITIAL_S << *attempt;
    gint64 wait_us = (gint64) backoff_s * G_USEC_PER_SEC;
    if (gst_libuvc_reconnect_backoff_hook != NULL) {
      wait_us = gst_libuvc_reconnect_backoff_hook(self, *attempt, backoff_s);
    }

    // Interruptible backoff, so unlock() wakes us at once on a NULL/PAUSED
    // transition instead of blocking for the full (up to 16 s) backoff window.
    if (!gst_libuvc_h264_src_interruptible_wait(self, end_of_wait(0, wait_us))) {
      return FALSE;
    }

    (*attempt)++;
    GST_DEBUG_OBJECT(self, "Reconnect attempt %d/%d (after %u s backoff)",
                     *attempt, RECONNECT_MAX_RETRIES, backoff_s);
    if (gst_libuvc_h264_src_reopen_once(self, &selector, 0, NULL)) {
      return TRUE;
    }
  }

  GST_WARNING_OBJECT(self, "Reconnect exhausted after %d attempts",
                     RECONNECT_MAX_RETRIES);
  return FALSE;
}

gboolean gst_libuvc_h264_src_reconnect(GstLibuvcH264Src *self) {
  gint attempt = 0;
  return gst_libuvc_h264_src_climb_ladder(self, &attempt);
}

/* Take units off one queue until one of them has a picture, then put them all back in
 * front. Waiting for more stops at end. What is there by then may still count until
 * cutoff, so a thread that gets to it late does not give up on a working camera.
 * A flush replaces the queue, so whatever is held from it goes with it. unlock()
 * leaves its sentinel on the queue it retires: this cannot wait on a dead one.
 * A loss notice ends the wait if the caller passes `lost`, and is dropped if not. */
static gboolean gst_libuvc_h264_src_find_picture(GstLibuvcH264Src *self,
    GAsyncQueue *queue, gint64 end, gint64 cutoff, gboolean *lost) {
  GQueue held = G_QUEUE_INIT; /* newest first */
  gboolean found = FALSE;

  while (!found && !deadline_passed(cutoff)) {
    gint64 left = end - g_get_monotonic_time();
    gpointer item = g_async_queue_timeout_pop(queue, MAX(left, 0));
    if (item == LOSS_NOTICE) {
      if (lost == NULL) {
        continue;
      }
      *lost = TRUE;
      break;
    }
    if (item == NULL || item == FLUSH_SENTINEL) {
      break;
    }
    g_queue_push_head(&held, item);
    found = buffer_has_picture(self->frame_format, item);
  }

  /* It only counts in time and on the queue create() reads. The lock keeps a flush
   * from coming between that look and the units going back. */
  found = found && !deadline_passed(cutoff);
  GST_OBJECT_LOCK(self);
  found = found && queue == self->frame_queue && !g_atomic_int_get(&self->flushing);
  while (found && !g_queue_is_empty(&held)) {
    g_async_queue_push_front(queue, g_queue_pop_head(&held));
  }
  GST_OBJECT_UNLOCK(self);

  g_queue_clear_full(&held, release_frame);
  return found;
}

/* EMPIRICAL readiness. libuvc offers no way to ask whether a streaming endpoint
 * is live, and a successful uvc_start_streaming() provably lies about it: a
 * reopen issued too soon after a port reset returns OK from both uvc_open() and
 * uvc_start_streaming() and then delivers nothing, which is indistinguishable
 * from the wedge the reset was meant to clear. A DELIVERED PICTURE is the only
 * trustworthy signal: the feeder queues other units too, and a camera can send
 * those without ever sending video. Wait for one until `end`, accept it until
 * `cutoff`, and leave it for create(), behind whatever came before it, so that proving
 * recovery costs no video and changes no order. A flush that starts and ends meanwhile
 * does not end the wait; a loss notice ends it only for a caller that passes `lost`. */
static gboolean gst_libuvc_h264_src_await_first_picture(GstLibuvcH264Src *self,
    gint64 end, gint64 cutoff, gboolean *lost) {
  gboolean found = FALSE;

  while (!found && !(lost && *lost) && !g_atomic_int_get(&self->flushing)
         && !deadline_passed(cutoff)) {
    g_autoptr(GAsyncQueue) queue = ref_frame_queue(self);
    found = gst_libuvc_h264_src_find_picture(self, queue, end, cutoff, lost);
    if (deadline_passed(end)) {
      break;
    }
  }
  return found;
}

static gboolean gst_libuvc_h264_src_settle_until_frame(
    GstLibuvcH264Src *self, const GstLibuvcDeviceSelector *selector,
    gint64 deadline, gint64 started, gint *attempt);

static GstLibuvcDeepRecoveryHook gst_libuvc_deep_recovery_hook = NULL;

void gst_libuvc_h264_src_set_deep_recovery_hook(
    GstLibuvcDeepRecoveryHook hook) {
  gst_libuvc_deep_recovery_hook = hook;
}

/* Resolve the sysfs paths of the device this element currently holds. Called
 * while the handle is still LIVE, because the state this exists to escalate out
 * of - a reset the device never came back from - destroys the device directory
 * the port would otherwise be resolved through. */
static void gst_libuvc_h264_src_capture_recovery_target(
    GstLibuvcH264Src *self) {
  usb_recovery_target_clear(&self->recovery_target);
  if (self->uvc_dev == NULL) {
    return;
  }

  guint8 bus = uvc_get_bus_number(self->uvc_dev);
  guint8 address = uvc_get_device_address(self->uvc_dev);
  if (!usb_recovery_target_capture("/sys", bus, address,
                                   &self->recovery_target)) {
    GST_DEBUG_OBJECT(self,
        "Deep recovery: no sysfs target for bus %u address %u; the escalation "
        "will report no-target if it is ever reached", bus, address);
  }
}

/* The rung BELOW the port reset, reached only once both the reset AND every
 * reopen inside the budget have failed. Opt-in, at most once per session,
 * and it never decides for itself that it recovered anything: the caller still
 * has to see a delivered frame. */
static gboolean gst_libuvc_h264_src_deep_recovery(GstLibuvcH264Src *self) {
  gboolean enabled;
  GST_OBJECT_LOCK(self);
  enabled = self->deep_port_recovery;
  GST_OBJECT_UNLOCK(self);

  if (!enabled || self->deep_recovery_used) {
    return FALSE;
  }
  self->deep_recovery_used = TRUE;

  UsbDeepRecoveryOutcome outcome;
  if (gst_libuvc_deep_recovery_hook != NULL) {
    outcome = gst_libuvc_deep_recovery_hook(self);
  } else {
    outcome = usb_deep_recovery_run(&self->recovery_target,
                                   DEEP_RECOVERY_PORT_HOLD_MS);
  }

  gboolean acted = outcome == USB_DEEP_RECOVERY_DEVICE_REPROBED
      || outcome == USB_DEEP_RECOVERY_PORT_CYCLED;
  if (acted) {
    GST_WARNING_OBJECT(self,
        "Deep recovery: %s. This is a LOGICAL re-probe of the USB port state, "
        "not a proven VBUS power removal",
        usb_deep_recovery_outcome_name(outcome));
  } else {
    GST_WARNING_OBJECT(self, "Deep recovery did not run: %s",
                       usb_deep_recovery_outcome_name(outcome));
  }
  return acted;
}

/* Recover a WEDGED device: still enumerated, still answering every control
 * transfer, delivering nothing. ONE USB port reset per silence episode (the
 * one-shot the caller arms), then a READINESS-DRIVEN return to streaming.
 *
 * The reset is the only part with a fixed shape. Everything after it is
 * measured against the device rather than against a clock: poll until it
 * re-enumerates, reopen, restart, and then require an ACTUAL frame. If the
 * reopen came too early - clean start, no video - tear it down and try again
 * while the budget lasts. The recovery therefore ends the moment frames are
 * really flowing, which on a fast device is far sooner than any fixed settle
 * would have allowed, and on a slow one is still correct.
 *
 * `reset-settle-max-ms` bounds THIS loop - the polling, the reopen retries and
 * the frame wait - so an unrecoverable device costs a bounded number of attempts
 * and then fails through to the usual disconnect error. It does NOT bound the
 * teardown between attempts: uvc_stop_streaming() joins the callback thread and
 * uvc_close() talks to a device that may have just been reset away, both
 * synchronously and with no way to interrupt them. MEASURED: 21880 ms and
 * 21893 ms total against an 8000 ms budget, on two independent runs. Making that
 * real needs a non-blocking teardown, which is a separate change.
 *
 * The port reset itself is never repeated here: retries are reopens only, so
 * the one-shot guarantee the caller relies on is preserved exactly. */
static gboolean gst_libuvc_h264_src_recover_wedged_device(
    GstLibuvcH264Src *self) {
  GstLibuvcDeviceSelector selector = {0};
  const gchar *parse_err = NULL;
  g_autofree gchar *index = selection_snapshot(self);
  if (!gst_libuvc_h264_src_parse_selector(index, &selector, &parse_err)) {
    GST_ERROR_OBJECT(self, "Wedge recovery: invalid index \"%s\": %s",
                     index ? index : "(null)", parse_err);
    return FALSE;
  }

  if (selector.type != UVC_SEL_BUS_ADDR)
    gst_libuvc_h264_src_capture_recovery_target(self);

  // The reset may move the camera, so no command may go out on what is known now.
  gst_libuvc_h264_src_ptz_withdraw(self);
  if (!gst_libuvc_h264_src_reset_silent_device(self)) {
    return FALSE;
  }

  guint budget_ms;
  GST_OBJECT_LOCK(self);
  budget_ms = self->reset_settle_max_ms;
  GST_OBJECT_UNLOCK(self);

  gint64 started = g_get_monotonic_time();
  gint64 deadline = started + (gint64) budget_ms * G_TIME_SPAN_MILLISECOND;

  // The reset invalidated the open handle; drop it before re-enumerating.
  gst_libuvc_h264_src_teardown_handle(self);
  gst_libuvc_h264_src_drain_queue(self);

  // ...and the libuvc context with it. MEASURED on hardware: after a real port
  // reset the device re-enumerates, and the context that was open ACROSS that
  // reset can no longer open it - a freshly started process was streaming again
  // 14.4 s in while this element, still holding its original context, could not
  // reopen the device at all inside a 30 s budget. Re-initialising is what makes
  // the recovery equivalent to the fresh process that demonstrably works. If the
  // re-init fails there is nothing left to enumerate with, so give up here.
  uvc_exit(self->uvc_ctx);
  self->uvc_ctx = NULL;
  if (uvc_init(&self->uvc_ctx, NULL) < 0) {
    self->uvc_ctx = NULL;
    GST_WARNING_OBJECT(self, "Wedge recovery: could not re-init libuvc");
    return FALSE;
  }

  gint attempt = 0;
  if (gst_libuvc_h264_src_settle_until_frame(self, &selector, deadline, started,
                                             &attempt)) {
    return TRUE;
  }

  // Everything above - one port reset, then every reopen the budget allowed -
  // has failed. `deep-port-recovery` opts into ONE further escalation from
  // here, and only from here: it is the rung below a reset that did not take,
  // never a substitute for one. A flush outranks it, and so does the one-shot.
  /* A physical port reprobe could act on a new occupant of the old port. */
  /* A timed-out open still owns the context and may be claiming the port. */
  if (self->uvc_ctx && selector.type != UVC_SEL_BUS_ADDR && !g_atomic_int_get(&self->flushing)
      && gst_libuvc_h264_src_deep_recovery(self)) {
    // Same reasoning as the post-reset re-init above: the escalation puts the
    // device through another re-enumeration, so the context must not straddle
    // it either.
    uvc_exit(self->uvc_ctx);
    self->uvc_ctx = NULL;
    if (uvc_init(&self->uvc_ctx, NULL) < 0) {
      self->uvc_ctx = NULL;
      GST_WARNING_OBJECT(self,
          "Deep recovery: could not re-init libuvc afterwards");
      return FALSE;
    }

    // A second budget, deliberately: the first one is already spent, and an
    // escalation with no time to prove itself would be theatre. It doubles the
    // worst case, which is why the whole rung is opt-in.
    gint64 second_deadline = g_get_monotonic_time()
        + (gint64) budget_ms * G_TIME_SPAN_MILLISECOND;
    if (gst_libuvc_h264_src_settle_until_frame(self, &selector, second_deadline,
                                               started, &attempt)) {
      return TRUE;
    }
  }

  GST_WARNING_OBJECT(self,
      "Wedge recovery gave up after %" G_GINT64_FORMAT " ms (budget %u ms, "
      "%d reopen attempt(s)); the device never delivered a frame. An overrun "
      "past the budget is one synchronous libuvc call that was already in "
      "flight when the budget expired",
      (g_get_monotonic_time() - started) / G_TIME_SPAN_MILLISECOND, budget_ms,
      attempt);
  return FALSE;
}

/* Poll re-enumeration, reopen, and require a DELIVERED picture, until `deadline`.
 * Split out of the recovery so the post-escalation retry proves recovery by
 * exactly the same standard as the first pass - a successful
 * uvc_start_streaming() is not evidence, only a picture in time is. */
static gboolean gst_libuvc_h264_src_settle_until_frame(
    GstLibuvcH264Src *self, const GstLibuvcDeviceSelector *selector,
    gint64 deadline, gint64 started, gint *attempt) {
  guint retry_ms = RESET_POLL_INITIAL_MS;
  while (!g_atomic_int_get(&self->flushing)
         && !deadline_passed(deadline)) {
    gboolean gone = FALSE;
    if (!gst_libuvc_h264_src_reopen_once(self, selector, deadline, &gone)) {
      if (gone) {
        GST_WARNING_OBJECT(self,
            "Wedge recovery: USB address absent or lookup unfinished; a fresh Start is required");
        break;
      }
      // MEASURED on hardware: the first reopen after a real port reset routinely
      // fails - the device is listed again but still refuses uvc_open() or the
      // format negotiation while it finishes coming back. Inside the budget that
      // is a device in transit, NOT a verdict, so back off and try again. Ending
      // the recovery here would make the budget meaningless: it once gave up
      // after 6.9 s of a 30 s budget on a single failed reopen.
      GST_DEBUG_OBJECT(self,
          "Wedge recovery: device not reopenable yet; retrying in %u ms",
          retry_ms);
      if (!gst_libuvc_h264_src_interruptible_wait(self, end_of_wait(deadline,
              (gint64) retry_ms * G_TIME_SPAN_MILLISECOND))) {
        break;
      }
      retry_ms = MIN(retry_ms * 2, (guint) RESET_POLL_MAX_MS);
      continue;
    }
    (*attempt)++;

    // Each reopen keeps its second even if it reports a loss, so a camera that fails
    // at once still costs one reopen per second of the budget, not one per failure.
    if (gst_libuvc_h264_src_await_first_picture(self,
            end_of_wait(deadline, TIMEOUT_DURATION), deadline, NULL)) {
      GST_INFO_OBJECT(self,
          "Wedge recovery: frames advancing again %" G_GINT64_FORMAT
          " ms after the port reset (reopen attempt %d)",
          (g_get_monotonic_time() - started) / G_TIME_SPAN_MILLISECOND,
          *attempt);
      return TRUE;
    }

    // Started clean and delivered nothing, so the device is not back yet. Tear
    // the handle down and try again rather than trusting the successful start.
    GST_DEBUG_OBJECT(self,
        "Wedge recovery: reopen attempt %d started but delivered no frame",
        *attempt);
    gst_libuvc_h264_src_teardown_handle(self);
    gst_libuvc_h264_src_drain_queue(self);
  }

  return FALSE;
}

static GstFlowReturn gst_libuvc_h264_src_create(GstPushSrc *src, GstBuffer **buf) {
  GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(src);
  uvc_error_t res;

  if (!self->streaming) {
    // Playing again after recovery gave up gets here without a camera.
    if (!self->ctrl_accepted) {
      gst_libuvc_h264_src_post_error(GST_ELEMENT(self), UVC_ERROR_NO_DEVICE,
          "starting UVC stream");
      return GST_FLOW_ERROR;
    }

    GST_OBJECT_LOCK(self);
    reset_clock_locked(self);
    GST_OBJECT_UNLOCK(self);

    self->streaming = TRUE;

    // Apply the opt-in transfer-buffers override right before streaming starts
    // (the fork rejects it mid-stream); unset leaves libuvc's default count
    // unchanged (Task 11).
    gst_libuvc_h264_src_apply_transfer_buffers(self);

    // Start streaming
    res = gst_libuvc_h264_src_start_stream(self, 0);
    if (res < 0) {
      self->streaming = FALSE;
      gst_libuvc_h264_src_post_error(GST_ELEMENT(self), res,
          "starting UVC stream");
      return GST_FLOW_ERROR;
    }
    gst_libuvc_h264_src_record_payload(self);
  }

  // Bounded wait so unlock() can interrupt a stalled capture: the timeout is a
  // backstop for a silent source, while unlock()'s sentinel wakes us at once.
  while (TRUE) {
    // A reconnect attempt stays open until a picture goes out, also across a flush: the
    // camera owes one within the time that a disconnect takes to notice. Nothing else
    // ends the silence, so nothing else goes out before that picture is there. A loss
    // notice ends the wait for it at once.
    gboolean silent = FALSE, lost = FALSE;
    if (self->reconnect_attempts > 0) {
      gint64 end = end_of_wait(0, (gint64) DISCONNECT_TIMEOUT_COUNT * TIMEOUT_DURATION);
      silent = !gst_libuvc_h264_src_await_first_picture(self, end, end, &lost);
    }

    g_autoptr(GAsyncQueue) queue = ref_frame_queue(self);
    gpointer item = silent ? NULL : g_async_queue_timeout_pop(queue, TIMEOUT_DURATION);
    if (item == LOSS_NOTICE) {
      lost = TRUE;
      item = NULL;
    }
    // Look first, then check for a flush: one that comes meanwhile takes the picture.
    gboolean picture = (self->reconnect_attempts > 0 || self->reset_recovery_used) && item != NULL
        && item != FLUSH_SENTINEL && buffer_has_picture(self->frame_format, item);

    if (queue_flushed(self, queue)) {
      if (item != NULL && item != FLUSH_SENTINEL) {
        gst_buffer_unref(item);
      }
      return GST_FLOW_FLUSHING;
    }

    if (item == NULL) {
      // A pop timeout or libuvc's loss notice. A notice starts the recovery below
      // at once. Without one, sustained silence is how a disconnect is detected:
      // count consecutive timeouts; a single gap is tolerated, but
      // DISCONNECT_TIMEOUT_COUNT in a row means the device is gone. Pictures held
      // back after a loss are no silence: the camera did send them.
      if (g_atomic_int_compare_and_exchange(&self->pictures_held, TRUE, FALSE) &&
          !silent && !lost) {
        self->consecutive_timeouts = 0;
        continue;
      }
      if (!silent && !lost && ++self->consecutive_timeouts < DISCONNECT_TIMEOUT_COUNT) {
        continue;
      }

      if (lost) {
        GST_WARNING_OBJECT(self, "libuvc reported the stream lost");
      } else {
        GST_WARNING_OBJECT(self, "Device silent for %d s, assuming disconnect",
                           DISCONNECT_TIMEOUT_COUNT);
      }

      // Sample once per loss. A later change does not cancel a running recovery.
      if (g_atomic_int_get(&self->reconnect_enabled)) {
        if (gst_libuvc_h264_src_climb_ladder(self, &self->reconnect_attempts)) {
          self->consecutive_timeouts = 0;
          continue;
        }
      } else if (!self->reset_recovery_used) {
        gboolean auto_port_reset;
        GST_OBJECT_LOCK(self);
        auto_port_reset = self->auto_port_reset;
        GST_OBJECT_UNLOCK(self);
        if (!auto_port_reset) {
          GST_INFO_OBJECT(self,
                          "Automatic USB port reset disabled; using normal "
                          "disconnect handling");
        } else {
        // Sustained silence has TWO indistinguishable causes from here: the
        // device was unplugged, or it is still present but WEDGED (see
        // gst_libuvc_h264_src_reset_silent_device). With reconnect off we still
        // owe the wedged case ONE port reset plus a single reopen, because
        // "the device was removed" is factually wrong for a device that is still
        // on the bus — and a reset is the only thing that recovers it. This
        // cannot mask a real disconnect: an unplugged device fails the reset, or
        // its exact USB address is missing right after it. Only another selector
        // waits the budget out, as a new address can match it. Deliberately ONE
        // NOT the opt-in path's retry ladder: `reconnect` stays the property
        // that buys 1/2/4/8/16 s. The recovery below is bounded by TIME
        // (`reset-settle-max-ms`) and ends on delivered frames, not attempts.
        self->reset_recovery_used = TRUE;
        self->frames_since_reset = 0;
        if (gst_libuvc_h264_src_recover_wedged_device(self)) {
          GST_INFO_OBJECT(self, "Recovered a wedged device via USB port reset");
          self->consecutive_timeouts = 0;
          continue;
        }
        }
      }

      // A flush raced in during the reconnect backoff: honour it over the error.
      if (g_atomic_int_get(&self->flushing)) {
        return GST_FLOW_FLUSHING;
      }

      gst_libuvc_h264_src_post_disconnect_error(GST_ELEMENT(self));
      return GST_FLOW_ERROR;
    }

    if (item == FLUSH_SENTINEL) {
      // A stale sentinel from a finished flush: not silence, so reset the
      // disconnect counter and keep waiting.
      self->consecutive_timeouts = 0;
      continue;
    }

    // A real frame arrived: silence is broken. Re-arm the one-shot reset only
    // once the device has PROVEN it recovered, so a LATER wedge is recoverable
    // (without this the recovery would fire at most once per session) but a
    // device that emits one frame and re-wedges cannot reset the port forever.
    self->consecutive_timeouts = 0;
    g_atomic_int_set(&self->pictures_held, FALSE);
    if (self->reset_recovery_used && picture) {
      guint rearm_frames;
      GST_OBJECT_LOCK(self);
      rearm_frames = self->reset_rearm_frames;
      GST_OBJECT_UNLOCK(self);
      if (++self->frames_since_reset >= rearm_frames) {
        self->reset_recovery_used = FALSE;
      }
    }
    if (self->reconnect_attempts > 0 && picture) {
      GST_INFO_OBJECT(self, "Reconnect succeeded on attempt %d", self->reconnect_attempts);
      // Writing that line can block, and a flush meanwhile takes the picture. So this
      // check comes last: nothing that can wait may stand between it and the return.
      if (queue_flushed(self, queue)) {
        gst_buffer_unref(item);
        return GST_FLOW_FLUSHING;
      }
      self->reconnect_attempts = 0;
    }
    *buf = item;
    return GST_FLOW_OK;
  }
}

static void gst_libuvc_h264_src_finalize(GObject *object) {
    GstLibuvcH264Src *self = GST_LIBUVC_H264_SRC(object);

    GST_DEBUG_OBJECT(self, "Finalizing libuvc source");

    // Force cleanup
    gst_libuvc_h264_src_stop(GST_BASE_SRC(self));
    g_free(self->header_index);

    if (self->index) {
        g_free(self->index);
        self->index = NULL;
    }

    gst_caps_replace(&self->deliverable_caps, NULL);

    // stop() above already released the bound path; free the configured one.
    g_free(self->control_socket_path);

    g_async_queue_unref(self->frame_queue);

    // Sole clear point for control_mutex (paired with g_mutex_init in init): the
    // control thread was already joined by stop() above, so this is race-free.
    g_mutex_clear(&self->control_mutex);
    g_cond_clear(&self->reconnect_cond);
    g_mutex_clear(&self->reconnect_lock);

    GST_DEBUG_OBJECT(self, "Libuvc source finalized");

    G_OBJECT_CLASS(gst_libuvc_h264_src_parent_class)->finalize(object);
}

static gboolean plugin_init(GstPlugin *plugin) {
    if (!gst_element_register(plugin, "libuvcsrc", GST_RANK_NONE, GST_TYPE_LIBUVC_H264_SRC))
      return FALSE;
    if (!gst_element_register(plugin, "libuvch26xsrc", GST_RANK_NONE, GST_TYPE_LIBUVC_H264_SRC))
      return FALSE;
    return gst_element_register(plugin, "libuvch264src", GST_RANK_NONE, GST_TYPE_LIBUVC_H264_SRC);
}

#define PACKAGE "libuvch264src"
#define VERSION "1.0"
GST_PLUGIN_DEFINE(
    GST_VERSION_MAJOR,
    GST_VERSION_MINOR,
    libuvch264src,
    "UVC H264 / H265 Source Plugin",
    plugin_init,
    VERSION,
    "LGPL",
    "CeraLive",
    "https://github.com/CERALIVE/gstlibuvcsrc"
)
