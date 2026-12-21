/* Which frame interval the camera is asked for, and which rate goes out once it answers. */
#include <gst/check/gstcheck.h>
#include <gst/check/gstharness.h>

#undef GST_CAT_DEFAULT
#include "gstlibuvch264src_internal.h"
#include "mock_libuvc.h"

#define HD "1920x1080@"
#define TWO_RATES HD "333333,400000"
#define RANGE HD "166833-2000000/1"
#define CLASH HD "344827,333667" /* 29 fps, and 29.97 which is cut to 29 as well */
#define RATES(rates) "video/x-h264, framerate=(fraction)" rates
#define ANY "video/x-h264"
/* Caps and the interval in ns in force as they arrive. Then the start. */
#define AT_30 "1920 30/1 33333333; "
#define AT_25 "1920 25/1 40000000; "
#define RUN_30 AT_30 "run 333333; "
#define RUN_25 AT_25 "run 400000; "
#define RUN_2997 "1920 30000/1001 33366666; run 333667; "
#define FIVE(text) text text text text text
#define TEN(text) FIVE(text) FIVE(text)
#define TAKEN_30 AT_30 "event taken; run 333333; "
#define HUGE_30 "fps 30; 65535 30/1 33333333; run 333333; "
#define AT_60 "fps 60; 1920 60/1 16666666; run 166666; "
#define ALIAS "1920 7013/234 33366604; run 333667; "
#define ODD HD "350000,350001"
#define ODD_RATE RATES("200/7")
#define STEP HD "333333-1000000/66667"
#define CONTINUOUS HD "166666-2000000/1"
#define LIMITED "3840x2160@166666-333333/1"
#define ROUND_ROWS(prefix) \
  {prefix "60", CONTINUOUS, RATES("60/1"), "fps 60; 1920 60/1 16666666; run 166667; ", 166667}, \
  {prefix "24", CONTINUOUS, RATES("24/1"), "fps 24; 1920 24/1 41666666; run 416667; ", 416667}, \
  {prefix "15", CONTINUOUS, RATES("15/1"), "fps 15; 1920 15/1 66666666; run 666667; ", 666667}, \
  {prefix "30", CONTINUOUS, RATES("30/1"), "fps 30; " AT_30 "run 333334; ", 333334}, \
  {prefix "30", CONTINUOUS, RATES("30/1"), "fps 30; ", 333332}, \
  {prefix "step", STEP, RATES("30/1"), "fps 30; " AT_30 "run 333334; ", 333334}, \
  {prefix "reopen", CONTINUOUS, RATES("60/1"), AT_60, .later_answer = 166667, \
      .reopens = "fps 60; run 166667; fps 60; run 166667; "}, \
  {prefix "retry", CONTINUOUS, RATES("60/1"), "fps 60; hint 166666; 1920 60/1 16666666; " \
      "run 166666; fps 60; run 166667; ", 0, 166666, .later_answer = 166667, .wedged = TRUE}

