<!-- Moved verbatim from AGENTS.md on 2026-10-05 by lean-rules-docs-landing-latam -->

## TEST

The separate `bash tests/build-suite-contract.sh` fixture test covers matching
Trixie/Bookworm builds, mismatched suites, a non-Debian identity and missing suite
metadata (including an inherited environment value). It runs in the CI guard job.

Hardware-independent CTest suite. Examples of build shapes:

**Real module:** `test_plugin_load` checks registration. `test_uvc_quality`
loads the actual module and calls its callback with a test clock. It also
exercises the mock feeder separately. The board probe runs only synthetic
sources, synthetic USB identity files and a direct custody refusal during
`uvc_quality_selftest`. The same registration exercises schema mutations,
receipt replacement, common timing windows, shifted duplicates and the
paired measurement reducer. The [executable rules](../../tests/qa/quality_rules.py)
drive reason-specific boundary checks, including fractional input and receiver stalls,
phase sweeps, report-only diagnostics and current/companion manifest symmetry.
Keep `QUALITY_BUILD` and the private libuvc install under the checkout.
See [picture qualification](../../tests/README.md)
for the separation between a picture verdict and an optimization decision.
None of the synthetic tests is a physical verdict.
`uvc_quality_mutations` is also required. It exercises the independent
schema sweep, jittered captures, attribution and end-of-window losses
without hardware. `uvc_quality_stalls` checks measured gap overlap,
per-camera and per-stage rank comparisons, positive process CPU and
contract coverage. `uvc_quality_legs` checks asymmetric paired timing,
shared and absent serials, closing witnesses and the required rule inventory.
All four registrations have separate 90-second deadlines.

**Mock-backed module:** `test_mock_smoke` and its sanitizer variants use
the element linked to `mock_libuvc.c` via `GST_PLUGIN_PATH`.

