# Picture ledger

Run from the repository root with Bash, GNU timeout, Python 3.10+ and an
in-tree CMake build. Stage the pinned private libuvc install inside this
checkout too, not a system copy. The selftest defaults to `build/qa`; set `QUALITY_BUILD=build` for
the standard CI build. It needs no encoder, recording, USB access or board.

```sh
bash tests/qa/uvc-quality.sh selftest
bash tests/board/negotiation-matrix-selftest.sh
```

## HEVC pictures

Run `ctest --test-dir build/qa -R '^au_hevc_' --output-on-failure --no-tests=error`.
Twelve cases use crafted NAL units and a test clock. `trail` checks three pictures
in one delivery and `aud` checks delimiter priority and cached header order.
`gate` checks leading TRAIL_N and CRA pictures. `types` checks the other slice
families before and after IDR. `short_idr` checks incomplete IDR input and
`tails` checks that reserved units and short HEVC slices do not consume timestamps,
including `00 00 01 00 00 01`. A short AVC non-IDR still consumes a timestamp.
`gate3`, `gate4`, `time3` and `time4` cover terminal start codes before and
after startup. `gate0` and `time0` do the same for trailing zero bytes.

## Scans

Run `ctest --test-dir build/qa -R '^nal_scan_' --output-on-failure --no-tests=error`.
Only this executable is built with `-finstrument-functions`, to count how often the
callback looks for the next start code: once per unit and once more.
`avc` and `hevc` check that and the exact pictures of deliveries with start codes of both
lengths, several pictures, bytes ahead of the first start code, one cut off at the end and
no unit at all. `growth` has pictures of 1 to 200 slices. `refused` fails the array of units
when it is made and when it has to grow. Nothing of that delivery may go out, and the next
one must be whole. The test executable wraps `g_try_realloc_n`.

## Lost pictures

Run `ctest --test-dir build/qa -R '^loss_hold_' --output-on-failure --no-tests=error`.
Each case skips a number in `frame->sequence`, which is how libuvc shows a loss, and checks
which pictures still go out, on a counted clock.
`avc` and `hevc` hold everything until the next key picture, `hevc` with each of the six
types, and `avc` also lets the numbers wrap around. `leading` drops the RASL pictures of
the CRA that ended a hold, but not of any other. `bound` has no key picture: the hold ends
to the microsecond, more losses do not extend it, and there is no other until a key picture
came. `start` loses pictures before the first IDR and reopens the camera during a hold, after
one that ran out and again. `next` has the key picture right after the gap, alone and
between two others. `memory` drops a frame for want of memory. `silence` runs `create()`:
a hold after a pause must not reset the camera, and one that is gone afterwards must still be
noticed after five seconds. `unplug` reports the camera gone during a hold: `create()` must
react at once, without waiting. The test executable wraps `g_get_monotonic_time`,
`g_cond_wait_until`, `g_try_realloc_n` and `g_async_queue_timeout_pop`.

## Clock resets

Run `ctest --test-dir build/qa -R '^clock_reset_' --output-on-failure --no-tests=error`.
`normal` checks steady timing and forward and backward clock changes.
`latch`, `commit`, `resume`, `repeat` and `remove` pause the callback before
it can commit picture timestamps. `reserved` changes the clock after the first
timestamp is committed. `flush` and `publish` check that neither queued nor
in-flight pictures reach the next delivery after a flush. Only the test
executable wraps clock reads, buffer allocation and queue pushes.
`early` starts two nanoseconds before the base. `range` and `limit` check
three pictures just beyond and exactly at the last usable start time.
`exhausted` checks the reset when the previous timestamp equals or exceeds
the last possible start of a pair.

## Cache sessions

Run `ctest --test-dir build/qa -R '^cache_session_' --output-on-failure --no-tests=error`.
The thirty-two cases use mock opens and real negotiation and callback code.
`avc`, `hevc` and `codec` check startup bytes and codec changes. `selector`
and `geometry` change keys with a missing file or just a VPS. `geometry` then goes
back to both sizes, and each must get the whole file saved for it. `reopen` and
`restart` check that live headers survive a missing or replaced disk file.
`geometry` changes width and height independently. `restart` also checks
that a file appearing after a miss is used on the next start.
`reload` switches to a second camera with its own file. `setter`, `bus` and
`pending` edit the selector before negotiation, before exact-bus recovery
and during legacy reconnect backoff. They check which file gets written.

