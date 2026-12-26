/* Test-only mock of the libuvc API surface the libuvch264src element calls.
 *
 * This header declares ONLY the control knobs a functional test uses to inject
 * behavior into the mock. The libuvc functions themselves (uvc_init, uvc_open,
 * uvc_start_streaming, ...) keep their real prototypes from <libuvc/libuvc.h>;
 * the mock provides definitions for exactly the handful the element references
 * and nothing else (see mock_libuvc.c).
 *
 * Two equivalent ways to drive the mock:
 *   1. Programmatically, from a test linked against the mock object, via the
 *      mock_uvc_* setters below.
 *   2. Via environment variables, for a test that only dlopen()s the
 *      mock-backed plugin and never links the mock directly:
 *        MOCK_UVC_DEVICE_COUNT   integer, devices uvc_find_devices() exposes (default 1)
 *        MOCK_UVC_MAX_FRAMES     integer, frames the feeder delivers then stops (default 0 = until stop)
 *        MOCK_UVC_FRAME_FORMAT   "H264" | "H265" (default H264)
 *        MOCK_UVC_FRAME_MODE     "valid" | "oversized_sps" | "oversized_vps" | "disconnect" | "silent" (default valid)
 *        MOCK_UVC_MODES, MOCK_UVC_ANSWER  see mock_uvc_set_camera()
 *        MOCK_UVC_OPEN_FAIL_AFTER integer, succeed this many uvc_open() calls then fail the rest (default -1 = never)
 *   Environment variables, when present, win over the programmatic setters.
 */

#ifndef MOCK_LIBUVC_H
#define MOCK_LIBUVC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <libuvc/libuvc.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Behavior the frame feeder injects into the element's frame_callback. */
typedef enum {
  /* Well-formed access units: SPS + PPS + IDR with 4-byte start codes. */
  MOCK_UVC_FRAME_VALID = 0,
  /* An SPS NAL larger than SPSPPSBUFSZ (1024 B) to exercise the element's
   * fixed-size SPS/PPS copy buffers. For overflow-detection tests only. */
  MOCK_UVC_FRAME_OVERSIZED_SPS,
  /* An H.265 VPS NAL larger than SPSPPSBUFSZ (1024 B). Mirrors OVERSIZED_SPS for
   * the VPS copy path (frame_pipeline.c UNIT_VPS): the clamp must drop it with a
   * warning instead of overflowing self->vps[SPSPPSBUFSZ]. H.265-only; pair it
   * with MOCK_UVC_FRAME_FORMAT=H265. For overflow-detection tests only. */
  MOCK_UVC_FRAME_OVERSIZED_VPS,
  /* Simulated cable pull: the feeder stops delivering frames and goes silent.
   * Without UVC_STREAM_NOTIFY_LOSS real libuvc does NOT pass a NULL frame on
   * disconnect in callback mode - the callback simply stops being invoked
   * (spike verdict, Task 4). */
  MOCK_UVC_FRAME_DISCONNECT,
  /* Mid-GOP join: the feeder leads each stream with a few bare non-IDR slices
   * (no SPS/PPS/IDR) before the first IDR access unit. Lets a test prove the
   * element drops them until a fresh IDR, including across a stop/start cycle. */
  MOCK_UVC_FRAME_NONIDR_LEAD,
  /* The WEDGED device, modelled: uvc_open() and uvc_start_streaming() both
   * return success and the streaming endpoint then delivers NOTHING - not one
   * frame, ever. This is the MEASURED post-crash state a reopen meets too soon
   * after a port reset, and it is the only reason a successful start cannot be
   * trusted as proof of recovery. DISCONNECT cannot model it: that mode always
   * delivers at least one frame per stream before going quiet. */
  MOCK_UVC_FRAME_SILENT,
  /* A lost stream as libuvc reports it: max_frames frames (0 = none), then, only
   * if the stream was started with UVC_STREAM_NOTIFY_LOSS, the NULL frame(s) set
   * by mock_uvc_set_loss_notices(), then nothing. */
  MOCK_UVC_FRAME_LOST,
  /* Frames until Stop, then, with UVC_STREAM_NOTIFY_LOSS, one NULL frame before
   * the feeder exits: a report the callback thread had already taken when Stop
   * began, which Stop waits for when it joins that thread. */
  MOCK_UVC_FRAME_LOST_AT_STOP,
} mock_uvc_frame_mode_t;

