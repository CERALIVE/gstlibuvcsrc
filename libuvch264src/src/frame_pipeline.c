#include <string.h>
#include "gstlibuvch264src_internal.h"
#include "frame_pipeline.h"
#include "quirks.h"
#include "spspps_cache.h"

nal_unit_type_t convert_unit_type(enum uvc_frame_format format, int type) {
    if (format == UVC_FRAME_FORMAT_H264) {
        switch (type) {
            case 1:
                return UNIT_FRAME_NON_IDR;
            case 5:
                return UNIT_FRAME_IDR;
            case 7:
                return UNIT_SPS;
            case 8:
                return UNIT_PPS;
            case 9:
                return UNIT_AUD;
            case 10:
            case 11:
                return UNIT_END;
      }

    } else if (format == UVC_FRAME_FORMAT_H265) {
        /* TRAIL through RASL, BLA and CRA carry pictures but do not open
           the IDR gate. Leave reserved VCL types unclassified. */
        if ((type >= 0 && type <= 9) || (type >= 16 && type <= 18) || type == 21)
            return UNIT_FRAME_NON_IDR;
        switch (type) {
            /* Both IDR NAL types are keyframes (ITU-T H.265 Table 7-1).
               IDR_W_RADL (19) is the type x265 and most hardware encoders emit;
               mapping only IDR_N_LP (20) left those keyframes as UNIT_INVALID, so
               the IDR gate never armed and SPS/PPS/VPS were never prepended. */
            case 19:  /* IDR_W_RADL */
            case 20:  /* IDR_N_LP */
                return UNIT_FRAME_IDR;
            case 32:
                return UNIT_VPS;
            case 33:
                return UNIT_SPS;
            case 34:
                return UNIT_PPS;
            case 35:  /* AUD_NUT */
                return UNIT_AUD;
            case 36:  /* EOS_NUT */
            case 37:  /* EOB_NUT */
                return UNIT_END;
        }
    }

    return UNIT_INVALID;
}

/* A search with fewer bytes than this ahead of it is quicker byte by byte. */
#define SCAN_SHORT 20
/* Bytes to read before the first memchr(), and the shortest jump that pays for the call. */
#define SCAN_WINDOW 64
#define SCAN_WINDOW_MAX 4096

/* Length of the start code at `p`, 3 or 4, or 0. Four bytes have to be readable. */
static inline gsize start_code_at(const unsigned char *p) {
    if (p[0] != 0 || p[1] != 0) return 0;
    if (p[2] == 0) return (p[3] == 1) ? 4 : 0;
    return (p[2] == 1) ? 3 : 0;
}

/* Read from *at to `stop` and leave *at on the first start code. Returns its length, or 0
 * with *at past `stop`. A start code begins with two zeros, so any other byte at p + 1
 * rules out p and p + 1 together. */
static inline gsize read_window(const unsigned char **at, const unsigned char *stop) {
    const unsigned char *p = *at;
    gsize code_len = 0;

    do {
        if (p[1] != 0) {
            p += 2;
            continue;
        }
        code_len = start_code_at(p);
        if (code_len != 0) break;
        p++;
    } while (p <= stop);

    *at = p;
    return code_len;
}

static inline int report_unit(enum uvc_frame_format format, const unsigned char *buf, gsize buflen,
                              gsize at, gsize code_len, gsize *offset, gsize *sc_len) {
    if (code_len >= buflen - at) return -1;   /* start code with no header byte */
    if (offset) *offset = at;
    if (sc_len) *sc_len = code_len;
    if (format == UVC_FRAME_FORMAT_H264) {
        return convert_unit_type(format, buf[at + code_len] & 0x1F);
    }
    return convert_unit_type(format, (buf[at + code_len] >> 1) & 0x3F);
}

/* Search on from `p` with memchr(). It passes bytes other than zero quickly but is slow to
 * call. A zero within SCAN_WINDOW bytes means that zeros are close together here, so read
 * twice as much as last time before the next call. After a longer jump read only the zero.
 * Not part of search_near(), which would then save registers on every call. */
static G_GNUC_NO_INLINE int search_far(enum uvc_frame_format format, const unsigned char *buf,
                                       gsize buflen, const unsigned char *p,
                                       gsize *offset, gsize *sc_len) {
    const unsigned char *const last = buf + buflen - 4;
    gsize window = SCAN_WINDOW;

    while (p <= last) {
        const unsigned char *zero = memchr(p, 0, (gsize)(last - p) + 1);
        if (!zero) break;
        window = (zero - p < SCAN_WINDOW) ? MIN(window * 2, SCAN_WINDOW_MAX) : 1;
        p = zero;

        const gsize code_len = read_window(&p, p + MIN(window - 1, (gsize)(last - p)));
        if (code_len != 0)
            return report_unit(format, buf, buflen, (gsize)(p - buf), code_len, offset, sc_len);
    }

    return -1;
}

/* First start code at or after `start`, which has at least four bytes ahead of it. */
static G_GNUC_NO_INLINE int search_near(enum uvc_frame_format format, const unsigned char *buf,
                                        gsize buflen, gsize start, gsize *offset, gsize *sc_len) {
    const unsigned char *p = buf + start;
    const gsize code_len = read_window(&p, p + MIN(SCAN_WINDOW - 1, buflen - 4 - start));

    if (code_len != 0)
        return report_unit(format, buf, buflen, (gsize)(p - buf), code_len, offset, sc_len);
    return search_far(format, buf, buflen, p, offset, sc_len);
}

/* Locate the next Annex-B NAL unit at or after `start`.
 *
 * Detects BOTH the 3-byte (00 00 01) and 4-byte (00 00 00 01) start codes. The
 * 3-byte form is legal Annex-B and is emitted by real DJI/UVC cameras; missing
 * it merges two slices into one oversized NAL (L3). With search != 0 the scan
 * walks forward to the first start code anywhere in the buffer, so a frame that
 * does not begin exactly at offset 0 is found rather than dropped.
 *
 * On success returns the NAL type, sets *offset to the first byte of the start
 * code and *sc_len to its length (3 or 4). Lengths are gsize so a frame larger
 * than INT_MAX cannot wrap to a negative length and be skipped (L4). */
