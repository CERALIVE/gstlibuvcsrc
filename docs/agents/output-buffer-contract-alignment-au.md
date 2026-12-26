<!-- Moved verbatim from AGENTS.md on 2026-10-05 by lean-rules-docs-landing-latam -->

## OUTPUT BUFFER CONTRACT (`alignment=au`)

Both pad templates advertise `alignment=(string)au`, so **every `GstBuffer` the element pushes is exactly one access unit** — one displayed picture, however many NAL units the device split it into. Downstream (`h264parse`, `v4l2slh264dec`/`mppvideodec`, the muxers) trusts that claim to find frame boundaries; the element must therefore honour it rather than merely assert it.

`frame_callback()` parses one libuvc delivery into NAL units, in one scan, partitions those units into access units (`split_access_units()`), and emits ONE buffer per access unit. Boundary detection, in priority order:

- **AUD present** — an Access Unit Delimiter (H.264 `nal_unit_type` 9, H.265 `AUD_NUT` 35, both mapped to `UNIT_AUD`) *is* by definition the first NAL of its access unit, so it is an exact boundary. No heuristic involved.
- **AUD absent** — the standard fallback: a slice NAL that opens a new picture ends the access unit that already holds one. "Opens a new picture" is read from the first bit of the slice payload — H.264's `first_mb_in_slice` is `ue(v)`, whose value 0 is the single bit `1`, and H.265's `first_slice_segment_in_pic_flag` is a raw `u(1)` — so a set top bit on the first payload byte means first-slice. Emulation prevention cannot disturb that byte (a `0x03` is only inserted after two `0x00` bytes, and the preceding NAL header is non-zero for every slice).
- Any non-VCL run (SEI, parameter sets) immediately preceding a new picture's first slice belongs to the **following** access unit, so the cut is placed at the head of that run.
- A device that emits neither an AUD nor a decodable first-slice bit never splits: the whole delivery becomes one access unit. That is the same grouping a single-picture delivery gets, and it is never a mid-picture cut.

For HEVC, types 0 through 9 and 16 through 21 count as slices for both
grouping and timing. Only 19 and 20 are IDR. Every HEVC slice and every
H.264 IDR needs its full header (two bytes for HEVC, one for H.264)
and at least one payload byte, excluding trailing zeros and a terminal
start code with no following header. Shorter units retain their original
byte spans but neither open the gate nor earn a picture timestamp.
`tests/test_hevc_picture.c` checks these rules with a fixed arrival clock.

The scanner counts end markers like any other unit, but the callback excludes
them from both buffer sizing and copying. H.264 types 10 and 11 and HEVC types
36 and 37 cannot end a live stream. A delivery with only these units or no
start code queues nothing and consumes no offset or timestamp.

If the scanner skips nonzero data before the first start code and the first picture
starts with a continuation slice, the callback drops that access unit before it
can open the IDR gate or consume a timestamp or offset. The skipped bytes may
come from a cut inside a slice or its start code. The plugin does not join
deliveries. Padding zeros alone do not count as a loss, and a first slice
after leading junk is still accepted. See `tests/test_nal_scan.c`.

**Behaviour that did NOT change:**

- Single-slice 1080p — the overwhelmingly common case — is byte-identical to the old per-NAL path: its access unit is one slice, so the one emitted buffer holds exactly the delivered bytes. Pinned by the `au_single_slice_characterization` ctest case, which was written and proven green BEFORE the aggregation landed.
- Parameter sets are written immediately **before** the access unit's first slice, never at the head of the buffer, so an AUD stays the very first NAL of its access unit. Which sets go there is described under [parameter sets](#parameter-sets).
- The pre-first-IDR gate, the SPS/PPS/VPS bounds clamp, and the write-on-change cache policy are unchanged.

### Lost pictures

libuvc drops a damaged picture whole and normally still counts it in `frame->sequence`. A
picture that a slow callback did not fetch in time is counted as well. The next picture then
shows a gap. A frame that the element itself drops because it has no memory to list its
NAL units counts as a gap too.

