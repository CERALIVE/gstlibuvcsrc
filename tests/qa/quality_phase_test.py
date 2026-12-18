"""Sweep a common clock over authenticated sample positions, not nominal FPS counts."""
from quality_manifest import Invalid
from quality_samples import NS, envelope, stream
from quality_board import compare
import quality_window as window


def sweep_phase(log, witness, num, den):
    period = NS*den//num
    low = 120*num//den
    high = (120*num+den-1)//den
    steps = sorted({0, 1000, -1000, *(period*i//16 for i in range(-16, 17))})
    start, end = window.intersect(log["coverage"])
    for leg in (0, 1):
        rows = [r for r in log["records"] if r["leg"] == leg]
        marks = [r for r in witness["records"] if r["leg"] == leg]
        outputs = [r["output"] for r in rows]
        total = rejected = 0
        for shift in steps:
            bounds = start+shift, end+shift
            actual = [i for i, t in enumerate(outputs) if bounds[0]+15*NS <= t < bounds[1]]
            clock = window.clock_window(outputs, window.Window(*bounds), num, den)
            begin, stop = clock.measured.start, clock.measured.stop
            result = window.account(rows, marks, bounds, num, den)
            if ((result["count"], result["nominal_counts"]) != (len(actual), sorted({low, high})) or
                    (begin, stop-1) != (actual[0], actual[-1])):
                raise AssertionError((shift, actual, result))
            # Keep both the neighbour-level assertion and the full reducer.
            # Remove the AU and its witness without renumbering scene IDs.
            for index in (begin, len(rows)//2, stop-1):
                window.counter(marks[index-1], marks[index])
                try:
                    window.counter(marks[index-1], marks[index+1])
                except Invalid as exc:
                    if str(exc) != "input gap or duplicate":
                        raise
                    total += 1
                else:
                    raise AssertionError(("missing picture", shift, index))
                try:
                    window.account(rows[:index]+rows[index+1:], marks[:index]+marks[index+1:],
                                   bounds, num, den)
                except Invalid as exc:
                    if str(exc) != "input gap or duplicate":
                        raise
                    rejected += 1
                else:
                    raise AssertionError(("missing picture accepted by reducer", shift, index))
        if total != 3*len(steps) or rejected != total:
            raise AssertionError((total, rejected))
        print("PHASE", num, den, leg, len(steps), "healthy", total, "missing rejected",
              rejected, "reducer rejections", low, high)


def input_edge(code, delta, sample, log, witness):
    # Queue the preceding picture early enough to mask the stall at the sink.
    num, den = sample["tuples"][0][-2:]
    limit = 2*NS*den//num
    inputs = witness["records"]
    events = witness["deliveries"]
    index = len(inputs)//4
    original = [mark["arrival"] for mark in inputs[index-3:index+1]]
    try:
        for i in range(3):
            target = index-3+i
            inputs[target]["arrival"] = events[target]["arrival"] = original[i] - (i+1)*limit//5
        inputs[index]["arrival"] = events[index]["arrival"] = inputs[index-1]["arrival"]+delta
        code(sample, (log, witness))
    finally:
        for i, value in enumerate(original, index-3):
            inputs[i]["arrival"] = events[i]["arrival"] = value


def jittered(sample, root):
    sources = [stream(sample, root, leg, noise=True) for leg in range(2)]
    receipts = envelope(sample, sources)
    counts = compare(sample, receipts)
    if not all(counts):
        raise AssertionError(counts)
    print("JITTER", *sample["tuples"][0][-2:], counts)