int find_nal_unit(enum uvc_frame_format format,
                  unsigned char *buf, gsize buflen, gsize start, int search,
                  gsize *offset, gsize *sc_len) {
    if (format != UVC_FRAME_FORMAT_H264 && format != UVC_FRAME_FORMAT_H265) return -1;
    if (buf == NULL) return -1;
    /* A unit needs at least a 3-byte start code plus one NAL header byte. */
    if (buflen < 4 || start > buflen - 4) return -1;

    if (search && buflen - start >= SCAN_SHORT)
        return search_near(format, buf, buflen, start, offset, sc_len);

    for (gsize i = start; i <= buflen - 4; i++) {
        gsize hdr;
        gsize code_len;

        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
            if (i + 4 >= buflen) break;   /* 4-byte start code with no header byte */
            hdr = i + 4;
            code_len = 4;
        } else if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            if (i + 3 >= buflen) break;   /* 3-byte start code with no header byte */
            hdr = i + 3;
            code_len = 3;
        } else {
            if (!search) break;
            continue;
        }

        if (offset) *offset = i;
        if (sc_len) *sc_len = code_len;
        if (format == UVC_FRAME_FORMAT_H264) {
            return convert_unit_type(format, buf[hdr] & 0x1F);
        }
        return convert_unit_type(format, (buf[hdr] >> 1) & 0x3F);
    }

    return -1;
}

/* Count the NAL units in `buf` so the caller can size an exact allocation and
 * never drop slices past a fixed cap (L2). */
gsize count_nal_units(enum uvc_frame_format format,
                      unsigned char *buf, gsize buflen) {
    gsize count = 0;
    gsize nal_offset = 0;
    gsize sc_len = 0;
    int next_type = find_nal_unit(format, buf, buflen, 0, 1, &nal_offset, &sc_len);
    while (next_type >= 0) {
        count++;
        next_type = find_nal_unit(format, buf, buflen, nal_offset + sc_len, 1,
                                  &nal_offset, &sc_len);
    }
    return count;
}

static gboolean nal_is_slice(nal_unit_type_t type) {
    return type == UNIT_FRAME_IDR || type == UNIT_FRAME_NON_IDR;
}

static gboolean unit_has_payload(const nal_unit_t *unit, gsize prefix, gsize header) {
    gsize end = unit->len;
    const gsize payload = prefix + header;

    /* The scanner leaves a final start code with no following header in
       the wire span. Ignore its 00 00 01 suffix and any preceding zeros
       (including the fourth start-code byte) only for picture eligibility. */
    if (end >= prefix + 3 && memcmp(unit->ptr + end - 3, "\0\0\1", 3) == 0)
        end -= 3;
    while (end > payload && unit->ptr[end - 1] == 0)
        end--;
    return end > payload;
}

/* Describe the unit of `type` whose start code of *sc_len bytes is at *offset, and move both
 * on to the next unit. Returns the type of that one, negative after the last. */
static int take_nal_unit(enum uvc_frame_format format, unsigned char *buf, gsize buflen,
                         int type, gsize *offset, gsize *sc_len, nal_unit_t *unit) {
    const gsize start = *offset;
    const gsize prefix = *sc_len;

    /* Advance past THIS start code only, so a 3-byte code sitting right
       after a 4-byte one is not skipped. */
    int next_type = find_nal_unit(format, buf, buflen, start + prefix, 1, offset, sc_len);
    gsize end = (next_type >= 0) ? *offset : buflen;

    unit->type = type;
    unit->len = end - start;
    unit->ptr = &buf[start];

    /* An empty IDR cannot open the gate. Preserve AVC non-IDR timing. */
    if ((unit->type == UNIT_FRAME_IDR ||
         (format == UVC_FRAME_FORMAT_H265 && nal_is_slice(unit->type))) &&
        !unit_has_payload(unit, prefix, format == UVC_FRAME_FORMAT_H265 ? 2 : 1))
        unit->type = UNIT_INVALID;

    return next_type;
}

gsize parse_nal_units(enum uvc_frame_format format,
                      nal_unit_t *units, gsize max, unsigned char *buf, gsize buflen) {
    gsize i = 0;
    gsize nal_offset = 0;
    gsize sc_len = 0;

    /* First scan searches (search=1) so an offset-shifted frame is still found
       rather than dropped when it does not start exactly at offset 0 (L3). */
    int next_type = find_nal_unit(format, buf, buflen, 0, 1, &nal_offset, &sc_len);
    while (next_type >= 0 && i < max)
        next_type = take_nal_unit(format, buf, buflen, next_type, &nal_offset, &sc_len,
                                  &units[i++]);

    /* next_type >= 0 here can only mean the loop stopped on i == max with a NAL
       still pending: the array was under-sized and the tail is dropped. Log it
       rather than truncate silently (diagnostic only; return value unchanged). */
    if (next_type >= 0) {
        GST_WARNING("NAL unit count exceeds max=%" G_GSIZE_FORMAT "; stored %"
                    G_GSIZE_FORMAT " unit(s) and dropped the remainder. "
                    "Size the array with count_nal_units().", max, i);
    }

    return i;
}

/* Every unit of `buf` in one scan, in an array that the caller frees. Without units it is
 * NULL. FALSE if the array could not grow: then there is no array at all, because a short
 * one would cut a picture off. */
