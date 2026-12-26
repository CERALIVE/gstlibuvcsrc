/* How long recovery may wait, and what earns a camera another round of tries.
 * Time is a counter here: only waits and slowed camera calls move it. */
#include <string.h>
#include <gst/check/gstcheck.h>
#include <libusb-1.0/libusb.h>

#undef GST_CAT_DEFAULT
#include "frame_pipeline.h"
#include "gstlibuvch264src_internal.h"
#include "mock_libuvc.h"

#define MS G_TIME_SPAN_MILLISECOND
#define SEC G_TIME_SPAN_SECOND
#define BYTES(s) s, sizeof(s) - 1
#define SEI "\0\0\1\6S"
#define LADDER "1000 2000 4000 8000 16000 "

typedef enum { LIST, OPEN, FORMAT, HINTED, START, NAME, EXACT, ANSWER, CALLS } Call;
/* The nth such call since the reset takes 500 ms, then gives this answer. */
typedef struct { Call call; gint nth; uvc_error_t error; } Slow;
/* A unit the camera sends count times; a negative count never ends. */
typedef struct { const gchar *bytes; gsize len; gint64 due, every; gint count; gboolean queued; } Feed;

static GstLibuvcH264Src *self;
static GstBaseSrc *src;
static GstBaseSrcClass *klass;
static GstBus *bus;

static gint64 now, deadline, stopped;
static gint64 each_call, lag;   /* what any call costs, and a late wakeup */
static gint64 each_look;        /* what looking at the clock costs */
static gint flush_on, looks;    /* interrupt behind a search with this answer, after */
                                /* that many others */
static gint waits, stop_at;     /* stop_at interrupts that wait */
static gint nonpictures;        /* units the recovery search actually rejected */
static gboolean resume, armed;  /* the interruption is already over; slow applies */
static gint calls[CALLS], late, resets, starts;
static gint reset_answer;       /* what libusb says about the port reset */
static gint then_listed;        /* how many cameras a wait leaves listed, 0 for no change */
static Slow slow;
static gint silent;             /* so many reopened cameras answer nothing */
static Feed feed[4];
static void (*camera)(void);    /* plans the feed of every reopened session */
static gint kind;               /* what the camera function should do */
static gboolean hevc;
static GString *delays, *out;   /* waits between tries, last byte of each buffer */

gint64 __wrap_g_get_monotonic_time(void) {
  gint64 seen = now;
  now += armed ? each_look : 0;
  return seen;
}

static gboolean interrupted(void) {
  fail_unless(++waits < 5000, "recovery never ends");
  if (waits != stop_at)
    return FALSE;
  stopped = now;
  klass->unlock(src);
  if (resume)
    klass->unlock_stop(src);
  return TRUE;
}

gboolean __wrap_g_cond_wait_until(GCond *cond, GMutex *mutex, gint64 until) {
  (void) cond;
  if (until <= now)
    return FALSE;
  late += deadline != 0 && until > deadline;
  g_string_append_printf(delays, "%" G_GINT64_FORMAT " ", (until - now) / MS);
  g_mutex_unlock(mutex);
  gboolean woken = interrupted();
  g_mutex_lock(mutex);
  if (then_listed)
    mock_uvc_set_device_count(then_listed);
  if (!woken)
    now = until;
  return woken;
}

gpointer __wrap_g_async_queue_timeout_pop(GAsyncQueue *queue, guint64 timeout) {
  gint64 until = now + (gint64) timeout;
  gpointer item;
  interrupted();
  while ((item = g_async_queue_try_pop(queue)) == NULL) {
    Feed *next = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(feed); i++)
      if (feed[i].count != 0 && feed[i].due <= until && (!next || feed[i].due < next->due))
        next = &feed[i];
    if (next == NULL) {
      now = until;
      return NULL;
    }
    now = MAX(now, next->due) + (armed ? lag : 0);
    uvc_frame_t frame = {.data = (void *) next->bytes, .data_bytes = next->len};
    next->due += next->every;
    next->count--;
    if (next->queued) {
      GstBuffer *buf = gst_buffer_new_allocate(NULL, next->len, NULL);
      fail_unless(gst_buffer_fill(buf, 0, next->bytes, next->len) == next->len);
      g_async_queue_push(queue, buf);
    } else {
      frame_callback(&frame, self);
    }
  }
  return item;
}

gboolean __real_buffer_has_picture(enum uvc_frame_format format, GstBuffer *buffer);
gboolean __wrap_buffer_has_picture(enum uvc_frame_format format, GstBuffer *buffer) {
  gboolean found = __real_buffer_has_picture(format, buffer);
  if (!found)
    nonpictures++;
  if (found == flush_on && looks-- == 0) {
    flush_on = -1;
    klass->unlock(src);
    if (resume)
      klass->unlock_stop(src);
  }
  return found;
}

static void gives(guint slot, const gchar *bytes, gsize len, gint64 after, gint64 every,
                  gint count) {
  feed[slot] = (Feed) {bytes, len, now + after, every, count, FALSE};
}

/* Exercise queue ordering and flushes independently of the first-IDR gate,
 * which now withholds both the empty IDR and any SEI behind it. */
static void queued_header(guint slot, const gchar *bytes, gsize len, gint64 after, gint64 every) {
  gives(slot, bytes, len, after, every, every ? -1 : 1);
  feed[slot].queued = TRUE;
}

static void shows(gint count) {
  if (hevc)
    gives(0, BYTES("\0\0\1\x28\1P"), 10 * MS, 33 * MS, count);
  else
    gives(0, BYTES("\0\0\1\x65P"), 10 * MS, 33 * MS, count);
}

