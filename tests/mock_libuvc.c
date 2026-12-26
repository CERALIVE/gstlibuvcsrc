/* Test-only mock implementation of the libuvc API surface the libuvch264src
 * element actually calls. Linked INTO a mock-backed copy of the plugin (see
 * tests/CMakeLists.txt) in place of the real libuvc, so the element can be
 * driven end to end with no capture hardware.
 *
 * It implements exactly the symbols the element references and nothing else:
 *   uvc_init / uvc_exit / uvc_find_devices / uvc_open / uvc_close
 *   uvc_unref_device / uvc_get_format_descs / uvc_get_stream_ctrl_format_size
 *   uvc_start_streaming / uvc_stop_streaming / uvc_strerror
 *   uvc_get_libusb_handle   (returns NULL so force_usb_release() no-ops)
 *   PTZ: uvc_get_camera_terminal, uvc_get_ctrl, uvc_set_pantilt_abs, uvc_set_zoom_abs
 * and uvc_get_pantilt_abs / uvc_get_zoom_abs, which only test_compat.c references.
 *
 * The plugin opts in with UVC_STREAM_NOTIFY_LOSS, so libuvc delivers one NULL
 * frame when it detects irreversible stream loss. LOST models that notice.
 * DISCONNECT models silent loss by stopping the feeder. uvc_get_libusb_handle()
 * returns NULL by default so force_usb_release() short-circuits; the USB-teardown
 * test (MOCK_LIBUSB_TEARDOWN) returns a mock handle to exercise the release path.
 *
 * No USB protocol, bandwidth, or timing is simulated - just the assembled-frame
 * contract the element consumes.
 */

/* usleep() lives behind _DEFAULT_SOURCE; define it before any include so the TU
 * compiles under strict -std=c11 as well as the build's default gnu11. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libuvc/libuvc.h>
#include "mock_libuvc.h"

/* The USB-teardown test (Task 11) links a separate libusb mock so the element's
 * force_usb_release() actually exercises the libusb handle, and uvc_close()
 * models libuvc closing that same handle - making a double-close observable.
 * Every other target keeps the historic no-op (uvc_get_libusb_handle -> NULL). */
#ifdef MOCK_LIBUSB_TEARDOWN
#include <libusb-1.0/libusb.h>
#include "mock_libusb.h"
#endif

/* -------------------------------------------------------------------------- */
/* Opaque libuvc handles (real libuvc keeps these private; we define our own). */
/* -------------------------------------------------------------------------- */

#define MOCK_MAX_DEVICES 16
#define MOCK_MAX_LISTS 8
#define MOCK_FRAME_BUF_CAP 8192
#define MOCK_CAMERA_TERMINAL 3 /* bTerminalID */

struct uvc_context {
  uvc_device_t *devices[MOCK_MAX_DEVICES];
  int device_count;
  uvc_device_t **lists[MOCK_MAX_LISTS]; /* arrays handed to uvc_find_devices */
  int list_count;
};

struct uvc_device {
  uvc_context_t *ctx;
  int index;
  int refcount;
};

struct uvc_device_handle {
  uvc_device_t *dev;

  /* Format descriptor returned verbatim by uvc_get_format_descs(). fmt_desc is
   * the chain head; extra_fmt/extra_frame back the optional multi-format chain
   * (MOCK_UVC_FORMAT_MULTI_NO_CODEC). In every other mode fmt_desc.next is NULL,
   * so the single-descriptor behavior is unchanged. */
  uvc_format_desc_t fmt_desc;
  uvc_frame_desc_t frame_desc;
  uint32_t intervals[2];
  uvc_format_desc_t extra_fmt[2];
  uvc_frame_desc_t extra_frame[2];

  /* MOCK_UVC_FORMAT_OSMO_LADDER: five chained frame descriptors, each with its
   * own NULL-terminated interval list (widest is 6 rates + terminator). */
  uvc_frame_desc_t ladder_frame[5];
  uint32_t ladder_intervals[5][7];

  /* Feeder thread state. */
  pthread_t feeder;
  pthread_mutex_t lock; /* guards running */
  int running;
  int started;
  int notify_loss; /* started with UVC_STREAM_NOTIFY_LOSS */
  uvc_frame_callback_t *cb;
  void *user_ptr;
  uint8_t *frame_buf;
  void *usb_handle; /* mock libusb handle; only set under MOCK_LIBUSB_TEARDOWN */
};

/* -------------------------------------------------------------------------- */
/* Global, injectable configuration (guarded by g_lock).                      */
/* -------------------------------------------------------------------------- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static int g_device_count = 1;
static enum uvc_frame_format g_frame_format = UVC_FRAME_FORMAT_H264;
static mock_uvc_frame_mode_t g_frame_mode = MOCK_UVC_FRAME_VALID;
static mock_uvc_format_mode_t g_format_mode = MOCK_UVC_FORMAT_NORMAL;
static int g_max_frames = 0; /* 0 = until uvc_stop_streaming() */
static int g_loss_notices = 1;
static void (*g_notice_hook)(void);
static int g_start_count = 0;
static int g_notified_start_count = 0;
static int g_frame_interval_us = 2000; /* feeder inter-frame sleep; controllable cadence */

/* Geometry advertised under MOCK_UVC_FORMAT_CUSTOM_GEOMETRY (default 1080p30). */
static uint16_t g_geom_width = 1920;
static uint16_t g_geom_height = 1080;
static uint32_t g_geom_interval = 333333;
static char g_modes[128]; /* mock_uvc_set_camera() */
static uint32_t g_answer, g_hint_answer;
char mock_uvc_journal[512];

static int g_frames_delivered = 0;
static int g_uvc_init_count = 0;
static int g_device_lists_outstanding = 0; /* uvc_find_devices() not yet freed */
static int g_uvc_open_count = 0;  /* successful uvc_open() calls */
static int g_uvc_close_count = 0; /* uvc_close() calls on a live handle */

/* Payload-tuning observability (Task 12). g_payload_mode picks how
 * uvc_probe_stream_ctrl() answers a host-proposed dwMaxPayloadTransferSize;
 * g_probe_call_count proves the element issued (or, when unset, did NOT issue)
 * the extra probe; g_last_started_payload records the dwMaxPayloadTransferSize
 * the element committed when it called uvc_start_streaming(). */
static mock_uvc_payload_mode_t g_payload_mode = MOCK_UVC_PAYLOAD_ACCEPT;
static int g_probe_call_count = 0;
static int g_format_size_call_count = 0;
static uint32_t g_last_started_payload = 0;

/* Stale-readback probe model - PROVISIONAL, see mock_uvc_probe_mode_t in
 * mock_libuvc.h for the measured evidence and why the asymmetry is reproduced
 * directly instead of derived. g_committed_rate is the device's committed mode
 * as a width x height x fps product; g_stale_pending_rate is the one mode whose
 * first probe has already been rejected, so its immediate retry is let through.
 * g_first_probe_error is a one-shot injection that fires ahead of the model, and
 * g_last_format_size_result is pure observability. */
static mock_uvc_probe_mode_t g_probe_mode = MOCK_UVC_PROBE_HEALTHY;
static uint64_t g_committed_rate = 0;
static uint64_t g_stale_pending_rate = 0;
static bool g_stale_pending = false;
static uvc_error_t g_first_probe_error = UVC_SUCCESS;
static uvc_error_t g_last_format_size_result = UVC_SUCCESS;

/* Transfer-buffers observability (A2 fork uvc_set_transfer_buffers). Records the
 * last count the element pushed, the number of setter calls, and the count
 * latched at uvc_start_streaming() (proving the element applied it before the
 * stream started). g_start_streaming_result injects a start failure for the
 * zero-transfer error path; g_reopen_fail_next fails the next N opens then
 * recovers so a SUCCESSFUL reconnect (and its re-apply) is assertable. */
static uint8_t g_last_transfer_buffers = 0;
static int g_transfer_buffers_call_count = 0;
static uint8_t g_last_started_transfer_buffers = 0;
static uvc_error_t g_start_streaming_result = UVC_SUCCESS;
static int g_reopen_fail_next = 0;

/* Open-failure injection (Task 8). g_uvc_open_attempts counts every uvc_open()
 * past the param/refcount checks (successes AND injected failures). After
 * g_uvc_open_fail_after successful opens, every further open returns
 * UVC_ERROR_NO_DEVICE; -1 (default) never fails. */