The `builtin_` cases check which built-in H.264 header goes in front of the first IDR
when the camera sends none. `builtin_2160` opens a DJI Osmo Pocket 3 at 3840x2160 and
reads the picture size back out of the SPS that comes out. It gets the same sets after
a reopen, and counts descriptor reads: only enumeration and negotiation read the
camera, never the header choice. `builtin_1080` checks that
1080p is unchanged and that the camera's own 1080p sets equal the built-in ones.
`builtin_unmatched` (a Pocket 3 at 1280x720 and 24, then 50 fps: a size with entries, at
rates without one) and `builtin_other` (another camera at 3840x2160, at 1920x1200 and
1440x1080, which share only one dimension with 1080p, at 1080x1920, and at two Pocket 3
modes, at whole and broadcast rates) get nothing in front and one warning per start, none
for a reopen. `builtin_unmatched` then goes to 1920x1080 and 50 fps, which gets the shared
sets without a rate and no warning.
`builtin_shared` runs once for each of eight 1920x1080 rates on a camera without a row and
on a Pocket 3: the captured sets at 30, 25 and 24 fps, and the sets that state no rate at
29.97 (published as 30000/1001, and as 7013/234, which the engine asks for), 50, 59.94 and
60 fps, without a warning. The sets without a rate are made by hand, so `builtin_no_rate`
decodes both SPS the source puts in front and compares them bit by bit: without a rate the
timing flag is 0, its 65 bits are gone, and nothing else differs, the PPS included.
`builtin_no_rate_reopen` gets the sets without a rate again after each of two reopens at
60 fps. `builtin_no_rate_change` leaves them at the same size: the camera answers a reopen
with 25 fps, and a later start runs at 30 fps, and each gets the captured sets of its rate.
`builtin_shared_live` checks at 60 fps that sets the camera sends go out as sent and then
win after a reopen, a restart and from the saved file.
`builtin_nocache` runs with `HOME` unset, as the engine does, so no file is read or
written: the table's 4K sets go in front until the camera sends its own, and then the
camera's win after a reopen and a restart, from memory alone. `builtin_file` saves a
Pocket 3's sets at 1280x720 and 24 fps, which has no entry, and checks that a cold start
puts the file in front and logs no second warning.
`builtin_live` checks that sets the camera sent, and the file saved from them, win over
the table.
`builtin_modes` runs once for each of the 13 modes the Pocket 3 opens: the camera's own
sets for that size and rate go in front of the first IDR, the SPS read back says that size
and frame rate, and the camera's whole first access unit then goes out as it was sent.
`builtin_rate` starts the camera at 1920x1080 at 30, 25 and 24 fps in turn and gets the
sets of each rate, the 30 fps ones equal to the shared 1080p sets; sets the camera then
sends win after a reopen. `builtin_answer` has the camera answer another rate than the
one asked for, 25 fps at the start and 24 fps at a reopen: each time the sets of the rate
it runs at go in front.
`builtin_retry` fails the first start of a 3840x2160 session at 30 fps that has a
`max-payload` hint in effect, and the camera answers the retry at 25 fps: the caps say
25/1 and the 25 fps sets go in front of the first picture `create()` gives out. The same
retry at 1280x720 and 50 fps, which has no entry, does not repeat the start's warning. The
camera has a new USB address there, so that the change of size does not make it wait.

The `resize` cases open the Pocket 3 at another size than before, each time with a new
element, as the engine does. `resize` sends an IDR and a P picture of the old size first:
only the camera's own first access unit at the new size comes out, and a second open at that
size does not wait. `resize_between` sends the 1080p picture with its own sets that can come
between 4K and 720p. `resize_bound` ends the wait without the camera's sets, and the next IDR
gets the built-in ones; it also checks the 1.2 s. `resize_retry` fails the first start at the
new size. `resize_other` checks that another camera, and a Pocket 3 at a new USB address, do
not wait.

The pictures are real bytes from the Pocket 3, captured through this element on the
ROCK on 2026-12-21: the first three files in a first session (firmware not read), the
other thirteen in a second one (firmware 01.06.10.04). Each case checks the SHA-256 of
the file it reads.

| File in `corpus/pocket3/` | Bytes | Cut from |
|---|---|---|
| `pocket3-2160-sets.h264` | 39 | The camera's own SPS and PPS at 3840x2160: bytes 0-38 of the 4K capture after a 1080p one, in front of its restart IDR |
| `pocket3-2160-idr.h264` | 64 | The first 64 of 445,681 bytes of the first IDR of a 4K reopen in the same mode, which sent no sets |
| `pocket3-1080-au.h264` | 103 | The first 1080p picture after the switch from 4K: the camera's SPS and PPS, then the first 64 of 150,560 bytes of its IDR |
| `pocket3-<W>x<H>-<fps>-au.h264` | 103 each | One per mode: where the camera's encoder restarted, its SPS and PPS (39 bytes), then the first 64 bytes of the IDR behind them, cut at the access unit below |

| Mode | Capture | Access unit, byte offset | IDR bytes |
|---|---|---|---|
| 1280x720, 30 fps | `m3h-1280x720-30-halt-a.h264` | 1, 276517 | 145,863 |
| 1280x720, 25 fps | `m3n-1280x720-25-nohalt-a.h264` | 1, 51465 | 31,080 |
| 1920x1080, 30 fps | `m2-0720-nohalt-t0.h264` | 8, 2089317 | 274,784 |
| 1920x1080, 25 fps | `m3n-1920x1080-25-nohalt-a.h264` | 0, 0 | 36,292 |
| 1920x1080, 24 fps | `m3n-1920x1080-24-nohalt-a.h264` | 8, 4092319 | 223,629 |
| 720x1280, 30 fps | `m3n-720x1280-30-nohalt-a.h264` | 0, 0 | 23,797 |
| 720x1280, 25 fps | `m3n-720x1280-25-nohalt-a.h264` | 0, 0 | 11,243 |
| 1080x1920, 30 fps | `m3n-1080x1920-30-nohalt-a.h264` | 0, 0 | 16,279 |
| 1080x1920, 25 fps | `m3n-1080x1920-25-nohalt-a.h264` | 0, 0 | 54,893 |
| 1080x1920, 24 fps | `m3n-1080x1920-24-nohalt-a.h264` | 9, 1273532 | 71,359 |
| 3840x2160, 30 fps | `m3n-3840x2160-30-nohalt-a.h264` | 0, 0 | 35,599 |
| 3840x2160, 25 fps | `m3n-3840x2160-25-nohalt-a.h264` | 9, 537129 | 262,397 |
| 3840x2160, 24 fps | `m3n-3840x2160-24-nohalt-a.h264` | 10, 551417 | 248,838 |

