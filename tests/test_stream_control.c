/* Refused stream controls, refused caps, and what the two USB hints report. */
#include <gst/check/gstcheck.h>
#include <gst/check/gstharness.h>

#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "mock_libuvc.h"

#define CAMERA MOCK_DEVICE_DEFAULT_PAYLOAD
#define HINT 32768u
#define EDIT 65536u
#define INTERVAL (GST_SECOND / 30)
#define STATED_720 276480u      /* what the Pocket 3 states at 1280x720 */
#define ROOM 2488320u           /* and at 3840x2160 */

static GstLibuvcH264Src *self;
static GstBaseSrc *src;
static GstBaseSrcClass *klass;

static uvc_error_t clean_error; /* one shot: the negotiation after the hint */
static uvc_error_t count_error;
static guint32 start_fails_on;  /* payload the camera cannot start with */
static guint32 silent_on;       /* payload it starts with but then sends nothing */
static const struct stream { mock_uvc_frame_mode_t mode; int frames; } *streams; /* one per start */
static guint32 leftover;        /* payload already in a block to negotiate */
static guint32 stated;          /* both sizes the camera answers with, 0 for the mock's */
static guint32 picture_size;    /* the largest picture the last start allowed */
static gint starts, caps_calls;
static gboolean refuse_caps;
static gboolean no_maximum;     /* the camera does not answer GET_MAX */
static gboolean refuse_init;
static gint64 caps_interval;
static guint between[2];        /* max-payload read before each reopen */

uvc_error_t __real_uvc_init (uvc_context_t **, struct libusb_context *);
uvc_error_t
__wrap_uvc_init (uvc_context_t **ctx, struct libusb_context *usb)
{
  return refuse_init ? UVC_ERROR_OTHER : __real_uvc_init (ctx, usb);
}

uvc_error_t __real_uvc_get_stream_ctrl_format_size (uvc_device_handle_t *,
    uvc_stream_ctrl_t *, enum uvc_frame_format, int, int, int);
uvc_error_t __real_uvc_probe_stream_ctrl (uvc_device_handle_t *, uvc_stream_ctrl_t *);
uvc_error_t __real_uvc_set_transfer_buffers (uvc_device_handle_t *, uint8_t);
uvc_error_t __real_uvc_start_streaming (uvc_device_handle_t *, uvc_stream_ctrl_t *,
    uvc_frame_callback_t *, void *, uint8_t);

uvc_error_t
__wrap_uvc_get_stream_ctrl_format_size (uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl, enum uvc_frame_format format, int w, int h, int fps)
{
  leftover |= ctrl->dwMaxPayloadTransferSize;
  /* libuvc then asks for what the block holds and refuses a larger answer. */
  if (no_maximum && ctrl->dwMaxPayloadTransferSize < CAMERA) {
    ctrl->dwMaxPayloadTransferSize = CAMERA;
    return UVC_ERROR_INVALID_MODE;
  }
  uvc_error_t res = __real_uvc_get_stream_ctrl_format_size (devh, ctrl, format, w, h, fps);
  if (res == UVC_SUCCESS && stated)
    ctrl->dwMaxVideoFrameSize = ctrl->dwMaxPayloadTransferSize = stated;
  return res;
}

/* The mock fails whichever plain negotiation comes next. Arming that with the
 * hint leaves the one before it alone. */
uvc_error_t
__wrap_uvc_probe_stream_ctrl (uvc_device_handle_t *devh, uvc_stream_ctrl_t *ctrl)
{
  mock_uvc_set_first_probe_error (clean_error);
  clean_error = UVC_SUCCESS;
  return __real_uvc_probe_stream_ctrl (devh, ctrl);
}

uvc_error_t
__wrap_uvc_set_transfer_buffers (uvc_device_handle_t *devh, uint8_t count)
{
  uvc_error_t res = __real_uvc_set_transfer_buffers (devh, count);
  return count_error != UVC_SUCCESS ? count_error : res;
}

uvc_error_t
__wrap_uvc_start_streaming (uvc_device_handle_t *devh, uvc_stream_ctrl_t *ctrl,
    uvc_frame_callback_t *cb, void *user, uint8_t flags)
{
  starts++;
  picture_size = ctrl->dwMaxVideoFrameSize;
  if (ctrl->dwMaxPayloadTransferSize == start_fails_on)
    return UVC_ERROR_NO_MEM;
  if (silent_on)
    mock_uvc_set_frame_mode (ctrl->dwMaxPayloadTransferSize == silent_on ?
        MOCK_UVC_FRAME_SILENT : MOCK_UVC_FRAME_VALID);
  if (streams) {
    mock_uvc_set_frame_mode (streams->mode);
    mock_uvc_set_max_frames (streams++->frames);
  }
  return __real_uvc_start_streaming (devh, ctrl, cb, user, flags);
}