static const struct row {
  const gchar *name, *modes, *takes, *want;
  guint32 answer, hint_answer;
  const gchar *offers;
  guint32 later_answer;
  const gchar *reopens; /* the journal of two reconnects */
  gint refuses;         /* a rate that is refused although downstream takes it */
  gboolean wedged;      /* no start works */
  gboolean peer_refuses;
  gboolean replacement;
  gint refuses_event;   /* a rate whose caps event the sink pad refuses, -1 for none */
  gboolean new_peer;    /* linked before the reconnects */
  gboolean peer_flushes;
  gboolean offset;      /* the pad gets one before the reconnects */
} rows[] = {
  {"offset", TWO_RATES, ANY, "fps 30; " RUN_30, .later_answer = 400000, .offset = TRUE,
      .reopens = "fps 30; " AT_25 "latency; run 400000; fps 25; run 400000; "},
  {"event", TWO_RATES, ANY, "fps 30; " AT_30 "event refused; ", .refuses_event = 30},
  {"event_reopen", TWO_RATES, ANY, "fps 30; " TAKEN_30, .later_answer = 400000, .refuses_event = 25,
      .reopens = FIVE("fps 30; " AT_25 "event refused; ") "fps 30; event taken; run 333333; "},
  {"event_reopen", TWO_RATES, ANY, "fps 30; " RUN_30, .refuses_event = 30, .new_peer = TRUE,
      .reopens = TEN("fps 30; event refused; ")},
  {"event_retry", TWO_RATES, ANY, "fps 30; hint 333333; " TAKEN_30 "fps 30; " AT_25 "event refused; ",
      0, 333333, .later_answer = 400000, .wedged = TRUE, .refuses_event = 25},
  {"event_linked", TWO_RATES, ANY, "fps 30; " RUN_30, .later_answer = 400000, .refuses_event = -1,
      .reopens = "fps 30; " AT_25 "event taken; latency; run 400000; fps 25; run 400000; ",
      .new_peer = TRUE},
  {"event_flushing", TWO_RATES, ANY, "fps 30; " RUN_30, .peer_flushes = TRUE},
  {"area", HD "333333 65535x65535@333333", ANY, HUGE_30},
  {"area", "65535x65535@333333 " HD "333333", ANY, HUGE_30},
  {"area", "0x1080@333333", ANY, ""},
  ROUND_ROWS("rounded_"),
  ROUND_ROWS("legacy_"),
  {"changed_range", CONTINUOUS, ANY, "fps 5; 1920 60/1 16666666; run 166667; ", 166667,
      .reopens = "exact 166667; run 166667; exact 166667; run 166667; "},
  {"limit30", LIMITED, RATES("30/1"), "fps 30; 3840 30/1 33333333; run 333333; ",
      .offers = "{ 30/1 }"},
  {"limit60", LIMITED, RATES("60/1"), "", .offers = "{ 30/1 }"},
  {"reachable", HD "166833,166666,166667", RATES("60/1"), AT_60,
      .offers = "{ 60000/1001, 60/1 }"},
  {"replacement", "3840x2160@166666", RATES("60/1"),
      "fps 60; 3840 60/1 16666666; run 166666; ", .reopens = TEN("fps 60; "),
      .replacement = TRUE},
  {"range25", CONTINUOUS, RATES("[25/1,60/1]"), "fps 25; " RUN_25},
  {"range30", CONTINUOUS, RATES("[30/1,60/1]"), "fps 30; " RUN_30},
  {"above30", CONTINUOUS, RATES("[3000001/100000,60/1]"),
      "exact 333332; 1920 2500000/83333 33333200; run 333332; "},
  {"old25", CONTINUOUS, RATES("[25/1,60/1]"), "fps 25; " RUN_25},
  {"ceiling", HD "41666-333667/333333", RATES("[0/1,119/1]"), ""},
  {"quirk", "3840x2160@208333-10000000/333333", RATES("[25/1,50/1]"), ""},
  {"old60", CONTINUOUS, RATES("60/1"), AT_60},
  {"old24", CONTINUOUS, RATES("24/1"), "fps 24; 1920 24/1 41666666; run 416666; "},
  {"old15", CONTINUOUS, RATES("15/1"), "fps 15; 1920 15/1 66666666; run 666666; "},
  {"streams", CONTINUOUS " " HD "100000-1000000/1", RATES("60/1"), AT_60,
      .reopens = "fps 60; run 166666; fps 60; run 166666; "},
  {"new60", CONTINUOUS, RATES("60/1"), AT_60},
  {"new24", CONTINUOUS, RATES("24/1"), "fps 24; 1920 24/1 41666666; run 416666; "},
  {"new15", CONTINUOUS, RATES("15/1"), "fps 15; 1920 15/1 66666666; run 666666; "},
  {"narrow", HD "399999-400000/10", ANY, "exact 399999; " AT_25 "run 399999; "},
  {"narrow_old", HD "399999-400000/10", ANY, ""},
  {"upper", STEP, RATES("[26/1,29/1]"), ""},
  {"lower", RANGE, RATES("[25/1,30/1]"), "fps 25; " RUN_25},
  {"sixty", HD "100000-2000000/1", RATES("60/1"), AT_60},
  {"unfixed", HD "100000-166667/1", ANY, AT_60},
  {"fraction", ODD, ODD_RATE, "fps 28; ", 350001},
  {"fraction", ODD, ANY, "fps 28; 1920 10000000/350001 35000100; run 350001; ", 350001},
  {"rounding", HD "333333", RATES("30/1"), "fps 30; ", 333332},
  {"offstep", STEP, RATES("10000000/333334"), ""},
  {"retry_ticks", ODD, ODD_RATE, "fps 28; hint 350000; 1920 200/7 35000000; run 350000; fps 28; ",
      0, 350000, .later_answer = 350001, .wedged = TRUE},
  {"reopen_ticks", HD "333333", RATES("30/1"), "fps 30; " RUN_30,
      .later_answer = 333332, .reopens = TEN("fps 30; ")},
  {"alias", HD "333666,333667", RATES("7013/234"), "exact 333667; " ALIAS},
  {"alias_reopen", HD "333333,333666,333667", RATES("{30/1,7013/234}"), "fps 30; " ALIAS,
      333667, .reopens = "exact 333667; run 333667; exact 333667; run 333667; "},
  {"peer", TWO_RATES, ANY, "fps 30; refused; ", .peer_refuses = TRUE},
  {"peer_reopen", TWO_RATES, ANY, "fps 30; " RUN_30,
      .reopens = TEN("fps 30; refused; "), .peer_refuses = TRUE},
  {"peer_reopen", TWO_RATES, ANY, "fps 30; " RUN_30, .later_answer = 400000,
      .reopens = TEN("fps 30; refused; "), .peer_refuses = TRUE},
  {"peer_retry", TWO_RATES, ANY, "fps 30; hint 333333; " RUN_30 "fps 30; refused; ",
      0, 333333, .wedged = TRUE, .peer_refuses = TRUE},
  {"peer_retry", TWO_RATES, ANY, "fps 30; hint 333333; " RUN_30 "fps 30; refused; ",
      0, 333333, .later_answer = 400000, .wedged = TRUE, .peer_refuses = TRUE},
  {"capacity", "1x1@2 2x2@2 3x3@2 4x4@2 5x5@2,3,4,5,6,7,8,9", ANY, NULL},
  {"capacity", HD "333333,400000,500000,600000,700000,800000,900000", ANY, NULL},
  {"capacity", HD "333333,400000,500000,600000,700000,800000", RATES("25/2"),
      "fps 12; 1920 25/2 80000000; run 800000; "},
  {"order", HD "333333 " HD "166666,400000", RATES("[ 0/1, 30/1 ]"), "fps 30; " RUN_30},
  {"order", HD "166666,400000 " HD "333333", RATES("[ 0/1, 30/1 ]"), "fps 30; " RUN_30},
  {"order", HD "333333 1080x1920@333333", ANY, "fps 30; " RUN_30},
  {"order", "1080x1920@333333 " HD "333333", ANY, "fps 30; 1080 30/1 33333333; run 333333; "},
  {"whole", HD "166666,200000", RATES("60/1"), "fps 60; 1920 60/1 16666666; run 166666; "},
  {"whole", HD "166666,200000", RATES("50/1"), "fps 50; 1920 50/1 20000000; run 200000; "},
  {"whole", TWO_RATES, RATES("25/1"), "fps 25; " RUN_25},
  {"whole", HD "333334", RATES("30/1"), "fps 29; " AT_30 "run 333334; "},
  {"whole", HD "1,1333333,4294967295", ANY, "fps 7; 1920 10000000/1333333 133333300; "
      "run 1333333; ", .offers = "{ 10000000/1333333 }"},
  {"whole", HD "3000", ANY, "fps 3333; 1920 10000/3 300000; run 3000; "}, /* or 3334 */
  {"broadcast", HD "417083", ANY, "fps 23; 1920 24000/1001 41708333; run 417083; "},
  {"broadcast", HD "166833", ANY, "fps 59; 1920 60000/1001 16683333; run 166833; "},
  {"broadcast", HD "83416", ANY, "fps 119; 1920 120000/1001 8341666; run 83416; "},
  {"broadcast", HD "333333,333667", RATES("30000/1001"), "fps 29; " RUN_2997},
  {"broadcast", HD "333667", RATES("7013/234"), "fps 29; 1920 7013/234 33366604; run 333667; "},
  {"broadcast", HD "333333", RATES("{ 7013/234, 30000/1001 }"), ""},
  {"broadcast", HD "166833", RATES("60/1"), ""},
  {"range", RANGE, ANY, "fps 5; 1920 5/1 200000000; run 2000000; "},
  {"range", RANGE, RATES("{ 25/1, 30/1 }"), "fps 30; " RUN_30},
  {"range", RANGE, RATES("30000/1001"), "exact 333667; " RUN_2997},
  {"range", HD "333333-1000000/66667", RATES("{ 26/1, 25/1 }"), "fps 25; " RUN_25},
  {"range", HD "333667-1000000/7", RATES("7013/234"),
      "exact 333667; 1920 7013/234 33366604; run 333667; "},
  {"range", HD "333333-1000000/0", ANY, "fps 30; " RUN_30},
  {"ambiguous", CLASH, RATES("30000/1001"), "exact 333667; " RUN_2997,
      .offers = "{ 29/1, 30000/1001 }"},
  {"ambiguous", CLASH " " HD "333667", RATES("30000/1001"), "exact 333667; exact 333667; "},
  {"ambiguous", HD "333667 " HD "333667", RATES("30000/1001"), "fps 29; " RUN_2997},
  {"ambiguous", HD "333333,333334", RATES("30/1"), "fps 30; " RUN_30},
  {"ambiguous", HD "399999,400001", RATES("25/1"), ""},
  {"answer", TWO_RATES, RATES("30/1"), "fps 30; ", 400000},
  {"answer", TWO_RATES, ANY, "fps 30; " RUN_25, 400000},
  {"answer", TWO_RATES, ANY, "fps 30; ", 350000},
  {"answer", TWO_RATES, RATES("30/1"), "fps 30; " AT_30 "run 333334; ", 333334},
  {"answer", "3840x2160@166666,333333", ANY, "fps 30; ", 166666}, /* over its 4K limit */
  {"empty", TWO_RATES, RATES("30/1"), "fps 30; " RUN_30, MOCK_UVC_EMPTY},
  {"empty", TWO_RATES, ANY, "fps 30; hint 333333; " RUN_30, MOCK_UVC_EMPTY, MOCK_UVC_EMPTY},
  {"hint", TWO_RATES, ANY, "fps 30; hint 333333; fps 30; " RUN_30, 0, 400000},
  {"hint", TWO_RATES, ANY, "fps 30; hint 400000; " RUN_25, 400000, 400000},
  {"reopen", TWO_RATES, ANY, "fps 30; " RUN_30, .reopens = "fps 30; run 333333; fps 30; run 333333; "},
  {"reopen", TWO_RATES, ANY, "fps 30; " RUN_30, .later_answer = 400000,
      .reopens = "fps 30; " AT_25 "latency; run 400000; fps 25; run 400000; "},
  {"reopen", TWO_RATES, RATES("30/1"), "fps 30; " RUN_30, .later_answer = 400000,
      .reopens = TEN("fps 30; ")},
  {"reopen", TWO_RATES, ANY, "fps 30; " RUN_25, 400000, .later_answer = 333333,
      .refuses = 30, .reopens = TEN("fps 25; " AT_30)},
  {"fallback", TWO_RATES, ANY, "fps 30; hint 333333; " RUN_30 "fps 30; " AT_25
      "latency; run 400000; ", 0, 333333, .later_answer = 400000, .wedged = TRUE},
  {"fallback", TWO_RATES, RATES("30/1"), "fps 30; hint 333333; " RUN_30 "fps 30; ",
      0, 333333, .later_answer = 400000, .wedged = TRUE},
  {"old", RANGE, RATES("25/1"), "fps 25; " RUN_25},
  {"old", RANGE, RATES("30000/1001"), ""},
  {"old", HD "333667", RATES("30000/1001"), "fps 29; " RUN_2997},
  {"old", CLASH, RATES("30000/1001"), "", .offers = "{ 29/1 }"},
};