static uvc_error_t call(Call which) {
  calls[which]++;
  late += deadline != 0 && now >= deadline;
  gboolean hit = armed && which == slow.call && calls[which] == slow.nth;
  now += each_call + (hit ? 500 * MS : 0);
  if (which == START) {
    memset(feed, 0, sizeof feed);
    if (++starts == 1)
      shows(1);
    else
      camera();
  }
  return hit ? slow.error : UVC_SUCCESS;
}

#define CAMERA_CALL(which, name, params, args) \
  uvc_error_t __real_##name params; \
  uvc_error_t __wrap_##name params { \
    uvc_error_t error = call(which); \
    return error != UVC_SUCCESS ? error : __real_##name args; \
  }
CAMERA_CALL(LIST, uvc_find_devices, (uvc_context_t *c, uvc_device_t ***list, int v, int p,
    const char *s), (c, list, v, p, s))
CAMERA_CALL(LIST, uvc_get_device_list, (uvc_context_t *c, uvc_device_t ***list), (c, list))
CAMERA_CALL(OPEN, uvc_open, (uvc_device_t *d, uvc_device_handle_t **h), (d, h))
uvc_error_t __real_uvc_check_response(uvc_device_handle_t *, unsigned int);
uvc_error_t __wrap_uvc_check_response(uvc_device_handle_t *h, unsigned int limit) {
  uvc_error_t error = call(ANSWER);
  if (armed && silent > 0) {
    silent--;
    now += limit * MS;
    return UVC_ERROR_TIMEOUT;
  }
  return error != UVC_SUCCESS ? error : __real_uvc_check_response(h, limit);
}
CAMERA_CALL(FORMAT, uvc_get_stream_ctrl_format_size, (uvc_device_handle_t *h,
    uvc_stream_ctrl_t *c, enum uvc_frame_format f, int x, int y, int r), (h, c, f, x, y, r))
CAMERA_CALL(EXACT, uvc_get_stream_ctrl_format_size_interval, (uvc_device_handle_t *h,
    uvc_stream_ctrl_t *c, enum uvc_frame_format f, int x, int y, uint32_t r), (h, c, f, x, y, r))
CAMERA_CALL(HINTED, uvc_probe_stream_ctrl, (uvc_device_handle_t *h, uvc_stream_ctrl_t *c), (h, c))
CAMERA_CALL(START, uvc_start_streaming, (uvc_device_handle_t *h, uvc_stream_ctrl_t *c,
    uvc_frame_callback_t *cb, void *user, uint8_t flags), (h, c, cb, user, flags))
CAMERA_CALL(NAME, uvc_get_device_descriptor, (uvc_device_t *d, uvc_device_descriptor_t **desc),
    (d, desc))

static void arm(void) {
  memset(calls, 0, sizeof calls);
  armed = TRUE;
}

static gint reset_port(GstLibuvcH264Src *s) {
  guint budget;
  g_object_get(s, "reset-settle-max-ms", &budget, NULL);
  deadline = now + budget * MS;
  resets++;
  arm();
  return reset_answer;
}

/* Only the first reopen delivers anything: as many pictures as kind says. */
static void then_silent(void) {
  shows(starts == 2 ? kind : 0);
}

static void setup(void) {
  g_unsetenv("HOME"); /* no header cache on disk */
  mock_uvc_reset();
  mock_uvc_set_frame_mode(MOCK_UVC_FRAME_SILENT);
  now = 1000 * SEC;
  deadline = stopped = each_call = lag = each_look = 0;
  flush_on = -1;
  nonpictures = 0;
  waits = stop_at = late = resets = starts = kind = looks = then_listed = silent = 0;
  resume = armed = FALSE;
  reset_answer = LIBUSB_SUCCESS;
  slow = (Slow) {0};
  delays = g_string_new(NULL);
  out = g_string_new(NULL);
  self = g_object_new(GST_TYPE_LIBUVC_H264_SRC, NULL);
  src = GST_BASE_SRC(self);
  klass = GST_BASE_SRC_GET_CLASS(src);
  GST_PAD_MODE(GST_BASE_SRC_PAD(src)) = GST_PAD_MODE_PUSH;
  GST_PAD_UNSET_FLUSHING(GST_BASE_SRC_PAD(src));
  GstClock *clock = gst_system_clock_obtain();
  gst_element_set_clock(GST_ELEMENT(self), clock);
  gst_object_unref(clock);
  bus = gst_bus_new();
  gst_element_set_bus(GST_ELEMENT(self), bus);
  gst_libuvc_h264_src_set_reset_device_hook(reset_port);
}

static void teardown(void) {
  klass->stop(src);
  gst_libuvc_h264_src_set_reset_device_hook(NULL);
  gst_element_set_bus(GST_ELEMENT(self), NULL);
  gst_element_set_clock(GST_ELEMENT(self), NULL);
  gst_object_unref(self);
  gst_object_unref(bus);
  g_string_free(delays, TRUE);
  g_string_free(out, TRUE);
  fail_unless_equals_int(mock_uvc_close_count(), mock_uvc_open_count());
  fail_unless_equals_int(mock_uvc_device_lists_outstanding(), 0);
}

static GstFlowReturn capture(gint count) {
  for (; count > 0; count--) {
    GstBuffer *buf = NULL;
    gchar last;
    GstFlowReturn flow = GST_PUSH_SRC_GET_CLASS(src)->create(GST_PUSH_SRC(src), &buf);
    if (flow != GST_FLOW_OK)
      return flow;
    gst_buffer_extract(buf, gst_buffer_get_size(buf) - 1, &last, 1);
    g_string_append_c(out, last);
    gst_buffer_unref(buf);
  }
  return GST_FLOW_OK;
}