static gboolean
answer_caps (GstBaseSrc *s, GstCaps *caps)
{
  (void) caps;
  caps_calls++;
  caps_interval = GST_LIBUVC_H264_SRC (s)->frame_interval;
  return !refuse_caps;
}

static guint
reads (const char *property)
{
  guint value;
  g_object_get (self, property, &value, NULL);
  return value;
}

static gint64
read_between (GstLibuvcH264Src *s, gint attempt, guint seconds)
{
  (void) s;
  (void) seconds;
  if (attempt < 2)
    between[attempt] = reads ("max-payload");
  return 0;
}

static void
setup (void)
{
  mock_uvc_reset ();
  clean_error = count_error = UVC_SUCCESS;
  start_fails_on = silent_on = leftover = stated = picture_size = starts = caps_calls = 0;
  refuse_caps = FALSE;
  no_maximum = FALSE;
  streams = NULL;
  self = g_object_new (GST_TYPE_LIBUVC_H264_SRC, NULL);
  src = GST_BASE_SRC (self);
  klass = GST_BASE_SRC_GET_CLASS (src);
  klass->set_caps = answer_caps;
  GstClock *clock = gst_system_clock_obtain ();
  gst_element_set_clock (GST_ELEMENT (self), clock);
  gst_object_unref (clock);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (read_between);
}

static void
teardown (void)
{
  klass->stop (src);
  klass->set_caps = NULL;
  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
  gst_element_set_clock (GST_ELEMENT (self), NULL);
  gst_object_unref (self);
  fail_unless_equals_int (mock_uvc_close_count (), mock_uvc_open_count ());
}

static gboolean
open_camera (void)
{
  /* An inactive pad refuses every caps event by itself. */
  GST_PAD_MODE (GST_BASE_SRC_PAD (src)) = GST_PAD_MODE_PUSH;
  GST_PAD_UNSET_FLUSHING (GST_BASE_SRC_PAD (src));
  fail_unless (klass->start (src));
  return klass->negotiate (src);
}

static void
negotiate (void)
{
  fail_unless (open_camera ());
}

static GstFlowReturn
create (void)
{
  GstBuffer *buf = NULL;
  GstFlowReturn flow = GST_PUSH_SRC_GET_CLASS (src)->create (GST_PUSH_SRC (src), &buf);
  fail_unless ((flow == GST_FLOW_OK) == (buf != NULL));
  gst_clear_buffer (&buf);
  return flow;
}

static void
picture (guint32 payload)
{
  fail_unless_equals_int (create (), GST_FLOW_OK);
  fail_unless_equals_int (mock_uvc_last_started_payload (), payload);
}

static void
refused (void)
{
  fail_if (open_camera (), "negotiation must fail");
  fail_unless_equals_int (starts, 0);
  fail_if (gst_pad_has_current_caps (GST_BASE_SRC_PAD (src)), "caps were published");
}

/* The modes on offer stay readable whether or not negotiation worked. */
static void
offers (gint width, gint height)
{
  GstCaps *caps = NULL;
  gint w = 0, h = 0;
  g_object_get (self, "deliverable-caps", &caps, NULL);
  fail_unless (caps != NULL && gst_caps_get_size (caps) == 1);
  gst_structure_get (gst_caps_get_structure (caps, 0), "width", G_TYPE_INT, &w,
      "height", G_TYPE_INT, &h, NULL);
  gst_caps_unref (caps);
  fail_unless (w == width && h == height, "offers %dx%d", w, h);
}

