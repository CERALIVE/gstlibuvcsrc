/* Disconnect-detection and opt-in reconnect tests for the libuvch264src element
 * (Task 18). Like test_pts_monotonic.c, this statically links the element
 * translation units, the libuvc mock, and the driver into ONE executable and
 * registers the element type directly, so the mock feeder drives the real
 * create() disconnect path in the test process and the mock's open counter is
 * observable in-process (mock_uvc_open_count).
 *
 *   test_disconnect_error   With reconnect off (the default), a device that goes
 *                           silent mid-stream must surface as a RESOURCE/READ bus
 *                           error. The mock's DISCONNECT mode delivers one frame
 *                           then stops feeding, so create() detects sustained
 *                           silence. The plugin also opts in to libuvc's single
 *                           NULL frame on irreversible stream loss. The LOST
 *                           tests cover that notice separately.
 *
 *   test_reconnect_resume   With reconnect=TRUE, the same silent-source scenario
 *                           must NOT error: the element tears the dead handle
 *                           down and reopens it. The test simulates a successful
 *                           replug by switching the mock to a healthy feed once
 *                           the first frame has been seen, then asserts the
 *                           device was reopened (open count grew) and frames
 *                           resumed flowing.
 *
 * GST_CHECKS selects a single test per ctest invocation (see tests/CMakeLists.txt).
 */

#include <gst/check/gstcheck.h>
#include <libusb-1.0/libusb.h>

#include "gstlibuvch264src.h"
#include "mock_libuvc.h"

/* gstcheck.h installs its own GST_CAT_DEFAULT (check_debug); drop it so the
 * element's internal header can install the element category without a warning.
 * The internal header exposes the instance struct, the reconnect() entry point,
 * and the backoff test seam the backoff-timing tests below drive directly. */
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"

/* The teardown-order variant links a dedicated libusb mock (MOCK_LIBUSB_TEARDOWN)
 * so uvc_close() models the single libusb_close() and the close counters prove
 * force_usb_release() never double-closed on the reconnect path. The plain
 * variant links the real libusb and skips those assertions. */
#ifdef MOCK_LIBUSB_TEARDOWN
#include "mock_libusb.h"
#endif

/* H.264 NAL unit types (the mock streams H.264 by default). The re-gate test
 * reads the leading NAL type of each emitted buffer to prove the IDR gate
 * dropped the resumed stream's leading non-IDR slices. */
#define NAL_NON_IDR 1
#define NAL_IDR     5
#define NAL_SPS     7

/* The harness blanks GST_PLUGIN_SYSTEM_PATH; load just core-elements so fakesink
 * is available without scanning unrelated plugins. */
static void
load_core_elements (void)
{
  const gchar *core_plugin = g_getenv ("GST_COREELEMENTS_PLUGIN");
  if (core_plugin != NULL && *core_plugin != '\0') {
    GError *lerr = NULL;
    GstPlugin *p = gst_plugin_load_file (core_plugin, &lerr);
    fail_unless (p != NULL, "could not load core-elements plugin '%s': %s",
        core_plugin, lerr ? lerr->message : "(unknown)");
    gst_object_unref (p);
  }
}

/* The element is linked in, not loaded from a plugin .so; register its type once
 * so gst_element_factory_make() finds it. */
static void
register_element (void)
{
  static gboolean registered = FALSE;
  if (!registered) {
    fail_unless (gst_element_register (NULL, "libuvch264src", GST_RANK_NONE,
            GST_TYPE_LIBUVC_H264_SRC), "failed to register libuvch264src");
    registered = TRUE;
  }
}

static gint buffers_seen;       /* atomic: buffers that reached the sink */

static GstPadProbeReturn
count_buffer_probe (GstPad * pad, GstPadProbeInfo * info, gpointer user_data)
{
  (void) pad;
  (void) user_data;
  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER)
    g_atomic_int_inc (&buffers_seen);
  return GST_PAD_PROBE_OK;
}

static GstElement *
build_pipeline (GstElement ** src_out)
{
  GstElement *pipeline = gst_pipeline_new ("reconnect-pipeline");
  GstElement *src = gst_element_factory_make ("libuvch264src", "src");
  GstElement *sink = gst_element_factory_make ("fakesink", "sink");

  fail_unless (pipeline != NULL && src != NULL && sink != NULL,
      "failed to create test elements");
  g_object_set (sink, "sync", FALSE, NULL);

  gst_bin_add_many (GST_BIN (pipeline), src, sink, NULL);
  fail_unless (gst_element_link (src, sink), "failed to link src ! sink");

  GstPad *pad = gst_element_get_static_pad (sink, "sink");
  fail_unless (pad != NULL, "fakesink has no sink pad");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER, count_buffer_probe, NULL,
      NULL);
  gst_object_unref (pad);

  /* The bin owns src; the caller borrows the pointer while the pipeline lives. */
  if (src_out != NULL)
    *src_out = src;
  return pipeline;
}

/* ------------------------------------------------------------------------- */
/* test_disconnect_error                                                     */
/* ------------------------------------------------------------------------- */

GST_START_TEST (test_disconnect_error)
{
  load_core_elements ();
  register_element ();
  mock_uvc_reset ();
  /* One frame, then the feed goes silent - the mock's stand-in for an unplug. */
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
  mock_uvc_set_max_frames (1);

  g_atomic_int_set (&buffers_seen, 0);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline (&src);
  /* reconnect defaults to FALSE, so the disconnect must surface as an error. */

  fail_unless (gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE, "could not set pipeline to PLAYING");

  /* DISCONNECT_TIMEOUT_COUNT (5) consecutive 1 s pop timeouts must elapse before
   * create() declares the disconnect, so allow generous headroom past ~5 s. */
  GstBus *bus = gst_element_get_bus (pipeline);
  GstMessage *msg = gst_bus_timed_pop_filtered (bus, 12 * GST_SECOND,
      GST_MESSAGE_ERROR | GST_MESSAGE_EOS);

  gboolean is_disconnect_error = FALSE;
  if (msg != NULL && GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR) {
    GError *gerr = NULL;
    gchar *dbg = NULL;
    gst_message_parse_error (msg, &gerr, &dbg);
    /* The element posts its RESOURCE/READ disconnect error before returning
     * GST_FLOW_ERROR, so it is the first ERROR on the bus. */
    is_disconnect_error =
        g_error_matches (gerr, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_READ);
    g_clear_error (&gerr);
    g_free (dbg);
  }
  if (msg != NULL)
    gst_message_unref (msg);
  gst_object_unref (bus);

  /* Tear down before asserting: a failed fail_unless() longjmps past teardown
   * under CK_FORK=no, leaving the streaming task alive until the ctest timeout. */
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);

  fail_unless (msg != NULL,
      "expected a disconnect error within 12 s, got none "
      "(create() never detected the silent source)");
  fail_unless (is_disconnect_error,
      "expected GST_RESOURCE_ERROR_READ on disconnect; got a different message");
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* test_reconnect_resume                                                     */
/* ------------------------------------------------------------------------- */

GST_START_TEST (test_reconnect_resume)
{
  load_core_elements ();
  register_element ();
  mock_uvc_reset ();
  /* Start in DISCONNECT mode (one frame, then silence) so the first feeder goes
   * quiet and create() detects a disconnect. */
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
  mock_uvc_set_max_frames (1);

  g_atomic_int_set (&buffers_seen, 0);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline (&src);
  g_object_set (src, "reconnect", TRUE, NULL);

  fail_unless (gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE, "could not set pipeline to PLAYING");

  /* Wait for the first (pre-disconnect) frame. Its arrival proves the first
   * feeder already ran in DISCONNECT mode and has now gone silent, so switching
   * the mock to a healthy feed below only affects the reopened stream. */
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (g_atomic_int_get (&buffers_seen) < 1
      && g_get_monotonic_time () < deadline) {
    g_usleep (2 * G_TIME_SPAN_MILLISECOND);
  }
  fail_unless (g_atomic_int_get (&buffers_seen) >= 1,
      "the initial stream never delivered a frame");

  /* Simulate a successful replug: the reopened device feeds healthy frames
   * continuously. The reconnect feeder reads this when uvc_start_streaming
   * spawns it, so the resumed stream runs without going silent again. */
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_VALID);
  mock_uvc_set_max_frames (0);

  gint baseline = g_atomic_int_get (&buffers_seen);

  /* The element should detect the disconnect (~5 s), back off (~1 s), reopen,
   * and resume. Wait for frames to flow well past the single pre-disconnect one
   * AND for a second uvc_open() to confirm a real reopen happened. Fail fast if
   * an error reaches the bus instead (reconnect should suppress it). */
  GstBus *bus = gst_element_get_bus (pipeline);
  gboolean resumed = FALSE;
  gboolean errored = FALSE;
  deadline = g_get_monotonic_time () + 40 * G_TIME_SPAN_SECOND;
  while (g_get_monotonic_time () < deadline) {
    GstMessage *msg =
        gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (msg != NULL) {
      errored = (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR);
      gst_message_unref (msg);
      break;
    }
    if (g_atomic_int_get (&buffers_seen) >= baseline + 5
        && mock_uvc_open_count () >= 2) {
      resumed = TRUE;
      break;
    }
    g_usleep (20 * G_TIME_SPAN_MILLISECOND);
  }
  gint final_buffers = g_atomic_int_get (&buffers_seen);
  gint open_count = mock_uvc_open_count ();
  gst_object_unref (bus);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);

  fail_unless (!errored,
      "reconnect=TRUE should suppress the disconnect error, but the pipeline "
      "errored out");
  fail_unless (open_count >= 2,
      "expected the device to be reopened (open count >= 2), got %d", open_count);
  fail_unless (resumed && final_buffers >= baseline + 5,
      "stream did not resume after reconnect: %d buffers (baseline %d), "
      "open count %d", final_buffers, baseline, open_count);
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* Wedged-device port-reset recovery                                          */
/*                                                                            */
/* A UVC device can go silent while still fully present on the bus: it answers */
/* every control transfer but delivers nothing on the streaming endpoint.      */
/* Measured on a DJI Osmo Pocket 3 after the holding process died without      */
/* uvc_close(); a close/reopen does NOT clear it, only a USB port reset does.  */
/* These cases pin the recovery contract with `reconnect` at its default FALSE,*/
/* because that is how cerastream runs the element.                            */
/* ------------------------------------------------------------------------- */

static gint reset_hook_calls;   /* atomic: gst_libuvc_h264_src_reset_silent_device hits */
static gint reset_hook_status;  /* libusb status the hook returns */

static gint
recording_reset_hook (GstLibuvcH264Src * self)
{
  (void) self;
  g_atomic_int_inc (&reset_hook_calls);
  return g_atomic_int_get (&reset_hook_status);
}

/* Drive a silent source with reconnect OFF and report what the element did.
 * `hook_status` is the libusb status the port reset reports. */
typedef struct
{
  gint reset_calls;
  gint open_count;
  gint buffers_after;
  gboolean errored;
  gboolean exact_bus;
} WedgeResult;