gboolean collect_nal_units(enum uvc_frame_format format, unsigned char *buf, gsize buflen,
                           nal_unit_t **units, gsize *count) {
    gsize capacity = 0;
    gsize nal_offset = 0;
    gsize sc_len = 0;

    *units = NULL;
    *count = 0;
    int next_type = find_nal_unit(format, buf, buflen, 0, 1, &nal_offset, &sc_len);
    while (next_type >= 0) {
        if (*count == capacity) {
            /* Cannot overflow: GLib granted capacity * sizeof(nal_unit_t) bytes before, and
               refuses a product that does not fit a gsize. */
            capacity = capacity ? capacity * 2 : 16;
            nal_unit_t *larger = g_try_realloc_n(*units, capacity, sizeof(*larger));
            if (!larger) {
                g_clear_pointer(units, g_free);
                *count = 0;
                return FALSE;
            }
            *units = larger;
        }
        next_type = take_nal_unit(format, buf, buflen, next_type, &nal_offset, &sc_len,
                                  &(*units)[(*count)++]);
    }
    return TRUE;
}

/* TRUE when a buffer on its way downstream holds a slice with data in it. Headers,
 * delimiters, SEI and a slice header on its own say nothing about the camera. */
gboolean buffer_has_picture(enum uvc_frame_format format, GstBuffer *buffer) {
    GstMapInfo map;
    gsize offset = 0;
    gsize prefix = 0;
    gboolean found = FALSE;

    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) return FALSE;

    int type = find_nal_unit(format, map.data, map.size, 0, 1, &offset, &prefix);
    while (type >= 0 && !found) {
        nal_unit_t unit = { .type = type, .ptr = map.data + offset };
        gsize start = offset;
        gsize unit_prefix = prefix;

        type = find_nal_unit(format, map.data, map.size, offset + prefix, 1,
                             &offset, &prefix);
        unit.len = ((type >= 0) ? offset : map.size) - start;
        found = nal_is_slice(unit.type) &&
                unit_has_payload(&unit, unit_prefix,
                                  (format == UVC_FRAME_FORMAT_H265) ? 2 : 1);
    }
    gst_buffer_unmap(buffer, &map);
    return found;
}

static gboolean nal_is_parameter_set(nal_unit_type_t type) {
    return type == UNIT_VPS || type == UNIT_SPS || type == UNIT_PPS;
}

/* Offset of the NAL header byte inside a parsed unit. take_nal_unit() always
 * puts unit->ptr on the first byte of the Annex-B start code, so the header sits
 * just past it: 3 bytes in for 00 00 01, 4 for 00 00 00 01. */
static gsize nal_header_offset(const nal_unit_t *unit) {
    return (unit->len >= 3 && unit->ptr[2] == 0x01) ? 3 : 4;
}

/* TRUE when this slice NAL opens a new picture - the AU boundary signal used
 * when the device emits no Access Unit Delimiter.
 *
 * H.264 slice headers start with first_mb_in_slice, H.265 slice segment headers
 * with first_slice_segment_in_pic_flag; either way the "this is the first slice"
 * condition is carried by the very first bit of the slice payload. An exp-Golomb
 * ue(v) of 0 is coded as the single bit `1`, and the H.265 flag is a raw u(1), so
 * both reduce to "the top bit of the first payload byte is set" - no bit reader
 * needed. Emulation prevention cannot disturb that byte either: a 0x03 is only
 * inserted after two 0x00 bytes, and the NAL header immediately preceding it is
 * non-zero for every slice NAL. */
static gboolean nal_opens_new_picture(enum uvc_frame_format format,
                                      const nal_unit_t *unit) {
    gsize payload = nal_header_offset(unit) +
                    ((format == UVC_FRAME_FORMAT_H265) ? 2 : 1);
    if (unit->len <= payload) return FALSE;
    return (unit->ptr[payload] & 0x80) != 0;
}

/* Partition `units` into access units, writing the index of each AU's first unit
 * into `starts` and returning the number of AUs found. AU k spans
 * [starts[k], starts[k+1]), the last one running to `count`.
 *
 * Two boundary signals, in priority order:
 *   AUD present  the delimiter IS the first NAL of its access unit, so it is an
 *                exact boundary - no heuristic involved.
 *   AUD absent   the standard fallback: a slice that opens a new picture ends the
 *                AU that already holds one. Any non-VCL run immediately before
 *                that slice (SEI, parameter sets) belongs to the NEW access unit,
 *                so the cut is placed at the head of that run, not at the slice.
 *
 * A device that emits neither an AUD nor a decodable first-slice bit simply never
 * splits, which degrades to the whole delivery as one AU - the same grouping a
 * single-picture frame gets, and never a mid-picture cut. */
gsize split_access_units(enum uvc_frame_format format,
                         const nal_unit_t *units, gsize count,
                         gsize *starts, gsize max_starts) {
    gsize n = 0;
    gboolean au_has_slice = FALSE;
    gsize nonvcl_run = G_MAXSIZE;   /* first non-VCL NAL after the last slice */

    for (gsize i = 0; i < count; i++) {
        gboolean is_slice = nal_is_slice(units[i].type);
        gboolean boundary = TRUE;
        gsize at = i;

        if (n == 0) {
            at = 0;
        } else if (units[i].type == UNIT_AUD) {
            at = i;
        } else if (is_slice && au_has_slice && nal_opens_new_picture(format, &units[i])) {
            at = (nonvcl_run != G_MAXSIZE) ? nonvcl_run : i;
        } else {
            boundary = FALSE;
        }

        if (boundary) {
            if (n >= max_starts) {
                GST_WARNING("Access-unit count exceeds max=%" G_GSIZE_FORMAT
                            "; stored %" G_GSIZE_FORMAT " and merged the remainder "
                            "into the last one. Size the array with the NAL count.",
                            max_starts, n);
                break;
            }
            starts[n++] = at;
            au_has_slice = FALSE;
        }

        if (is_slice) {
            au_has_slice = TRUE;
            nonvcl_run = G_MAXSIZE;
        } else if (nonvcl_run == G_MAXSIZE) {
            nonvcl_run = i;
        }
    }

    return n;
}

