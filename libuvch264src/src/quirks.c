#include "quirks.h"
#include "gstlibuvch264src_internal.h" // IWYU pragma: keep

static const uvc_quirk_entry_t *quirks_find_row(const uvc_quirk_entry_t *table,
                                                gsize n, guint16 vid,
                                                guint16 pid) {
    if (table == NULL) {
        return NULL;
    }
    for (gsize i = 0; i < n; i++) {
        if (table[i].vid == vid && table[i].pid == pid) {
            return &table[i];
        }
    }
    return NULL;
}

guint32 quirks_lookup_in(const uvc_quirk_entry_t *table, gsize n,
                         guint16 vid, guint16 pid) {
    const uvc_quirk_entry_t *row = quirks_find_row(table, n, vid, pid);
    return row != NULL ? row->flags : 0;
}

void quirks_limits_in(const uvc_quirk_entry_t *table, gsize n,
                      guint16 vid, guint16 pid, uvc_quirk_limits_t *out) {
    g_return_if_fail(out != NULL);

    out->flags = 0;
    out->max_pixel_rate = 0;
    out->min_start_size = 0;

    const uvc_quirk_entry_t *row = quirks_find_row(table, n, vid, pid);
    if (row == NULL) {
        return;
    }

    out->flags = row->flags;
    out->min_start_size = row->min_start_size;
    /* Resolving the flag HERE is what lets every caller test max_pixel_rate
     * alone; a row that carries a rate without the flag imposes no cap. */
    if (row->flags & QUIRK_MAX_PIXEL_RATE) {
        out->max_pixel_rate = row->max_pixel_rate;
    }
}

gboolean uvc_quirk_mode_selectable(const uvc_quirk_limits_t *limits,
                                   guint width, guint height, guint fps) {
    if (limits == NULL || limits->max_pixel_rate == 0) {
        return TRUE;
    }
    /* 64-bit product: 4K@60 alone is 497 664 000, and a future 8K row would
     * overflow 32 bits outright. */
    guint64 rate = (guint64) width * (guint64) height * (guint64) fps;
    return rate <= limits->max_pixel_rate;
}

guint uvc_quirk_max_fps(const uvc_quirk_limits_t *limits,
                        guint width, guint height) {
    if (limits == NULL || limits->max_pixel_rate == 0) {
        return G_MAXUINT;
    }
    guint64 pixels = (guint64) width * (guint64) height;
    if (pixels == 0) {
        return G_MAXUINT;
    }
    guint64 max_fps = limits->max_pixel_rate / pixels;
    return max_fps > G_MAXUINT ? G_MAXUINT : (guint) max_fps;
}

/* ---------------------------------------------------------------------------
 * Built-in H.264 headers.
 *
 * A UVC camera does not have to send its SPS and PPS when a stream starts. When it
 * sends none, the source can only put a stored header in front of the first IDR, and
 * a header for another picture size makes the stream undecodable: a 1080p SPS in
 * front of 4K slices decodes as stripes, green on the board. A header for another
 * frame rate decodes, but its VUI timing tells whatever reads it instead of the caps,
 * such as a file replay, the wrong rate. So an entry applies only to its exact picture
 * size, and only to its exact frame rate unless it states none. Without an entry
 * nothing goes in front of the pictures until the camera sends its own sets.
 *
 * The DJI Osmo Action 4's 1080p30 SPS and PPS, taken over from upstream c4be3bb ("Replace
 * the default SPS with the one from an OA4"). High profile, level 5.2, 120x68 macroblocks
 * cropped to 1920x1080, VUI timing for 30 fps. As the only built-in header it used to go
 * in front of every size and rate; g_every_camera_headers says where it goes now.
 * --------------------------------------------------------------------------- */
static const guint8 dji_sps_1080[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0xF0, 0x04, 0x4F, 0xCB, 0x35,
    0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0xFA, 0x00, 0x00, 0x3A, 0x98, 0x03, 0xC7, 0x0C, 0xA8,
};
static const guint8 dji_pps[] = { 0x00, 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0xB0 };