static void
run_wedge_scenario (gint hook_status, gboolean replug_heals,
                    gboolean auto_port_reset, WedgeResult * out)
{
  load_core_elements ();
  register_element ();
  mock_uvc_reset ();
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
  mock_uvc_set_max_frames (1);

  g_atomic_int_set (&buffers_seen, 0);
  g_atomic_int_set (&reset_hook_calls, 0);
  g_atomic_int_set (&reset_hook_status, hook_status);
  gst_libuvc_h264_src_set_reset_device_hook (recording_reset_hook);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline (&src);
  if (out->exact_bus) {
    mock_uvc_set_device_count (2);
    mock_uvc_set_device_descriptor (0, 0x2222, 0x1001, "123456789ABCDEF", 1, 7);
    mock_uvc_set_device_descriptor (1, 0x2222, 0x1001, "123456789ABCDEF", 3, 7);
    g_object_set (src, "index", "bus:3:7", NULL);
  }
  /* reconnect stays FALSE: the recovery under test must not need the opt-in. */
  if (!auto_port_reset)
    g_object_set (src, "auto-port-reset", FALSE, NULL);

  fail_unless (gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE, "could not set pipeline to PLAYING");

  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (g_atomic_int_get (&buffers_seen) < 1
      && g_get_monotonic_time () < deadline) {
    g_usleep (2 * G_TIME_SPAN_MILLISECOND);
  }

  if (replug_heals) {
    /* The reset cleared the wedge: the reopened device streams normally. */
    mock_uvc_set_frame_mode (MOCK_UVC_FRAME_VALID);
    mock_uvc_set_max_frames (0);
  }

  gint baseline = g_atomic_int_get (&buffers_seen);
  GstBus *bus = gst_element_get_bus (pipeline);
  gboolean errored = FALSE;
  deadline = g_get_monotonic_time () + 30 * G_TIME_SPAN_SECOND;
  while (g_get_monotonic_time () < deadline) {
    GstMessage *msg =
        gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (msg != NULL) {
      errored = (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR);
      gst_message_unref (msg);
      break;
    }
    if (replug_heals && g_atomic_int_get (&buffers_seen) >= baseline + 5
        && mock_uvc_open_count () >= 2) {
      break;
    }
    g_usleep (20 * G_TIME_SPAN_MILLISECOND);
  }

  out->reset_calls = g_atomic_int_get (&reset_hook_calls);
  out->open_count = mock_uvc_open_count ();
  out->buffers_after = g_atomic_int_get (&buffers_seen) - baseline;
  out->errored = errored;
  gst_object_unref (bus);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
}

GST_START_TEST (test_wedged_device_reset_recovers)
{
  WedgeResult res = {0};
  run_wedge_scenario (0 /* LIBUSB_SUCCESS */ , TRUE, TRUE, &res);

  fail_unless (res.reset_calls == 1,
      "a silent source must trigger exactly one port reset with reconnect off, "
      "got %d", res.reset_calls);
  fail_unless (res.open_count >= 2,
      "the reset must be followed by a reopen (open count >= 2), got %d",
      res.open_count);
  fail_unless (!res.errored,
      "a recoverable wedge must NOT surface as a disconnect error");
  fail_unless (res.buffers_after >= 5,
      "frames must resume after the port reset, got %d new buffers",
      res.buffers_after);
}

GST_END_TEST;

GST_START_TEST (test_bus_reset_recovers_without_descriptor_opens)
{
  WedgeResult res = {.exact_bus = TRUE};
  run_wedge_scenario (LIBUSB_SUCCESS, TRUE, TRUE, &res);
  fail_unless (res.reset_calls == 1 && !res.errored && res.buffers_after >= 5,
      "reset must restore camera B's frames");
  fail_unless (mock_uvc_open_attempt_count () == 2 &&
      mock_uvc_opened_device_index () == 1 && mock_uvc_descriptor_open_mask () == 0,
      "start, negotiation and reset must only open camera B at its exact address");
}

GST_END_TEST;

GST_START_TEST (test_wedged_device_reset_is_one_shot)
{
  WedgeResult res = {0};
  /* The reset succeeds but the device stays silent, so no frame ever re-arms the
   * one-shot. The element must give up and report the disconnect rather than
   * resetting the port in a loop. */
  run_wedge_scenario (0 /* LIBUSB_SUCCESS */ , FALSE, TRUE, &res);

  fail_unless (res.reset_calls == 1,
      "the port reset must fire at most once per silence episode, got %d",
      res.reset_calls);
  fail_unless (res.errored,
      "a device that stays silent after the reset must still surface the "
      "disconnect error");
}

GST_END_TEST;

GST_START_TEST (test_absent_device_reset_fails_through)
{
  WedgeResult res = {0};
  /* LIBUSB_ERROR_NO_DEVICE: the device really is gone, so the port reset cannot
   * happen. This is the negative control — the recovery must not swallow, delay
   * past its single attempt, or otherwise mask a genuine unplug. */
  run_wedge_scenario (LIBUSB_ERROR_NO_DEVICE, FALSE, TRUE, &res);

  fail_unless (res.reset_calls == 1,
      "expected exactly one reset attempt, got %d", res.reset_calls);
  fail_unless (res.open_count == 1,
      "a failed port reset must NOT be followed by a reopen, got open count %d",
      res.open_count);
  fail_unless (res.errored,
      "a genuinely absent device must still surface the disconnect error");
}

GST_END_TEST;