GST_START_TEST (test_stream_control_normal)
{
  g_object_set (self, "max-payload", HINT, "transfer-buffers", 4u, NULL);
  negotiate ();
  picture (HINT);
  g_object_set (self, "max-payload", EDIT, "transfer-buffers", 8u, NULL);
  fail_unless_equals_int (reads ("max-payload"), HINT);
  fail_unless_equals_int (reads ("transfer-buffers"), 4);
  fail_unless_equals_int (starts, 1);
  klass->stop (src);

  /* Accepted, but the camera cannot start on it: one clean retry. */
  start_fails_on = EDIT;
  negotiate ();
  picture (CAMERA);
  fail_unless_equals_int (starts, 3);
  fail_unless_equals_int (reads ("max-payload"), CAMERA);
  klass->stop (src);

  /* Refused, with the stale first answer that negotiation always forgives. */
  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_REJECT);
  clean_error = UVC_ERROR_INVALID_MODE;
  negotiate ();
  picture (CAMERA);
  fail_unless_equals_int (starts, 4);
  fail_unless_equals_int (reads ("max-payload"), CAMERA);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_restart)
{
  g_object_set (self, "max-payload", HINT, "transfer-buffers", 4u, NULL);
  negotiate ();
  picture (HINT);
  klass->stop (src);
  gint counts = mock_uvc_transfer_buffers_call_count ();
  gint probes = mock_uvc_probe_call_count ();
  g_object_set (self, "max-payload", 0u, "transfer-buffers", 0u, NULL);
  fail_unless_equals_int (reads ("transfer-buffers"), 0);
  fail_unless_equals_int (reads ("max-payload"), 0);

  negotiate ();
  picture (CAMERA);
  fail_unless_equals_int (reads ("transfer-buffers"), 0);
  fail_unless_equals_int (reads ("max-payload"), CAMERA);
  fail_unless_equals_int (mock_uvc_transfer_buffers_call_count (), counts);
  fail_unless_equals_int (mock_uvc_probe_call_count (), probes);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_start_refused)
{
  g_autoptr (GstBus) bus = gst_bus_new ();
  gst_element_set_bus (GST_ELEMENT (self), bus);
  refuse_init = TRUE;
  fail_if (klass->start (src));
  refuse_init = FALSE;
  g_autoptr (GstMessage) msg = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR);
  fail_unless (msg && GST_MESSAGE_SRC (msg) == GST_OBJECT (self),
      "libuvc initialization failed without a source error");
  g_autoptr (GError) error = NULL;
  g_autofree gchar *debug = NULL;
  gst_message_parse_error (msg, &error, &debug);
  fail_unless (g_error_matches (error, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_FAILED));
  fail_unless_equals_string (error->message, "Failed to initialize libuvc: UVC operation failed");
  fail_unless (debug && strstr (debug, uvc_strerror (UVC_ERROR_OTHER)));
  gst_element_set_bus (GST_ELEMENT (self), NULL);

  g_object_set (self, "max-payload", HINT, NULL);
  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_REJECT);
  clean_error = UVC_ERROR_PIPE;
  refused ();
  fail_unless_equals_int (mock_uvc_probe_call_count (), 1);
  fail_unless_equals_int (mock_uvc_format_size_call_count (), 2);
  fail_unless_equals_int (mock_uvc_last_format_size_result (), UVC_ERROR_PIPE);
  fail_unless_equals_int (leftover, 0);
  fail_unless_equals_int (reads ("max-payload"), HINT);
  offers (1920, 1080);
  klass->stop (src);

  negotiate ();
  picture (CAMERA);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_reopen_refused)
{
  g_object_set (self, "max-payload", HINT, NULL);
  negotiate ();
  picture (HINT);
  g_object_set (self, "max-payload", EDIT, NULL);
  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_REJECT);
  clean_error = UVC_ERROR_PIPE;
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  /* The first reopened handle is closed without a start, the second streams. */
  fail_unless_equals_int (mock_uvc_open_count (), 3);
  fail_unless_equals_int (mock_uvc_close_count (), 2);
  fail_unless_equals_int (starts, 2);
  /* With no handle open there is only the request to report. */
  fail_unless_equals_int (between[0], EDIT);
  fail_unless_equals_int (between[1], EDIT);
  picture (CAMERA);
  fail_unless_equals_int (reads ("max-payload"), CAMERA);
}
GST_END_TEST;

static gint
reset_port (GstLibuvcH264Src *s)
{
  (void) s;
  return 0;
}

/* The hint works until the loss. On the new link the camera still accepts
 * the probe, but can only deliver pictures at its own payload size. */
static void
recover_without_hint (void)
{
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_LOST);
  mock_uvc_set_max_frames (1);
  g_object_set (self, "max-payload", HINT, NULL);
  negotiate ();
  picture (HINT);
  start_fails_on = HINT;
  picture (CAMERA);
  fail_unless_equals_int (mock_uvc_open_count (), 2);
  fail_unless_equals_int (starts, 3);
  fail_unless_equals_int (reads ("max-payload"), CAMERA);
}

GST_START_TEST (test_stream_control_rejoin_start_refused)
{
  g_object_set (self, "reconnect", TRUE, "auto-port-reset", FALSE, NULL);
  recover_without_hint ();
}
GST_END_TEST;