static void play(gboolean is_hevc, gboolean reconnect, void (*next)(void)) {
  hevc = is_hevc;
  camera = next;
  mock_uvc_set_frame_format(hevc ? UVC_FRAME_FORMAT_H265 : UVC_FRAME_FORMAT_H264);
  g_object_set(self, "reconnect", reconnect, NULL);
  fail_unless(klass->start(src) && klass->negotiate(src));
  fail_unless_equals_int(capture(1), GST_FLOW_OK);
}

static void fails(gint count, GstResourceError code) {
  GError *error = NULL;
  fail_unless_equals_int(capture(count), GST_FLOW_ERROR);
  GstMessage *msg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
  gst_message_parse_error(msg, &error, NULL);
  fail_unless(g_error_matches(error, GST_RESOURCE_ERROR, code));
  g_error_free(error);
  gst_message_unref(msg);
  fail_unless(gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR) == NULL);
}

static void gives_up(void) {
  fails(G_MAXINT, GST_RESOURCE_ERROR_READ);
  fail_unless_equals_int(late, 0);
  /* Playing on without a new start must not use the camera that was given up. One
   * that is still open, its only reset used, is silent once more. */
  gint before = starts;
  fails(1, mock_uvc_open_count() > mock_uvc_close_count() ? GST_RESOURCE_ERROR_READ
      : GST_RESOURCE_ERROR_NOT_FOUND);
  fail_unless_equals_int(starts, before);
}

static void fifth_reopen_works(void) {
  shows(starts == 6);
}

GST_START_TEST(test_recovery_budget_ladder) {
  play(__i__, TRUE, fifth_reopen_works);
  gint64 began = now;
  fail_unless_equals_int(capture(1), GST_FLOW_OK);
  fail_unless_equals_string(delays->str, LADDER);
  /* The first silence, the waits, and a full window for each silent reopen. */
  fail_unless_equals_int64(now - began, (5 + 31 + 4 * 5) * SEC + 10 * MS);
  fail_unless_equals_int(mock_uvc_open_count(), 6);

  g_string_truncate(delays, 0);
  gives_up();
  fail_unless_equals_string(delays->str, LADDER);
  fail_unless_equals_int(mock_uvc_open_count(), 11);
  fail_unless_equals_string(out->str, "PP");
  fail_unless_equals_int(resets, 0);

  /* A new start gets all five again, even if its camera never shows a thing. */
  g_string_truncate(delays, 0);
  fail_unless(klass->stop(src) && klass->start(src) && klass->negotiate(src));
  gives_up();
  fail_unless_equals_string(delays->str, LADDER);
}
GST_END_TEST;

static const struct { gboolean hevc; const gchar *bytes; gsize len; gboolean queued; } junk[] = {
  {FALSE, BYTES("\0\0\1\x67\x42\0\0\1\x68\x42")}, /* parameter sets */
  {FALSE, BYTES("\0\0\1\x41X")},                  /* a picture before any key picture */
  {FALSE, BYTES("noise")},
  {FALSE, BYTES("")},
  {FALSE, BYTES("\0\0\1\x65"), TRUE},              /* a key picture without its slice data */
  {FALSE, BYTES("\0\0\1\x65\0\0\0"), TRUE},        /* the same, padded */
  {TRUE, BYTES("\0\0\1\x40\1\xa1\0\0\1\x42\1\xa2\0\0\1\x44\1\xa3")},
  {TRUE, BYTES("\0\0\1\2\1X")},
  {TRUE, BYTES("\0\0\1\x28\1")},
};

static void only_junk(void) {
  if (junk[kind].queued) {
    queued_header(0, junk[kind].bytes, junk[kind].len, 10 * MS, 0);
    queued_header(1, BYTES(SEI), 20 * MS, 20 * MS);
    return;
  }
  gives(0, junk[kind].bytes, junk[kind].len, 10 * MS, 0, 1);
  if (!hevc)
    gives(1, BYTES(SEI), 20 * MS, 20 * MS, -1);
}

GST_START_TEST(test_recovery_budget_junk) {
  gboolean reconnect = __i__ % 2;
  kind = __i__ / 2;
  play(junk[kind].hevc, reconnect, only_junk);
  gives_up();
  if (junk[kind].queued)
    fail_unless(nonpictures >= 2);
  fail_unless_equals_string(delays->str, reconnect ? LADDER : "");
  fail_unless_equals_int(mock_uvc_open_count(), reconnect ? 6 : 9);
  fail_unless_equals_int(resets, !reconnect);
  fail_unless_equals_string(out->str, "P");
}
GST_END_TEST;

static void missing_key_picture(void) {
  gives(0, BYTES("\0\0\1\x65"), 10 * MS, 0, 1);
  gives(1, BYTES("\0\0\1\x41Q"), 20 * MS, 0, 1);
}

GST_START_TEST(test_recovery_budget_empty_idr) {
  play(FALSE, TRUE, missing_key_picture);
  gives_up();
  fail_unless_equals_string(delays->str, LADDER);
  fail_unless_equals_int(starts, 6);
  fail_unless_equals_string(out->str, "P");
}
GST_END_TEST;

static void picture_then_sei(void) {
  if (starts == 2) {
    shows(1);
    gives(1, BYTES(SEI), 20 * MS, 33 * MS, 29);
  }
}

