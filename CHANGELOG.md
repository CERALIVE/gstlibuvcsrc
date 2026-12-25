# CHANGELOG — gstlibuvch264src

## Unreleased

Changes on main since v2026.9.0.

- A camera selected by its USB address (`index="bus:<bus>:<addr>"`) is opened at that address only. Other cameras are no longer opened while looking for it.
- Unplugging a camera selected that way during a stream is now reported at once, without the wait of up to 8 seconds. A cable that drops out briefly now raises the error too.
- DJI Osmo Pocket 3: fewer garbled pictures after a change of picture size. It can still happen on the first start or after replugging. The first picture can take up to 1.2 seconds longer.
- DJI Osmo Pocket 3: at 720p and 1080p, a detailed scene could lose the lower part of the picture. The plugin now leaves room for this camera's larger pictures. Confirmed on a real Pocket 3 with a test program, not yet with the plugin: at 720p30 and 720p25, pictures larger than the camera states arrived whole. At 1080p30 and 720x1280 it also streamed this way, but sent no picture that large during the test. At 720x1280 at 30 fps larger pictures arrived whole only in a run with less extra room than the plugin uses. If the camera never sends a picture with the extra room, recovery starts it with its own sizes. Fewer pictures can now wait in the USB buffers at 720p and 1080p, as at 4K. Two cameras at once share these buffers, and that is untested.
- The wrong built-in H.264 header is no longer used for other sizes or frame rates. It could give a green picture or wrong timing.
- Better picture timing, especially for H.265.
- When the library reports a lost stream, recovery now starts at once instead of after 5 seconds without a picture.
- If the optional `max-payload` setting stops a camera from streaming, it is now also retried without it after a reconnect or port reset, not only at first start.
- A camera refused before streaming starts now says why (unplugged, busy, no permission, out of memory, unsupported mode).
- A camera without pan, tilt and zoom support no longer crashes the plugin.
- A pan, tilt or zoom move that sends no data is now reported as failed.
- The package now ships libuvc 0.0.10. A UVC 1.5 camera is no longer refused because of its encoding unit, and a camera that is busy at start is reported as busy.
- With the new libuvc, a picture larger than the camera's stated limit is dropped instead of cut short, but only if the camera sends it in several pieces. One sent in a single piece, as the DJI Osmo Pocket 3 does, is still cut at the limit, so the plugin raises the limit for this camera (see above). A UVC 1.5 camera that refuses the longer setup request cannot be used.
- The LGPL-2.1 license text is included in the repository.

Hardware check: a DJI Osmo Pocket 3 (H.264) on a ROCK 5B+ with the new libuvc. The plugin was the build before the fix for this camera's larger pictures.

- Passed: all 13 modes streamed for a minute each. All 24 changes of picture size during a stream worked. All 5 unplugs were noticed within 0.1 seconds, and the picture came back by itself once the board saw the camera again. One replug was seen only after the cable was reseated at both ends.
- Failed: while filming a screen full of noise, the lower part of the picture was broken at 720p and 1080p, because the camera sends pictures larger than it states. The fix is listed above. 4K was clean. In short recordings of an ordinary scene, no picture after the first was cut.
- Failed: a first start can still begin with pictures of another size. One 720p recording was unusable for all of its 20 seconds. The board's video decoder also reset 7 times right after a start, probably for this reason. This is not fixed yet.
- Failed: the streaming engine's memory grew to 578 MB. The engine keeps memory after use; it was not a growing leak. When the size changes and restarts were repeated with another engine memory setting, it stayed below 30 MB.
- Not explained: gaps of 7 to 14 pictures in four modes at 24 and 25 fps, and two decoder resets in the middle of a stream.
- Not run: this plugin build on the camera, the same tests with the published package, H.265, and a second camera. With the new libuvc, other cameras and boards are untested.

## v2026.9.0 (2026-09-16)

- The element is now called `libuvcsrc`. The old names `libuvch264src` and `libuvch26xsrc` still work.
- The package is now `gstreamer1.0-libuvcsrc` and replaces `gstreamer1.0-libuvch264src`.
- Packages are built for Debian 13 (Trixie).

