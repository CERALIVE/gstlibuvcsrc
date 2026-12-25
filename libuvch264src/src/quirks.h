#ifndef GST_LIBUVC_H264_SRC_QUIRKS_H
#define GST_LIBUVC_H264_SRC_QUIRKS_H

/*
 * Per-device (vid:pid) quirk seam for the libuvch264src element.
 *
 * Some UVC cameras need a device-specific workaround that has nothing to do with
 * the format they advertise. Rather than scatter `if (vid == ... && pid == ...)`
 * checks through negotiate(), a single flat table maps a USB vendor:product ID
 * to a bitmask of quirk flags, and negotiate() branches on those flags.
 *
 * The design mirrors the Linux uvcvideo quirk table
 * (drivers/media/usb/uvc/uvc_driver.c) in shape only: a flat array of
 * {vid, pid, flags, ...} rows and a pure lookup. No kernel code is copied.
 *
 * A workaround is enabled by adding one row to the static table in quirks.c
 * (with a comment citing the device and the evidence) - never by editing the
 * lookup logic. Every camera with no row keeps the original behavior exactly:
 * the lookup returns 0 and imposes no limits. A row can also carry the camera's
 * own H.264 headers, one per picture size and frame rate (uvc_quirks_builtin_header()).
 *
 * quirks_lookup_in() and quirks_limits_in() are PURE functions over a
 * caller-supplied table so they can be unit-tested in isolation with a
 * test-local table (no global state). The production uvc_quirks_lookup() and
 * uvc_quirks_limits() are thin wrappers over the static table.
 */

#include <glib.h>
#include <gst/gst.h>

G_BEGIN_DECLS

/* Stream-control probing is no longer a per-device quirk. The recorded G1
 * verdict (`retry_runs=1 failures=0 undersized_classes=0`) made one retry on
 * UVC_ERROR_INVALID_MODE the default for every device; a successful first probe
 * still stops immediately. Quirk rows now carry device-specific limits and
 * built-in headers only.
 *
 *   QUIRK_MAX_PIXEL_RATE  The device advertises frame intervals it cannot
 *                       actually deliver, so descriptor-truth != device-truth.
 *                       The row's `max_pixel_rate` is PARKED at the highest
 *                       width x height x fps that has been confirmed good on
 *                       real hardware - deliberately not the highest rate the
 *                       device has ever been seen to produce, because a cap set
 *                       too low only costs resolution while a cap set too high
 *                       costs the whole stream. Negotiation drops every
 *                       advertised rate above it. See quirks.c for the per-row
 *                       evidence and the bar for moving the number.
 *
 *   QUIRK_RESTARTS_ON_RESIZE  Opened at another picture size, the device restarts
 *                       its encoder and sends its own SPS and PPS with the first
 *                       IDR of the new size, but can first send pictures left over
 *                       from the old one. The source holds those back, for a
 *                       limited time. Only for a camera seen to send its sets on
 *                       every such restart: any other one would just start late. */
#define QUIRK_MAX_PIXEL_RATE (1u << 1)
#define QUIRK_RESTARTS_ON_RESIZE (1u << 2)

/* An H.264 SPS and PPS for one picture size and frame rate, each behind a four-byte
 * start code, byte for byte as a camera sends them. The rate is the reduced fraction
 * the source publishes in its caps, such as 25/1 or 30000/1001. rate_num 0 is any rate:
 * that SPS states none, is made by hand, and stands behind the entries of the same size
 * that have a rate. */
typedef struct {
    gint width;
    gint height;
    gint rate_num;
    gint rate_den;
    const guint8 *sps;
    gsize sps_length;
    const guint8 *pps;
    gsize pps_length;
} uvc_quirk_header_t;

/* One quirk table row: a USB vendor:product ID mapped to its quirk flags, plus
 * the parameters those flags need, plus the camera's own built-in H.264 headers.
 *
 * `max_pixel_rate` is read ONLY when QUIRK_MAX_PIXEL_RATE is set, so a row that
 * does not use the flag simply leaves it out (C zero-initialises the tail).
 *
 * `min_start_size` is for a camera that sends pictures larger than it states. libuvc
 * asks USB for the stated size and cuts such a picture there. A start raises both sizes
 * the camera states, of a picture and of a payload, to at least this many bytes. */
typedef struct {
    guint16 vid;
    guint16 pid;
    guint32 flags;
    guint64 max_pixel_rate;
    const uvc_quirk_header_t *h264_headers; /* one per size and rate, or NULL */
    gsize h264_header_count;
    guint32 min_start_size; /* 0 = start with the sizes the camera states */
} uvc_quirk_entry_t;

/* The limits a matched quirk row imposes on mode selection and stream start.
 * An all-zero value is what every unquirked device gets: no limit at all.
 *
 * `max_pixel_rate` is 0 unless the row set QUIRK_MAX_PIXEL_RATE, so callers test
 * this one field and never have to re-check the flag. */
