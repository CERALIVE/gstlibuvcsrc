/* Native PTZ property/signal tests for the libuvch264src element.
 *
 * Same harness shape as test_device_select.c: the element translation units, the
 * libuvc mock, and the driver are linked into ONE executable with the element
 * type registered statically, so the mock's last-written PTZ values live in this
 * process and are directly observable (mock_uvc_get_last_pantilt/zoom). Each
 * gst-check test is surfaced as its own ctest entry via GST_CHECKS.
 *
 * Covered (Task 12):
 *   test_ptz_properties      a PTZ-capable device: the pan/tilt/zoom properties
 *                            and the set-ptz action signal drive the device,
 *                            clamp to the probed range, and read back.
 *   test_ptz_capability_gate a device that reports no PTZ unit: properties and
 *                            the signal are no-ops, nothing reaches the device.
 *   the "handle" cases       a reopened or reset camera answers for itself before
 *                            it is moved, and no command touches a closed one.
 *   the "write" cases        a failed movement stays a control problem: no bus
 *                            error, and pictures keep coming.
 *   the "no_terminal" cases  a camera without a camera terminal plays, and gets no
 *                            control request at all.
 *
 * Results are captured while the pipeline is live and only asserted after
 * teardown: with CK_FORK=no a failing fail_unless longjmps out and would
 * otherwise leave the control thread keeping the process alive until the ctest
 * timeout (see test_device_select.c).
 */

#include <errno.h>
#include <poll.h>
#include <semaphore.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <gst/check/gstcheck.h>

#include "mock_libuvc.h"

/* Both headers define it, see test_reconnect.c. */
#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "ptz_control.h"

static void
setup (void)
{
  const gchar *core_plugin = g_getenv ("GST_COREELEMENTS_PLUGIN");
  if (core_plugin != NULL && *core_plugin != '\0') {
    GError *lerr = NULL;
    GstPlugin *p = gst_plugin_load_file (core_plugin, &lerr);
    fail_unless (p != NULL, "could not load core-elements plugin '%s': %s",
        core_plugin, lerr ? lerr->message : "(unknown)");
    gst_object_unref (p);
  }

  static gboolean registered = FALSE;
  if (!registered) {
    fail_unless (gst_element_register (NULL, "libuvch264src", GST_RANK_NONE,
            GST_TYPE_LIBUVC_H264_SRC), "failed to register libuvch264src");
    registered = TRUE;
  }

  mock_uvc_reset ();
}

static GstElement *
build_pipeline (void)
{
  GstElement *pipeline = gst_pipeline_new ("test-pipeline");
  GstElement *src = gst_element_factory_make ("libuvch264src", "src");
  GstElement *sink = gst_element_factory_make ("fakesink", "sink");

  fail_unless (pipeline != NULL && src != NULL && sink != NULL,
      "failed to create test elements");
  g_object_set (sink, "sync", FALSE, NULL);
  g_object_set (src, "index", "0", NULL);

  gst_bin_add_many (GST_BIN (pipeline), src, sink, NULL);
  fail_unless (gst_element_link (src, sink), "failed to link src ! sink");
  return pipeline;
}

GST_START_TEST (test_ptz_properties)
{
  mock_uvc_set_device_count (1);
  mock_uvc_set_ptz_range (-180000, 180000, -90000, 90000, 0, 100);

  GstElement *pipeline = build_pipeline ();
  GstElement *src = gst_bin_get_by_name (GST_BIN (pipeline), "src");
  fail_unless (src != NULL, "src not found in pipeline");

  /* READY->PAUSED runs start() synchronously on a live source, so the PTZ
   * capability probe has completed by the time set_state returns. */
  GstStateChangeReturn sret =
      gst_element_set_state (pipeline, GST_STATE_PAUSED);

  g_object_set (src, "pan", 1000, "tilt", 2000, "zoom", 50, NULL);
  int32_t set_pan = -1, set_tilt = -1;
  mock_uvc_get_last_pantilt (&set_pan, &set_tilt);
  uint16_t set_zoom = mock_uvc_get_last_zoom ();

  gint rpan = -1, rtilt = -1, rzoom = -1;
  g_object_get (src, "pan", &rpan, "tilt", &rtilt, "zoom", &rzoom, NULL);

  /* A request within the property's static range but past the probed device
   * range (max 180000 here) must clamp to the device maximum. */
  g_object_set (src, "pan", 500000, NULL);
  int32_t clamp_pan = -1, clamp_tilt = -1;
  mock_uvc_get_last_pantilt (&clamp_pan, &clamp_tilt);

  /* The same the other way round, and for zoom. */
  g_object_set (src, "pan", 1000, "tilt", -500000, "zoom", 60000, NULL);
  int32_t low_pan = -1, low_tilt = -1;
  mock_uvc_get_last_pantilt (&low_pan, &low_tilt);
  uint16_t high_zoom = mock_uvc_get_last_zoom ();

  /* The set-ptz action signal drives every axis in one emission. */
  gboolean sig_ret = FALSE;
  g_signal_emit_by_name (src, "set-ptz", -500, -600, 25, &sig_ret);
  int32_t sig_pan = -1, sig_tilt = -1;
  mock_uvc_get_last_pantilt (&sig_pan, &sig_tilt);
  uint16_t sig_zoom = mock_uvc_get_last_zoom ();

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (src);
  gst_object_unref (pipeline);

  fail_unless (sret != GST_STATE_CHANGE_FAILURE, "start() should have succeeded");
  fail_unless (set_pan == 1000 && set_tilt == 2000,
      "pan/tilt property did not reach the device: %d/%d", set_pan, set_tilt);
  fail_unless (set_zoom == 50,
      "zoom property did not reach the device: %u", set_zoom);
  fail_unless (rpan == 1000 && rtilt == 2000 && rzoom == 50,
      "property read-back mismatch: pan=%d tilt=%d zoom=%d", rpan, rtilt, rzoom);
  fail_unless (clamp_pan == 180000,
      "pan should clamp to the device maximum: %d", clamp_pan);
  fail_unless (clamp_tilt == 2000, "clamping pan moved tilt: %d", clamp_tilt);
  fail_unless (low_pan == 1000 && low_tilt == -90000 && high_zoom == 100,
      "tilt and zoom must clamp and leave pan alone: pan=%d tilt=%d zoom=%u",
      low_pan, low_tilt, high_zoom);
  fail_unless (sig_ret, "set-ptz should report success on a PTZ-capable device");
  fail_unless (sig_pan == -500 && sig_tilt == -600 && sig_zoom == 25,
      "set-ptz did not drive the device: pan=%d tilt=%d zoom=%u",
      sig_pan, sig_tilt, sig_zoom);
}

GST_END_TEST;