/* Device-negotiated dwMaxPayloadTransferSize the mock reports from
 * uvc_get_stream_ctrl_format_size() (the value the element streams on when the
 * max-payload property is unset). A payload-tuning test sets a DIFFERENT value
 * via the property so the accepted/applied vs. rejected/fallback cases are
 * distinguishable from this baseline. */
#define MOCK_DEVICE_DEFAULT_PAYLOAD 16384u

/* How the mock's uvc_probe_stream_ctrl() answers a host-proposed
 * dwMaxPayloadTransferSize, modelling the device's SET_CUR+GET_CUR write-back. */
typedef enum {
  /* Device honors the request: GET_CUR echoes the host-proposed value back. */
  MOCK_UVC_PAYLOAD_ACCEPT = 0,
  /* Device refuses/clamps it: GET_CUR writes back MOCK_DEVICE_DEFAULT_PAYLOAD,
   * diverging from the request so the element must detect the mismatch and fall
   * back to the device-negotiated value. */
  MOCK_UVC_PAYLOAD_REJECT,
} mock_uvc_payload_mode_t;

/* How the mock's uvc_get_stream_ctrl_format_size() answers a probe.
 *
 * PROVISIONAL MODEL - to be validated against the Drill A board capture before
 * anything is built on top of it. What is MEASURED (192.168.78.131, 2026-07-30,
 * one probe vs two, same binary otherwise) is the OUTCOME and its DIRECTION:
 *
 *   1280x720@30  -> 1920x1080@30   1 probe: 3/3 FAIL    2 probes: 3/3 pass
 *   1920x1080@30 -> 3840x2160@60   1 probe: 20/20 FAIL  2 probes: 4/4 pass
 *   same mode again, or SMALLER    1 probe: pass
 *
 * 23/23 failures on a mode INCREASE, 0 otherwise. The MECHANISM behind that
 * direction-specificity is what stays provisional: libuvc SET_CURs the control
 * it wants, GET_CURs it back and rejects the mode when the readback disagrees
 * (_uvc_stream_params_negotiated, libuvc src/stream.c), and the Osmo answers the
 * first GET_CUR out of its previously committed mode - but a bFrameIndex
 * comparison alone would reject a DECREASE just as readily, and decreases
 * measurably pass. So this mock reproduces the measured asymmetry directly
 * rather than deriving it from an unproven mechanism, and deliberately does NOT
 * model a symmetric "always answer from the previous mode" device. */
typedef enum {
  /* Every probe succeeds on its first call - the historic behavior, and what
   * every pre-existing test in the suite sees. */
  MOCK_UVC_PROBE_HEALTHY = 0,
  /* The FIRST probe of a mode LARGER (by width x height x fps) than the mock's
   * tracked last-committed mode returns UVC_ERROR_INVALID_MODE; an immediate
   * second probe of that SAME mode succeeds and commits it. A request at or
   * below the committed mode succeeds first try. */
  MOCK_UVC_PROBE_STALE_READBACK,
} mock_uvc_probe_mode_t;

/* Shape of the single format/frame descriptor uvc_get_format_descs() advertises,
 * used to exercise the element's negotiate() edge cases. */
typedef enum {
  /* H264/H265 format, 1080p, one 30 fps interval (the default). */
  MOCK_UVC_FORMAT_NORMAL = 0,
  /* A non-codec format (fourcc "MJPG"): negotiate() must find no H264/H265
   * descriptor and post a bus error instead of streaming. */
  MOCK_UVC_FORMAT_NO_CODEC,
  /* A CHAIN of non-codec formats (MJPG + YUY2 + NV12), each with a distinct
   * resolution: negotiate() still finds no H264/H265 and posts the same bus
   * error, but first logs an inventory of every advertised descriptor. Lets a
   * test assert the descriptor-inventory diagnostics (Task 12). */
  MOCK_UVC_FORMAT_MULTI_NO_CODEC,
  /* No interval list and dwMin/MaxFrameInterval == 0: the device-interval
   * branch of negotiate() must not divide by zero. */
  MOCK_UVC_FORMAT_ZERO_DEVICE_INTERVAL,
  /* An interval so long it rounds to 0 fps: the frame_interval computation in
   * negotiate() must not divide by zero. */
  MOCK_UVC_FORMAT_ZERO_FRAMERATE,
  /* Width/height/interval taken from mock_uvc_set_geometry(): lets a test drive
   * negotiate() at resolution/framerate extremes (1 fps, 120 fps, 320x240, 4K)
   * and assert the caps and frame_interval math overflow-/SIGFPE-free. */
  MOCK_UVC_FORMAT_CUSTOM_GEOMETRY,
  /* The DJI Osmo Pocket 3's REAL H.264 ladder, transcribed from a byte-verified
   * USB descriptor dump of 2ca3:0023 (five VS_FRAME_FRAME_BASED children, each
   * with its true dwFrameInterval list). 3840x2160 is the only one advertising
   * 60/50/48 fps, and those three rates deliver ZERO frames on the hardware -
   * which is what makes this the fixture for the max-pixel-rate quirk. */
  MOCK_UVC_FORMAT_OSMO_LADDER,
} mock_uvc_format_mode_t;