GST_START_TEST (test_stream_control_reset_start_refused)
{
  gst_libuvc_h264_src_set_reset_device_hook (reset_port);
  g_object_set (self, "reset-settle-max-ms", 1000u, NULL);
  recover_without_hint ();
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
}
GST_END_TEST;

static gpointer
enable_reconnect (gpointer source)
{
  g_object_set (source, "reconnect", TRUE, NULL);
  return NULL;
}

GST_START_TEST (test_reconnect_toggle)
{
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_LOST);
  mock_uvc_set_max_frames (1);
  g_object_set (self, "auto-port-reset", FALSE, NULL);
  negotiate ();
  picture (CAMERA);

  /* No ordering between the property write and create's loss decision.
   * Either decision is valid, but TSan must see synchronized accesses. */
  GThread *writer = g_thread_new ("reconnect", enable_reconnect, self);
  GstFlowReturn flow = create ();
  g_thread_join (writer);
  gboolean enabled = FALSE;
  g_object_get (self, "reconnect", &enabled, NULL);
  fail_unless (enabled);
  fail_unless (flow == GST_FLOW_OK || flow == GST_FLOW_ERROR);
  fail_unless_equals_int (starts, flow == GST_FLOW_OK ? 2 : 1);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_fallback)
{
  g_object_set (self, "max-payload", HINT, NULL);
  negotiate ();
  /* The control still carries the hint after the request is withdrawn. */
  g_object_set (self, "max-payload", 0u, NULL);
  start_fails_on = HINT;
  picture (CAMERA);
  fail_unless_equals_int (starts, 2);
  fail_unless_equals_int (leftover, 0);
  klass->stop (src);

  g_object_set (self, "max-payload", HINT, NULL);
  clean_error = UVC_ERROR_PIPE;
  negotiate ();
  g_object_set (self, "max-payload", EDIT, NULL);
  fail_unless_equals_int (create (), GST_FLOW_ERROR);
  fail_unless_equals_int (mock_uvc_last_format_size_result (), UVC_ERROR_PIPE);
  fail_unless_equals_int (starts, 3);
  fail_unless_equals_int (reads ("max-payload"), EDIT);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_unrelated)
{
  g_object_set (self, "max-payload", HINT, NULL);
  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_REJECT);
  negotiate ();
  start_fails_on = CAMERA;
  fail_unless_equals_int (create (), GST_FLOW_ERROR);
  fail_unless_equals_int (starts, 1);
  fail_unless_equals_int (mock_uvc_format_size_call_count (), 2);
  /* The same control may start later. Only then is it in effect. */
  fail_unless_equals_int (reads ("max-payload"), HINT);
  start_fails_on = 0;
  picture (CAMERA);
  fail_unless_equals_int (reads ("max-payload"), CAMERA);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_count_refused)
{
  g_object_set (self, "transfer-buffers", 4u, NULL);
  negotiate ();
  picture (CAMERA);
  fail_unless_equals_int (reads ("transfer-buffers"), 4);
  g_object_set (self, "transfer-buffers", 8u, NULL);
  count_error = UVC_ERROR_BUSY;
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  picture (CAMERA);
  fail_unless_equals_int (mock_uvc_transfer_buffers_call_count (), 2);
  fail_unless_equals_int (reads ("transfer-buffers"), 8);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_caps_refused)
{
  g_object_set (self, "max-payload", HINT, NULL);
  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_REJECT);
  refuse_caps = TRUE;
  refused ();
  fail_unless_equals_int (caps_calls, 1);
  fail_unless_equals_int (reads ("max-payload"), HINT);
  fail_unless (self->frame_interval == 0 && self->negotiated_width == 0);
  offers (1920, 1080);
  klass->stop (src);

  refuse_caps = FALSE;
  negotiate ();
  picture (CAMERA);
  fail_unless_equals_int (caps_calls, 2);
  /* Downstream can already ask for the latency from inside the caps event. */
  fail_unless_equals_uint64 (caps_interval, INTERVAL);
  klass->stop (src);

  /* A refusal leaves the last session that worked as it was. */
  mock_uvc_set_frame_format (UVC_FRAME_FORMAT_H265);
  mock_uvc_set_format_mode (MOCK_UVC_FORMAT_CUSTOM_GEOMETRY);
  mock_uvc_set_geometry (1280, 720, 200000);
  refuse_caps = TRUE;
  fail_if (open_camera (), "negotiation must fail");
  fail_unless_equals_uint64 (caps_interval, GST_SECOND / 50);
  fail_unless_equals_uint64 (self->frame_interval, INTERVAL);
  fail_unless (self->frame_format == UVC_FRAME_FORMAT_H264
      && self->negotiated_width == 1920 && self->negotiated_height == 1080
      && self->negotiated_framerate == 30);
  offers (1280, 720);
}
GST_END_TEST;

