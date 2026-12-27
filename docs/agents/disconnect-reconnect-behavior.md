<!-- Moved verbatim from AGENTS.md on 2026-10-05 by lean-rules-docs-landing-latam -->

## DISCONNECT / RECONNECT BEHAVIOR

**Wedged-device recovery (enabled by default, one-shot per silence episode).** Sustained silence has TWO causes that are indistinguishable from inside `create()`: the device was unplugged, or it is still fully present but **wedged** — enumerated, answering every control transfer (descriptors, probe/commit, PTZ), yet delivering nothing on the streaming endpoint. Measured on a DJI Osmo Pocket 3 (`2ca3:0023`) after the holding process died without `uvc_close()`; reproduced identically through libuvc AND through the kernel `uvcvideo` driver, which is what proves it is device state and not an element bug. **A close/reopen does not clear it — only a USB port reset does.** With the default `auto-port-reset=true`, `create()` runs `gst_libuvc_h264_src_recover_wedged_device()`: ONE `libusb_reset_device()` on the live handle, then a **readiness-driven** return to streaming — poll `uvc_find_devices()` on a micro-backoff until the device re-enumerates, reopen, restart, and require an **actual delivered frame**. With `auto-port-reset=false`, it skips the reset and falls through to the normal disconnect error. Notes:

- **libuvc's loss notice starts the same recovery at once** (see Disconnect detection below). It is the same episode for the one-shot, so a notice and the silence after it never cost two resets.
- `LIBUSB_ERROR_NOT_FOUND` counts as **success** — libusb returns it when the reset re-enumerated the device, which is the outcome we want. **libusb returns the same code for a camera that was just unplugged**, as long as it has not seen the removal itself; after that it returns `NO_DEVICE`. The loss notice starts the reset within milliseconds of an unplug, so either answer can come. The fresh enumeration after the reset tells them apart, see **Exact `bus:` sessions**. Any other non-zero status means the port reset did not happen, so the device really is unreachable and the disconnect error surfaces as before.
- **A successful `uvc_start_streaming()` is not proof of recovery.** A reopen issued too soon after the reset returns OK from both `uvc_open()` and `uvc_start_streaming()` and then delivers zero frames — indistinguishable from the wedge just cleared. libuvc exposes no readiness API, so a **delivered frame is the readiness signal**; the recovery waits for one and, if the reopen came too early, tears it down and tries again. The proving frame is pushed back to the queue front, so it is never dropped.
- **No device-measured timing constant is encoded anywhere.** The recovery ends the moment frames actually flow, so a device that comes back in 200 ms costs 200 ms. `reset-settle-max-ms` (default 8000) budgets the element's own readiness loop, not the synchronous libuvc teardown between attempts (see the property docs — measured worst case ~22 s against an 8 s budget). The re-enumeration poll backs off 25 → 200 ms and is interruptible, so a NULL/PAUSED transition never waits it out.
- **The libuvc context is re-created on the recovery path.** MEASURED: after a real port reset the device re-enumerates, and a context held open across that reset can no longer open it — a freshly started process streamed again 14.4 s in while the element, on its original context, could not reopen at all inside a 30 s budget. `uvc_exit()` + `uvc_init()` is what makes the recovery equivalent to the fresh process that demonstrably works; it took the measured recovery from *never* to **288 ms**.
- It is **still one port reset per silence episode, not the `reconnect` ladder**. Retries inside the budget are reopens only — the reset itself never repeats. `reconnect` remains the property that buys the 1/2/4/8/16 s retry schedule; when `reconnect=true` that path runs instead, under the rules for **Reconnect** below.
- The one-shot re-arms only after the device has PROVEN it recovered (`reset-rearm-frames`, default 30 — ~1 s at 30 fps). Re-arming on the first frame back lets a device that emits one frame and re-wedges reset the port forever.
- **Nothing new starts once the budget is spent.** Every wait between polls and reopens ends at the deadline at the latest, even if it begins late, and the wait for the first picture is cut to the time left. The deadline is checked before each enumeration, read of a candidate's descriptor (which opens it), open, question whether the camera answers, negotiation and start, including the optional payload probe, its clean fallback and that fallback's `INVALID_MODE` retry, and again after a log line that comes first. A picture that only turns up after the deadline is not accepted. One that was there when a reopen's own second ended still counts while the budget lasts, even if the thread got to it late. A libuvc call already running is never interrupted.
- **Opening can block before the first request.** Each lookup, open and answer check shares a 4 s wait, capped by the remaining reset budget. Unlock cancels handoff, not the native call. A cancelled worker owns the context until it closes any late handle, drops the device and exits libuvc. It never uses the element. Reserve the selector and resolved address across elements until cleanup ends. If the driver never returns, that worker and reservation remain. Do not escalate to a port cycle while the worker owns the context.
- **Concurrent starts** wait for a live reservation on the same selector or resolved address within their original deadline. They neither share a handle nor wait behind cancelled cleanup. Unlock also wakes a start waiting for its turn.
- **A camera that answers nothing is asked nothing else.** An open that is still wanted gets one `uvc_check_response()` with a limit of 2 s. After a timeout the camera is closed. The start then fails, and a recovery goes on to its next try. Any other error of the question is no silence: the next request reports it.
- Proof is a delivered picture with slice data in it. Parameter sets, SEI, a slice header with no data behind it and anything the IDR gate holds back do not count. Units queued ahead of that picture are delivered before it, in order. The same rule ends a reconnect.
- Cost to a genuinely absent device: nothing if the reset fails or the camera was selected by its exact `bus:` address, as cerastream does. Any other selector could still match the camera under a new address, so when the reset answered `NOT_FOUND` an unplugged camera costs the budget.
- Real-hardware coverage: `tests/board/wedge-recovery.sh` (manual, board-only, never registered with ctest) induces a real wedge with a gated SIGKILL and measures reset-to-advancing-frames against the bound.
- **When the reset itself does not take**, the opt-in `deep-port-recovery` rung escalates once more (see its property docs). It is default-off, sits strictly below the reset in the ladder, and is skipped entirely whenever the reset already recovered the device.