GST_START_TEST (test_ptz_capability_gate)
{
  mock_uvc_set_device_count (1);
  /* Camera reports no PanTilt/Zoom unit: every uvc_*_abs() returns NOT_SUPPORTED
   * so the probe must gate all three axes off. */
  mock_uvc_set_ptz_supported (false);

  GstElement *pipeline = build_pipeline ();
  GstElement *src = gst_bin_get_by_name (GST_BIN (pipeline), "src");
  fail_unless (src != NULL, "src not found in pipeline");

  GstStateChangeReturn sret =
      gst_element_set_state (pipeline, GST_STATE_PAUSED);

  /* The mock's last-written values start at 0; an unsupported device must stay
   * undriven however the properties and the signal are poked. */
  g_object_set (src, "pan", 1234, "tilt", 5678, "zoom", 42, NULL);
  gboolean sig_ret = TRUE;
  g_signal_emit_by_name (src, "set-ptz", 4321, 8765, 99, &sig_ret);

  int32_t pan = -1, tilt = -1;
  mock_uvc_get_last_pantilt (&pan, &tilt);
  uint16_t zoom = mock_uvc_get_last_zoom ();
  gint rpan = -1, rtilt = -1, rzoom = -1;
  g_object_get (src, "pan", &rpan, "tilt", &rtilt, "zoom", &rzoom, NULL);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (src);
  gst_object_unref (pipeline);

  fail_unless (sret != GST_STATE_CHANGE_FAILURE,
      "start() should still succeed on a device without PTZ");
  fail_unless (pan == 0 && tilt == 0,
      "unsupported camera must not be driven: pan/tilt=%d/%d", pan, tilt);
  fail_unless (zoom == 0,
      "unsupported camera zoom must not be driven: zoom=%u", zoom);
  fail_unless (!sig_ret, "set-ptz must report failure when no axis is supported");
  fail_unless (rpan == 0 && rtilt == 0 && rzoom == 0,
      "read-back should be 0 on an unsupported device: %d/%d/%d",
      rpan, rtilt, rzoom);
}

GST_END_TEST;

/* --- Handle, race and write cases ------------------------------------------ *
 * The wraps (see add_ptz_variant) exist in this executable only. */
enum
{ PAN, TILT, ZOOM, AXES };

/* How far a camera can move, and where it stands. */
typedef struct
{
  gint min[AXES], max[AXES], at[AXES];
} Camera;

#define CLOSE 0x100             /* uvc_close(), next to the uvc_req_code values */

static const gchar *const axis_name[] = { "pan", "tilt", "zoom" };

static GstElement *bin, *camera;
static gchar *runtime_dir;
static sem_t pictures, held, release, arrived;
static gint writes, reads, busy;        /* control transfers: all, all, running */
static gint met;                /* transfers on a closed handle, closes during one */
static gint hold;               /* the next such request stops at held/release */
static gint fail_req, fail_skip, fail_times, failed;
static gint empty;              /* a failing read is an empty answer instead */
static gint cut;                /* ... or one without its last byte */
static gint warned[AXES];       /* every warning that names the axis */
static gint misnamed;           /* ... but not the expected error */
static const gchar *expected_error;
static gpointer open_handle, next_camera;
static GMutex *control_lock;
static __thread gboolean closing;       /* this thread is closing the camera */
static __thread GMutex *watch_object;
static __thread guint object_locks;

/* TSan cannot see GLib's futex locks, so the element's are reported to it below.
 * The test's own barriers are hidden from it: they decide who runs when, but must
 * not be what makes a field used without its lock look safe. */
#ifdef __SANITIZE_THREAD__
#include <sanitizer/tsan_interface.h>
void AnnotateIgnoreSyncBegin (const char *, int);
void AnnotateIgnoreSyncEnd (const char *, int);
#else
#define AnnotateIgnoreSyncBegin(file, line)
#define AnnotateIgnoreSyncEnd(file, line)
#define __tsan_acquire(mutex)
#define __tsan_release(mutex)
#endif

static void
post (sem_t * sem)
{
  AnnotateIgnoreSyncBegin (__FILE__, __LINE__);
  sem_post (sem);
  AnnotateIgnoreSyncEnd (__FILE__, __LINE__);
}

static gboolean
wait_for (sem_t * sem)
{
  struct timespec until;
  gint res;
  clock_gettime (CLOCK_REALTIME, &until);
  until.tv_sec += 10;
  AnnotateIgnoreSyncBegin (__FILE__, __LINE__);
  do {
    res = sem_timedwait (sem, &until);
  } while (res != 0 && errno == EINTR);
  AnnotateIgnoreSyncEnd (__FILE__, __LINE__);
  return res == 0;
}

static void
hold_at (gint request)
{
  if (g_atomic_int_compare_and_exchange (&hold, request, 0)) {
    post (&held);
    wait_for (&release);
  }
}

static uvc_error_t
begin_transfer (uvc_device_handle_t * devh, gint req)
{
  g_atomic_int_inc (&busy);
  g_atomic_int_inc (req == UVC_SET_CUR ? &writes : &reads);
  if (devh != g_atomic_pointer_get (&open_handle))
    g_atomic_int_inc (&met);
  hold_at (req);
  if (req != g_atomic_int_get (&fail_req)
      || g_atomic_int_add (&fail_skip, -1) > 0
      || g_atomic_int_add (&fail_times, -1) <= 0)
    return UVC_SUCCESS;
  g_atomic_int_inc (&failed);
  return UVC_ERROR_IO;
}

#define TRANSFER(call, req, args, ...) \
  uvc_error_t __real_##call (uvc_device_handle_t *, __VA_ARGS__); \
  uvc_error_t __wrap_##call (uvc_device_handle_t * devh, __VA_ARGS__) { \
    uvc_error_t res = begin_transfer (devh, req); \
    if (res == UVC_SUCCESS) \
      res = __real_##call args; \
    g_atomic_int_add (&busy, -1); \
    return res; \
  }
TRANSFER (uvc_set_pantilt_abs, UVC_SET_CUR, (devh, pan, tilt),
    int32_t pan, int32_t tilt)
TRANSFER (uvc_set_zoom_abs, UVC_SET_CUR, (devh, zoom), uint16_t zoom)

/* Every read goes through this one, which returns how many bytes the camera sent. */
int __real_uvc_get_ctrl (uvc_device_handle_t *, uint8_t, uint8_t, void *, int,
    enum uvc_req_code);
int
__wrap_uvc_get_ctrl (uvc_device_handle_t * devh, uint8_t unit, uint8_t ctrl,
    void *data, int len, enum uvc_req_code req)
{
  int res = begin_transfer (devh, req);
  if (res == UVC_SUCCESS)
    res = __real_uvc_get_ctrl (devh, unit, ctrl, data, len, req);
  else if (g_atomic_int_get (&empty))
    res = 0;
  else if (g_atomic_int_get (&cut))
    res = __real_uvc_get_ctrl (devh, unit, ctrl, data, len, req) - 1;
  g_atomic_int_add (&busy, -1);
  return res;
}

/* Opening finds the next camera, or the same one after somebody moved it. */
uvc_error_t __real_uvc_open (uvc_device_t *, uvc_device_handle_t **);
uvc_error_t
__wrap_uvc_open (uvc_device_t * dev, uvc_device_handle_t ** devh)
{
  uvc_error_t res = __real_uvc_open (dev, devh);
  const Camera *c = g_atomic_pointer_get (&next_camera);
  if (res == UVC_SUCCESS && c != NULL) {
    mock_uvc_set_ptz_range (c->min[PAN], c->max[PAN], c->min[TILT],
        c->max[TILT], c->min[ZOOM], c->max[ZOOM]);
    __real_uvc_set_pantilt_abs (*devh, c->at[PAN], c->at[TILT]);
    __real_uvc_set_zoom_abs (*devh, c->at[ZOOM]);
  }
  g_atomic_pointer_set (&open_handle, res == UVC_SUCCESS ? *devh : NULL);
  return res;
}

