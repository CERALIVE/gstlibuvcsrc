# gstlibuvcsrc

Portable userspace libuvc GStreamer source for UVC **H.264 and H.265** devices.
Capture works on any kernel/platform with the required userspace dependencies
and USB access; it is not Rockchip-specific or limited to a kernel version.
Actual camera modes depend on descriptors and deliverable-caps policy, not a
blanket hardware qualification. Developed by UnlimitedIRL; maintained by CeraLive.

Use **`libuvcsrc`**. `libuvch264src` and `libuvch26xsrc` remain working aliases
of the same implementation. The package is **`gstreamer1.0-libuvcsrc`**, with
versioned `Provides`, `Replaces` and `Conflicts` for `gstreamer1.0-libuvch264src`.
Production packages target Debian 13 Trixie; Bookworm source-build CI is retained.
The single plugin binary and libuvc SONAMEs do not change.
Builds require the pinned CeraLive libuvc fork. Run `bash scripts/check-libuvc-fork.sh`
to verify the [build pin](libuvch264src/docs/notes/libuvc-fork-adr.md) and its capabilities.

Feeds raw H.264/H.265 bitstream into the cerastream pipeline. HDMI capture paths bypass this element entirely.

> **Security:** The required CeraLive libuvc fork includes the CVE-2026-1991 descriptor checks from `eae7f49`.