**Disconnect detection (always on):** Every stream starts with libuvc's `UVC_STREAM_NOTIFY_LOSS`, so libuvc calls the frame callback once with a NULL frame when it sees the stream lost: the end of its last transfer (an unplug), eight stalled requests in a row, or the bytes of eight maximum-size frames without a picture. The callback must not call libuvc, so it only queues a loss notice behind the pictures delivered before it. Those still go out first; the notice itself never goes downstream. `create()` takes the notice as a confirmed disconnect at once, under the same `auto-port-reset`, one-shot and `reconnect` rules as silence. A notice from a stream the element stopped never counts: Stop joins libuvc's callback thread, and the queue is drained or replaced before anything waits on it again. A flush drops a queued notice with the queue, and the silence count then applies.

A loss libuvc cannot see, such as a camera that just stops sending, still goes quiet (in callback mode libuvc passes no NULL frame for it; Task 4 spike). `create()` therefore also infers a disconnect from sustained silence: it counts consecutive `g_async_queue_timeout_pop` timeouts (each `TIMEOUT_DURATION` = 1 s), and after `DISCONNECT_TIMEOUT_COUNT` (5) in a row — i.e. ~5 s with no frame — it treats the device as gone. The counter resets on every real frame and in `start()`, so an isolated gap never trips it. It also resets while pictures are [held back after a loss](output-buffer-contract-alignment-au.md#lost-pictures): the camera did send those. On a confirmed disconnect with `reconnect=false` (the default), it posts `GST_ELEMENT_ERROR(RESOURCE, READ)` and returns `GST_FLOW_ERROR`; downstream (cerastream) handles the error.

**Reconnect (opt-in, default off):** When `reconnect=true`, a confirmed
disconnect first triggers an in-element reconnect. The native teardown runs
`uvc_stop_streaming()` → `uvc_close()` → `uvc_unref_device()` and closes the
libusb handle once. Legacy selectors then re-resolve `index` on a fresh list.
After reopening, the element negotiates the same geometry and restarts
streaming. The 1, 2, 4, 8, and 16 s backoffs are interruptible; exhausting
them falls through to the disconnect error. A successful reopen re-arms
the IDR gate and PTS baseline.

A reopen that starts streaming still costs its attempt until a picture arrives.
If none does within the same five seconds that detect a disconnect, the next
attempt follows on the next backoff. A loss notice from the reopened camera ends
those five seconds at once. Five attempts without a picture end in the
disconnect error, about 61 s after the last picture if every reopen succeeded but
stayed silent, or about 31 s if each reopened camera reported its loss at once.
Inside the wedge recovery a reopen keeps its full second for a picture even if it
reports its loss, so a camera that fails at once still costs one reopen per second
of `reset-settle-max-ms`. A picture after those five seconds is too late. The first one handed
downstream ends the count, and a later silence gets all five again. A stop or flush
ends any of these waits at once and wins over the error. If a reopened camera was still
open then, playing on gives the same camera five new seconds for a picture. Its attempt
stays used, and units without a picture neither end that wait nor make it longer.

A reopened camera is asked for the frame interval that was in force, and its answer is
checked as at the first start. If it answers with another rate that it lists and that is
allowed, caps, buffer duration and latency change before it starts, so before its first
picture. The next reopen asks for that rate. If the rate is not allowed or downstream
refuses its caps, the camera is closed without a start and the attempt is used up. The
same holds for reopens after a port reset. The new camera's pixel limit applies even if
its interval is unchanged.
See [frame rates](properties.md#frame-rates-in-the-caps).

A flush proves nothing about the camera. If it takes the first picture away before
that is handed downstream, the attempt stays used and the same camera goes on. A flush
already over again does not end the wait for the first picture or make it longer.
Nothing taken from the queue before a flush is delivered after it.

**Exact `bus:` sessions:** Unlike the legacy selectors, reconnect and soft
USB reset retry the bus/address from Start without consulting the current
`index` property or falling back to another selector. Deep sysfs port recovery
is not used for this mode; it could act on a different occupant of the port.
The engine must re-resolve and admit a fresh Start once the address changes.

After a reset, the first device list without that address ends the recovery, and
the disconnect error surfaces at once. A camera that comes back is a new device,
usually at a new address, and the old one can by then belong to another camera.
Waiting only kept the engine from switching to standby: before this rule an unplug
froze the picture for the whole `reset-settle-max-ms`, 8.0 s on a ROCK 5B+ on
2026-12-24. A camera that is still listed but does not open yet keeps its budget,
and a list read that returns an error proves nothing. If the worker is still
checking the list when the wait ends, the plugin cannot rule out an unplug.
It ends reset recovery without waiting for the worker, even if the list later
shows the camera. The opt-in `reconnect` ladder keeps all its rungs.

**Critical teardown constraint:** `force_usb_release()` must NOT be called before `uvc_close()` — including on the reconnect path. The spike proved `force_usb_release()` + `uvc_close()` double-closes the libusb handle. The element's teardown (in `stop()` and reconnect) lets `uvc_close()` own the single `libusb_close()` call; `force_usb_release()` only drops interface claims on the still-open handle.

---

