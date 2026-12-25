#ifndef GST_LIBUVC_H264_SRC_INTERNAL_H
#define GST_LIBUVC_H264_SRC_INTERNAL_H

#include <sys/types.h>
#include <glib.h>
#include <gst/gst.h>
#include <gst/base/gstpushsrc.h>
#include <libuvc/libuvc.h>
#include "gstlibuvch264src.h"
#include "usb_port_recovery.h"

G_BEGIN_DECLS

/* Debug category is defined (non-static) in gstlibuvch264src.c and referenced
 * by every translation unit of this element. Declared extern here so the split
 * modules share the single category created by GST_DEBUG_CATEGORY_INIT. */
GST_DEBUG_CATEGORY_EXTERN(gst_libuvc_h264_src_debug);
#define GST_CAT_DEFAULT gst_libuvc_h264_src_debug

typedef enum {
  GST_LIBUVC_PTZ_PAN,
  GST_LIBUVC_PTZ_TILT,
  GST_LIBUVC_PTZ_ZOOM,
  GST_LIBUVC_PTZ_AXES
} GstLibuvcPtzAxis;

/* One axis. cur is the last position the camera reported or accepted, and stays
 * readable when its handle is gone. ranged and known say whether the CURRENT
 * handle has answered for the rest and for cur. */
typedef struct {
  gint min, max, cur;
  gboolean supported, ranged, known;
} GstLibuvcPtzState;

typedef struct {
  gint type; /* nal_unit_type_t */
  gsize len;     /* without the zeros that came behind it */
  gsize padding; /* how many of those go out with it */
  guint8 bytes[SPSPPSBUFSZ];
} GstLibuvcHeader;

/* Parameter sets that came since the last picture went out: the latest of each type, in
 * the order they came. Copies, because the camera's memory ends with the callback. */
typedef struct {
  GstLibuvcHeader set[3];
  guint count;
  gboolean refused; /* one was broken, so this is not a whole update */
  gboolean mixed;   /* two different ones of a type: to send on, not to save */
} GstLibuvcHeaderUpdate;

static inline void clear_header_update(GstLibuvcHeaderUpdate *update) {
  update->count = 0;
  update->refused = update->mixed = FALSE;
}