```text
2a37621424d5be8fe301a178b86ce386c5f3be27cf76abe146fa9ae22bbfa5db  pocket3-2160-sets.h264
0023b1e2a25a930585adaebe97017159cd3207bac8cd589f48b08e0b1f5048e3  pocket3-2160-idr.h264
d29b9a5950b431bbeb57e4ab50a24b074f9d7ff126900ce803d0ae2ad6e95da0  pocket3-1080-au.h264
779fa5d3fc8c4f9a82a87f09d607f74b8bc15bc6a9b8411099e8dfa6c348e618  pocket3-1280x720-30-au.h264
d66b8c385fbf8921543bb0d11c169acef6d8184a2275be21d813dd850926b01a  pocket3-1280x720-25-au.h264
bb989a2841897a091b46eb4ebe016b21b019d8202386ff7eb8ac7b9a55699302  pocket3-1920x1080-30-au.h264
10e68cd80d4cdff159d1bb7bc8e68ab5da39e6bf6b0cb12910ec25a11d3d1321  pocket3-1920x1080-25-au.h264
11d03322baf2a40e4b3b87070a7ac579f099b4fc2ce5fda5e5c9141b054878f7  pocket3-1920x1080-24-au.h264
087c104d7c1a0c3bb9a671732266f72c22b68454ca5907d61136b495e8895a6d  pocket3-720x1280-30-au.h264
31b41ac90f69708d25958db3bd18769b409ee88a1d4f364a0bf1ca8e69a55e15  pocket3-720x1280-25-au.h264
d578e38a17a2e56d0a319d35216734ff965e577f959df3008992233f91873241  pocket3-1080x1920-30-au.h264
df4465c468d3d02ed2ed46fd07696c18a0c132de0e72a4ea6e3b0bf251236bcb  pocket3-1080x1920-25-au.h264
ffaa8d3104b0a90f68fd91231002166133cebb7881814238f047cd85a3eab159  pocket3-1080x1920-24-au.h264
a6176b5f2d9cbe3e57615edd104e0cf81cff541ab228c17c2e099d367a2e11d3  pocket3-3840x2160-30-au.h264
6b35fbadf5f25a9153c29a1aad6ae53489beca8264fc8bdf1d9d70b1a9047cb9  pocket3-3840x2160-25-au.h264
2c4f9b49bf2a53b9aa87b754596af0903bea12813bbee58656f68bba60196822  pocket3-3840x2160-24-au.h264
```

## Saved header files

Run `ctest --test-dir build/qa -R '^cache_load_' --output-on-failure --no-tests=error`.
`avc` and `hevc` load a good file in front of the first IDR, byte for byte, and check
that an incomplete file, the other codec, a wrong order, an extra unit or a cut-off start
code changes neither the headers nor the file. `avc` also covers a missing file, a full
file and one byte more, and zero padding from an older release. It changes the last
payload byte from `ab` to `ac` too: that still looks right, so it loads. `hevc` ends with
a live update that replaces the unusable file. `limit` has a full H.265 file, one byte
more, 4096 bytes, and a VPS of 1025 bytes. `io` injects a read error, a close error and a
read that stops before the end of the file. `readers` keeps the old file open while the
writer replaces it and a second reader loads the new one, then offers half a file. Every
picture must carry one whole set. The test executable wraps `fopen`, `ferror`, `feof` and
`fclose`.

## Live headers

Run `ctest --test-dir build/qa -R '^live_headers_' --output-on-failure --no-tests=error`.
Each of the 46 cases plays one row of the table in `test_live_headers.c` through the
real callback: deliveries, the exact pictures that must come out and what the saved file
must hold after each one. A whole set A is saved before the row, and a whole set B must
still replace it afterwards, with one write.
`late` has sets after the slice, `split` a set per delivery and out of order, `partial`
only a PPS and `delta` an update on a picture that is not an IDR. `conflict` and `carry` have several
different sets of one type, in one delivery and across deliveries. `repeat` sends A
again, once with a damaged SPS, and `gate` has an update ahead of the first IDR.
`start4`, `start3`, `avc_start4` and `avc_start3` restart with the saved PPS behind a start
code of the other length, then with a different PPS. `cold` and `avc_cold` save an update
that changes the PPS while the SPS only loses its padding, then start from the file alone.
`twice` and `long_first`, also as `avc_`, pad an SPS that is repeated before a PPS of 1024
bytes, or follows it. The padding goes out but must not be saved. `twice` first changes just
the PPS behind an SPS with another start code, and all of that update must be saved.
`forbidden`, `temporal`, `short`, `empty` and `zero` have a broken set in place of a good
one and then next to it, and `tail` cuts off a start code after one.
`limit` has sets of 1024 and 1025 bytes. `avc` covers the one-byte H.264 header.
The next five also run as `avc_`. `padded` has zeros behind every set, one of them exactly 1024
bytes without its zeros. `padded_split` puts a set and 1024 zeros in a delivery of their own, also
before a picture that is not an IDR. `padded_twice` repeats the SPS before a padded PPS, and
`padded_first` starts with it. The zeros must go out but not be saved, and all start from the
file alone afterwards. `over` has one byte too many that is no padding, sets and a delivery of
nothing but zeros, and a unit of zeros that is no set.
`flush`, `gap` (a missing delivery), `restart` and `reopen` interrupt a split update.
`alloc`, `map`, `fill`, `cancel` (a flush), `sibling` and `overtaken` (a flush during the
second picture) lose a picture while it is being copied. The test executable wraps buffer allocation, buffer fills and `rename`. The map
fault returns the short count that GStreamer gives. It does not break a real mapping.

## Stream control

Run `ctest --test-dir build/qa -R '^stream_control_' --output-on-failure --no-tests=error`.
`normal` checks an accepted hint, an accepted hint the camera cannot start
with, and a refused hint. `restart` sets both hints back to 0 between sessions.
`start_refused` first forces `uvc_init` to fail and checks that the source posts
the initialization error on the bus with the library detail.
`rejoin_start_refused` and `reset_start_refused` require a picture at the camera's
own payload on the first reopen when the accepted hint prevents a start.
`start_refused` and `reopen_refused` fail the negotiation that follows a refused
hint, at start and on the first reopened handle. `fallback` fails the start on
an accepted hint, then fails the retry's negotiation as well. `unrelated` fails
a start that carries no hint, then starts the same control. `count_refused`
fails the transfer buffer count on a reopened handle. `caps_refused` makes the
base class `set_caps` hook return FALSE, and `pipeline` checks that both refusals reach the bus as an error
without a picture, and that the next start works. `no_maximum` starts and
reopens a camera that does not answer GET_MAX. The `live_` cases send a
RECONFIGURE event to a running source: `same` with nothing changed, `hint` after
both settings were edited, and `mode` from a sink that no longer takes the
current size. Each then restarts the camera with the latest request. `resume`
plays again after recovery gave up and closed the camera. This fixture
wraps the libuvc negotiation, buffer count and start calls.