GST_START_TEST (test_wedged_device_auto_port_reset_disabled)
{
  WedgeResult res = {0};
  /* The opt-out must skip the reset entirely and use the existing disconnect
   * error path. The default path above intentionally remains unset/TRUE. */
  run_wedge_scenario (0 /* LIBUSB_SUCCESS */ , FALSE, FALSE, &res);

  fail_unless (res.reset_calls == 0,
      "auto-port-reset=false must not issue a port reset, got %d calls",
      res.reset_calls);
  fail_unless (res.errored,
      "auto-port-reset=false must fall through to the disconnect error");
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* Deep-recovery ladder ordering (Task 11)                                    */
/*                                                                            */
/* A port reset can leave a device that never re-enumerates. The rung below it */
/* is opt-in, one-shot, and reachable ONLY once the reset AND every reopen in  */
/* the budget have failed — these cases pin that position in the ladder, not   */
/* the sysfs writes themselves (those are proven against a synthetic tree in   */
/* test_usb_port_recovery.c, and against hardware in task-11-board-proof.md).  */
/* ------------------------------------------------------------------------- */

static gint ladder_seq;         /* atomic: hands out monotonic step numbers */
static gint ladder_reset_step;  /* step at which the port reset fired, 0 = never */
static gint ladder_deep_step;   /* step at which the deep rung fired, 0 = never */
static gint ladder_reset_calls;
static gint ladder_deep_calls;
static gint ladder_deep_outcome;
static gint ladder_heal_after_deep;
static gint ladder_heal_after_reset;

/* The reset lands and the device DOES come back on the bus — it just delivers
 * nothing, which is the only shape in which the settle pass can genuinely
 * exhaust and hand over to the escalation. `heal_after_reset` instead makes it
 * stream, so the first pass succeeds and the escalation must stay unreached. */
static gint
ladder_reset_hook (GstLibuvcH264Src * self)
{
  (void) self;
  if (g_atomic_int_add (&ladder_reset_calls, 1) == 0) {
    if (g_atomic_int_get (&ladder_heal_after_reset)) {
      mock_uvc_set_frame_mode (MOCK_UVC_FRAME_VALID);
    } else {
      mock_uvc_set_frame_mode (MOCK_UVC_FRAME_SILENT);
    }
    mock_uvc_set_max_frames (0);
  }
  g_atomic_int_set (&ladder_reset_step, g_atomic_int_add (&ladder_seq, 1) + 1);
  return 0;                     /* LIBUSB_SUCCESS */
}

/* Collapse the re-enumeration micro-backoff so a case costs its budget, not its
 * poll schedule. */
static gint64
ladder_poll_hook (GstLibuvcH264Src * self, gint attempt, guint interval_ms)
{
  (void) self;
  (void) attempt;
  (void) interval_ms;
  return 0;
}

static UsbDeepRecoveryOutcome
ladder_deep_hook (GstLibuvcH264Src * self)
{
  (void) self;
  g_atomic_int_inc (&ladder_deep_calls);
  g_atomic_int_set (&ladder_deep_step, g_atomic_int_add (&ladder_seq, 1) + 1);
  if (g_atomic_int_get (&ladder_heal_after_deep)) {
    mock_uvc_set_frame_mode (MOCK_UVC_FRAME_VALID);
    mock_uvc_set_max_frames (0);
  }
  return (UsbDeepRecoveryOutcome) g_atomic_int_get (&ladder_deep_outcome);
}

typedef struct
{
  gint reset_calls;
  gint deep_calls;
  gint reset_step;
  gint deep_step;
  gint buffers_after;
  gboolean errored;
} LadderResult;

/* Drive one silence episode with reconnect off. `heal_after_reset` makes the
 * device stream again the moment the reset lands (so the first settle pass
 * succeeds and the deep rung must never be reached); `heal_after_deep` does the
 * same from inside the deep hook (so only the SECOND pass can succeed). */
static void
run_ladder_scenario (gboolean enable_deep, UsbDeepRecoveryOutcome outcome,
    gboolean heal_after_reset, gboolean heal_after_deep, LadderResult * out)
{
  load_core_elements ();
  register_element ();
  mock_uvc_reset ();
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
  mock_uvc_set_max_frames (1);

  g_atomic_int_set (&buffers_seen, 0);
  g_atomic_int_set (&ladder_seq, 0);
  g_atomic_int_set (&ladder_reset_step, 0);
  g_atomic_int_set (&ladder_deep_step, 0);
  g_atomic_int_set (&ladder_reset_calls, 0);
  g_atomic_int_set (&ladder_deep_calls, 0);
  g_atomic_int_set (&ladder_deep_outcome, (gint) outcome);
  g_atomic_int_set (&ladder_heal_after_deep, heal_after_deep);
  g_atomic_int_set (&ladder_heal_after_reset, heal_after_reset);
  gst_libuvc_h264_src_set_reset_device_hook (ladder_reset_hook);
  gst_libuvc_h264_src_set_reset_poll_hook (ladder_poll_hook);
  gst_libuvc_h264_src_set_deep_recovery_hook (ladder_deep_hook);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline (&src);
  /* A short budget so each settle pass exhausts quickly; the ordering under
   * test is independent of how long either pass is given. */
  g_object_set (src, "reset-settle-max-ms", 400, NULL);
  if (enable_deep)
    g_object_set (src, "deep-port-recovery", TRUE, NULL);

  fail_unless (gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE, "could not set pipeline to PLAYING");

  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (g_atomic_int_get (&buffers_seen) < 1
      && g_get_monotonic_time () < deadline) {
    g_usleep (2 * G_TIME_SPAN_MILLISECOND);
  }

  gint baseline = g_atomic_int_get (&buffers_seen);
  GstBus *bus = gst_element_get_bus (pipeline);
  gboolean errored = FALSE;
  deadline = g_get_monotonic_time () + 40 * G_TIME_SPAN_SECOND;
  while (g_get_monotonic_time () < deadline) {
    GstMessage *msg =
        gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (msg != NULL) {
      errored = (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR);
      gst_message_unref (msg);
      break;
    }
    if ((heal_after_reset || heal_after_deep)
        && g_atomic_int_get (&buffers_seen) >= baseline + 5) {
      break;
    }
    g_usleep (20 * G_TIME_SPAN_MILLISECOND);
  }

  out->reset_calls = g_atomic_int_get (&ladder_reset_calls);
  out->deep_calls = g_atomic_int_get (&ladder_deep_calls);
  out->reset_step = g_atomic_int_get (&ladder_reset_step);
  out->deep_step = g_atomic_int_get (&ladder_deep_step);
  out->buffers_after = g_atomic_int_get (&buffers_seen) - baseline;
  out->errored = errored;
  gst_object_unref (bus);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
  gst_libuvc_h264_src_set_reset_poll_hook (NULL);
  gst_libuvc_h264_src_set_deep_recovery_hook (NULL);
}

GST_START_TEST (test_deep_recovery_defaults_off)
{
  register_element ();
  GstElement *src = gst_element_factory_make ("libuvch264src", NULL);
  fail_unless (src != NULL, "could not create the element");

  gboolean enabled = TRUE;
  g_object_get (src, "deep-port-recovery", &enabled, NULL);
  fail_if (enabled,
      "deep-port-recovery must default to FALSE: the escalation is proven to "
      "fire on hardware but NOT proven to recover a device stuck at -71");

  gst_object_unref (src);
}

GST_END_TEST;

GST_START_TEST (test_deep_recovery_not_run_when_disabled)
{
  LadderResult res;
  run_ladder_scenario (FALSE, USB_DEEP_RECOVERY_PORT_CYCLED, FALSE, FALSE,
      &res);

  fail_unless (res.reset_calls == 1,
      "the port reset must still fire exactly once, got %d", res.reset_calls);
  fail_unless (res.deep_calls == 0,
      "the default-off rung must never write USB sysfs, got %d calls",
      res.deep_calls);
  fail_unless (res.errored,
      "an unrecovered wedge must still surface the disconnect error");
}

GST_END_TEST;

GST_START_TEST (test_deep_recovery_runs_after_the_reset_not_before)
{
  LadderResult res;
  run_ladder_scenario (TRUE, USB_DEEP_RECOVERY_PORT_CYCLED, FALSE, FALSE, &res);

  fail_unless (res.reset_calls == 1,
      "the reset rung must still fire exactly once, got %d", res.reset_calls);
  fail_unless (res.deep_calls == 1,
      "the deep rung must fire once when the reset and its reopens both fail, "
      "got %d", res.deep_calls);
  fail_unless (res.reset_step > 0 && res.deep_step > res.reset_step,
      "the deep rung is an ESCALATION: it must run strictly after the port "
      "reset (reset at step %d, deep at step %d)", res.reset_step,
      res.deep_step);
  fail_unless (res.errored,
      "a device that stays silent through both rungs must still surface the "
      "disconnect error");
}

GST_END_TEST;

GST_START_TEST (test_deep_recovery_skipped_when_the_reset_recovers)
{
  LadderResult res;
  run_ladder_scenario (TRUE, USB_DEEP_RECOVERY_PORT_CYCLED, TRUE, FALSE, &res);

  fail_unless (res.reset_calls == 1,
      "expected exactly one port reset, got %d", res.reset_calls);
  fail_unless (res.deep_calls == 0,
      "a wedge the reset already cleared must never escalate, got %d calls",
      res.deep_calls);
  fail_if (res.errored,
      "a recovered wedge must not surface as a disconnect error");
  fail_unless (res.buffers_after >= 5,
      "frames must resume after the reset, got %d new buffers",
      res.buffers_after);
}

GST_END_TEST;

GST_START_TEST (test_deep_recovery_retries_once_and_can_recover)
{
  LadderResult res;
  /* The device comes back only once the escalation has run, so a frame after
   * this point can have arrived through nothing but the post-escalation pass. */
  run_ladder_scenario (TRUE, USB_DEEP_RECOVERY_PORT_CYCLED, FALSE, TRUE, &res);

  fail_unless (res.deep_calls == 1,
      "the deep rung is a ONE-SHOT per silence episode, got %d calls",
      res.deep_calls);
  fail_if (res.errored,
      "a device that returns after the escalation must not surface a "
      "disconnect error");
  fail_unless (res.buffers_after >= 5,
      "the escalation must be followed by a real settle pass that proves "
      "recovery with delivered frames, got %d new buffers", res.buffers_after);
}

GST_END_TEST;

GST_START_TEST (test_deep_recovery_refusal_falls_through_honestly)
{
  LadderResult res;
  /* The rung declined to act (a hub carrying another device). The element must
   * report the disconnect rather than spend a second budget on nothing. */
  run_ladder_scenario (TRUE, USB_DEEP_RECOVERY_REFUSED_SHARED_HUB, FALSE, TRUE,
      &res);

  fail_unless (res.deep_calls == 1,
      "the rung must be consulted exactly once, got %d", res.deep_calls);
  fail_unless (res.errored,
      "a refused escalation must fall through to the disconnect error, not "
      "silently retry as though it had acted");
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* Readiness-based reset policy (Task 14)                                     */
/*                                                                            */
/* The recovery no longer waits a fixed, device-measured settle before its one */
/* reopen. It polls re-enumeration with micro-backoff, reopens, and then       */
/* requires an ACTUAL frame before calling the device recovered - all inside   */
/* the `reset-settle-max-ms` budget. These cases pin each half of that         */
/* contract, plus the two properties that bound it.                            */
/* ------------------------------------------------------------------------- */

/* Private to the element; these pin the contract and must track the element's
 * RESET_SETTLE_MAX_MS_DEFAULT / RESET_REARM_FRAMES_DEFAULT / RESET_POLL_MAX_MS. */
#define EXPECTED_SETTLE_MAX_MS 8000
#define EXPECTED_REARM_FRAMES 30
#define EXPECTED_POLL_MAX_MS 200

static gint poll_hook_calls;
static guint recorded_polls[64];
static gint64 poll_first_us;
static gint64 poll_last_us;

/* What the reset hook should do to the mock the moment the port reset fires -
 * i.e. how the device behaves once it has been reset. */
typedef enum
{
  RESET_THEN_VANISH_THEN_HEAL,  /* re-enumerates only after a few polls */
  RESET_THEN_GONE,              /* never re-enumerates */
  RESET_THEN_SILENT,            /* re-enumerates, opens, starts, delivers nothing */
  RESET_THEN_BOUNDED_FEED,      /* re-enumerates and delivers a fixed frame count */
  RESET_THEN_REOPEN_FLAKY,      /* re-enumerates, refuses the first reopens, then streams */
} ResetOutcome;

static ResetOutcome reset_outcome;
static gint reset_heal_after_polls;
static gint reset_bounded_frames;

static gint
policy_reset_hook (GstLibuvcH264Src * self)
{
  (void) self;
  if (g_atomic_int_add (&reset_hook_calls, 1) == 0) {
    switch (reset_outcome) {
      case RESET_THEN_VANISH_THEN_HEAL:
        mock_uvc_set_device_count (0);
        mock_uvc_set_frame_mode (MOCK_UVC_FRAME_VALID);
        mock_uvc_set_max_frames (0);
        break;
      case RESET_THEN_GONE:
        mock_uvc_set_device_count (0);
        break;
      case RESET_THEN_SILENT:
        mock_uvc_set_frame_mode (MOCK_UVC_FRAME_SILENT);
        mock_uvc_set_max_frames (0);
        break;
      case RESET_THEN_BOUNDED_FEED:
        mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
        mock_uvc_set_max_frames (reset_bounded_frames);
        break;
      case RESET_THEN_REOPEN_FLAKY:
        mock_uvc_set_reopen_fail_count (2);
        mock_uvc_set_frame_mode (MOCK_UVC_FRAME_VALID);
        mock_uvc_set_max_frames (0);
        break;
    }
  }
  return g_atomic_int_get (&reset_hook_status);
}

/* Records every readiness-poll interval and collapses the wall-clock wait,
 * mirroring record_and_skip_backoff. Heals the device on the configured poll so
 * a test can prove the poll - not a fixed sleep - is what ends the wait. */
static gint64
record_readiness_poll (GstLibuvcH264Src * self, gint attempt, guint interval_ms)
{
  (void) self;
  (void) attempt;
  gint n = g_atomic_int_add (&poll_hook_calls, 1);
  if (n < (gint) G_N_ELEMENTS (recorded_polls))
    recorded_polls[n] = interval_ms;
  gint64 now = g_get_monotonic_time ();
  if (n == 0)
    poll_first_us = now;
  poll_last_us = now;

  if (reset_outcome == RESET_THEN_VANISH_THEN_HEAL
      && n + 1 >= reset_heal_after_polls)
    mock_uvc_set_device_count (1);

  /* RESET_THEN_GONE measures the budget, so it must burn real time. */
  return reset_outcome == RESET_THEN_GONE
      ? (gint64) interval_ms * G_TIME_SPAN_MILLISECOND : 0;
}

typedef struct
{
  gint reset_calls;
  gint poll_calls;
  gint open_count;
  gint init_count;
  gint buffers_after;
  gboolean errored;
} PolicyResult;

static void
run_policy_scenario (ResetOutcome outcome, guint settle_max_ms,
    guint rearm_frames, gint heal_after_polls, gint bounded_frames,
    PolicyResult * out)
{
  load_core_elements ();
  register_element ();
  mock_uvc_reset ();
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
  mock_uvc_set_max_frames (1);

  g_atomic_int_set (&buffers_seen, 0);
  g_atomic_int_set (&reset_hook_calls, 0);
  g_atomic_int_set (&reset_hook_status, 0 /* LIBUSB_SUCCESS */ );
  g_atomic_int_set (&poll_hook_calls, 0);
  reset_outcome = outcome;
  reset_heal_after_polls = heal_after_polls;
  reset_bounded_frames = bounded_frames;
  poll_first_us = poll_last_us = 0;

  gst_libuvc_h264_src_set_reset_device_hook (policy_reset_hook);
  gst_libuvc_h264_src_set_reset_poll_hook (record_readiness_poll);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline (&src);
  /* reconnect stays FALSE: this recovery must not need the opt-in ladder. */
  g_object_set (src, "reset-settle-max-ms", settle_max_ms,
      "reset-rearm-frames", rearm_frames, NULL);

  fail_unless (gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE, "could not set pipeline to PLAYING");

  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (g_atomic_int_get (&buffers_seen) < 1
      && g_get_monotonic_time () < deadline) {
    g_usleep (2 * G_TIME_SPAN_MILLISECOND);
  }

  gint baseline = g_atomic_int_get (&buffers_seen);
  GstBus *bus = gst_element_get_bus (pipeline);
  gboolean errored = FALSE;
  deadline = g_get_monotonic_time () + 45 * G_TIME_SPAN_SECOND;
  while (g_get_monotonic_time () < deadline) {
    GstMessage *msg =
        gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (msg != NULL) {
      errored = (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR);
      gst_message_unref (msg);
      break;
    }
    if (outcome == RESET_THEN_VANISH_THEN_HEAL
        && g_atomic_int_get (&buffers_seen) >= baseline + 5)
      break;
    if (outcome == RESET_THEN_BOUNDED_FEED
        && g_atomic_int_get (&reset_hook_calls) >= 2)
      break;
    if (outcome == RESET_THEN_REOPEN_FLAKY
        && g_atomic_int_get (&buffers_seen) >= baseline + 5)
      break;
    g_usleep (20 * G_TIME_SPAN_MILLISECOND);
  }

  out->reset_calls = g_atomic_int_get (&reset_hook_calls);
  out->poll_calls = g_atomic_int_get (&poll_hook_calls);
  out->open_count = mock_uvc_open_count ();
  out->init_count = mock_uvc_init_count ();
  out->buffers_after = g_atomic_int_get (&buffers_seen) - baseline;
  out->errored = errored;
  gst_object_unref (bus);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
  gst_libuvc_h264_src_set_reset_poll_hook (NULL);
}

GST_START_TEST (test_reset_policy_property_defaults)
{
  register_element ();

  GstElement *src = gst_element_factory_make ("libuvch264src", "src");
  fail_unless (src != NULL, "failed to create the element");

  guint settle = 0, rearm = 0;
  g_object_get (src, "reset-settle-max-ms", &settle,
      "reset-rearm-frames", &rearm, NULL);
  fail_unless (settle == EXPECTED_SETTLE_MAX_MS,
      "reset-settle-max-ms default should be %d ms, got %u",
      EXPECTED_SETTLE_MAX_MS, settle);
  fail_unless (rearm == EXPECTED_REARM_FRAMES,
      "reset-rearm-frames default should be %d, got %u",
      EXPECTED_REARM_FRAMES, rearm);

  g_object_set (src, "reset-settle-max-ms", 1234u, "reset-rearm-frames", 7u,
      NULL);
  g_object_get (src, "reset-settle-max-ms", &settle,
      "reset-rearm-frames", &rearm, NULL);

  gst_object_unref (src);

  fail_unless (settle == 1234, "reset-settle-max-ms read back %u", settle);
  fail_unless (rearm == 7, "reset-rearm-frames read back %u", rearm);
}

GST_END_TEST;

GST_START_TEST (test_reset_readiness_polls_reenumeration)
{
  PolicyResult res;
  /* The reset re-enumerates the device: it is GONE from uvc_find_devices() for
   * the first few polls and only then comes back. A fixed settle would either
   * overshoot or burn its one reopen too early; the poll must be what ends the
   * wait, and the recovery must succeed as soon as the device reappears. */
  run_policy_scenario (RESET_THEN_VANISH_THEN_HEAL, EXPECTED_SETTLE_MAX_MS,
      EXPECTED_REARM_FRAMES, 3, 0, &res);

  fail_unless (res.reset_calls == 1,
      "the port reset must stay one-shot, got %d", res.reset_calls);
  fail_unless (res.poll_calls >= 3,
      "expected the re-enumeration poll to run at least 3 times before the "
      "device returned, got %d", res.poll_calls);
  fail_unless (!res.errored,
      "a device that re-enumerated inside the budget must not error out");
  fail_unless (res.open_count >= 2,
      "the recovery must reopen once the device re-enumerated, got open "
      "count %d", res.open_count);
  fail_unless (res.buffers_after >= 5,
      "frames must resume after the readiness-gated reopen, got %d",
      res.buffers_after);

  gint n = MIN (res.poll_calls, (gint) G_N_ELEMENTS (recorded_polls));
  for (gint i = 1; i < n; i++) {
    fail_unless (recorded_polls[i] >= recorded_polls[i - 1],
        "poll interval %u followed %u - the micro-backoff must not shrink",
        recorded_polls[i], recorded_polls[i - 1]);
  }
  for (gint i = 0; i < n; i++) {
    fail_unless (recorded_polls[i] <= EXPECTED_POLL_MAX_MS,
        "poll interval %u exceeds the %d ms micro-backoff cap",
        recorded_polls[i], EXPECTED_POLL_MAX_MS);
  }
}

GST_END_TEST;

GST_START_TEST (test_reset_readiness_bounded_by_property)
{
  PolicyResult res;
  /* The device never comes back. The wait must be bounded by
   * reset-settle-max-ms - the PROPERTY, not the 8 s default - and then fail
   * through to the normal disconnect error. */
  run_policy_scenario (RESET_THEN_GONE, 400, EXPECTED_REARM_FRAMES, 0, 0, &res);

  gint64 polled_us = poll_last_us - poll_first_us;

  fail_unless (res.reset_calls == 1,
      "expected exactly one port reset, got %d", res.reset_calls);
  fail_unless (res.poll_calls >= 1,
      "the recovery must poll for re-enumeration at least once");
  fail_unless (res.open_count == 1,
      "a device that never re-enumerated must never be reopened, got open "
      "count %d", res.open_count);
  fail_unless (res.errored,
      "an unrecoverable device must still surface the disconnect error");
  fail_unless (polled_us < 3 * G_TIME_SPAN_SECOND,
      "readiness polling ran %" G_GINT64_FORMAT " us - the 400 ms "
      "reset-settle-max-ms property did not bound it", polled_us);
}

GST_END_TEST;

GST_START_TEST (test_reset_requires_frame_delivery)
{
  PolicyResult res;
  /* The reopened device answers everything and streams NOTHING - the measured
   * wedge. A successful uvc_start_streaming() is therefore not proof of
   * recovery: the policy must keep retrying inside the budget and then fail
   * through, rather than declaring success on the first clean start. */
  run_policy_scenario (RESET_THEN_SILENT, 3000, EXPECTED_REARM_FRAMES, 0, 0,
      &res);

  fail_unless (res.reset_calls == 1,
      "the port reset must stay one-shot across every reopen, got %d",
      res.reset_calls);
  fail_unless (res.open_count >= 3,
      "a clean uvc_start_streaming() that delivers no frame must NOT be "
      "accepted as recovery - expected further reopen attempts inside the "
      "budget, got open count %d", res.open_count);
  fail_unless (res.errored,
      "a device that never delivers a frame must surface the disconnect error");
}

GST_END_TEST;

GST_START_TEST (test_reset_survives_transient_reopen_failure)
{
  PolicyResult res;
  /* The device is re-enumerating: it is back in the device list but refuses the
   * first couple of opens. That is a device still coming back, NOT a verdict -
   * so a failed reopen must cost one retry, not the whole recovery. Found on
   * hardware, where the first reopen after a real port reset routinely fails
   * while the budget still has seconds left. */
  run_policy_scenario (RESET_THEN_REOPEN_FLAKY, EXPECTED_SETTLE_MAX_MS,
      EXPECTED_REARM_FRAMES, 0, 0, &res);

  fail_unless (res.reset_calls == 1,
      "the port reset must stay one-shot, got %d", res.reset_calls);
  fail_unless (!res.errored,
      "a reopen that fails while the budget still has time left must be "
      "retried, not treated as an unrecoverable device");
  fail_unless (res.buffers_after >= 5,
      "frames must resume once the device finally accepts a reopen, got %d",
      res.buffers_after);
}

GST_END_TEST;

GST_START_TEST (test_reset_refreshes_libuvc_context)
{
  PolicyResult res;
  /* MEASURED on hardware: after a real port reset the device re-enumerates, and
   * the libuvc context that was open across the reset can no longer open it -
   * a FRESH process could stream again 14.4 s in while the element, holding its
   * original context, still could not after 30 s. So the recovery must discard
   * the context and re-init, exactly as a fresh process would. */
  run_policy_scenario (RESET_THEN_VANISH_THEN_HEAL, EXPECTED_SETTLE_MAX_MS,
      EXPECTED_REARM_FRAMES, 3, 0, &res);

  fail_unless (res.init_count >= 2,
      "the recovery must re-init the libuvc context after the device "
      "re-enumerated (a context held across the reset cannot see it); "
      "uvc_init was called %d time(s)", res.init_count);
  fail_unless (!res.errored, "the recovery must still succeed");
  fail_unless (res.buffers_after >= 5,
      "frames must resume on the refreshed context, got %d", res.buffers_after);
}

GST_END_TEST;

GST_START_TEST (test_reset_rearm_frames_property)
{
  PolicyResult res;
  /* reset-rearm-frames=2: the reopened device delivers 3 frames and wedges
   * again. Three clears the (configured) proof bar, so the one-shot re-arms and
   * the SECOND wedge gets its own port reset. At the 30-frame default it would
   * not, and the device would stay wedged for the rest of the session. */
  run_policy_scenario (RESET_THEN_BOUNDED_FEED, EXPECTED_SETTLE_MAX_MS, 2, 0, 3,
      &res);

  fail_unless (res.reset_calls == 2,
      "reset-rearm-frames=2 must re-arm the one-shot after 3 delivered frames, "
      "so a second wedge gets a second port reset; got %d resets",
      res.reset_calls);
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* test_reconnect_idr_regate (Task 15)                                       */
/*                                                                           */
/* A successful reconnect must re-arm the stream state (gstlibuvch264src.c    */
/* :1028-1031): had_idr reset re-engages the IDR gate so the resumed stream's */
/* leading non-IDR slices are dropped until a fresh IDR, and base_time/       */
/* prev_pts reset re-baseline PTS to running-time so the first resumed PTS    */
/* reflects the new running-time across the disconnect gap rather than        */
/* continuing from the pre-disconnect value.                                 */
/*                                                                           */
/* The pre-disconnect feeder delivers exactly one VALID SPS-prefixed IDR      */
/* (latching had_idr=TRUE and a low PTS), then goes silent. The replug feeds  */
/* a stream joined mid-GOP (MOCK_UVC_FRAME_NONIDR_LEAD: bare non-IDR slices   */
/* then a fresh IDR). A probe records each emitted buffer's leading NAL type  */
/* and PTS so the test can assert the leading non-IDRs were dropped and the   */
/* PTS jumped to running-time, monotonic thereafter.                         */
/* ------------------------------------------------------------------------- */

#define REGATE_CAP 64

static gint regate_count;               /* atomic: emitted buffers recorded */
static gint regate_nal[REGATE_CAP];     /* leading NAL type per buffer */
static GstClockTime regate_pts[REGATE_CAP];

static gint
regate_leading_nal_type (GstBuffer * buf)
{
  GstMapInfo map;
  gint type = -1;
  if (gst_buffer_map (buf, &map, GST_MAP_READ)) {
    /* Annex-B: 00 00 00 01 then the NAL header (H.264 type = byte & 0x1F). */
    if (map.size >= 5 && map.data[0] == 0 && map.data[1] == 0 &&
        map.data[2] == 0 && map.data[3] == 1) {
      type = map.data[4] & 0x1F;
    }
    gst_buffer_unmap (buf, &map);
  }
  return type;
}

static GstPadProbeReturn
regate_probe (GstPad * pad, GstPadProbeInfo * info, gpointer user_data)
{
  (void) pad;
  (void) user_data;
  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER) {
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER (info);
    gint idx = g_atomic_int_get (&regate_count);
    if (idx < REGATE_CAP) {
      regate_nal[idx] = regate_leading_nal_type (buf);
      regate_pts[idx] = GST_BUFFER_PTS (buf);
      g_atomic_int_inc (&regate_count);
    }
    g_atomic_int_inc (&buffers_seen);
  }
  return GST_PAD_PROBE_OK;
}

GST_START_TEST (test_reconnect_idr_regate)
{
  load_core_elements ();
  register_element ();
  mock_uvc_reset ();
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
  mock_uvc_set_max_frames (1);

  g_atomic_int_set (&buffers_seen, 0);
  g_atomic_int_set (&regate_count, 0);

  GstElement *pipeline = gst_pipeline_new ("regate-pipeline");
  GstElement *src = gst_element_factory_make ("libuvch264src", "src");
  GstElement *sink = gst_element_factory_make ("fakesink", "sink");
  fail_unless (pipeline != NULL && src != NULL && sink != NULL,
      "failed to create test elements");
  g_object_set (sink, "sync", FALSE, NULL);
  gst_bin_add_many (GST_BIN (pipeline), src, sink, NULL);
  fail_unless (gst_element_link (src, sink), "failed to link src ! sink");

  GstPad *pad = gst_element_get_static_pad (sink, "sink");
  fail_unless (pad != NULL, "fakesink has no sink pad");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER, regate_probe, NULL, NULL);
  gst_object_unref (pad);

  g_object_set (src, "reconnect", TRUE, NULL);

  fail_unless (gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE, "could not set pipeline to PLAYING");

  /* Wait for the single pre-disconnect frame so the first feeder has run and
   * gone quiet; switching the mode below then only affects the reopened stream. */
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (g_atomic_int_get (&buffers_seen) < 1
      && g_get_monotonic_time () < deadline) {
    g_usleep (2 * G_TIME_SPAN_MILLISECOND);
  }
  fail_unless (g_atomic_int_get (&buffers_seen) >= 1,
      "the initial stream never delivered a frame");

  /* The replug feeds a mid-GOP join: leading bare non-IDR slices, then a fresh
   * IDR. A re-armed IDR gate must drop every leading non-IDR so the first
   * resumed buffer is the SPS-prefixed IDR. */
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_NONIDR_LEAD);
  mock_uvc_set_max_frames (0);

  /* Wait for the reopen (open count >= 2) plus a few resumed buffers, or fail
   * fast on a bus error (reconnect must suppress the disconnect error). */
  GstBus *bus = gst_element_get_bus (pipeline);
  gboolean resumed = FALSE;
  gboolean errored = FALSE;
  deadline = g_get_monotonic_time () + 40 * G_TIME_SPAN_SECOND;
  while (g_get_monotonic_time () < deadline) {
    GstMessage *msg =
        gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (msg != NULL) {
      errored = (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR);
      gst_message_unref (msg);
      break;
    }
    if (g_atomic_int_get (&regate_count) >= 4 && mock_uvc_open_count () >= 2) {
      resumed = TRUE;
      break;
    }
    g_usleep (20 * G_TIME_SPAN_MILLISECOND);
  }
  gst_object_unref (bus);

  /* Teardown joins the feeder/streaming thread, so the probe arrays and the
   * mock counters are stable to read afterwards (a failed fail_unless longjmps
   * past the unref, so snapshot and tear down before asserting). */
  gst_element_set_state (pipeline, GST_STATE_NULL);

  gint count = g_atomic_int_get (&regate_count);
  gint open_count = mock_uvc_open_count ();
  gint close_count = mock_uvc_close_count ();
  gint nal0 = count > 0 ? regate_nal[0] : -1;
  gint nal1 = count > 1 ? regate_nal[1] : -1;
  GstClockTime pts0 = count > 0 ? regate_pts[0] : GST_CLOCK_TIME_NONE;
  GstClockTime pts1 = count > 1 ? regate_pts[1] : GST_CLOCK_TIME_NONE;
  gboolean monotonic = TRUE;
  for (gint i = 1; i < count && i < REGATE_CAP; i++) {
    if (!(regate_pts[i] > regate_pts[i - 1]))
      monotonic = FALSE;
  }

  gst_object_unref (pipeline);

  fail_unless (!errored,
      "reconnect=TRUE should suppress the disconnect error, but the pipeline "
      "errored out");
  fail_unless (resumed && open_count >= 2,
      "stream did not reopen+resume after reconnect (open count %d, %d buffers)",
      open_count, count);
  fail_unless (count >= 2,
      "need the pre-disconnect frame plus at least one resumed buffer, got %d",
      count);

  fail_unless (nal0 == NAL_SPS || nal0 == NAL_IDR,
      "pre-disconnect buffer should be an IDR/SPS, got NAL type %d", nal0);

  /* IDR RE-GATE: the resumed stream led with bare non-IDR slices; a re-armed
   * gate must have dropped them all, so the first resumed buffer is the fresh
   * SPS-prefixed IDR, never a forwarded non-IDR. */
  fail_unless (nal1 != NAL_NON_IDR,
      "IDR gate not re-armed on reconnect: a non-IDR slice was forwarded as the "
      "first resumed buffer (had_idr stale across reconnect)");
  fail_unless (nal1 == NAL_SPS || nal1 == NAL_IDR,
      "first resumed buffer should be an IDR/SPS, got NAL type %d", nal1);

  /* PTS RE-BASELINE: the pre-disconnect frame arrived right after PLAYING, so
   * its PTS is small; the resumed stream's first PTS must reflect the new
   * running-time across the ~5 s detection + ~1 s backoff gap, proving the
   * baseline was re-latched to running-time rather than continuing from the
   * pre-disconnect value (prev_pts + 1). */
  fail_unless (GST_CLOCK_TIME_IS_VALID (pts0) && GST_CLOCK_TIME_IS_VALID (pts1),
      "expected valid PTS on both the pre- and post-reconnect buffers");
  fail_unless (pts0 < 2 * GST_SECOND,
      "pre-disconnect PTS unexpectedly large (%" GST_TIME_FORMAT ")",
      GST_TIME_ARGS (pts0));
  fail_unless (pts1 >= 4 * GST_SECOND,
      "resumed PTS (%" GST_TIME_FORMAT ") did not jump to running-time across "
      "the disconnect gap - PTS was not re-baselined", GST_TIME_ARGS (pts1));

  fail_unless (monotonic,
      "PTS was not strictly monotonic across the resume boundary");

  /* force_usb_release() must never precede uvc_close() on the reconnect path:
   * uvc_close() owns the single close, so opens and closes stay balanced after
   * teardown (initial open + reconnect reopen, each closed exactly once). */
  fail_unless (close_count == open_count,
      "teardown imbalance: %d uvc_close vs %d uvc_open (force_usb_release may "
      "have preceded uvc_close on reconnect)", close_count, open_count);
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* Reconnect exhaustion + teardown-order (Task 8)                            */
/* ------------------------------------------------------------------------- */

/* Counters captured at the moment the disconnect error reaches the bus, before
 * the pipeline is torn down to NULL (a failed fail_unless longjmps past the
 * unref, and a snapshot taken first keeps the assertions order-independent). */
typedef struct
{
  gint read_errors;            /* RESOURCE/READ errors posted by the element */
  gboolean got_flow_error;     /* basesrc STREAM error: create() returned GST_FLOW_ERROR */
  gboolean other_error;        /* an unexpected error domain (neither of the above) */
  gboolean got_eos;            /* EOS appeared (exhaustion must error, not EOS) */
  gint open_attempts;          /* total uvc_open() calls incl. injected failures */
  gint open_count;             /* successful uvc_open() calls */
  gint uvc_closes;             /* uvc_close() calls */
  gint usb_opens;              /* libusb handles opened (-1 without the libusb mock) */
  gint usb_closes;             /* libusb_close() calls (-1 without the libusb mock) */
  gint cfg_queries;            /* force_usb_release() config-descriptor queries (-1) */
} ExhaustionResult;

/* Drive the reconnect-exhaustion scenario: one frame then silence, reconnect on,
 * and every reopen fails. create() must detect the disconnect (~5 s), exhaust the
 * bounded backoff (1+2+4+8+16 s) reopening, then post exactly one RESOURCE/READ
 * error and return GST_FLOW_ERROR. Fills *res with bus + mock-counter snapshots
 * taken before teardown. */
static void
run_exhaustion_scenario (ExhaustionResult * res)
{
  load_core_elements ();
  register_element ();
  mock_uvc_reset ();
#ifdef MOCK_LIBUSB_TEARDOWN
  mock_libusb_reset ();
#endif
  /* One frame, then the feed goes silent (the unplug stand-in). */
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
  mock_uvc_set_max_frames (1);
  /* The initial start() open succeeds; every reconnect reopen fails, so the
   * retry loop runs all RECONNECT_MAX_RETRIES attempts and then gives up. */
  mock_uvc_set_open_fail_after (1);

  g_atomic_int_set (&buffers_seen, 0);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline (&src);
  g_object_set (src, "reconnect", TRUE, NULL);

  fail_unless (gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE, "could not set pipeline to PLAYING");

  /* Wait for the single pre-disconnect frame so we know the first feeder ran and
   * went quiet; the reopen attempts below are what then fail. */
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (g_atomic_int_get (&buffers_seen) < 1
      && g_get_monotonic_time () < deadline) {
    g_usleep (2 * G_TIME_SPAN_MILLISECOND);
  }
  fail_unless (g_atomic_int_get (&buffers_seen) >= 1,
      "the initial stream never delivered a frame");

  /* Detection (~5 s) + backoff (1+2+4+8+16 = 31 s) then exhaustion. Count
   * RESOURCE/READ errors and keep draining ~2 s past the first to prove a second
   * one never follows (the error is posted once, right before GST_FLOW_ERROR). */
  GstBus *bus = gst_element_get_bus (pipeline);
  gint read_errors = 0;
  gboolean got_flow_error = FALSE;
  gboolean other_error = FALSE;
  gboolean got_eos = FALSE;
  gint64 drain_until = 0;
  deadline = g_get_monotonic_time () + 55 * G_TIME_SPAN_SECOND;
  while (g_get_monotonic_time () < deadline) {
    GstMessage *msg =
        gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (msg != NULL) {
      if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_EOS) {
        got_eos = TRUE;
      } else {
        GError *gerr = NULL;
        gchar *dbg = NULL;
        gst_message_parse_error (msg, &gerr, &dbg);
        if (g_error_matches (gerr, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_READ)) {
          /* The element's own disconnect error. */
          read_errors++;
        } else if (gerr != NULL && gerr->domain == GST_STREAM_ERROR) {
          /* basesrc posts STREAM/FAILED ("Internal data stream error") once
           * create() returns GST_FLOW_ERROR - the expected propagation, not a
           * second element error. */
          got_flow_error = TRUE;
        } else {
          other_error = TRUE;
        }
        g_clear_error (&gerr);
        g_free (dbg);
        /* Keep draining ~2 s past the first error to prove the element never
         * posts its RESOURCE/READ a second time. */
        if (drain_until == 0)
          drain_until = g_get_monotonic_time () + 2 * G_TIME_SPAN_SECOND;
      }
      gst_message_unref (msg);
    } else {
      if (drain_until != 0 && g_get_monotonic_time () >= drain_until)
        break;
      g_usleep (20 * G_TIME_SPAN_MILLISECOND);
    }
  }

  res->read_errors = read_errors;
  res->got_flow_error = got_flow_error;
  res->other_error = other_error;
  res->got_eos = got_eos;
  res->open_attempts = mock_uvc_open_attempt_count ();
  res->open_count = mock_uvc_open_count ();
  res->uvc_closes = mock_uvc_close_count ();
#ifdef MOCK_LIBUSB_TEARDOWN
  res->usb_opens = mock_libusb_open_count ();
  res->usb_closes = mock_libusb_close_count ();
  res->cfg_queries = mock_libusb_config_query_count ();
#else
  res->usb_opens = -1;
  res->usb_closes = -1;
  res->cfg_queries = -1;
#endif

  gst_object_unref (bus);
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);
}