struct _GstLibuvcH264Src {
  GstPushSrc parent_instance;
  gchar* index;
  uvc_context_t *uvc_ctx;
  uvc_device_t *uvc_dev;
  uvc_device_handle_t *uvc_devh;
  gboolean exact_bus_session;
  gchar *opened_index; /* Selector used to open the handle, not the next request. */
  uvc_stream_ctrl_t uvc_ctrl;
  enum uvc_frame_format frame_format;
  gint negotiated_width;
  gint negotiated_height;
  /* The camera negotiation read for its quirk row, 0 when unreadable. A reopen keeps
   * it, so choosing a built-in header never reads a descriptor again. */
  guint16 negotiated_vid;
  guint16 negotiated_pid;
  /* The frame interval in force, in 100 ns units, and the whole part of its rate, which
   * is all that libuvc's whole-rate call takes. Kept so that a reopen can ask for the
   * same mode again. The rate as the caps publish it picks the built-in header. All
   * change together when the camera answers with another rate. */
  guint32 negotiated_interval;
  gint negotiated_framerate;
  gint negotiated_rate_num;
  gint negotiated_rate_den;
  /* The post-quirk mode ladder negotiate() last selected from, published
   * read-only as "deliverable-caps". Guarded by the GST_OBJECT lock because a
   * consumer reads it from a different thread than negotiate() writes it. */
  GstCaps *deliverable_caps;
  /* Publish the replacement atomically across flush threads. The object
     lock still protects loading the pointer and taking a reference together. */
  _Atomic(GAsyncQueue *) frame_queue;
  gboolean streaming;
  gint flushing; /* atomic: set by unlock(), checked by create() to bail out */
  /* Sustained-silence disconnect detection + opt-in reconnect (Task 18). A loss
   * libuvc reports ends the wait at once; one it cannot see goes silent, so
   * create() also infers a disconnect after DISCONNECT_TIMEOUT_COUNT consecutive
   * 1s timeouts. Reset in start() and whenever a real frame arrives. */
  gint consecutive_timeouts;
  gboolean reconnect_enabled; /* PROP_RECONNECT: opt-in in-element auto-reconnect */
  /* Attempts used since create() last handed on a picture. It survives a flush, which
   * proves nothing about the camera. Only create() and start() touch it. */
  gint reconnect_attempts;
  /* One-shot USB port-reset recovery for a WEDGED device: enumerated, answering
   * every control transfer, yet delivering no payload on the streaming endpoint.
   * Close/reopen and a kernel-driver reattach both leave it wedged; only a port
   * reset clears it. Armed in start(), consumed once per silence episode, and
   * re-armed once the configured number of pictures has been delivered.
   * See gst_libuvc_h264_src_reset_silent_device(). */
  gboolean reset_recovery_used;
  /* Pictures delivered since the last port reset, counted until re-arm.
   * The default threshold keeps a device that re-wedges after one picture
   * from resetting the port forever. */
  guint frames_since_reset;
  /* Interruptible reconnect backoff (Task 7). The backoff between retries parks
   * in g_cond_wait_until() on reconnect_cond; unlock() sets flushing and
   * broadcasts the cond so a state change to NULL/PAUSED tears the element down
   * promptly instead of waiting out the full (up to 16 s) backoff window.
   * Initialised in init(), cleared in finalize(). */
  GMutex reconnect_lock;
  GCond reconnect_cond;
  /* Opt-in USB payload override (Task 12, gated on bmaxpayload-analysis.md).
   * max_payload is the REQUESTED value (PROP_MAX_PAYLOAD); 0 is the sentinel
   * "use the device-negotiated value" that leaves negotiation byte-for-byte
   * unchanged. max_payload_effective is the value actually committed to the
   * device after negotiation - the device-negotiated value on a graceful
   * fallback - and is what a property read-back reports (mirrors how
   * control-socket-path is read back after PAUSED). It belongs to the open
   * handle: 0 (report the request) until a stream starts on it, and again once
   * it closes. Both are guarded by GST_OBJECT_LOCK so the
   * set/get-property app thread and the negotiate/reconnect streaming thread
   * form a proper happens-before. */
  guint max_payload;
  guint max_payload_effective;
  /* uvc_ctrl carries sizes the camera did not choose: a max-payload it accepted, or the
   * room its quirk row asks for. Set together with uvc_ctrl on the streaming thread; a
   * failed start asks it whether a clean retry helps. */
  gboolean max_payload_hinted;
  /* Whether the camera sends pictures when started with the room of its quirk row. One
   * picture settles it until the next start(). Streaming thread only. */
  enum {
    RAISED_SIZES_UNTRIED, /* no start with them succeeded */
    RAISED_SIZES_WAITING, /* this stream has them, and no picture has come yet */
    RAISED_SIZES_SILENT,  /* that stream ended without a picture: do not raise again */
    RAISED_SIZES_WORK,    /* a picture came with them: raise at every reopen */
  } raised_sizes;
  /* The handle that is open now accepted uvc_ctrl. Nothing starts without this. */
  gboolean ctrl_accepted;
  /* Opt-in USB transfer-buffer count override (Task 11, fork A2
   * uvc_set_transfer_buffers). transfer_buffers is the REQUESTED value
   * (PROP_TRANSFER_BUFFERS); 0 is the sentinel "leave libuvc's default count
   * unchanged" that never touches the fork API. transfer_buffers_effective is the
   * clamped value actually applied to the device handle and is what a read-back
   * reports until that handle closes; 0 when nothing was applied to it. Both are
   * guarded by GST_OBJECT_LOCK, mirroring max_payload. */
  guint transfer_buffers;
  guint transfer_buffers_effective;
  /* Bounds of the readiness-based wedged-device recovery (Task 14).
   * reset_settle_max_ms (PROP_RESET_SETTLE_MAX_MS) caps the whole
   * reset-to-advancing-frames attempt; reset_rearm_frames
   * (PROP_RESET_REARM_FRAMES) is the delivered-frame proof the one-shot needs
   * before it re-arms. Both are guarded by GST_OBJECT_LOCK, mirroring
   * max_payload: the app thread writes them, the streaming thread reads them. */
  guint reset_settle_max_ms;
  guint reset_rearm_frames;
  gboolean auto_port_reset;
  /* Opt-in escalation BELOW the port reset (Task 11). A port reset can leave a
   * device that never re-enumerates - `error -71` four times, then `unable to
   * enumerate USB device` - at which point the reset rung has nothing left to
   * reset. deep_port_recovery (PROP_DEEP_PORT_RECOVERY, guarded by
   * GST_OBJECT_LOCK like the bounds above) opts into one sysfs escalation after
   * the reset-and-reopen cycle has already failed; deep_recovery_used is its
   * one-shot, re-armed on the same delivered-frame proof as the reset's.
   *
   * recovery_target is resolved from sysfs while the device is still OPEN,
   * because after a failed re-enumeration there is no device directory left to
   * resolve a port from. It is owned here and cleared in stop(). */
  gboolean deep_port_recovery;
  gboolean deep_recovery_used;
  UsbRecoveryTarget recovery_target;
  GstClock *clock;
  guint64 clock_generation; /* Object lock, like clock, base_time and prev_pts. */
  GstClockTime base_time;
  GstClockTime prev_pts;
  /* Nominal frame interval (1/fps in ns) of the caps framerate. Set with the caps, and
   * again only with new caps before a reopened camera starts (Option B
   * stamps PTS = arrival running-time directly, with no interval estimator); read
   * by the LATENCY query and stamped as GST_BUFFER_DURATION (always the nominal
   * caps interval, never an inter-arrival delta). */
  gint64 frame_interval; // in ns
  /* Monotonic per-session output counter for GST_BUFFER_OFFSET. Reset in
   * start(); only touched on the feeder thread. */
  guint64 frame_offset;
  gboolean had_idr;
  /* Monotonic time until which the first IDR has to bring the camera's own header: the
   * camera last ran at another picture size and can still send pictures of that. 0 if it
   * did not. Set before each start, then only read by the feeder. */
  gint64 resize_deadline;
  gboolean send_sps_pps;
  /* Kept from one delivery to the next. Guarded by GST_OBJECT_LOCK, because a flush drops
   * it while the feeder runs. */
  GstLibuvcHeaderUpdate pending;
  /* The rest of the header state belongs to the feeder thread while that runs. Outdated:
   * a picture went out with other sets than the saved ones, so these are not put in front
   * of any more until a whole update replaces them or a new stream starts. */
  gboolean saved_outdated;
  guint32 last_sequence;
  guint header_warnings; /* one bit per reason, for this stream */
  gint vps_length;
  gint sps_length;
  gint pps_length;
  unsigned char vps[SPSPPSBUFSZ];
  unsigned char sps[SPSPPSBUFSZ];
  unsigned char pps[SPSPPSBUFSZ];
  