`reconnect_toggle_tsan` uses the same fixture with ThreadSanitizer. One thread
enables reconnect while another handles a loss. Either setting may win, but
the read and write must be synchronized. This case does not suppress `create()`.

## Driver-held open

Run `ctest --test-dir build/qa -R '^driver_hold_' --output-on-failure --no-tests=error`.
The mock holds discovery or open until after Stop and destruction. The tests check
late success and failure, a shorter reset budget, repeated interruption, a second
camera, balanced cleanup and pictures after a fresh start or a timely reopen.
`address` holds an empty list across the four-second limit, then offers a different
camera at the same address. Only a fresh Start may open it.
`concurrent` holds the first open while a second start selects the same camera
by ordinal, equivalent address or serial. Only one native open may run at once.
Both starts must succeed when the mock allows it. Cancelling either caller must
wake the waiting start without admitting another claim during cleanup.
The six-second watchdog releases a stuck test, not a simulated camera on the happy path.

## Recovery budget

Run `ctest --test-dir build/qa -R '^recovery_budget_' --output-on-failure --no-tests=error`.
The clock is a counter that only waits and slowed camera calls move, so the
whole ladder runs in no time and the same way every time. `ladder` reopens four
silent cameras before one that works, then checks that the next silence gets all
five attempts again. `junk` sends headers, noise and slices without data, which
must end both recoveries as silence would. `order` puts such units and a refused
header ahead of the first picture and expects everything once and in order.
`empty_idr` follows an empty H.264 IDR with a dependent slice on every reopen
and expects just one ladder. `sei` checks that one picture and 29 standalone
SEIs all arrive but do not earn another reset.
`deadline` spends a 400 ms reset budget in every wait and camera call in turn and
counts what still starts afterwards. This includes a 500 ms exact
interval request that succeeds or refuses the mode. At 3840x2160 and 60 fps,
a slow camera name read must prevent stream start, and a slow accepted payload
hint must prevent even the name read. `silent` reopens two cameras that answer nothing
before one that does. Each costs two seconds and is closed without a negotiation, in
both recoveries. `default` and `zero` check the thirty
picture re-arm and recovery without a deadline. `stop` interrupts every wait and
plays on: a camera left open gets three seconds for its picture without another
start, and a closed one gives an error. `flush` starts and ends a flush inside the
wait for the first picture and during an ordinary reader wait. `lookup` also
edits an exact bus selector before a reset. `held` flushes while a unit without a picture is held
back, which must not turn up afterwards.
`credit` flushes the picture itself, once found and once ready to hand on, and
expects the same camera and count to go on. `late` brings it a microsecond before
the five seconds end and then at the end. `lookup` spends the reset budget while
searching and expects no further camera to be read or opened. `unplug` loses a
camera with the reset answer libusb gives for an unplug and a re-enumeration alike.
A selected USB address gone from the list must end the recovery there without opening
the camera next to it. A camera that is still listed, a list that could not be read, or
a camera selected by its serial number must keep the budget. `wait` makes looking
at the clock take time and expects no wait past the end. `resumed` plays on after a
pause with a camera that sends units but no picture, or one too late.
`reset_noise` checks that the same traffic cannot extend either of two
one-second reopens after a reset. These searches and the empty AVC IDRs in
`junk` use queued inputs so the IDR gate cannot hide them from recovery.
`delivery`
pauses during either look at the first picture. `edge` brings a picture just before a
reset reopen's second ends and gets to it late. `forced` starts again without a stop
and without time to poll, and expects one search. `log` lets a log line take the last
of the reset budget and expects the probe after it not to start. `success` pauses from
another thread while the success is being logged. Only this executable wraps
the clock, both waits, the picture check and the libuvc list, open and negotiation calls.

## Frame rate

Run `ctest --test-dir build/qa -R '^frame_rate_' --output-on-failure --no-tests=error`.
Each case plays the rows of one table in `test_frame_rate.c` that have its name. A row
is a mock camera, what downstream takes, the interval the camera answers with and the
expected journal: what the camera was asked for, the caps with the duration in force as
they go out, and the interval it is started with, in that order.
`order` has two modes of one size compete below a 30 fps limit. `whole` and `broadcast`
name intervals that are rounded either way, 29.97 under both its names, and intervals
that have no such name. `range` covers cameras with a range of intervals. `ambiguous`
has two candidates for one request. `answer` returns another interval that is allowed,
not listed, not taken downstream, over the camera's 4K limit, or a tick off. `empty`
returns none. `hint` returns another one only with a payload hint. `reopen` reconnects
twice with a new answer, and `fallback` gets it on the retry after a failed start.
`upper` and `lower` check both limits of a range.
`unfixed` checks that when downstream accepts any rate, a continuous range ending
at 166667 ticks uses the whole-rate call for 60 fps (166666 ticks).
`fraction`, `rounding`, `offstep`, `retry_ticks` and `reopen_ticks` distinguish a
rounded name from another interval. `alias` and `alias_reopen` keep the 29.97 preset
on the same interval. `peer`, `peer_reopen` and `peer_retry` refuse the actual
`ACCEPT_CAPS` query at the sink. `capacity` checks that a mock frame accepts six
intervals and rejects more.
`range25`, `range30`, `ceiling` and `quirk` check limits on stepped cameras.
`above30` requires interval 333332 when the next longer interval rounds to 30 fps
and falls below the requested minimum of 30.00001 fps.
`new60`, `new24`, `new15` and `streams` keep the whole-rate call, including
two streams of one size. `narrow` checks a range that offers just one step.
`rounded_` exercises rounding at start, on reopen and after a failed start.
`changed_range` returns a different allowed rate. `limit30` and `limit60`
check both ends when only 4K30 remains.
`replacement` puts a camera with a lower limit at the same index on reopen.
`event`, `event_reopen` and `event_retry` accept that query but refuse the caps event.
A refused reopen goes back to the caps before it. `event_linked` has a new peer take the
caps while a segment still waits, and `event_flushing` has a peer that is shutting down.
`area` has a size whose product does not fit an int, and one without any area.
`offset` gives the pad an offset, so that the sink gets a copy of the caps event.