**Static registration:** suites such as `test_au_alignment` link the element
and mock into one executable with in-process counters and configuration.
Keep the thirteen `clock_reset_` cases and their `GST_CHECKS` filters aligned with CI.
See [clock resets](../../tests/README.md#clock-resets).
Keep the twelve `au_hevc_` cases and their `GST_CHECKS` filters aligned with CI.
See [HEVC pictures](../../tests/README.md#hevc-pictures).
Keep the four `nal_scan_` cases and their `GST_CHECKS` filters aligned with CI.
See [scans](../../tests/README.md#scans).
Keep the nine `loss_hold_` cases and their `GST_CHECKS` filters aligned with CI.
See [lost pictures](../../tests/README.md#lost-pictures).
`test_cache_publish` wraps file creation and replacement. Keep its twenty-one `cache_publish_`
registrations and `CACHE_CASE` values aligned with the CI inventory check.
See [cache publication](../../tests/README.md#cache-publication).
Keep the thirty-two `cache_session_` registrations and `GST_CHECKS` filters
aligned with CI. See [cache sessions](../../tests/README.md#cache-sessions)
for first-picture and cache destination checks across mock opens.
Keep the five `cache_load_` cases and their `LOAD_CASE` values aligned with CI.
See [saved header files](../../tests/README.md#saved-header-files).
Keep the forty-six `live_headers_` cases and their `HEADER_CASE` values aligned with CI.
See [live headers](../../tests/README.md#live-headers).
Keep the sixteen `stream_control_` cases and their `GST_CHECKS` filters aligned with CI.
See [stream control](../../tests/README.md#stream-control).
Keep the twenty-four `recovery_budget_` cases and their `GST_CHECKS` filters aligned with CI.
See [recovery budget](../../tests/README.md#recovery-budget).
Keep the fifty-two `frame_rate_` cases and their `RATE_CASE` values aligned with CI.
See [frame rate](../../tests/README.md#frame-rate).
`test_socket` (plain, ASan and TSan builds) wraps five calls to hold or fail the
control socket. Keep its fifteen ownership registrations, `GST_CHECKS` filters and
`SOCKET_CASE` values aligned with CI. See [control socket](../../tests/README.md#control-socket).
`test_ptz` (the static suite build plus a TSan one) wraps the camera control calls to
fail, hold and count them. Keep its twenty-one handle, write, answer and shutdown registrations,
`GST_CHECKS` filters and `PTZ_CASE` values aligned with CI. See
[camera controls](../../tests/README.md#camera-controls).
Keep the four `mock_start_error_` cases and their `START_ERROR` values aligned with CI.
See [start errors](../../tests/README.md#start-errors).

```bash
# Run the full suite (with sanitizers)
cmake -B build -DENABLE_SANITIZERS=ON && cmake --build build && ctest --test-dir build --output-on-failure --no-tests=error

# Run without sanitizers (faster)
cmake -B build && cmake --build build && ctest --test-dir build --output-on-failure --no-tests=error

# Run a specific target
ctest --test-dir build -R "ptz_properties|ptz_capability_gate"
```

### Hosted shards

Both workflows build with sanitizers. Each job checks the full case inventory,
compares both CTest selections with it, then checks one JUnit report for
exactly one pass per selected name. Picture runs the four ledger cases at
-j 4. Capture runs the complement at -j 8. Each job checks its own complete configured inventory.

Every registration gets a separate directory under `build/test-state/` for
HOME, the GStreamer registry and TMPDIR. The check in `tests/ci_results.py`
rejects missing, repeated, relative or shared paths before either shard runs.
Keep path assignments in the CMake registration loop. Do not override them
with `ENVIRONMENT_MODIFICATION`, command-line assignments or env wrappers.
The socket fixtures set their runtime directory inside the test.
The plain and ASan NAL parser cases also need private paths: their entry point calls
`gst_init` even though the parser itself needs no pipeline. Socket and PTZ
fixtures create short, private runtime directories with random names so a
long checkout path cannot overflow the Unix socket address. Neither uses
a shared network port.

Only the teardown-order scenario
records the five waits instead of sleeping through them. Exhaustion runs
early at cost 40 and keeps real time, as do resume and IDR re-gating.

Release packaging requires both shards on both architectures in the same run.
Build Check keeps checked Trixie PR packages for three days. These artifacts
are not release inputs. Only main writes the suite and architecture Docker caches.

**TSan note:** `GST_OBJECT_LOCK` is a `GMutex` implemented with a raw futex in uninstrumented GLib. Under `ignore_noninstrumented_modules=1`, TSan cannot see the happens-before relationship, so it reports correctly-locked PTS/clock accesses as races. These are permanent TSan blind spots (not bugs), baselined in `tsan_pts.suppressions`. The behavioral deadlock/throughput tests (`pts_thread_safety`, `frame_throughput`) provide real regression coverage that the suppressions cannot mask.

**ASAN note:** `detect_leaks=0` is set for the mock-smoke variants (GStreamer one-time global allocs are noisy). The negotiate LSAN test uses `detect_leaks=1` with a targeted `__lsan_do_recoverable_leak_check()` after a warm-up window that swallows GStreamer's one-time globals.

**Dual-codec status [EXISTS].** Both H.264 and H.265 pad templates are present and asserted by the test suite. `cerastream` uses this element for both `InputKind::UvcH264` (negotiated to `video/x-h264`) and `InputKind::UvcH265` (negotiated to `video/x-h265`). The `libuvch26xsrc` factory alias reflects this dual-codec capability.

### Hardware-Independent Test Scope

Streaming tests are **mock-backed**. `uvc_quality_selftest` also loads the
real CMake module and checks the selected library against its configure-time
digest. It calls `frame_callback` with a test clock, never Start. Only the
synthetic coreelements route of the pad probe runs under CTest. See the
[runner contract](../../tests/README.md) for manifests, corpus generation,
and board gates. An explicitly requested unreadable mock ES now fails closed;
the default crafted feeder remains available when no file is requested.

**The suite proves (in software, deterministically):**
- Element registration, pad templates, property/signal surface, and caps negotiation (`test_plugin_load`, `test_compat`, `test_functional`, `test_negotiate`).
- The pure logic that does NOT depend on a real device: the Annex-B NAL parser and its count/overflow bounds (`test_nal_parse` — including the `overflow` truncation-warning and `count_bound` suites, and `search` and `search_jumps`, which compare the start-code search with a plain one and count its `memchr()` calls), the SPS/PPS path builder, cache-key snapshot, and the cache file-open NULL/missing-file path (`test_cache`, `test_live_source` `spspps_key_snapshot`/`cache_open_null_path`).
- Concurrency/teardown invariants observable in-process under sanitizers: the PTS/clock lock (`test_pts_thread_safety` TSan), the SPS/PPS-bounds clamp and cache index race (ASan/TSan), USB single-`libusb_close` teardown (`test_usb_teardown`), and the CVE-2026-1991 null-guard against the vendored libuvc.
- Frame-callback-driven behavior fed by crafted access units through the mock: PTS monotonicity, IDR gating, write-on-change caching, disconnect/unlock lifecycle.
- The lost-stream notice (`loss_notice_*` in `test_reconnect`). The mock passes the NULL frame only to a stream started with `UVC_STREAM_NOTIFY_LOSS`, as libuvc does. Recovery starts at the notice with no silent second counted, under the same one-shot reset and reconnect ladder. Pictures before it go out first, a notice from a stopped stream never counts, and the wedge recovery keeps one reopen per second.
- The `alignment=au` output-buffer contract (`test_au_alignment`): a multi-slice picture aggregates into ONE buffer both with and without an AUD in the bitstream, a second picture in the same delivery starts a new buffer, and single-slice 1080p stays byte-identical to the pre-aggregation path.
- The `transfer-buffers` property contract (`test_transfer_buffers`: sentinel/clamp/reconnect re-arm) and the vid:pid quirk table (`test_quirks`: pure lookup/limits resolution, the built-in H.264 header lookup by camera, exact size and frame rate with its shared 1920x1080 entries, the universal bounded probe-retry policy — one `UVC_ERROR_INVALID_MODE` recovers in exactly two attempts, a second one propagates after two, `UVC_ERROR_PIPE`/`NO_DEVICE` propagate after one, and a healthy device probes exactly once — the shipped Osmo `QUIRK_MAX_PIXEL_RATE` cap, a red/green pair driving `negotiate()` against the Osmo's real advertised H.264 ladder — one case pins that an UNquirked device still picks the top mode 3840x2160@60, the other that the quirked Osmo lands on its capped ceiling 3840x2160@30 — and four `quirks_synthetic_row_*` cases that exercise every caps-filter branch (discrete-list filtering, fraction-range clamping, empty-mode drop, max-fps resolution) through an INJECTED test row, so the filter machinery stays covered independently of whatever the production table happens to hold) and the negotiation-failure descriptor inventory (`test_negotiate`'s `negotiate_inventory_logged` case).

**Hardware-only, run by hand (NOT in ctest):** `tests/board/wedge-recovery.sh` induces a real wedge on a board — a gated SIGKILL of a holder that is provably streaming, matching the kill discipline the wedge investigation used — then measures reset-to-advancing-frames through the REAL `libusb_reset_device()` path and asserts it against `reset-settle-max-ms`, with a second USB port as a negative control. `tests/board/negotiation-matrix.sh` drives real-camera negotiation, phantom-mode, and sustained drills. Its fps floor uses `(AU count - 1) / (last AU PTS - first AU PTS)` so process startup is not mistaken for sustained delivery time, while every score still reports full process wall time. Missing, malformed, or fewer than two PTS samples visibly fall back to the former wall calculation. Transition scoring requires a valid commit leg: no commit AUs are INCONCLUSIVE, an element error in the subject leg is FAIL, and only a signal-free zero-AU subject remains INCONCLUSIVE. Both hardware harnesses are deliberately absent from `tests/CMakeLists.txt`; gated board operations skip (exit 77) unless `CERALIVE_BOARD_TEST=1`.

**Hardware-free board-harness self-test:** run `bash tests/board/negotiation-matrix-selftest.sh`. Its synthetic identity logs prove a 1.3 s pre-frame startup delay changes the old wall-based verdict but not the PTS-span delivery rate, pin the explicit one-frame/malformed-PTS wall fallback, and keep transition element errors distinct from a genuinely signal-free zero-AU transcript. This test does not open a camera and is safe on a development host.

**The suite does NOT prove (requires real hardware — out of scope here):**
- Actual USB enumeration, `uvc_open()`/streaming against a physical DJI/UVC camera, real bandwidth at a given `max-payload`, or real PTZ motion on a device.
- Whether a given camera actually emits multi-slice pictures or Access Unit Delimiters. The AU-alignment cases prove the element's grouping POLICY against crafted bitstreams; which shape a real DJI/UVC device puts on the wire at 1080p30 vs 2160p30 comes only from a board capture.
- Whether the installed libusb/kernel can enumerate with a real stuck camera.
  The mock verifies that exact USB start, negotiation and recovery do not open
  devices for USB strings. Both retained V4L2 start tests assert zero V4L2 opens.
- Mid-stream physical replug/reconnect timing (the backoff schedule is asserted via a test hook, not a real unplug).
- Which real USB failures reach libuvc's loss report. The mock models libuvc's NULL frame, not the transfers behind it.
- Real reset-to-advancing-frames timing. The mock pins the readiness POLICY (poll, reopen, require a frame, honour the bound) via the `MOCK_UVC_FRAME_SILENT` mode and the reset/poll hooks; the actual recovery duration on hardware comes only from `tests/board/wedge-recovery.sh`.

When adding tests, keep them inside the mock-coverable boundary above — assert software behavior the mock can deterministically drive, never a hardware outcome the mock cannot model. Real-hardware validation tracks separately (see `cerastream/docs/notes/hardware-validation.md` for the device-class profiles).

---

