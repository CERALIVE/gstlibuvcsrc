"""Matched-table tests. No external anchors or public physical verdicts."""
import copy
from pathlib import Path

from quality_custody import fingerprint
from quality_manifest import Invalid
from quality_pair_test import measurements
from quality_pairs import Receipt, bind_runs, conditions
from quality_samples import NS, envelope, stream


def captures(data: dict, root: Path, stagger: int = 0) -> tuple[list[dict], dict[Path, tuple[dict, Receipt]]]:
    entries = []
    samples = {}
    rows = measurements()
    for i, row in enumerate(rows):
        variant = row["variant"]
        name = root / f"run{i}.json"
        current = copy.deepcopy(data)
        current.update(order=[r["variant"] for r in rows], reference="A", variant=variant)
        current["output"] = str(root / f"session{i}")
        current["bench"]["run"] = current["allowlist"][0]["run"] = f"run{i}"
        streams = [stream(current, root, leg, phase=i*140*NS+leg*stagger) for leg in range(2)]
        # Bind synthetic deployment labels only after the actual callback ran.
        if variant == "B":
            current["artifacts"]["plugin"]["sha256"] = "c"*64
        snapshot = envelope(current, streams, latency=10_000_000)
        log, _ = snapshot
        row.update(run=fingerprint(current), conditions=conditions(current),
                   loaded=fingerprint(log["loaded"]), start=log["coverage"][0]["start"],
                   counts=[120, 120], decoded=[120, 120], latency_ns=10_000_000,
                   skew_ns=1, cadence_ns=0, rss_kib=log["peak_rss_kib"])
        entries.append(dict(manifest=str(name), metrics=row))
        samples[name] = current, snapshot
    return entries, samples


def bindings(data: dict, root: Path):
    entries, samples = captures(data, root)
    current_path = root / "run0.json"
    current, receipt = samples[current_path]

    def load(path: Path) -> tuple[dict, Receipt]:
        if path == current_path:
            raise AssertionError("reopened authenticated current path")
        return samples[path]

    def check(reason: str = "") -> None:
        try:
            bind_runs(current_path, current, receipt, entries, load)
        except Invalid as exc:
            if not reason or str(exc) != reason:
                raise
        else:
            if reason:
                raise AssertionError(reason)
        print("REJECT" if reason else "PASS", "matched binding", reason or "20 real replay envelopes")

    check()
    for i, entry in enumerate(entries):
        current_path = Path(entry["manifest"])
        current, receipt = samples[current_path]
        check()
        for index in (i, (i+1) % 20):
            ref = entries[index]
            original = ref["manifest"]
            for bad in (None, 1, "", str(root / f"run{(index+1)%20}.json")):
                ref["manifest"] = bad
                check("manifest path")
            ref["manifest"] = original
    print("INDEX 20 positions x 2 roles x 4 invalid paths rejected")
    current_path = root / "run0.json"
    current, receipt = samples[current_path]
    entries[0]["metrics"]["cpu_ns"] = NS+1
    check("CPU exceeds process total")
    entries[0]["metrics"]["cpu_ns"] = 10000
    # One isolated receiver pause leaves nearest-rank p99 unchanged.
    # Two identical pauses are not an extra candidate stall.
    for ref, candidate in ((18, 19), (13, 12)):
        a, b = [samples[Path(entries[i]["manifest"])][1][1]["records"] for i in (ref, candidate)]
        for marks, reason in ((b, "receiver stall"), (a, "")):
            marks[49]["receiver"] -= 5
            marks[50]["receiver"] += NS-3
            check(reason)
        b[50]["receiver"] += 1
        check("receiver stall")
        b[50]["receiver"] -= 1
        # Shift the reference to another ordinal. Only moving it to the
        # other camera should stop it from covering the same candidate pause.
        a[49]["receiver"] += 5
        a[50]["receiver"] -= NS-3
        for leg, reason in ((0, ""), (1, "receiver stall")):
            track = [mark for mark in a if mark["leg"] == leg]
            track[89]["receiver"] -= 5
            track[90]["receiver"] += NS-3
            check(reason)
            track[89]["receiver"] += 5
            track[90]["receiver"] -= NS-3
        b[49]["receiver"] += 5
        b[50]["receiver"] -= NS-3
    check()
    for index in (1, 19):
        for peak in (99, 101, 100000):
            entries[index]["metrics"]["rss_kib"] = peak
            check("peak RSS attribution")
        entries[index]["metrics"]["rss_kib"] = 100
    for key in ("cadence_ns", "latency_ns", "skew_ns"):
        entries[0]["metrics"][key] += 1
        check("witness "+key)
        entries[0]["metrics"][key] -= 1
    entries[0]["manifest"], entries[1]["manifest"] = entries[1]["manifest"], entries[0]["manifest"]
    check("manifest path")
    entries[0]["manifest"], entries[1]["manifest"] = entries[1]["manifest"], entries[0]["manifest"]
    clean = copy.deepcopy((entries, samples))
    for entry in entries:
        row = entry["metrics"]
        if row["variant"] == "B":
            other, (log, witness) = samples[Path(entry["manifest"])]
            for role in ("plugin", "helper"):
                digest = current["artifacts"][role]["sha256"] if role == "plugin" else "f"*64
                other["artifacts"][role]["sha256"] = log["loaded"][role] = digest
            log["manifest"] = witness["manifest"] = row["run"] = fingerprint(other)
            row["loaded"] = fingerprint(log["loaded"])
    check("helper attribution")

    def trial(code, key, value):
        rows, registry = clean
        table = copy.deepcopy(rows)
        modified = dict(registry)
        if key == "paths":
            table = (table+table)[:value]
        elif key in ("current", "companion"):
            target = int(key == "companion")
            if value != 1:
                table[target if not value else target+2]["manifest"] = table[target+2 if not value else target]["manifest"]
        elif key == "process":
            table[-1]["metrics"]["cpu_ns"] = value
            for item in table:
                item["metrics"]["system_ns"] = NS+1
        elif key == "rawgap":
            path = Path(table[0]["manifest"])
            other, (log, witness) = registry[path]
            following = registry[Path(table[1]["manifest"])][1][0]["coverage"]
            coverage = copy.deepcopy(log["coverage"])
            coverage[1]["last"] = min(b["first"] for b in following)-value
            modified[path] = other, (dict(log, coverage=coverage), witness)
        elif key == "count":
            table[-1]["metrics"]["counts"][0] = value
        elif key == "peak":
            table[-1]["metrics"]["rss_kib"] = value
        else:
            for i, entry in enumerate(table):
                path = Path(entry["manifest"])
                other, (log, witness) = registry[path]
                if key == "helper":
                    if not value or i != (0 if value < 0 else 19):
                        continue
                    role, digest = "helper", "f"*64
                else:
                    if value == 2 or (value == 3 and i != 19):
                        continue
                    role = "plugin"
                    digest = current["artifacts"][role]["sha256"] if value == 1 else "d"*64
                other = copy.deepcopy(other)
                other["artifacts"][role]["sha256"] = digest
                loaded = {**log["loaded"], role: digest}
                run = fingerprint(other)
                entry["metrics"].update(run=run, loaded=fingerprint(loaded))
                modified[path] = other, (dict(log, manifest=run, loaded=loaded), dict(witness, manifest=run))
        code(current_path, *modified[current_path], table, modified.__getitem__, purpose="correctness")
    return trial