/* EOS once the sink has its one picture, ERROR when the source gives up. */
static GstMessageType
play (GstElement *pipeline, GstElement *sink)
{
  GstBus *bus = gst_element_get_bus (pipeline);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  GstMessage *msg = gst_bus_timed_pop_filtered (bus, 5 * GST_SECOND,
      GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
  fail_unless (msg != NULL, "neither a picture nor an error");
  GstMessageType type = GST_MESSAGE_TYPE (msg);
  gst_message_unref (msg);
  GstSample *sample = NULL;
  g_object_get (sink, "last-sample", &sample, NULL);
  fail_unless ((sample != NULL) == (type == GST_MESSAGE_EOS));
  g_clear_pointer (&sample, gst_sample_unref);
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (bus);
  return type;
}

GST_START_TEST (test_stream_control_pipeline)
{
  GstPlugin *core = gst_plugin_load_file (g_getenv ("GST_COREELEMENTS_PLUGIN"), NULL);
  GstElement *pipeline = gst_pipeline_new (NULL);
  GstElement *sink = gst_element_factory_make ("fakesink", NULL);
  fail_unless (core != NULL && sink != NULL);
  g_object_set (sink, "num-buffers", 1, NULL);
  gst_bin_add_many (GST_BIN (pipeline), gst_object_ref (self), sink, NULL);
  fail_unless (gst_element_link (GST_ELEMENT (self), sink));

  g_object_set (self, "max-payload", HINT, NULL);
  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_REJECT);
  clean_error = UVC_ERROR_PIPE;
  fail_unless_equals_int (play (pipeline, sink), GST_MESSAGE_ERROR);
  fail_unless_equals_int (starts, 0);
  fail_unless_equals_int (play (pipeline, sink), GST_MESSAGE_EOS);
  fail_unless_equals_int (starts, 1);

  refuse_caps = TRUE;
  caps_calls = 0;
  fail_unless_equals_int (play (pipeline, sink), GST_MESSAGE_ERROR);
  fail_unless_equals_int (caps_calls, 1);
  fail_unless_equals_int (starts, 1);
  refuse_caps = FALSE;
  fail_unless_equals_int (play (pipeline, sink), GST_MESSAGE_EOS);
  gst_object_unref (pipeline);
  gst_object_unref (core);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_no_maximum)
{
  no_maximum = TRUE;
  negotiate ();
  picture (CAMERA);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  fail_unless_equals_int (mock_uvc_open_count (), 2);
  picture (CAMERA);
}
GST_END_TEST;

static gint64
refuse_reopen (GstLibuvcH264Src *s, gint attempt, guint seconds)
{
  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_REJECT);
  clean_error = UVC_ERROR_PIPE;
  return read_between (s, attempt, seconds);
}

/* The element's own error, 0 without one. The base class adds a second after it. */
static gint
next_error (GstBus *bus)
{
  g_autoptr (GstMessage) own = gst_bus_timed_pop_filtered (bus, 20 * GST_SECOND, GST_MESSAGE_ERROR);
  if (own == NULL)
    return 0;
  gst_message_unref (gst_bus_timed_pop_filtered (bus, GST_CLOCK_TIME_NONE, GST_MESSAGE_ERROR));
  g_autoptr (GError) error = NULL;
  gst_message_parse_error (own, &error, NULL);
  return error->domain == GST_RESOURCE_ERROR ? error->code : -1;
}

/* Recovery closed the camera. Playing again without a stop must not use it. */
GST_START_TEST (test_stream_control_resume)
{
  gst_object_unref (gst_plugin_load_file (g_getenv ("GST_COREELEMENTS_PLUGIN"), NULL));
  GstElement *pipeline = gst_pipeline_new (NULL);
  GstElement *sink = gst_element_factory_make ("fakesink", NULL);
  g_autoptr (GstBus) bus = gst_element_get_bus (pipeline);
  gst_bin_add_many (GST_BIN (pipeline), gst_object_ref (self), sink, NULL);
  fail_unless (gst_element_link (GST_ELEMENT (self), sink));
  gst_libuvc_h264_src_set_reconnect_backoff_hook (refuse_reopen);
  g_object_set (self, "reconnect", TRUE, "max-payload", HINT, NULL);
  mock_uvc_set_max_frames (1);
  gint codes[3];
  for (guint i = 0; i < 3; i++) {
    if (i > 0) {
      gst_element_set_state (pipeline, GST_STATE_PAUSED);
      gst_element_send_event (pipeline, gst_event_new_flush_start ());
      gst_element_send_event (pipeline, gst_event_new_flush_stop (TRUE));
    }
    if (i == 2)
      gst_pad_mark_reconfigure (GST_BASE_SRC_PAD (src));
    gst_element_set_state (pipeline, GST_STATE_PLAYING);
    codes[i] = next_error (bus);
  }
  gst_element_set_state (pipeline, GST_STATE_NULL);
  fail_unless_equals_int (starts, 1);
  fail_unless_equals_int (codes[0], GST_RESOURCE_ERROR_READ);
  fail_unless (codes[1] == GST_RESOURCE_ERROR_NOT_FOUND && codes[2] == codes[1],
      "resumes ended with %d and %d", codes[1], codes[2]);
  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_ACCEPT);
  mock_uvc_set_max_frames (0);
  g_object_set (sink, "num-buffers", 1, NULL);
  fail_unless_equals_int (play (pipeline, sink), GST_MESSAGE_EOS);
  gst_object_unref (pipeline);
}
GST_END_TEST;