The mock's camera can also be set from the environment for a pipeline with the
mock-backed plugin, such as `MOCK_UVC_MODES=1920x1080@333333,400000 MOCK_UVC_ANSWER=400000`.

## Control socket

Run `ctest --test-dir build/qa -R '^socket_' --output-on-failure --no-tests=error`.
`stop_silent_client` stops the element while idle and while an accepted client
stays open without sending anything, with every wait timeout removed so only the
stop signal can end a wait, then compares descriptor counts across restarts.
`silent_client_bound` injects both descriptor exhaustion errors, checks the retry
wait and close-on-exec flags, and checks the one-second poll and next reply.
`auto_names` starts two elements on two threads past a crash leftover
and a live owner. `auto_exhausted` checks the sixteenth name and the give-up
after it. The `occupied_` cases give an explicit path that already belongs to a
`live` or not yet listening (`prelisten`) socket, a `stale` socket, a `file` or
a `symlink`. The `release_` cases run stop after somebody else took the name,
either while serving (`replaced`) or after `chmod`, `listen` or `lstat` failed
behind bind. `replaced` checks that the element's original listener is still
open when stop inspects the replacement socket's ownership.
`configuration` edits the path during start, service and stop.
It also changes directory immediately after a real bind, before the first
identity check, and verifies both listeners for absolute and relative names.
`runtime_dir` covers an unset, empty and relative runtime directory.
Each case compares the other owner's inode, mode, size and modification time,
reaches it if it has an open socket, and expects an empty directory at the end.

The TSan builds cover only the schedules that ran. Two threads start together in
`auto_names`, but nothing forces their binds to overlap.

## Camera controls

Run `ctest --test-dir build/qa -R '^ptz_' --output-on-failure --no-tests=error`.
`rejoin` reopens cameras with other ranges and positions, one with a fixed tilt and
one without controls, and expects pictures before the first control request. `reset`
lets five real seconds of silence lead to a port reset while a write is held.
The reset releases that write and tries another. `unknown_position` fails the position request at start, then each request in
turn after a rejoin, and expects no movement until the camera answers.
`empty_position` checks empty pan/tilt positions with and without known ranges,
empty limits and step, and a minimum of `G_MININT32` on one axis.
The `empty_zoom_` cases leave one zoom question empty (`min`, `max`, `res` or `cur`)
while pan and tilt answer in full, on a camera whose zoom does not start at 0.
`short_answer` cuts the last byte off every kind of answer, for pan/tilt and for zoom.
The `no_terminal_` cases use a camera without a camera terminal and expect pictures, the
answers of a camera without these controls and not one control request: at `start`, for a
`command` of every kind that comes first on its handle, and after a `rejoin` in place of
a camera that could move.
`silent` starts a camera that answers nothing. It must be asked once and nothing else, be
closed when the start returns, and the error must say so. `late_answer` takes 1999 of the
2000 ms, then fails the question with an I/O error, and expects pictures and working
controls both times.
`race_stop` counts transfers after withdrawal during a probe, a write and a
socket query. `race_stop` and `race_rejoin` hold a
command in its transfer while the camera is closed, and the close while commands
arrive. `race_rejoin` also takes the handle away during the zoom question and expects
the socket and `set-ptz` to report a failure. The `write_` cases fail one write per axis through the properties
(`native`), `set-ptz` (`action`) and the `socket` while pictures flow, then repeat the
command. `capture_failure` is the positive control: a stream that cannot start still
posts its bus error.

This executable reports the element's GLib locks to TSan, which cannot see them by
itself, and hides its own barriers from it. `race_rejoin` in the TSan build therefore
fails when a PTZ field is used without its lock on a path the case runs. Other
schedules are not covered, and `tsan.suppressions` still hides anything with `start`,
`stop` or `create` on the stack, which is why that case reopens from its own thread.
`shutdown` checks object lock acquisition on path reads, edits, bind and unbind.
It reopens while the pad's events fall due again, then while its sink starts
flushing. Its TSan build fails if the caps check reads either flag without that pad's lock.

## Start errors

Run `ctest --test-dir build/qa -R '^mock_start_error_' --output-on-failure --no-tests=error`.
Each case refuses the camera for one reason and expects that reason first on the bus, with
libuvc's code in the debug text: `no_device` as `RESOURCE/NOT_FOUND`, `no_mem` as
`NO_SPACE_LEFT`, `busy` as `BUSY`, `access` as `OPEN_READ_WRITE` and `invalid_mode` as
`SETTINGS`. `mock_start_error_<reason>` refuses the stream start.
`mock_start_error_<step>_<reason>` refuses `init`, the device search (`find`), `open`,
`negotiate` or the renegotiation after a refused max-payload hint (`fallback`), using
`mock_uvc_set_failure()`. `test_error_map` covers the other codes without a pipeline.

## Cache publication