/* Framing only: a legal header for the codec, something after it, and no start code cut
 * off at the end. Says nothing about the contents. Takes ONE unit from the scanner,
 * which has found the start code and read the type. Neither is checked here: a caller that
 * needs a VPS, SPS or PPS has to look at unit->type itself. */
gboolean parameter_set_is_complete(enum uvc_frame_format format, const nal_unit_t *unit) {
    const gsize prefix = nal_header_offset(unit);
    const gsize header = (format == UVC_FRAME_FORMAT_H265) ? 2 : 1;
    if (unit->len > SPSPPSBUFSZ || !unit_has_payload(unit, prefix, header)) return FALSE;

    const unsigned char *nal = unit->ptr + prefix;
    if ((nal[0] & 0x80) || (header == 2 && !(nal[1] & 0x07))) return FALSE;
    return memcmp(unit->ptr + unit->len - 3, "\0\0\1", 3) != 0;
}

/* TRUE for the same NAL unit. Its start code of three or four bytes and any zeros padding
 * it are framing, which a camera can change without changing the set. */
static gboolean same_set(const guint8 *a, gsize a_len, const guint8 *b, gsize b_len) {
    const guint8 *bytes[] = {a, b};
    gsize len[] = {a_len, b_len};
    for (guint i = 0; i < 2; i++) {
        if (!len[i]) return FALSE;  /* nothing saved yet */
        gsize prefix = bytes[i][2] == 1 ? 3 : 4;
        while (len[i] > prefix && !bytes[i][len[i] - 1]) len[i]--;
        bytes[i] += prefix;
        len[i] -= prefix;
    }
    return len[0] == len[1] && memcmp(bytes[0], bytes[1], len[0]) == 0;
}

/* One line per reason and session. File errors are reported by spspps_cache.c. */
enum header_issue { SET_OVERSIZED, SET_BROKEN, SETS_DIFFER, PICTURE_LOST };

static void warn_headers(GstLibuvcH264Src *self, enum header_issue issue, const char *what) {
    guint bit = 1u << issue;
    if (!(self->header_warnings & bit))
        GST_WARNING_OBJECT(self, "Stream headers: %s", what);
    self->header_warnings |= bit;
}

/* One delivery's copy of the pending update. wire has every usable set in full, because a
 * camera may send several of one type, where the update keeps the latest. */
typedef struct {
    GstLibuvcHeaderUpdate update;
    GByteArray *wire;
} HeaderStage;

static GstLibuvcHeader *find_set(GstLibuvcHeaderUpdate *update, gint type) {
    for (guint i = 0; i < update->count; i++)
        if (update->set[i].type == type) return &update->set[i];
    return NULL;
}

/* A pending set as it came, with its padding. */
static void append_set(GByteArray *out, const GstLibuvcHeader *set) {
    g_byte_array_append(out, set->bytes, (guint)set->len);
    g_byte_array_set_size(out, out->len + (guint)set->padding);
    memset(out->data + out->len - set->padding, 0, set->padding);
}

static void stage_set(GstLibuvcH264Src *self, HeaderStage *stage, const nal_unit_t *unit) {
    GstLibuvcHeaderUpdate *update = &stage->update;

    /* A NAL unit never ends in a zero byte, so zeros behind it are padding and do not count
     * toward the limit. The type byte of a set is not zero: this stops there at the latest. */
    nal_unit_t bare = *unit;
    while (!bare.ptr[bare.len - 1]) bare.len--;

    /* Padding has no limit of its own, so keep all of wire below what a delivery can have. */
    gboolean fits = unit->len <= (gsize)G_MAXINT - stage->wire->len;
    if (!fits || !parameter_set_is_complete(self->frame_format, &bare)) {
        update->refused = TRUE;
        /* The reason goes by what came: zeros alone can be too many as well. */
        if (unit->len > SPSPPSBUFSZ)
            warn_headers(self, SET_OVERSIZED, "dropped an oversized parameter set");
        else
            warn_headers(self, SET_BROKEN, "dropped an incomplete parameter set");
        return;
    }

    GstLibuvcHeader *set = find_set(update, unit->type);
    if (set) {
        if (same_set(set->bytes, set->len, bare.ptr, bare.len)) return;
        warn_headers(self, SETS_DIFFER, "several different sets of one type, not saved");
        update->mixed = TRUE;
        GstLibuvcHeader *last = &update->set[--update->count];
        memmove(set, set + 1, (gsize)(last - set) * sizeof(*set));
    }
    set = &update->set[update->count++];
    set->type = unit->type;
    set->len = bare.len;
    set->padding = unit->len - bare.len;
    memcpy(set->bytes, bare.ptr, bare.len);
    g_byte_array_append(stage->wire, unit->ptr, (guint)unit->len);
}

static unsigned char *saved_set(GstLibuvcH264Src *self, gint type, gint **length) {
    switch (type) {
        case UNIT_VPS: *length = &self->vps_length; return self->vps;
        case UNIT_SPS: *length = &self->sps_length; return self->sps;
        default:       *length = &self->pps_length; return self->pps;
    }
}

static gboolean update_is_saved(GstLibuvcH264Src *self, const GstLibuvcHeaderUpdate *update) {
    for (guint i = 0; i < update->count; i++) {
        const GstLibuvcHeader *set = &update->set[i];
        gint *length;
        const unsigned char *bytes = saved_set(self, set->type, &length);
        if (!same_set(bytes, (gsize)*length, set->bytes, set->len)) return FALSE;
    }
    return TRUE;
}

/* TRUE for an IDR that the camera made at its last picture size: until the deadline that is
 * any without the camera's own header, or with one that it sends at another size. */