GST_START_TEST (test_reconnect_exhaustion)
{
  ExhaustionResult res;
  run_exhaustion_scenario (&res);

  fail_if (res.other_error,
      "exhaustion posted an unexpected error (not RESOURCE/READ or STREAM)");
  fail_unless (res.read_errors == 1,
      "expected exactly one GST_RESOURCE_ERROR_READ after exhaustion, got %d",
      res.read_errors);
  /* basesrc posts STREAM/FAILED and pushes EOS downstream only AFTER create()
   * returns GST_FLOW_ERROR, so the STREAM error proves the error path was taken;
   * the drain loop only ends once an error is seen, so a clean EOS-without-error
   * would still trip read_errors == 0 above. */
  fail_unless (res.got_flow_error,
      "create() must return GST_FLOW_ERROR after exhaustion (basesrc STREAM "
      "error never reached the bus)");
  fail_unless (res.open_count == 1,
      "only the initial open should succeed, got %d successful opens",
      res.open_count);
  fail_unless (res.open_attempts == 6,
      "expected 1 initial + 5 failed reopen attempts (6 total), got %d",
      res.open_attempts);
}

GST_END_TEST;

/* RECONNECT_MAX_RETRIES (5) and the 1,2,4,8,16 s schedule are private to the
 * element; EXPECTED_RETRIES pins that contract and must track the element's
 * RECONNECT_MAX_RETRIES define. */