  // Control socket additions. Opt-in (M9): enabled and path are the properties'
  // request for the NEXT start (NULL path: automatic). control_bound_path is where
  // the running socket is, from a successful bind until stop, whatever happens to
  // the request meanwhile. All three are guarded by GST_OBJECT_LOCK.
  gboolean control_socket_enabled;
  gchar* control_socket_path;
  gchar* control_bound_path;
  // Only start/stop use the bound device, inode and automatic name number.
  dev_t control_bound_dev; // the node bind() created; stop() removes nothing else
  ino_t control_bound_ino;
  gint control_auto_id; // number in the automatic name, -1 before the first
  gint control_socket;
  gint control_wake; // eventfd: stop() signals it to end every control wait
  gpointer control_thread;
  gboolean control_running;
  GMutex control_mutex;

  // PTZ state, guarded by GST_OBJECT_LOCK, which is never held across a transfer.
  // control_mutex is held while one axis is moved, including its transfers, and is
  // always taken first. ptz_devh is the handle commands may use, NULL while there
  // is none: taking it away and then control_mutex leaves the handle unused.
  uvc_device_handle_t *ptz_devh;
  GstLibuvcPtzState ptz[GST_LIBUVC_PTZ_AXES];
  guint cache_warnings; /* Atomic, one bit per reason for this instance. */
  /* Held sets survive stop, independently of the next open and caps probe. */
  gchar *header_index;
  enum uvc_frame_format header_format;
  gint header_width, header_height;
  gboolean have_headers; /* loaded or confirmed live, not just built-in defaults */
  gint64 retry_save_at; /* feeder only; zero after successful publication */
};