void __real_uvc_close (uvc_device_handle_t *);
void
__wrap_uvc_close (uvc_device_handle_t * devh)
{
  g_atomic_pointer_set (&open_handle, NULL);
  if (g_atomic_int_get (&busy) > 0)
    g_atomic_int_inc (&met);
  post (&arrived);
  hold_at (CLOSE);
  __real_uvc_close (devh);
}

/* A closing thread also tells the test when a running command makes it wait. */
void __real_g_mutex_lock (GMutex *);
void
__wrap_g_mutex_lock (GMutex * mutex)
{
  if (mutex == watch_object)
    object_locks++;
  gboolean watched = closing && mutex == control_lock;
  if (!watched || !g_mutex_trylock (mutex)) {
    if (watched)
      post (&arrived);
    __real_g_mutex_lock (mutex);
  }
  __tsan_acquire (mutex);
}

void __real_g_mutex_unlock (GMutex *);
void
__wrap_g_mutex_unlock (GMutex * mutex)
{
  __tsan_release (mutex);
  __real_g_mutex_unlock (mutex);
}

/* Only pictures whose offset advances count. */
static GstPadProbeReturn
count_picture (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  static gint last = -1;
  gint offset = (gint) GST_BUFFER_OFFSET (GST_PAD_PROBE_INFO_BUFFER (info));
  if (offset > g_atomic_int_get (&last))
    post (&pictures);
  g_atomic_int_set (&last, offset);
  return GST_PAD_PROBE_OK;
}

static void
count_warning (GstDebugCategory * category, GstDebugLevel level,
    const gchar * file, const gchar * function, gint line, GObject * object,
    GstDebugMessage * message, gpointer data)
{
  const gchar *text = gst_debug_message_get (message);
  const gchar *error = g_atomic_pointer_get (&expected_error);
  for (gint axis = PAN; axis < AXES && level == GST_LEVEL_WARNING; axis++)
    if (strstr (text, axis_name[axis])) {
      g_atomic_int_inc (&warned[axis]);
      if (strstr (text, error) == NULL)
        g_atomic_int_inc (&misnamed);
    }
}

static gint64
no_backoff (GstLibuvcH264Src * self, gint attempt, guint backoff_s)
{
  return 0;
}

static const Camera first_camera = {
  {-180000, -90000, 0}, {180000, 90000, 100}, {11, 22, 33}
};

static void
setup_faults (void)
{
  setup ();
  /* The per-case TMPDIR can exceed the Unix socket path limit. */
  runtime_dir = g_strdup ("/tmp/uvc-ptz-XXXXXX");
  fail_unless (g_mkdtemp (runtime_dir) != NULL);
  g_setenv ("XDG_RUNTIME_DIR", runtime_dir, TRUE);
  sem_init (&pictures, 0, 0);
  sem_init (&held, 0, 0);
  sem_init (&release, 0, 0);
  sem_init (&arrived, 0, 0);
  next_camera = (gpointer) &first_camera;
  expected_error = "Input/output error";        /* what fail_requests() injects */
  bin = build_pipeline ();
  camera = gst_bin_get_by_name (GST_BIN (bin), "src");
  control_lock = &((GstLibuvcH264Src *) camera)->control_mutex;
  g_object_set (camera, "control-socket", TRUE, NULL);
  GstPad *pad = gst_element_get_static_pad (camera, "src");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER, count_picture, NULL, NULL);
  gst_object_unref (pad);
  gst_debug_set_active (TRUE);
  gst_debug_set_threshold_for_name ("libuvch264src", GST_LEVEL_WARNING);
  gst_debug_add_log_function (count_warning, NULL, NULL);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (no_backoff);
}

/* A passing test must stop the pipeline itself: gst-check waits for its threads
 * before it runs this. */
static void
teardown_faults (void)
{
  gst_element_set_state (bin, GST_STATE_NULL);
  gst_debug_remove_log_function (count_warning);
  gst_libuvc_h264_src_set_reconnect_backoff_hook (NULL);
  gst_libuvc_h264_src_set_reset_device_hook (NULL);
  gst_object_unref (camera);
  gst_object_unref (bin);
  g_rmdir (runtime_dir);
  g_free (runtime_dir);
}

/* Three more pictures, and nothing on the bus says the capture broke. */
static gboolean
plays (void)
{
  GstBus *bus = gst_element_get_bus (bin);
  while (sem_trywait (&pictures) == 0);
  gst_element_set_state (bin, GST_STATE_PLAYING);
  gboolean ok = wait_for (&pictures) && wait_for (&pictures)
      && wait_for (&pictures);
  GstMessage *error = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR);
  gst_object_unref (bus);
  if (error != NULL)
    gst_message_unref (error);
  return ok && error == NULL;
}

/* Fail times such requests after skipping some, and count from zero again. */
static void
fail_requests (gint req, gint skip, gint times)
{
  g_atomic_int_set (&fail_req, 0);
  g_atomic_int_set (&failed, 0);
  g_atomic_int_set (&writes, 0);
  g_atomic_int_set (&reads, 0);
  g_atomic_int_set (&fail_skip, skip);
  g_atomic_int_set (&fail_times, times);
  g_atomic_int_set (&fail_req, req);
}

/* Where the camera really is. */
static gboolean
camera_at (const gint * want)
{
  gint at[AXES];
  mock_uvc_get_last_pantilt (&at[PAN], &at[TILT]);
  at[ZOOM] = mock_uvc_get_last_zoom ();
  return memcmp (at, want, sizeof (at)) == 0;
}

static gboolean
reads_back (const gint * want)
{
  gint at[AXES];
  g_object_get (camera, "pan", &at[PAN], "tilt", &at[TILT], "zoom", &at[ZOOM],
      NULL);
  return memcmp (at, want, sizeof (at)) == 0;
}

static gboolean
answers (const gchar * request, const gchar * want)
{
  gchar *path = NULL, reply[256] = "";
  struct sockaddr_un addr = {.sun_family = AF_UNIX };
  g_object_get (camera, "control-socket-path", &path, NULL);
  g_strlcpy (addr.sun_path, path, sizeof (addr.sun_path));
  g_free (path);
  int fd = socket (AF_UNIX, SOCK_STREAM, 0);
  ssize_t n = -1;
  if (connect (fd, (struct sockaddr *) &addr, sizeof (addr)) == 0
      && send (fd, request, strlen (request), MSG_NOSIGNAL) == (ssize_t) strlen (request))
    n = recv (fd, reply, sizeof (reply) - 1, MSG_WAITALL);
  close (fd);
  gboolean matches = n == (ssize_t) strlen (want) && g_str_equal (reply, want);
  if (!matches)
    g_print ("%s: got '%s', want '%s'\n", request, reply, want);
  return matches;
}

