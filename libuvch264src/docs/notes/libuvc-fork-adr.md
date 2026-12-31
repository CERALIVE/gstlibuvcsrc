# ADR: Migrate from build-time patches to CeraLive/libuvc fork

- **Status:** ACCEPTED
- **Date:** 2026-06-15, upstream policy changed 2026-12-23
- **Authors:** CeraLive

---

## Decision Fields

| Field | Value |
|-------|-------|
| `fork-visibility` | **PUBLIC** |
| `upstream-sync` | **RELEASE TAGS, MERGED INTO THE FORK** |

The public fork can be fetched without credentials.

**upstream-sync: RELEASE TAGS** means that CeraLive/libuvc merges upstream's release tags with a merge commit, never squashed and never rebased. Upstream's `main` is not followed between releases. The plugin still builds only CeraLive/libuvc, because the H.265 format, the exact frame interval call and the lost-stream notice exist only there.

Until 2026-12-23 this ADR said never to sync, because upstream had almost no activity after v0.0.7. It has since been revived and released v0.0.8, v0.0.9 and v0.0.10. The fork merged v0.0.10 in its PR #21. Its `docs/upstream/ledger-v0.0.10.md` records what happened to every upstream commit and how to merge the next tag.

---

## Context

The upstream fallback was removed. The pinned fork already includes the UVC 1.5
header and auto-detach changes, H.265 support and the CVE-2026-1991 guards
from `eae7f49`. The plugin also requires the transfer-buffer setter, the exact
frame interval API and the lost-stream notice flag, which it starts every
stream with. Meson and CMake reject libraries missing any of them.

---

## Fork Base

**Exact SHA:** `68d07a00e11d1944e27b7295ee69673239c00b4b`

This is the original upstream `v0.0.7` commit, recorded for provenance only.

**Last merged upstream release:** v0.0.10, `0cdcd62f93e4f37bdce5ebd729cd7fcabc402f24`

Do not pin an upstream commit here. Upstream releases reach the plugin through a merge in the fork.

---

## Fork URL

> **CURRENT PIN (authoritative):** the build pins the fork at commit
> `823d619`, `main` after CERALIVE/libuvc #49.
> `scripts/check-libuvc-fork.sh` checks the two full commit IDs below against the build script.

- **Plugin pin:** `main` after libuvc PR #49. The build
  fetches the commit, not a tag or branch.