static const struct row *row;
static GstLibuvcH264Src *self;
static GstHarness *h;

static GstPadProbeReturn refuse_caps(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
  (void)pad, (void)data;
  GstQuery *query = GST_PAD_PROBE_INFO_QUERY(info);
  if (GST_QUERY_TYPE(query) != GST_QUERY_ACCEPT_CAPS)
    return GST_PAD_PROBE_OK;
  mock_uvc_note("refused; ");
  gst_query_set_accept_caps_result(query, FALSE);
  return GST_PAD_PROBE_HANDLED;
}

static gboolean answer_event(GstPad *pad, GstObject *parent, GstEvent *event) {
  if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
    GstCaps *caps;
    gint num = 0, den = 1;
    gst_event_parse_caps(event, &caps);
    gst_structure_get_fraction(gst_caps_get_structure(caps, 0), "framerate", &num, &den);
    mock_uvc_note("event %s; ", num == row->refuses_event ? "refused" : "taken");
    if (num == row->refuses_event) {
      gst_event_unref(event);
      return FALSE;
    }
  }
  return gst_pad_event_default(pad, parent, event);
}

/* Make the sink pad a new peer, which is owed every sticky event, a segment included. */
static void relink(GstPad *pad) {
  gst_pad_push_event(pad, gst_event_new_segment(&GST_BASE_SRC(self)->segment));
  fail_unless(gst_pad_unlink(pad, h->sinkpad));
  fail_unless(gst_pad_set_active(h->sinkpad, FALSE) && gst_pad_set_active(h->sinkpad, TRUE));
  gst_pad_set_event_function(h->sinkpad, answer_event);
  fail_unless_equals_int(gst_pad_link(pad, h->sinkpad), GST_PAD_LINK_OK);
}