static gboolean
set_ptz (gint pan, gint tilt, gint zoom)
{
  gboolean ok = FALSE;
  g_signal_emit_by_name (camera, "set-ptz", pan, tilt, zoom, &ok);
  return ok;
}

/* Close and reopen as create() does after silence, but between two pictures. */
static gpointer
rejoin (gpointer next)
{
  GstBaseSrc *src = GST_BASE_SRC (camera);
  gst_element_set_state (bin, GST_STATE_PAUSED);
  /* PAUSED only interrupts create(). If that returns after the next PLAYING, GstBaseSrc
   * takes it for a stop and no picture follows. A flush waits until it has returned. */
  gst_element_send_event (camera, gst_event_new_flush_start ());
  gst_element_send_event (camera, gst_event_new_flush_stop (FALSE));
  g_atomic_pointer_set (&next_camera, next);
  closing = TRUE;
  gboolean back = gst_libuvc_h264_src_reconnect ((GstLibuvcH264Src *) src);
  closing = FALSE;
  return GINT_TO_POINTER (back);
}

static gpointer
stop_element (gpointer next)
{
  closing = TRUE;
  gst_element_set_state (bin, GST_STATE_NULL);
  closing = FALSE;
  return NULL;
}

/* The first command after a rejoin, on cameras with other ranges and positions.
 * Pictures come back before anything is asked of the camera's controls. */
GST_START_TEST (test_ptz_rejoin)
{
  static const struct
  {
    Camera next;
    gint axis, value, want[AXES];
  } cases[] = {
    {{{-5000, -6000, 10}, {5000, 6000, 40}, {300, -400, 20}},
        PAN, 30000, {5000, -400, 20}},
    {{{-7000, -2000, 5}, {7000, 2000, 35}, {-700, 800, 30}},
        TILT, -30000, {-700, -2000, 30}},
    {{{-5000, -6000, 10}, {5000, 6000, 40}, {301, -401, 21}},
        ZOOM, 30000, {301, -401, 40}},
    /* Tilt is fixed on these two: never driven, and sent back as it is. */
    {{{-5000, 900, 10}, {5000, 900, 40}, {302, 900, 22}},
        TILT, 100, {302, 900, 22}},
    {{{-5000, 900, 10}, {5000, 900, 40}, {303, 900, 23}},
        PAN, 100, {100, 900, 23}},
  };
  gboolean ok = plays () && set_ptz (1000, 2000, 50);
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    const gchar *axis = axis_name[cases[i].axis];
    gint value = -1;
    fail_requests (0, 0, 0);
    gboolean back = rejoin ((gpointer) &cases[i].next) != NULL && plays ();
    gboolean unasked = g_atomic_int_get (&reads) + g_atomic_int_get (&writes) == 0;
    g_object_set (camera, axis, cases[i].value, NULL);
    g_object_get (camera, axis, &value, NULL);
    gboolean right = camera_at (cases[i].want)
        && g_atomic_int_get (&writes) == (cases[i].next.min[cases[i].axis]
            < cases[i].next.max[cases[i].axis])
        && value == cases[i].want[cases[i].axis];
    g_print ("rejoin %u: back=%d unasked=%d right=%d\n", i, back, unasked, right);
    ok = ok && back && unasked && right;
  }

  /* The socket's questions refresh it too, and the properties follow. */
  static const Camera last = { {-50, -60, 7}, {50, 60, 8}, {1, 2, 8} };
  ok = rejoin ((gpointer) &last) != NULL && plays () && ok;
  ok = answers ("GET_POSITION", "OK pan=1 tilt=2 zoom=8")
      && answers ("GET_CAPABILITIES",
      "CAPABILITIES: pan=[-50,50] tilt=[-60,60] zoom=[7,8]")
      && reads_back (last.at) && answers ("PAN_TILT 90 -90",
      "OK pan=50 tilt=-60") && ok;

  /* A camera without these controls is not driven at all. */
  mock_uvc_set_ptz_supported (FALSE);
  ok = rejoin (NULL) != NULL && plays () && ok;
  fail_requests (0, 0, 0);
  ok = !set_ptz (1, 1, 1) && answers ("ZOOM 1", "ERROR: zoom not supported")
      && answers ("PAN_TILT 1 1", "ERROR: pan/tilt not supported")
      && g_atomic_int_get (&writes) == 0 && ok;
  gst_libuvc_h264_src_ptz_withdraw ((GstLibuvcH264Src *) camera);
  ok = answers ("ZOOM 1", "ERROR: zoom transfer failed")
      && answers ("PAN_TILT 1 1", "ERROR: pan/tilt transfer failed")
      && g_atomic_int_get (&writes) == 0 && ok;
  stop_element (NULL);
  fail_unless (ok, "a rejoined camera was driven from the old one's state");
}

GST_END_TEST;

/* The port reset sends the camera home before anybody reopens it. */
static gint reset_while_busy;
static gpointer set_pan (gpointer unused);

static gint
reset_to_home (GstLibuvcH264Src * self)
{
  static const Camera home = { {-9000, -9000, 0}, {9000, 9000, 90}, {0, 0, 0} };
  g_atomic_int_set (&reset_while_busy, g_atomic_int_get (&busy));
  post (&release);
  g_atomic_pointer_set (&next_camera, (gpointer) &home);
  g_object_set (self, "pan", 1700, NULL);
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_VALID);
  mock_uvc_set_max_frames (0);
  return 0;
}

/* Real silence, a reset, and the first command after it. */
GST_START_TEST (test_ptz_reset)
{
  static const gint want[] = { 1800, 0, 0 };
  mock_uvc_set_frame_mode (MOCK_UVC_FRAME_DISCONNECT);
  mock_uvc_set_max_frames (3);
  gst_libuvc_h264_src_set_reset_device_hook (reset_to_home);
  gboolean moved = plays () && set_ptz (1000, 2000, 50);
  g_atomic_int_set (&hold, UVC_SET_CUR);
  GThread *command = g_thread_new ("command", set_pan, NULL);
  gboolean reached = wait_for (&held);
  fail_requests (0, 0, 0);
  gboolean back = plays ();
  g_thread_join (command);
  gint during = g_atomic_int_get (&writes);
  g_object_set (camera, "pan", 1800, NULL);
  gboolean right = camera_at (want);
  g_print ("reset: moved=%d back=%d during=%d right=%d\n", moved, back, during,
      right);
  stop_element (NULL);
  fail_unless (reached && g_atomic_int_get (&reset_while_busy) == 1,
      "the port reset waited for the stuck transfer");
  fail_unless (moved && back && during == 0 && right,
      "a reset camera was driven from its old position");
}

GST_END_TEST;

/* The camera does not say where it stands or how far it goes: at start, then
 * after a rejoin for every request. Nothing may move until it answers again. */