Not every loss shows. If a USB request fails without reporting any bytes, there can be no gap
at all (CERALIVE/libuvc #36). Then nothing is held, and the pictures after the loss can look
broken until the next key picture.

The pictures after a loss can depend on the lost one. A gap or a dropped continuation
as described above starts the same hold, even for later pictures in the same delivery.
Nothing goes out until the next key picture: an H.264 IDR, or an H.265 IRAP picture
(BLA, IDR or CRA, types 16 to 21).
RASL pictures (8 and 9) behind that one stay back as well, because they also need a picture
from before it. If the first picture after the loss is a key picture, nothing is held.

A camera can use intra refresh and never send another key picture, or send one rarely, so:

- A hold ends after `LOSS_HOLD_MS` (2.5 s), counted from the loss. Further losses do not make
  it longer. That is enough for a key picture every 2 s, the Pocket 3 sends one every 30
  pictures. It stays below the 3 s without a picture that cerastream calls a stall.
- After a hold that ran out, later losses hold nothing until a key picture has gone out. A
  camera that never sends one loses 2.5 s once per stream, not after every loss.

The rule applies to every camera and only after the first IDR. Until then the gate is shut
anyway, so a start or a reopen takes as long as before. The gate still needs an IDR to open,
not a CRA. Held pictures use no offset, and `create()` does not count them as silence.
`tests/test_loss_hold.c` checks these rules.

A picture that arrives during a flush is dropped without taking over its number. The next
one shows a gap and starts a hold. Pictures that were already queued when a flush discards
them leave no gap and hold nothing, and neither does one that could not be copied.

Limit: while a test picture is starting, cerastream takes a camera that sends nothing for
more than 500 ms as lost (`SILENT_AFTER` in its `engine/pattern/cover.rs`) and switches to
another camera or to black. A longer hold at that moment triggers this.

### Parameter sets

Sets that come before a picture's first slice belong to that picture. Later ones, also
in the same delivery, belong to the next. Until a picture goes out they stay pending, at
most one copied set of each type. A set is usable if it has at most 1024 bytes with its
start code, a legal NAL header for the codec, at least one payload byte and no start code
cut off at its end (`parameter_set_is_complete()`). This checks the framing, not whether a
decoder can use it. The function takes one unit from the scanner, which has found
the start code and read the type. It checks neither, so any other caller has to check for
itself that the unit is the VPS, SPS or PPS it wants.

Zeros behind a live set are padding, because a NAL unit never ends in a zero byte. They do not
count toward the 1024 bytes, however many there are, but go out as the camera sent them, also
if the set came in an earlier delivery. A zero right before a three-byte start code makes that
one a four-byte start code. It belongs to the next set and counts there. A set refused for any
reason is logged as oversized if it came with more than 1024 bytes, padding included.

Two sets are equal if their NAL units are. A start code of three instead of four bytes, or
zeros padding the unit, do not make a set new. An update in which nothing else differs
changes neither the saved sets nor the file, though it goes out with the bytes the camera
sent. If any set differs, the whole update is saved, never just a part of it. Padding zeros
are left out of the saved sets. A NAL unit never ends in a zero byte, and in the file they
would become part of the next set's start code. What goes out with the update itself keeps them.

| What came before the picture | In front of the picture | Saved sets |
|---|---|---|
| Every type, each in just one version, none refused, before an IDR | The new sets | Replaced all together and written to the file, if any of them changed |
| Only sets equal to the saved ones | The saved sets before an IDR. Nothing before another picture, then the next IDR gets them | Unchanged |
| Anything else, such as one PPS, two different PPS, or an update without an IDR | The usable sets as the camera sent them, also if it is not an IDR | Unchanged, and no longer inserted until the first row applies or a stream starts |
| Nothing | The saved sets before the first IDR | Unchanged |

One rule comes first. A camera whose quirk row has `QUIRK_RESTARTS_ON_RESIZE` restarts its
encoder at another picture size, but can still send pictures of the old one. If it last
started at another size in this process, an IDR does not open the gate until it brings an SPS
that the row does not list for another size. Until then the IDR is dropped with its sets, and
the gate drops the pictures behind it. After `RESIZE_HOLD_MS`, counted from the start, the
table applies to any IDR again, so a camera that sends no sets is late but never stuck. The
last size is kept per USB address and only for these cameras. A start that fails does not
count. The deadline only decides about an IDR without the camera's sets: a restart that comes
later still opens the gate. So the first picture after such a start is the camera's restart,
which took up to 1.16 s in the captures; a consumer that gives a camera less time to deliver
can give up on it. The `cache_session_resize*` cases check these rules.

Saved, default and new sets are never combined into one update. A refused set does not
stop the picture or the other sets. A set split off into an earlier delivery is kept, but
of several different ones of one type just the latest is. Within one delivery all of them
go out. A flush, a new start, a reopen or a gap in libuvc's frame numbers drops pending
sets. Pictures held back before the first IDR do not.

A picture counts once it has been copied whole and no flush has come first. Only then do
the IDR gate, offset, timestamps and saved sets move, in one step under the object lock.
If the buffer cannot be allocated, mapped or filled, that picture is dropped, nothing
moves and its sets stay pending for the next one. Without memory to list its NAL units
a whole delivery is dropped. It counts as a gap in the frame numbers, so pending sets go too. Each reason is logged once per stream as
`Stream headers: ...`. File errors are logged as `SPS/PPS cache: ...`.
`tests/test_live_headers.c` checks these rules.

Before the feeder starts, `load_spspps()` takes over a saved header file whole or not
at all. The file must start with a start code and hold exactly SPS, PPS for H.264 or
VPS, SPS, PPS for H.265, in that order, in at most 2048 or 3072 bytes. Each set must pass
the same `parameter_set_is_complete()` check as a live one. Zero bytes after a set are
legal padding and are kept, and here they count toward the 1024 bytes. Only older releases
saved them: one in front of a three-byte start code is read as part of it, so in such a file
a set of exactly 1024 bytes behind a padded one counts as 1025 and is too long. Any other
file, or a read or close error,
changes neither the headers in memory nor the file, and is logged once. Only a later write
replaces it: a whole update has to differ from the sets in memory, and the write has to
succeed. H.264 starts with the built-in sets for the camera, size and rate, if any, so a camera
that sends exactly those leaves the unusable file in place. A missing file is normal and not logged. There is no checksum:
a damaged payload that is still well formed is accepted. A good file does not prove that
the camera still encodes with those sets, so what the camera sends follows the table
above.

The source keeps loaded or live sets across same-key restarts. Defaults alone do
not prevent another read. The built-in sets come from the quirk table by camera, exact
negotiated size and the frame rate the caps publish (`uvc_quirks_builtin_header()`), never
for another size or with another rate in them. At 1920x1080 every camera has sets: its own
entry, else the captured shared ones at 30, 25 and 24 fps, else shared ones that state no
rate. Those last are made by hand from the 30 fps ones, not captured; nothing is edited at
run time. The camera is the vid:pid that negotiation reads for its quirk
row; a reopen reuses it and reads no descriptor to choose them. The rate changes with the
negotiated interval, also when the camera answers another one at a reopen or when a start
that failed with a `max-payload` hint is retried without it; both choose the sets again
before the stream starts. Without an entry H.264 starts with none, and each start, not each
reopen or such a retry, logs one warning when no saved file supplies them either.
The writer copies all lengths and bytes under the
object lock and releases it before file I/O. After a failure, identical complete
updates at an IDR can retry once a second. A changed update is eligible immediately.
Writers hold shared directory locks through replacement. Cleanup at load needs an
exclusive lock and skips busy directories. Neither waits for another lock holder.
`tests/test_cache_load.c` checks these rules.

**PTS convention.** The first picture uses the delivery's arrival running time.
Only that first timestamp is clamped against `prev_pts`. Each additional
picture gets the next nanosecond. Slices of one picture share a timestamp.
`GST_BUFFER_OFFSET` counts access units, not individual NAL units.

If the clock is earlier than the base, use zero or the previous timestamp
plus one nanosecond. Reserve room for every picture and the last picture's
nominal duration when known. If the delivery would end beyond the last valid
time, use the latest start that fits. If even that start would repeat or
precede the previous timestamp, reset the clock baseline to the sampled time
and start this delivery at zero. Each adjustment warns once per delivery.

Regression-guarded by `tests/test_au_alignment.c` (`au_single_slice_characterization`, `au_multi_slice_aud`, `au_aud_less_fallback`).

**Clock resets.** Check the clock generation under the object lock before
reserving timestamps for the whole delivery. If it changed, sample again
without repeating parsing. Without a clock there is no new reservation.
Each published picture moves the base time and previous timestamp, unless the
clock has changed since. A clock change leaves already reserved pictures
together. The next reservation uses the new running time.
A flush retires the queue
so a late push cannot reach the next stream. See `tests/test_clock_reset.c`.

---