GST_START_TEST(test_recovery_budget_sei) {
  play(FALSE, FALSE, picture_then_sei);
  gives_up();
  fail_unless_equals_string(out->str, "PP" "SSSSSSSSSS" "SSSSSSSSSS" "SSSSSSSSS");
  fail_unless_equals_int(resets, 1);
}
GST_END_TEST;

static gchar refused_header[2048];

static void picture_behind_junk(void) {
  if (starts != 2)
    return;
  /* Too long for the header cache, with a whole picture behind it. */
  memset(refused_header, 'x', sizeof refused_header);
  memcpy(refused_header, "\0\0\1\x67", 4);
  memcpy(refused_header + sizeof refused_header - 5, "\0\0\1\x65P", 5);
  queued_header(0, BYTES("\0\0\1\x65"), 10 * MS, 0);
  queued_header(1, BYTES(SEI), 20 * MS, 0);
  gives(2, refused_header, sizeof refused_header, 30 * MS, 0, 1);
  gives(3, BYTES("\0\0\1\x41Q"), 63 * MS, 0, 1);
}

GST_START_TEST(test_recovery_budget_order) {
  play(FALSE, __i__, picture_behind_junk);
  fail_unless_equals_int(capture(4), GST_FLOW_OK);
  fail_unless_equals_string(out->str, "PeSPQ");
  fail_unless_equals_string(delays->str, __i__ ? "1000 " : "");
  fail_unless_equals_int(mock_uvc_open_count(), 2);
  g_string_truncate(delays, 0);
  gives_up();
  fail_unless_equals_string(delays->str, __i__ ? LADDER : "");
  fail_unless_equals_string(out->str, "PeSPQ");
  fail_unless_equals_int(resets, !__i__);
}
GST_END_TEST;

#define POLLS "25 50 100 200 25 "
static const struct {
  Slow slow;
  gboolean gone, refuses, accepts_hint, wakes_late, check_quirk;
  const gchar *delays;
  gint want[CALLS];
} spent[] = {
  {.gone = TRUE, .delays = POLLS, .want = {5}},
  {.refuses = TRUE, .delays = POLLS, .want = {5, 5}},
  {{LIST, 1, 0}, .delays = "", .want = {1}},
  {{OPEN, 1, 0}, .delays = "", .want = {1, 1}},
  {{ANSWER, 1, 0}, .delays = "", .want = {1, 1, [ANSWER] = 1}},
  {{FORMAT, 1, 0}, .delays = "", .want = {1, 1, 1, [ANSWER] = 1}},
  {{FORMAT, 1, UVC_ERROR_INVALID_MODE}, .delays = "", .want = {1, 1, 1, [ANSWER] = 1}},
  {{HINTED, 1, 0}, .accepts_hint = TRUE, .delays = "", .want = {1, 1, 1, 1, [ANSWER] = 1}},
  {{HINTED, 1, 0}, .delays = "", .want = {1, 1, 1, 1, [ANSWER] = 1}},
  {{FORMAT, 2, UVC_ERROR_INVALID_MODE}, .delays = "", .want = {1, 1, 2, 1, [ANSWER] = 1}},
  {{START, 1, 0}, .delays = "", .want = {1, 1, 2, 1, 1, [ANSWER] = 1}},
  {.wakes_late = TRUE, .delays = "", .want = {1, 1, 2, 1, 1, [ANSWER] = 1}},
  {.delays = "", .want = {1, 1, 2, 1, 1, [ANSWER] = 1}},
  /* At 4K60 a replacement camera may have a pixel cap. A slow descriptor
   * read rules out start; a slow accepted hint rules out even that read. */
  {{NAME, 1, 0}, .check_quirk = TRUE, .delays = "", .want = {1, 1, 1, [NAME] = 1, [ANSWER] = 1}},
  {{HINTED, 1, 0}, .check_quirk = TRUE, .accepts_hint = TRUE, .delays = "",
      .want = {1, 1, 1, 1, [ANSWER] = 1}},
  {{EXACT, 1, 0}, .delays = "", .want = {1, 1, [EXACT] = 1, [ANSWER] = 1}},
  {{EXACT, 1, UVC_ERROR_INVALID_MODE}, .delays = "", .want = {1, 1, [EXACT] = 1, [ANSWER] = 1}},
};

GST_START_TEST(test_recovery_budget_deadline) {
  g_object_set(self, "reset-settle-max-ms", 400u, NULL);
  kind = spent[__i__].wakes_late;
  if (spent[__i__].slow.call == EXACT)
    mock_uvc_set_camera("1920x1080@399999-400000/10", 0, 0);
  if (spent[__i__].check_quirk) {
    mock_uvc_set_format_mode(MOCK_UVC_FORMAT_CUSTOM_GEOMETRY);
    mock_uvc_set_geometry(3840, 2160, 166666);
  }
  play(FALSE, FALSE, then_silent);
  if (spent[__i__].slow.call != NAME)
    g_object_set(self, "max-payload", 32768u, NULL);
  if (!spent[__i__].accepts_hint)
    mock_uvc_set_payload_mode(MOCK_UVC_PAYLOAD_REJECT);
  if (spent[__i__].gone)
    mock_uvc_set_device_count(0);
  if (spent[__i__].refuses)
    mock_uvc_set_open_fail_after(1);
  slow = spent[__i__].slow;
  lag = spent[__i__].wakes_late ? 490 * MS : 0;
  if (spent[__i__].check_quirk)
    g_print("4K60 deadline: slow %s\n", slow.call == NAME ? "quirk name" : "accepted hint");
  gives_up();
  fail_unless_equals_string(delays->str, spent[__i__].delays);
  for (gint i = 0; i < CALLS; i++)
    fail_unless(calls[i] == spent[__i__].want[i], "call %d: %d times", i, calls[i]);
  /* Nothing waits past the end, except for what was already running. */
  fail_unless_equals_int64(now - deadline, slow.nth || lag ? 100 * MS : 0);
  fail_unless_equals_string(out->str, "P");
  fail_unless_equals_int(resets, 1);
}
GST_END_TEST;