/* DJI Osmo Pocket 3 (2ca3:0023), firmware 01.06.10.04: the camera's own SPS and PPS for
 * each of the 13 H.264 modes negotiation can open, byte for byte. Raw captures through
 * this element on the ROCK on 2026-12-21, 114 runs:
 *
 *   - The camera sends its SPS and PPS only in front of the IDR after an encoder restart
 *     (idr_pic_id 0): on every change of size or rate, and after a replug or a power
 *     cycle. Opened again in the mode it already ran, it sent none in 66 of 66 reopens,
 *     with or without a stop request on its endpoint.
 *   - Each mode has one SPS, the same in both passes, after every transition, a replug
 *     and a power cycle. High profile, level 5.2 in every mode, no HRD. The SPS of one
 *     size differ only in VUI time_scale: 60000, 50000 and 48000 for 30, 25 and 24 fps.
 *     All 13 share one PPS, and it and the 1080p30 SPS are the Osmo Action 4's.
 *     An earlier capture (firmware not read) sent the same 4K and 1080p bytes at 30 fps.
 *   - On the ROCK's hardware decoder the 1080p header in front of 4K pictures shows
 *     green; the camera's own 4K header decodes them correctly.
 *
 * Each entry names the capture and the access unit (zero-based picture, byte offset of
 * the SPS start code) where the camera sent it; tests/corpus/pocket3 holds each set with
 * the first 64 bytes of the IDR behind it. 4K at 60, 50 and 48 fps is removed by the
 * pixel-rate cap below and has no entry. A mode the camera does not offer gets what any
 * camera gets there. Another firmware may send other bytes: its own sets after a mode change
 * still win, but a same-mode reopen would get these. Add an entry only from the camera's
 * own bytes, captured after a mode change. */
static const guint8 pocket3_sps_1280x720_30[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0xA0, 0x0B, 0x74, 0xD4, 0x04,
    0x04, 0x05, 0x00, 0x00, 0x03, 0x03, 0xE8, 0x00, 0x00, 0xEA, 0x60, 0x0F, 0x1C, 0x32, 0xA0,
};
static const guint8 pocket3_sps_1280x720_25[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0xA0, 0x0B, 0x74, 0xD4, 0x04,
    0x04, 0x05, 0x00, 0x00, 0x03, 0x03, 0xE8, 0x00, 0x00, 0xC3, 0x50, 0x0F, 0x1C, 0x32, 0xA0,
};
static const guint8 pocket3_sps_1920x1080_25[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0xF0, 0x04, 0x4F, 0xCB, 0x35,
    0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0xFA, 0x00, 0x00, 0x30, 0xD4, 0x03, 0xC7, 0x0C, 0xA8,
};
static const guint8 pocket3_sps_1920x1080_24[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0xF0, 0x04, 0x4F, 0xCB, 0x35,
    0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0xFA, 0x00, 0x00, 0x2E, 0xE0, 0x03, 0xC7, 0x0C, 0xA8,
};
static const guint8 pocket3_sps_720x1280_30[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x01, 0x68, 0x14, 0x34, 0xD4, 0x04,
    0x04, 0x05, 0x00, 0x00, 0x03, 0x03, 0xE8, 0x00, 0x00, 0xEA, 0x60, 0x0F, 0x1C, 0x32, 0xA0,
};
static const guint8 pocket3_sps_720x1280_25[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x01, 0x68, 0x14, 0x34, 0xD4, 0x04,
    0x04, 0x05, 0x00, 0x00, 0x03, 0x03, 0xE8, 0x00, 0x00, 0xC3, 0x50, 0x0F, 0x1C, 0x32, 0xA0,
};
static const guint8 pocket3_sps_1080x1920_30[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0x88, 0x07, 0x8F, 0x2F, 0x35,
    0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0xFA, 0x00, 0x00, 0x3A, 0x98, 0x03, 0xC7, 0x0C, 0xA8,
};
static const guint8 pocket3_sps_1080x1920_25[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0x88, 0x07, 0x8F, 0x2F, 0x35,
    0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0xFA, 0x00, 0x00, 0x30, 0xD4, 0x03, 0xC7, 0x0C, 0xA8,
};
static const guint8 pocket3_sps_1080x1920_24[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0x88, 0x07, 0x8F, 0x2F, 0x35,
    0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0xFA, 0x00, 0x00, 0x2E, 0xE0, 0x03, 0xC7, 0x0C, 0xA8,
};
static const guint8 pocket3_sps_3840x2160_30[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0x78, 0x00, 0x87, 0xD3, 0x50,
    0x10, 0x10, 0x14, 0x00, 0x00, 0x0F, 0xA0, 0x00, 0x03, 0xA9, 0x80, 0x3C, 0x70, 0xCA, 0x80,
};
static const guint8 pocket3_sps_3840x2160_25[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0x78, 0x00, 0x87, 0xD3, 0x50,
    0x10, 0x10, 0x14, 0x00, 0x00, 0x0F, 0xA0, 0x00, 0x03, 0x0D, 0x40, 0x3C, 0x70, 0xCA, 0x80,
};
static const guint8 pocket3_sps_3840x2160_24[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0x78, 0x00, 0x87, 0xD3, 0x50,
    0x10, 0x10, 0x14, 0x00, 0x00, 0x0F, 0xA0, 0x00, 0x02, 0xEE, 0x00, 0x3C, 0x70, 0xCA, 0x80,
};