static gboolean note_caps(GstBaseSrc *src, GstCaps *caps) {
  gint width = 0, num = 0, den = 1;
  gst_structure_get(gst_caps_get_structure(caps, 0), "width", G_TYPE_INT, &width,
                    "framerate", GST_TYPE_FRACTION, &num, &den, NULL);
  gint64 interval = GST_LIBUVC_H264_SRC(src)->frame_interval;
  mock_uvc_note("%d %d/%d %" G_GINT64_FORMAT "; ", width, num, den, interval);
  return num != row->refuses;
}

static gboolean note_latency(GstElement *element, GstMessage *message) {
  (void)element;
  if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_LATENCY)
    mock_uvc_note("latency; ");
  gst_message_unref(message);
  return TRUE;
}

static gint64 no_backoff(GstLibuvcH264Src *src, gint attempt, guint seconds) {
  (void)src, (void)attempt, (void)seconds;
  return 0;
}

static void disconnect_camera(void) {
  if (h == NULL)
    return;
  GST_BASE_SRC_GET_CLASS(self)->stop(GST_BASE_SRC(self));
  gst_element_set_clock(GST_ELEMENT(self), NULL);
  g_clear_pointer(&h, gst_harness_teardown);
  gst_object_unref(self);
  fail_unless_equals_int(mock_uvc_close_count(), mock_uvc_open_count());
}