/* A reopened camera that answers nothing costs two seconds. It is closed without another
 * request and gets its next try, until it answers. */
GST_START_TEST(test_recovery_budget_silent) {
  kind = 1;
  silent = 2;
  play(FALSE, __i__, then_silent);
  if (__i__)
    arm();
  gint64 began = now;
  fail_unless_equals_int(capture(1), GST_FLOW_OK);
  fail_unless_equals_string(delays->str, __i__ ? "1000 2000 4000 " : "25 50 ");
  fail_unless_equals_int(calls[ANSWER], 3);
  fail_unless_equals_int(calls[FORMAT], 1);
  fail_unless_equals_int(mock_uvc_open_count(), 4);
  fail_unless_equals_int(mock_uvc_close_count(), 3);
  fail_unless_equals_int64(now - began, (5 + 2 * 2) * SEC + (__i__ ? 7000 : 75) * MS + 10 * MS);
  fail_unless_equals_int(late, 0);
  fail_unless_equals_string(out->str, "PP");
}
GST_END_TEST;

/* One reset until thirty pictures have come back. */
GST_START_TEST(test_recovery_budget_default) {
  kind = 29 + __i__;
  play(FALSE, FALSE, then_silent);
  gives_up();
  fail_unless_equals_int(out->len, 1 + kind);
  fail_unless_equals_int(resets, 1 + __i__);
  fail_unless_equals_int(mock_uvc_init_count(), 1 + resets);
  fail_unless_equals_string(delays->str, "");
}
GST_END_TEST;

/* No deadline is not a deadline that has passed. */
GST_START_TEST(test_recovery_budget_zero) {
  kind = 1;
  play(FALSE, TRUE, then_silent);
  g_object_set(self, "max-payload", 32768u, NULL);
  mock_uvc_set_payload_mode(MOCK_UVC_PAYLOAD_REJECT);
  slow = (Slow) {FORMAT, 2, UVC_ERROR_INVALID_MODE};
  each_call = 60 * SEC;
  arm();
  fail_unless_equals_int(capture(1), GST_FLOW_OK);
  fail_unless_equals_string(out->str, "PP");
  fail_unless_equals_string(delays->str, "1000 ");
  fail_unless(calls[LIST] == 1 && calls[OPEN] == 1 && calls[FORMAT] == 3
      && calls[HINTED] == 1 && calls[START] == 1);

  /* A budget of zero still resets the port once, then tries nothing. */
  klass->stop(src);
  starts = 0;
  g_object_set(self, "reset-settle-max-ms", 0u, NULL);
  play(FALSE, FALSE, then_silent);
  gives_up();
  fail_unless_equals_int(resets, 1);
  fail_unless_equals_int(calls[LIST], 0);
  /* A start that has to clean up first still looks for its camera once. */
  fail_unless(klass->start(src));
}
GST_END_TEST;

/* 0 to 9: each wait and each silent window of the ladder. Then the three waits
 * after a reset: for the camera, for it to open, and for its first picture. */
GST_START_TEST(test_recovery_budget_stop) {
  gboolean in_window = __i__ < 10 && __i__ % 2;
  play(FALSE, __i__ < 10, then_silent);
  if (__i__ == 10)
    mock_uvc_set_device_count(0);
  if (__i__ == 11)
    mock_uvc_set_open_fail_after(1);
  stop_at = waits + 6 + (__i__ < 10 ? __i__ : 0);
  fail_unless_equals_int(capture(1), GST_FLOW_FLUSHING);
  fail_unless_equals_int(waits, stop_at);
  fail_unless_equals_int64(now, stopped);
  fail_unless_equals_int(mock_uvc_open_count(),
      __i__ < 10 ? 1 + (__i__ + 1) / 2 : __i__ == 12 ? 2 : 1);
  fail_unless(gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR) == NULL);
  /* Stopping a silent window leaves its camera running, to carry on with.
   * Every other wait has closed it, and nothing may start without one. */
  gint before = starts;
  fail_unless_equals_int(self->uvc_devh != NULL, in_window);
  klass->unlock_stop(src);
  /* Healthy but slow: it has five seconds again, not what was left of the silence. */
  gives(0, BYTES("\0\0\1\x65P"), 3 * SEC, 0, 1);
  if (!in_window)
    fails(1, GST_RESOURCE_ERROR_NOT_FOUND);
  else
    fail_unless_equals_int(capture(1), GST_FLOW_OK);
  fail_unless_equals_int(starts, before);
  fail_unless_equals_int64(now - stopped, in_window ? 3 * SEC : 0);
}
GST_END_TEST;