#define POCKET3_MODE(width, height, fps, sps) \
    { width, height, fps, 1, sps, sizeof sps, dji_pps, sizeof dji_pps }

static const uvc_quirk_header_t g_pocket3_headers[] = {
    /* m3h-1280x720-30-halt-a.h264, AU 1, byte 276517 */
    POCKET3_MODE(1280, 720, 30, pocket3_sps_1280x720_30),
    /* m3n-1280x720-25-nohalt-a.h264, AU 1, byte 51465 */
    POCKET3_MODE(1280, 720, 25, pocket3_sps_1280x720_25),
    /* m2-0720-nohalt-t0.h264, AU 8, byte 2089317: the Osmo Action 4's SPS */
    POCKET3_MODE(1920, 1080, 30, dji_sps_1080),
    /* m3n-1920x1080-25-nohalt-a.h264, AU 0, byte 0 */
    POCKET3_MODE(1920, 1080, 25, pocket3_sps_1920x1080_25),
    /* m3n-1920x1080-24-nohalt-a.h264, AU 8, byte 4092319 */
    POCKET3_MODE(1920, 1080, 24, pocket3_sps_1920x1080_24),
    /* m3n-720x1280-30-nohalt-a.h264, AU 0, byte 0 */
    POCKET3_MODE(720, 1280, 30, pocket3_sps_720x1280_30),
    /* m3n-720x1280-25-nohalt-a.h264, AU 0, byte 0 */
    POCKET3_MODE(720, 1280, 25, pocket3_sps_720x1280_25),
    /* m3n-1080x1920-30-nohalt-a.h264, AU 0, byte 0 */
    POCKET3_MODE(1080, 1920, 30, pocket3_sps_1080x1920_30),
    /* m3n-1080x1920-25-nohalt-a.h264, AU 0, byte 0 */
    POCKET3_MODE(1080, 1920, 25, pocket3_sps_1080x1920_25),
    /* m3n-1080x1920-24-nohalt-a.h264, AU 9, byte 1273532 */
    POCKET3_MODE(1080, 1920, 24, pocket3_sps_1080x1920_24),
    /* m3n-3840x2160-30-nohalt-a.h264, AU 0, byte 0 */
    POCKET3_MODE(3840, 2160, 30, pocket3_sps_3840x2160_30),
    /* m3n-3840x2160-25-nohalt-a.h264, AU 9, byte 537129 */
    POCKET3_MODE(3840, 2160, 25, pocket3_sps_3840x2160_25),
    /* m3n-3840x2160-24-nohalt-a.h264, AU 10, byte 551417 */
    POCKET3_MODE(3840, 2160, 24, pocket3_sps_3840x2160_24),
};

#undef POCKET3_MODE

/* Made by hand, not captured: dji_sps_1080 without its frame rate, for the rates nobody has a
 * capture of. timing_info_present_flag is 0 and the 65 bits it announced (num_units_in_tick,
 * time_scale, fixed_frame_rate_flag) are gone; every other bit is the same, so it decodes the
 * same pictures, and a reader takes the rate from the caps or the timestamps. It is the one
 * exception to using only a camera's own bytes. Do not add another. */
static const guint8 no_rate_sps_1080[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x34, 0xAC, 0x4D, 0x00, 0xF0, 0x04, 0x4F, 0xCB, 0x35,
    0x01, 0x01, 0x01, 0x07, 0x8E, 0x19, 0x50,
};

/* Every camera at 1920x1080 whose own row has no entry for the rate, the Pocket 3 included. The
 * bytes are DJI's: they fit a camera that encodes with the same settings. The first match
 * counts, so the entry for any other rate stays last. */
