"""Review counterexamples through the callback and the actual offline scorers."""
import os
import subprocess
import tempfile
from pathlib import Path

from quality import score
from quality_board import compare
from quality_manifest import Invalid
from quality_pair_test import measurements
from quality_pairs import evaluate
from quality_samples import NS, envelope, stream


def edges(data, root):
    errors = []

    def expect(name, fn, reason=""):
        try:
            fn()
            got = ""
        except Invalid as exc:
            got = str(exc)
        print("EDGE", name, "expected", reason or "accept", "got", got or "accept")
        if got != reason:
            errors.append(name)

    sample = dict(data, tuples=[["h264", 320, 240, 25, 1]])
    left, right = [stream(sample, root, leg) for leg in range(2)]

    def arrival(delta):
        log, witness = envelope(sample, [left, right], latency=10_000_000)
        for i, advance, sink in ((500, -2_000_000, 0), (501, delta-42_000_000, delta-42_000_000)):
            row, mark = log["records"][i], witness["records"][i]
            row["output"] += sink
            for k in ("pts", "dts"):
                row[k] += advance
            mark["receiver"] += sink
            mark["audio_marker"] += sink
            mark["arrival"] += advance
            witness["deliveries"][i]["arrival"] += advance
        compare(sample, (log, witness))

    for ns in (79999999, 80000000, 80000001, 81000000):
        expect(f"input {ns}", lambda: arrival(ns), "input stall" if ns > 80000000 else "")

    def early():
        import copy
        shifted = copy.deepcopy(left)
        event = shifted[376]
        event["arrival"] -= 1000
        for k in ("output", "pts", "dts"):
            event["aus"][0][k] -= 1000
        counts = compare(sample, envelope(sample, [shifted, right]))
        if counts != [3000, 3000]:
            raise AssertionError(counts)

    expect("opening -1us", early)
    for delay in (60, 250):
        def stagger():
            earlier = stream(sample, root, 0, reserve=1)
            later = stream(sample, root, 1, phase=delay*10**6, reserve=1)
            counts = compare(sample, envelope(sample, [earlier, later]))
            if counts != [3000, 3000]:
                raise AssertionError(counts)
        expect(f"start {delay}ms", stagger)

    def mix():
        rows = measurements()
        rows[7]["counts"] = rows[7]["decoded"] = [3601, 3600]
        evaluate("A", "B", rows)

    def cadence():
        rows = measurements()
        rows[1]["cadence_ns"] += 100
        rows[-1]["cadence_ns"] += 500000
        evaluate("A", "B", rows)

    expect("variable mix", mix)
    expect("cadence +0.5ms", cadence)
    for field, delta in (("audio_marker", 41000000), ("pts", 200000000), ("receiver", 180*NS)):
        def shifted_clock():
            log, witness = envelope(sample, [left, right])
            for row in (log if field == "pts" else witness)["records"]:
                if row["leg"]:
                    row[field] += delta
                    if field == "pts":
                        row["dts"] += delta
            report = {}
            compare(sample, (log, witness), report, paired_stalls={})
            stats = report["legs"][1]
            observed = {
                "audio_marker": stats["audio_offset_ns"]["max"]-1,
                "pts": report["first_pts_skew_ns"],
                "receiver": stats["receiver_tail_ns"]-60_000_000,
            }
            if observed[field] != delta:
                raise AssertionError((field, observed, delta))
            return log, witness

        receipts = shifted_clock()
        expect("report "+field, lambda: compare(sample, receipts), "receiver stall" if field == "receiver" else "")

    def copies():
        log, witness = envelope(sample, [left, right])
        for i in range(100):
            j = len(left)-1+i
            log["records"][j]["sha256"] = witness["records"][j]["au_sha256"] = log["records"][i]["sha256"]
        report = {}
        compare(sample, (log, witness), report)
        if report["similarity"] != dict(shared=100, displaced=0, longest=100, ratio="100/3377", equal_sync=False):
            raise AssertionError(report)

    expect("report repeated bytes", copies)

    def host_edge(host, records):
        num, den = host["tuples"][0][-2:]
        limit = 2*NS*den//num
        for delay in (limit-1, limit, limit+1):
            host["deliveries"][-1]["delay"] = delay
            last = records[-1]
            last["callback"] = last["arrival"] + delay
            last["aus"][0].update(pts=last["callback"], dts=last["callback"], output=last["callback"])
            expect(f"host {num}/{den} {delay}", lambda: score(host, records),
                   f"callback delay {delay} ns" if delay > limit else "")

    for n, d in ((60, 1), (24000, 1001), (30000, 1001), (60000, 1001)):
        stream(dict(data, tuples=[["h264", 320, 240, n, d]]), root, 0, host_case=host_edge)
    for path in ("/outside/quality-build", "build/absent-quality-build"):
        result = subprocess.run(["bash", "tests/qa/uvc-quality.sh", "selftest"], timeout=5,
                                capture_output=True, text=True, env=dict(os.environ, QUALITY_BUILD=path))
        ok = result.returncode == 1 and path in result.stderr and "QUALITY_BUILD" in result.stderr
        print("EDGE build diagnostic", path, ok)
        if not ok:
            errors.append(path)
    if errors:
        raise AssertionError(errors)


if __name__ == "__main__":
    from quality_regressions import fixtures
    build = Path(os.environ["QUALITY_BUILD"])
    with tempfile.TemporaryDirectory(dir=build) as temp:
        path = Path(temp)
        edges(fixtures(build, path), path)