/* A flush that starts and ends inside the wait for the first picture. */
GST_START_TEST(test_recovery_budget_flush) {
  if (__i__ == 2) {
    play(FALSE, FALSE, then_silent);
    resume = TRUE;
    stop_at = waits + 1;
    fail_unless_equals_int(capture(1), GST_FLOW_FLUSHING);
    fail_unless_equals_int(waits, stop_at);
    gives(0, BYTES("\0\0\1\x65Q"), MS, 0, 1);
    fail_unless_equals_int(capture(1), GST_FLOW_OK);
    fail_unless_equals_string(out->str, "PQ");
    return;
  }
  kind = 1;
  resume = TRUE;
  play(FALSE, __i__, then_silent);
  stop_at = waits + 6 + __i__;
  fail_unless_equals_int(capture(1), GST_FLOW_OK);
  fail_unless(waits > stop_at);
  fail_unless_equals_string(out->str, "PP");
  fail_unless_equals_int(mock_uvc_open_count(), 2);
  fail_unless_equals_int(resets, !__i__);
}
GST_END_TEST;

/* The same flush behind a look at a unit without a picture, while that unit is held.
 * It belongs to before the flush and may not turn up after it. */
GST_START_TEST(test_recovery_budget_held) {
  play(FALSE, __i__, picture_behind_junk);
  flush_on = FALSE;
  resume = TRUE;
  fail_unless_equals_int(capture(3), GST_FLOW_OK);
  fail_unless_equals_string(out->str, "PSPQ");
  fail_unless_equals_int(mock_uvc_open_count(), 2);
}
GST_END_TEST;

/* A picture that a flush takes away earns nothing, be it as soon as it was found or
 * just before it was handed on. The same camera and the same count go on. */
GST_START_TEST(test_recovery_budget_credit) {
  kind = 1;
  resume = TRUE;
  play(FALSE, TRUE, then_silent);
  gint64 began = now;
  if (__i__) {
    stop_at = waits + 8; /* the silence, the first wait, the search, then this */
    fail_unless_equals_int(capture(1), GST_FLOW_FLUSHING);
  } else {
    flush_on = TRUE;
  }
  gives_up();
  fail_unless_equals_string(delays->str, LADDER);
  fail_unless_equals_int64(now - began, (5 + 31 + 5 * 5) * SEC + (__i__ ? 10 * MS : 0));
  fail_unless_equals_int(mock_uvc_open_count(), 6);
  fail_unless_equals_string(out->str, "P");
}
GST_END_TEST;

/* The first picture a microsecond before the window ends, and at its end. */
GST_START_TEST(test_recovery_budget_late) {
  kind = 1;
  play(FALSE, TRUE, then_silent);
  arm();
  lag = 4990 * MS - !__i__;
  if (!__i__)
    fail_unless_equals_int(capture(1), GST_FLOW_OK);
  gives_up();
  fail_unless_equals_string(delays->str, __i__ ? LADDER : "1000 " LADDER);
  fail_unless_equals_string(out->str, __i__ ? "P" : "PP");
}
GST_END_TEST;

/* Reading a camera's name opens it. Once the time is up no other name is read, and
 * a match that took too long is not opened. */
GST_START_TEST(test_recovery_budget_lookup) {
  if (__i__ == 6) {
    mock_uvc_set_device_count(2);
    mock_uvc_set_device_descriptor(0, 1, 2, "first", 1, 7);
    mock_uvc_set_device_descriptor(1, 1, 2, "second", 1, 8);
    g_object_set(self, "index", "bus:1:8", NULL);
    kind = 1;
    play(FALSE, FALSE, then_silent);
    g_object_set(self, "index", "bus:1:7", NULL);
    fail_unless_equals_int(capture(1), GST_FLOW_OK);
    fail_unless_equals_int(resets, 1);
    fail_unless_equals_int(mock_uvc_opened_device_index(), 1);
    fail_unless_equals_string(self->opened_index, "bus:1:8");
    return;
  }
  gint names = __i__ / 2;
  mock_uvc_set_device_count(2);
  mock_uvc_set_device_descriptor(0, 0x1234, 1, "first", 1, 1);
  mock_uvc_set_device_descriptor(1, 0x1234, 0x5678, "second", 1, 2);
  g_object_set(self, "index", __i__ % 2 ? "serial:second" : "1234:5678",
      "reset-settle-max-ms", 400u, NULL);
  play(FALSE, FALSE, then_silent);
  slow = (Slow) {names ? NAME : LIST, MAX(names, 1), 0};
  gives_up();
  fail_unless_equals_int(calls[LIST], 1);
  fail_unless_equals_int(calls[NAME], names);
  fail_unless_equals_int(calls[OPEN], 0);
}
GST_END_TEST;

/* libusb answers a reset of an unplugged camera as it does one that re-enumerated the
 * camera. An exact address that left the list, at once or while it would not open, ends
 * the recovery there and opens no other camera. One that is still listed, a list that
 * could not be read, or a selector that a new address can match is no proof of an unplug:
 * that camera keeps its budget. */
static const struct {
  const gchar *index;
  Slow slow;
  gint listed, then; /* cameras after the loss and after a wait; the lost one is the second */
  gint64 took;
  gint opens;
  gboolean back;
} lost[] = {
  {"bus:1:8", {0}, 1, 1, 0, 0, FALSE},
  {"bus:1:8", {0}, 0, 0, 0, 0, FALSE}, /* the only camera was unplugged: empty list */
  {"bus:1:8", {OPEN, 1, UVC_ERROR_NO_DEVICE}, 2, 1, 525 * MS, 1, FALSE},
  {"bus:1:8", {OPEN, 1, UVC_ERROR_NO_DEVICE}, 2, 2, 535 * MS, 2, TRUE},
  {"bus:1:8", {LIST, 1, UVC_ERROR_IO}, 2, 2, 535 * MS, 1, TRUE},
  {"serial:camera", {0}, 1, 2, 35 * MS, 1, TRUE},
};