static const uvc_quirk_header_t g_every_camera_headers[] = {
    { 1920, 1080, 30, 1, dji_sps_1080, sizeof dji_sps_1080, dji_pps, sizeof dji_pps },
    { 1920, 1080, 25, 1, pocket3_sps_1920x1080_25, sizeof pocket3_sps_1920x1080_25,
      dji_pps, sizeof dji_pps },
    { 1920, 1080, 24, 1, pocket3_sps_1920x1080_24, sizeof pocket3_sps_1920x1080_24,
      dji_pps, sizeof dji_pps },
    { 1920, 1080, 0, 0, no_rate_sps_1080, sizeof no_rate_sps_1080, dji_pps, sizeof dji_pps },
};

/* Production quirk table. One row per device that needs a device-specific limit
 * or built-in header, each citing the device and the evidence. Probe retry policy
 * is universal and lives in negotiate(); this table only constrains modes and
 * supplies headers for matched devices.
 *
 * ---------------------------------------------------------------------------
 * DJI Osmo Pocket 3 (2ca3:0023) - advertises H.264 modes it cannot deliver.
 *
 * Its H.264 descriptor offers 3840x2160 at 60/50/48/30/25/24 fps. The 60/50/48
 * rates are PHANTOM for the shipping path: advertised, but not a safe deliverable
 * ladder. The descriptor really does carry dwFrameInterval
 * 166666/200000/208333 - verified byte-for-byte from a raw USB descriptor dump
 * on both the USB-A and USB-C ports, and independently by the kernel uvcvideo
 * parser. In the original 2026-07-30 failure, permissive caps selected 4K@60 BY
 * CONSTRUCTION and no frame arrived before the silence watchdog ended the stream.
 * The camera appears to advertise its RECORDING capability here; corroborating
 * that, its MJPEG descriptor for the same geometry lists only 30/25/24.
 *
 * The cap is 3840x2160x30 = 248 832 000 px/s, and it was first CONFIRMED on
 * hardware rather than inferred from the descriptor. Board 192.168.78.131,
 * 2026-07-30, plugin
 * .so deployed alone so the board's libuvc stayed at 4868e57 and this cap was
 * the only variable; two independent runs of
 * `num-buffers=300 ! video/x-h264,width=3840,height=2160,framerate=30/1`:
 *
 *   run 1  clean EOS, exit 0, 10.71 s, h264parse read 3840x2160 / high / 5.2
 *   run 2  exactly 300/300 access units counted at an identity probe, 10.79 s,
 *          same SPS-derived 3840x2160 / high / level 5.2 / 4:2:0
 *
 * Zero errors, zero RESOURCE/READ, no silence-watchdog disconnect on either
 * run. That is exactly the bar this table demands and nothing less: frames
 * ADVANCED for the full ~10.7 s window, at a resolution read out of the SPS
 * rather than the requested caps echoed back - a successful
 * uvc_start_streaming() proves nothing on this device.
 *
 * The value is 4K@30 EXACTLY, not the full 4K@60 descriptor range, and that is
 * what makes those runs conclusive rather than suggestive: negotiate() prefers
 * max area then max fps, so at 248 832 000 the surviving top mode is
 * 3840x2160@30 BY CONSTRUCTION and the capture cannot have silently measured
 * 4K@60 instead. Both runs logged `max pixel rate 248832000` and `quirk:
 * dropped 3 non-deliverable rate(s) at 3840x2160`, confirming 60/50/48 were
 * still excluded while the measured rate streamed.
 *
 * A same-day UNCAPPED run did deliver 600 access units at ~56 fps
 * (camera-compat.md S2 Step 5), so that historical evidence alone could not
 * authorize either deleting or raising the cap. The 2026-08-27 Rule C campaign
 * therefore re-tested the advertised 4K ladder under the recorded G1 retry
 * policy. Shipping-candidate after-smaller runs failed 45/45 at EACH of
 * 4K@60, 4K@50, and 4K@48 with `Unable to negotiate common caps` /
 * `not-negotiated`, zero access units, and no INVALID_MODE signal; the 4K@30
 * control passed 5/5. The harness recorded C2 at 248 832 000 as the highest
 * contiguous safe ceiling. This row is consequently a fresh drill result, not
 * merely the retained historical assumption.
 *
 * A scalar cap admits every advertised rate at or below it. To raise this ONE
 * number, a future campaign must therefore prove the candidate and every lower
 * advertised 4K mode with advancing frames, bounded access-unit counts, and
 * SPS-verified geometry; it may not skip over a failed lower mode. The literal
 * in tests/test_quirks.c is a deliberate tripwire and has to move with the row.
 *
 * Only pid 0023 needs a row. The camera also enumerates as 2ca3:0020, but that
 * is its RNDIS + mass-storage "connect to computer" mode with no UVC interface
 * at all, so it never reaches negotiation.
 *
 * The pixel-rate cap is separate from the stale-readback defect. libuvc's
 * uvc_probe_stream_ctrl() SET_CURs the requested control, GET_CURs it back, and
 * rejects a disagreement with UVC_ERROR_INVALID_MODE. The Osmo can answer the
 * first GET_CUR from its PREVIOUSLY committed mode, so a larger-mode transition
 * needs a second attempt.
 *
 * Measured on hardware (192.168.78.131, 2026-07-30), one probe vs two, same
 * binary otherwise:
 *
 *   1280x720@30  -> 1920x1080@30   1 probe: 3/3 FAIL    2 probes: 3/3 pass
 *   1920x1080@30 -> 3840x2160@60   1 probe: 20/20 FAIL  2 probes: 4/4 pass
 *   same mode again, or SMALLER    1 probe: pass        (readback already agrees)
 *
 * The failure is deterministic and direction-specific, not flaky: 23/23 on a
 * mode increase, 0 otherwise. The later Rule G drill tested the bounded
 * INVALID_MODE retry across every transition class and recorded G1 with zero
 * failures, so negotiate() now applies that retry to every device. No row flag
 * is needed; successful first probes still stop after one attempt.
 *
 * QUIRK_RESTARTS_ON_RESIZE: in the raw captures of 2026-12-21, 14 of 26 opens at another
 * size began with 1 to 11 pictures of a different one. From 4K to 720p that can be a 1080p
 * picture under the camera's own 1080p sets. All 26 then got the new size's sets from the
 * camera, 1.16 s after the start at the latest. Behind the new size's header the leftovers
 * made the ROCK's decoder time out and reset: after 13 of 21 size changes on 2026-12-23, and
 * after none of 46 opens at the same size.
 *
 * min_start_size: the camera states width x height x 0.3 bytes for a picture and for a
 * payload alike, 276480 at 720p and 622080 at 1080p, and sends some keyframes that are
 * larger. libuvc then cuts the picture at that size and hands it on as whole, with its
 * bottom missing until the next keyframe. In the raw captures of 2026-12-24 (ROCK 5B+, a
 * screen full of noise) 26 of 810 pictures were cut that way, at 720p all 15 keyframes after
 * the start. 2488320 is what the camera states at 4K, where none of 2157 recorded frames was
 * damaged. In a simulated camera raising both sizes gave whole pictures and raising one did
 * not. Confirmed on the camera the same day with a test program, not yet with this element:
 * it streamed in all five modes tried, and pictures above the stated size arrived whole at
 * 720p30 and 720p25, the largest 536570 bytes. At 1080p30 and 720x1280 none was above it. At
 * 720x1280@30 three larger ones arrived whole with 552960 for both instead. The camera answers
 * a probe for these sizes with its own, so the start does not ask first.
 * --------------------------------------------------------------------------- */
