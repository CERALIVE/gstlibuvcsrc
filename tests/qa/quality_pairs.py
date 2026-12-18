"""Reduce attested, matched continuous-window measurements, never startup CPU."""
from pathlib import Path
from collections.abc import Callable
from fractions import Fraction
from statistics import median

from quality_custody import attest, fingerprint, trusted
from quality_manifest import Document, Invalid, digest, local, number, read_json, require, validate
from quality_window import MEASURE, SPAN, WARMUP, Stalls, Timing, summary
from quality_schema import array, shape, text

GUARDS = ("system_ns", "latency_ns", "skew_ns", "stop_ns", "recovery_ns", "rss_kib")
FLAGS = ("exclusive", "restored", "complete", "eligible", "equal_control", "unequal_rejected")
BAD = ("backlog_growth", "throttled")
METRICS = (*GUARDS, "irq_ns", "startup_ns", "cpu_ns", "cadence_ns")
Receipt = tuple[Document, Document]
Loader = Callable[[Path], tuple[Document, Receipt]]
Guard = tuple[int | None, str]


def schedule(a: str, b: str, order: list[str]) -> None:
    require(a != b and order == [a]*10 + [a, b, b, a, a, b, b, a, a, b], "paired order")


def per_picture(row: Document, key: str) -> Fraction:
    return Fraction(row[key], sum(row["counts"]))


def quality_values(row: Document, legs: list[Timing] | None) -> dict[Guard, Fraction]:
    # CPU, process peak, Stop and recovery are measured once for the run.
    values: dict[Guard, Fraction] = {(None, "system_ns"): per_picture(row, "system_ns")}
    for key in ("rss_kib", "stop_ns", "recovery_ns"):
        values[None, key] = Fraction(row[key])
    # Scalar policy probes have no captures. Bound runs always use the
    # individual witnesses, never the maximum in the attribution record.
    for camera, timing in enumerate(legs if legs is not None else [row]):
        for key in ("latency_ns", "skew_ns", "cadence_ns"):
            values[camera, key] = Fraction(timing[key])
    return values


def ranked(stalls: Stalls) -> dict[tuple[int, str], list[int]]:
    groups: dict[tuple[int, str], list[int]] = {}
    for (leg, stage, _), duration in stalls.items():
        groups.setdefault((leg, stage), []).append(duration)
    for durations in groups.values():
        durations.sort(reverse=True)
    return groups


def compare_stalls(reference: Stalls, candidate: Stalls) -> None:
    baseline = ranked(reference)
    for key, durations in ranked(candidate).items():
        previous = baseline.get(key, [])
        require(len(durations) <= len(previous) and
                all(delta <= previous[k] for k, delta in enumerate(durations)), key[1]+" stall")


def evaluate(a: str, b: str, runs: list[Document], purpose: str = "target", report=None,
             observed_stalls: dict[str, Stalls] | None = None,
             observed_timing: dict[str, list[Timing]] | None = None) -> None:
    require(purpose in ("target", "outside", "correctness"), "comparison purpose")
    require(isinstance(runs, list) and all(isinstance(r, dict) for r in runs), "paired runs")
    rules = {"variant": text, "run": digest, "conditions": digest, "loaded": digest,
             "counts": array, "decoded": array, "failure_windows": lambda v: isinstance(v, list),
             **dict.fromkeys((*METRICS, "start", "warmup_ns", "measured_ns", "stalls"), number),
             **dict.fromkeys((*FLAGS, *BAD), lambda v: type(v) is bool)}
    for row in runs:
        shape("measurement", row, rules)
    schedule(a, b, [r.get("variant") for r in runs])
    observed = set()
    artifacts = {}
    for i, row in enumerate(runs):
        require(row["run"] not in observed, "duplicate run")
        observed.add(row["run"])
        require(row["conditions"] == runs[0]["conditions"], "conditions")
        require(not i or row["start"] >= runs[i-1]["start"]+SPAN, "run overlap")
        require((row["warmup_ns"], row["measured_ns"]) == (WARMUP, MEASURE), "measurement interval")
        loaded = row["loaded"]
        require(digest(loaded) and loaded == artifacts.setdefault(row["variant"], loaded),
                "variant artifacts")
        for key in ("counts", "decoded"):
            require(isinstance(row[key], list) and 1 <= len(row[key]) <= 2 and
                    all(number(v) and v > 0 for v in row[key]) and
                    row[key] == row["counts"] and len(row[key]) == len(runs[0]["counts"]),
                    "picture counts")
        require(row["cpu_ns"] > 0, "CPU baseline denominator")
        # Both counters are aggregate CPU time on the same interval. IRQ
        # is separate telemetry, not another term to add to either counter.
        require(row["system_ns"] >= row["cpu_ns"], "system CPU attribution")
        for key in FLAGS:
            require(row[key] is True, key)
        for key in BAD:
            require(row[key] is False, key)
        require(row["failure_windows"] == [], "failure windows")
    require(artifacts[a] != artifacts[b], "variant artifacts")
    baseline = list(zip(runs[:10:2], runs[1:10:2], strict=True))
    noise = max(abs(1-per_picture(y, "cpu_ns")/per_picture(x, "cpu_ns")) for x, y in baseline)
    values = {r["run"]: quality_values(r, observed_timing[r["run"]] if observed_timing is not None else None)
              for r in runs}
    limits = {guard: max(abs(values[x["run"]][guard]-values[y["run"]][guard]) for x, y in baseline)
              for guard in values[runs[0]["run"]]}
    if report is not None:
        report.update(runs=runs, picture_mix=[[str(Fraction(n, sum(r["counts"]))) for n in r["counts"]]
                                             for r in runs],
                      cadence_spread_ns=max(abs(x["cadence_ns"]-y["cadence_ns"]) for x, y in baseline),
                      cpu_noise=str(noise))
        report["repeatability"] = [dict(camera=camera, metric=key, spread=str(delta))
                                   for (camera, key), delta in limits.items()]
    improvements = []
    for i in range(10, 20, 2):
        pair = {r["variant"]: r for r in runs[i:i+2]}
        ref, candidate = pair[a], pair[b]
        if observed_stalls is not None:
            compare_stalls(observed_stalls[ref["run"]], observed_stalls[candidate["run"]])
        require(candidate["stalls"] <= ref["stalls"], "stalls")
        saving = 1 - per_picture(candidate, "cpu_ns")/per_picture(ref, "cpu_ns")
        if purpose == "target":
            require(saving > 0, "paired CPU")
        elif purpose == "outside":
            require(saving >= -noise, "outside noise")
        improvements.append(saving)
        if report is not None:
            report.setdefault("cpu_savings", []).append(str(saving))
        for guard, spread in limits.items():
            _, key = guard
            allowance = 1_000_000 if key == "cadence_ns" else spread
            require(values[candidate["run"]][guard] <= values[ref["run"]][guard]+allowance, key)
    if purpose == "target":
        require(median(improvements) >= Fraction(1, 10) and median(improvements) > noise, "CPU threshold")