GST_START_TEST(test_recovery_budget_unplug) {
  mock_uvc_set_device_count(2);
  mock_uvc_set_device_descriptor(0, 1, 2, "other", 1, 7);
  mock_uvc_set_device_descriptor(1, 1, 2, "camera", 1, 8);
  g_object_set(self, "index", lost[__i__].index, NULL);
  kind = 1;
  play(FALSE, FALSE, then_silent);
  reset_answer = LIBUSB_ERROR_NOT_FOUND;
  slow = lost[__i__].slow;
  mock_uvc_set_device_count(lost[__i__].listed);
  then_listed = lost[__i__].then;
  gint64 began = now;
  frame_callback(NULL, self);
  if (lost[__i__].back) {
    fail_unless_equals_int(capture(1), GST_FLOW_OK);
  } else {
    gives_up();
  }
  fail_unless_equals_int64(now - began, lost[__i__].took);
  fail_unless_equals_int(calls[OPEN], lost[__i__].opens);
  fail_unless_equals_int(mock_uvc_opened_device_index(), 1);
  fail_unless_equals_string(out->str, lost[__i__].back ? "PP" : "P");
  fail_unless_equals_int(resets, 1);
}
GST_END_TEST;

/* Time passes between looking at the clock and waiting. No wait, for the camera or
 * for it to open, may be planned past the end because of that. */
GST_START_TEST(test_recovery_budget_wait) {
  g_object_set(self, "reset-settle-max-ms", 400u, NULL);
  play(FALSE, FALSE, then_silent);
  if (__i__)
    mock_uvc_set_open_fail_after(1);
  else
    mock_uvc_set_device_count(0);
  each_look = MS;
  gives_up();
  fail_unless(calls[__i__ ? OPEN : LIST] > 1);
}
GST_END_TEST;

static void queued_noise(void) {
  queued_header(0, BYTES("\0\0\1\x65"), 100 * MS, 500 * MS);
  queued_header(1, BYTES(SEI), 200 * MS, 500 * MS);
}

GST_START_TEST(test_recovery_budget_reset_noise) {
  g_object_set(self, "reset-settle-max-ms", 2000u, NULL);
  play(FALSE, FALSE, queued_noise);
  gives_up();
  fail_unless_equals_int(resets, 1);
  fail_unless_equals_int(starts, 3); /* initial start and two one-second windows */
  fail_unless_equals_int(nonpictures, 8);
  fail_unless_equals_int64(now, deadline);
  fail_unless_equals_string(out->str, "P");
}
GST_END_TEST;

/* Played again after a pause in its first window, a reopened camera owes a picture
 * within five seconds. Other units do not put that off, and one at the end is late. */
GST_START_TEST(test_recovery_budget_resumed) {
  play(FALSE, TRUE, then_silent);
  gint64 began = now;
  stop_at = waits + 7;
  fail_unless_equals_int(capture(1), GST_FLOW_FLUSHING);
  klass->unlock_stop(src);
  if (__i__) {
    gives(0, BYTES("\0\0\1\x65P"), 5 * SEC, 0, 1);
  } else {
    queued_noise();
  }
  gives_up();
  if (!__i__)
    fail_unless_equals_int(nonpictures, 20);
  fail_unless_equals_string(delays->str, LADDER);
  fail_unless_equals_int64(now - began, (5 + 31 + 5 * 5) * SEC);
  fail_unless_equals_string(out->str, "P");
}
GST_END_TEST;

/* A pause during either look at the first picture takes it away: when it is found and
 * when it is handed on. Whatever follows without a picture earns nothing either. */
GST_START_TEST(test_recovery_budget_delivery) {
  kind = 1;
  play(FALSE, TRUE, then_silent);
  flush_on = TRUE;
  looks = __i__;
  fail_unless_equals_int(capture(1), GST_FLOW_FLUSHING);
  klass->unlock_stop(src);
  gives(1, BYTES(SEI), 100 * MS, 500 * MS, -1);
  gives_up();
  fail_unless_equals_string(delays->str, LADDER);
  fail_unless_equals_string(out->str, "P");
}
GST_END_TEST;

static void at_the_last_moment(void) {
  if (kind)
    queued_header(0, BYTES("\0\0\1\x65"), 998 * MS, 0);
  gives(1, BYTES("\0\0\1\x65P"), 999 * MS, 0, 1);
}

/* After a reset, the second each reopen gets only ends the waiting. A picture that was
 * there by then counts while the budget lasts, even if the thread got to it late. */
GST_START_TEST(test_recovery_budget_edge) {
  kind = __i__;
  play(FALSE, FALSE, at_the_last_moment);
  lag = 2 * MS;
  fail_unless_equals_int(capture(1 + __i__), GST_FLOW_OK);
  fail_unless_equals_string(out->str, __i__ ? "PeP" : "PP");
  fail_unless_equals_int(mock_uvc_open_count(), 2);
}
GST_END_TEST;

/* With no time to poll, a start that has to clean up first looks for a camera once. */
GST_START_TEST(test_recovery_budget_forced) {
  g_object_set(self, "reset-settle-max-ms", 0u, NULL);
  play(FALSE, FALSE, then_silent);
  mock_uvc_set_device_count(0);
  arm();
  fail_unless(!klass->start(src));
  fail_unless_equals_int(calls[LIST], 1);
}
GST_END_TEST;