/* Caller holds GST_OBJECT_LOCK. Even the same clock can have a new base. */
static inline void reset_clock_locked(GstLibuvcH264Src *self) {
  self->clock_generation++;
  self->base_time = G_MAXUINT64;
  self->prev_pts = G_MAXUINT64;
}

/* Test seam for the reconnect backoff (Task 7). A hook is invoked at the start
 * of every backoff interval with the attempt index and the nominal backoff
 * seconds, and returns the microseconds to actually wait; returning 0 collapses
 * the wall-clock wait so a test never sleeps the full 1+2+4+8+16 s. A NULL hook
 * (production default) waits the full nominal backoff. The hook also lets a test
 * record the interval sequence to assert the exponential 1,2,4,8,16 s schedule. */
typedef gint64 (*GstLibuvcReconnectBackoffHook)(GstLibuvcH264Src *self,
                                                gint attempt, guint backoff_s);
void gst_libuvc_h264_src_set_reconnect_backoff_hook(
    GstLibuvcReconnectBackoffHook hook);

/* One climb of a fresh backoff ladder, as far as the first reopen that starts
 * streaming. create() stays on its ladder until that reopen delivers a picture. */
gboolean gst_libuvc_h264_src_reconnect(GstLibuvcH264Src *self);

/* Test seam for the USB port reset, mirroring the backoff hook above: a test
 * cannot reset a real port, and the mock libusb has no port to reset. The hook
 * returns the libusb status the element should act on. A NULL hook (production
 * default) calls libusb_reset_device() on the live handle. */
typedef gint (*GstLibuvcResetDeviceHook)(GstLibuvcH264Src *self);
void gst_libuvc_h264_src_set_reset_device_hook(GstLibuvcResetDeviceHook hook);

/* Test seam for the post-reset readiness poll, mirroring the backoff hook. It
 * is invoked once per re-enumeration poll interval with the attempt index and
 * the nominal micro-backoff milliseconds, and returns the microseconds to
 * actually wait; returning 0 collapses the wall-clock wait so a test never
 * sleeps out the settle budget. A NULL hook (production default) waits the
 * nominal interval. It also lets a test record the interval sequence and change
 * what the device does mid-poll, which is the only way to prove the poll - and
 * not a fixed sleep - is what ends the wait. */
typedef gint64 (*GstLibuvcResetPollHook)(GstLibuvcH264Src *self, gint attempt,
                                         guint interval_ms);
void gst_libuvc_h264_src_set_reset_poll_hook(GstLibuvcResetPollHook hook);

gboolean gst_libuvc_h264_src_reset_silent_device(GstLibuvcH264Src *self);

/* Test seam for the deep-recovery rung, mirroring the reset hook. The real rung
 * writes root-only USB sysfs attributes, which a test host neither has nor
 * should have; the hook reports the outcome the element must act on and lets a
 * test assert WHEN in the ladder the rung fired. A NULL hook (production
 * default) resolves the captured target and performs the real writes. */
typedef UsbDeepRecoveryOutcome (*GstLibuvcDeepRecoveryHook)(
    GstLibuvcH264Src *self);
void gst_libuvc_h264_src_set_deep_recovery_hook(GstLibuvcDeepRecoveryHook hook);

G_END_DECLS

#endif /* GST_LIBUVC_H264_SRC_INTERNAL_H */