- **Tag/HEAD commit SHA:** `823d61974b7b2bc2a5b611474eeba9270ef6fac6`
- **Base SHA (provenance only):** `68d07a00e11d1944e27b7295ee69673239c00b4b`, confirmed ancestor of the pinned commit.
- **Supersedes:** `6dfb045884d126c6f6eca032a7ddf96c96f07842` (PR #48), an ancestor.
- **Library file:** `libuvc.so.0.0.10`. The SONAME is still `libuvc.so.0`.
- **Hardware:** this commit has not been run on a board or with a real camera. On 2026-12-25 the
  capture plugin ran on a ROCK 5B+ with a DJI Osmo Pocket 3 and an earlier libuvc (`81f8063`,
  the head of libuvc PR #36): all 13 modes, 24 size changes, and one unplug and replug. The results, including one failed check, are under "Board check"
  below. The fix of libuvc PR #39 ran on the same board in a small test program, with a Sony
  FX30 and the Pocket 3.

**Why this pin moved.** If all three attempts to select an isochronous video
setting fail, close checks video before resetting the interface. Only a fresh
timeout counts as silence. A camera that answers gets normal cleanup.

**Why the pin moved to `6dfb045`.** Closing an isochronous stream checks video before
each interface release, just as for bulk. In simulation a silent camera with
two interfaces and a running helper spent one second waiting for answers.
Linux can spend up to five more seconds resetting the interface during release.
About six seconds in all is an estimate, not a hardware measurement.

**Why the pin moved to `a659967`.** A bulk camera can answer the USB endpoint clear even when
its video controls have stopped answering. After a bulk stop, libuvc now checks
video before releasing each claimed interface. A refusal gets normal cleanup.
On a timeout (500 ms), it skips the interface reset and lets the helper return
the camera to the driver after close. Without a helper, close can still wait
for the driver. The check also affects working cameras that answer too late.
This was tested with simulated cameras only.

**Why the pin moved to `62eaabd`.** CERALIVE/libuvc #45 adds `uvc_check_response()`, and opening a camera no
longer reads its names. The element asks every camera once, right after it opens it, and gives it
2 s. If no answer comes, it closes the camera, and the start fails with `UVC_ERROR_TIMEOUT`. A
reopen during recovery does the same and goes on to its next try. The question is a video request,
so a camera that hangs but still answers the basic requests of every USB device counts as silent too.

The engine checks every camera of a stream, one after the other, before it builds the stream.
CeraUI gives up on a start after 10 s, and the engine allows 5 s for a close. Measured on 2026-12-26
with simulated bulk cameras, this plugin, and a small program with cerastream's order and limits:

| The camera answers nothing | `0d07b78` | `62eaabd` and the question |
|---|---|---|
| Ordinary start on it: the engine gives up after | 13.3 s | 2.5 s |
| Start on another camera, this one as a backup: extra time | 13.3 s | 2.5 s |
| Each try to get it back during a stream, on the engine's main loop | 13.8 s | 2.5 s |
| Verified start by USB address: the close | 14.5 s | 0.0 s |
| Verified start by position: the close | 20.5 s | 0.5 s |
| Verified start by vendor and product: the close | 23.5 s | 3.5 s |
| Stop of a camera that fell silent during the stream | 1.5 s | 1.5 s |

The 2.5 s does not include waiting for the system driver to release the camera.
That wait can happen before the first video request. The plugin now gives discovery,
open and the question together at most 4 s per try, less if the reset budget runs out.
Stop interrupts this wait during recovery. The worker keeps the context and closes
any late handle before another try can claim that address. This does not bound
the close of a running stream.

The first row is the engine's own check, which already fails the start. A camera that answers only
basic requests gave the same 2.5 s and 0.0 s. Restarts of a camera that needs its video endpoint
cleared still worked, 20 of 20 on the same and on a new pipeline.

What it costs:

- **A camera whose first answer takes more than 2 s is refused.** So is one that ignores just this
  request instead of refusing it. None is known, but no real camera has been asked yet. Start the
  DJI Osmo Pocket 3 and the Sony FX30 with it at the next board check.
- A slow camera has one more question to answer, but no names. One that takes 0.7 s for each answer
  started after 6.3 s instead of 14.0 s, one that takes 1.2 s after 10.8 s instead of 12.6 s.
- **Not covered by `62eaabd`:** a camera that hangs during a stream but still answers basic
  requests. Stop took 30 s with a simulated kernel driver. This led to the bulk stop check above.

**Why the pin moved to `0d07b78`.** CERALIVE/libuvc #42, #43 and #44 limit how long the library waits for a
camera that is plugged in but answers nothing. The engine allows a stop 5 s during a settings
change. Measured on 2026-12-26 with this plugin and a simulated bulk camera that falls silent
while it streams:

| Step | `19d257b` | `0d07b78` |
|---|---|---|
| Stop | 15.0 s | 1.5 s |
| Start again, camera still silent, chosen by USB address | No result after 30 s | `UVC_ERROR_TIMEOUT` on the bus after 18.5 s |
| The same, chosen by position | No result after 30 s | `UVC_ERROR_TIMEOUT` on the bus after 24.5 s |
| Stop after that | Not reached | 1.0 s |
| Start once the camera answers | Not reached | 6 of 6 gave pictures |

A camera that takes 0.2 s or 0.9 s for each answer starts as fast as before. What else changes:

- **A camera that needs more than 5 s for one setup answer can no longer be started.** None is
  known.
- **A silent camera gets its kernel driver back after the close, not during it.** A helper process
  does that, or the close itself if the helper is gone. Until the driver is done, which can take
  about half a minute, nobody else can open that camera. A search by vendor and product, by serial
  number or by position opens every camera, so it can wait that long too. A camera chosen by its
  USB address is not affected by another one.
- **A camera that needs more than 0.5 s for an answer counts as silent at a stop.** It is then closed
  without the reset of its interfaces, and the helper gives it back to the kernel driver.
- **That revision did not check isochronous cameras at release.** The current pin does.

The pin also brings in libuvc PR #40 (`ceralive-v0.0.10.2`), which resends the format when a
stopped bulk stream restarts on the same stream handle. The plugin opens a new one on each start,
so it does not use that. PR #41 changes only docs.

**Why the pin moved to `19d257b`.** CERALIVE/libuvc #39 clears the halt state of a bulk camera's video
endpoint when its stream stops, as Linux and Windows do. Some cameras give no picture at a
later start without it. With the test program on a ROCK 5B+, 24 of 24 starts of the FX30
after a stop gave a picture with the change. The failures without it, 4 of 4, were seen
earlier the same day, not in one side-by-side run. The Pocket 3 restarted 20 of 20 times
with and without it. The FX30 sent MJPEG and NV12, which this plugin
does not take, so that result does not show an FX30 working here. With that pin, a camera that is
plugged in but does not answer the request made a stop take up to five seconds longer.

**Why the pin moved to `9f9e0a5`.** CERALIVE/libuvc #36 delivers compressed pictures whole when a
camera states its sizes too low. The picture buffer grows up to four bytes per pixel,
at most 128 MiB. A picture that the library cannot tell to be whole is dropped. With
about 22 slices per picture a good picture can be dropped about every 17 to 40 minutes
at 30 fps; with about 4 slices none were.

CERALIVE/libuvc #37 makes two small changes. The exact interval call now accepts a payload
above the camera's `GET_MAX`, which can still belong to a smaller mode that was set before.
`uvc_close()` also handles the events of a USB context that the program supplied. That one
does not affect the plugin, which lets libuvc create its context. PR #38 changes only docs.

**Why the pin moved to `01bb4af`.** It brought in upstream v0.0.10 and the fork's PRs #20 to #34.
What matters to the plugin:

- An encoding unit no longer makes the library refuse a UVC 1.5 camera. The unit is
  skipped, so its controls are not available.
- If a streaming interface has no descriptors of its own, those of its first endpoint
  that has any are read. Neither change guarantees that a camera opens: it can still be
  refused for another reason.
- UVC 1.5 cameras get the 48-byte setup request of their specification, without a
  second try at 34 bytes.
- `uvc_get_stream_ctrl_format_size()` accepts a payload above the camera's `GET_MAX`.
  The exact interval call still refused it, until libuvc PR #37. The probe behind `max-payload`
  still refuses one above a nonzero limit. `camera-compat.md` §3 explains which modes use
  which call.
- A compressed picture above the camera's own `dwMaxVideoFrameSize` was dropped whole
  instead of cut. libuvc PR #36 replaces this: such a picture now arrives whole.
- If the first USB transfer of a stream start is refused, the error is now I/O, no
  permission, unplugged, busy or out of memory, and `UVC_ERROR_OTHER` for any other
  cause. All of these were `UVC_ERROR_IO`. Once the first transfer is accepted, the
  start succeeds even if a later one is refused, as before.
- Pan, tilt and zoom writes fail when the camera takes none of their bytes. The old
  pin reported that as success.
- `uvc_get_spec_version()` reports the camera's UVC version. The plugin does not call
  it. The guard checks for it because it is only in forks that merged upstream's releases.
- CERALIVE/libuvc #34 (`01bb4af`): `uvc_get_format_descs()` returns `NULL` instead
  of crashing when the camera's control header links no video stream. libuvc reads
  each status or button callback and its context together under a lock, then calls
  it after releasing the lock. Still-image size queries now send `GET_MAX` to the
  selected streaming interface. Before, an empty request block sent it to interface 0.

The fork's `CHANGELOG.ceralive.md` has the full list.

**Board check, 2026-12-25.** A DJI Osmo Pocket 3 in H.264 on a ROCK 5B+, with plugin
PR #44 and `81f8063`. The camera filmed noise, and for one check a video on a screen.

| Check | Result |
|---|---|
| 13 modes, about one minute each | All streamed. No cut, missing or lost picture after the first two seconds |
| Pictures above the stated size | Whole at 1280x720, 25 fps: 21 in one minute, the largest at 118%. In the recordings of the other modes none was above it after the first two seconds |
| 24 changes of picture size | **FAIL as written**, because one of ten stills was damaged. It shows the last picture before Stop, which was cut. The new size came through each time. In 22 of 25 sections of the received stream the last picture before a change or Stop was cut, and also with an older build without PRs #36 (libuvc) and #44 (plugin). The owner chose to merge. **Found on 2026-12-26: the test recorder cut it.** It drops the last 2 s when the sender closes. With simulated cameras, libuvc and this plugin cut no last picture |
| 20 stops and starts | Passed, no memory growth. Measured with a memory setting that is not the shipped one |
| One unplug and replug | Reported at once, and the picture came back |
| The hold after a lost picture | **Not shown.** The loss test lost no picture. Two holds began during the size changes, but the stream was closed about 0.05 s later |

Not covered: H.265, a second camera and the Orange Pi.

**Board check, 2026-12-24.** A DJI Osmo Pocket 3 at 1920x1080 H.264, 30 fps, on a
ROCK 5B+. The board ran a hand-installed test build of the engine, the same for both
packages. Each check was tried once with each package:

- **Original:** the package that was on the board, with fork commit `e6620fa` and a
  plugin from before plugin PRs #36 and #38.
- **Candidate:** the package that the checks of plugin PR #37 built with `01bb4af`,
  before that branch was rebased onto plugin PR #39.

| Check | Original | Candidate |
|---|---|---|
| Stream for 10 minutes | Passed, no stalls | Passed, no stalls |
| Stop and start five times | Passed, two lost-source events | Passed, two lost-source events |
| Unplug while live | Black picture, stream stayed up | Same |
| Replug into the same port | **Failed.** The picture stayed black with `device_busy`. Stop then failed too and needed a service restart | Passed. The picture came back |
| Camera back with the kernel driver after Stop | Not possible after the failed replug | Passed |
| Negotiated caps and reported pan, tilt and zoom ranges | Recorded | Identical |
| Switch to an MJPEG webcam, which does not use this plugin, and back | Not run | Passed. The Pocket 3 stayed open during the switch, so this does not show a close and reopen with the new library |

The replug result is one try with each package, and the plugin changed along with
libuvc. It does not show which change made the difference, or that a replug always works.

The candidate logged `dropped an oversized parameter set` once, the original did not.
The camera's data was not captured, so the cause is unknown.

**Not run in that check:**

- a second H.264 or H.265 camera (none was available)
- other resolutions and frame rates, and resolution switches
- layouts with two cameras
- the Orange Pi
- a forced kill of the capture process
- USB traffic checks
- the frame rate measured at the receiver
- the new plugin with the old library
- the branch after its rebase onto plugin PR #39

**Build requirements.** The fork now needs CMake 3.21 and libusb 1.0.21. Trixie and
Bookworm have both. The old `CMAKE_POLICY_VERSION_MINIMUM` flag is gone, since the
fork no longer asks for CMake 3.1.

**Pin downstream builds by SHA** (the value `FORK_SHA` carries at `scripts/build-libuvc.sh`):

```
GIT_REPOSITORY https://github.com/CeraLive/libuvc.git
GIT_TAG        823d61974b7b2bc2a5b611474eeba9270ef6fac6   # main after PR #49
```

### Historical pin: `e6620fa`

- **Release tag:** None. `main` after PR #19.
- **Tag/HEAD commit SHA:** `e6620fa0ba59caa74c21aa180eab0b2b21adaf2b`
- **Supersedes:** `6143e9b3c593bc42e7420ca8a684aac45f68de1f` (PR #17), an ancestor.

**Why that pin moved.** PR #18 lets a frame callback learn that its stream is
lost. A stream started with `UVC_STREAM_NOTIFY_LOSS` (0x02) also calls the
callback once with a NULL frame, on its usual thread, when a poll would report
the loss: the byte limit, eight stalled requests in a row or the end of the last
transfer. Reports not yet delivered can merge into one, and stopping or
restarting the stream drops them. Flags 0 and 1 still deliver only frames. The
same PR orders retries and polls with Stop, refuses a negative whole frame rate,
returns the claim error from `uvc_get_stream_ctrl_format_size()`, reads
descriptors by interface number and within their length, and refuses unusual
descriptors instead of crashing. The fork's `CHANGELOG.ceralive.md` has the details.

**The library source equals PR #18's merge, `c948821`.** PR #19 changes only
one test's time limit: `libuvc.frame.cost_bulk`, a CPU-bound sweep, reached its
5 s CTest limit under UndefinedBehaviorSanitizer on `main` at `c948821` (Actions
run 50807451307), so it now has 60 s. `src/` and `include/` are identical, and
every CI job passed at `e6620fa` (Actions run 50815277895).

**Earlier fixes retained.** PR #17 notifies polling callers when a running
stream loses its last transfer. Whole frames per second cannot distinguish 30000/1001
from 30 reliably. `uvc_get_stream_ctrl_format_size_interval()` lets the plugin
request the advertised interval and check the reply. The fork also clears the
previous event thread's stop flag before restarting it on a reused context.
It retains PR #7's status transfer cleanup and interface release on close.
This pin also includes libuvc PRs #8, #9 and #10, so by default libuvc starts
a small helper process that returns the camera to the kernel driver if the capture process is killed.

### Historical pin: `ceralive-v0.0.7.9`

- **Release tag:** `ceralive-v0.0.7.9` (descriptor scanner length bounds on top of the UAF/lifetime hotfix rounds)
- **Tag/HEAD commit SHA:** `ada082b5009e38a89eb7cd6176683b508cd99ff5`

See the "v0.0.7.8 Addendum" section below for the full v0.0.7.4→v0.0.7.8
hotfix chain. The v0.0.7.2 record follows.

---

- **Fork URL:** `https://github.com/CeraLive/libuvc`
- **Clone (HTTPS):** `https://github.com/CeraLive/libuvc.git`
- **Visibility:** PUBLIC (no auth required to clone)
- **Default branch:** `main`
- **Release tag:** `ceralive-v0.0.7.2` (hardening release: CVE-2026-1991 guard + robustness backports)
- **Hardening branch:** `harden/2026.6` (rebase-merged into `main`)
- **Tag/HEAD commit SHA:** `eae7f49c2978b6cdb21edc61fde006195588fec7`
- **Base SHA (provenance only):** `68d07a00e11d1944e27b7295ee69673239c00b4b` — confirmed ancestor of HEAD.

**Pin downstream builds by SHA**, not by branch or tag name (tags/branches are mutable):

```
GIT_REPOSITORY https://github.com/CeraLive/libuvc.git
GIT_TAG        eae7f49c2978b6cdb21edc61fde006195588fec7   # main, tag ceralive-v0.0.7.2 (rebased from harden/2026.6; was 90cc679 pre-rebase)
```

Commit history on the fork (base → HEAD):

| SHA | Commit |
|-----|--------|
| `68d07a00` | `version 0.0.7` (upstream base, provenance only) |
| `2f32812`  | `feat(uvc): add UVC 1.5 support and configurable auto-detach kernel driver` |
| `d460f97`  | `feat(uvc): add H.265/HEVC format support` |
| `21bc89a`  | `docs(ceralive): record fork provenance and document auto-detach option` (tag `ceralive-v0.0.7.1`) |
| `f4af02a`  | `fix(stream): accept smaller max payloads than requested (backport upstream 047920b)` |
| `eae7f49`  | `fix(security): guard uvc_scan_streaming NULL-deref (CVE-2026-1991) + backport e001f04` (current pin on `main`, tag `ceralive-v0.0.7.2`; was `90cc679` on `harden/2026.6` pre-rebase) |

The `LIBUVC_AUTO_DETACH_KERNEL_DRIVER` CMake option (Hunk A caveat) is implemented
in commit `2f32812` (default `ON`); the UVC 1.5 header (Hunk B) and H.265 support
(Hunk C) are unconditional. `LICENSE.txt` is byte-identical to the base (BSD-3-Clause
preserved verbatim). Standalone build verified (`cmake . && make`).

Standalone build and license parity were verified before pinning this fork SHA.

Tasks 17/22/23 may now pin the SHA above.

---

## v0.0.7.3 Addendum (Task 9/13, 2026-07-02)

This section records the next release on top of `ceralive-v0.0.7.2` above. It
does not modify any row in the "Fork URL" or "Commit history" sections above;
those remain the historical record of how the fork reached `v0.0.7.2`.

- **New release tag:** `ceralive-v0.0.7.3` (hardening release: 8 additional robustness backports)
- **Tag/HEAD commit SHA:** `6210f2f64965af532440be357e6971b9b618797f`
- **Hardening branch:** `hardening/v0.0.7.3` (true fast-forward merge into `main`, so the merged main SHA, branch tip, and tag target are identical)
- **Current pin:** `scripts/build-libuvc.sh` `FORK_SHA` in `gstlibuvch264src`

```
GIT_REPOSITORY https://github.com/CeraLive/libuvc.git
GIT_TAG        6210f2f64965af532440be357e6971b9b618797f   # main, tag ceralive-v0.0.7.3
```

New commits landed on `hardening/v0.0.7.3` since `ceralive-v0.0.7.2` (`eae7f49`):

| SHA | Commit | Backlog ID(s) |
|-----|--------|-----|
| `3195bbc` | `fix(stream): retry alt-setting on failure; free metadata buf in stream_close (upstream #293, #295)` | A1, A3 |
| `001e8d3` | `feat(stream): runtime-configurable transfer buffer count; fail loudly on zero submitted transfers (#291)` | A2 |
| `5df5401` | `fix(device): repair degenerate frame descriptors (zero buffer size / bad default interval)` | A4 |
| `ab49e21` | `fix(stream): bounded wait in uvc_stream_stop; return TIMEOUT instead of hanging` | A5 |
| `69c7da8` | `fix(stream): zero GET_MAX payload fallback; corrupt/oversized payload guards (#277/#184/#212 + saki 9e95b8a)` | A7, A9 (A8 folded into A9) |
| `9874f4c` | `fix(device,stream): preserve VC-header dwClockFrequency (A12); A13 confirmed no-op` | A12 |
| `6210f2f` | `chore(release): finalize CHANGELOG for ceralive-v0.0.7.3` (doc-only) | — |

Skip-equivalent items in this wave (A6, A10, A11, A13) and the plugin-only
item (A14, a `gstlibuvch264src` quirk seam rather than a fork patch) are
detailed in `libuvch264src/docs/notes/camera-compat.md` §3, which is the
authoritative provenance table for this hardening wave. Ancestry gates
(`68d07a00e11d1944e27b7295ee69673239c00b4b` and `eae7f49` both ancestors of
`6210f2f`) hold; `LICENSE.txt` remains byte-identical to the base.

Full detail: see `libuvch264src/docs/notes/camera-compat.md` §3 and the fork's
`CHANGELOG.ceralive.md`.

---

## v0.0.7.8 Addendum (post-release UAF/lifetime hotfix rounds)

This section records five emergency hotfix rounds landed on `main` on top of
`ceralive-v0.0.7.3` (`6210f2f`). They were surfaced by an adversarial
code-quality review of the new bounded `uvc_stream_stop()`/A5 teardown path,
which caught a use-after-free chain reachable when a stop-timeout leaves an
event/handler thread alive while teardown proceeds. Each round is a single,
narrowly-scoped commit; none change default behavior. This addendum does not
modify the v0.0.7.2 or v0.0.7.3 records above.

- **Current release tag:** `ceralive-v0.0.7.8`
- **Tag/HEAD commit SHA:** `71588dbc23c5204e07c575c3b2ae6ac7ee9bf90d`
- **Current pin:** `scripts/build-libuvc.sh` `FORK_SHA` in `gstlibuvch264src`

```
GIT_REPOSITORY https://github.com/CeraLive/libuvc.git
GIT_TAG        71588dbc23c5204e07c575c3b2ae6ac7ee9bf90d   # main, tag ceralive-v0.0.7.8
```

Hotfix chain (v0.0.7.3 → v0.0.7.8), each on top of the previous:

| Tag | Fix |
|-----|-----|
| `ceralive-v0.0.7.4` | UAF hotfix: quarantine `strmh` on the A5 stop-timeout path in `uvc_stream_close` so a late transfer callback cannot deref freed stream state. |
| `ceralive-v0.0.7.5` | `devh` lifetime hotfix: quarantine `devh` in `uvc_close` so a late `LIBUSB_TRANSFER_COMPLETED` callback deref of `strmh->devh->is_isight` is lifetime-safe. |
| `ceralive-v0.0.7.6` | Context lifetime hotfix: quarantine `uvc_context` so `uvc_exit` skips `libusb_exit`/free and `uvc_open_internal` skips a duplicate handler thread while a stop-timeout event thread still runs on `ctx->usb_ctx`. |
| `ceralive-v0.0.7.7` | Handler-thread guard: gate `uvc_close`'s last-device `kill_handler_thread`/`pthread_join` on `!has_quarantined_device` so a normal close of a device reopened on a quarantined ctx never kills the surviving event thread. |
| `ceralive-v0.0.7.8` | Safe iteration: `uvc_exit` iterates `ctx->open_devices` with `DL_FOREACH_SAFE` so `uvc_close` freeing the current device does not leave the loop increment reading a freed node's `next` pointer (pre-existing general defect, reproducible with 2+ devices open, with or without quarantine). |

Ancestry gates (`68d07a00e11d1944e27b7295ee69673239c00b4b`, `eae7f49`, and
`6210f2f` all ancestors of `71588dbc23c5204e07c575c3b2ae6ac7ee9bf90d`) hold;
`LICENSE.txt` remains byte-identical to the base. Full per-round detail lives in
the fork's own `CHANGELOG.ceralive.md` and in
`libuvch264src/docs/notes/camera-compat.md`.

---

## Changes carried by the fork

### Auto-detach kernel driver

**File:** `src/device.c`, function `uvc_wrap()`  
**Change:** Calls `libusb_set_auto_detach_kernel_driver(usb_devh, 1)` immediately after the handle is validated.

**Rationale:** Without this, `uvc_open_internal` fails when the `uvcvideo` kernel driver is already bound to the device's UVC interfaces. The libusb auto-detach API (available since libusb 1.0.20) detaches the kernel driver when an interface is claimed and re-attaches it on release. This is a portable, userspace-only fix that doesn't require `CAP_SYS_ADMIN` or manual `libusb_detach_kernel_driver` calls.

**Upstream candidacy:** Strong. This is a general correctness fix for any libuvc consumer on Linux. Recommended for upstreaming later; actually submitting is out of scope for this task.

The fork makes auto-detach configurable through `LIBUVC_AUTO_DETACH_KERNEL_DRIVER` (default `ON`).

### UVC 1.5 headers

**File:** `src/device.c`, function `uvc_parse_vc_header()`  
**Change:** Accepts `0x0150` and reads the clock frequency.

**Rationale:** Newer UVC devices (including some DJI action cameras) report `bcdUVC == 0x0150` in their VideoControl interface descriptor. Stock libuvc rejects these with `UVC_ERROR_NOT_SUPPORTED`. This is a pure additive parser fix with no behavioral side effects for existing devices.

**Upstream candidacy:** Strong. Pure additive, no regressions possible. Recommended for upstreaming later; out of scope here.

### HEVC format support

**Files:** `include/libuvc/libuvc.h`, `src/stream.c`  
**Changes (four additions):**
1. `UVC_FRAME_FORMAT_H265` added to `enum uvc_frame_format` in the header.
2. `UVC_FRAME_FORMAT_H265` added to the `UVC_FRAME_FORMAT_COMPRESSED` abstract group (count bumped from 2 to 3).
3. `FMT(UVC_FRAME_FORMAT_H265, {'H','2','6','5',...})` entry added to the format table in `src/stream.c`.
4. H.265 frames use the common compressed-frame path with `frame->step = 0`.

**Rationale:** The H.265 support ported from BELABOX is required for `InputKind::UvcH265` in cerastream.

**Upstream candidacy:** Reasonable. Additive, no regressions. The HEVC GUID used here should be verified against the UVC specification before submitting upstream. Recommended for upstreaming later; out of scope here.

---

## Rollback Mechanism

Roll back to an older CeraLive fork commit that provides both required calls
and retains the descriptor guards. Update the build pin and this ADR together
and rerun the guards and tests. Otherwise restore the previous plugin package
with its matching library.

To restore `6dfb045`, revert the failed-start pin change including its guard and test.

To restore `a659967`, also revert the isochronous stop pin change including its guard and test.

To restore `62eaabd`, restore its matching plugin and library together. That pair
lacks both the check after a bulk stop and the interruptible reopen.

To go back from `62eaabd` to `0d07b78`, revert the PR that pinned `62eaabd`. That also removes the
question from the element and its check from the guard and both builds.

To go back further to `19d257b`, also revert the PR that pinned `0d07b78`. That also removes the
setup limit check from the guard.

To go back further to `9f9e0a5`, also revert the PR that pinned `ceralive-v0.0.10.1`. That
also removes the endpoint check from the guard.

To go back further to `01bb4af`, also revert plugin PR #44. That also removes the
whole-picture check from the guard and the hold after a lost picture. Do not keep the hold
with `01bb4af`: a key picture above the stated size would count as a loss there.

To go back further to `e6620fa`, also revert the 0.0.10 pin PR. That restores the library
file name in `tests/package-contract.sh`, the two extra checks in
`scripts/check-libuvc-fork.sh` and the CMake policy flag, which every older fork needs with
CMake 4.

---

## License

libuvc is BSD-3-Clause. The fork must preserve the original `LICENSE` file and all copyright notices verbatim. CeraLive additions are also BSD-3-Clause. No license change is permitted.

---

## CI Guard Requirements


1. **SHA pinning:** Pin the selected fork release by commit SHA, not by branch name. Branch names are mutable.
2. **Reproducibility:** Two independent builds from the same SHA must produce byte-identical libuvc shared objects (modulo build timestamps embedded by the toolchain, if any).
3. **Required capabilities:** The pin guard must reject a matching pin without exact intervals, the lost-stream notice, `uvc_get_spec_version`, version 0.0.10, whole compressed pictures, the video endpoint clear on stop, a time limit on setup requests, `uvc_check_response` or the video check after bulk and isochronous stops and failed isochronous starts. It must also reject an ADR that documents another commit than the build uses.
4. **No credential requirement:** Because the fork is PUBLIC, no `GIT_CREDENTIALS` or deploy keys are needed in CI. CI must confirm the clone succeeds without authentication.
5. **Test suite green:** All existing ctest targets must pass against the fork-sourced libuvc, including sanitizer variants.

---

## Reproducibility Requirements

- The fork's commit history is append-only. No force-pushes to the branch used by build files.
- Docker and CMake share the single pin in `scripts/build-libuvc.sh`. Keep it consistent with this ADR.

---

## Divergence Tradeoff

CeraLive keeps its own changes on top of upstream's releases. Where the two disagree, the fork's `CHANGELOG.ceralive.md` says which behavior it keeps and why.

This is acceptable because:
- Upstream releases again, so its fixes arrive with a merge instead of one cherry-pick at a time.
- Only release tags are merged, and the plugin pins one commit. Nothing from upstream reaches a package without a change to that pin.