Run `ctest --test-dir build/qa -R '^cache_publish_' --output-on-failure --no-tests=error`.
`atomic` pauses after the first header, reads the previous file, lets a second
writer finish, then checks both complete replacements at a 255-byte filename.
`short`, `close`, `rename` and `denied` inject I/O failures. `selector` and
`component` distinguish snapshot truncation from escape expansion. `empty` and
`unset` cover missing home directories. `relative` checks both `.` and `rel/dir`
without changing the working directory. `root` checks `/`, repeated slashes and
dot components that resolve to root. It intercepts filesystem calls before they
can reach root and expects one warning per source across reads and saves.
`root_link` and `parent` distinguish a symlink to root from a usable path with `..`.
`limits` checks a 256-byte selector and filename separately. `partial` checks
that a missing VPS costs no warning. `snapshot` changes the PPS during a write.
`retry` advances a test clock after a short write. `symlink` protects an existing
link and `orphan` distinguishes private abandoned files from other files.
`atomic` also runs cleanup during a write. File wrappers check the object lock.
`directory_link` saves and cleans up through a linked directory, then checks
that a linked file and its target stay intact. `directory_warnings` checks that
lock contention and directory creation failures each warn once per source.
These mock tests check advancing frame
offsets, warning counts and cleanup without a camera or elevated privileges.

## Generate independent inputs

The optional generator needs FFmpeg with libx264 and libx265 and ffprobe.
It creates new directories only. Solid colours are synthetic CC0 fixtures.
Each sequence decodes red, green, blue in order. Each IDR has two slices.
Green repeats the parameter sets in separate deliveries. Blue changes
only the PPS. `expected.json` pins the reconstructed AU bytes separately
from decoded frame hashes. Keep all generated media in ignored scratch.

```sh
python3 -B tests/qa/header_corpus.py build/headers
python3 -B tests/qa/header_cases.py build/headers build/qa build/qa/libuvc-install/lib/libuvc.so
M=build/headers/h264-320x256/valid/manifest.json
bash tests/qa/uvc-quality.sh replay --manifest "$M"
bash tests/qa/uvc-quality.sh compare --manifest "$M"
```

Replace the last generator argument with the selected private library for
pkg-config builds. Each case has its own manifest and private result directory.
Faults characterize raw forwarding, not decodability. `policy.json` separates
structural production goals, observation and strict lab hypotheses; replay
does not enable any of them. Never substitute a crafted mock for decoder proof.

Registration requires the exact four configurations and the complete
`expected.json` digest maps: six AVC or seven HEVC deliveries, stream,
probe and decoded hashes. It checks concatenation and reconstructs the
three picture hashes before deriving faults. Replay and comparison recheck
all four indices against `corpus.indices` under `corpus.root`. Regenerate
the manifests, not the footage, when migrating an old unsealed corpus.
`oracle` identifies a separate file by path and digest. It binds reference,
case, tuple and ordered delivery expectations (including input digests,
excluding paths) via `quality_manifest.oracle_digest`. Freeze it separately
before testing a candidate. Unsealed non-corpus checks support only `raw`
and explicitly report `single-manifest`, not a reference comparison.

## Schema 1

Use trusted local builds only. Hashes detect drift, not malicious executables.
Paths resolve inside this checkout, with no symlink traversal. Freeze the
manifest before capture. Use a new output directory for every attempt.
`compare` reads but never runs the host binaries or rewrites the ledger.

* `case`, `reference`, `variant` are identifiers. `order` includes both
  reference and variant. `tuples` is `[[codec,width,height,fps_num,fps_den]]`
  with `h264` or `h265`. Use one manifest per tuple and variant. Keep raw and
  corrected expected bytes separate. For A/A and optimization runs reuse
  exactly the same delivery list and expected pictures, not candidate output.
* `output` is a new private directory. `artifacts` maps `helper`, `plugin`,
  `library` to `{path,sha256}` for `test_uvc_quality`, the module and resolved
  library. The helper must match the plugin's private C layout. `class: host`
  requires empty `devices` and `allowlist`. `class: package` additionally
  requires `package: {path,sha256}`, the Debian contract and matching payload
  bytes. Neither proves physical behavior.
* `deliveries` lists zero-based `id`, consecutive uint32 `sequence` (include
  holes as lost packet events), `arrival` and injected `delay` in nanoseconds,
  `input: {path,sha256}`, boolean `packet_error`, `suppression` (`parameters`,
  `pre-idr`, `packet-error`, or empty) and ordered `pictures` with unique
  `id`, `size` and `sha256` per output AU. An empty picture list requires an
  explicit reason. Damaged packets model upstream non-publication; this is
  not proof of libuvc packet handling. Include at least one emitted picture.
* The driver hashes the actual callback input and poisons it before mapping
  queued buffers. Each AU has size, hash, offset/end, PTS, DTS, duration and
  output time. Replay times use a monotonic **test clock**, not host CPU
  timing. Multiple pictures share an arrival; the PTS guard advances by 1 ns.
  `ledger.json` must contain every interval and `RUN_COMPLETE`. A capture
  marker is not a verdict. Only a successful comparison scores pictures.

## Approved fixture only

`board --manifest "$M" --cell "$CELL"` and `restore --manifest "$M" --cell
"$CELL"` use the same script. They require prior exclusive custody,
`CERALIVE_BOARD_TEST=1`, and `QUALITY_CUSTODY` equal to the SHA-256 of
Python's `json.dumps(manifest, sort_keys=True).encode()`. The independent
bench custodian must approve the exact manifest and provision a root-owned,
non-group/world-writable `/run/uvc-quality.lock` with `quality_custody.grant`
contents: one line each for digest, cell, absolute probe and module paths,
caps, count, ordered locators, absolute library path, then probe, module and
library SHA-256 values, then one comma-separated `locator,port,vendor,product,serial_hash,firmware,speed,driver`
record per camera. Never replace a live lock. The native child verifies
the inherited locked descriptor and grant before initializing GStreamer.
It rechecks live identity before the state transition and after teardown.
It holds custody through exit. Run restore even after failure: check exclusive
reacquisition, child teardown receipt and original driver bindings. No global
installation is made. Missing evidence requires bench intervention.

