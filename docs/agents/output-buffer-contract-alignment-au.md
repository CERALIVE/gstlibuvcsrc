<!-- Moved verbatim from AGENTS.md on 2026-10-05 by lean-rules-docs-landing-latam -->

## OUTPUT BUFFER CONTRACT (`alignment=au`)

Both pad templates advertise `alignment=(string)au`, so **every `GstBuffer` the element pushes is exactly one access unit** — one displayed picture, however many NAL units the device split it into. Downstream (`h264parse`, `v4l2slh264dec`/`mppvideodec`, the muxers) trusts that claim to find frame boundaries; the element must therefore honour it rather than merely assert it.

`frame_callback()` parses one libuvc delivery into NAL units, partitions those units into access units (`split_access_units()`), and emits ONE buffer per access unit. Boundary detection, in priority order:

- **AUD present** — an Access Unit Delimiter (H.264 `nal_unit_type` 9, H.265 `AUD_NUT` 35, both mapped to `UNIT_AUD`) *is* by definition the first NAL of its access unit, so it is an exact boundary. No heuristic involved.
- **AUD absent** — the standard fallback: a slice NAL that opens a new picture ends the access unit that already holds one. "Opens a new picture" is read from the first bit of the slice payload — H.264's `first_mb_in_slice` is `ue(v)`, whose value 0 is the single bit `1`, and H.265's `first_slice_segment_in_pic_flag` is a raw `u(1)` — so a set top bit on the first payload byte means first-slice. Emulation prevention cannot disturb that byte (a `0x03` is only inserted after two `0x00` bytes, and the preceding NAL header is non-zero for every slice).
- Any non-VCL run (SEI, parameter sets) immediately preceding a new picture's first slice belongs to the **following** access unit, so the cut is placed at the head of that run.
- A device that emits neither an AUD nor a decodable first-slice bit never splits: the whole delivery becomes one access unit. That is the same grouping a single-picture delivery gets, and it is never a mid-picture cut.

For HEVC, types 0 through 9 and 16 through 21 count as slices for both
grouping and timing. Only 19 and 20 are IDR. A slice needs both header
bytes and at least one payload byte, excluding trailing zeros and a terminal
start code with no following header. Shorter units retain their original
byte spans but neither open the gate nor earn a picture timestamp.
`tests/test_hevc_picture.c` checks these rules with a fixed arrival clock.

**Behaviour that did NOT change:**

- Single-slice 1080p — the overwhelmingly common case — is byte-identical to the old per-NAL path: its access unit is one slice, so the one emitted buffer holds exactly the delivered bytes. Pinned by the `au_single_slice_characterization` ctest case, which was written and proven green BEFORE the aggregation landed.
- Parameter sets are still consumed from the wire and re-prepended from the cache. They are written immediately **before** the access unit's first IDR slice, never at the head of the buffer, so an AUD stays the very first NAL of its access unit.
- The pre-first-IDR gate, the SPS/PPS/VPS bounds clamp, and the write-on-change cache policy are unchanged.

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
saving the base time and before reserving timestamps for the whole delivery.
If it changed, sample again without repeating parsing or cache updates.
Without a clock there is no new reservation. A clock change leaves already
reserved pictures together. The next reservation uses the new running time.
A flush retires the queue
so a late push cannot reach the next stream. See `tests/test_clock_reset.c`.

---