/* Writing a line in the last 10 ms takes all that is left. */
static void slow_log(GstDebugCategory *category G_GNUC_UNUSED, GstDebugLevel level G_GNUC_UNUSED,
    const gchar *file G_GNUC_UNUSED, const gchar *function G_GNUC_UNUSED, gint line G_GNUC_UNUSED,
    GObject *object G_GNUC_UNUSED, GstDebugMessage *message G_GNUC_UNUSED,
    gpointer data G_GNUC_UNUSED) {
  if (deadline - now == 10 * MS)
    now = deadline;
}

/* A camera call that a log line announces does not start if the line took too long: the
 * probe of a clamped payload, and the second try after INVALID_MODE. */
GST_START_TEST(test_recovery_budget_log) {
  g_object_set(self, "reset-settle-max-ms", 510u, NULL);
  play(FALSE, FALSE, then_silent);
  g_object_set(self, "max-payload", 1u, NULL);
  slow = (Slow) {FORMAT, 1, __i__ ? UVC_ERROR_INVALID_MODE : UVC_SUCCESS};
  gst_debug_set_threshold_for_name("libuvch264src", GST_LEVEL_INFO);
  gst_debug_add_log_function(slow_log, NULL, NULL);
  gives_up();
  gst_debug_remove_log_function(slow_log);
  fail_unless_equals_int(calls[FORMAT], 1);
  fail_unless_equals_int(calls[HINTED], 0);
  fail_unless_equals_int64(now, deadline);
}
GST_END_TEST;

static gpointer pause_now(gpointer data G_GNUC_UNUSED) {
  klass->unlock(src);
  return NULL;
}

/* Behind the second look at a picture, the next line waits for a thread that pauses. */
static void pausing_log(GstDebugCategory *category G_GNUC_UNUSED,
    GstDebugLevel level G_GNUC_UNUSED, const gchar *file G_GNUC_UNUSED,
    const gchar *function G_GNUC_UNUSED, gint line G_GNUC_UNUSED,
    GObject *object G_GNUC_UNUSED, GstDebugMessage *message G_GNUC_UNUSED,
    gpointer data G_GNUC_UNUSED) {
  if (flush_on != TRUE || looks != 0)
    return;
  flush_on = -1;
  g_thread_join(g_thread_new("pause", pause_now, NULL));
}

/* A pause while the success is being logged still takes the picture away. The same
 * camera has five new seconds, and units without a picture do not change that. */
GST_START_TEST(test_recovery_budget_success) {
  kind = 1;
  play(FALSE, TRUE, then_silent);
  gint64 began = now;
  flush_on = TRUE;
  looks = 2;
  gst_debug_set_threshold_for_name("libuvch264src", GST_LEVEL_INFO);
  gst_debug_add_log_function(pausing_log, NULL, NULL);
  fail_unless_equals_int(capture(1), GST_FLOW_FLUSHING);
  gst_debug_remove_log_function(pausing_log);
  klass->unlock_stop(src);
  if (__i__)
    gives(1, BYTES(SEI), 100 * MS, 500 * MS, -1);
  gives_up();
  fail_unless_equals_string(delays->str, LADDER);
  fail_unless_equals_int64(now - began, (5 + 31 + 5 * 5) * SEC + 10 * MS);
  fail_unless_equals_int(mock_uvc_open_count(), 6);
  fail_unless_equals_string(out->str, "P");
}
GST_END_TEST;

static Suite *recovery_budget_suite(void) {
  Suite *suite = suite_create("recovery-budget");
  TCase *tc = tcase_create("budget");
  tcase_add_checked_fixture(tc, setup, teardown);
  tcase_add_loop_test(tc, test_recovery_budget_ladder, 0, 2);
  tcase_add_loop_test(tc, test_recovery_budget_junk, 0, 2 * G_N_ELEMENTS(junk));
  tcase_add_loop_test(tc, test_recovery_budget_order, 0, 2);
  tcase_add_test(tc, test_recovery_budget_empty_idr);
  tcase_add_test(tc, test_recovery_budget_sei);
  tcase_add_loop_test(tc, test_recovery_budget_deadline, 0, G_N_ELEMENTS(spent));
  tcase_add_loop_test(tc, test_recovery_budget_silent, 0, 2);
  tcase_add_loop_test(tc, test_recovery_budget_default, 0, 2);
  tcase_add_test(tc, test_recovery_budget_zero);
  tcase_add_loop_test(tc, test_recovery_budget_stop, 0, 13);
  tcase_add_loop_test(tc, test_recovery_budget_flush, 0, 3);
  tcase_add_loop_test(tc, test_recovery_budget_held, 0, 2);
  tcase_add_loop_test(tc, test_recovery_budget_credit, 0, 2);
  tcase_add_loop_test(tc, test_recovery_budget_late, 0, 2);
  tcase_add_loop_test(tc, test_recovery_budget_lookup, 0, 7);
  tcase_add_loop_test(tc, test_recovery_budget_unplug, 0, G_N_ELEMENTS(lost));
  tcase_add_loop_test(tc, test_recovery_budget_wait, 0, 2);
  tcase_add_loop_test(tc, test_recovery_budget_resumed, 0, 2);
  tcase_add_test(tc, test_recovery_budget_reset_noise);
  tcase_add_loop_test(tc, test_recovery_budget_delivery, 0, 2);
  tcase_add_loop_test(tc, test_recovery_budget_edge, 0, 2);
  tcase_add_test(tc, test_recovery_budget_forced);
  tcase_add_loop_test(tc, test_recovery_budget_log, 0, 2);
  tcase_add_loop_test(tc, test_recovery_budget_success, 0, 2);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(recovery_budget);
