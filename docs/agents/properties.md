<!-- Moved verbatim from AGENTS.md on 2026-10-05 by lean-rules-docs-landing-latam -->

## PROPERTIES

All properties are on `libuvcsrc` and its `libuvch264src` / `libuvch26xsrc` aliases.

### `index` (string, default `"0"`)

Selects one device from the libuvc enumeration. Accepts four forms:

| Form | Example | Meaning |
|------|---------|---------|
| `"N"` | `"0"` | Ordinal into the enumerated list (default, backward-compatible) |
| `"vid:pid"` | `"1234:5678"` | Hex USB vendor:product ID |
| `"serial:<sn>"` | `"serial:CAM-001"` | Exact USB serial-number string |
| `"bus:<b>:<a>"` | `"bus:1:5"` | Decimal USB bus number and device address |

A malformed selector posts `GST_ELEMENT_ERROR(RESOURCE, SETTINGS)` rather
than starting ordinal 0. Default/ordinal, VID/PID and serial retain legacy
enumeration and first-match behavior, including for duplicate serials. Only
`bus:` selects without probing USB strings. An exact bus session retries only
its original locator; if it disappears, the wedge recovery ends at once and a new
start must supply a current address. A reused address does not prove physical identity.

### `pan` / `tilt` (int, range ±648000, default 0)

Absolute pan/tilt position in UVC arcseconds. Capability-gated: a set on an axis the device does not report is silently ignored. Pan and tilt share one UVC control, so setting one axis re-sends the other where the camera has it, and moves nothing while that position is unknown. Readable at any time without talking to the camera; returns the last position it reported or accepted. A set with no camera open does nothing and says nothing. A set that fails on an open camera logs a warning and leaves the value alone. Neither posts a bus error. See [PTZ control surface](ptz-control-surface.md).

### `zoom` (int, range 0..65535, default 0)

Absolute zoom as a UVC focal length. Capability-gated the same way as pan/tilt.

### `control-socket` (boolean, default `false`)

Enables the opt-in Unix-domain PTZ control socket. Default is **off** — nothing binds unless you set this to `true`. The old world-accessible `/tmp/libuvc_control` path is gone.

### `control-socket-path` (string, default `null`)

Explicit path for the control socket. When `null` (the default), the element auto-selects a per-instance path under `$XDG_RUNTIME_DIR`:

```
$XDG_RUNTIME_DIR/libuvch264src-<pid>-<seq>.sock
```

The `<seq>` counter is per-process-atomic, so two instances in the same process never collide. If a name is already taken, for example by a crash leftover of an earlier process with the same pid, the element moves on, up to 16 names per start. A restart tries the instance's previous name first. The socket is created with mode `0600`. If `XDG_RUNTIME_DIR` is unset or not an absolute path and no explicit path is given, the bind fails non-fatally (a warning is logged; the media path continues).

An explicit path is tried once. If anything already exists there, the element logs a warning, leaves it alone and runs without the socket. It never picks another path, and it never clears a leftover at a fixed path. Whoever owns the path must remove it.

A relative path uses the working directory at start. The element binds and reports
the resulting absolute path until stop. If the working directory no longer
exists or the resulting absolute path exceeds 107 bytes, capture continues
without binding.

Read this property back after `PAUSED` to discover the resolved path. While the socket is running the property reports the path in use, even if the property has been set again. The new value applies to the next start. When no socket is running it reports the configured value, so reading back an explicit path does not prove that the bind succeeded.

### `reconnect` (boolean, default `false`)

Opt-in bounded-backoff teardown/reopen on a lost or silent stream. Default is **off**:
the default `auto-port-reset=true` first attempts one-shot wedge recovery before
`GST_ELEMENT_ERROR(RESOURCE, READ)`. With `reconnect=true`, the reconnect ladder
runs instead. The source reads this setting once per loss. Changing it does not
cancel a recovery already in progress. See DISCONNECT / RECONNECT BEHAVIOR.

### `max-payload` (uint, range 0..4194304, default `0`)