#define EXPECTED_RETRIES 5

static guint recorded_backoffs[16];
static gint recorded_backoff_count;

static gint64
record_and_skip_backoff (GstLibuvcH264Src * self, gint attempt, guint backoff_s)
{
  (void) self;
  (void) attempt;
  if (recorded_backoff_count < (gint) G_N_ELEMENTS (recorded_backoffs))
    recorded_backoffs[recorded_backoff_count] = backoff_s;
  recorded_backoff_count++;
  return 0;
}

GST_START_TEST (test_reconnect_teardown_order)
{
  ExhaustionResult res;
  recorded_backoff_count = 0;
  gst_libuvc_h264_src_set_reconnect_backoff_hook (record_and_skip_backoff);
  run_exhaustion_scenario (&res);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);

  const guint expected[] = { 1, 2, 4, 8, 16 };
  fail_unless_equals_int (recorded_backoff_count, G_N_ELEMENTS (expected));
  for (guint i = 0; i < G_N_ELEMENTS (expected); i++)
    fail_unless_equals_int (recorded_backoffs[i], expected[i]);

  /* Same exhaustion contract as test_reconnect_exhaustion. */
  fail_if (res.other_error,
      "exhaustion posted an unexpected error (not RESOURCE/READ or STREAM)");
  fail_unless (res.read_errors == 1,
      "expected exactly one GST_RESOURCE_ERROR_READ after exhaustion, got %d",
      res.read_errors);
  fail_unless (res.got_flow_error,
      "create() must return GST_FLOW_ERROR after exhaustion");