static const uvc_quirk_entry_t g_uvc_quirk_table[] = {
    { 0x2ca3, 0x0023, QUIRK_MAX_PIXEL_RATE | QUIRK_RESTARTS_ON_RESIZE, 248832000u,
      g_pocket3_headers, G_N_ELEMENTS(g_pocket3_headers), 2488320u },
};

#ifdef LIBUVCH264SRC_TESTING
/* Test override (A14). NULL restores the production table above. Compiled only
 * into the test targets that define LIBUVCH264SRC_TESTING. */
static const uvc_quirk_entry_t *g_quirk_test_table = NULL;
static gsize g_quirk_test_table_len = 0;

void uvc_quirks_set_test_table(const uvc_quirk_entry_t *table, gsize n) {
    g_quirk_test_table = table;
    g_quirk_test_table_len = n;
}
#endif

static const uvc_quirk_entry_t *quirks_active_table(gsize *n) {
#ifdef LIBUVCH264SRC_TESTING
    if (g_quirk_test_table != NULL) {
        *n = g_quirk_test_table_len;
        return g_quirk_test_table;
    }
#endif
    *n = G_N_ELEMENTS(g_uvc_quirk_table);
    return g_uvc_quirk_table;
}

void uvc_quirks_limits(guint16 vid, guint16 pid, uvc_quirk_limits_t *out) {
    g_return_if_fail(out != NULL);

    gsize n = 0;
    const uvc_quirk_entry_t *table = quirks_active_table(&n);

    quirks_limits_in(table, n, vid, pid, out);
    if (out->flags != 0) {
        GST_INFO("UVC quirk match for %04x:%04x -> flags 0x%08x, "
                 "max pixel rate %" G_GUINT64_FORMAT,
                 vid, pid, out->flags, out->max_pixel_rate);
    }
}