USB payload transfer size hint in bytes (`dwMaxPayloadTransferSize`). `0` (the default) leaves the device-negotiated value unchanged. A nonzero value is clamped to `[512, 4194304]`, applied via UVC probe/commit with read-back, and falls back to the device-negotiated value if the device refuses it. Read-back reports the effective committed value. See `libuvch264src/docs/notes/bmaxpayload-analysis.md` for tuning guidance.

If the device also refuses the mode without the hint, negotiation or that reopen fails and nothing starts. If it accepts the hint but cannot start, the element negotiates without the hint and retries once on the same handle. This applies at first start, on reconnect and after a port reset, without extending the recovery deadline. The effective value belongs to the open device handle. It is recorded when a stream starts. Before that, after a failed start, after stop and between reconnect attempts the property reports the request.

**DJI Osmo Pocket 3.** It sends some keyframes that are larger than the size it states, and libuvc cuts a picture there. So the source raises both sizes, of a picture and of a payload, to at least 2488320 bytes before every start (`min_start_size` in the camera's quirk row, the size it states at 4K). `max-payload` then reports that value. If the start fails with it, the clean retry above starts with the camera's own sizes. If the start works but the stream ends or stays silent before any picture, the next reopen uses the camera's own sizes, and so does every later one until the next start. Once a picture has come with the raised sizes, silence no longer changes them: every reopen until the next start raises them again, also after a reopen that delivered nothing.

How long the source waits for that picture: 5 seconds in a running stream and after a reopen by `reconnect`, 1 second for each reopen after a port reset. A loss that libuvc reports ends the 5 seconds at once, but not the 1 second. A `max-payload` the camera accepted is used as it is, so large keyframes are still cut then. In the board test the camera answered a larger request with its own number, which counts as refused, so these sizes apply. A reopen reuses the camera read at negotiation, so another camera that takes its place during recovery is also first started with these sizes. Every other camera starts with what it states.

A test program confirmed this on a real Pocket 3 on a ROCK 5B+, not yet this element. All five modes tried streamed with these sizes. Pictures above the stated size arrived whole at 1280x720 at 30 and 25 fps. At 1920x1080 at 30 fps and at 720x1280 at 30 and 25 fps none was above it with these sizes. At 720x1280 at 30 fps three larger ones, up to 283869 bytes, did arrive whole, but in a run with both sizes at 552960, not 2488320. The kernel allows 16 MB of USB buffers for the whole system by default (`usbfs_memory_mb`), so 6 picture buffers fit, as at 4K, instead of 60 at 720p or 26 at 1080p. Two cameras at once share the 16 MB. That is untested. If not even one raised buffer fits, the start fails and the clean retry uses the camera's own sizes. If one or two fit, the stream starts with too few buffers and nothing falls back.

libuvc reports a stream as lost when too many bytes arrive without a whole picture. That limit grows with these sizes, at 720p from 4.4 MB to 39.8 MB, about 6 seconds at the measured rate. So on a damaged stream this element's own wait for a picture runs out first.

While the camera runs, a renegotiation request from downstream does not touch it. The request is accepted if downstream still takes the current caps, and refused otherwise. An edited `max-payload` or `transfer-buffers` waits for the next start. Until then `max-payload` keeps reporting the value in effect, and so does `transfer-buffers` if a count was applied. With no override, a refused count or no fork API, it reports the latest request.

### `transfer-buffers` (uint, range 0..255, default `0`)

USB transfer buffer count hint: the number of USB transfer buffers `libuvc` submits per stream. `0` (the default, and the sentinel) leaves the library's default count unchanged — no device write at all. A nonzero value is clamped to `[2, 100]` and applied via the CeraLive fork's `uvc_set_transfer_buffers()` right before streaming starts, in both the initial `start()` and on every reconnect re-arm (the fork API rejects the call mid-stream, so it must precede `uvc_start_streaming()`). Read-back reports the effective (clamped) value once applied; before that it reports the requested value.

The effective value is forgotten when the device handle closes. If libuvc refuses the count on the next handle, a warning is logged, the library default applies and the property reports the request.

### `reset-settle-max-ms` (uint, range 0..120000, default `8000`)

Budget, in milliseconds, for the element's **own** readiness loop after a port reset — re-enumeration polling, the reopen retries, and the wait for the first real frame. It is a budget, not a delay: the recovery returns the instant frames are actually flowing, so a device that comes back quickly is not made to wait. When it is spent the element stops starting new attempts and falls through to the usual `RESOURCE/READ` disconnect error. With an exact `bus:` selector that happens as soon as the address is gone from the device list. Also bounds the re-enumeration poll on a `start()` that had to force-clean a previous session.

**It does not bound the total.** `uvc_stop_streaming()` and `uvc_close()` are synchronous and libuvc exposes no interruption seam, so on a device that is still re-enumerating the teardown between attempts can push the total well past this value — measured **21880 ms and 21893 ms against an 8000 ms budget** on two independent hardware runs. Size it for the fast path; the worst-case tail is teardown-bound, not policy-bound. See DISCONNECT / RECONNECT BEHAVIOR.

### `reset-rearm-frames` (uint, range 1..100000, default `30`)

Delivered pictures required after recovery before the one-shot port reset re-arms for a later wedge. The default is about 1 s at 30 fps. A buffer without slice data does not count.

### `auto-port-reset` (boolean, default `true`)

Controls the wedge-recovery port reset for a lost or silent stream. The default remains `true` and preserves the always-on recovery behavior. Set it to `false` for a device or scenario where issuing `USBDEVFS_RESET` risks stranding the camera; a lost or silent stream then skips the reset and falls through to the normal `RESOURCE/READ` disconnect error path.

### `deep-port-recovery` (boolean, default `false`)

Opt-in escalation for the case the port reset cannot fix: a reset the device never comes back from. The kernel retries enumeration `PORT_INIT_TRIES` times, each failing `error -71` (`EPROTO`), then logs `unable to enumerate USB device` and stops — and at that point the device object is gone, so there is nothing left for another `libusb_reset_device()` to reset.

When `true`, the element escalates **once per silence episode**, and only after the port reset AND every reopen inside `reset-settle-max-ms` have already failed:

1. **Device-level `authorized` 0→1**, if the device object survived and still reports the vid:pid captured before the reset. A logical deauthorise + re-probe of exactly one device; the port's power state is untouched.
2. **Port-level `disable` 1→0** (1 s hold), if the device object is gone. Clears `PORT_POWER` and the latched `C_CONNECTION`/`C_ENABLE` bits so the hub sees a genuine connect-change.

Then one further settle pass — polling, reopen, and a **delivered frame** — before falling through to the usual `RESOURCE/READ` disconnect error. This means an enabled rung can roughly **double** the worst-case recovery time, which is a second reason it is opt-in.

**Why it defaults to `false`.** On board `192.168.78.131` the rung is proven to **fire** and proven **not to recover**: the port cycle drives xHCI `PORTSC` from `Powered Connected Enabled` to `Powered-off Not-connected Disabled Link:Disabled` and back with `Change: CSC`, the kernel re-runs enumeration from scratch with a fresh address — and the device still failed `error -71`, 3/3 cycles at a 10 s hold. Turning it on by default would spend a second budget and root-only sysfs writes on every wedge with no evidence behind it. Flipping the default requires a separate commit with a real ×3 recovery. See `.omo/evidence/device-platform-wave4/task-11-board-proof.md`.

**Bounds and safety.**

- **It is a port STATE cycle, not a proven VBUS removal.** `PORTSC` reports `Powered-off`, but the same root hub advertises `wHubCharacteristic 0x000a` = *"No power switching"* and the board's Type-C 5 V rail is a separate GPIO regulator. Nothing here establishes that VBUS physically dropped; the logs say "logical re-probe" for that reason.
- **Never touches a hub carrying another device.** No sysfs attribute reports a hub's power-switching mode, and ganged hubs are real on this hardware (the board's Terminus `1a40:0101` reports `Ganged power switching`), so a port whose hub has any other enumerated child is refused outright.
- **Never touches a device that is not ours.** Bus addresses are recycled; the vid:pid captured before the reset is re-checked, and a mismatch at either the device path or the port's current occupant is refused.
- **Needs privilege.** USB sysfs attributes are root-writable only. Embedded in a root service (cerastream's unit has no `User=`) the writes land; run as a normal user they return `denied` and are logged as such rather than silently doing nothing.
- The target is resolved from sysfs **while the device is still open** — after a failed re-enumeration there is no device directory left to resolve a port from.

### `deliverable-caps` (GstCaps, read-only)

The post-quirk mode ladder `negotiate()` actually selects from — what this element will **accept**, not what the device **advertises**. `NULL` until a device has been negotiated; a consumer must read `NULL` as *unknown*, never as *no modes*.

Rates are named as described under [frame rates](#frame-rates-in-the-caps). `7013/234` is accepted as well but not listed.

For a camera with a `QUIRK_MAX_PIXEL_RATE` row these differ: the DJI Osmo Pocket 3 advertises `3840x2160@60/50/48` and this property omits all three, because negotiation refuses them.

### Frame rates in the caps

A UVC camera lists frame intervals in units of 100 ns, and few rates are a whole number of them. An interval within one unit of a whole rate, or of `24000/1001`, `30000/1001`, `60000/1001` or `120000/1001`, is published as that rate. If two listed intervals are that close, only the nearer one is. Any other interval is published as its exact fraction, `10000000/<interval>`. Intervals above one second are ignored, as is the value 1 that libuvc stores for an empty one. 29.97 and 30 are different rates and never stand in for each other. A 29.97 camera used to be published as `29/1`, so caps that ask for `29/1` no longer match it.

cerastream's 29.97 preset is `7013/234`. It is accepted for the interval of `30000/1001` and stays `7013/234` in the caps. No other spelling is translated.

The largest size that downstream takes wins. Between modes of one size the highest rate wins that is left once the quirk limit and downstream's caps are applied; on a tie, the first one listed does. A camera with a range of intervals instead of a list runs at the lowest rate, unless downstream names the rates it takes. A rate that falls between two steps of the range is refused.

For a requested range, the published rate must fit after rounding. For example, just above 30 fps, interval 333333 would publish as 30/1, so a one-tick grid uses 333332 instead.

The camera is asked with libuvc's whole-rate call where that finds the wanted interval. It takes the first stream if the camera lists a mode twice. Otherwise the fork's `uvc_get_stream_ctrl_format_size_interval()` names the interval exactly. That call refuses to choose between two different streams, and negotiation fails.

**The camera's answer counts, not the request.** If it answers with another listed interval, that rate goes into the caps, buffer duration and latency, provided the quirk limit and downstream allow it. Neighboring entries in a list are distinct. A range camera, or a list camera answering with an unlisted interval, can round by one tick only within one tick of the whole or broadcast rate itself. For example, at 60 fps the whole call asks for 166666 and the camera can run at 166667. Other fractions must match exactly. A peer that refuses caps prevents the start, including a retry or reopen with unchanged caps. It can do so in the `ACCEPT_CAPS` query or by refusing the caps event itself. After a refused reopen, the caps before it stay in force. Only the directly linked element is asked: a refusal further downstream still shows up when the first buffer is pushed. An answer without an interval leaves the rate open, so the requested interval is put back and the requested rate is published. A `max-payload` hint that changes the interval counts as refused. How fast pictures really arrive never changes the caps.

### Action signal: `filter-deliverable-caps(advertised, vendor-id, product-id)` → GstCaps

The same exclusion applied to a **caller-supplied** ladder, with no device involved. Pure caps arithmetic — it does not open, probe, or touch any camera.

This exists for consumers that enumerate devices. cerastream already holds the advertised ladder (from `GstDevice::caps()`, a v4l2 enumeration) and the USB ids, and must not open the camera to learn which modes are real — opening one through libuvc detaches `uvcvideo` and destroys `/dev/videoN` for seconds. It emits this on a throwaway element instance instead.

Both surfaces and `negotiate()` route through the single `uvc_quirks_filter_caps()` in `quirks.c`, so the modes an operator is **offered** are by construction the modes negotiation will **accept**.

### Action signal: `set-ptz(pan, tilt, zoom)` → boolean

Drives all three PTZ axes in one emission. Each axis is applied only when the device reports it. Returns `TRUE` if at least one supported axis was driven and every attempted set succeeded. A failed set returns `FALSE` and does not interrupt the stream.

---