/* Restore every mock knob to its default (1 device, H264, valid frames,
 * unlimited feed, nominal PTZ ranges, NORMAL format descriptor). Also re-reads
 * environment overrides. */
void mock_uvc_reset(void);

/* Shared with synchronous callback replay. Caller frees the returned bytes. */
uint8_t *mock_uvc_load_es(const char *path, size_t *length);
/* Start the real mock feeder for a single publication and join before returning. */
bool mock_uvc_feed_once(uvc_frame_callback_t *cb, void *user);

/* Shape of the advertised format/frame descriptor; see mock_uvc_format_mode_t. */
void mock_uvc_set_format_mode(mock_uvc_format_mode_t mode);

/* Width/height (pixels) and device frame interval (100ns units) the next
 * uvc_open() advertises when the format mode is MOCK_UVC_FORMAT_CUSTOM_GEOMETRY.
 * A zero interval would itself be the ZERO_DEVICE_INTERVAL case, so callers pass
 * a real interval (e.g. 10000000 for 1 fps, 83333 for 120 fps). */
void mock_uvc_set_geometry(uint16_t width, uint16_t height, uint32_t interval);

/* At most five frames, such as "1920x1080@333333,400000 1280x720@166833-2000000/1" for a
 * list and a min-max/step range, and the interval the camera answers with, without and
 * with a payload hint. 0 repeats what it was asked for. */
#define MOCK_UVC_EMPTY 1u /* an answer without an interval */
void mock_uvc_set_camera(const char *modes, uint32_t answer, uint32_t hint_answer);
extern char mock_uvc_journal[512]; /* requests and starts in order; tests add and clear */
void mock_uvc_note(const char *format, ...);

/* Number of devices the next uvc_find_devices()/uvc_open() will expose.
 * 0 makes uvc_find_devices() report UVC_ERROR_NO_DEVICE. */
void mock_uvc_set_device_count(int count);

/* Per-device USB descriptor the selector matchers read: vid/pid and serial via
 * uvc_get_device_descriptor(), bus/addr via uvc_get_bus_number()/_address().
 * idx is the device's position in the enumerated list (0-based). A NULL or empty
 * serial makes uvc_get_device_descriptor() report serialNumber == NULL. Reset
 * clears every slot to zero/none. */
void mock_uvc_set_device_descriptor(int idx, uint16_t vid, uint16_t pid,
                                    const char *serial, uint8_t bus,
                                    uint8_t addr);

/* Enumeration index of the device the last successful uvc_open() selected, or
 * -1 if none has been opened since mock_uvc_reset(). Lets a selection test prove
 * which device a given index selector resolved to. */
int mock_uvc_opened_device_index(void);
/* Per-camera mask of attempted USB string descriptor opens. */
uint32_t mock_uvc_descriptor_open_mask(void);
/* All of them, of any camera, counted since mock_uvc_reset(), uvc_find_devices() included. */
int mock_uvc_descriptor_open_count(void);

/* Pixel format the feeder crafts and uvc_get_format_descs() advertises. */
void mock_uvc_set_frame_format(enum uvc_frame_format format);

/* Frame feeder behavior; see mock_uvc_frame_mode_t. */
void mock_uvc_set_frame_mode(mock_uvc_frame_mode_t mode);

/* Stop the feeder after delivering this many frames (0 = run until
 * uvc_stop_streaming()). DISCONNECT mode treats this as the silence point. */
void mock_uvc_set_max_frames(int max_frames);