/* Opens a camera that states `size` bytes for a picture and for a payload. Each time at
 * another USB address, so a Pocket 3 does not wait for its restart at a new picture size. */
static void
open_sized (guint16 vid, guint16 pid, guint16 width, guint16 height, guint32 size)
{
  static guint8 address = 1;
  mock_uvc_set_device_descriptor (0, vid, pid, NULL, 1, address++);
  mock_uvc_set_format_mode (MOCK_UVC_FORMAT_CUSTOM_GEOMETRY);
  mock_uvc_set_geometry (width, height, 333333);
  stated = size;
  negotiate ();
}

/* The Pocket 3 sends keyframes larger than it states, and libuvc cuts them at either size.
 * Every mode starts with the room of its largest one, and so does a reopened handle. */
GST_START_TEST (test_stream_control_sizes)
{
  static const struct { guint16 width, height; guint32 stated; } modes[] = {
    {1280, 720, STATED_720}, {720, 1280, STATED_720},
    {1920, 1080, 622080}, {1080, 1920, 622080},
    {3840, 2160, ROOM}, {3840, 2160, ROOM + 1}, /* never less than it states */
  };
  for (guint i = 0; i < G_N_ELEMENTS (modes); i++) {
    const guint32 room = MAX (modes[i].stated, ROOM);
    open_sized (0x2ca3, 0x0023, modes[i].width, modes[i].height, modes[i].stated);
    picture (room);
    fail_unless_equals_int (picture_size, room);
    fail_unless_equals_int (reads ("max-payload"), room);
    fail_unless (gst_libuvc_h264_src_reconnect (self));
    picture (room);
    fail_unless_equals_int (picture_size, room);
    fail_unless_equals_int (starts, 2 * (i + 1));
    klass->stop (src);
  }
  fail_unless_equals_int (mock_uvc_probe_call_count (), 0);
}
GST_END_TEST;

/* A Pocket 3 that does not start with that room starts with its own sizes, as before. One
 * that states them itself has nothing to go back to. */
GST_START_TEST (test_stream_control_sizes_refused)
{
  start_fails_on = ROOM;
  open_sized (0x2ca3, 0x0023, 1280, 720, STATED_720);
  picture (STATED_720);
  fail_unless_equals_int (picture_size, STATED_720);
  fail_unless_equals_int (reads ("max-payload"), STATED_720);
  fail_unless_equals_int (starts, 2);
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  picture (STATED_720);
  fail_unless_equals_int (starts, 4);
  klass->stop (src);

  open_sized (0x2ca3, 0x0023, 3840, 2160, ROOM);
  fail_unless_equals_int (create (), GST_FLOW_ERROR);
  fail_unless_equals_int (starts, 5);
}
GST_END_TEST;

/* The Pocket 3 accepts the room but sends nothing. Recovery must not ask for it again. */
static void
recover_from_silence (void)
{
  starts = 0;
  silent_on = ROOM;
  open_sized (0x2ca3, 0x0023, 1280, 720, STATED_720);
  self->consecutive_timeouts = 4;       /* one silent second from a disconnect */
  picture (STATED_720);
  fail_unless_equals_int (picture_size, STATED_720);
  fail_unless_equals_int (reads ("max-payload"), STATED_720);
  fail_unless_equals_int (starts, 2);
  /* Pictures at its own sizes do not show that the room works now. */
  fail_unless (gst_libuvc_h264_src_reconnect (self));
  picture (STATED_720);
  fail_unless_equals_int (starts, 3);
  klass->stop (src);
}