GST_START_TEST (test_ptz_unknown_position)
{
  static const gint silent[] = {
    UVC_GET_CUR, UVC_GET_CUR, UVC_GET_MIN, UVC_GET_MAX, UVC_GET_RES
  };
  static const Camera next = { {-900, -900, 0}, {900, 900, 90}, {70, 80, 9} };
  gboolean ok = TRUE;
  for (guint i = 0; i < G_N_ELEMENTS (silent); i++) {
    const gint *at = i == 0 ? first_camera.at : next.at;
    const gint want[] = { 510, at[TILT], at[ZOOM] };
    fail_requests (silent[i], 0, G_MAXINT);
    gboolean back = (i == 0 || rejoin ((gpointer) &next) != NULL) && plays ();
    g_object_set (camera, "pan", 500, "tilt", 600, NULL);
    gboolean refused = answers ("PAN_TILT 500 600",
        "ERROR: pan/tilt transfer failed")
        && answers ("GET_POSITION", "ERROR: camera did not report its position")
        && !set_ptz (500, 600, at[ZOOM]);
    gboolean still = camera_at (at) && g_atomic_int_get (&failed) > 0;
    fail_requests (0, 0, 0);
    g_object_set (camera, "pan", 510, NULL);
    gboolean recovered = camera_at (want) && answers ("ZOOM 44", "OK zoom=44")
        && plays ();
    g_print ("unknown %#x: back=%d refused=%d still=%d recovered=%d\n",
        silent[i], back, refused, still, recovered);
    ok = ok && back && refused && still && recovered;
  }
  stop_element (NULL);
  fail_unless (ok, "an axis was driven without knowing its partner");
}

GST_END_TEST;

/* An empty answer is a finished transfer without a position in it. Nothing may move
 * on it either, with the ranges still to be asked for or already known. */
GST_START_TEST (test_ptz_empty_position)
{
  static const Camera next = { {-900, -900, 0}, {900, 900, 90}, {70, 80, 9} };
  static const gint want[] = { 510, 80, 9 };
  gboolean ok = plays ();
  for (gint ranged = FALSE; ranged <= TRUE; ranged++) {
    gboolean back = rejoin ((gpointer) &next) != NULL && plays ();
    fail_requests (UVC_GET_CUR, 0, 1);
    if (ranged)
      g_object_set (camera, "pan", 500, NULL);
    fail_requests (UVC_GET_CUR, 0, G_MAXINT);
    memset (warned, 0, sizeof (warned));
    g_atomic_int_set (&misnamed, 0);
    g_atomic_int_set (&empty, TRUE);
    g_object_set (camera, "pan", 500, NULL);
    int32_t pan, tilt;
    mock_uvc_get_last_pantilt (&pan, &tilt);
    gboolean still = camera_at (next.at) && warned[PAN] == 1
        && warned[TILT] == 0 && g_atomic_int_get (&failed) > 0
        && g_atomic_int_get (&misnamed) == 0;
    gboolean refused = answers ("PAN_TILT 500 600",
        "ERROR: pan/tilt transfer failed")
        && answers ("GET_POSITION", "ERROR: camera did not report its position")
        && g_atomic_int_get (&writes) == 0;
    g_atomic_int_set (&empty, FALSE);
    fail_requests (0, 0, 0);
    g_object_set (camera, "pan", 510, NULL);
    gboolean recovered = camera_at (want) && plays ();
    g_print ("empty ranged=%d: back=%d pan=%d tilt=%d still=%d refused=%d "
        "recovered=%d\n", ranged, back, pan, tilt, still, refused, recovered);
    ok = ok && back && still && refused && recovered;
  }
  /* An empty limit rules out only the pair. The step is not used for moves. */
  const gint requests[] = { UVC_GET_MIN, UVC_GET_MAX, UVC_GET_RES };
  for (guint i = 0; i < G_N_ELEMENTS (requests); i++) {
    gboolean step = requests[i] == UVC_GET_RES;
    gboolean back = rejoin ((gpointer) &next) != NULL && plays ();
    fail_requests (requests[i], 0, 1);
    g_atomic_int_set (&empty, TRUE);
    gboolean moved = set_ptz (100, 200, 44);
    g_atomic_int_set (&empty, FALSE);
    gboolean caps = answers ("GET_CAPABILITIES", step ?
        "CAPABILITIES: pan=[-900,900] tilt=[-900,900] zoom=[0,90]" :
        "CAPABILITIES: zoom=[0,90]");
    gboolean position = answers ("GET_POSITION", step ?
        "OK pan=100 tilt=200 zoom=44" : "OK pan=0 tilt=0 zoom=44");
    g_print ("empty %#x: moved=%d caps=%d position=%d writes=%d\n",
        requests[i], moved, caps, position, writes);
    ok = back && moved && caps && position && failed == 1
        && writes == (step ? 3 : 1) && ok;
  }
  static const Camera wide = { {G_MININT32, -900, 0}, {900, 900, 90}, {70, 80, 9} };
  gboolean wide_ok = rejoin ((gpointer) &wide) != NULL && plays ()
      && answers ("PAN_TILT 10 20", "OK pan=10 tilt=20");
  stop_element (NULL);
  fail_unless (ok && wide_ok, "wrong treatment of an empty answer or range limit");
}

GST_END_TEST;

/* An empty zoom answer counts as 0. Pan and tilt are asked first and answer in full,
 * so only the zoom's own question comes back empty. This camera's zoom starts at 10:
 * without its minimum it is driven below that, and without its maximum not at all. */
GST_START_TEST (test_ptz_empty_zoom)
{
  static const Camera next = { {-900, -900, 10}, {900, 900, 90}, {70, 80, 20} };
  static const struct
  {
    const gchar *name;
    gint request;
    const gchar *position, *zoom_range, *told;
    gint zoom;                  /* where "ZOOM 5" leaves the camera */
  } cases[] = {
    {"min", UVC_GET_MIN, "OK pan=70 tilt=80 zoom=20", " zoom=[0,90]",
        "OK zoom=5", 5},
    {"max", UVC_GET_MAX, "OK pan=70 tilt=80 zoom=0", "",
        "ERROR: zoom not supported", 20},
    {"res", UVC_GET_RES, "OK pan=70 tilt=80 zoom=20", " zoom=[10,90]",
        "OK zoom=10", 10},
    {"cur", UVC_GET_CUR, "OK pan=70 tilt=80 zoom=0", " zoom=[10,90]",
        "OK zoom=10", 10},
  };
  guint i = 0;
  while (i < G_N_ELEMENTS (cases)
      && g_strcmp0 (cases[i].name, g_getenv ("PTZ_CASE")) != 0)
    i++;
  fail_unless (i < G_N_ELEMENTS (cases), "unknown PTZ_CASE");

  gboolean back = plays () && rejoin ((gpointer) &next) != NULL && plays ();
  fail_requests (cases[i].request, 1, 1);
  g_atomic_int_set (&empty, TRUE);
  gboolean position = answers ("GET_POSITION", cases[i].position);
  g_atomic_int_set (&empty, FALSE);
  gint unanswered = g_atomic_int_get (&failed);

  gchar *range = g_strconcat ("CAPABILITIES: pan=[-900,900] tilt=[-900,900]",
      cases[i].zoom_range, NULL);
  gboolean caps = answers ("GET_CAPABILITIES", range);
  g_free (range);
  const gint want[] = { 70, 80, cases[i].zoom };
  gboolean moved = answers ("ZOOM 5", cases[i].told) && camera_at (want)
      && g_atomic_int_get (&writes) == g_str_has_prefix (cases[i].told, "OK");
  gboolean still_plays = plays ();
  g_print ("empty zoom %s: back=%d unanswered=%d position=%d caps=%d moved=%d "
      "plays=%d\n", cases[i].name, back, unanswered, position, caps, moved,
      still_plays);
  stop_element (NULL);
  fail_unless (back && unanswered == 1 && position && caps && moved
      && still_plays, "wrong treatment of an empty zoom answer");
}