[![CI](https://github.com/CERALIVE/gstlibuvcsrc/actions/workflows/build-check.yml/badge.svg)](https://github.com/CERALIVE/gstlibuvcsrc/actions/workflows/build-check.yml)
[![Release](https://github.com/CERALIVE/gstlibuvcsrc/actions/workflows/publish-release.yml/badge.svg)](https://github.com/CERALIVE/gstlibuvcsrc/actions/workflows/publish-release.yml)

---

## Example Pipelines

### H.264 — Basic Capture

**Display with a mainline V4L2 decoder (including 7.2, when available):**
```
gst-launch-1.0 libuvcsrc index=0 \
  ! video/x-h264,width=1920,height=1080,framerate=30/1 \
  ! queue ! h264parse ! queue ! v4l2slh264dec ! queue ! videoconvert ! kmssink
```

**Display on RK3588 with the CeraLive 7.2 island stack:**
```
gst-launch-1.0 libuvcsrc index=0 \
  ! video/x-h264,width=1920,height=1080,framerate=30/1 \
  ! queue ! h264parse ! queue ! mppvideodec ! queue ! rgaconvert ! kmssink
```

**Select device by USB serial number:**
```
gst-launch-1.0 libuvch264src index="serial:CAM-001" \
  ! video/x-h264,width=1920,height=1080,framerate=30/1 \
  ! queue ! h264parse ! fakesink
```

**Select device by vendor:product ID (hex):**
```
gst-launch-1.0 libuvch264src index="1234:5678" \
  ! video/x-h264 ! fakesink
```

**Pan, tilt and zoom while playing**

`gst-launch-1.0` sets properties before the camera opens, so the camera never
receives those moves. This Python 3 example uses PyGObject and the GStreamer
bindings. It waits for playback before asking the camera to move its supported
axes. Press Enter to stop.

```python
import gi

gi.require_version("Gst", "1.0")
from gi.repository import Gst

Gst.init(None)
pipeline = Gst.parse_launch("libuvcsrc name=cam index=0 ! video/x-h264 ! fakesink")
try:
    pipeline.set_state(Gst.State.PLAYING)
    result, state, _ = pipeline.get_state(10 * Gst.SECOND)
    if result != Gst.StateChangeReturn.SUCCESS or state != Gst.State.PLAYING:
        raise RuntimeError("Camera did not reach PLAYING")
    if not pipeline.get_by_name("cam").emit("set-ptz", 18000, 0, 100):
        raise RuntimeError("Camera does not support PTZ or a move failed")
    input("Press Enter to stop: ")
finally:
    pipeline.set_state(Gst.State.NULL)
```

---

### H.265 — Capture and Decode

Use `libuvcsrc` for either codec; select the codec with caps, not a factory name.

**H.265 display with a mainline V4L2 decoder (including 7.2, when available):**
```
gst-launch-1.0 libuvcsrc index=0 \
  ! video/x-h265,width=1920,height=1080,framerate=30/1 \
  ! queue ! h265parse ! queue ! v4l2slh265dec ! queue ! videoconvert ! kmssink
```

**H.265 display on RK3588 with the CeraLive 7.2 island stack:**
```
gst-launch-1.0 libuvcsrc index=0 \
  ! video/x-h265,width=1920,height=1080,framerate=30/1 \
  ! queue ! h265parse ! queue ! mppvideodec ! queue ! rgaconvert ! kmssink
```

**H.265 capture by serial number — pipe to fakesink for testing:**
```
gst-launch-1.0 libuvch26xsrc index="serial:CAM-002" \
  ! video/x-h265,width=3840,height=2160,framerate=30/1 \
  ! queue ! h265parse ! fakesink
```

---

### A/V Mux to MPEG-TS (AAC audio)

These examples wire a separate `alsasrc` for audio. The element itself carries video only.

ALSA device numbering varies by platform. Check `aplay -l` to confirm the correct card index.
Common values: `hw:2` on generic Linux desktops, `hw:5` on RK3588-based boards.

**H.265 video + AAC audio muxed to MPEG-TS file:**
```
gst-launch-1.0 \
  libuvch26xsrc index=0 \
    ! video/x-h265,width=1920,height=1080,framerate=30/1 \
    ! h265parse ! queue ! mux. \
  alsasrc device=hw:2 \
    ! audioconvert ! audioresample \
    ! audio/x-raw,rate=48000,channels=2 \
    ! voaacenc bitrate=128000 ! queue ! mux. \
  mpegtsmux name=mux ! filesink location=output.ts
```

**RK3588 variant (ALSA card 5):**
```
gst-launch-1.0 \
  libuvch26xsrc index="serial:CAM-001" \
    ! video/x-h265,width=1920,height=1080,framerate=30/1 \
    ! h265parse ! queue ! mux. \
  alsasrc device=hw:5 \
    ! audioconvert ! audioresample \
    ! audio/x-raw,rate=48000,channels=2 \
    ! voaacenc bitrate=128000 ! queue ! mux. \
  mpegtsmux name=mux ! filesink location=output.ts
```

**H.264 video + AAC audio muxed to MPEG-TS file:**
```
gst-launch-1.0 \
  libuvch264src index=0 \
    ! video/x-h264,width=1920,height=1080,framerate=30/1 \
    ! h264parse ! queue ! mux. \
  alsasrc device=hw:2 \
    ! audioconvert ! audioresample \
    ! audio/x-raw,rate=48000,channels=2 \
    ! voaacenc bitrate=128000 ! queue ! mux. \
  mpegtsmux name=mux ! filesink location=output.ts
```

> **Note:** Opus audio is not compatible with MPEG-TS. Use `voaacenc` for any `mpegtsmux`
> pipeline. If you need Opus, mux into Matroska instead (see the MKV recording example below).

---

### SRT Streaming

**H.265 + AAC streamed over SRT (listener mode):**
```
gst-launch-1.0 \
  libuvch26xsrc index=0 \
    ! video/x-h265,width=1920,height=1080,framerate=30/1 \
    ! h265parse ! queue ! mux. \
  alsasrc device=hw:2 \
    ! audioconvert ! audioresample \
    ! audio/x-raw,rate=48000,channels=2 \
    ! voaacenc bitrate=128000 ! queue ! mux. \
  mpegtsmux name=mux \
    ! srtserversink uri="srt://0.0.0.0:9000?mode=listener" latency=200
```

**H.264 streamed over SRT (caller mode, connecting to a remote server):**
```
gst-launch-1.0 \
  libuvch264src index=0 \
    ! video/x-h264,width=1920,height=1080,framerate=30/1 \
    ! h264parse ! queue ! mux. \
  alsasrc device=hw:2 \
    ! audioconvert ! audioresample \
    ! audio/x-raw,rate=48000,channels=2 \
    ! voaacenc bitrate=128000 ! queue ! mux. \
  mpegtsmux name=mux \
    ! srtsink uri="srt://192.168.1.100:9000?mode=caller" latency=200
```

---

### Local Recording

**Record H.265 + AAC to MP4:**
```
gst-launch-1.0 \
  libuvch26xsrc index=0 \
    ! video/x-h265,width=1920,height=1080,framerate=30/1 \
    ! h265parse ! queue ! mux. \
  alsasrc device=hw:2 \
    ! audioconvert ! audioresample \
    ! audio/x-raw,rate=48000,channels=2 \
    ! voaacenc bitrate=128000 ! queue ! mux. \
  mp4mux name=mux ! filesink location=recording.mp4
```

**Record H.265 + Opus to Matroska (MKV) — Opus is valid here:**
```
gst-launch-1.0 \
  libuvch26xsrc index=0 \
    ! video/x-h265,width=1920,height=1080,framerate=30/1 \
    ! h265parse ! queue ! mux. \
  alsasrc device=hw:2 \
    ! audioconvert ! audioresample \
    ! audio/x-raw,rate=48000,channels=2 \
    ! opusenc ! queue ! mux. \
  matroskamux name=mux ! filesink location=recording.mkv
```

**Record H.264 video only to MKV:**
```
gst-launch-1.0 libuvch264src index="1234:5678" \
  ! video/x-h264,width=1920,height=1080,framerate=30/1 \
  ! h264parse ! matroskamux ! filesink location=recording.mkv
```

---

### Disconnect detection

The element starts every stream with libuvc's lost-stream notice. When libuvc
sees the stream lost (an unplug, eight stalled requests in a row, or the bytes of
eight maximum-size frames without a picture), it says so, and the element starts
the recovery below at once instead of after five seconds without a frame.
Pictures that arrived before the notice still go downstream first. libuvc cannot
see a camera that just stops sending, so five seconds without a frame still count
as a disconnect. A stream the element stops itself is never treated as lost.

### When the system driver holds the camera

Each lookup at Start or during recovery has four seconds to find, open and
check the camera. A shorter reset budget still wins. Simultaneous starts for
the same camera take turns opening it within that limit. The camera itself
can still refuse the second open. Stop can interrupt this wait during recovery.
If the driver lets go later, the plugin closes the late handle instead of
starting it. Until that cleanup finishes, another attempt on the same address
reports busy. A slow but working camera can miss the limit too.
This limit does not cover mode setup or closing a running stream.

### Wedged-device recovery (enabled by default)

A UVC device can go silent while still fully present on the bus — enumerated and
answering every control transfer, but delivering nothing. A close/reopen does not
clear that state; only a USB port reset does. Before reporting a disconnect the
element therefore issues one `libusb_reset_device()`, then polls for the device
to re-enumerate, reopens, and waits for a real frame — because a successful
`uvc_start_streaming()` on a still-wedged device returns OK and delivers nothing,
so only a delivered frame proves recovery. With `reconnect=false`, the default
`auto-port-reset=true` enables this attempt; disabling it skips the reset. USB
access still requires appropriate permissions. A genuinely unplugged device surfaces the usual
`RESOURCE/READ` error. With an exact `bus:` selector that happens at once: the reset fails, or
the address is missing from the device list after it. If the lookup times out
before the list is checked, recovery also ends. A fresh Start is required because
another camera may have taken that address. With any other selector it can take
`reset-settle-max-ms`, because the camera could come back under a new address.

Nothing here is timed against a particular camera: recovery finishes as soon as
frames actually flow. `reset-settle-max-ms` (default 8000) budgets the element's
own readiness loop. Only delivered pictures count toward `reset-rearm-frames`
(default 30). Standalone SEI and headers do not re-arm the reset.

`reset-settle-max-ms` is not a worst-case guarantee: `uvc_stop_streaming()` and
`uvc_close()` are synchronous with no interruption seam, so a device that is
still re-enumerating can push the total past the budget (measured ~22 s against
an 8 s budget). Size it for the fast path.

When a bulk or isochronous stream closes, libuvc checks whether the camera still
answers video requests. It also checks if all three attempts to select an
isochronous video setting failed. If the check times out, libuvc skips its own interface reset
and lets the Linux helper return the driver after close. Without the helper,
close still waits for the driver. Linux can also reset an isochronous interface
during release.

**Recover a wedged device with a wider budget (slow-enumerating camera):**
```
gst-launch-1.0 libuvch264src index=0 reset-settle-max-ms=15000 \
  ! video/x-h264,width=1920,height=1080,framerate=30/1 \
  ! queue ! h264parse ! fakesink
```

### Deep port recovery (opt-in, default off)

A port reset can leave a device that never comes back: the kernel retries
enumeration, each attempt fails with `error -71`, and it gives up with
`unable to enumerate USB device`. There is no device left to reset a second
time — only the port.

`deep-port-recovery=true` adds one escalation for exactly that case, after the
reset and all of its reopens have already failed. If the device object survived
it does a device-level `authorized` re-probe; if it did not, it cycles the
port's `disable` attribute so the hub sees a fresh connect-change. Either way it
then requires a real delivered frame before calling the device recovered, and
otherwise falls through to the usual `RESOURCE/READ` error.

It writes USB sysfs, so it needs to run as root — embedded in a root service it
works, and as a normal user it logs that it was denied instead of pretending.
It refuses to act on a port whose hub carries any other device, and on a device
whose vid:pid no longer matches the one it recorded before the reset.

**This is a logical port-state cycle, not a proven VBUS power removal.** It is
off by default because on the reference board it demonstrably fires — the port
really does drop to `Powered-off` and re-enumerate from scratch — and the
`error -71` device still did not come back, 3 out of 3 attempts. Turn it on only
where it has been shown to help.

```
gst-launch-1.0 libuvch264src index=0 deep-port-recovery=true \
  ! video/x-h264,width=1920,height=1080,framerate=30/1 \
  ! queue ! h264parse ! fakesink
```

### Reconnect on Disconnect

Set `reconnect=true` to enable in-element auto-reconnect when the device is unplugged
mid-stream. The element retries with exponential backoff (1, 2, 4, 8, 16 s; up to 5
attempts) before posting an error. Default is `false` — the one-shot wedge recovery
runs first when `auto-port-reset=true`, then an unrecovered disconnect ends the stream.

A `vid:pid` or `serial:` selector survives a replug (bus address can change). An ordinal
or `bus:` selector may resolve to a different physical device after replug.

**H.264 with reconnect enabled (serial selector survives replug):**
```
gst-launch-1.0 libuvch264src reconnect=true index="serial:CAM-001" \
  ! video/x-h264,width=1920,height=1080,framerate=30/1 \
  ! queue ! h264parse ! fakesink
```

**H.265 with reconnect enabled (vid:pid selector):**
```
gst-launch-1.0 libuvch26xsrc reconnect=true index="1234:5678" \
  ! video/x-h265,width=1920,height=1080,framerate=30/1 \
  ! queue ! h265parse ! fakesink
```

---

### PTZ Control Socket

The Unix-domain PTZ control socket is off by default. Set `control-socket=true` to
enable it. The element auto-selects a per-instance path under `$XDG_RUNTIME_DIR`:

```
$XDG_RUNTIME_DIR/libuvch264src-<pid>-<seq>.sock
```

Read the resolved path back after the element reaches PAUSED. Two instances in the same
process get distinct paths automatically. If a name is already taken the element tries the
next one, up to 16 per start.

**Enable the opt-in PTZ control socket:**
```
gst-launch-1.0 libuvch264src index=0 control-socket=true \
  ! video/x-h264 ! fakesink
# After PAUSED: g_object_get(element, "control-socket-path", &path, NULL)
```

**Explicit socket path (useful in containers where XDG_RUNTIME_DIR is unset):**
```
gst-launch-1.0 libuvch264src index=0 \
  control-socket=true \
  control-socket-path=/run/ceralive/ptz.sock \
  ! video/x-h264 ! fakesink
```

The element never replaces something that already exists at an explicit path, including a
socket left over from a crash. It logs a warning and keeps streaming without the socket, so
remove a confirmed leftover yourself before starting again. The property still
returns the configured path after a failed bind. It does not prove who is listening.
Use a directory only you can modify.
Relative paths resolve once at start. While listening, the property reports the
absolute path even if the process changes its working directory.

The socket accepts plain text commands: `PAN_TILT <pan> <tilt>`, `ZOOM <value>`,
`GET_POSITION`, and `GET_CAPABILITIES`. Send one command per connection, within one second
of connecting. It routes through the same helpers as the native `pan`/`tilt`/`zoom`
properties — same clamping, same capability gate, same locking.

If the camera gives an empty pan/tilt limit, zoom remains available. An unread
pan/tilt position blocks movement of the pair, even when both values are supplied.
Stop prevents further control requests but must wait for any transfer in progress.

In C, read the resolved path after PAUSED:

```c
gchar *path = NULL;
g_object_get(src, "control-socket-path", &path, NULL);
/* use path, then: */
g_free(path);
```

---

### Downstream pairing, not capture compatibility

| Kernel / configured variant | H.264 decoder | H.265 decoder | Encoder |
|---|---|---|---|
| 5.10 with MPP drivers/userspace | `mppvideodec` | `mppvideodec` | `mpph264enc` / `mpph265enc` |
| 6.6 mainline V4L2 decode | `v4l2slh264dec` | `v4l2slh265dec` | Depends on installed encoder driver/userspace |
| 7.2 mainline | V4L2 elements available | V4L2 elements available | Depends on installed encoder driver/userspace |
| 7.2 with CeraLive island — RK3588-optimised | `mppvideodec` | `mppvideodec` | `mpph264enc` / `mpph265enc` |

Decoder/encoder availability depends on the installed driver/UAPI and matching
userspace, not a kernel cutoff. CeraLive's RK3588 variant uses its MPP elements,
`rgaconvert`, librga fork and island drivers; generic upstream acceleration is not
a production fallback. Other platforms select their own downstream elements.
Which sources the kernel exposes through UVC/V4L2 varies with kernel UVC support;
that is separate from both libuvc capture portability and downstream pairing.

For H.26x capture, the [v4l2src evaluation](libuvch264src/docs/notes/v4l2src-spike.md)
concludes **VERDICT: NOT-VIABLE**: no generic V4L2 replacement or fallback.

---

### Codec header cache

The source saves changed H.264 SPS/PPS or H.265 VPS/SPS/PPS under
`$HOME/.spspps/`, keyed by the escaped camera selector, codec and resolution.
Readers see the previous file until the replacement has been written and
closed successfully. A failed save leaves the previous file in place and
capture continues. After a failed write the source retries when a complete
update arrives with an IDR at least one second later. Once saved, identical
sets do not trigger more writes.

The cache uses the selector string that opened the device. Editing `index`
does not redirect reads or writes until an open uses that value. The same
element keeps its in-memory headers when it reopens with the same selector,
codec and resolution. If it had only defaults or no headers, it checks
the file again. A change to any of the three clears the previous sets
before loading the new key. H.264 starts with the built-in SPS/PPS for that
camera, resolution and frame rate, if there is one (see below); H.265
has no built-in headers. An ordinal such as `0` identifies a selection,
not a particular physical camera.

Only a whole update is saved: all sets, each in just one version, well formed, before an
IDR picture that was sent on. Broken, incomplete or conflicting updates never replace the
saved headers and never stop the video. The usable sets still go out with their picture
as the camera sent them, and the saved ones are not mixed in. This checks the framing of
the sets, not whether they will decode.

A saved header file is loaded whole or not at all. If it is incomplete, holds the wrong
headers or contains anything else, the source ignores it, logs that once and starts as if
there were no file. It does not delete the file. A whole update from the camera replaces it,
but only if those headers differ from the ones in memory and the write succeeds. A camera
that sends exactly the built-in H.264 headers leaves the unusable file in place. There is no
checksum, so a damaged file that still looks well formed is used until the camera sends new
headers.

A missing file is normal. The cache skips disk access if `HOME` is unset, empty,
relative or names root after folding slashes, `.` and `..` (for example `//./`).
It also rejects a home directory that resolves to root through a symbolic link.
The `.spspps` directory may be a symbolic link. The source neither follows nor
replaces a symbolic link at the cache filename itself. When loading
headers it removes abandoned private `.tmp-uvc-` files if no writer is active.
It leaves older `.tmp-` files alone because their names do not identify the writer.
A truncated selector or an overlong filename also disables disk access for that key. Check the
`libuvch264src` GStreamer warning log for cache failures. Each source logs
each reason once, as `SPS/PPS cache`. Rejected sets are logged as `Stream headers`,
each reason once per stream. Atomic replacement does not guarantee recovery after
power loss or validate that the headers will decode.

### Built-in H.264 headers

Some cameras send their SPS and PPS only when their encoder restarts. The DJI Osmo
Pocket 3 restarts it on every change of resolution or frame rate, so when it is opened
again in the mode it already runs it sends no headers at all and a decoder cannot start.
Until the camera sends its own, the source puts a built-in SPS/PPS in front of the first
IDR. It picks the first row that matches the camera, the negotiated resolution and the
negotiated frame rate exactly:

| Camera | Resolution | Frame rate | Built-in header |
|---|---|---|---|
| DJI Osmo Pocket 3 (`2ca3:0023`) | 1280x720, 720x1280 | 30, 25 fps | The camera's own |
| DJI Osmo Pocket 3 (`2ca3:0023`) | 1920x1080, 1080x1920, 3840x2160 | 30, 25, 24 fps | The camera's own |
| Any | 1920x1080 | 30 fps | The DJI Osmo Action 4's. The Pocket 3 sends the same bytes. |
| Any | 1920x1080 | 25, 24 fps | The Pocket 3's |
| Any, the Pocket 3 included | 1920x1080 | Any other, such as 29.97, 50, 59.94 or 60 fps | One that states no frame rate, made by hand |
| Any other combination | | | None |

The Pocket 3 entries cover the 13 H.264 modes the source opens on that camera; 4K at
60, 50 and 48 fps is removed by its pixel-rate cap. They were captured on 2026-12-21
from firmware 01.06.10.04. At one resolution they differ only in the frame rate their
timing information states.

The header without a frame rate is the only one that is not a camera's own bytes. It is
the 1080p 30 fps header with the timing information taken out: the flag that announces it
is 0, the three fields behind that flag are gone, and every other bit is the same. The
pictures decode the same way, and a reader takes the rate from the caps or the timestamps.
With a header that states 30 fps, a tool that re-encodes a 50 or 60 fps stream sent on
unchanged can drop 40 to 50% of the pictures. No other header is made by hand: there are
none for 29.97, 50, 59.94 or 60 fps, and the source never edits a header while it runs.

Without an entry nothing goes in front of the pictures, and each start logs one
warning, with the rate as a fraction. For a Pocket 3 at 1280x720 and 24 fps it reads:

```text
No built-in or saved H.264 header for 2ca3:0023 at 1280x720, 24/1 fps: no SPS/PPS goes in front of the pictures until the camera sends its own
```

A saved header file for that resolution still applies. Earlier releases put the 1080p
30 fps header in front of every resolution and rate: at another resolution that decodes
as a striped or green picture, and at another rate the picture decodes but the header
states 30 fps to anything that reads it instead of the caps, such as a file replay.
Headers the camera sends always win: they go out as sent and replace the built-in ones
for the session and in the saved file.

After a change of resolution the Pocket 3 can first send a few pictures of the old one, and
from 4K to 720p a 1080p picture with its own 1080p header. A decoder given the new
resolution's header with such pictures shows garbage, and the RK3588 hardware decoder
resets. So when a Pocket 3 starts at another resolution than it last did in the same
process, the source drops those pictures and begins with the first one that has the camera's
own header for the new resolution. If none comes within 1.2 seconds, the next IDR goes out
with the built-in header as usual. A start at the same resolution does not wait. Neither does
any other camera.

Limits:

- The Pocket 3 entries hold for firmware 01.06.10.04 on the one camera measured. A
  firmware that sends other headers still wins after a mode change, but a same-mode
  reopen would get these. H.265 has no built-in headers.
- The headers for any camera at 1920x1080 fit one that encodes with the same settings as
  the DJI cameras they come from. In front of another camera's pictures they give a wrong
  picture or none until it sends its own headers, and nothing warns about it. A camera
  that sends its headers with the first IDR never gets them.
- At any other resolution a camera without an entry that sends headers only on a restart
  has none, and shows no picture, after a same-mode reopen until its encoder restarts.
- Saved and live headers stay keyed by resolution, not rate. After a rate change at the
  same resolution, headers the camera sent at the old rate stay in front until it sends
  new ones; the Pocket 3 does on every rate change.
- The first start in a process does not know the last resolution and does not wait, so a few
  pictures of another one can still come first. The same is true after the Pocket 3 is plugged
  in again and gets a new USB number. It may keep its number, and then the plugin can hold the
  first pictures after the replug: for 1.2 s, then until the next key picture. A firmware that
  sends another 1080p header can still get that one picture through between 4K and 720p.
- A header cannot repair pictures the camera itself sends wrong. After a fast same-mode
  reopen the Pocket 3 can first send a short burst of stale pictures, and after a replug
  or power cycle data that is not video. Both are separate follow-ups.
- The camera is the one read at negotiation, and a reopen reuses it without reading
  the camera again. With an ordinal or another non-bus selector, a different camera
  that takes its place during recovery gets the first camera's built-in header until
  the next start, as it keeps that session's saved and live headers.

### Buffer alignment

The element's caps advertise `alignment=au`, and it delivers on that: every buffer it
pushes is exactly one access unit — one displayed picture — no matter how many NAL
units the camera split that picture into. Multi-slice encoding (common at 2160p) is
therefore handled transparently; `h264parse`, `h265parse`, and the hardware decoders
in the pipelines above see whole frames, not fragments.

A picture's slices are grouped by its Access Unit Delimiter when the camera emits one,
and by first-slice-of-picture detection when it does not. Nothing to configure.

For HEVC, each picture gets its own timestamp even when several arrive together.
For both codecs, capture waits for an IDR with slice data before forwarding video.
When a picture is lost on the way from the camera, the ones after it can be broken until the
next key picture (H.264 IDR, H.265 IRAP). The source holds them back, so a viewer sees a
short standstill instead. After 2.5 seconds without a key picture it goes on anyway, and
later losses hold nothing until the camera has sent one. That keeps cameras that send key
pictures rarely or never (intra refresh) from standing still for longer or again and again.
If a delivery ends inside a slice or its start code, the first part may
already have gone out cut short. If the next delivery starts with stray
data followed by a continuation slice, the source drops the rest of that
picture and applies the same hold. Extra zeros alone are harmless padding.
Damage that goes undetected cannot trigger a hold.
The live source omits end markers (H.264 types 10 and 11, H.265 types 36 and 37).
It sends no buffer for a delivery with no start code or only end markers.

---

### A/V-sync note

Pictures already assigned timestamps together keep them through a clock change.
After a clock change or resume, the next delivery uses the new running time,
even if it is earlier than the previous timestamp. If the clock has not reached
the new base, timestamps start at zero. A flush clears queued and in-flight pictures.

This element stamps PTS as pipeline running-time. Residual A/V drift with a Bluetooth microphone is a downstream concern — the BT clock runs independently of the pipeline clock. Add `audioresample` in the audio branch to absorb BT clock drift, or clock-slave the audio source to the pipeline master clock.

---

## Properties

| Property | Type | Default | Description |
|----------|------|---------|-------------|
| `index` | string | `"0"` | Device selector: ordinal `"0"`, `"vid:pid"` (hex), `"serial:<sn>"`, or `"bus:<bus>:<addr>"` |
| `pan` | int | `0` | Absolute pan in UVC arcseconds (±648000); capability-gated |
| `tilt` | int | `0` | Absolute tilt in UVC arcseconds (±648000); capability-gated |
| `zoom` | int | `0` | Absolute zoom as UVC focal length (0..65535); capability-gated |
| `control-socket` | bool | `false` | Enable opt-in Unix-domain PTZ control socket (default off) |
| `control-socket-path` | string | `null` | Explicit socket path; auto-selects `$XDG_RUNTIME_DIR/libuvch264src-<pid>-<seq>.sock` when null |
| `reconnect` | bool | `false` | Auto-reconnect on mid-stream disconnect with exponential backoff (default off). The source reads this setting once per loss. |
| `max-payload` | uint | `0` | USB payload transfer size hint in bytes (`dwMaxPayloadTransferSize`); `0` = device default; nonzero clamped to `[512, 4194304]` with read-back. If an accepted hint prevents streaming, the source retries once without it, including on reconnect and after a port reset. |
| `transfer-buffers` | uint | `0` | USB transfer buffer count hint; `0` = library default (no device write); nonzero clamped to `[2, 100]`, applied right before streaming starts |
| `reset-settle-max-ms` | uint | `8000` | Budget (ms) for the element's own readiness loop after a port reset: re-enumeration polling + reopen retries + wait for the first real frame. A budget, not a delay. Does **not** bound the synchronous libuvc teardown, which can push the total past it |
| `reset-rearm-frames` | uint | `30` | Pictures the device must deliver after a recovery before the one-shot port reset re-arms for a later wedge |
| `auto-port-reset` | bool | `true` | Issue the USB port reset for a lost or silent stream; set `false` to skip `USBDEVFS_RESET` and use normal disconnect handling |
| `deep-port-recovery` | bool | `false` | Escalate once more when the port reset AND its reopens have both failed: a device-level `authorized` re-probe, or a port-level `disable` cycle if the device no longer enumerates. Needs root; never runs on a hub carrying another device. Off by default — proven to fire on hardware, not proven to recover |
| `deliverable-caps` | GstCaps, read-only | `NULL` | Post-quirk mode ladder; NULL means unknown, not empty |

Action signal: `set-ptz(pan, tilt, zoom)` — drives all three axes in one call; returns `TRUE` if the camera
supports at least one axis and every supported one accepted the move. A failed move never
stops the stream.

Action signal: `filter-deliverable-caps(advertised, vendor-id, product-id)` — pure
post-quirk caps filtering without opening hardware, shared with negotiation.

---

## Build Steps

Release Docker builds use digest-pinned Debian 13 Trixie, matching the device
target suite. Before compilation, the build checks `/etc/os-release` against
`BUILD_SUITE=trixie`. CI retains Bookworm source-portability builds on arm64 and
amd64 by explicitly setting both `BUILD_BASE` and `BUILD_SUITE=bookworm`; those
builds are not the production packages. This does not restrict native source
builds or the downstream decoder choices described above.

```bash
sudo apt install build-essential cmake git meson pkg-config
sudo apt install libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
sudo apt install libusb-1.0-0 libusb-1.0-0-dev

# 1. Build the pinned CeraLive libuvc fork
scripts/build-libuvc.sh

# 2. Build the plugin
meson setup build libuvch264src/
cd build && meson compile && meson install

# 3. Move .so to the system GStreamer path (multiarch-aware)
MULTIARCH=$(gcc -print-multiarch)
sudo mv /usr/local/lib/${MULTIARCH}/gstreamer-1.0/libgstlibuvch264src.so \
        /lib/${MULTIARCH}/gstreamer-1.0/
sudo cp /usr/local/lib/libuvc.* /usr/lib/${MULTIARCH}/
```

`$(gcc -print-multiarch)` resolves to `aarch64-linux-gnu` on arm64 and `x86_64-linux-gnu` on amd64. Do not hardcode the arch string.

---

## Running Tests

CTest needs no UVC device. Streaming fixtures use a mock. The
[picture ledger](tests/README.md) calls the built plugin directly without
starting capture. Its selftest needs Bash, Python 3.10+ and coreelements.
Run the full CTest suite for the separate dual-camera and closing witness tests.
Use a build directory and a private libuvc install inside this checkout.

To run the hosted split after a parallel sanitizer build, use
`bash tests/ci-suite.sh picture` and `bash tests/ci-suite.sh capture`.
Both commands check that every test has a private home, registry and scratch directory.
Install ffmpeg, GStreamer tools and the base, good, bad and ugly plugin sets
for the mux tests. See [CI checks](docs/agents/test.md#hosted-shards).

Run `bash tests/build-suite-contract.sh` for the build-container suite gate's
positive and negative fixtures; this needs no Docker daemon or hardware.

```bash
# With sanitizers (recommended)
cmake -B build -DENABLE_SANITIZERS=ON && cmake --build build && ctest --test-dir build --output-on-failure --no-tests=error

# Without sanitizers (faster)
cmake -B build && cmake --build build && ctest --test-dir build --output-on-failure --no-tests=error
```

---

## Troubleshooting

These are manual checks for a real device on real hardware — they are **not** part
of the (hardware-independent) ctest suite. Work top-down: confirm the library,
then the plugin, then the device.

### 1. libuvc is present and resolvable

The plugin links the pinned CeraLive libuvc fork. Confirm the shared object and
its version are visible to the loader:

```bash
# Is a libuvc resolvable, and which one?
pkg-config --modversion libuvc 2>/dev/null || echo "libuvc not on pkg-config path"
ldconfig -p | grep -i libuvc

# What does the installed plugin actually link against?
MULTIARCH=$(gcc -print-multiarch)
ldd /lib/${MULTIARCH}/gstreamer-1.0/libgstlibuvch264src.so | grep -i 'libuvc\|not found'
```

A `libuvc.so* => not found` line means the loader cannot find libuvc — copy it
to the system lib dir (see **Build Steps** step 3) or add its directory to
`LD_LIBRARY_PATH`.

### 2. The element is registered with GStreamer

```bash
gst-inspect-1.0 libuvch264src
```

This must print the element's factory details (pads, the `index`/`pan`/`tilt`/
`zoom`/`control-socket`/`reconnect`/`max-payload` properties, and the
`set-ptz` action signal). If instead you see *"No such element or plugin"*:

- Confirm the `.so` is on the plugin path: `gst-inspect-1.0 --version` then
  `GST_PLUGIN_PATH=/lib/${MULTIARCH}/gstreamer-1.0 gst-inspect-1.0 libuvch264src`.
- Force a clean scan after copying the `.so`: `rm -f ~/.cache/gstreamer-1.0/registry.*.bin`.
- Re-run with `GST_DEBUG=GST_PLUGIN_LOADING:5 gst-inspect-1.0 libuvch264src` to
  see *why* the load was rejected (an unresolved libuvc symbol points back to
  step 1). The `libuvch26xsrc` alias should also resolve.

### 3. The device enumerates over USB

```bash
# Is the camera on the USB bus at all?
lsusb

# Does libuvc see it as a UVC device? (uvc_find_devices / any libuvc example tool)
GST_DEBUG=libuvch264src:5 \
  gst-launch-1.0 libuvch264src index=0 ! fakesink 2>&1 | head -40
```

A camera that is refused before or at stream start (library initialisation, device
search, open, mode negotiation or start) posts one `RESOURCE` error on the bus that
names the reason. The debug text carries libuvc's code as `uvc_error_t=<n>`.

| Reason | Bus error |
|---|---|
| Unplugged, or no camera found | `NOT_FOUND` |
| In use by another process | `BUSY` |
| Insufficient permissions | `OPEN_READ_WRITE` |
| Out of memory | `NO_SPACE_LEFT` |
| Mode or operation refused by the camera | `SETTINGS` |
| Camera is plugged in but does not answer | `FAILED` |
| Anything else | `FAILED` |

Useful selectors when `index=0` resolves to the wrong device (see **Properties**):
`index="vid:pid"`, `index="serial:<sn>"`, or `index="bus:<bus>:<addr>"`. A
malformed selector fails `start()` loudly with a `RESOURCE/SETTINGS` error rather
than silently selecting device 0. If enumeration works but `start()` cannot claim
the interface, check that no other process (a desktop webcam app, `v4l2` capture)
already holds the device.

When one camera must not be probed, use an exact `index="bus:<bus>:<addr>"`.
Only this selector avoids opening other cameras to read their USB strings.
Reconnect and USB reset retry the original address without falling back to
another selector. After a USB reset, an address that is gone ends the recovery
with an error. If the address changes, resolve it again before starting a
new capture. A USB address is not a permanent camera ID.

## License

gstlibuvcsrc is licensed under the GNU Lesser General Public License v2.1 or later (LGPL-2.1-or-later). The original plugin declares "LGPL" in its GST_PLUGIN_DEFINE (UnlimitedIRL-Team/libuvch264src, gstlibuvch264src.c), which its maintainers pointed to as the plugin's license in UnlimitedIRL-Team/libuvch264src#3. The declaration names no version; following GStreamer's convention, CeraLive reads it as LGPL-2.1-or-later until upstream states otherwise. CeraLive's changes are offered under the same license.