/* NULL frames MOCK_UVC_FRAME_LOST delivers, one per loss report (default 1). */
void mock_uvc_set_loss_notices(int notices);

/* Called on the feeder thread after each NULL frame has been delivered. */
void mock_uvc_set_notice_hook(void (*hook)(void));

/* Streams started since mock_uvc_reset(), and how many of them asked for
 * UVC_STREAM_NOTIFY_LOSS. */
int mock_uvc_start_count(void);
int mock_uvc_notified_start_count(void);

/* Stubbed PTZ ranges returned by the uvc_get_*_abs() MIN/MAX requests. */
void mock_uvc_set_ptz_range(int32_t pan_min, int32_t pan_max,
                            int32_t tilt_min, int32_t tilt_max,
                            uint16_t zoom_min, uint16_t zoom_max);

/* Whether the device exposes PTZ controls (default true). When false every
 * uvc_*_abs() get and set returns UVC_ERROR_NOT_SUPPORTED, emulating a camera
 * with no PanTilt/Zoom unit so the element's probe gates every axis off. */
void mock_uvc_set_ptz_supported(bool supported);

/* Whether the device has a camera terminal (default true), the unit PTZ requests are
 * addressed to. Not the same as mock_uvc_set_ptz_supported(false), where the camera
 * refuses them: here there is nothing to send one to, and libuvc before 0.0.10
 * crashed when asked to. The mock refuses such a request and counts it instead. */
void mock_uvc_set_camera_terminal(bool present);
int mock_uvc_unaddressed_request_count(void);

/* Last pan/tilt and zoom written via uvc_set_pantilt_abs()/uvc_set_zoom_abs()
 * (observability for assertions that a property actually drove the device). */
void mock_uvc_get_last_pantilt(int32_t *pan, int32_t *tilt);
uint16_t mock_uvc_get_last_zoom(void);

/* Frames the feeder has delivered since the last uvc_start_streaming()
 * (observability for assertions). */
int mock_uvc_frames_delivered(void);

/* uvc_open()/uvc_close() call counts since the last mock_uvc_reset(). A correct
 * teardown closes exactly once per successful open, so across N start/stop
 * cycles both counters reach N. */
/* uvc_init() calls. A recovery that re-creates the libuvc context after the
 * device re-enumerated (which a stale context cannot see) increments this. */
int mock_uvc_init_count(void);

int mock_uvc_open_count(void);
int mock_uvc_close_count(void);

/* Allow this many successful uvc_open() calls, then fail every subsequent one
 * with UVC_ERROR_NO_DEVICE (-1, the default, never fails). Set to 1 so the
 * initial open succeeds but every reconnect reopen fails, driving the element's
 * bounded-backoff retry loop to exhaustion (reconnect-exhaustion test, Task 8). */
void mock_uvc_set_open_fail_after(int n);

/* Total uvc_open() calls since reset that passed the param/refcount checks,
 * counting both successes and injected failures. Lets the exhaustion test prove
 * all RECONNECT_MAX_RETRIES reopen attempts ran (1 initial + N retries). */
int mock_uvc_open_attempt_count(void);

/* Device-list arrays handed out by uvc_find_devices() that have not yet been
 * released with uvc_free_device_list(). A correct caller leaves this at its
 * starting value; a leak makes it grow. */
int mock_uvc_device_lists_outstanding(void);

/* How uvc_probe_stream_ctrl() answers a host-proposed max payload (Task 12):
 * ACCEPT (default) echoes the request back, REJECT clamps it to the
 * device-default so the element sees a read-back mismatch and falls back. */
void mock_uvc_set_payload_mode(mock_uvc_payload_mode_t mode);

/* dwMaxPayloadTransferSize the element committed at the last uvc_start_streaming()
 * (the value it actually streamed on after any max-payload probe/commit). */
uint32_t mock_uvc_last_started_payload(void);

/* uvc_probe_stream_ctrl() calls since reset. 0 proves the element issued NO
 * extra probe (max-payload unset = byte-for-byte unchanged negotiation). */
int mock_uvc_probe_call_count(void);

/* uvc_get_stream_ctrl_format_size() calls since reset. A healthy default
 * negotiation issues exactly 1; an initial UVC_ERROR_INVALID_MODE permits one
 * retry, for exactly 2 total attempts. */