Use `class: physical`, `quality_probe` as helper, and `bench` instead of
`deliveries`. Bind `cell` (`rock-single`, `rock-dual`, `orange-single`,
`orange-dual`), `board` hostname, `kernel`, `suite`, `scene`, `audio`,
`engine`, `limits`, `governor`, `affinity`, `cooling`, and unique `run` IDs.
`devices` lists one or two distinct exact `bus:B:A` locators (`locator`),
`port`, `vendor` and `product` as four lowercase hex digits, `serial_hash`
of the raw sysfs serial file (SHA-256 of zero bytes when the attribute
is absent), `speed`, `firmware`
(bcdDevice), `driver` for interfaces 1.0 and 1.1, `model`, `endpoint`,
and distinct `scene_id` and `sync_id`. Use distinct counter ranges per leg.
Serials need not be unique. Absence must match the grant, not a wildcard.
Both checks still require the exact port, bus address and driver bindings.
`allowlist` contains one object with exactly this `board`, `cell`, `devices`,
`run` and `actions: ["board","restore"]`.

The isolated source probe records each leg concurrently to `probe.log`.
An independent synchronized scene/receiver fixture must supply
`output/witness.json` with `schema: 1`, `manifest` custody digest,
`terminal: "RUN_COMPLETE"` and `records` ordered within each zero-based
`leg`: `au_sha256` at capture, `arrival`, `sequence`, `packet_error`,
`input_id`, `decoded_id`, `program_id`, `receiver`, `audio_marker`,
`serial_hash`, `scene_id`, `sync_id`. Include a separate `deliveries`
array ordered per leg: `leg`, `sequence` (uint32), `arrival`, `packet_error`,
`suppression` and `offsets`. One delivery may own consecutive output offsets
or none for `parameters` or `pre-idr`. Each output references its delivery's
sequence and arrival. A damaged delivery fails this continuous-window check.
Times are monotonic ns on a common timebase. Compare IDs, not compressed
bytes across encoders. The continuous window includes 15 seconds of warmup
and 120 seconds of measurement. Full-process CPU includes startup and must
not be used for adoption. A single reference capture can earn a picture
verdict, not performance credit or engine qualification. The public
comparator checks a matched table only for an explicitly paired order.

For an offline physical verdict, retain the same absolute staging paths.
An independent custodian must observe the approved capture, teardown and
external receiver and provision `/etc/uvc-quality/receipts/<digest>.json`
on the verifier through a trusted channel. It contains `schema: 1`, `manifest`
(custody digest), `cell`, `allowlist`, `loaded` (observed artifact hashes),
`terminal: "RUN_COMPLETE"` and `files` mapping `custody`, `probe.log`,
`ledger.json`, `witness.json`, `teardown`, `restoration.json` to their
SHA-256 values. Restore writes its receipt after checking drivers and
reacquiring the lock. Each attested file is read once into a bounded
snapshot. Only those authenticated bytes are parsed and scored. Check
collected evidence before teardown if needed, but an incomplete capture
cannot pass. Always run restore after capture, including failures. Repeat
compare after restore and independent sealing for the final verdict. This
trust anchor and its parents must be root-owned and not writable by group
or others. The runner never creates it. A local manifest or invented logs
are not proof. Without trusted independent custody, physical proof stays
open. This is not protection against a dishonest custodian or privileged
host. The synthetic scorer tests never issue a physical verdict.

### Continuous matched runs

Raw probe guards establish actual common coverage. `coverage` contains
`leg`, common `start`, `end` and actual guard times `first`, `last` in
monotonic ns. The probe collects ceil(136 x fps) + 3 buffers per camera.
The extra second covers at least 1 s of startup skew at nominal cadence.
This is an acquisition reserve, not a skew threshold. Require at least
135 s from the latest first guard to the earliest last guard. Use the
midpoint of the larger gap between leading camera phases in the next
cycle, leaving one period for input transit when available. If less
time remains, start at the latest leading guard. Do not look at the
measurement to choose the phase. This keeps integer-rate boundaries off
the nominal frames instead of letting microsecond jitter at the warmup
cut decide success. Retain all interior witnesses, including context.
The counter must advance at the camera scene rate, not just once per
observed buffer. Every leg needs a picture at or after the exclusive
end on each clock: input arrival, sink output and receiver. A parameter
delivery cannot close the interval. Always retain the final raw picture
with its witnesses, even when the preceding sink output reached the end. The
next counter then exposes a final loss. If the selected pictures still
do not cover all three clocks, reject with `missing closing witness`.
Across runs the earliest raw guard must not precede the previous run's
latest guard on any camera. Touching intervals are allowed.
The measured denominator includes **every** output
in `[start+15s,start+135s)`. An exact closing observation is evidence but
not measured. Use integer nanoseconds and the full rate numerator and
denominator, not rounded fps or a repeatedly added truncated period.
Report the nominal set {floor(120 x fps), ceil(120 x fps)} per leg and
whether the actual count belongs to it. An edge crossing can change the
actual count without a missing picture. Validate complete delivery order,
advancing counters, program and decoded identities instead of gating on
that set. The tuple and leg configuration stay fixed, not their count ratio.