guint32 uvc_quirks_lookup(guint16 vid, guint16 pid) {
    uvc_quirk_limits_t limits = {0};
    uvc_quirks_limits(vid, pid, &limits);
    return limits.flags;
}

/* Both rates are reduced fractions, as caps hold them, so equal terms are equal rates. An
 * entry with rate_num 0 is for any rate. */
static const uvc_quirk_header_t *headers_find(const uvc_quirk_header_t *headers,
                                              gsize n, gint width, gint height,
                                              gint rate_num, gint rate_den) {
    for (gsize i = 0; i < n; i++) {
        if (headers[i].width == width && headers[i].height == height &&
            (headers[i].rate_num == 0 ||
             (headers[i].rate_num == rate_num && headers[i].rate_den == rate_den))) {
            return &headers[i];
        }
    }
    return NULL;
}

const uvc_quirk_header_t *quirks_builtin_header_in(const uvc_quirk_entry_t *table,
                                                   gsize n, guint16 vid, guint16 pid,
                                                   gint width, gint height,
                                                   gint rate_num, gint rate_den) {
    const uvc_quirk_entry_t *row = quirks_find_row(table, n, vid, pid);
    const uvc_quirk_header_t *own = row != NULL
        ? headers_find(row->h264_headers, row->h264_header_count, width, height,
                       rate_num, rate_den)
        : NULL;
    return own != NULL ? own
        : headers_find(g_every_camera_headers, G_N_ELEMENTS(g_every_camera_headers),
                       width, height, rate_num, rate_den);
}

const uvc_quirk_header_t *uvc_quirks_builtin_header(guint16 vid, guint16 pid,
                                                    gint width, gint height,
                                                    gint rate_num, gint rate_den) {
    gsize n = 0;
    const uvc_quirk_entry_t *table = quirks_active_table(&n);
    return quirks_builtin_header_in(table, n, vid, pid, width, height, rate_num, rate_den);
}

const uvc_quirk_header_t *uvc_quirks_own_headers(guint16 vid, guint16 pid, gsize *count) {
    gsize n = 0;
    const uvc_quirk_entry_t *table = quirks_active_table(&n);
    const uvc_quirk_entry_t *row = quirks_find_row(table, n, vid, pid);
    *count = row != NULL ? row->h264_header_count : 0;
    return row != NULL ? row->h264_headers : NULL;
}

/* The integer rate a caps fraction represents, rounded UP. A non-integral rate
 * (30000/1001) is judged by the rate it can peak at rather than by a truncation
 * that would let it slip under the cap. */
static guint quirks_fraction_fps(const GValue *fraction) {
    gint num = gst_value_get_fraction_numerator(fraction);
    gint den = gst_value_get_fraction_denominator(fraction);

    if (num <= 0 || den <= 0) {
        return 0;
    }
    return (guint)(((gint64)num + den - 1) / den);
}

gboolean uvc_quirks_may_exclude(const GstCaps *caps) {
    const GstStructure *s = gst_caps_get_structure(caps, 0);
    const GValue *rate = gst_structure_get_value(s, "framerate");
    gint width, height;
    if (!rate || !GST_VALUE_HOLDS_FRACTION(rate) ||
        !gst_structure_get_int(s, "width", &width) ||
        !gst_structure_get_int(s, "height", &height))
        return TRUE;

    gsize n = 0;
    const uvc_quirk_entry_t *table = quirks_active_table(&n);
    for (gsize i = 0; i < n; i++) {
        uvc_quirk_limits_t limits = {table[i].flags, table[i].max_pixel_rate};
        if ((limits.flags & QUIRK_MAX_PIXEL_RATE) &&
            quirks_fraction_fps(rate) > uvc_quirk_max_fps(&limits, (guint)width, (guint)height))
            return TRUE;
    }
    return FALSE;
}