int mock_uvc_format_size_call_count(void);

/* Transfer-buffers observability (A2 fork uvc_set_transfer_buffers). The last
 * count the element pushed via uvc_set_transfer_buffers() and how many times it
 * called the setter. A call count of 0 proves the sentinel (transfer-buffers=0)
 * never touched the fork API, so negotiation is byte-for-byte unchanged. */
uint8_t mock_uvc_last_transfer_buffers(void);
int mock_uvc_transfer_buffers_call_count(void);

/* The transfer-buffer count latched at the last uvc_start_streaming(): the value
 * uvc_set_transfer_buffers() had recorded when the stream started. Because the
 * fork rejects the setter mid-stream, this proves the element applied the count
 * BEFORE starting (0 = never applied). */
uint8_t mock_uvc_last_started_transfer_buffers(void);

/* The libuvc calls a camera can refuse before anything streams. */
typedef enum {
  MOCK_UVC_STEP_INIT = 0,   /* uvc_init() */
  MOCK_UVC_STEP_FIND,       /* uvc_get_device_list(), also behind uvc_find_devices() */
  MOCK_UVC_STEP_OPEN,       /* uvc_open() */
  MOCK_UVC_STEP_ANSWER,     /* uvc_check_response() */
  MOCK_UVC_STEP_NEGOTIATE,  /* both uvc_get_stream_ctrl_format_size*() calls */
  MOCK_UVC_STEP_COUNT,
} mock_uvc_step_t;

/* Let `after` calls of this step through, then fail every later one with `err`.
 * UVC_SUCCESS disarms it, as does mock_uvc_reset(). */
void mock_uvc_set_failure(mock_uvc_step_t step, uvc_error_t err, int after);

/* How long the camera takes to answer uvc_check_response(), 0 by default. Nothing really
 * waits: an answer that takes as long as the caller's limit is UVC_ERROR_TIMEOUT. */
void mock_uvc_set_answer_time(unsigned int ms);
/* uvc_check_response() calls since the last mock_uvc_reset(). */
int mock_uvc_question_count(void);

/* Force the NEXT uvc_start_streaming() to fail with this error, modelling the
 * A2 zero-transfer error path (a transfer count that submits no transfers).
 * UVC_SUCCESS (the default) starts normally. */
void mock_uvc_set_start_streaming_result(uvc_error_t result);

/* Reconnect-SUCCESS injection: fail the next N uvc_open() calls with
 * UVC_ERROR_NO_DEVICE, then let opens succeed again. Unlike
 * mock_uvc_set_open_fail_after() - which fails FOREVER and drives the reconnect
 * loop to exhaustion - this models a device that returns after a few failed
 * reopen attempts, so a SUCCESSFUL reconnect (and the re-apply on it) is
 * assertable. Set it AFTER the initial open so only the reopens fail. 0
 * (default) injects no failure. */
void mock_uvc_set_reopen_fail_count(int n);

/* Arm or disarm the stale-readback probe model; see mock_uvc_probe_mode_t.
 * MOCK_UVC_PROBE_HEALTHY is the default, so an unarmed target's negotiation is
 * byte-for-byte what it always was. */
void mock_uvc_set_probe_mode(mock_uvc_probe_mode_t mode);

/* Seed the mode the mock treats as already committed on the device, which is
 * what STALE_READBACK compares an incoming probe against. Reset clears it to
 * 0x0@0, so with nothing seeded EVERY mode counts as an increase. A successful
 * probe commits its own mode, exactly as the device does. */
void mock_uvc_set_committed_mode(int width, int height, int fps);

/* Fail the NEXT uvc_get_stream_ctrl_format_size() with `err` (one-shot: the call
 * after it behaves normally), ahead of and independent of the stale-readback
 * model. For the error codes a probe retry must NOT swallow - UVC_ERROR_PIPE and
 * UVC_ERROR_NO_DEVICE. UVC_SUCCESS (the default) disarms it. */
void mock_uvc_set_first_probe_error(uvc_error_t err);

/* What the LAST uvc_get_stream_ctrl_format_size() returned. Lets a test prove
 * negotiation failed on the specific error the model injected (INVALID_MODE)
 * rather than merely failing to produce a buffer. */
uvc_error_t mock_uvc_last_format_size_result(void);

#ifdef __cplusplus
}
#endif

#endif /* MOCK_LIBUVC_H */