GST_END_TEST;

/* Half an answer is no position either, though a zoom does not need one. A limit or
 * step that is cut off leaves the camera without that control. */
GST_START_TEST (test_ptz_short_answer)
{
  static const Camera next = { {-900, -900, 0}, {900, 900, 90}, {70, 80, 9} };
  static const gint requests[] = {
    UVC_GET_CUR, UVC_GET_MIN, UVC_GET_MAX, UVC_GET_RES
  };
  static const gint zoomed[] = { 70, 80, 44 };
  gboolean ok = plays ();
  for (guint i = 0; i < G_N_ELEMENTS (requests); i++)
    for (gint zoom = FALSE; zoom <= TRUE; zoom++) {
      gboolean position = requests[i] == UVC_GET_CUR, moves = position && zoom;
      gboolean back = rejoin ((gpointer) &next) != NULL && plays ();
      fail_requests (requests[i], 0, G_MAXINT);
      g_atomic_int_set (&cut, TRUE);
      gboolean told = zoom ? answers ("ZOOM 44",
          moves ? "OK zoom=44" : "ERROR: zoom not supported")
          : answers ("PAN_TILT 500 600", position ?
          "ERROR: pan/tilt transfer failed" : "ERROR: pan/tilt not supported");
      g_atomic_int_set (&cut, FALSE);
      gboolean right = camera_at (moves ? zoomed : next.at)
          && g_atomic_int_get (&writes) == moves && g_atomic_int_get (&failed) > 0;
      g_print ("short %#x zoom=%d: back=%d told=%d right=%d\n", requests[i], zoom,
          back, told, right);
      ok = ok && back && told && right;
    }
  stop_element (NULL);
  fail_unless (ok, "an answer that was cut off was taken for a whole one");
}

GST_END_TEST;

/* A camera without a camera terminal has nothing to send these requests to: not when it
 * starts, not for a command of any kind that comes first on its handle, and not when it
 * takes the place of a camera that could move. It plays and says it cannot move. */
GST_START_TEST (test_ptz_no_terminal)
{
  static const gchar *const commands[][2] = {
    {"ZOOM 1", "ERROR: zoom not supported"},
    {"PAN_TILT 1 1", "ERROR: pan/tilt not supported"},
    {"GET_CAPABILITIES", "CAPABILITIES:"},
    {"GET_POSITION", "OK pan=0 tilt=0 zoom=0"},
  };
  GstLibuvcH264Src *self = (GstLibuvcH264Src *) camera;
  const gchar *when = g_getenv ("PTZ_CASE");
  gboolean rejoined = g_str_equal (when, "rejoin");
  gboolean first = g_str_equal (when, "command");
  gboolean ok = !rejoined || (plays () && set_ptz (1000, 2000, 50));
  g_atomic_pointer_set (&next_camera, NULL);    /* opening it must not place it */
  mock_uvc_set_camera_terminal (false);
  ok = (!rejoined || rejoin (NULL) != NULL) && plays () && ok;
  g_print ("no terminal %s: playing=%d requests=%d\n", when, ok,
      mock_uvc_unaddressed_request_count ());

  for (guint i = 0; i < G_N_ELEMENTS (commands) && (first || rejoined); i++) {
    if (first)                  /* as after a rejoin: nothing is known yet */
      gst_libuvc_h264_src_ptz_set_handle (self, g_atomic_pointer_get (&open_handle));
    ok = answers (commands[i][0], commands[i][1]) && ok;
  }
  if (first) {
    gst_libuvc_h264_src_ptz_set_handle (self, g_atomic_pointer_get (&open_handle));
    ok = !set_ptz (1, 1, 1) && ok;
    gst_libuvc_h264_src_ptz_set_handle (self, g_atomic_pointer_get (&open_handle));
    g_object_set (camera, "pan", 1, "tilt", 1, "zoom", 1, NULL);
  }
  ok = plays () && ok;
  stop_element (NULL);
  gint requests = mock_uvc_unaddressed_request_count ();
  fail_unless (requests == 0, "%d requests had no camera terminal to go to", requests);
  fail_unless (ok, "a camera without a camera terminal must play and refuse to move");
}

GST_END_TEST;

/* The engine checks each camera of a stream before the start, one after the other, and
 * waits until it is closed again. So a camera that answers nothing is closed before its
 * start fails, was asked nothing else, and the error says why. */
GST_START_TEST (test_ptz_silent)
{
  GError *error = NULL;
  GstBus *bus = gst_element_get_bus (bin);
  mock_uvc_set_answer_time (2000);
  GstStateChangeReturn ret = gst_element_set_state (bin, GST_STATE_PAUSED);
  gint opened = mock_uvc_open_count (), closed = mock_uvc_close_count ();
  GstMessage *message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR);
  if (message != NULL)
    gst_message_parse_error (message, &error, NULL);
  stop_element (NULL);
  g_print ("silent: state=%d questions=%d controls=%d opened=%d closed=%d error=%s\n",
      ret, mock_uvc_question_count (), g_atomic_int_get (&reads), opened, closed,
      error ? error->message : "none");
  gboolean named = g_error_matches (error, GST_RESOURCE_ERROR,
      GST_RESOURCE_ERROR_FAILED) && strstr (error->message, "does not answer");
  g_clear_error (&error);
  if (message != NULL)
    gst_message_unref (message);
  gst_object_unref (bus);
  fail_unless (ret == GST_STATE_CHANGE_FAILURE && named,
      "the start must fail and say that the camera does not answer");
  fail_unless (mock_uvc_question_count () == 1 && g_atomic_int_get (&reads) == 0,
      "a silent camera must be asked once and nothing else");
  fail_unless (opened == 1 && closed == 1,
      "the camera must be closed when the start returns");
}

GST_END_TEST;

/* Only silence counts. A camera that is slow, or fails this one question in another way,
 * starts as before and keeps pan, tilt and zoom. */
GST_START_TEST (test_ptz_late_answer)
{
  static const gint want[] = { 1000, 2000, 50 };
  mock_uvc_set_answer_time (1999);
  gboolean slow = plays () && set_ptz (1000, 2000, 50) && camera_at (want)
      && mock_uvc_question_count () == 1;
  mock_uvc_set_answer_time (0);
  mock_uvc_set_failure (MOCK_UVC_STEP_ANSWER, UVC_ERROR_IO, 0);
  gboolean refused = rejoin ((gpointer) &first_camera) != NULL && plays ()
      && set_ptz (1000, 2000, 50) && camera_at (want)
      && mock_uvc_question_count () == 2;
  stop_element (NULL);
  g_print ("late answer: slow=%d refused=%d questions=%d\n", slow, refused,
      mock_uvc_question_count ());
  fail_unless (slow && refused, "a camera that answers must start with its controls");
}

