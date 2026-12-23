"""Measured clock edges and paired profiles, on callback-derived receipts."""
import os
import tempfile
from bisect import bisect_left
from pathlib import Path
from unittest.mock import patch

from quality_board import compare
from quality_manifest import Invalid
from quality_pair_test import measurements
from quality_pairs import evaluate
from quality_regressions import fixtures
from quality_rules import RATES
from quality_samples import NS, envelope, stream


def coverage():
    import quality_rules as rules
    # Supply an independent snapshot to the checker before removing a row.
    text = "\n".join(dict.fromkeys(line.split(" | ")[1] for line in rules.table().splitlines()[2:]))
    rules.check_contract(text)
    print("PASS original contract")
    addition = "Reject runs with p95 latency above 40 ms."
    with patch.dict(rules.EXTERNAL):
        for key in ("untested", None):
            sentence = rules.EXTERNAL.pop(key) if key else addition
            try:
                rules.check_contract(text if key else text+"\n"+addition)
            except ValueError as exc:
                if sentence not in str(exc):
                    raise
                print("REJECT unmapped", sentence)
            else:
                raise AssertionError(sentence)
            if key:
                rules.EXTERNAL[key] = sentence


def verify(label, action, expected=None):
    try:
        action()
    except Invalid as exc:
        if str(exc) != expected:
            raise
        print("REJECT", label, expected)
    else:
        if expected:
            raise AssertionError((label, expected))
        print("PASS", label)


def paired(candidate, reference=None):
    rows = measurements()
    profiles = {r["run"]: {} for r in rows}
    profiles[rows[18]["run"]] = reference or {}
    profiles[rows[19]["run"]] = candidate
    evaluate("A", "B", rows, observed_stalls=profiles)


def profiles():
    # Same distributions, different order and picture positions.
    ref = {(0, "receiver", 500): 100000000, (0, "receiver", 800): 120000000}
    for key, values, reason in (
        ("shift", [120000000, 100000000], None),
        ("shorter", [99999999, 119999999], None),
        ("removed", [120000000], None),
        ("longest", [120000001, 90000000], "receiver stall"),
        ("second", [110000000, 100000001], "receiver stall"),
        ("extra", [90000000]*3, "receiver stall"),
    ):
        candidate = {(0, "receiver", 2500+i): v for i, v in enumerate(values)}
        verify(key, lambda: paired(candidate, ref), reason)
    for leg, stage in ((1, "receiver"), (0, "capture"), (0, "input")):
        verify(f"isolated {leg} {stage}", lambda: paired({(leg, stage, 500): 100000000}, ref), stage+" stall")
    for i in range(20):
        rows = measurements()
        for value in (0, 1, 1000):
            rows[i]["cpu_ns"] = value
            verify(f"CPU {i} {value}", lambda: evaluate("A", "B", rows, purpose="correctness"),
                   "CPU baseline denominator" if not value else None)


def edge_trial(data, receipt, stage, first, last, inside, label):
    log, witness = receipt
    rows, marks = log["records"], witness["records"]
    target, key = {"input": (marks, "arrival"), "receiver": (marks, "receiver"),
                   "capture": (rows, "output")}[stage]
    times = [r[key] for r in target]
    i = bisect_left(times, first)-2
    j = bisect_left(times, last)
    # Keep all pictures and compress only the preceding spacing. The other
    # two monotonic clocks remain regular, so no other gate can mask this one.
    if not 0 <= i < j-1 < len(times)-1:
        raise AssertionError((i, j, label))
    for pos in range(i+1, j+1):
        time = last if pos == j else times[i]+(first-times[i])*(pos-i)//(j-i-1)
        target[pos][key] = time
        if stage == "input":
            witness["deliveries"][pos]["arrival"] = time
    try:
        num, den = data["tuples"][0][-2:]
        bad = inside*num > 2*NS*den
        reason = stage+" stall" if bad else None
        verify(label+" standalone", lambda: compare(data, receipt), reason)
        observed = {}
        report = {}
        compare(data, receipt, report, paired_stalls=observed)
        leg = report["legs"][0]
        if list(observed.values()) != ([inside] if bad else []):
            raise AssertionError((label, observed))
        if not bad and not any(e["stage"] == stage and e["gap_ns"] == last-first for e in leg["context_stalls"]):
            raise AssertionError((label, leg))
        verify(label+" matched", lambda: paired(observed), reason)
        if bad:
            verify(label+" shared", lambda: paired(observed, {(0, stage, 99): inside}))
    finally:
        for pos in range(i+1, j+1):
            target[pos][key] = times[pos]
            if stage == "input":
                witness["deliveries"][pos]["arrival"] = times[pos]


def edges(data, root, num, den):
    device = data["devices"][:1]
    sample = dict(data, devices=device, tuples=[["h264", 320, 240, num, den]],
                  bench=dict(data["bench"], cell="rock-single"),
                  allowlist=[dict(data["allowlist"][0], cell="rock-single", devices=device)])
    log, witness = envelope(sample, [stream(sample, root, 0, reserve=1)], latency=NS//2)
    for mark, delivery in zip(witness["records"], witness["deliveries"], strict=True):
        mark["arrival"] -= NS//2
        delivery["arrival"] = mark["arrival"]
    span = log["coverage"][0]
    opening, closing = span["start"]+15*NS, span["end"]
    limit = 2*NS*den//num
    verify(f"healthy {num}/{den}", lambda: compare(sample, (log, witness)))
    for stage in ("input", "capture", "receiver"):
        for tick in (-1, 0, 1):
            duration = limit+tick
            for side, start, end in (("open", opening-2*limit, opening+duration),
                                     ("close", closing-duration, closing+2*limit)):
                edge_trial(sample, (log, witness), stage, start, end, duration,
                           f"{num}/{den} {stage} {side} {tick}")
        edge_trial(sample, (log, witness), stage, closing+limit, closing+3*limit, 0,
                   f"{num}/{den} {stage} reserve")


if __name__ == "__main__":
    coverage()
    profiles()
    build = Path(os.environ["QUALITY_BUILD"])
    with tempfile.TemporaryDirectory(dir=build) as temp:
        root = Path(temp).resolve().relative_to(Path.cwd())
        data = fixtures(build, root)
        for n, d in RATES:
            edges(data, root, n, d)
    print("PASS measured edge sweep RUN_COMPLETE")