static uvc_error_t g_failure[MOCK_UVC_STEP_COUNT];
static int g_failure_after[MOCK_UVC_STEP_COUNT];
static unsigned int g_answer_time; /* of uvc_check_response(), in ms */
static int g_question_count;

static int g_uvc_open_attempts = 0;
static int g_uvc_open_fail_after = -1;

static int32_t g_pan_min = -180000, g_pan_max = 180000, g_pan_cur = 0;
static int32_t g_tilt_min = -90000, g_tilt_max = 90000, g_tilt_cur = 0;
static uint16_t g_zoom_min = 0, g_zoom_max = 100, g_zoom_cur = 0;
static bool g_ptz_supported = true; /* false -> uvc_*_abs() return NOT_SUPPORTED */
static bool g_camera_terminal = true;
static int g_unaddressed_requests = 0; /* PTZ requests without a camera terminal */

/* Per-device USB descriptor, indexed by enumeration position; read back by the
 * element's selector matchers via uvc_get_device_descriptor()/bus_number/
 * device_address(). g_opened_device_index records which device uvc_open() took. */
static uint16_t g_dev_vid[MOCK_MAX_DEVICES];
static uint16_t g_dev_pid[MOCK_MAX_DEVICES];
static char g_dev_serial[MOCK_MAX_DEVICES][64];
static uint8_t g_dev_bus[MOCK_MAX_DEVICES];
static uint8_t g_dev_addr[MOCK_MAX_DEVICES];
static int g_opened_device_index = -1;
static uint32_t g_descriptor_open_mask;
static int g_descriptor_open_count;

/* Apply MOCK_UVC_* environment overrides. Idempotent: only touches a field when
 * its variable is set, so it never clobbers a programmatic setter. Call with
 * g_lock held. */
static void apply_env_overrides_locked(void) {
  const char *s;
  if ((s = getenv("MOCK_UVC_DEVICE_COUNT")) != NULL)
    g_device_count = atoi(s);
  if ((s = getenv("MOCK_UVC_MAX_FRAMES")) != NULL)
    g_max_frames = atoi(s);
  if ((s = getenv("MOCK_UVC_OPEN_FAIL_AFTER")) != NULL)
    g_uvc_open_fail_after = atoi(s);
  if ((s = getenv("MOCK_UVC_FRAME_FORMAT")) != NULL)
    g_frame_format = (strcmp(s, "H265") == 0 || strcmp(s, "h265") == 0)
                         ? UVC_FRAME_FORMAT_H265
                         : UVC_FRAME_FORMAT_H264;
  if ((s = getenv("MOCK_UVC_FRAME_MODE")) != NULL) {
    if (strcmp(s, "oversized_sps") == 0)
      g_frame_mode = MOCK_UVC_FRAME_OVERSIZED_SPS;
    else if (strcmp(s, "oversized_vps") == 0)
      g_frame_mode = MOCK_UVC_FRAME_OVERSIZED_VPS;
    else if (strcmp(s, "disconnect") == 0)
      g_frame_mode = MOCK_UVC_FRAME_DISCONNECT;
    else if (strcmp(s, "nonidr_lead") == 0)
      g_frame_mode = MOCK_UVC_FRAME_NONIDR_LEAD;
    else if (strcmp(s, "silent") == 0)
      g_frame_mode = MOCK_UVC_FRAME_SILENT;
    else
      g_frame_mode = MOCK_UVC_FRAME_VALID;
  }
  if ((s = getenv("MOCK_UVC_FRAME_INTERVAL_US")) != NULL)
    g_frame_interval_us = atoi(s);
  if ((s = getenv("MOCK_UVC_MODES")) != NULL)
    snprintf(g_modes, sizeof(g_modes), "%s", s);
  if ((s = getenv("MOCK_UVC_ANSWER")) != NULL)
    g_answer = (uint32_t)atoll(s);
}

/* -------------------------------------------------------------------------- */
/* Control API (mock_libuvc.h).                                               */
/* -------------------------------------------------------------------------- */

/* Call with g_lock held. */
static uvc_error_t injected_failure_locked(mock_uvc_step_t step) {
  if (g_failure[step] == UVC_SUCCESS)
    return UVC_SUCCESS;
  if (g_failure_after[step] > 0) {
    g_failure_after[step]--;
    return UVC_SUCCESS;
  }
  return g_failure[step];
}

static uvc_error_t injected_failure(mock_uvc_step_t step) {
  pthread_mutex_lock(&g_lock);
  uvc_error_t err = injected_failure_locked(step);
  pthread_mutex_unlock(&g_lock);
  return err;
}