#ifdef MOCK_LIBUSB_TEARDOWN
  /* The reconnect teardown is native: uvc_stop_streaming() -> uvc_close() ->
   * uvc_unref_device(), with uvc_close() owning the single libusb_close(). The
   * dead handle from the initial open is closed exactly once. */
  fail_unless (res.usb_opens == 1,
      "expected one libusb handle opened (the initial open), got %d",
      res.usb_opens);
  fail_unless (res.usb_closes == res.usb_opens,
      "libusb close/open unbalanced: %d opens, %d closes (double-close vector)",
      res.usb_opens, res.usb_closes);
  fail_unless (res.usb_closes == res.uvc_closes,
      "uvc_close() must own the single libusb_close(): %d uvc_close vs %d "
      "libusb_close", res.uvc_closes, res.usb_closes);
  /* force_usb_release() is the only caller of libusb_get_active_config_descriptor()
   * in this element. It is NEVER invoked on the reconnect path (which would put a
   * release before uvc_close()), and post-exhaustion stop() skips it because the
   * handle is already NULL - so the query count must stay at zero. */
  fail_unless (res.cfg_queries == 0,
      "force_usb_release() must not precede uvc_close() on any retry, but it ran "
      "%d time(s)", res.cfg_queries);
#endif
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* test_reconnect_backoff_sequence (Task 7)                                  */
/*                                                                           */
/* White-box assertion of the backoff schedule. Unlike the exhaustion test   */
/* above - which pays the real ~5 s detection plus the full 1+2+4+8+16 s      */
/* backoff through a live pipeline - this calls reconnect() directly and      */
/* installs a seam that records each interval and collapses the wall-clock    */
/* wait to zero, so the exponential schedule and the 5-retry cap are asserted */
/* in well under a second. With no device enumerable on any retry every       */
/* reopen fails, so all RECONNECT_MAX_RETRIES backoffs run and reconnect()    */
/* returns FALSE.                                                            */
/* ------------------------------------------------------------------------- */

/* Same port and placeholder serial, but the USB address may change. The
 * distinct peer shares the serial and the requested address on another bus. */
GST_START_TEST (test_bus_reconnect_stays_at_original_locator)
{
  for (guint address_changed = 0; address_changed < 2; address_changed++) {
    mock_uvc_reset ();
    mock_uvc_set_device_count (2);
    mock_uvc_set_device_descriptor (0, 0x2222, 0x1001, "123456789ABCDEF", 1, 7);
    mock_uvc_set_device_descriptor (1, 0x2222, 0x1001, "123456789ABCDEF", 3, 7);
    GstLibuvcH264Src *self = g_object_new (GST_TYPE_LIBUVC_H264_SRC,
        "index", "bus:3:7", NULL);
    GstBaseSrc *src = GST_BASE_SRC (self);
    GstBaseSrcClass *klass = GST_BASE_SRC_GET_CLASS (src);
    fail_unless (klass->start (src) && mock_uvc_opened_device_index () == 1,
        "the exact start must open camera 1");
    self->frame_format = UVC_FRAME_FORMAT_H264;
    self->negotiated_width = 1920;
    self->negotiated_height = 1080;
    self->negotiated_framerate = 30;
    self->negotiated_interval = 333333;

    if (address_changed) {
      mock_uvc_set_device_descriptor (1, 0x2222, 0x1001, "123456789ABCDEF", 3, 8);
      /* Changing the property is not authorization to redirect recovery. */
      g_object_set (src, "index", "serial:123456789ABCDEF", NULL);
    }
    recorded_backoff_count = 0;
    gst_libuvc_h264_src_set_reconnect_backoff_hook (record_and_skip_backoff);
    gboolean reopened = gst_libuvc_h264_src_reconnect (self);
    gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
    klass->stop (src);
    gst_object_unref (self);

    fail_unless (reopened == !address_changed &&
        mock_uvc_open_attempt_count () == (address_changed ? 1 : 2) &&
        mock_uvc_opened_device_index () == 1,
        "recovery must open only the original locator (address_changed=%u)",
        address_changed);
    fail_unless (mock_uvc_descriptor_open_mask () == 0,
        "exact start/reconnect attempted descriptor opens (mask %#x)",
        mock_uvc_descriptor_open_mask ());
  }
}

GST_END_TEST;

GST_START_TEST (test_reconnect_backoff_sequence)
{
  mock_uvc_reset ();

  GstLibuvcH264Src *self =
      GST_LIBUVC_H264_SRC (g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL));

  /* A context plus one open handle stands in for the live (about-to-be-dead)
   * device, so reconnect()'s native teardown runs its uvc_close() before the
   * retry loop. */
  fail_unless (uvc_init (&self->uvc_ctx, NULL) == UVC_SUCCESS,
      "mock uvc_init failed");
  uvc_device_t **list = NULL;
  fail_unless (uvc_find_devices (self->uvc_ctx, &list, 0, 0, NULL)
      == UVC_SUCCESS && list != NULL, "mock uvc_find_devices failed");
  uvc_ref_device (list[0]);
  fail_unless (uvc_open (list[0], &self->uvc_devh) == UVC_SUCCESS,
      "mock uvc_open failed");
  self->uvc_dev = list[0];
  uvc_free_device_list (list, 1);

  /* The device is now gone: every reopen on the retry path fails, so all five
   * backoffs run and reconnect() exhausts. */
  mock_uvc_set_device_count (0);

  recorded_backoff_count = 0;
  gst_libuvc_h264_src_set_reconnect_backoff_hook (record_and_skip_backoff);

  gboolean ok = gst_libuvc_h264_src_reconnect (self);

  gint count = recorded_backoff_count;
  guint seq[EXPECTED_RETRIES] = { 0 };
  for (int i = 0; i < EXPECTED_RETRIES && i < count; i++)
    seq[i] = recorded_backoffs[i];
  gint opens = mock_uvc_open_count ();
  gint closes = mock_uvc_close_count ();

  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
  gst_object_unref (self);

  fail_unless (!ok,
      "reconnect() with no enumerable device must exhaust and return FALSE");
  fail_unless (count == EXPECTED_RETRIES,
      "expected exactly %d backoff intervals (RECONNECT_MAX_RETRIES), got %d",
      EXPECTED_RETRIES, count);
  fail_unless (seq[0] == 1 && seq[1] == 2 && seq[2] == 4 && seq[3] == 8
      && seq[4] == 16,
      "backoff not exponential 1,2,4,8,16 s: got %u,%u,%u,%u,%u",
      seq[0], seq[1], seq[2], seq[3], seq[4]);
  /* The reconnect teardown must let uvc_close() own the single close (never
   * force_usb_release() before it): one open, one matching close, no double. */
  fail_unless (closes == opens,
      "teardown imbalance: %d uvc_close vs %d uvc_open (double-close risk)",
      closes, opens);
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* test_reconnect_backoff_interrupt (Task 7)                                 */
/*                                                                           */
/* The backoff must be interruptible: a NULL/PAUSED transition (which runs    */
/* the unlock() vmethod) has to wake the wait at once rather than sleeping    */
/* out the interval. A seam returns a 30 s would-be wait, so any wall-clock   */
/* dependence would hang; the real unlock() vmethod must instead return       */
/* reconnect() within a few ms.                                              */
/* ------------------------------------------------------------------------- */

static gint64
long_backoff (GstLibuvcH264Src * self, gint attempt, guint backoff_s)
{
  (void) self;
  (void) attempt;
  (void) backoff_s;
  return (gint64) 30 * G_USEC_PER_SEC;
}

typedef struct
{
  GstLibuvcH264Src *self;
  gboolean ret;
} ReconnectThreadArgs;

static gpointer
reconnect_thread_main (gpointer data)
{
  ReconnectThreadArgs *args = data;
  args->ret = gst_libuvc_h264_src_reconnect (args->self);
  return NULL;
}

GST_START_TEST (test_reconnect_backoff_interrupt)
{
  mock_uvc_reset ();
  /* No enumerable device, so without the interrupt the loop would block on the
   * 30 s backoff every retry - the interrupt is the only thing that returns. */
  mock_uvc_set_device_count (0);

  GstLibuvcH264Src *self =
      GST_LIBUVC_H264_SRC (g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL));

  gst_libuvc_h264_src_set_reconnect_backoff_hook (long_backoff);

  ReconnectThreadArgs args = { self, TRUE };
  GThread *t = g_thread_new ("reconnect", reconnect_thread_main, &args);

  /* Let reconnect() reach the cond wait, then trip the real unlock() vmethod -
   * exactly what a state change to NULL/PAUSED invokes. */
  g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  gint64 t0 = g_get_monotonic_time ();
  GST_BASE_SRC_GET_CLASS (self)->unlock (GST_BASE_SRC (self));
  g_thread_join (t);
  gint64 dt = g_get_monotonic_time () - t0;
  gboolean ret = args.ret;

  /* unlock() pushed a flush sentinel that no create() loop consumed here; drain
   * it via unlock_stop() (the resume path) so finalize() never unrefs it. */
  GST_BASE_SRC_GET_CLASS (self)->unlock_stop (GST_BASE_SRC (self));

  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
  gst_object_unref (self);

  fail_unless (!ret,
      "an interrupted reconnect() must return FALSE, not resume");
  fail_unless (dt < 500 * G_TIME_SPAN_MILLISECOND,
      "interrupt took %" G_GINT64_FORMAT " us, expected < 500 ms - the backoff "
      "wait was not woken by unlock()", dt);
}

GST_END_TEST;

/* ------------------------------------------------------------------------- */
/* Lost-stream notice                                                         */
/*                                                                            */
/* Started with UVC_STREAM_NOTIFY_LOSS, libuvc calls the frame callback once  */
/* with a NULL frame when the stream is lost. The element must start at once  */
/* the recovery it would otherwise start after five silent seconds, under the */
/* same one-shot reset and reconnect ladder, hand nothing for the notice      */
/* downstream, and never count a report from a stream it stopped.            */
/* ------------------------------------------------------------------------- */

/* Private to the element: DISCONNECT_TIMEOUT_COUNT. */
#define EXPECTED_SILENT_SECONDS 5
#define NOTICE_CALLS 16

typedef struct
{
  mock_uvc_frame_mode_t mode;   /* the first stream */
  gint frames;
  gint notices;                 /* 0 = one */
  mock_uvc_frame_mode_t then_mode;      /* every stream after the first reset or backoff */
  gint then_frames;
  gboolean reconnect;
  gboolean no_port_reset;
  guint settle_ms;              /* 0 = default */
  gboolean hold_first;          /* the sink holds the first picture until a NULL frame */
} NoticeSetup;

