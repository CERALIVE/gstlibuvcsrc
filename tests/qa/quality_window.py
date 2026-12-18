"""One bounded capture clock for every leg and every observer."""
from bisect import bisect_left, bisect_right
from typing import NamedTuple, TypeAlias

from quality_manifest import Document, number, require

SECOND = 10**9
WARMUP = 15 * SECOND
MEASURE = 120 * SECOND
SPAN = WARMUP + MEASURE


class Window(NamedTuple):
    start: int
    end: int

    @property
    def opening(self) -> int:
        return self.start + WARMUP


class ClockWindow(NamedTuple):
    bounds: Window
    measured: range
    opening_witness: int | None
    closing_witness: int
    deltas: list[int]
    gaps: list[tuple[int, int, int]]


class Stall(NamedTuple):
    leg: int
    stage: str
    index: int


Stalls: TypeAlias = dict[Stall, int]


def measured(timestamp: int, bounds: tuple[int, int]) -> bool:
    window = Window(*bounds)
    return window.opening <= timestamp < window.end


def clock_window(times: list[int], bounds: Window, num: int, den: int,
                 first_guard: int | None = None) -> ClockWindow:
    """Bracket one ordered picture clock. Only the sink has a raw leading guard."""
    opening, end = bounds.opening, bounds.end
    begin, stop = bisect_left(times, opening), bisect_left(times, end)
    require(stop < len(times), "missing closing witness")
    before = bisect_right(times, opening)
    witness = times[before-1] if before else first_guard
    # With no earlier mark, at least the time from opening to the first
    # picture is silent. Do not infer any unobserved warmup duration.
    previous = first_guard if first_guard is not None else min(opening, times[0])
    limit = 2*SECOND*den
    deltas, gaps = [], []
    for i, current in enumerate(times):
        delta = current-previous
        if i:
            deltas.append(delta)
        if delta*num > limit:
            overlap = max(0, min(current, end)-max(previous, opening))
            gaps.append((i, delta, overlap))
        previous = current
    return ClockWindow(bounds, range(begin, stop), witness, times[stop], deltas, gaps)


def counter(previous, current):
    require(current["input_id"] == previous["input_id"]+1, "input gap or duplicate")


def account(rows: list[Document], marks: list[Document], bounds: tuple[int, int], num: int, den: int,
            *, paired_stalls: Stalls | None = None, guards: Document | None = None) -> dict:
    """A parameter delivery cannot hide an input gap. A burst has zero gap."""
    outputs = [r["output"] for r in rows]
    for i in range(1, len(marks)):
        counter(marks[i-1], marks[i])
    window = Window(*bounds)
    arrivals = clock_window([m["arrival"] for m in marks], window, num, den)
    receiver = clock_window([m["receiver"] for m in marks], window, num, den)
    # A sink timestamp outside its own delivery is a causal error first.
    require(all(m["arrival"] <= t <= m["receiver"] for t, m in zip(outputs, marks, strict=True)), "latency")
    require(all(a <= b for a, b in zip(outputs, outputs[1:])), "output order")
    capture = clock_window(outputs, window, num, den, guards["first"] if guards else None)
    count = len(capture.measured)
    require(count > 0, "incomplete leg")
    low, rest = divmod(MEASURE*num, SECOND*den)
    nominal = [low, low+1] if rest else [low]
    stalls, context = [], []
    for stage, clock in (("input", arrivals), ("capture", capture), ("receiver", receiver)):
        for i, delta, overlap in clock.gaps:
            index = i-capture.measured.start
            event = dict(stage=stage, index=index, gap_ns=delta)
            if 0 < overlap < delta:
                event["measured_ns"] = overlap
            if overlap*num <= 2*SECOND*den:
                context.append(event)
            else:
                require(paired_stalls is not None, stage+" stall")
                paired_stalls[Stall(rows[0]["leg"], stage, index)] = overlap
                stalls.append(event)
    return dict(count=count, nominal_counts=nominal, nominal=count in nominal,
                input_gap_ns=distribution(arrivals.deltas), output_gap_ns=distribution(capture.deltas),
                receiver_gap_ns=distribution(receiver.deltas), stalls=stalls, context_stalls=context,
                timing=camera_timing(outputs, marks, capture, num, den))


def distribution(values):
    if not values:
        return {}
    return dict(min=min(values), p99=percentile99(values), max=max(values))


def transport(output: int, receiver: int) -> int:
    require(receiver >= output, "latency")
    return receiver-output