GST_END_TEST;

/* Commands for close_during(): true when they did or reported what they must. */
static gpointer
set_pan (gpointer unused)
{
  g_object_set (camera, "pan", 600, NULL);
  return GINT_TO_POINTER (TRUE);
}

static gpointer
zoom_by_socket (gpointer unused)
{
  return GINT_TO_POINTER (answers ("ZOOM 44", "ERROR: zoom transfer failed"));
}

static gpointer
zoom_by_action (gpointer unused)
{
  return GINT_TO_POINTER (!set_ptz (500, 600, 44));
}

static gpointer
query_by_socket (gpointer unused)
{
  return GINT_TO_POINTER (answers ("GET_CAPABILITIES",
          "ERROR: camera did not report its capabilities"));
}

/* A command stops at the given request; a closing thread must then wait for it,
 * and reading a property must not. */
static gboolean
close_during (gint request, GThreadFunc run, GThreadFunc close_camera,
    const Camera * next)
{
  gint pan;
  while (sem_trywait (&arrived) == 0);
  g_atomic_int_set (&hold, request);
  GThread *command = g_thread_new ("command", run, NULL);
  gboolean reached = wait_for (&held);
  GThread *closer = g_thread_new ("close", close_camera, (gpointer) next);
  reached = wait_for (&arrived) && reached;
  g_object_get (camera, "pan", &pan, NULL);
  gboolean waited = g_atomic_int_get (&met) == 0;
  post (&release);
  gboolean told = g_thread_join (command) != NULL;
  g_thread_join (closer);
  return reached && waited && told;
}

/* The camera is stopped or replaced while commands arrive. */
GST_START_TEST (test_ptz_race)
{
  static const Camera next = { {-900, -900, 0}, {900, 900, 90}, {70, 80, 9} };
  static const Camera after = { {-900, -900, 0}, {900, 900, 90}, {7, 8, 9} };
  static const gint want[] = { 7, 500, 9 };
  gboolean stop = g_str_equal (g_getenv ("PTZ_CASE"), "stop");
  GThreadFunc close_camera = stop ? stop_element : rejoin;
  gboolean ok = plays () && set_ptz (1000, 2000, 50);

  /* Moving when the camera is closed. */
  gboolean waited = close_during (UVC_SET_CUR, set_pan, close_camera, &next);
  ok = plays () && ok;

  /* Already closing when the command arrives: it neither waits nor moves. */
  g_atomic_int_set (&hold, CLOSE);
  GThread *closer = g_thread_new ("close", close_camera, (gpointer) & next);
  gboolean reached = wait_for (&held);
  fail_requests (0, 0, 0);
  gboolean refused = !set_ptz (700, 800, 60) && g_atomic_int_get (&writes) == 0;
  post (&release);
  g_thread_join (closer);

  /* Asking a new camera when that one goes away as well: its answer is not used,
   * neither for the rest of the command nor for the camera after it. */
  gboolean dropped = TRUE;
  if (stop) {
    /* Stop during the first read after rejoin, then during the first write
     * with known ranges. Only the request already in flight may finish. */
    dropped = plays () && rejoin ((gpointer) &next) != NULL;
    fail_requests (0, 0, 0);
    gboolean asked = close_during (UVC_GET_MIN, zoom_by_action, stop_element, NULL);
    g_print ("stop at probe: told=%d reads=%d writes=%d\n", asked, reads, writes);
    dropped = asked && reads == 1 && writes == 0 && dropped;
    ok = plays () && ok;
    fail_requests (0, 0, 0);
    g_atomic_pointer_set (&expected_error, "No such device");
    memset (warned, 0, sizeof (warned));
    g_atomic_int_set (&misnamed, 0);
    gboolean told = close_during (UVC_SET_CUR, zoom_by_action, stop_element, NULL);
    g_print ("stop at write: told=%d writes=%d warnings=%d/%d/%d\n",
        told, writes, warned[PAN], warned[TILT], warned[ZOOM]);
    dropped = told && writes == 1 && warned[TILT] == 1 && warned[ZOOM] == 1
        && misnamed == 0 && dropped;

    /* A socket command blocks join before Stop even reaches control_mutex.
     * Observe Stop's eventfd without draining it. */
    ok = plays () && rejoin ((gpointer) &next) != NULL && ok;
    struct pollfd wake = { .fd = ((GstLibuvcH264Src *) camera)->control_wake,
      .events = POLLIN };
    fail_requests (0, 0, 0);
    g_atomic_int_set (&hold, UVC_GET_MIN);
    GThread *query = g_thread_new ("query", query_by_socket, NULL);
    gboolean started = wait_for (&held);
    GThread *stopper = g_thread_new ("stop", stop_element, NULL);
    gboolean signalled = poll (&wake, 1, 10000) == 1 && wake.revents == POLLIN;
    post (&release);
    gboolean refused_query = g_thread_join (query) != NULL;
    g_thread_join (stopper);
    g_print ("stop at socket: told=%d reads=%d\n", refused_query, reads);
    dropped = started && signalled && refused_query && reads == 1 && dropped;
  } else {
    fail_requests (0, 0, 0);
    dropped = close_during (UVC_GET_CUR, set_pan, rejoin, &after)
        && g_atomic_int_get (&writes) == 0;
    g_object_set (camera, "tilt", 500, NULL);
    dropped = dropped && camera_at (want);

    /* The same for zoom, with pan and tilt known. Not sent is not done: the caller
     * hears so, and one warning names the axis and the missing camera. */
    g_atomic_pointer_set (&expected_error, "No such device");
    for (gint action = FALSE; action <= TRUE; action++) {
      g_object_set (camera, "pan", 500, NULL);
      fail_requests (0, 0, 0);
      memset (warned, 0, sizeof (warned));
      g_atomic_int_set (&misnamed, 0);
      gboolean told = close_during (UVC_GET_CUR,
          action ? zoom_by_action : zoom_by_socket, rejoin, &after);
      gint sent = g_atomic_int_get (&writes) - 2 * action;
      g_print ("unsent zoom action=%d: told=%d sent=%d warned=%d\n", action, told,
          sent, warned[ZOOM]);
      dropped = dropped && told && sent == 0 && warned[ZOOM] == 1
          && warned[PAN] + warned[TILT] == 0 && camera_at (after.at)
          && g_atomic_int_get (&misnamed) == 0;
    }
  }
  ok = plays () && g_atomic_int_get (&met) == 0 && ok;
  g_print ("race: ok=%d waited=%d reached=%d refused=%d dropped=%d met=%d\n",
      ok, waited, reached, refused, dropped, g_atomic_int_get (&met));
  stop_element (NULL);
  fail_unless (ok && waited && reached && refused && dropped,
      "a command and a closing camera met");
}

GST_END_TEST;

/* The sink shuts down, or the pad's events fall due again, while a camera reopens.
 * Both are flags that only change under their pad's lock, so this is for TSan. */