/* Everything below is written and read under notice_lock. */
typedef struct
{
  NoticeSetup setup;
  gint notified;                /* NULL frames the mock has delivered */
  gint buffers;
  gint64 last_buffer_us;
  gboolean bad_buffer;
  gint recovery_buffers;        /* buffers when the first reset or backoff came */
  gint resets;
  gint silence_at_reset;        /* the element's timed-out seconds at that reset */
  gint backoffs;
  gint attempt[NOTICE_CALLS];
  guint backoff_s[NOTICE_CALLS];
  gint silence_at_backoff[NOTICE_CALLS];
  gint64 backoff_us[NOTICE_CALLS];
  gint64 error_us;
} NoticeRun;

static GMutex notice_lock;
static GCond notice_cond;
static NoticeRun notice;

typedef gboolean (*NoticeDone) (void);

static gboolean
notice_errored (void)
{
  return notice.error_us != 0;
}

static gboolean
notice_recovered (void)
{
  return notice.error_us != 0 || (notice.resets + notice.backoffs > 0
      && notice.buffers >= notice.recovery_buffers + 5);
}

static gboolean
notice_wait (NoticeDone done, gint seconds)
{
  gint64 end = g_get_monotonic_time () + seconds * G_TIME_SPAN_SECOND;
  g_mutex_lock (&notice_lock);
  gboolean held = done ();
  while (!held && g_cond_wait_until (&notice_cond, &notice_lock, end))
    held = done ();
  held = held || done ();
  g_mutex_unlock (&notice_lock);
  return held;
}

/* Caller holds notice_lock. The mock reads these when the next stream starts. */
static void
notice_recovery_began (void)
{
  notice.recovery_buffers = notice.buffers;
  mock_uvc_set_frame_mode (notice.setup.then_mode);
  mock_uvc_set_max_frames (notice.setup.then_frames);
}

static gint
notice_reset_hook (GstLibuvcH264Src * self)
{
  g_mutex_lock (&notice_lock);
  if (notice.resets++ == 0) {
    notice.silence_at_reset = self->consecutive_timeouts;
    notice_recovery_began ();
  }
  g_cond_broadcast (&notice_cond);
  g_mutex_unlock (&notice_lock);
  return 0;                     /* LIBUSB_SUCCESS */
}

static gint64
notice_backoff_hook (GstLibuvcH264Src * self, gint attempt, guint backoff_s)
{
  g_mutex_lock (&notice_lock);
  gint n = notice.backoffs++;
  if (n < NOTICE_CALLS) {
    notice.attempt[n] = attempt;
    notice.backoff_s[n] = backoff_s;
    notice.silence_at_backoff[n] = self->consecutive_timeouts;
    notice.backoff_us[n] = g_get_monotonic_time ();
  }
  if (n == 0)
    notice_recovery_began ();
  g_cond_broadcast (&notice_cond);
  g_mutex_unlock (&notice_lock);
  return 0;
}

static GstPadProbeReturn
notice_buffer_probe (GstPad * pad, GstPadProbeInfo * info, gpointer user_data)
{
  (void) pad;
  (void) user_data;
  gint type = regate_leading_nal_type (GST_PAD_PROBE_INFO_BUFFER (info));
  g_mutex_lock (&notice_lock);
  gint64 end = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (notice.setup.hold_first && notice.buffers == 0 && !notice.notified
      && g_cond_wait_until (&notice_cond, &notice_lock, end));
  notice.buffers++;
  notice.last_buffer_us = g_get_monotonic_time ();
  notice.bad_buffer |= type != NAL_SPS && type != NAL_IDR;
  g_cond_broadcast (&notice_cond);
  g_mutex_unlock (&notice_lock);
  return GST_PAD_PROBE_OK;
}

static void
notice_delivered (void)
{
  g_mutex_lock (&notice_lock);
  notice.notified++;
  g_cond_broadcast (&notice_cond);
  g_mutex_unlock (&notice_lock);
}

static GstBusSyncReply
notice_bus_sync (GstBus * bus, GstMessage * msg, gpointer data)
{
  (void) bus;
  (void) data;
  if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR) {
    g_mutex_lock (&notice_lock);
    if (notice.error_us == 0)
      notice.error_us = g_get_monotonic_time ();
    g_cond_broadcast (&notice_cond);
    g_mutex_unlock (&notice_lock);
  }
  return GST_BUS_PASS;
}

static GstElement *
notice_start (const NoticeSetup * setup)
{
  load_core_elements ();
  register_element ();
  mock_uvc_reset ();
  mock_uvc_set_frame_mode (setup->mode);
  mock_uvc_set_max_frames (setup->frames);
  mock_uvc_set_loss_notices (setup->notices ? setup->notices : 1);
  mock_uvc_set_notice_hook (notice_delivered);

  g_mutex_lock (&notice_lock);
  memset (&notice, 0, sizeof notice);
  notice.setup = *setup;
  g_mutex_unlock (&notice_lock);
  gst_libuvc_h264_src_set_reset_device_hook (notice_reset_hook);
  gst_libuvc_h264_src_set_reset_poll_hook (ladder_poll_hook);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (notice_backoff_hook);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline (&src);
  GstElement *sink = gst_bin_get_by_name (GST_BIN (pipeline), "sink");
  GstPad *pad = gst_element_get_static_pad (sink, "sink");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER, notice_buffer_probe,
      NULL, NULL);
  gst_object_unref (pad);
  gst_object_unref (sink);
  g_object_set (src, "reconnect", setup->reconnect,
      "auto-port-reset", !setup->no_port_reset, NULL);
  if (setup->settle_ms)
    g_object_set (src, "reset-settle-max-ms", setup->settle_ms, NULL);

  GstBus *bus = gst_element_get_bus (pipeline);
  gst_bus_set_sync_handler (bus, notice_bus_sync, NULL, NULL);
  gst_object_unref (bus);
  return pipeline;
}

static void
notice_finish (GstElement * pipeline)
{
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
  gst_libuvc_h264_src_set_reset_poll_hook (NULL);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
}

/* Run to `done` or `seconds`, then tear down; the assertions come after. */
static gboolean
notice_run (const NoticeSetup * setup, NoticeDone done, gint seconds)
{
  GstElement *pipeline = notice_start (setup);
  gboolean playing = gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE;
  gboolean held = playing && notice_wait (done, seconds);
  notice_finish (pipeline);
  fail_unless (playing, "could not set pipeline to PLAYING");
  return held;
}

GST_START_TEST (test_loss_notice_starts_recovery)
{
  NoticeSetup setup = {.mode = MOCK_UVC_FRAME_LOST,.frames = 1,
    .then_mode = MOCK_UVC_FRAME_VALID
  };
  gboolean held = notice_run (&setup, notice_recovered, 20);

  fail_unless (notice.resets == 1,
      "a lost stream must get exactly one port reset, got %d", notice.resets);
  fail_unless (notice.silence_at_reset == 0,
      "the reset came after %d silent second(s): recovery must start at the "
      "notice, not after the silence detector", notice.silence_at_reset);
  fail_unless (held && notice.error_us == 0,
      "frames must resume after the reset without an error");
  fail_unless (mock_uvc_start_count () >= 2
      && mock_uvc_notified_start_count () == mock_uvc_start_count (),
      "every stream must be started with UVC_STREAM_NOTIFY_LOSS: %d of %d",
      mock_uvc_notified_start_count (), mock_uvc_start_count ());
}

GST_END_TEST;

GST_START_TEST (test_loss_notice_reconnects)
{
  NoticeSetup setup = {.mode = MOCK_UVC_FRAME_LOST,.frames = 1,
    .then_mode = MOCK_UVC_FRAME_VALID,.reconnect = TRUE
  };
  gboolean held = notice_run (&setup, notice_recovered, 20);

  fail_unless (notice.backoffs == 1 && notice.attempt[0] == 0
      && notice.backoff_s[0] == 1,
      "reconnect must climb its own ladder from the first 1 s rung: %d "
      "backoff(s), first attempt %d after %u s", notice.backoffs,
      notice.attempt[0], notice.backoff_s[0]);
  fail_unless (notice.silence_at_backoff[0] == 0,
      "the ladder started after %d silent second(s), not at the notice",
      notice.silence_at_backoff[0]);
  fail_unless (notice.resets == 0,
      "reconnect mode must not reset the port, got %d", notice.resets);
  fail_unless (held && notice.error_us == 0 && mock_uvc_open_count () >= 2,
      "the reopened camera must deliver again without an error");
}

GST_END_TEST;

GST_START_TEST (test_loss_notice_ladder_bounded)
{
  /* Every reopened stream is lost again before it shows a picture. */
  NoticeSetup setup = {.mode = MOCK_UVC_FRAME_LOST,.frames = 1,
    .then_mode = MOCK_UVC_FRAME_LOST,.reconnect = TRUE
  };
  gboolean held = notice_run (&setup, notice_errored, 40);

  fail_unless (held, "an exhausted ladder must post the disconnect error");
  fail_unless (notice.backoffs == EXPECTED_RETRIES,
      "expected exactly %d rungs, got %d", EXPECTED_RETRIES, notice.backoffs);
  for (gint i = 0; i < EXPECTED_RETRIES; i++) {
    fail_unless (notice.attempt[i] == i && notice.backoff_s[i] == 1u << i,
        "rung %d was attempt %d after %u s", i, notice.attempt[i],
        notice.backoff_s[i]);
  }
  for (gint i = 1; i < EXPECTED_RETRIES; i++) {
    gint64 gap = notice.backoff_us[i] - notice.backoff_us[i - 1];
    fail_unless (gap < EXPECTED_SILENT_SECONDS * G_TIME_SPAN_SECOND,
        "rung %d came %" G_GINT64_FORMAT " us after the last: a reopened "
        "stream's notice must end its picture wait", i, gap);
  }
  fail_unless (notice.resets == 0 && mock_uvc_open_count () == 1 + EXPECTED_RETRIES,
      "expected %d opens and no reset, got %d and %d", 1 + EXPECTED_RETRIES,
      mock_uvc_open_count (), notice.resets);
}

GST_END_TEST;

GST_START_TEST (test_loss_notice_reset_one_shot)
{
  /* The reset brings back three pictures, fewer than reset-rearm-frames. */
  NoticeSetup setup = {.mode = MOCK_UVC_FRAME_LOST,.frames = 1,
    .then_mode = MOCK_UVC_FRAME_LOST,.then_frames = 3
  };
  gboolean held = notice_run (&setup, notice_errored, 20);

  fail_unless (held, "the second loss must post the disconnect error");
  fail_unless (notice.resets == 1,
      "a second loss before the one-shot re-arms must not reset again, got %d "
      "resets", notice.resets);
  fail_unless (notice.buffers == 4,
      "every picture before each loss must go out, got %d", notice.buffers);
  fail_unless (notice.error_us - notice.last_buffer_us
      < EXPECTED_SILENT_SECONDS * G_TIME_SPAN_SECOND,
      "the error came %" G_GINT64_FORMAT " us after the last picture, not at "
      "the second notice", notice.error_us - notice.last_buffer_us);
}

GST_END_TEST;