## v2026.8.0 (2026-08-27)

- A camera that is connected but sends no video gets one USB port reset before it is reported as lost. New properties: `auto-port-reset`, `reset-settle-max-ms` and `reset-rearm-frames`.
- An optional deeper USB recovery step, `deep-port-recovery`, is off by default.
- Each output buffer now holds one complete picture.
- A mode change that fails with "invalid mode" is retried once.
- DJI Osmo Pocket 3: 4K is limited to 30 fps, because its advertised higher rates deliver no video.
- Applications can ask which modes the plugin will actually accept (`deliverable-caps`).
- Updated libuvc with stricter checks of what the camera reports about itself.

## v2026.7.0 (2026-07-10)

- New optional `transfer-buffers` property.
- Clearer messages when a camera cannot be negotiated or an error occurs.
- Fixes for crashes when stopping or reconnecting a camera whose stream did not shut down in time.

## v2026.6.2 — Hardening release (2026-06)

### What

A comprehensive hardening pass across the entire element. The monolithic source was split into cohesive modules, a hardware-independent mock-backed test suite was built from scratch, and 19 distinct correctness and security issues were fixed. New capabilities: hardware-stable device selection, native PTZ properties, an opt-in hardened control socket, and a V4L2 capability probe.

### Why

The original element had several latent memory-safety issues (heap overflow on oversized SPS/PPS NALs, USB handle double-close, caps negotiation leaks), correctness bugs (PTS monotonicity, restart state not reset, NAL start-code detection missing 3-byte form), and security concerns (world-accessible control socket at a fixed `/tmp` path, no index validation). None of these were caught by the existing smoke test because it only checked plugin registration — no frames flowed, no device was opened, no PTZ was exercised.

The hardening pass adds a full mock-backed ctest suite (TSan, ASAN, LSAN variants) that exercises all of these paths without requiring hardware.

### Changes

**Module split (behavior-preserving)**
The ~1100-line monolithic `gstlibuvch264src.c` was split into five cohesive translation units: `gstlibuvch264src.c` (GObject boilerplate), `frame_pipeline.c` (NAL parsing + PTS), `spspps_cache.c` (SPS/PPS disk cache), `ptz_control.c` (PTZ + control socket), `uvc_device.c` (USB teardown + V4L2 probe). No behavior change.

**Test infrastructure**
A libuvc mock harness (`mock_libuvc.c`) covers ~16 libuvc functions. A libusb mock (`mock_libusb.c`) enables teardown double-close testing. TSan and ASAN ctest variants run the full suite under sanitizers. The Dockerfile and CMakeLists.txt now pin the base image (`ubuntu:24.04@sha256:786a8b55...`) and libuvc source (`68d07a00`, v0.0.7) by SHA. The arch matrix fails loudly on unknown `TARGETARCH` values.

**Security and correctness fixes**
- Heap overflow: SPS/PPS/VPS NAL copies now clamp to buffer size before `memcpy`
- USB teardown UAF/double-close: `force_usb_release()` no longer calls `libusb_close()`; `uvc_close()` owns the single close
- Caps negotiation leaks: single `goto out` cleanup path; `GValue` (GST_TYPE_LIST) unset after `gst_structure_set_value()`
- PTS monotonicity: clamp + offset bound guard; first-frame underflow guard
- Restart state: `had_idr`, `send_sps_pps`, `frame_count`, `prev_int_ts` reset on every `start()`
- NAL parser: detects both 3-byte and 4-byte Annex-B start codes; dynamic unit array (no 10-unit cap); `size_t` lengths throughout
- Device-list leak: `uvc_ref_device()` before `uvc_free_device_list()`; fatal error on zero devices
- Index validation: strict `strtol` replaces silent `atoi()`; malformed index posts `RESOURCE/SETTINGS`
- Mutex lifecycle: `control_mutex` cleared once in `finalize()`, not in `stop()`
- `unlock()`/`unlock_stop()`: implemented with `FLUSH_SENTINEL` + `g_async_queue_timeout_pop`; `create()` never deadlocks on disconnect
- Framerate guard: `framerate <= 0` check prevents SIGFPE; zero device interval skipped
- PTS hot-path locking: clock ref + PTS state under `GST_OBJECT_LOCK` in `frame_callback`
- SPS/PPS cache: path traversal blocked; NULL guards; resolution key (`<idx>_<codec>_<WxH>`)
- Error mapping: `uvc_error_t → GST_ELEMENT_ERROR` helper covers all libuvc error codes
- Interface count: real `bNumInterfaces` from `libusb_get_active_config_descriptor` replaces hardcoded 8
- SPS/PPS write-on-change: disk write suppressed when content is unchanged (L10)