/* After a port reset, after a reconnect, and then a new start, which tries the room again. */
GST_START_TEST (test_stream_control_sizes_silent)
{
  gst_libuvc_h264_src_set_reset_device_hook (reset_port);
  g_object_set (self, "reset-settle-max-ms", 1000u, NULL);
  recover_from_silence ();
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
  g_object_set (self, "reconnect", TRUE, "auto-port-reset", FALSE, NULL);
  recover_from_silence ();
  silent_on = 0;
  open_sized (0x2ca3, 0x0023, 1280, 720, STATED_720);
  picture (ROOM);
}
GST_END_TEST;

/* A stream that had a picture with the room is lost, and the first reopen delivers nothing.
 * That happens in an ordinary recovery, so the next picture must still have the room. */
static void
keep_the_room (const struct stream *session)
{
  starts = 0;
  streams = session;
  open_sized (0x2ca3, 0x0023, 1280, 720, STATED_720);
  picture (ROOM);
  fail_unless_equals_int (starts, 1);
  picture (ROOM);
  fail_unless_equals_int (picture_size, ROOM);
  fail_unless_equals_int (reads ("max-payload"), ROOM);
  fail_unless_equals_int (starts, 3);
  klass->stop (src);
}

/* After a port reset, whose first reopen gets one second, and after a reconnect. */
GST_START_TEST (test_stream_control_sizes_kept)
{
  static const struct stream reset[] = {
    {MOCK_UVC_FRAME_LOST, 1}, {MOCK_UVC_FRAME_SILENT, 0}, {MOCK_UVC_FRAME_VALID, 0},
  }, reconnect[] = {
    {MOCK_UVC_FRAME_LOST, 1}, {MOCK_UVC_FRAME_LOST, 0}, {MOCK_UVC_FRAME_VALID, 0},
  };
  gst_libuvc_h264_src_set_reset_device_hook (reset_port);
  g_object_set (self, "reset-settle-max-ms", 10000u, NULL);
  keep_the_room (reset);
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
  g_object_set (self, "reconnect", TRUE, "auto-port-reset", FALSE, NULL);
  keep_the_room (reconnect);
}
GST_END_TEST;

/* A max-payload the camera accepted is used as it is. One it refused leaves the room. */
GST_START_TEST (test_stream_control_sizes_hint)
{
  g_object_set (self, "max-payload", HINT, NULL);
  open_sized (0x2ca3, 0x0023, 1280, 720, STATED_720);
  picture (HINT);
  fail_unless_equals_int (picture_size, STATED_720);
  klass->stop (src);

  mock_uvc_set_payload_mode (MOCK_UVC_PAYLOAD_REJECT);
  open_sized (0x2ca3, 0x0023, 1280, 720, STATED_720);
  picture (ROOM);
  fail_unless_equals_int (picture_size, ROOM);
  fail_unless_equals_int (starts, 2);
}
GST_END_TEST;

/* Every other camera starts with exactly what it states, and once. */
GST_START_TEST (test_stream_control_sizes_other)
{
  static const guint16 others[][2] = {
    {0x2ca3, 0x0020}, {0x2ca3, 0x0024}, {0x2ca2, 0x0023}, {0x19f7, 0x0080}, {0, 0},
  };
  for (guint i = 0; i < G_N_ELEMENTS (others); i++) {
    start_fails_on = 0;
    starts = 0;
    open_sized (others[i][0], others[i][1], 1280, 720, STATED_720);
    picture (STATED_720);
    fail_unless_equals_int (picture_size, STATED_720);
    fail_unless_equals_int (starts, 1);
    klass->stop (src);

    start_fails_on = STATED_720;
    negotiate ();
    fail_unless_equals_int (create (), GST_FLOW_ERROR);
    fail_unless_equals_int (starts, 2);
    klass->stop (src);
  }
}
GST_END_TEST;

#define WIDE "video/x-h264, width=(int)1920"
static gboolean (*real_negotiate) (GstBaseSrc *);
static GAsyncQueue *answers;

static gboolean
watch_negotiate (GstBaseSrc *s)
{
  gboolean accepted = real_negotiate (s);
  g_async_queue_push (answers, GINT_TO_POINTER (accepted ? 1 : 2));
  return accepted;
}

/* Once the source runs, changing the sink's caps sends it a RECONFIGURE event.
 * Whatever it answers, the camera still runs what it was started with. */