static gboolean is_leftover(GstLibuvcH264Src *self, GstLibuvcHeaderUpdate *update) {
    if (self->had_idr || g_get_monotonic_time() >= self->resize_deadline) return FALSE;

    const GstLibuvcHeader *sps = find_set(update, UNIT_SPS);
    if (!sps) return TRUE;
    gsize count;
    const uvc_quirk_header_t *own = uvc_quirks_own_headers(self->negotiated_vid,
                                                           self->negotiated_pid, &count);
    for (gsize i = 0; i < count; i++)
        if ((own[i].width != self->negotiated_width || own[i].height != self->negotiated_height) &&
            same_set(own[i].sps, own[i].sps_length, sps->bytes, sps->len))
            return TRUE;
    return FALSE;
}

/* Longest hold after a lost picture. Long enough for a camera with a key picture every two
 * seconds, and below the three seconds without a picture that cerastream calls a stall. */
#define LOSS_HOLD_MS 2500

enum picture_kind { PICTURE_OTHER, PICTURE_KEY, PICTURE_LEADING };

/* A key picture needs none from before it: an H.264 IDR, or an H.265 IRAP picture (BLA, IDR
 * and CRA, 16 to 21). RASL pictures (8 and 9) follow one but also need some from before it. */
static enum picture_kind picture_kind(enum uvc_frame_format format, const nal_unit_t *slice) {
    if (format != UVC_FRAME_FORMAT_H265)
        return slice->type == UNIT_FRAME_IDR ? PICTURE_KEY : PICTURE_OTHER;
    const int type = (slice->ptr[nal_header_offset(slice)] >> 1) & 0x3F;
    if (type >= 16 && type <= 21) return PICTURE_KEY;
    return type == 8 || type == 9 ? PICTURE_LEADING : PICTURE_OTHER;
}

/* A picture is missing, so those after it can be broken until the next key picture. A camera
 * may never send one: a loss during a hold does not extend it, and after one that ran out
 * the next needs a key picture first. */
static void hold_after_loss(GstLibuvcH264Src *self) {
    if (!self->had_idr || self->hold_deadline || self->hold_expired) return;
    self->hold_deadline = g_get_monotonic_time() + LOSS_HOLD_MS * G_TIME_SPAN_MILLISECOND;
    GST_INFO_OBJECT(self, "Lost a picture, waiting for the next key picture");
}

/* TRUE for a picture that must not go out because it can depend on a lost one. */
static gboolean hold_back(GstLibuvcH264Src *self, enum picture_kind kind) {
    if (kind == PICTURE_KEY) return FALSE;
    if (self->hold_deadline && g_get_monotonic_time() >= self->hold_deadline) {
        self->hold_deadline = 0;
        self->hold_expired = TRUE;
        GST_WARNING_OBJECT(self, "No key picture within %d ms of a lost picture, going on "
                           "without one", LOSS_HOLD_MS);
    }
    if (!self->hold_deadline && !(self->skip_leading && kind == PICTURE_LEADING)) return FALSE;
    g_atomic_int_set(&self->pictures_held, TRUE);
    return TRUE;
}

/* A key picture went out: everything after it can be shown again. */
static void end_hold(GstLibuvcH264Src *self) {
    self->skip_leading = self->hold_deadline || self->hold_expired;
    self->hold_deadline = 0;
    self->hold_expired = FALSE;
}

typedef enum {
    SETS_NONE,
    SETS_REPEATED,  /* the saved ones again, without an IDR: owed to the next IDR */
    SETS_SAVED,     /* the saved ones go in front */
    SETS_WIRE,      /* what the camera sent goes in front, and the saved ones are outdated */
    SETS_REPLACE    /* a whole update goes in front of an IDR and replaces the saved ones */
} SetsAction;

typedef struct {
    SetsAction action;
    const guint8 *bytes;
    gsize len;
    GByteArray *sets; /* the saved or new ones, in the order that a decoder needs */
} HeaderPrefix;

/* Choose what goes in front of a picture, from the sets that came before its first slice.
 * This changes nothing yet: the picture can still be lost. Saved sets never fill a gap in
 * an update, and are not used while the camera is known to have sent others. */
static void choose_prefix(GstLibuvcH264Src *self, HeaderStage *stage, gboolean has_idr,
                          HeaderPrefix *prefix) {
    GstLibuvcHeaderUpdate *update = &stage->update;
    /* VPS, SPS, PPS are numbered in the order that a decoder needs them. */
    const gint first = (self->frame_format == UVC_FRAME_FORMAT_H265) ? UNIT_VPS : UNIT_SPS;
    gboolean whole = !update->refused && !update->mixed;
    for (gint type = first; type <= UNIT_PPS; type++)
        whole = whole && find_set(update, type);

    gboolean other = update->mixed || self->saved_outdated || !update_is_saved(self, update);

    if (has_idr && whole)
        prefix->action = SETS_REPLACE;
    else if (update->count && other)
        prefix->action = SETS_WIRE;
    else if (has_idr && !other && (!self->had_idr || self->send_sps_pps || update->count))
        prefix->action = SETS_SAVED;
    else
        prefix->action = update->count ? SETS_REPEATED : SETS_NONE;

    g_byte_array_set_size(prefix->sets, 0);
    for (gint type = first; type <= UNIT_PPS; type++) {
        if (prefix->action == SETS_SAVED) {
            gint *length;
            const guint8 *bytes = saved_set(self, type, &length);
            g_byte_array_append(prefix->sets, bytes, (guint)*length);
        } else if (prefix->action == SETS_REPLACE) {
            append_set(prefix->sets, find_set(update, type));
        }
    }
    const GByteArray *out = prefix->action == SETS_WIRE ? stage->wire : prefix->sets;
    prefix->bytes = out->data;
    prefix->len = out->len;
}

/* The picture counts as published. TRUE if that changed the saved sets: they repeat before
 * every IDR, and writing the file each time would only wear out the flash (L10). They are
 * replaced all together, and without the zeros that pad them: in the file these would
 * become part of the next set's start code. */