def percentile99(values: list[int]) -> int:
    require(bool(values), "missing timing")
    return sorted(values)[(99*len(values)-1)//100]


Timing: TypeAlias = dict[str, int]


def camera_timing(outputs: list[int], marks: list[Document], clock: ClockWindow, num: int, den: int) -> Timing:
    """Nearest-rank p99 per camera, rounding rational cadence up only once."""
    errors, latency = [], []
    skew_ns = 0
    for i in clock.measured:
        output, mark = outputs[i], marks[i]
        if i:
            errors.append(abs(clock.deltas[i-1]*num - SECOND*den))
        latency.append(transport(mark["arrival"], mark["receiver"]))
        skew_ns = max(skew_ns, abs(mark["audio_marker"]-output))
    return dict(cadence_ns=(percentile99(errors)+num-1)//num,
                latency_ns=percentile99(latency), skew_ns=skew_ns)


def summary(legs: list[Timing]) -> Timing:
    """The signed measurement row still carries maxima, not the comparison inputs."""
    return {key: max(leg[key] for leg in legs) for key in legs[0]}


def timing(log: Document, witness: Document, num: int, den: int) -> Timing:
    bounds = intersect(log["coverage"])
    result = []
    for leg in range(len(log["coverage"])):
        outputs = [r["output"] for r in log["records"] if r["leg"] == leg]
        marks = [r for r in witness["records"] if r["leg"] == leg]
        result.append(camera_timing(outputs, marks, clock_window(outputs, bounds, num, den), num, den))
    return summary(result)


def intersect(bounds: list[Document]) -> Window:
    for leg, bound in enumerate(bounds):
        require(bound["leg"] == leg, "coverage leg")
        length = bound["end"] - bound["start"]
        require(length >= SPAN, "short interval")
    start = max(b["start"] for b in bounds)
    end = min(b["end"] for b in bounds)
    require(end-start >= SPAN, "common window")
    return Window(start, start+SPAN)


def acquisition(num: int, den: int, reserve: int = 1) -> int:
    """Reserve one extra second for independent starts, plus guards."""
    return ((SPAN//SECOND+reserve)*num+den-1)//den + 3


def common(channels: list[list[Document]], num: int, den: int) -> Window:
    first = [c[0]["output"] for c in channels]
    latest = max(first)
    last = min(c[-1]["output"] for c in channels)
    require(last-latest >= SPAN, "common window")
    # Center the edges in the larger empty part of a cycle. Use only
    # leading guard phases, never measured outcomes or candidate counts.
    period = SECOND*den
    phase = ((min(first)-latest)*num) % period
    midpoint = phase if phase*2 >= period else phase+period
    # Do not spend the last picture period on phase alignment. At a
    # tighter intersection keep all available tail time for input transit.
    latest_start = max(latest, last-SPAN-(period+num-1)//num)
    start = min(latest + midpoint//(2*num), latest_start)
    return Window(start, start+SPAN)


def select(data: Document, raw: list[Document]) -> tuple[list[Document], list[Document]]:
    """Intersect actual guard coverage, then select pictures by host time."""
    _, _, _, num, den = data["tuples"][0]
    legs = len(data["devices"])
    channels = [[r for r in raw if r["leg"] == leg] for leg in range(legs)]
    require(sum(map(len, channels)) == len(raw), "probe leg")
    for channel in channels:
        require(len(channel) >= 3, "probe count")
        for i, row in enumerate(channel):
            require(number(row["offset"]) and row["offset"] == i and number(row["output"]),
                    "probe offset")
            if i:
                require(row["output"] >= channel[i-1]["output"], "output order")
    interval = common(channels, num, den)
    bounds, records = [], []
    for leg, channel in enumerate(channels):
        # Sink times cannot tell us which picture closes the input clock.
        # Keep all pictures after the leading guard, including the final one.
        first = channel[0]["output"]
        outputs = [r["output"] for r in channel[1:]]
        clock = clock_window(outputs, interval, num, den, first)
        require(bool(clock.measured), "incomplete leg")
        records.extend(dict(row, offset=i) for i, row in enumerate(channel[1:]))
        bounds.append(dict(leg=leg, start=clock.bounds.start, end=clock.bounds.end, first=first, last=outputs[-1]))
    return records, bounds


def independent(channels: list[tuple[list, list, list]]) -> dict:
    for hashes, ids, sync in channels:
        require(len(set(hashes)) == len(hashes), "duplicate AU")
        require(len(set(ids)) == len(ids) and len(set(sync)) == len(sync), "duplicate marker")
    if len(channels) == 2:
        (left, first_ids, first_sync), (right, second_ids, second_sync) = channels
        require(set(first_ids).isdisjoint(second_ids), "copied observations")
        # Distinct counter and sync identities, not a compressed-byte heuristic,
        # establish which observation belongs to which fixture.
        positions = {value: i for i, value in enumerate(left)}
        shared = displaced = longest = run = 0
        previous = None
        for i, value in enumerate(right):
            position = positions.get(value)
            if position is not None:
                shared += 1
                displaced += position != i
                run = run+1 if previous is not None and position == previous+1 else 1
                longest = max(longest, run)
            previous = position
        return dict(shared=shared, displaced=displaced, longest=longest,
                    ratio=f"{shared}/{min(len(left), len(right))}", equal_sync=first_sync == second_sync)
    return {}