/* Filter ONE mode's framerate field in place. FALSE means the mode has no
 * deliverable rate left and the caller must drop the structure. */
static gboolean quirks_filter_structure(const uvc_quirk_limits_t *limits,
                                        GstStructure *structure) {
    gint width = 0, height = 0;
    if (!gst_structure_get_int(structure, "width", &width)
        || !gst_structure_get_int(structure, "height", &height)) {
        /* No geometry means no pixel rate to judge it by, so it passes through
         * untouched rather than being guessed at. */
        return TRUE;
    }

    const GValue *rates = gst_structure_get_value(structure, "framerate");
    if (rates == NULL) {
        return TRUE;
    }

    if (GST_VALUE_HOLDS_FRACTION_RANGE(rates)) {
        /* A continuous-frame-interval descriptor advertises a whole RANGE, so
         * the cap clamps its top instead of removing entries. */
        guint cap = uvc_quirk_max_fps(limits, (guint)width, (guint)height);
        const GValue *min = gst_value_get_fraction_range_min(rates);
        const GValue *max = gst_value_get_fraction_range_max(rates);

        if (cap == G_MAXUINT || quirks_fraction_fps(max) <= cap) {
            return TRUE;
        }

        gint min_num = gst_value_get_fraction_numerator(min);
        gint min_den = gst_value_get_fraction_denominator(min);
        if (min_den <= 0 || quirks_fraction_fps(min) > cap) {
            GST_INFO("quirk: %dx%d dropped, its whole interval range exceeds "
                     "the cap", width, height);
            return FALSE;
        }

        /* Equal endpoints are one allowed rate, not a fraction range. */
        if (gst_util_fraction_compare(min_num, min_den, (gint)cap, 1) == 0) {
            GValue only = G_VALUE_INIT;
            g_value_init(&only, GST_TYPE_LIST);
            gst_value_list_append_value(&only, min);
            gst_structure_take_value(structure, "framerate", &only);
            return TRUE;
        }
        gst_structure_set(structure, "framerate", GST_TYPE_FRACTION_RANGE,
                          min_num, min_den, (gint)cap, 1, NULL);
        return TRUE;
    }

    if (GST_VALUE_HOLDS_FRACTION(rates)) {
        return uvc_quirk_mode_selectable(limits, (guint)width, (guint)height,
                                         quirks_fraction_fps(rates));
    }

    if (!GST_VALUE_HOLDS_LIST(rates)) {
        return TRUE;
    }

    GValue kept = G_VALUE_INIT;
    g_value_init(&kept, GST_TYPE_LIST);

    guint excluded = 0;
    for (guint i = 0; i < gst_value_list_get_size(rates); i++) {
        const GValue *rate = gst_value_list_get_value(rates, i);

        if (!uvc_quirk_mode_selectable(limits, (guint)width, (guint)height,
                                       quirks_fraction_fps(rate))) {
            excluded++;
            continue;
        }
        gst_value_list_append_value(&kept, rate);
    }

    if (excluded > 0) {
        GST_INFO("quirk: dropped %u non-deliverable rate(s) at %dx%d",
                 excluded, width, height);
    }

    if (gst_value_list_get_size(&kept) == 0) {
        /* Every advertised rate is above the cap, so the whole mode is
         * unusable; an empty framerate list would otherwise fixate to nothing. */
        g_value_unset(&kept);
        return FALSE;
    }

    gst_structure_set_value(structure, "framerate", &kept);
    g_value_unset(&kept);
    return TRUE;
}

GstCaps *uvc_quirks_filter_caps(const uvc_quirk_limits_t *limits,
                                const GstCaps *advertised) {
    g_return_val_if_fail(advertised != NULL, NULL);

    GstCaps *deliverable = gst_caps_copy(advertised);

    if (limits == NULL || limits->max_pixel_rate == 0) {
        /* No cap is armed, so every advertised mode is deliverable. Every camera
         * without a quirk row must keep getting its ladder back unchanged. */
        return deliverable;
    }

    guint i = 0;
    while (i < gst_caps_get_size(deliverable)) {
        if (quirks_filter_structure(limits,
                                    gst_caps_get_structure(deliverable, i))) {
            i++;
        } else {
            gst_caps_remove_structure(deliverable, i);
        }
    }
    return deliverable;
}