GST_START_TEST (test_loss_notice_frames_go_first)
{
  /* Held at the sink, the first picture keeps the other two and the notice queued
   * together, so only their order decides what goes out. */
  NoticeSetup setup = {.mode = MOCK_UVC_FRAME_LOST,.frames = 3,
    .no_port_reset = TRUE,.hold_first = TRUE
  };
  gboolean held = notice_run (&setup, notice_errored, 20);

  fail_unless (held, "a lost stream must post the disconnect error");
  fail_unless (notice.notified == 1,
      "the mock must deliver exactly one NULL frame, got %d", notice.notified);
  fail_unless (notice.buffers == 3 && !notice.bad_buffer,
      "the three pictures before the notice, and nothing for the notice, must "
      "go downstream: %d buffer(s)%s", notice.buffers,
      notice.bad_buffer ? ", one not a picture" : "");
  fail_unless (notice.resets == 0,
      "auto-port-reset=false must not reset, got %d", notice.resets);
  fail_unless (notice.error_us - notice.last_buffer_us
      < EXPECTED_SILENT_SECONDS * G_TIME_SPAN_SECOND,
      "the error came %" G_GINT64_FORMAT " us after the last picture, not at "
      "the notice", notice.error_us - notice.last_buffer_us);
}

GST_END_TEST;

GST_START_TEST (test_loss_notice_stale_after_teardown)
{
  /* The lost stream reports twice; the reconnect tears it down after the first. */
  NoticeSetup setup = {.mode = MOCK_UVC_FRAME_LOST,.frames = 1,.notices = 2,
    .then_mode = MOCK_UVC_FRAME_VALID,.reconnect = TRUE
  };
  gboolean held = notice_run (&setup, notice_recovered, 20);

  fail_unless (notice.backoffs == 1,
      "a report from the stream the reconnect stopped must not cost the "
      "reopened stream another rung, got %d backoffs", notice.backoffs);
  fail_unless (notice.silence_at_backoff[0] == 0,
      "the ladder started after %d silent second(s), not at the notice",
      notice.silence_at_backoff[0]);
  fail_unless (held && notice.error_us == 0,
      "the reopened camera must deliver again without an error");
}

GST_END_TEST;

static gint notice_restart_at;

static gboolean
notice_restarted (void)
{
  return notice.error_us != 0 || notice.buffers >= notice_restart_at;
}

GST_START_TEST (test_loss_notice_at_stop_ignored)
{
  /* Each Stop gets a NULL frame that libuvc's callback thread had already taken. */
  NoticeSetup setup = {.mode = MOCK_UVC_FRAME_LOST_AT_STOP };
  GstElement *pipeline = notice_start (&setup);

  notice_restart_at = 3;
  gboolean ok = gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE && notice_wait (notice_restarted, 10);
  ok = ok && gst_element_set_state (pipeline, GST_STATE_READY)
      != GST_STATE_CHANGE_FAILURE;
  g_mutex_lock (&notice_lock);
  notice_restart_at = notice.buffers + 5;
  g_mutex_unlock (&notice_lock);
  ok = ok && gst_element_set_state (pipeline, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE && notice_wait (notice_restarted, 10);
  notice_finish (pipeline);

  fail_unless (ok && notice.error_us == 0,
      "the restarted stream must deliver without an error");
  fail_unless (notice.resets == 0 && notice.backoffs == 0,
      "a notice delivered during Stop must not start a recovery: %d reset(s)",
      notice.resets);
  fail_unless (mock_uvc_open_count () == 2 && mock_uvc_start_count () == 2,
      "expected two sessions and nothing reopened: %d opens, %d starts",
      mock_uvc_open_count (), mock_uvc_start_count ());
}

GST_END_TEST;

GST_START_TEST (test_loss_notice_settle_keeps_pace)
{
  /* After the reset every reopened stream is lost before it shows a picture. */
  NoticeSetup setup = {.mode = MOCK_UVC_FRAME_LOST,.frames = 1,
    .then_mode = MOCK_UVC_FRAME_LOST,.settle_ms = 2000
  };
  gboolean held = notice_run (&setup, notice_errored, 30);

  fail_unless (held && notice.resets == 1,
      "an unrecovered camera must get one reset and then the error");
  fail_unless (notice.silence_at_reset == 0,
      "the reset came after %d silent second(s), not at the notice",
      notice.silence_at_reset);
  fail_unless (mock_uvc_open_count () <= 4,
      "each reopen inside the 2000 ms budget must keep its second to show a "
      "picture, got %d opens", mock_uvc_open_count ());
}

GST_END_TEST;

static Suite *
reconnect_suite (void)
{
  Suite *s = suite_create ("libuvch264src-reconnect");

  TCase *tc_disc = tcase_create ("disconnect_error");
  tcase_set_timeout (tc_disc, 30);
  tcase_add_test (tc_disc, test_disconnect_error);
  suite_add_tcase (s, tc_disc);

  TCase *tc_recon = tcase_create ("reconnect_resume");
  tcase_set_timeout (tc_recon, 60);
  tcase_add_test (tc_recon, test_reconnect_resume);
  tcase_add_test (tc_recon, test_bus_reconnect_stays_at_original_locator);
  suite_add_tcase (s, tc_recon);

  TCase *tc_wedge = tcase_create ("wedged_device_reset_recovers");
  tcase_set_timeout (tc_wedge, 60);
  tcase_add_test (tc_wedge, test_wedged_device_reset_recovers);
  tcase_add_test (tc_wedge, test_bus_reset_recovers_without_descriptor_opens);
  suite_add_tcase (s, tc_wedge);

  TCase *tc_wedge_once = tcase_create ("wedged_device_reset_is_one_shot");
  tcase_set_timeout (tc_wedge_once, 60);
  tcase_add_test (tc_wedge_once, test_wedged_device_reset_is_one_shot);
  suite_add_tcase (s, tc_wedge_once);

  TCase *tc_absent = tcase_create ("absent_device_reset_fails_through");
  tcase_set_timeout (tc_absent, 60);
  tcase_add_test (tc_absent, test_absent_device_reset_fails_through);
  suite_add_tcase (s, tc_absent);

  TCase *tc_opt_out = tcase_create ("wedged_device_auto_port_reset_disabled");
  tcase_set_timeout (tc_opt_out, 30);
  tcase_add_test (tc_opt_out, test_wedged_device_auto_port_reset_disabled);
  suite_add_tcase (s, tc_opt_out);

  TCase *tc_deep_default = tcase_create ("deep_recovery_defaults_off");
  tcase_set_timeout (tc_deep_default, 30);
  tcase_add_test (tc_deep_default, test_deep_recovery_defaults_off);
  suite_add_tcase (s, tc_deep_default);

  TCase *tc_deep_off = tcase_create ("deep_recovery_not_run_when_disabled");
  tcase_set_timeout (tc_deep_off, 90);
  tcase_add_test (tc_deep_off, test_deep_recovery_not_run_when_disabled);
  suite_add_tcase (s, tc_deep_off);

  TCase *tc_deep_order = tcase_create ("deep_recovery_order");
  tcase_set_timeout (tc_deep_order, 90);
  tcase_add_test (tc_deep_order, test_deep_recovery_runs_after_the_reset_not_before);
  suite_add_tcase (s, tc_deep_order);

  TCase *tc_deep_skip = tcase_create ("deep_recovery_skipped_on_reset_recovery");
  tcase_set_timeout (tc_deep_skip, 90);
  tcase_add_test (tc_deep_skip, test_deep_recovery_skipped_when_the_reset_recovers);
  suite_add_tcase (s, tc_deep_skip);

  TCase *tc_deep_retry = tcase_create ("deep_recovery_retry_pass");
  tcase_set_timeout (tc_deep_retry, 90);
  tcase_add_test (tc_deep_retry, test_deep_recovery_retries_once_and_can_recover);
  suite_add_tcase (s, tc_deep_retry);

  TCase *tc_deep_refuse = tcase_create ("deep_recovery_refusal");
  tcase_set_timeout (tc_deep_refuse, 90);
  tcase_add_test (tc_deep_refuse, test_deep_recovery_refusal_falls_through_honestly);
  suite_add_tcase (s, tc_deep_refuse);

  TCase *tc_props = tcase_create ("reset_policy_property_defaults");
  tcase_set_timeout (tc_props, 30);
  tcase_add_test (tc_props, test_reset_policy_property_defaults);
  suite_add_tcase (s, tc_props);

  TCase *tc_poll = tcase_create ("reset_readiness_polls_reenumeration");
  tcase_set_timeout (tc_poll, 90);
  tcase_add_test (tc_poll, test_reset_readiness_polls_reenumeration);
  suite_add_tcase (s, tc_poll);

  TCase *tc_bound = tcase_create ("reset_readiness_bounded_by_property");
  tcase_set_timeout (tc_bound, 60);
  tcase_add_test (tc_bound, test_reset_readiness_bounded_by_property);
  suite_add_tcase (s, tc_bound);

  TCase *tc_proof = tcase_create ("reset_requires_frame_delivery");
  tcase_set_timeout (tc_proof, 90);
  tcase_add_test (tc_proof, test_reset_requires_frame_delivery);
  suite_add_tcase (s, tc_proof);

  TCase *tc_ctx = tcase_create ("reset_refreshes_libuvc_context");
  tcase_set_timeout (tc_ctx, 90);
  tcase_add_test (tc_ctx, test_reset_refreshes_libuvc_context);
  suite_add_tcase (s, tc_ctx);

  TCase *tc_flaky = tcase_create ("reset_survives_transient_reopen_failure");
  tcase_set_timeout (tc_flaky, 90);
  tcase_add_test (tc_flaky, test_reset_survives_transient_reopen_failure);
  suite_add_tcase (s, tc_flaky);

  TCase *tc_rearm = tcase_create ("reset_rearm_frames_property");
  tcase_set_timeout (tc_rearm, 90);
  tcase_add_test (tc_rearm, test_reset_rearm_frames_property);
  suite_add_tcase (s, tc_rearm);

  TCase *tc_regate = tcase_create ("reconnect_idr_regate");
  tcase_set_timeout (tc_regate, 90);
  tcase_add_test (tc_regate, test_reconnect_idr_regate);
  suite_add_tcase (s, tc_regate);

  TCase *tc_backoff = tcase_create ("backoff_sequence");
  tcase_set_timeout (tc_backoff, 30);
  tcase_add_test (tc_backoff, test_reconnect_backoff_sequence);
  suite_add_tcase (s, tc_backoff);

  TCase *tc_interrupt = tcase_create ("backoff_interrupt");
  tcase_set_timeout (tc_interrupt, 30);
  tcase_add_test (tc_interrupt, test_reconnect_backoff_interrupt);
  suite_add_tcase (s, tc_interrupt);

  /* Exhaustion keeps the real clock. Only teardown order records the waits. */
  TCase *tc_exhaust = tcase_create ("reconnect_exhaustion");
  tcase_set_timeout (tc_exhaust, 90);
  tcase_add_test (tc_exhaust, test_reconnect_exhaustion);
  suite_add_tcase (s, tc_exhaust);

  TCase *tc_order = tcase_create ("reconnect_teardown_order");
  tcase_set_timeout (tc_order, 90);
  tcase_add_test (tc_order, test_reconnect_teardown_order);
  suite_add_tcase (s, tc_order);

  TCase *tc_notice = tcase_create ("loss_notice");
  tcase_set_timeout (tc_notice, 90);
  tcase_add_test (tc_notice, test_loss_notice_starts_recovery);
  tcase_add_test (tc_notice, test_loss_notice_reconnects);
  tcase_add_test (tc_notice, test_loss_notice_ladder_bounded);
  tcase_add_test (tc_notice, test_loss_notice_reset_one_shot);
  tcase_add_test (tc_notice, test_loss_notice_frames_go_first);
  tcase_add_test (tc_notice, test_loss_notice_stale_after_teardown);
  tcase_add_test (tc_notice, test_loss_notice_at_stop_ignored);
  tcase_add_test (tc_notice, test_loss_notice_settle_keeps_pace);
  suite_add_tcase (s, tc_notice);

  return s;
}

GST_CHECK_MAIN (reconnect);