**New capabilities**
- Device selection: `index` now accepts `"vid:pid"` (hex), `"serial:<sn>"`, `"bus:<bus>:<addr>"` in addition to the existing ordinal form. Backward-compatible; default `"0"` unchanged.
- Native PTZ properties: `pan`, `tilt`, `zoom` (GObject properties, capability-gated); `set-ptz` action signal drives all three axes in one call. Always available — no socket required.
- Opt-in control socket: `control-socket=true` enables a Unix-domain PTZ socket. Default off. Per-instance path under `$XDG_RUNTIME_DIR` (mode 0600). The old world-accessible `/tmp/libuvc_control` is gone.
- Disconnect behavior: always posts `GST_ELEMENT_ERROR(RESOURCE, READ)` on device unplug.
- Opt-in reconnect: default off; gated on a confirmed-safe libuvc teardown spike (`libuvch264src/docs/notes/reconnect-spike.md`).
- LATENCY query: reports `live=TRUE`, `min=1/fps` instead of the GstBaseSrc default of zero.
- Buffer OFFSET: monotonic per-frame counter set on every buffer.
- V4L2 probe: one `VIDIOC_TRY_FMT` at open; logs H.264 availability; non-fatal.

**Build**
- Multiarch paths via `$(gcc -print-multiarch)` — no hardcoded `aarch64-linux-gnu`.
- Pinned base image and libuvc SHA in both Dockerfile and CMakeLists.txt.

### How to verify

```bash
# Full test suite with sanitizers
cmake -B build -DENABLE_SANITIZERS=ON && cmake --build build && ctest --test-dir build --output-on-failure

# Spot-check key areas
ctest --test-dir build -R "ptz_properties|ptz_capability_gate"
ctest --test-dir build -R "socket_default_off|socket_hardened"
ctest --test-dir build -R "device_selector"
ctest --test-dir build -R "usb_teardown"
ctest --test-dir build -R "negotiate_leak"
ctest --test-dir build -R "pts_monotonic|restart_idr"
ctest --test-dir build -R "nal_parse"
ctest --test-dir build -R "v4l2_probe"
```

On hardware: `gst-inspect-1.0 libuvch264src` should list `pan`, `tilt`, `zoom`, `control-socket`, `control-socket-path`, and the `set-ptz` action signal alongside `index`.

### Risks

- **Module split:** Zero behavior change by design. All five TUs compile to the same symbols as before; the split is purely organizational. The full ctest suite (including TSan/ASAN) validates this.
- **Control socket default off:** Any existing consumer that relied on the old `/tmp/libuvc_control` socket must now set `control-socket=true` and read the resolved `control-socket-path` property. The old path is gone.
- **Index selector expansion:** The `index` property now rejects malformed values that `atoi()` would have silently mapped to 0. A pipeline that passed a non-numeric string as `index` will now fail loudly at `start()` instead of silently selecting device 0. This is the correct behavior.
- **TSan suppressions:** Two suppressions in `tsan_pts.suppressions` are permanent — `GST_OBJECT_LOCK` uses a raw futex in uninstrumented GLib, so TSan cannot see the happens-before relationship for PTS/clock fields. The behavioral tests (`pts_thread_safety`, `frame_throughput`) provide real coverage that the suppressions cannot mask.