typedef struct {
    guint32 flags;
    guint64 max_pixel_rate; /* 0 = unlimited */
    guint32 min_start_size; /* 0 = as the camera states */
} uvc_quirk_limits_t;

/* Pure lookup over a caller-supplied table (n rows). Returns the `flags` of the
 * first row whose (vid, pid) matches, or 0 if none matches (including a NULL or
 * empty table). No global state - unit-testable with a test-local table. */
guint32 quirks_lookup_in(const uvc_quirk_entry_t *table, gsize n,
                         guint16 vid, guint16 pid);

/* Production lookup over the static quirk table. Returns the quirk flags for
 * (vid, pid), or 0 when no quirk applies. Logs GST_INFO on a match. */
guint32 uvc_quirks_lookup(guint16 vid, guint16 pid);

/* Pure limits resolution over a caller-supplied table. Fills *out from the first
 * matching row, or with all zeroes when nothing matches. */
void quirks_limits_in(const uvc_quirk_entry_t *table, gsize n,
                      guint16 vid, guint16 pid, uvc_quirk_limits_t *out);

/* Production limits resolution over the same table uvc_quirks_lookup() consults.
 * negotiate() calls this once and carries the result through mode selection. */
void uvc_quirks_limits(guint16 vid, guint16 pid, uvc_quirk_limits_t *out);

/* The H.264 header the source holds for (vid, pid) at exactly width x height and
 * rate_num/rate_den, until the camera sends its own: the matched row's entry for
 * that mode, else the entry every camera shares for it, else the shared entry of that
 * size that states no rate, else NULL, and then nothing goes in front of the pictures.
 * A header for another size, or one that states another rate, never applies. Pure over
 * a caller-supplied table (NULL or empty: only the shared entries). */
const uvc_quirk_header_t *quirks_builtin_header_in(const uvc_quirk_entry_t *table,
                                                   gsize n, guint16 vid, guint16 pid,
                                                   gint width, gint height,
                                                   gint rate_num, gint rate_den);

/* The same over the production table. */
const uvc_quirk_header_t *uvc_quirks_builtin_header(guint16 vid, guint16 pid,
                                                    gint width, gint height,
                                                    gint rate_num, gint rate_den);

/* The headers of the camera's own row, one per mode, and how many there are. NULL without. */
G_GNUC_INTERNAL
const uvc_quirk_header_t *uvc_quirks_own_headers(guint16 vid, guint16 pid, gsize *count);

/* Does any camera in the table rule out these fixed caps? */
G_GNUC_INTERNAL
gboolean uvc_quirks_may_exclude(const GstCaps *caps);

/* May negotiation select `width` x `height` at `fps` under these limits? TRUE for
 * every mode when `limits` is NULL or imposes no cap. */
gboolean uvc_quirk_mode_selectable(const uvc_quirk_limits_t *limits,
                                   guint width, guint height, guint fps);

/* Highest fps `limits` allows at `width` x `height`, or G_MAXUINT when uncapped.
 * For the continuous-frame-interval descriptors, where a whole fps RANGE has to
 * be clamped rather than a discrete list filtered. */
guint uvc_quirk_max_fps(const uvc_quirk_limits_t *limits,
                        guint width, guint height);

/* The deliverable subset of an ADVERTISED caps set: every framerate `limits`
 * rules out is removed, a continuous framerate RANGE is clamped to the ceiling,
 * and a mode left with no usable rate is dropped entirely. Returns a new GstCaps
 * (transfer full); limits that arm no cap yield an unchanged copy.
 *
 * This is the ONE place the exclusion is implemented. negotiate() runs each
 * advertised descriptor through it before selecting a mode, and the element's
 * "deliverable-caps" property and "filter-deliverable-caps" action signal
 * publish the output of this same function - so the modes an operator is OFFERED
 * and the modes negotiation will ACCEPT cannot drift apart. Re-deriving the
 * exclusion anywhere else (in the engine, in the UI) would recreate exactly the
 * split this function exists to close. */
GstCaps *uvc_quirks_filter_caps(const uvc_quirk_limits_t *limits,
                                const GstCaps *advertised);

#ifdef LIBUVCH264SRC_TESTING
/* Test-only seam (A14): override the table the production lookups consult so a
 * static-registration test can key a quirk against the mock device's vid:pid
 * without adding a production row. Passing (NULL, 0) restores the shipped
 * table. This symbol is compiled ONLY into the test targets
 * that define LIBUVCH264SRC_TESTING (see tests/CMakeLists.txt); the production
 * plugin never sees it. */
void uvc_quirks_set_test_table(const uvc_quirk_entry_t *table, gsize n);
#endif

G_END_DECLS

#endif /* GST_LIBUVC_H264_SRC_QUIRKS_H */