static gboolean take_sets(GstLibuvcH264Src *self, const HeaderStage *stage, SetsAction action) {
    if (action == SETS_REPEATED) self->send_sps_pps = TRUE;
    if (action == SETS_WIRE) self->saved_outdated = TRUE;
    if (action == SETS_SAVED || action == SETS_REPLACE) self->send_sps_pps = FALSE;
    if (action != SETS_REPLACE) return FALSE;

    self->saved_outdated = FALSE;
    self->have_headers = TRUE;
    if (update_is_saved(self, &stage->update))
        return self->retry_save_at && g_get_monotonic_time() >= self->retry_save_at;
    for (guint i = 0; i < stage->update.count; i++) {
        const GstLibuvcHeader *set = &stage->update.set[i];
        gint *length;
        memcpy(saved_set(self, set->type, &length), set->bytes, set->len);
        *length = (gint)set->len;
    }
    return TRUE;
}

/* A short fill covers a buffer that cannot be mapped for writing. */
static gboolean append(GstBuffer *buffer, gsize *at, const guint8 *bytes, gsize len) {
    if (gst_buffer_fill(buffer, *at, bytes, len) != len) return FALSE;
    *at += len;
    return TRUE;
}

/* The units of one access unit without its parameter sets or end markers, with the prefix immediately
 * before the first slice and never at the head: an AUD, when present, must remain the very
 * first NAL. Returns NULL if any of it could not be copied. */
static GstBuffer *copy_access_unit(const nal_unit_t *units, gsize first, gsize slice, gsize end,
                                   gsize payload_len, const HeaderPrefix *prefix) {
    /* Cannot overflow: one delivery and the sets in front are each at most G_MAXINT bytes. */
    GstBuffer *buffer = gst_buffer_new_allocate(NULL, prefix->len + payload_len, NULL);
    gboolean copied = buffer != NULL;
    gsize at = 0;

    for (gsize i = first; copied && i < end; i++) {
        if (i == slice && prefix->len)
            copied = append(buffer, &at, prefix->bytes, prefix->len);
        if (copied && units[i].type != UNIT_END && !nal_is_parameter_set(units[i].type))
            copied = append(buffer, &at, units[i].ptr, units[i].len);
    }
    if (!copied) gst_clear_buffer(&buffer);
    return buffer;
}

typedef struct {
    GAsyncQueue *queue;
    guint64 generation;
    GstClockTime now;
    GstClockTime base;
    GstClockTime first_pts;
    GstClockTime duration;
    gsize published; /* pictures of this delivery so far */
} DeliveryTime;

/* Caller holds the object lock. FALSE from the start of a flush on, even after it has ended. */
static gboolean is_current(GstLibuvcH264Src *self, const DeliveryTime *time) {
    return time->queue == self->frame_queue && !g_atomic_int_get(&self->flushing);
}

/* Sample at arrival. A clock reset invalidates the reading; a flush cancels
   the delivery altogether, even if unlock_stop has already cleared flushing. */
static gboolean sample_clock(GstLibuvcH264Src *self, DeliveryTime *time) {
    for (;;) {
        GST_OBJECT_LOCK(self);
        if (!self->clock || g_atomic_int_get(&self->flushing) ||
            (time->queue && time->queue != self->frame_queue)) {
            GST_OBJECT_UNLOCK(self);
            return FALSE;
        }
        if (!time->queue)
            time->queue = g_async_queue_ref(self->frame_queue);
        time->generation = self->clock_generation;
        GstClock *clock = gst_object_ref(self->clock);
        GstClockTime base = self->base_time;
        GST_OBJECT_UNLOCK(self);

        GstClockTime now = gst_clock_get_time(clock);
        gst_object_unref(clock);
        if (base == G_MAXUINT64)
            base = gst_element_get_base_time(GST_ELEMENT(self));

        GST_OBJECT_LOCK(self);
        gboolean current = time->generation == self->clock_generation &&
                           time->queue == self->frame_queue;
        if (current)
            time->base = base;
        GST_OBJECT_UNLOCK(self);
        if (current) {
            time->now = now;
            return TRUE;
        }
    }
}

/* Plan the entire delivery once, so that its pictures stay together. The baseline moves
   only as each one is published, see publish(). */
static gboolean reserve_times(GstLibuvcH264Src *self, DeliveryTime *time, gsize pictures) {
    for (;;) {
        GST_OBJECT_LOCK(self);
        if (time->generation == self->clock_generation && time->queue == self->frame_queue)
            break;
        GST_OBJECT_UNLOCK(self);
        if (!sample_clock(self, time))
            return FALSE;
    }

    if (!pictures) {
        GST_OBJECT_UNLOCK(self);
        return TRUE;
    }

    /* Leave space for every sibling and the last picture's duration.
       The delivery is at most G_MAXINT bytes and the interval is a gint64,
       so subtracting both from the largest valid time cannot underflow. */
    time->duration = self->frame_interval > 0
                   ? (GstClockTime) self->frame_interval : GST_CLOCK_TIME_NONE;
    GstClockTime span = pictures - 1;
    GstClockTime latest = GST_CLOCK_TIME_NONE - 1 - span;
    if (GST_CLOCK_TIME_IS_VALID(time->duration))
        latest -= time->duration;

    const gchar *warning = NULL;
    gboolean have_previous = GST_CLOCK_TIME_IS_VALID(self->prev_pts);
    if (have_previous && self->prev_pts >= latest) {
        /* Not even the next tick can start this delivery in the old baseline. */
        time->base = time->now;
        time->first_pts = 0;
        warning = "picture timestamp range exhausted; reset clock baseline";
    } else if (time->now < time->base) {
        time->first_pts = have_previous ? self->prev_pts + 1 : 0;
        warning = "clock earlier than base time; clamped picture timestamp";
    } else {
        time->first_pts = time->now - time->base;
        if (have_previous && time->first_pts <= self->prev_pts) {
            time->first_pts = self->prev_pts + 1;
            warning = "non-monotonic running-time "
                      "(clock swap/relatch/reconnect?); clamped PTS to prev_pts + 1";
        } else if (time->first_pts > latest) {
            time->first_pts = latest;
            warning = "picture timestamps exceed clock range; clamped delivery";
        }
    }
    GST_OBJECT_UNLOCK(self);

    if (warning)
        GST_WARNING_OBJECT(self, "%s", warning);
    return TRUE;
}