GST_START_TEST (test_ptz_shutdown)
{
  /* Use the mutex wraps here: the socket executable has none, and TSan
   * suppresses part of start/stop. Check each side independently. */
  GstLibuvcH264Src *self = (GstLibuvcH264Src *) camera;
  watch_object = GST_OBJECT_GET_LOCK (camera);
  object_locks = 0;
  g_object_set (camera, "control-socket-path", "", NULL);
  gboolean locked = object_locks > 0;
  object_locks = 0;
  gchar *path = NULL;
  g_object_get (camera, "control-socket-path", &path, NULL);
  g_free (path);
  locked = object_locks > 0 && locked;
  object_locks = 0;
  gboolean bound = gst_libuvc_h264_src_control_socket_bind (self, NULL);
  locked = bound && object_locks > 0 && locked;
  object_locks = 0;
  gst_libuvc_h264_src_control_socket_unbind (self);
  locked = object_locks > 0 && locked;
  watch_object = NULL;
  fail_unless (locked, "socket path access missed the object lock");
  gboolean ok = plays ();
  GstPad *pad = gst_element_get_static_pad (camera, "src");
  GstPad *pads[] = { pad, gst_pad_get_peer (pad) };
  const guint flags[] = { GST_PAD_FLAG_PENDING_EVENTS, GST_PAD_FLAG_FLUSHING };
  /* Shows TSan that the first start is over. A race with that one is suppressed, and
   * TSan then no longer watches the flags. */
  GST_OBJECT_LOCK (camera);
  GST_OBJECT_UNLOCK (camera);
  for (guint i = 0; i < G_N_ELEMENTS (pads); i++) {
    g_atomic_int_set (&hold, CLOSE);
    GThread *reopen = g_thread_new ("reopen", rejoin, NULL);
    ok = wait_for (&held) && ok;
    GST_OBJECT_LOCK (pads[i]);
    GST_OBJECT_FLAG_SET (pads[i], flags[i]);
    GST_OBJECT_UNLOCK (pads[i]);
    post (&release);
    ok = g_thread_join (reopen) != NULL && ok;
    gst_object_unref (pads[i]);
  }
  stop_element (NULL);
  fail_unless (ok, "a camera must reopen while its neighbor shuts down");
}

GST_END_TEST;

/* One failed write per axis while pictures flow, then the same command again. */
GST_START_TEST (test_ptz_write)
{
  static const gint base[] = { 1000, 2000, 50 }, target[] = { 1100, 2200, 60 };
  const gchar *via = g_getenv ("PTZ_CASE");
  gboolean native = g_str_equal (via, "native");
  gboolean action = g_str_equal (via, "action"), ok = plays ();
  for (gint axis = PAN; axis < AXES; axis++) {
    /* The axes this command writes, in order. */
    gboolean alone = native || (!action && axis == ZOOM);
    gint first = alone ? axis : PAN, last = alone ? axis : action ? ZOOM : TILT;
    ok = set_ptz (base[PAN], base[TILT], base[ZOOM]) && ok;
    memset (warned, 0, sizeof (warned));
    g_atomic_int_set (&misnamed, 0);
    for (gint failing = TRUE; failing >= FALSE; failing--) {
      gint want[AXES];
      for (gint a = PAN; a < AXES; a++)
        want[a] = a >= first && a <= last && !(failing && a == axis)
            ? target[a] : base[a];
      fail_requests (UVC_SET_CUR, axis - first, failing);
      gboolean told = TRUE;
      if (native)
        g_object_set (camera, axis_name[axis], target[axis], NULL);
      else if (action)
        told = set_ptz (target[PAN], target[TILT], target[ZOOM]) == !failing;
      else if (axis == ZOOM)
        told = answers ("ZOOM 60",
            failing ? "ERROR: zoom transfer failed" : "OK zoom=60");
      else
        told = answers ("PAN_TILT 1100 2200", failing ?
            "ERROR: pan/tilt transfer failed" : "OK pan=1100 tilt=2200");
      gboolean reached = g_atomic_int_get (&failed) == failing
          && g_atomic_int_get (&writes) == last - first + 1;
      gboolean right = camera_at (want) && reads_back (want);
      gboolean video = plays () && mock_uvc_open_count () == 1;
      g_print ("%s %s failing=%d: reached=%d told=%d right=%d video=%d\n", via,
          axis_name[axis], failing, reached, told, right, video);
      ok = ok && reached && told && right && video;
    }
    for (gint a = PAN; a < AXES; a++)
      ok = ok && warned[a] == (a == axis);
    ok = ok && g_atomic_int_get (&misnamed) == 0;
  }
  stop_element (NULL);
  fail_unless (ok, "a failed movement must stay a control problem");
}

GST_END_TEST;

/* The positive control: a capture that fails is still fatal, also right after a
 * movement failed. */
GST_START_TEST (test_ptz_capture_failure)
{
  gst_element_set_state (bin, GST_STATE_PAUSED);
  fail_requests (UVC_SET_CUR, 0, 1);
  gboolean refused = !set_ptz (1, 2, 3);
  mock_uvc_set_start_streaming_result (UVC_ERROR_NO_DEVICE);
  gst_element_set_state (bin, GST_STATE_PLAYING);
  GstBus *bus = gst_element_get_bus (bin);
  GstMessage *message =
      gst_bus_timed_pop_filtered (bus, 10 * GST_SECOND, GST_MESSAGE_ERROR);
  gst_object_unref (bus);
  stop_element (NULL);
  fail_unless (message != NULL, "a capture failure must reach the bus");
  GError *error = NULL;
  gst_message_parse_error (message, &error, NULL);
  gst_message_unref (message);
  gboolean named = g_error_matches (error, GST_RESOURCE_ERROR,
      GST_RESOURCE_ERROR_NOT_FOUND);
  g_print ("capture: refused=%d %s\n", refused, error->message);
  g_error_free (error);
  fail_unless (refused && named, "the first error must be the capture's");
}

GST_END_TEST;

static Suite *
ptz_suite (void)
{
  Suite *s = suite_create ("libuvch264src-ptz");
  TCase *tc = tcase_create ("ptz");

  tcase_set_timeout (tc, 60);
  tcase_add_checked_fixture (tc, setup, NULL);
  suite_add_tcase (s, tc);

  tcase_add_test (tc, test_ptz_properties);
  tcase_add_test (tc, test_ptz_capability_gate);

  TCase *faults = tcase_create ("faults");
  tcase_set_timeout (faults, 60);
  tcase_add_checked_fixture (faults, setup_faults, teardown_faults);
  suite_add_tcase (s, faults);
  tcase_add_test (faults, test_ptz_rejoin);
  tcase_add_test (faults, test_ptz_reset);
  tcase_add_test (faults, test_ptz_unknown_position);
  tcase_add_test (faults, test_ptz_empty_position);
  tcase_add_test (faults, test_ptz_empty_zoom);
  tcase_add_test (faults, test_ptz_short_answer);
  tcase_add_test (faults, test_ptz_no_terminal);
  tcase_add_test (faults, test_ptz_silent);
  tcase_add_test (faults, test_ptz_late_answer);
  tcase_add_test (faults, test_ptz_race);
  tcase_add_test (faults, test_ptz_shutdown);
  tcase_add_test (faults, test_ptz_write);
  tcase_add_test (faults, test_ptz_capture_failure);

  return s;
}

GST_CHECK_MAIN (ptz);