static gboolean
sink_takes (GstHarness *h, const gchar *caps)
{
  gst_harness_set_sink_caps_str (h, caps);
  gst_harness_play (h);
  gpointer answer = g_async_queue_timeout_pop (answers, 5 * G_TIME_SPAN_SECOND);
  fail_unless (answer != NULL, "the source never negotiated");
  gboolean accepted = answer == GINT_TO_POINTER (1);
  /* Pull past what was already queued, to a picture from after the answer. */
  for (guint left = accepted ? gst_harness_buffers_in_queue (h) + 1 : 0; left > 0; left--)
    gst_buffer_unref (gst_harness_pull (h));
  fail_unless_equals_int (self->negotiated_width, 1920);
  fail_unless_equals_int (reads ("max-payload"), HINT);
  fail_unless_equals_int (reads ("transfer-buffers"), 4);
  fail_unless_equals_int (mock_uvc_last_started_payload (), HINT);
  fail_unless (starts == 1 && caps_calls == 1 && mock_uvc_close_count () == 0);
  return accepted;
}

static GstHarness *
run_camera (void)
{
  mock_uvc_set_format_mode (MOCK_UVC_FORMAT_OSMO_LADDER);
  g_object_set (self, "max-payload", HINT, "transfer-buffers", 4u, NULL);
  answers = g_async_queue_new ();
  real_negotiate = klass->negotiate;
  klass->negotiate = watch_negotiate;
  GstHarness *h = gst_harness_new_with_element (GST_ELEMENT (self), NULL, "src");
  fail_unless (sink_takes (h, WIDE));
  return h;
}

/* A real restart is where an edited request takes effect. */
static void
restart (GstHarness *h, guint32 payload)
{
  gst_element_set_state (GST_ELEMENT (self), GST_STATE_NULL);
  klass->negotiate = real_negotiate;
  gst_harness_teardown (h);
  g_async_queue_unref (answers);
  negotiate ();
  picture (payload);
  fail_unless_equals_int (reads ("max-payload"), payload);
}

GST_START_TEST (test_stream_control_live_same)
{
  GstHarness *h = run_camera ();
  fail_unless (sink_takes (h, WIDE));
  restart (h, HINT);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_live_hint)
{
  GstHarness *h = run_camera ();
  g_object_set (self, "max-payload", EDIT, "transfer-buffers", 8u, NULL);
  fail_unless (sink_takes (h, WIDE));
  /* A sink that takes more does not get the camera's largest mode either. */
  fail_unless (sink_takes (h, "video/x-h264"));
  fail_unless_equals_int (mock_uvc_format_size_call_count (), 1);
  restart (h, EDIT);
}
GST_END_TEST;

GST_START_TEST (test_stream_control_live_mode)
{
  GstHarness *h = run_camera ();
  g_object_set (self, "max-payload", EDIT, NULL);
  fail_if (sink_takes (h, "video/x-h264, width=(int)1280"), "mode changed live");
  restart (h, EDIT);
}
GST_END_TEST;

static Suite *
stream_control_suite (void)
{
  Suite *suite = suite_create ("stream-control");
  TCase *tc = tcase_create ("control");
  tcase_add_checked_fixture (tc, setup, teardown);
  tcase_add_test (tc, test_stream_control_normal);
  tcase_add_test (tc, test_stream_control_restart);
  tcase_add_test (tc, test_stream_control_start_refused);
  tcase_add_test (tc, test_stream_control_reopen_refused);
  tcase_add_test (tc, test_stream_control_rejoin_start_refused);
  tcase_add_test (tc, test_stream_control_reset_start_refused);
  tcase_add_test (tc, test_reconnect_toggle);
  tcase_add_test (tc, test_stream_control_fallback);
  tcase_add_test (tc, test_stream_control_unrelated);
  tcase_add_test (tc, test_stream_control_count_refused);
  tcase_add_test (tc, test_stream_control_caps_refused);
  tcase_add_test (tc, test_stream_control_pipeline);
  tcase_add_test (tc, test_stream_control_no_maximum);
  tcase_add_test (tc, test_stream_control_live_same);
  tcase_add_test (tc, test_stream_control_live_hint);
  tcase_add_test (tc, test_stream_control_live_mode);
  tcase_add_test (tc, test_stream_control_resume);
  tcase_add_test (tc, test_stream_control_sizes);
  tcase_add_test (tc, test_stream_control_sizes_refused);
  tcase_add_test (tc, test_stream_control_sizes_silent);
  tcase_add_test (tc, test_stream_control_sizes_kept);
  tcase_add_test (tc, test_stream_control_sizes_hint);
  tcase_add_test (tc, test_stream_control_sizes_other);
  suite_add_tcase (suite, tc);
  return suite;
}

GST_CHECK_MAIN (stream_control);