/* Put one finished access unit on the queue. Everything it changes is taken over in one
 * step under the lock, and nothing is if a flush has come first: then it returns FALSE. A
 * flush after that step discards the picture like any other that is still queued. */
static gboolean publish(GstLibuvcH264Src *self, DeliveryTime *time, const HeaderStage *stage,
                        GstBuffer *buffer, gboolean has_slice, gboolean has_idr,
                        SetsAction action, gboolean *save) {
    GstClockTime timestamp = time->first_pts + time->published;
    if (has_slice) {
        /* DTS == PTS: DJI/UVC H.264/H.265 has no B-frames */
        GST_BUFFER_PTS(buffer) = timestamp;
        GST_BUFFER_DTS(buffer) = timestamp;
        GST_BUFFER_DURATION(buffer) = time->duration;
        GST_LOG_OBJECT(self, "PTS %" GST_TIME_FORMAT, GST_TIME_ARGS(timestamp));
    }

    GST_OBJECT_LOCK(self);
    gboolean current = is_current(self, time);
    if (current) {
        // Monotonic access-unit counter so downstream can detect drops.
        GST_BUFFER_OFFSET(buffer) = self->frame_offset++;
        GST_BUFFER_OFFSET_END(buffer) = self->frame_offset;
        if (has_idr) self->had_idr = TRUE;
        /* After a clock reset the rest of the delivery keeps its times but must not set
           the new baseline. */
        if (has_slice && time->generation == self->clock_generation) {
            self->base_time = time->base;
            self->prev_pts = timestamp;
        }
        *save |= take_sets(self, stage, action);
    }
    GST_OBJECT_UNLOCK(self);

    if (!current) {
        gst_buffer_unref(buffer);
        return FALSE;
    }
    if (has_slice) time->published++;
    g_async_queue_push(time->queue, buffer);
    return TRUE;
}

/* Framerate-mismatch behavior (harden-v2 Task 9; Oracle Option B).
 *
 * The negotiated framerate (caps 1/fps, used for DURATION and the live-source
 * latency report) is only a nominal contract with downstream. The device's real
 * delivery cadence routinely differs from it: a "30 fps" camera may settle at
 * ~24 fps, run jittery, or stall and burst. This element does NOT coerce the
 * nominal cadence onto a non-conforming device. The policy is:
 *
 *   - PTS is stamped from the real running-time the frame arrived at
 *     (ts = gst_clock_get_time(clock) - base_time, computed above), regardless
 *     of the negotiated fps. A slow/fast/jittery device is reflected faithfully
 *     in the timestamps instead of being snapped onto an idealized grid.
 *   - DURATION stays the constant caps-derived 1/fps. It is a nominal hint, not
 *     a measurement of the real inter-arrival delta, so it never tracks the
 *     mismatched rate.
 *   - The element never renegotiates caps and never drops or duplicates frames
 *     to force the nominal cadence. Every delivered frame is forwarded exactly
 *     once with a strictly monotonic GST_BUFFER_OFFSET, so downstream can still
 *     detect real drops on the wire. Only a picture that cannot be shown is left
 *     out: before the first IDR, or after a lost one (see hold_back()).
 *
 * Rationale: downstream (h264parse/mux/srt) wants honest arrival timing far more
 * than a synthetic constant rate; rewriting PTS onto the nominal grid is what
 * caused the historical skip/stall artifacts. Regression-guarded by
 * tests/test_framerate_mismatch.c (and tests/test_pts_drift.c). */
gchar loss_notice;