void mock_uvc_set_failure(mock_uvc_step_t step, uvc_error_t err, int after) {
  pthread_mutex_lock(&g_lock);
  g_failure[step] = err;
  g_failure_after[step] = after;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_answer_time(unsigned int ms) {
  pthread_mutex_lock(&g_lock);
  g_answer_time = ms;
  pthread_mutex_unlock(&g_lock);
}

int mock_uvc_question_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_question_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

void mock_uvc_reset(void) {
  pthread_mutex_lock(&g_lock);
  g_answer_time = 0;
  g_question_count = 0;
  g_device_count = 1;
  g_frame_format = UVC_FRAME_FORMAT_H264;
  g_frame_mode = MOCK_UVC_FRAME_VALID;
  g_format_mode = MOCK_UVC_FORMAT_NORMAL;
  g_max_frames = 0;
  g_loss_notices = 1;
  g_notice_hook = NULL;
  g_start_count = g_notified_start_count = 0;
  g_frame_interval_us = 2000;
  g_geom_width = 1920;
  g_geom_height = 1080;
  g_geom_interval = 333333;
  g_modes[0] = mock_uvc_journal[0] = '\0';
  g_answer = g_hint_answer = 0;
  g_frames_delivered = 0;
  g_uvc_init_count = 0;
  g_uvc_open_count = 0;
  g_uvc_close_count = 0;
  g_uvc_open_attempts = 0;
  g_uvc_open_fail_after = -1;
  memset(g_failure, 0, sizeof(g_failure));
  g_payload_mode = MOCK_UVC_PAYLOAD_ACCEPT;
  g_probe_call_count = 0;
  g_format_size_call_count = 0;
  g_last_started_payload = 0;
  g_probe_mode = MOCK_UVC_PROBE_HEALTHY;
  g_committed_rate = 0;
  g_stale_pending_rate = 0;
  g_stale_pending = false;
  g_first_probe_error = UVC_SUCCESS;
  g_last_format_size_result = UVC_SUCCESS;
  g_last_transfer_buffers = 0;
  g_transfer_buffers_call_count = 0;
  g_last_started_transfer_buffers = 0;
  g_start_streaming_result = UVC_SUCCESS;
  g_reopen_fail_next = 0;
  g_pan_min = -180000; g_pan_max = 180000; g_pan_cur = 0;
  g_tilt_min = -90000; g_tilt_max = 90000; g_tilt_cur = 0;
  g_zoom_min = 0; g_zoom_max = 100; g_zoom_cur = 0;
  g_ptz_supported = true;
  g_camera_terminal = true;
  g_unaddressed_requests = 0;
  memset(g_dev_vid, 0, sizeof(g_dev_vid));
  memset(g_dev_pid, 0, sizeof(g_dev_pid));
  memset(g_dev_serial, 0, sizeof(g_dev_serial));
  memset(g_dev_bus, 0, sizeof(g_dev_bus));
  memset(g_dev_addr, 0, sizeof(g_dev_addr));
  g_opened_device_index = -1;
  g_descriptor_open_mask = 0;
  g_descriptor_open_count = 0;
  apply_env_overrides_locked();
  pthread_mutex_unlock(&g_lock);
}

int mock_uvc_init_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_uvc_init_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

void mock_uvc_set_device_count(int count) {
  pthread_mutex_lock(&g_lock);
  g_device_count = count;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_device_descriptor(int idx, uint16_t vid, uint16_t pid,
                                    const char *serial, uint8_t bus,
                                    uint8_t addr) {
  if (idx < 0 || idx >= MOCK_MAX_DEVICES)
    return;
  pthread_mutex_lock(&g_lock);
  g_dev_vid[idx] = vid;
  g_dev_pid[idx] = pid;
  if (serial != NULL) {
    strncpy(g_dev_serial[idx], serial, sizeof(g_dev_serial[idx]) - 1);
    g_dev_serial[idx][sizeof(g_dev_serial[idx]) - 1] = '\0';
  } else {
    g_dev_serial[idx][0] = '\0';
  }
  g_dev_bus[idx] = bus;
  g_dev_addr[idx] = addr;
  pthread_mutex_unlock(&g_lock);
}

int mock_uvc_opened_device_index(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_opened_device_index;
  pthread_mutex_unlock(&g_lock);
  return n;
}

uint32_t mock_uvc_descriptor_open_mask(void) {
  pthread_mutex_lock(&g_lock);
  uint32_t mask = g_descriptor_open_mask;
  pthread_mutex_unlock(&g_lock);
  return mask;
}

int mock_uvc_descriptor_open_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_descriptor_open_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}
void mock_uvc_set_frame_format(enum uvc_frame_format format) {
  pthread_mutex_lock(&g_lock);
  g_frame_format = format;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_frame_mode(mock_uvc_frame_mode_t mode) {
  pthread_mutex_lock(&g_lock);
  g_frame_mode = mode;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_format_mode(mock_uvc_format_mode_t mode) {
  pthread_mutex_lock(&g_lock);
  g_format_mode = mode;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_geometry(uint16_t width, uint16_t height, uint32_t interval) {
  pthread_mutex_lock(&g_lock);
  g_geom_width = width;
  g_geom_height = height;
  g_geom_interval = interval;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_camera(const char *modes, uint32_t answer, uint32_t hint_answer) {
  pthread_mutex_lock(&g_lock);
  snprintf(g_modes, sizeof(g_modes), "%s", modes);
  g_answer = answer;
  g_hint_answer = hint_answer;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_note(const char *format, ...) {
  va_list args;
  va_start(args, format);
  pthread_mutex_lock(&g_lock);
  size_t used = strlen(mock_uvc_journal);
  vsnprintf(mock_uvc_journal + used, sizeof(mock_uvc_journal) - used, format, args);
  pthread_mutex_unlock(&g_lock);
  va_end(args);
}

void mock_uvc_set_max_frames(int max_frames) {
  pthread_mutex_lock(&g_lock);
  g_max_frames = max_frames;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_loss_notices(int notices) {
  pthread_mutex_lock(&g_lock);
  g_loss_notices = notices;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_notice_hook(void (*hook)(void)) {
  pthread_mutex_lock(&g_lock);
  g_notice_hook = hook;
  pthread_mutex_unlock(&g_lock);
}

int mock_uvc_start_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_start_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int mock_uvc_notified_start_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_notified_start_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

void mock_uvc_set_ptz_range(int32_t pan_min, int32_t pan_max,
                            int32_t tilt_min, int32_t tilt_max,
                            uint16_t zoom_min, uint16_t zoom_max) {
  pthread_mutex_lock(&g_lock);
  g_pan_min = pan_min; g_pan_max = pan_max;
  g_tilt_min = tilt_min; g_tilt_max = tilt_max;
  g_zoom_min = zoom_min; g_zoom_max = zoom_max;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_ptz_supported(bool supported) {
  pthread_mutex_lock(&g_lock);
  g_ptz_supported = supported;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_camera_terminal(bool present) {
  pthread_mutex_lock(&g_lock);
  g_camera_terminal = present;
  pthread_mutex_unlock(&g_lock);
}

int mock_uvc_unaddressed_request_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_unaddressed_requests;
  pthread_mutex_unlock(&g_lock);
  return n;
}

void mock_uvc_get_last_pantilt(int32_t *pan, int32_t *tilt) {
  pthread_mutex_lock(&g_lock);
  if (pan) *pan = g_pan_cur;
  if (tilt) *tilt = g_tilt_cur;
  pthread_mutex_unlock(&g_lock);
}

uint16_t mock_uvc_get_last_zoom(void) {
  pthread_mutex_lock(&g_lock);
  uint16_t z = g_zoom_cur;
  pthread_mutex_unlock(&g_lock);
  return z;
}

int mock_uvc_frames_delivered(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_frames_delivered;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int mock_uvc_open_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_uvc_open_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int mock_uvc_close_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_uvc_close_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

void mock_uvc_set_open_fail_after(int n) {
  pthread_mutex_lock(&g_lock);
  g_uvc_open_fail_after = n;
  pthread_mutex_unlock(&g_lock);
}

int mock_uvc_open_attempt_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_uvc_open_attempts;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int mock_uvc_device_lists_outstanding(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_device_lists_outstanding;
  pthread_mutex_unlock(&g_lock);
  return n;
}

void mock_uvc_set_payload_mode(mock_uvc_payload_mode_t mode) {
  pthread_mutex_lock(&g_lock);
  g_payload_mode = mode;
  pthread_mutex_unlock(&g_lock);
}

uint32_t mock_uvc_last_started_payload(void) {
  pthread_mutex_lock(&g_lock);
  uint32_t n = g_last_started_payload;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int mock_uvc_probe_call_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_probe_call_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int mock_uvc_format_size_call_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_format_size_call_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

void mock_uvc_set_probe_mode(mock_uvc_probe_mode_t mode) {
  pthread_mutex_lock(&g_lock);
  g_probe_mode = mode;
  /* Arming or disarming clears any half-finished probe pair, so a test never
   * inherits a pending rejection from the mode it just left. */
  g_stale_pending = false;
  g_stale_pending_rate = 0;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_committed_mode(int width, int height, int fps) {
  uint64_t rate = (width > 0 && height > 0 && fps > 0)
                      ? (uint64_t)width * (uint64_t)height * (uint64_t)fps
                      : 0;
  pthread_mutex_lock(&g_lock);
  g_committed_rate = rate;
  g_stale_pending = false;
  g_stale_pending_rate = 0;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_first_probe_error(uvc_error_t err) {
  pthread_mutex_lock(&g_lock);
  g_first_probe_error = err;
  pthread_mutex_unlock(&g_lock);
}

uvc_error_t mock_uvc_last_format_size_result(void) {
  pthread_mutex_lock(&g_lock);
  uvc_error_t r = g_last_format_size_result;
  pthread_mutex_unlock(&g_lock);
  return r;
}

uint8_t mock_uvc_last_transfer_buffers(void) {
  pthread_mutex_lock(&g_lock);
  uint8_t n = g_last_transfer_buffers;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int mock_uvc_transfer_buffers_call_count(void) {
  pthread_mutex_lock(&g_lock);
  int n = g_transfer_buffers_call_count;
  pthread_mutex_unlock(&g_lock);
  return n;
}

uint8_t mock_uvc_last_started_transfer_buffers(void) {
  pthread_mutex_lock(&g_lock);
  uint8_t n = g_last_started_transfer_buffers;
  pthread_mutex_unlock(&g_lock);
  return n;
}

void mock_uvc_set_start_streaming_result(uvc_error_t result) {
  pthread_mutex_lock(&g_lock);
  g_start_streaming_result = result;
  pthread_mutex_unlock(&g_lock);
}

void mock_uvc_set_reopen_fail_count(int n) {
  pthread_mutex_lock(&g_lock);
  g_reopen_fail_next = n;
  pthread_mutex_unlock(&g_lock);
}

/* -------------------------------------------------------------------------- */
/* NAL crafting.                                                              */
/* -------------------------------------------------------------------------- */

/* Append a single NAL: 4-byte Annex-B start code, header byte(s), then payload
 * of payload_len bytes (0x00 filled). Returns bytes written. */
static size_t append_nal_h264(uint8_t *p, uint8_t nal_type, size_t payload_len) {
  size_t n = 0;
  p[n++] = 0x00; p[n++] = 0x00; p[n++] = 0x00; p[n++] = 0x01;
  p[n++] = (uint8_t)(0x60 | (nal_type & 0x1F)); /* nal_ref_idc=3, type */
  memset(p + n, 0x00, payload_len);
  n += payload_len;
  if (nal_type == 1 || nal_type == 5)
    p[n - 1] = 0x80; /* slices only: the stop bit, as in append_nal_h265() */
  return n;
}

static size_t append_nal_h265(uint8_t *p, uint8_t nal_type, size_t payload_len) {
  size_t n = 0;
  p[n++] = 0x00; p[n++] = 0x00; p[n++] = 0x00; p[n++] = 0x01;
  p[n++] = (uint8_t)((nal_type & 0x3F) << 1); /* 2-byte NAL header */
  p[n++] = 0x01;                              /* layer_id=0, tid=1   */
  memset(p + n, 0x00, payload_len);
  n += payload_len;
  p[n - 1] = 0x80; /* stop bit: zeros alone would be padding, not payload */
  return n;
}

/* Number of bare non-IDR slices MOCK_UVC_FRAME_NONIDR_LEAD emits before the
 * first real IDR access unit (models a stream joined mid-GOP). */
#define MOCK_NONIDR_LEAD_COUNT 5

/* Build one access unit into buf (capacity MOCK_FRAME_BUF_CAP). Returns length.
 * H264: SPS(7) + PPS(8) + IDR(5). H265: VPS(32) + SPS(33) + PPS(34) + IDR(20).
 * In NONIDR_LEAD mode the first MOCK_NONIDR_LEAD_COUNT frames are a single bare
 * non-IDR slice (type 1) with no SPS/PPS/IDR, so the element must drop them. */
static size_t craft_access_unit(uint8_t *buf, enum uvc_frame_format fmt,
                                mock_uvc_frame_mode_t mode, int frame_index) {
  size_t n = 0;

  if (mode == MOCK_UVC_FRAME_NONIDR_LEAD && frame_index < MOCK_NONIDR_LEAD_COUNT) {
    if (fmt == UVC_FRAME_FORMAT_H265)
      return append_nal_h265(buf, 1, 48); /* TRAIL non-IDR slice */
    return append_nal_h264(buf, 1, 48);   /* non-IDR slice */
  }
  /* OVERSIZED_SPS / OVERSIZED_VPS overflow the element's fixed 1024 B SPS / VPS
   * buffers. The payload must exceed the whole sps/pps/vps + control tail of the
   * instance struct so an unclamped copy runs off the END of the GObject
   * allocation (where ASan's redzone lives), not merely into an adjacent field -
   * an intra-object spill ASan cannot see. 4096 clears that >2 KB tail with
   * margin. OVERSIZED_VPS is H.265-only (VPS exists only in H.265). */
  size_t sps_payload = (mode == MOCK_UVC_FRAME_OVERSIZED_SPS) ? 4096 : 12;
  size_t vps_payload = (mode == MOCK_UVC_FRAME_OVERSIZED_VPS) ? 4096 : 8;

  if (fmt == UVC_FRAME_FORMAT_H265) {
    n += append_nal_h265(buf + n, 32, vps_payload);  /* VPS */
    n += append_nal_h265(buf + n, 33, sps_payload);  /* SPS */
    n += append_nal_h265(buf + n, 34, 8);            /* PPS */
    n += append_nal_h265(buf + n, 20, 48);           /* IDR_W_RADL */
  } else {
    n += append_nal_h264(buf + n, 7, sps_payload);   /* SPS */
    n += append_nal_h264(buf + n, 8, 4);             /* PPS */
    n += append_nal_h264(buf + n, 5, 48);            /* IDR slice */
  }
  return n;
}

/* -------------------------------------------------------------------------- */
/* Feeder thread.                                                             */
/* -------------------------------------------------------------------------- */

uint8_t *mock_uvc_load_es(const char *path, size_t *length) {
  *length = 0;
  FILE *file = fopen(path, "rb");
  if (!file)
    return NULL;
  uint8_t *bytes = NULL;
  long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
  if (size > 0 && fseek(file, 0, SEEK_SET) == 0) {
    bytes = malloc((size_t)size);
    if (bytes && fread(bytes, 1, (size_t)size, file) == (size_t)size)
      *length = (size_t)size;
    else {
      free(bytes);
      bytes = NULL;
    }
  }
  fclose(file);
  return bytes;
}

static void *feeder_main(void *arg) {
  uvc_device_handle_t *h = arg;

  pthread_mutex_lock(&g_lock);
  enum uvc_frame_format fmt = g_frame_format;
  mock_uvc_frame_mode_t mode = g_frame_mode;
  int max_frames = g_max_frames;
  int loss_notices = g_loss_notices;
  void (*notice_hook)(void) = g_notice_hook;
  int frame_interval_us = g_frame_interval_us;
  pthread_mutex_unlock(&g_lock);

  /* Real-bitstream replay (env MOCK_UVC_ES_FILE): load one Annex-B access unit
   * from disk and feed it verbatim on every callback instead of the crafted
   * zero-filled NALs. The crafted units are fine for tests that terminate at
   * `... ! fakesink`, but a real downstream parser (h264parse before mpegtsmux)
   * rejects the zero-filled SPS as a broken bit stream. Pointing this at a tiny
   * encoder-produced IDR (SPS+PPS+IDR) lets the element drive the real
   * cerastream mux topology end to end. Off by default: when the env is unset
   * es_buf stays NULL and the crafted path below is unchanged. */
  uint8_t *es_buf = NULL;
  size_t es_len = 0;
  const char *es_file = getenv("MOCK_UVC_ES_FILE");
  if (es_file != NULL && *es_file != '\0') {
    es_buf = mock_uvc_load_es(es_file, &es_len);
    if (!es_buf) {
      fprintf(stderr, "MOCK_UVC_ES_FILE: missing, empty or unreadable input\n");
      return NULL;
    }
  }

  for (;;) {
    pthread_mutex_lock(&h->lock);
    int run = h->running;
    pthread_mutex_unlock(&h->lock);
    if (!run) {
      if (mode == MOCK_UVC_FRAME_LOST_AT_STOP && h->notify_loss) {
        h->cb(NULL, h->user_ptr);
        if (notice_hook)
          notice_hook();
      }
      break;
    }

    pthread_mutex_lock(&g_lock);
    int delivered = g_frames_delivered;
    pthread_mutex_unlock(&g_lock);

    /* SILENT: the stream started successfully and the endpoint never delivers. */
    if (mode == MOCK_UVC_FRAME_SILENT) {
      break;
    }

    if (mode == MOCK_UVC_FRAME_LOST && delivered >= max_frames) {
      for (int i = 0; h->notify_loss && i < loss_notices; i++) {
        h->cb(NULL, h->user_ptr);
        if (notice_hook)
          notice_hook();
      }
      break;
    }

    /* DISCONNECT: deliver up to the silence point, then go quiet (no NULL). */
    if (mode == MOCK_UVC_FRAME_DISCONNECT &&
        delivered >= (max_frames > 0 ? max_frames : 1)) {
      break;
    }

    size_t len;
    uint8_t *frame_data;
    if (es_buf != NULL) {
      frame_data = es_buf;
      len = es_len;
    } else {
      len = craft_access_unit(h->frame_buf, fmt, mode, delivered);
      frame_data = h->frame_buf;
    }

    uvc_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.data = frame_data;
    frame.data_bytes = len;
    frame.frame_format = fmt;
    frame.width = 1920;
    frame.height = 1080;
    frame.source = h;
    frame.library_owns_data = 1;
    frame.sequence = (uint32_t)delivered;

    h->cb(&frame, h->user_ptr);

    pthread_mutex_lock(&g_lock);
    g_frames_delivered++;
    delivered = g_frames_delivered;
    pthread_mutex_unlock(&g_lock);

    if (mode != MOCK_UVC_FRAME_DISCONNECT && mode != MOCK_UVC_FRAME_LOST &&
        max_frames > 0 && delivered >= max_frames) {
      break;
    }

    usleep(frame_interval_us); /* inter-frame cadence; MOCK_UVC_FRAME_INTERVAL_US */
  }
  free(es_buf);
  return NULL;
}

/* -------------------------------------------------------------------------- */
/* libuvc API surface used by the element.                                    */
/* -------------------------------------------------------------------------- */

static uvc_device_t *mock_new_device(uvc_context_t *ctx, int index) {
  uvc_device_t *dev = calloc(1, sizeof(*dev));
  dev->ctx = ctx;
  dev->index = index;
  dev->refcount = 1;
  if (ctx->device_count < MOCK_MAX_DEVICES)
    ctx->devices[ctx->device_count++] = dev;
  return dev;
}

uvc_error_t uvc_init(uvc_context_t **ctx, struct libusb_context *usb_ctx) {
  pthread_mutex_lock(&g_lock);
  g_uvc_init_count++;
  pthread_mutex_unlock(&g_lock);
  (void)usb_ctx;
  pthread_mutex_lock(&g_lock);
  apply_env_overrides_locked();
  pthread_mutex_unlock(&g_lock);

  uvc_error_t refused = injected_failure(MOCK_UVC_STEP_INIT);
  if (refused != UVC_SUCCESS)
    return refused;

  uvc_context_t *c = calloc(1, sizeof(*c));
  if (!c)
    return UVC_ERROR_NO_MEM;
  *ctx = c;
  return UVC_SUCCESS;
}

void uvc_exit(uvc_context_t *ctx) {
  if (!ctx)
    return;
  /* Device-list arrays are released by uvc_free_device_list(); the context owns
   * only the device objects. */
  for (int i = 0; i < ctx->device_count; i++)
    free(ctx->devices[i]);
  free(ctx);
}

uvc_error_t uvc_get_device_list(uvc_context_t *ctx, uvc_device_t ***devs) {
  if (!ctx)
    return UVC_ERROR_INVALID_PARAM;

  uvc_error_t refused = injected_failure(MOCK_UVC_STEP_FIND);
  if (refused != UVC_SUCCESS)
    return refused;

  pthread_mutex_lock(&g_lock);
  int n = g_device_count;
  pthread_mutex_unlock(&g_lock);

  if (n > MOCK_MAX_DEVICES)
    n = MOCK_MAX_DEVICES;

  uvc_device_t **list = calloc((size_t)n + 1, sizeof(*list));
  if (!list)
    return UVC_ERROR_NO_MEM;
  for (int i = 0; i < n; i++)
    list[i] = mock_new_device(ctx, i);
  list[n] = NULL;

  /* The element owns this array and must release it via uvc_free_device_list();
   * track only an outstanding count so a test can prove every list is freed
   * exactly once (ref-before-free, no leak, no double free). */
  pthread_mutex_lock(&g_lock);
  g_device_lists_outstanding++;
  pthread_mutex_unlock(&g_lock);

  *devs = list;
  return UVC_SUCCESS;
}

uvc_error_t uvc_find_devices(uvc_context_t *ctx, uvc_device_t ***devs,
                             int vid, int pid, const char *sn) {
  (void)vid; (void)pid; (void)sn;
  uvc_error_t rc = uvc_get_device_list(ctx, devs);
  if (rc != UVC_SUCCESS)
    return rc;
  if ((*devs)[0] == NULL) {
    uvc_free_device_list(*devs, 1);
    *devs = NULL;
    return UVC_ERROR_NO_DEVICE;
  }
  /* The fork tries a descriptor open for every UVC candidate, even unfiltered. */
  for (int i = 0; (*devs)[i] != NULL; i++) {
    uvc_device_descriptor_t *desc = NULL;
    if (uvc_get_device_descriptor((*devs)[i], &desc) == UVC_SUCCESS)
      uvc_free_device_descriptor(desc);
  }
  return UVC_SUCCESS;
}

void uvc_unref_device(uvc_device_t *dev) {
  if (dev && dev->refcount > 0)
    dev->refcount--;
  /* Storage is owned by the context and reclaimed in uvc_exit(). */
}

void uvc_ref_device(uvc_device_t *dev) {
  if (dev)
    dev->refcount++;
}

void uvc_free_device_list(uvc_device_t **list, uint8_t unref_devices) {
  if (!list)
    return;
  if (unref_devices) {
    for (int i = 0; list[i] != NULL; i++)
      uvc_unref_device(list[i]);
  }
  free(list);
  pthread_mutex_lock(&g_lock);
  if (g_device_lists_outstanding > 0)
    g_device_lists_outstanding--;
  pthread_mutex_unlock(&g_lock);
}

/* Models real libuvc: allocate a descriptor the caller releases with
 * uvc_free_device_descriptor(). serialNumber is a heap copy (NULL when the
 * device reports no serial), matching the lifetime the element's matcher frees. */
uvc_error_t uvc_get_device_descriptor(uvc_device_t *dev,
                                      uvc_device_descriptor_t **desc) {
  if (!dev || !desc)
    return UVC_ERROR_INVALID_PARAM;
  uvc_device_descriptor_t *d = calloc(1, sizeof(*d));
  if (!d)
    return UVC_ERROR_NO_MEM;
  pthread_mutex_lock(&g_lock);
  int idx = dev->index;
  if (idx >= 0 && idx < MOCK_MAX_DEVICES) {
    g_descriptor_open_mask |= UINT32_C(1) << idx;
    g_descriptor_open_count++;
    d->idVendor = g_dev_vid[idx];
    d->idProduct = g_dev_pid[idx];
    if (g_dev_serial[idx][0] != '\0')
      d->serialNumber = strdup(g_dev_serial[idx]);
  }
  pthread_mutex_unlock(&g_lock);
  *desc = d;
  return UVC_SUCCESS;
}

void uvc_free_device_descriptor(uvc_device_descriptor_t *desc) {
  if (!desc)
    return;
  free((void *)desc->serialNumber);
  free(desc);
}

uint8_t uvc_get_bus_number(uvc_device_t *dev) {
  if (!dev)
    return 0;
  pthread_mutex_lock(&g_lock);
  uint8_t b = (dev->index >= 0 && dev->index < MOCK_MAX_DEVICES)
                  ? g_dev_bus[dev->index] : 0;
  pthread_mutex_unlock(&g_lock);
  return b;
}

uint8_t uvc_get_device_address(uvc_device_t *dev) {
  if (!dev)
    return 0;
  pthread_mutex_lock(&g_lock);
  uint8_t a = (dev->index >= 0 && dev->index < MOCK_MAX_DEVICES)
                  ? g_dev_addr[dev->index] : 0;
  pthread_mutex_unlock(&g_lock);
  return a;
}

static bool parse_modes(uvc_device_handle_t *h, const char *s) {
  for (int i = 0, used = 0; i < 5; i++) {
    uvc_frame_desc_t *f = &h->ladder_frame[i];
    if (sscanf(s, " %hux%hu@%n", &f->wWidth, &f->wHeight, &used) != 2)
      return true;
    s += used;
    if (sscanf(s, "%u-%u/%u%n", &f->dwMinFrameInterval, &f->dwMaxFrameInterval,
               &f->dwFrameIntervalStep, &used) == 3) {
      s += used;
    } else {
      uint32_t *next = f->intervals = h->ladder_intervals[i];
      const size_t slots = sizeof(h->ladder_intervals[i]) / sizeof(*next);
      do {
        if (next == f->intervals + slots - 1 || sscanf(s, "%u%n", next, &used) != 1)
          return false;
        next++;
        s += used;
      } while (*s == ',' && *++s);
      *next = 0;
    }
    *(i ? &f[-1].next : &h->fmt_desc.frame_descs) = f;
  }
  return true;
}

uvc_error_t uvc_open(uvc_device_t *dev, uvc_device_handle_t **devh) {
  if (!dev || !devh)
    return UVC_ERROR_INVALID_PARAM;
  /* A device unref'd to zero is freed by real libuvc; opening it then is a
   * use-after-free. Reject it so a missing ref-before-free fails loudly here. */
  if (dev->refcount <= 0)
    return UVC_ERROR_NO_DEVICE;

  /* Injected open failure (Task 8): once g_uvc_open_fail_after successful opens
   * have happened, fail every further open so the reconnect retry loop exhausts.
   * Counted before the early return so attempts (incl. failures) are observable. */
  pthread_mutex_lock(&g_lock);
  g_uvc_open_attempts++;
  bool inject_fail =
      (g_uvc_open_fail_after >= 0 && g_uvc_open_count >= g_uvc_open_fail_after);
  if (!inject_fail && g_reopen_fail_next > 0) {
    g_reopen_fail_next--;
    inject_fail = true;
  }
  uvc_error_t refused = injected_failure_locked(MOCK_UVC_STEP_OPEN);
  pthread_mutex_unlock(&g_lock);
  if (inject_fail)
    return UVC_ERROR_NO_DEVICE;
  if (refused != UVC_SUCCESS)
    return refused;

  uvc_device_handle_t *h = calloc(1, sizeof(*h));
  if (!h)
    return UVC_ERROR_NO_MEM;
  h->dev = dev;
  pthread_mutex_init(&h->lock, NULL);
  h->frame_buf = malloc(MOCK_FRAME_BUF_CAP);
  if (!h->frame_buf) {
    pthread_mutex_destroy(&h->lock);
    free(h);
    return UVC_ERROR_NO_MEM;
  }

  pthread_mutex_lock(&g_lock);
  enum uvc_frame_format fmt = g_frame_format;
  mock_uvc_format_mode_t format_mode = g_format_mode;
  uint16_t geom_width = g_geom_width;
  uint16_t geom_height = g_geom_height;
  uint32_t geom_interval = g_geom_interval;
  pthread_mutex_unlock(&g_lock);

  /* One 1080p frame descriptor; its interval shape and fourcc vary by
   * format_mode so negotiate()'s edge cases can be exercised. */
  memset(&h->frame_desc, 0, sizeof(h->frame_desc));
  h->frame_desc.bDescriptorSubtype = UVC_VS_FRAME_FRAME_BASED;
  h->frame_desc.wWidth = 1920;
  h->frame_desc.wHeight = 1080;
  h->frame_desc.next = NULL;

  switch (format_mode) {
    case MOCK_UVC_FORMAT_ZERO_DEVICE_INTERVAL:
      /* No interval list; device min/max interval are zero (1e7 / 0 = SIGFPE). */
      h->frame_desc.intervals = NULL;
      h->frame_desc.dwMinFrameInterval = 0;
      h->frame_desc.dwMaxFrameInterval = 0;
      break;
    case MOCK_UVC_FORMAT_ZERO_FRAMERATE:
      /* One interval long enough that 1e7 / interval truncates to 0 fps. */
      h->intervals[0] = 20000000; /* 100ns units -> 0.5 fps -> 0 after int div */
      h->intervals[1] = 0;
      h->frame_desc.intervals = h->intervals;
      h->frame_desc.dwMinFrameInterval = 20000000;
      h->frame_desc.dwMaxFrameInterval = 20000000;
      break;
    case MOCK_UVC_FORMAT_CUSTOM_GEOMETRY:
      h->frame_desc.wWidth = geom_width;
      h->frame_desc.wHeight = geom_height;
      h->intervals[0] = geom_interval;
      h->intervals[1] = 0;
      h->frame_desc.intervals = h->intervals;
      h->frame_desc.dwMinFrameInterval = geom_interval;
      h->frame_desc.dwMaxFrameInterval = geom_interval;
      break;
    default:
      h->intervals[0] = 333333; /* 100ns units -> 30 fps */
      h->intervals[1] = 0;
      h->frame_desc.intervals = h->intervals;
      h->frame_desc.dwMinFrameInterval = 333333;
      h->frame_desc.dwMaxFrameInterval = 333333;
      break;
  }

  memset(&h->fmt_desc, 0, sizeof(h->fmt_desc));
  if (format_mode == MOCK_UVC_FORMAT_NO_CODEC ||
      format_mode == MOCK_UVC_FORMAT_MULTI_NO_CODEC) {
    /* A format the element does not handle, so negotiate() finds no codec. */
    memcpy(h->fmt_desc.fourccFormat, "MJPG", 4);
  } else {
    memcpy(h->fmt_desc.fourccFormat,
           fmt == UVC_FRAME_FORMAT_H265 ? "H265" : "H264", 4);
  }
  h->fmt_desc.frame_descs = &h->frame_desc;
  h->fmt_desc.next = NULL;

  if (format_mode == MOCK_UVC_FORMAT_OSMO_LADDER) {
    /* Transcribed from the byte-verified 2ca3:0023 descriptor dump: bFrameIndex
     * 1..5 in the device's own order, with the exact dwFrameInterval values. The
     * 100ns intervals map to 60/50/48/30/25/24 fps. */
    static const struct {
      uint16_t w, h;
      uint32_t intervals[7];
    } ladder[5] = {
      { 1280,  720, { 333333, 400000, 0 } },
      { 1920, 1080, { 333333, 400000, 416666, 0 } },
      {  720, 1280, { 333333, 400000, 0 } },
      { 1080, 1920, { 333333, 400000, 416666, 0 } },
      { 3840, 2160, { 166666, 200000, 208333, 333333, 400000, 416666, 0 } },
    };

    memset(h->ladder_frame, 0, sizeof(h->ladder_frame));
    for (int i = 0; i < 5; i++) {
      memcpy(h->ladder_intervals[i], ladder[i].intervals,
             sizeof(ladder[i].intervals));
      h->ladder_frame[i].bDescriptorSubtype = UVC_VS_FRAME_FRAME_BASED;
      h->ladder_frame[i].bFrameIndex = (uint8_t) (i + 1);
      h->ladder_frame[i].wWidth = ladder[i].w;
      h->ladder_frame[i].wHeight = ladder[i].h;
      h->ladder_frame[i].intervals = h->ladder_intervals[i];
      h->ladder_frame[i].dwMinFrameInterval = ladder[i].intervals[0];
      h->ladder_frame[i].next = (i + 1 < 5) ? &h->ladder_frame[i + 1] : NULL;

      uint32_t max_interval = 0;
      for (int k = 0; ladder[i].intervals[k] != 0; k++) {
        max_interval = ladder[i].intervals[k];
      }
      h->ladder_frame[i].dwMaxFrameInterval = max_interval;
    }

    h->fmt_desc.frame_descs = &h->ladder_frame[0];
  }

  if (format_mode == MOCK_UVC_FORMAT_MULTI_NO_CODEC) {
    /* Chain two more non-codec formats after the MJPG head, each with a distinct
     * resolution and interval, so negotiate()'s descriptor inventory has several
     * entries to enumerate (fourcc + per-frame WxH + interval range). */
    memset(h->extra_frame, 0, sizeof(h->extra_frame));
    memset(h->extra_fmt, 0, sizeof(h->extra_fmt));

    h->extra_frame[0].bDescriptorSubtype = UVC_VS_FRAME_UNCOMPRESSED;
    h->extra_frame[0].wWidth = 1280;
    h->extra_frame[0].wHeight = 720;
    h->extra_frame[0].dwMinFrameInterval = 333333; /* 30 fps */
    h->extra_frame[0].dwMaxFrameInterval = 333333;
    memcpy(h->extra_fmt[0].fourccFormat, "YUY2", 4);
    h->extra_fmt[0].frame_descs = &h->extra_frame[0];
    h->extra_fmt[0].next = &h->extra_fmt[1];

    h->extra_frame[1].bDescriptorSubtype = UVC_VS_FRAME_UNCOMPRESSED;
    h->extra_frame[1].wWidth = 640;
    h->extra_frame[1].wHeight = 480;
    h->extra_frame[1].dwMinFrameInterval = 333333;  /* 30 fps */
    h->extra_frame[1].dwMaxFrameInterval = 666666;  /* 15 fps (a real range) */
    memcpy(h->extra_fmt[1].fourccFormat, "NV12", 4);
    h->extra_fmt[1].frame_descs = &h->extra_frame[1];
    h->extra_fmt[1].next = NULL;

    h->fmt_desc.next = &h->extra_fmt[0];
  }

  pthread_mutex_lock(&g_lock);
  if (!parse_modes(h, g_modes)) {
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_destroy(&h->lock);
    free(h->frame_buf);
    free(h);
    return UVC_ERROR_INVALID_PARAM;
  }
  g_uvc_open_count++;
  g_opened_device_index = dev->index;
  pthread_mutex_unlock(&g_lock);

#ifdef MOCK_LIBUSB_TEARDOWN
  h->usb_handle = mock_libusb_alloc_handle();
#endif
  *devh = h;
  return UVC_SUCCESS;
}

void uvc_close(uvc_device_handle_t *devh) {
  if (!devh)
    return;
  /* Ensure the feeder is stopped even if the element forgot to. */
  if (devh->started) {
    pthread_mutex_lock(&devh->lock);
    devh->running = 0;
    pthread_mutex_unlock(&devh->lock);
    pthread_join(devh->feeder, NULL);
    devh->started = 0;
  }

#ifdef MOCK_LIBUSB_TEARDOWN
  /* Model real libuvc: uvc_close() closes the underlying libusb handle. If
   * force_usb_release() already closed it, this is the double-close ASan catches. */
  if (devh->usb_handle) {
    libusb_close((struct libusb_device_handle *)devh->usb_handle);
    devh->usb_handle = NULL;
  }
#endif

  pthread_mutex_lock(&g_lock);
  g_uvc_close_count++;
  pthread_mutex_unlock(&g_lock);

  pthread_mutex_destroy(&devh->lock);
  free(devh->frame_buf);
  free(devh);
}

uvc_error_t uvc_check_response(uvc_device_handle_t *devh, unsigned int timeout_ms) {
  if (!devh)
    return UVC_ERROR_INVALID_PARAM;
  pthread_mutex_lock(&g_lock);
  g_question_count++;
  uvc_error_t res = injected_failure_locked(MOCK_UVC_STEP_ANSWER);
  if (timeout_ms && g_answer_time >= timeout_ms)
    res = UVC_ERROR_TIMEOUT;
  pthread_mutex_unlock(&g_lock);
  return res;
}

const uvc_format_desc_t *uvc_get_format_descs(uvc_device_handle_t *devh) {
  if (!devh)
    return NULL;
  return &devh->fmt_desc;
}

/* interval 0: libuvc finds no such mode and asks the camera nothing. */
static uvc_error_t mock_negotiate(uvc_device_handle_t *devh, uvc_stream_ctrl_t *ctrl,
                                  int width, int height, int fps, uint32_t interval) {
  if (!devh || !ctrl)
    return UVC_ERROR_INVALID_PARAM;

  uint64_t rate = (width > 0 && height > 0 && fps > 0)
                      ? (uint64_t)width * (uint64_t)height * (uint64_t)fps
                      : 0;

  pthread_mutex_lock(&g_lock);
  g_format_size_call_count++;

  uvc_error_t refused = injected_failure_locked(MOCK_UVC_STEP_NEGOTIATE);
  if (refused != UVC_SUCCESS) {
    g_last_format_size_result = refused;
    pthread_mutex_unlock(&g_lock);
    return refused;
  }

  /* One-shot injection, ahead of the stale-readback model: these are the error
   * codes a probe retry must propagate rather than absorb. */
  if (g_first_probe_error != UVC_SUCCESS) {
    uvc_error_t injected = g_first_probe_error;
    g_first_probe_error = UVC_SUCCESS;
    g_last_format_size_result = injected;
    pthread_mutex_unlock(&g_lock);
    return injected;
  }

  /* The measured asymmetry: only a mode LARGER than the committed one is
   * rejected, and only on its FIRST probe. Same/smaller never is, which is why
   * the comparison is one-sided rather than an equality against the previous
   * mode. */
  if (interval == 0 ||
      (g_probe_mode == MOCK_UVC_PROBE_STALE_READBACK && rate > g_committed_rate
      && !(g_stale_pending && g_stale_pending_rate == rate))) {
    g_stale_pending = true;
    g_stale_pending_rate = rate;
    g_last_format_size_result = UVC_ERROR_INVALID_MODE;
    pthread_mutex_unlock(&g_lock);
    return UVC_ERROR_INVALID_MODE;
  }

  /* An accepted probe leaves the device committed to the mode it asked for. */
  g_committed_rate = rate;
  g_stale_pending = false;
  g_stale_pending_rate = 0;
  g_last_format_size_result = UVC_SUCCESS;
  if (g_answer != 0)
    interval = g_answer == MOCK_UVC_EMPTY ? 0 : g_answer;
  pthread_mutex_unlock(&g_lock);

  memset(ctrl, 0, sizeof(*ctrl));
  ctrl->bFormatIndex = 1;
  ctrl->bFrameIndex = 1;
  ctrl->dwFrameInterval = interval;
  ctrl->dwMaxVideoFrameSize = MOCK_FRAME_BUF_CAP;
  /* Device-negotiated payload (the value real libuvc writes back from the
   * probe/commit GET_CUR). The element streams on this unless its max-payload
   * property overrides it via uvc_probe_stream_ctrl() below. */
  ctrl->dwMaxPayloadTransferSize = MOCK_DEVICE_DEFAULT_PAYLOAD;
  return UVC_SUCCESS;
}

/* libuvc asks for the first listed interval that cuts to fps, or for that of fps. */
uvc_error_t uvc_get_stream_ctrl_format_size(uvc_device_handle_t *devh,
                                            uvc_stream_ctrl_t *ctrl,
                                            enum uvc_frame_format format,
                                            int width, int height, int fps) {
  (void)format;
  if (fps <= 0)
    return UVC_ERROR_INVALID_PARAM;
  mock_uvc_note("fps %d; ", fps);
  for (const uvc_frame_desc_t *f = devh ? devh->fmt_desc.frame_descs : NULL; f; f = f->next)
    for (const uint32_t *i = f->intervals; i && *i; i++)
      if (f->wWidth == width && f->wHeight == height && 10000000 / *i == (uint32_t)fps)
        return mock_negotiate(devh, ctrl, width, height, fps, *i);
  return mock_negotiate(devh, ctrl, width, height, fps, 10000000 / (uint32_t)fps);
}

/* The fork refuses to choose between two streams. */
uvc_error_t uvc_get_stream_ctrl_format_size_interval(uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl, enum uvc_frame_format format, int width, int height,
    uint32_t interval) {
  int streams = 0;
  (void)format;
  mock_uvc_note("exact %u; ", interval);
  for (const uvc_frame_desc_t *f = devh->fmt_desc.frame_descs; f; f = f->next)
    streams += f->wWidth == width && f->wHeight == height;
  return mock_negotiate(devh, ctrl, width, height, 1, streams == 1 ? interval : 0);
}

/* Model the device's probe/commit GET_CUR write-back for a host-proposed
 * dwMaxPayloadTransferSize: ACCEPT leaves the proposed value in place (device
 * honored the SET_CUR; GET_CUR echoes it back), REJECT overwrites it with the
 * device-default value (device clamped/refused it) so the element observes a
 * read-back mismatch and falls back. Every other ctrl field is left untouched. */
uvc_error_t uvc_probe_stream_ctrl(uvc_device_handle_t *devh,
                                  uvc_stream_ctrl_t *ctrl) {
  if (!devh || !ctrl)
    return UVC_ERROR_INVALID_PARAM;
  pthread_mutex_lock(&g_lock);
  g_probe_call_count++;
  mock_uvc_payload_mode_t mode = g_payload_mode;
  uint32_t answer = g_hint_answer;
  pthread_mutex_unlock(&g_lock);
  mock_uvc_note("hint %u; ", ctrl->dwFrameInterval);
  if (answer != 0)
    ctrl->dwFrameInterval = answer == MOCK_UVC_EMPTY ? 0 : answer;

  if (mode == MOCK_UVC_PAYLOAD_REJECT)
    ctrl->dwMaxPayloadTransferSize = MOCK_DEVICE_DEFAULT_PAYLOAD;
  return UVC_SUCCESS;
}

/* Fork A2 API. Records the requested count and the call tally, then mirrors the
 * fork contract: NULL handle -> INVALID_PARAM, a set while the stream is running
 * -> BUSY (the element must apply it before uvc_start_streaming). The clamp to
 * [2,100] lives in the element; the mock accepts any value the element passes. */
uvc_error_t uvc_set_transfer_buffers(uvc_device_handle_t *devh, uint8_t count) {
  if (!devh)
    return UVC_ERROR_INVALID_PARAM;

  pthread_mutex_lock(&g_lock);
  g_transfer_buffers_call_count++;
  g_last_transfer_buffers = count;
  pthread_mutex_unlock(&g_lock);

  pthread_mutex_lock(&devh->lock);
  int running = devh->running;
  pthread_mutex_unlock(&devh->lock);
  if (running)
    return UVC_ERROR_BUSY;

  return UVC_SUCCESS;
}

uvc_error_t uvc_start_streaming(uvc_device_handle_t *devh,
                                uvc_stream_ctrl_t *ctrl,
                                uvc_frame_callback_t *cb, void *user_ptr,
                                uint8_t flags) {
  if (!devh || !cb)
    return UVC_ERROR_INVALID_PARAM;
  mock_uvc_note("run %u; ", ctrl ? ctrl->dwFrameInterval : 0);

  pthread_mutex_lock(&g_lock);
  uvc_error_t inject = g_start_streaming_result;
  pthread_mutex_unlock(&g_lock);
  if (inject != UVC_SUCCESS)
    return inject;

  devh->notify_loss = (flags & UVC_STREAM_NOTIFY_LOSS) != 0;
  pthread_mutex_lock(&g_lock);
  g_frames_delivered = 0;
  g_last_started_payload = (ctrl != NULL) ? ctrl->dwMaxPayloadTransferSize : 0;
  g_last_started_transfer_buffers = g_last_transfer_buffers;
  g_start_count++;
  g_notified_start_count += devh->notify_loss;
  pthread_mutex_unlock(&g_lock);

  devh->cb = cb;
  devh->user_ptr = user_ptr;
  pthread_mutex_lock(&devh->lock);
  devh->running = 1;
  pthread_mutex_unlock(&devh->lock);

  if (pthread_create(&devh->feeder, NULL, feeder_main, devh) != 0) {
    pthread_mutex_lock(&devh->lock);
    devh->running = 0;
    pthread_mutex_unlock(&devh->lock);
    return UVC_ERROR_OTHER;
  }
  devh->started = 1;
  return UVC_SUCCESS;
}

bool mock_uvc_feed_once(uvc_frame_callback_t *cb, void *user) {
  uint8_t frame_buf[MOCK_FRAME_BUF_CAP];
  uvc_device_handle_t h = {.lock = PTHREAD_MUTEX_INITIALIZER, .frame_buf = frame_buf};
  mock_uvc_reset();
  mock_uvc_set_max_frames(1);
  bool started = uvc_start_streaming(&h, NULL, cb, user, 0) == UVC_SUCCESS;
  bool joined = started && pthread_join(h.feeder, NULL) == 0;
  pthread_mutex_destroy(&h.lock);
  return joined;
}

void uvc_stop_streaming(uvc_device_handle_t *devh) {
  if (!devh || !devh->started)
    return;
  pthread_mutex_lock(&devh->lock);
  devh->running = 0;
  pthread_mutex_unlock(&devh->lock);
  pthread_join(devh->feeder, NULL);
  devh->started = 0;
}

/* The element passes the result straight to libusb. Returns NULL by default so
 * force_usb_release() short-circuits (no libusb in this build); the USB-teardown
 * test returns a mock handle instead so the real release path is exercised. */
struct libusb_device_handle *uvc_get_libusb_handle(uvc_device_handle_t *devh) {
#ifdef MOCK_LIBUSB_TEARDOWN
  return devh ? (struct libusb_device_handle *)devh->usb_handle : NULL;
#else
  (void)devh;
  return NULL;
#endif
}

const char *uvc_strerror(uvc_error_t err) {
  switch (err) {
    case UVC_SUCCESS: return "Success (no error)";
    case UVC_ERROR_IO: return "Input/output error";
    case UVC_ERROR_INVALID_PARAM: return "Invalid parameter";
    case UVC_ERROR_NO_DEVICE: return "No such device";
    case UVC_ERROR_NOT_FOUND: return "Entity not found";
    case UVC_ERROR_NO_MEM: return "Insufficient memory";
    case UVC_ERROR_NOT_SUPPORTED: return "Operation not supported";
    default: return "Unknown error (mock)";
  }
}

/* -------------------------------------------------------------------------- */
/* PTZ stubs.                                                                 */
/* -------------------------------------------------------------------------- */

static int32_t ptz_pick_i32(enum uvc_req_code req, int32_t cur, int32_t mn,
                            int32_t mx) {
  switch (req) {
    case UVC_GET_MIN: return mn;
    case UVC_GET_MAX: return mx;
    case UVC_GET_RES: return 1;
    default: return cur;
  }
}

static uint16_t ptz_pick_u16(enum uvc_req_code req, uint16_t cur, uint16_t mn,
                             uint16_t mx) {
  switch (req) {
    case UVC_GET_MIN: return mn;
    case UVC_GET_MAX: return mx;
    case UVC_GET_RES: return 1;
    default: return cur;
  }
}

/* Whether the camera answers this PTZ request. Call with g_lock held. */
static bool ptz_answers_locked(void) {
  if (!g_camera_terminal)
    g_unaddressed_requests++;
  return g_camera_terminal && g_ptz_supported;
}

const uvc_input_terminal_t *uvc_get_camera_terminal(uvc_device_handle_t *devh) {
  static const uvc_input_terminal_t terminal = {
      .bTerminalID = MOCK_CAMERA_TERMINAL, .wTerminalType = UVC_ITT_CAMERA};
  (void)devh;
  pthread_mutex_lock(&g_lock);
  bool present = g_camera_terminal;
  pthread_mutex_unlock(&g_lock);
  return present ? &terminal : NULL;
}

uvc_error_t uvc_set_pantilt_abs(uvc_device_handle_t *devh, int32_t pan,
                                int32_t tilt) {
  if (!devh)
    return UVC_ERROR_NO_DEVICE;
  pthread_mutex_lock(&g_lock);
  if (!ptz_answers_locked()) {
    pthread_mutex_unlock(&g_lock);
    return UVC_ERROR_NOT_SUPPORTED;
  }
  g_pan_cur = pan;
  g_tilt_cur = tilt;
  pthread_mutex_unlock(&g_lock);
  return UVC_SUCCESS;
}

uvc_error_t uvc_get_pantilt_abs(uvc_device_handle_t *devh, int32_t *pan,
                                int32_t *tilt, enum uvc_req_code req_code) {
  if (!devh || !pan || !tilt)
    return UVC_ERROR_NO_DEVICE;
  pthread_mutex_lock(&g_lock);
  if (!ptz_answers_locked()) {
    pthread_mutex_unlock(&g_lock);
    return UVC_ERROR_NOT_SUPPORTED;
  }
  *pan = ptz_pick_i32(req_code, g_pan_cur, g_pan_min, g_pan_max);
  *tilt = ptz_pick_i32(req_code, g_tilt_cur, g_tilt_min, g_tilt_max);
  pthread_mutex_unlock(&g_lock);
  return UVC_SUCCESS;
}

uvc_error_t uvc_set_zoom_abs(uvc_device_handle_t *devh, uint16_t focal_length) {
  if (!devh)
    return UVC_ERROR_NO_DEVICE;
  pthread_mutex_lock(&g_lock);
  if (!ptz_answers_locked()) {
    pthread_mutex_unlock(&g_lock);
    return UVC_ERROR_NOT_SUPPORTED;
  }
  g_zoom_cur = focal_length;
  pthread_mutex_unlock(&g_lock);
  return UVC_SUCCESS;
}

uvc_error_t uvc_get_zoom_abs(uvc_device_handle_t *devh, uint16_t *focal_length,
                             enum uvc_req_code req_code) {
  if (!devh || !focal_length)
    return UVC_ERROR_NO_DEVICE;
  pthread_mutex_lock(&g_lock);
  if (!ptz_answers_locked()) {
    pthread_mutex_unlock(&g_lock);
    return UVC_ERROR_NOT_SUPPORTED;
  }
  *focal_length = ptz_pick_u16(req_code, g_zoom_cur, g_zoom_min, g_zoom_max);
  pthread_mutex_unlock(&g_lock);
  return UVC_SUCCESS;
}

/* The two getters above as the camera sends them: little-endian bytes and their count. */
int uvc_get_ctrl(uvc_device_handle_t *devh, uint8_t unit, uint8_t ctrl, void *data,
                 int len, enum uvc_req_code req_code) {
  bool is_zoom = ctrl == UVC_CT_ZOOM_ABSOLUTE_CONTROL;
  int size = is_zoom ? 2 : 8;
  int32_t pan = 0, tilt = 0;
  uint16_t zoom = 0;
  uvc_error_t res = is_zoom ? uvc_get_zoom_abs(devh, &zoom, req_code)
                            : uvc_get_pantilt_abs(devh, &pan, &tilt, req_code);
  if (res != UVC_SUCCESS)
    return res;
  if (unit != MOCK_CAMERA_TERMINAL || len != size ||
      (!is_zoom && ctrl != UVC_CT_PANTILT_ABSOLUTE_CONTROL))
    return UVC_ERROR_PIPE; /* not a request this camera knows */

  uint64_t bits = is_zoom ? zoom : (uint64_t)(uint32_t)tilt << 32 | (uint32_t)pan;
  for (int i = 0; i < size; i++)
    ((uint8_t *)data)[i] = (uint8_t)(bits >> (8 * i));
  return size;
}