static void play_row(void) {
  mock_uvc_reset();
  mock_uvc_set_device_descriptor(0, 0x2ca3, strstr(row->modes, "3840") ? 0x0023 : 0, NULL, 0, 0);
  if (row->replacement)
    mock_uvc_set_device_descriptor(0, 0x1234, 1, NULL, 0, 0);
  mock_uvc_set_camera(row->modes, row->answer, row->hint_answer);
  self = g_object_new(GST_TYPE_LIBUVC_H264_SRC, "max-payload", row->hint_answer ? 32768u : 0u, NULL);
  GstBaseSrc *src = GST_BASE_SRC(self);
  GST_ELEMENT_GET_CLASS(self)->post_message = note_latency;
  GST_BASE_SRC_GET_CLASS(self)->set_caps = note_caps;
  h = gst_harness_new_with_element(GST_ELEMENT(self), NULL, "src");
  gst_harness_set_sink_caps_str(h, row->takes);
  GST_PAD_MODE(GST_BASE_SRC_PAD(src)) = GST_PAD_MODE_PUSH;
  GST_PAD_UNSET_FLUSHING(GST_BASE_SRC_PAD(src));
  if (!row->want) {
    fail_if(GST_BASE_SRC_GET_CLASS(src)->start(src));
    fail_unless_equals_int(mock_uvc_open_count(), 0);
    return;
  }
  fail_unless(GST_BASE_SRC_GET_CLASS(src)->start(src));
  if (row->peer_refuses && !row->reopens && !row->wedged)
    gst_pad_add_probe(h->sinkpad, GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM, refuse_caps, NULL, NULL);
  if (row->refuses_event && !row->new_peer)
    gst_pad_set_event_function(h->sinkpad, answer_event);
  if (row->peer_flushes)
    GST_PAD_SET_FLUSHING(h->sinkpad);
  if (GST_BASE_SRC_GET_CLASS(src)->negotiate(src)) {
    GstBuffer *buf = NULL;
    if (row->peer_refuses && row->wedged)
      gst_pad_add_probe(h->sinkpad, GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM, refuse_caps, NULL, NULL);
    mock_uvc_set_camera(row->modes, row->wedged ? row->later_answer : row->answer, 0);
    mock_uvc_set_start_streaming_result(row->wedged ? UVC_ERROR_NO_MEM : UVC_SUCCESS);
    GstFlowReturn flow = GST_PUSH_SRC_GET_CLASS(src)->create(GST_PUSH_SRC(src), &buf);
    fail_unless_equals_int(flow, row->wedged ? GST_FLOW_ERROR : GST_FLOW_OK);
    fail_unless(buf == NULL || GST_BUFFER_DURATION(buf) == (GstClockTime)self->frame_interval);
    gst_clear_buffer(&buf);
  }
  fail_unless_equals_string(mock_uvc_journal, row->want);
  g_autofree gchar *ladder = gst_caps_to_string(self->deliverable_caps);
  fail_unless(row->offers == NULL || strstr(ladder, row->offers) != NULL, "offers %s", ladder);
  if (row->reopens != NULL) {
    if (row->replacement)
      mock_uvc_set_device_descriptor(0, 0x2ca3, 0x0023, NULL, 0, 0);
    if (row->peer_refuses)
      gst_pad_add_probe(h->sinkpad, GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM, refuse_caps, NULL, NULL);
    if (row->new_peer)
      relink(GST_BASE_SRC_PAD(src));
    if (row->offset) {
      gst_pad_push_event(GST_BASE_SRC_PAD(src), gst_event_new_segment(&src->segment));
      gst_pad_set_offset(GST_BASE_SRC_PAD(src), 40 * GST_MSECOND);
    }
    mock_uvc_journal[0] = '\0';
    mock_uvc_set_camera(row->modes, row->later_answer, 0);
    gst_libuvc_h264_src_reconnect(self);
    if (row->refuses_event)
      mock_uvc_set_camera(row->modes, 0, 0);
    gst_libuvc_h264_src_reconnect(self);
    fail_unless_equals_string(mock_uvc_journal, row->reopens);
  }
}

GST_START_TEST(test_frame_rate) {
  guint seen = 0;
  gst_libuvc_h264_src_set_reconnect_backoff_hook(no_backoff);
  for (row = rows; row < rows + G_N_ELEMENTS(rows); row++) {
    if (g_str_equal(row->name, g_getenv("RATE_CASE"))) {
      play_row();
      disconnect_camera();
      seen++;
    }
  }
  fail_unless(seen > 0);
}
GST_END_TEST;

static Suite *frame_rate_suite(void) {
  Suite *suite = suite_create("frame-rate");
  TCase *tc = tcase_create("rate");
  tcase_add_checked_fixture(tc, NULL, disconnect_camera);
  tcase_add_test(tc, test_frame_rate);
  suite_add_tcase(suite, tc);
  return suite;
}

GST_CHECK_MAIN(frame_rate);