void frame_callback(uvc_frame_t *frame, void *ptr) {
    GstLibuvcH264Src *self = (GstLibuvcH264Src *)ptr;

    /* libuvc's lost-stream notice. This thread must not call libuvc, so it only goes
       on the queue, behind the pictures delivered before it; a flush drops it. */
    if (!frame) {
        GST_OBJECT_LOCK(self);
        GAsyncQueue *queue = g_async_queue_ref(self->frame_queue);
        GST_OBJECT_UNLOCK(self);
        g_async_queue_push(queue, LOSS_NOTICE);
        g_async_queue_unref(queue);
        return;
    }

    if (!frame->data || frame->data_bytes <= 0) {
        GST_WARNING_OBJECT(self, "Empty or invalid frame received.");
        return;
    }

    /* data_bytes is a size_t; a frame larger than INT_MAX would historically
       truncate to a negative int length and be silently dropped. Such a frame
       is corrupt/absurd, so reject it explicitly up front (L4). */
    if (frame->data_bytes > (gsize)G_MAXINT) {
        GST_WARNING_OBJECT(self, "Dropping oversized frame (%" G_GSIZE_FORMAT
                           " bytes; exceeds G_MAXINT).", (gsize)frame->data_bytes);
        return;
    }

    unsigned char* data = frame->data;
    gsize data_bytes = frame->data_bytes;
    gboolean save = FALSE;

    DeliveryTime time = {0};
    if (!sample_clock(self, &time)) {
        if (time.queue)
            g_async_queue_unref(time.queue);
        return;
    }
    gboolean reserved = FALSE;

    /* A missing delivery may have held sets too, so what came before it is incomplete. */
    HeaderStage stage = { .wire = g_byte_array_new() };
    HeaderPrefix prefix = { .sets = g_byte_array_new() };
    GST_OBJECT_LOCK(self);
    const gboolean gap = frame->sequence - self->last_sequence > 1;
    if (gap) clear_header_update(&self->pending);
    stage.update = self->pending;
    GST_OBJECT_UNLOCK(self);
    if (gap) hold_after_loss(self);
    for (guint i = 0; i < stage.update.count; i++)
        append_set(stage.wire, &stage.update.set[i]);

    /* The array grows with the frame, so a multi-slice one (4K can carry well over
       a dozen slices) delivers every slice instead of dropping units past a fixed
       cap (L2). Without memory for it, the frame counts as a missing delivery. */
    nal_unit_t *units;
    gsize c;
    if (!collect_nal_units(self->frame_format, data, data_bytes, &units, &c)) {
        GST_WARNING_OBJECT(self, "Dropping a frame, no memory to list its NAL units.");
        clear_header_update(&stage.update);
    } else {
        self->last_sequence = frame->sequence;
    }

    /* ONE GstBuffer per ACCESS UNIT, never per NAL. The pad template advertises
       alignment=au, and every downstream consumer that trusts it (h264parse, the
       V4L2/MPP decoders) mis-frames a picture whose slices arrive as separate
       buffers. Single-slice 1080p is unaffected - its access unit is one slice,
       so the emitted bytes are identical to the per-NAL path - but a multi-slice
       or 4K picture used to be split across a dozen buffers all claiming to be
       whole access units. */
    gsize *au_starts = g_new(gsize, c ? c : 1);
    gsize au_count = split_access_units(self->frame_format, units, c, au_starts, c);

    /* Extra zeros before the first start code are padding, not part of a lost slice. */
    const unsigned char *lead = data;
    while (c && lead < units[0].ptr && *lead == 0) lead++;

    for (gsize a = 0; a < au_count; a++) {
        gsize first = au_starts[a];
        gsize end = (a + 1 < au_count) ? au_starts[a + 1] : c;

        /* Stage the parameter sets that came before the first slice and measure what is
           left to forward. Later ones belong to the next picture. */
        gboolean has_idr = FALSE;
        gsize slice = end;
        gsize payload_len = 0;
        for (gsize i = first; i < end; i++) {
            nal_unit_t *unit = &units[i];
            if (unit->type == UNIT_END) continue;
            if (nal_is_parameter_set(unit->type)) {
                if (slice == end) stage_set(self, &stage, unit);
                continue;
            }
            if (unit->type == UNIT_FRAME_IDR) has_idr = TRUE;
            if (slice == end && nal_is_slice(unit->type)) slice = i;
            payload_len += unit->len;
        }
        gboolean has_slice = slice < end;

        /* A cut in a slice or its start code can leave slice data before the first
           complete unit. Still accept a real picture start after leading junk. */
        const gboolean missing_first = first == 0 && lead < units[0].ptr && has_slice &&
            !nal_opens_new_picture(self->frame_format, &units[slice]);
        if (missing_first) hold_after_loss(self);

        /* Not a keyframe of this stream, so the gate below stays shut and its sets go too. */
        if (has_idr && is_leftover(self, &stage.update)) {
            GST_INFO_OBJECT(self, "Dropped a keyframe of the camera's last picture size");
            has_idr = FALSE;
            clear_header_update(&stage.update);
            g_byte_array_set_size(stage.wire, 0);
        }

        /* Drop everything ahead of the first keyframe so downstream never sees an
           undecodable leading fragment, and drop an AU that carried nothing but
           parameter sets. Its sets stay pending. After a loss the same goes for
           what comes before the next key picture. */
        const enum picture_kind kind =
            has_slice ? picture_kind(self->frame_format, &units[slice]) : PICTURE_OTHER;
        GstBuffer *buffer = NULL;
        if (!missing_first && (self->had_idr || has_idr) && payload_len > 0 &&
            !hold_back(self, kind)) {
            prefix.action = SETS_NONE;
            prefix.len = 0;
            if (has_slice) choose_prefix(self, &stage, has_idr, &prefix);
            buffer = copy_access_unit(units, first, slice, end, payload_len, &prefix);
            if (!buffer) warn_headers(self, PICTURE_LOST, "could not copy a picture, dropped it");
        }

        if (buffer && !reserved) {
            /* From the first forwarded AU onward the IDR gate is open.
               Count each later picture once, regardless of slice count. */
            gsize pictures = has_slice;
            for (gsize b = a + 1; b < au_count; b++) {
                gsize limit = b + 1 < au_count ? au_starts[b + 1] : c;
                for (gsize i = au_starts[b]; i < limit; i++) {
                    if (nal_is_slice(units[i].type)) {
                        pictures++;
                        break;
                    }
                }
            }
            if (!reserve_times(self, &time, pictures)) {
                gst_buffer_unref(buffer);
                break;
            }
            reserved = TRUE;
        }
        if (buffer) {
            if (!publish(self, &time, &stage, buffer, has_slice, has_idr, prefix.action, &save))
                break;
            if (kind == PICTURE_KEY) end_hold(self);
            if (has_slice) {
                clear_header_update(&stage.update);
                g_byte_array_set_size(stage.wire, 0);
            }
        }

        for (gsize i = slice; i < end; i++)
            if (nal_is_parameter_set(units[i].type)) stage_set(self, &stage, &units[i]);
    }

    GST_OBJECT_LOCK(self);
    if (is_current(self, &time))
        self->pending = stage.update;
    GST_OBJECT_UNLOCK(self);

    g_byte_array_unref(stage.wire);
    g_byte_array_unref(prefix.sets);
    g_async_queue_unref(time.queue);
    g_free(au_starts);
    g_free(units);

    if (save) {
        /* store_spspps() runs on the libuvc callback thread; self->index is a
         * gchar* that set_property(PROP_INDEX) can g_free()/replace on the app
         * thread. Snapshot the cache key once under GST_OBJECT_LOCK here, then
         * write the cache off the immutable copy with the lock released. */
        spspps_key_t key;
        spspps_key_snapshot(self, &key);
        store_spspps(self, &key);
    }
}
