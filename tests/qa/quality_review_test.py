"""Independent end-to-end mutations, with actual callback samples and scene counters."""
import copy
import os
import tempfile
from pathlib import Path

from quality_board import compare
from quality_manifest import Invalid
from quality_pair_test import measurements
from quality_pairs import evaluate
from quality_regressions import fixtures
from quality_samples import NS, envelope, stream
from quality_window import measured


def check(name, fn, reason=None):
    try:
        result = fn()
    except Invalid as exc:
        if str(exc) != reason:
            raise
        print("REJECT", name, reason)
    else:
        if reason:
            raise AssertionError((name, reason, result))
        print("PASS", name)


def pair_mutations():
    for index in (1, 19):
        for key in ("startup_ns", "irq_ns", "latency_ns", "stop_ns", "recovery_ns", "skew_ns", "cadence_ns"):
            for value in (0, 2**61) if key in ("startup_ns", "irq_ns") else (0,):
                runs = measurements()
                runs[index][key] = value
                report = {}
                evaluate("A", "B", runs, report=report)
                if report["runs"][index][key] != value:
                    raise AssertionError((index, key, value))
                print("PASS reported", index, key, value)
            for malformed in (None, -1, "0", False):
                runs[index][key] = malformed
                check(f"{index} {key} {malformed}", lambda: evaluate("A", "B", runs),
                      "schema measurement."+key)
        runs = measurements()
        runs[index]["system_ns"] = runs[index]["cpu_ns"]-1
        check(f"CPU scope {index}", lambda: evaluate("A", "B", runs), "system CPU attribution")
    for i in (10, 12, 14, 16, 18):
        runs = measurements()
        runs[i]["stalls"] = runs[i+1]["stalls"] = 1
        check(f"same stalls {i}", lambda: evaluate("A", "B", runs))
        runs[i if runs[i]["variant"] == "B" else i+1]["stalls"] += 1
        check(f"extra stall {i}", lambda: evaluate("A", "B", runs), "stalls")
    rows = measurements()
    rows[1]["cadence_ns"] += 2**50
    rows[1]["counts"] = rows[1]["decoded"] = [3599, 3601]
    rows[-1]["cpu_ns"] = 11600
    report = {}
    evaluate("A", "B", rows, "correctness", report)
    if (report["cadence_spread_ns"], report["picture_mix"][1], report["cpu_savings"][-1]) != (
            2**50, ["3599/7200", "3601/7200"], "-4/25"):
        raise AssertionError("paired diagnostics")
    print("PASS odd mix, large spread, negative correctness saving")


def report_cases(data, root):
    log, witness = envelope(data, [stream(data, root, leg) for leg in range(2)])
    for duration in (0, 2**61):
        log["records"][10].update(duration=duration, pts=0, dts=2**61)
        report = {}
        compare(data, (log, witness), report)
        leg = report["legs"][0]
        if (leg["duration_ns"]["max" if duration else "min"] != duration or
                leg["pts_dts_ns"]["min"] != -(2**61) or leg["transit_ns"]["max"] != 0 or
                leg["arrival_lead_ns"] != -NS//2 or leg["pts_step_ns"]["min"] != -19*NS or
                leg["pts_drift_ns"]["min"] != -20*NS or report["start_skew_ns"] != 0 or
                leg["nominal_counts"] != [120] or not leg["nominal"]):
            raise AssertionError(leg)
        print("PASS duration", duration, "and signed clock observations")
    log, witness = envelope(data, [stream(data, root, leg, reserve=1) for leg in range(2)])
    log["coverage"][0]["last"] += NS+1
    next(row for row in reversed(log["records"]) if row["leg"] == 0)["output"] += NS+1
    for mark in witness["records"]:
        if mark["leg"] == 0:
            mark["receiver"] += NS+1
    report = {}
    compare(data, (log, witness), report)
    if report["legs"][0]["context_stalls"] != [dict(stage="capture", index=122, gap_ns=2*NS+1)]:
        raise AssertionError(report["legs"][0])
    print("PASS trailing guard gap reported")
    rows = log["records"]
    rows[2]["output"] = rows[1]["output"]-1
    from quality_window import select
    check("probe order", lambda: select(data, rows), "output order")


def last_picture(data, root, num, den):
    sample = dict(data, tuples=[["h264", 320, 240, num, den]])
    streams = [stream(sample, root, leg, reserve=1) for leg in range(2)]
    for legs in ((0,), (0, 1)):
        current = dict(sample, devices=sample["devices"][:len(legs)])
        if len(legs) == 1:
            current["bench"] = dict(sample["bench"], cell="rock-single")
            current["allowlist"] = [dict(sample["allowlist"][0], cell="rock-single", devices=current["devices"])]
        for leg in legs:
            sources = streams[:len(legs)]
            if len(legs) == 2:
                # Force a tight intersection. At 25 Hz this is the 1070 ms reproducer.
                delay = (len(streams[0])-1)*NS*den//num-135*NS-NS*den//(4*num)
                sources[1-leg] = stream(sample, root, 1-leg, phase=delay, reserve=1)
            clean = envelope(current, sources, 10_000_000)
            name = f"last {num}/{den} cameras={len(legs)} leg={leg}"
            check(name, lambda: compare(current, clean))
            bound = clean[0]["coverage"][leg]
            span = bound["start"], bound["end"]
            index = max(i for i, event in enumerate(sources[leg]) if measured(event["arrival"], span))
            # Remove the true scene picture, not its counter. The N-buffer
            # probe continues to the next frame, so offsets still look intact.
            source = sources[leg]
            extra = copy.deepcopy(source[-1])
            extra["arrival"] += NS*den//num
            extra["aus"][0].update(output=extra["arrival"], pts=extra["arrival"], dts=extra["arrival"],
                                   sha256="e"*64)
            sources[leg] = source[:index]+source[index+1:]+[extra]
            for i, event in enumerate(sources[leg]):
                if i >= index:
                    event = dict(event, sequence=i, aus=[dict(event["aus"][0], offset=i)])
                    sources[leg][i] = event
            bad = envelope(current, sources, 10_000_000)
            for mark in bad[1]["records"]:
                if mark["leg"] == leg and mark["sequence"] >= index:
                    for field in ("input_id", "decoded_id", "program_id"):
                        mark[field] += 1
            check(name, lambda: compare(current, bad), "input gap or duplicate")


def main():
    from quality_boundary_test import independent_mutations
    from quality_phase_test import jittered
    pair_mutations()
    build = Path(os.environ["QUALITY_BUILD"])
    with tempfile.TemporaryDirectory(dir=build) as temp:
        root = Path(temp).resolve().relative_to(Path.cwd())
        data = fixtures(build, root)
        independent_mutations(data, root)
        report_cases(data, root)
        for n, d in [(fps, 1) for fps in (24, 25, 30, 50, 60)] + [(fps, 1001) for fps in (24000, 30000, 60000)]:
            jittered(dict(data, tuples=[["h264", 320, 240, n, d]]), root)
            last_picture(data, root, n, d)
    print("PASS independent sweep RUN_COMPLETE")


if __name__ == "__main__":
    main()