Arrival may lead the boundary; receiver and audio observations follow the
selected picture, not the capture cutoff. The two-frame gap rule applies
to consecutive input, sink and receiver observations independently.
For each stage use its own timestamps. Charge only the intersection of
the gap with the measured window, even if a picture arrives after the
cutoff. If the first picture on a clock follows the opening, include
silence from the opening to that picture, clipped at the end.
At 25 Hz, 80 ms inside is allowed; 80 ms plus one nanosecond
is a stall. A gap mostly in warmup or reserve with no more than two
periods inside is reported as context, not a failure. Order and picture
integrity still apply throughout the continuous capture.
Parameter events cannot hide a gap and pictures sharing a delivery have
zero arrival gap. Compare integer ns times the rate numerator to twice
the denominator times one second. It is not a receiver latency budget. A measured 10 ms or 12 ms
delay is not inherently a regression: compare p99 to reference plus
measured A/A repeatability. Use a common monotonic clock. Associate the
audio witness with its scene marker on that clock; report signed audio
minus sink time and compare the largest absolute measured skew per camera.
Two pictures from one callback may share host output time and have PTS
one nanosecond apart. Their counts and timing stay visible; picture validity
alone does not authorize a performance change.

Standalone: reject any measured gap over two periods. Matched: compare
each candidate with its own reference, in either order. For each camera
and observation stage, sort the measured stall lengths longest first.
The candidate may not have more stalls, and its k-th longest stall must
not exceed the reference's k-th longest. Picture positions do not need
to match. The independent `stalls` count may not grow;
a zero count cannot conceal a new pause in the actual timestamps.

Require distinct advancing scene IDs, disjoint picture counters and
independent sync identities. Repeated pictures within a controlled advancing
leg are unexplained duplicates. Across legs, matching bytes or simultaneous
audio timestamps alone cannot establish a copied source. Report matching
bytes, displaced matches and runs without a similarity threshold.
Do not trim failure intervals or count recovery drills as continuous trials.

One capture can be inspected but does not receive a physical performance
verdict. For each tuple use ten reference runs followed by `AB BA AB BA AB`
in `order` (A is the reference, B the candidate). Provision an independent
root-owned `/etc/uvc-quality/pairs/<conditions>.json` with `terminal` set
to `RUN_COMPLETE`, a `purpose` (`target`, `outside` or `correctness`) and
ordered `runs`, each with a unique lane-local `manifest` path
and a `metrics` object. `quality_pairs.conditions` hashes the fixed inputs,
including the fixture, cooling and engine identifiers, excluding run ID.
The custodian must verify these identifiers, attribution, environmental
provenance, control results, audio, recovery and thermal evidence independently.
The supplied path must appear exactly once and bind the same run digest as
every companion. A helper-only difference is not a different plugin and
library pair. The runner cannot provision those facts. Missing evidence
means no verdict.

Bind each row to `run` (manifest digest), `variant`, `conditions`, `loaded`
(digest of the loaded map), `start`, `warmup_ns`, `measured_ns`, per-leg
`counts` and `decoded`. Use measured CPU ns (`cpu_ns`, process user plus
system), `system_ns`, `irq_ns`, `startup_ns`, `rss_kib`, `cadence_ns`
(p99 deviation), `latency_ns`, `skew_ns`, `stop_ns`, `recovery_ns`.
`system_ns` counts aggregate CPU time across CPUs over the same measured
interval, including all threads in `cpu_ns`. A smaller total contradicts
that attribution. Do not use normalized utilization. IRQ is reported
separately. Zero startup, latency and IRQ samples are valid. Every run
needs positive process CPU, including candidates and both sides of A/A.
This is not an estimate of the minimum plausible CPU cost on a device.
`rss_kib` is the same full-process peak as `peak_rss_kib`, not a
second estimate. A contradiction invalidates the run before measuring noise.
`exclusive`, `restored`, `complete`, `eligible`, `equal_control` and
`unequal_rejected` must be true; `throttled` and `backlog_growth` false,
`failure_windows` empty. Divide CPU by verified delivered
pictures across the fixed mix. Every target pair must improve. The median
relative reduction must be at least 10% and strictly exceed maximum absolute
relative A/A variation. Off-target regression may not exceed that noise.
Correctness changes report cost without a speed requirement. Other quality
guards use the largest absolute paired reference difference for that metric.
Compare latency, skew and cadence independently for each camera against
that same camera in its paired reference. Only that camera's five A/A
pairs set its latency and skew allowances. Cadence uses paired reference
plus 1 ms, not the A/A spread. The three scalar timing fields still attest
the maxima across legs, but those maxima do not set comparison limits.
The report includes each leg's timing and the measured `repeatability`
per metric. Stop, recovery, system CPU per picture and peak RSS have
one observation each for the whole run.
Stricter product limits remain mandatory. This does not authorize a release.

Run `python3 -B tests/qa/quality_rules.py` to render the executable rule
table. Each boundary row supplies a scorer callable, stimulus, and exact
outcome at three ticks or three named alternatives. External rows require
hardware-provisioned evidence. A flag is not proof of chronology.
Run with `--report-only` for the diagnostic inventory. Physical comparison
prints `OBSERVATIONS` as JSON separate from the verdict. Supply the current
protocol and runner sentences on standard input with `--check-contract`.
Every supplied sentence needs a citation or an explicit reviewed non-rule
entry, regardless of wording. Required rule keys are checked separately
so deleting one clause cannot hide behind a shared citation.
Checking sentences does not prove that the
implementation of every rule is correct. No checkout outside this
repository is opened. Run all four required registrations with
`ctest --test-dir build/qa -R '^uvc_quality_' --no-tests=error`.
`uvc_quality_selftest` checks every index position, all three observation
points and healthy and missing-picture phase sweeps. `uvc_quality_mutations`
checks malformed inputs, clock jitter and final-picture loss in single
and dual captures at all eight rates. `uvc_quality_stalls` checks both
window edges, ranked stall profiles, CPU attribution and sentence coverage.
`uvc_quality_legs` exercises asymmetric timing, serial identity, tight
closing witnesses and removal of individual rules.
None grants hardware approval.