def conditions(data: Document) -> str:
    context = {k: data[k] for k in ("case", "reference", "order", "devices", "tuples")}
    context["bench"] = {k: v for k, v in data["bench"].items() if k != "run"}
    return fingerprint(context)


def paired(data: Document, current: tuple[Document, Document], manifest: Path | None = None,
           report=None) -> str:
    """Each companion must pass its own capture/restore and interval checks.

    External observers supply host/system counters, audio and receiver proof,
    fixture provenance and failure-drill verdicts. No local substitute.
    """
    if data["order"] == [data["reference"]]:
        raise Invalid("requires hardware-provisioned evidence")
    require(manifest is not None, "manifest path")
    table = Path("/etc/uvc-quality/pairs") / (conditions(data)+".json")
    trusted(table)
    index = read_json(table)
    require(index.keys() == {"runs", "terminal", "purpose"} and index["terminal"] == "RUN_COMPLETE",
            "paired runs")

    def load(path: Path) -> tuple[Document, Receipt]:
        other = read_json(path)
        validate(other)
        require(other["class"] == "physical", "paired evidence class")
        return other, attest(other, local(other["output"]))

    bind_runs(manifest, data, current, index["runs"], load, index["purpose"], report)
    return index["purpose"]


def bind_runs(manifest: Path, data: Document, current: Receipt, entries: list[Document], load: Loader,
              purpose: str = "target", report=None) -> None:
    from quality_board import approved, compare
    require(len(data["order"]) == 20, "paired order")
    a, b = data["reference"], data["order"][11]
    schedule(a, b, data["order"])
    require(isinstance(entries, list) and len(entries) == 20, "paired runs")
    paths = []
    for entry in entries:
        require(isinstance(entry, dict) and entry.keys() == {"manifest", "metrics"}, "paired runs")
        try:
            paths.append(local(entry["manifest"]))
        except (Invalid, ValueError) as exc:
            raise Invalid("manifest path") from exc
    require(len(set(paths)) == 20 and manifest in paths, "manifest path")
    rows, pairs, helpers = [], {}, set()
    observations: dict[str, Stalls] = {}
    timings: dict[str, list[Timing]] = {}
    last_guard = None
    for path, entry in zip(paths, entries, strict=True):
        metrics = entry["metrics"]
        require(isinstance(metrics, dict), "measurement fields")
        other, receipts = (data, current) if path == manifest else load(path)
        require(metrics.get("run") == fingerprint(other), "manifest path")
        approved(other, data["bench"]["cell"])
        details = {} if report is not None else None
        stalls: Stalls = {}
        legs: list[Timing] = []
        counts = compare(other, receipts, details, paired_stalls=stalls, paired_timing=legs)
        observations[metrics["run"]] = stalls
        timings[metrics["run"]] = legs
        if report is not None:
            report.setdefault("observations", []).append(details)
            if path == manifest:
                report["current_counts"] = counts
        log, _ = receipts
        first_guard = min(c["first"] for c in log["coverage"])
        require(last_guard is None or first_guard >= last_guard, "raw custody overlap")
        last_guard = max(c["last"] for c in log["coverage"])
        require(metrics.get("variant") == other["variant"]
                and metrics.get("conditions") == conditions(other) == conditions(data)
                and metrics.get("loaded") == fingerprint(log["loaded"])
                and metrics.get("start") == log["coverage"][0]["start"]
                and metrics.get("counts") == counts, "paired binding")
        require(number(metrics.get("cpu_ns")) and
                metrics["cpu_ns"] <= Fraction(str(log["process_cpu_s_including_startup"]))*10**9,
                "CPU exceeds process total")
        require(metrics.get("rss_kib") == log["peak_rss_kib"], "peak RSS attribution")
        for key, actual in summary(legs).items():
            require(metrics.get(key) == actual, "witness "+key)
        helpers.add(log["loaded"]["helper"])
        pair = log["loaded"]["plugin"], log["loaded"]["library"]
        require(pairs.setdefault(other["variant"], pair) == pair, "variant artifacts")
        rows.append(metrics)
    require(len(helpers) == 1, "helper attribution")
    require(len(set(pairs.values())) == 2, "variant artifacts")
    evaluate(a, b, rows, purpose, report, observations, timings)
