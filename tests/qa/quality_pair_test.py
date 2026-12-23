"""Matched run controls test the reducer, not a hardware claim."""
import copy
import hashlib

from quality_manifest import Invalid


def measurements() -> list[dict]:
    order = ["A"]*10 + list("ABBAABBAAB")
    runs = []
    for index, variant in enumerate(order):
        runs.append({
            "variant": variant, "run": hashlib.sha256(str(index).encode()).hexdigest(),
            "conditions": "a"*64, "loaded": ("b" if variant == "A" else "c")*64,
            "start": index*140*10**9, "warmup_ns": 15*10**9, "measured_ns": 120*10**9,
            "counts": [3600, 3600], "decoded": [3600, 3600],
            "cpu_ns": 10000 if variant == "A" else 8000, "system_ns": 12000, "irq_ns": 100,
            "cadence_ns": 100, "latency_ns": 300, "skew_ns": 10, "stop_ns": 20,
            "recovery_ns": 40, "rss_kib": 500, "startup_ns": 200,
            "backlog_growth": False, "throttled": False, "stalls": 0,
            "exclusive": True, "restored": True, "complete": True, "eligible": True,
            "equal_control": True, "unequal_rejected": True, "failure_windows": [],
        })
    return runs


def pair_cases() -> None:
    from quality_pairs import evaluate
    runs = measurements()
    evaluate("A", "B", runs)
    print("PASS five A/A then five alternating pairs; warmup excluded")
    for field in runs[0]:
        for label, replacement in (("null", None), ("empty", ""), ("type", {}), ("missing", None)):
            bad = copy.deepcopy(runs)
            if label == "missing":
                del bad[0][field]
            else:
                bad[0][field] = replacement
            try:
                evaluate("A", "B", bad)
            except Invalid as exc:
                if str(exc) != "schema measurement."+field:
                    raise AssertionError((field, label, str(exc))) from exc
            else:
                raise AssertionError((field, label))
        print("FIELD measurement."+field, "null,empty,type,missing REJECT schema measurement."+field)
    print("SWEEP measurement total", 4*len(runs[0]))
    mutations = [
        ("run", runs[1]["run"], "duplicate run"), ("conditions", "f"*64, "conditions"),
        ("start", 1, "run overlap"), ("warmup_ns", 0, "measurement interval"),
        ("measured_ns", 119999999999, "measurement interval"),
        ("loaded", "e"*64, "variant artifacts"), ("counts", [3600, 3599], "picture counts"),
        ("decoded", [3599, 3600], "picture counts"), ("stalls", 1, "stalls"),
        ("cpu_ns", 10001, "paired CPU"), ("failure_windows", [[0, 1]], "failure windows"),
        ("cadence_ns", 1000101, "cadence_ns"),
    ]
    mutations.extend((k, False, k) for k in ("exclusive", "restored", "complete", "eligible",
                                              "equal_control", "unequal_rejected"))
    mutations.extend((k, True, k) for k in ("backlog_growth", "throttled"))
    mutations.extend((k, runs[0][k]+1, k) for k in ("system_ns", "latency_ns", "skew_ns",
                                                  "stop_ns", "recovery_ns", "rss_kib"))
    for key, value, reason in mutations:
        bad = copy.deepcopy(runs)
        bad[-1][key] = value
        reject(bad, reason)
    for case in ("noise", "median"):
        bad = copy.deepcopy(runs)
        if case == "noise":
            bad[1]["cpu_ns"] = 12500
            bad[1]["system_ns"] = 12500
        else:
            for item in bad:
                if item["variant"] == "B":
                    item["cpu_ns"] = 9500
        reject(bad, "CPU threshold")
    print("SWEEP paired total", len(mutations)+2)
    for percent in (5, 6, 9):
        bad = copy.deepcopy(runs)
        for row in bad:
            if row["variant"] == "B":
                row["cpu_ns"] = 10000 - 100*percent
        reject(bad, "CPU threshold")
    # A correctness repair can cost CPU. It is not an optimization approval.
    repair = copy.deepcopy(runs)
    repair[-1]["cpu_ns"] = 11000
    evaluate("A", "B", repair, purpose="correctness")
    print("PASS correctness cost recorded without optimization credit")
    for i in range(20):
        variable = measurements()
        variable[i]["counts"] = variable[i]["decoded"] = [3600, 3601]
        for row in variable:
            total = sum(row["counts"])
            row["system_ns"] = 12*total
            row["cpu_ns"] = total*(10 if row["variant"] == "A" else 9)
        evaluate("A", "B", variable)
    print("PASS exact 10% per picture with one extra picture in each of 20 positions")
    # A mean would make both decisions incorrectly.
    for savings, outcome in [([1, 1, 1000, 1000, 1000], True), ([999, 999, 999, 4000, 4000], False)]:
        mixed = measurements()
        for row, saved in zip((r for r in mixed if r["variant"] == "B"), savings, strict=True):
            row["cpu_ns"] = 10000-saved
        if outcome:
            evaluate("A", "B", mixed)
        else:
            reject(mixed, "CPU threshold")
        print("MEDIAN", savings, outcome)


def reject(runs: list[dict], reason: str) -> None:
    from quality_pairs import evaluate
    try:
        evaluate("A", "B", runs)
    except Invalid as exc:
        if str(exc) != reason:
            raise AssertionError((reason, str(exc))) from exc
        print("REJECT matched", reason)
    else:
        raise AssertionError(reason)
