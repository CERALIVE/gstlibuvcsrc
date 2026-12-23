"""Single-cell capture. Only board/restore inspect the approved bench."""
import fcntl
import hashlib
import json
import os
import re
import resource
import subprocess
from pathlib import Path

from quality_custody import attest, device_grant, fingerprint, grant, launch_args, restoration, trusted
from quality_manifest import Document, Invalid, identity, local, number, parse, require, sha, verify
from quality_schema import physical
from quality_window import Stalls, Timing, account, distribution, independent, intersect, select, summary


def approved(data: Document, cell: str) -> None:
    if data["order"] != [data["reference"]]:
        from quality_pairs import schedule
        require(len(data["order"]) == 20, "paired order")
        schedule(data["reference"], data["order"][11], data["order"])
    spec = data["bench"]
    require(cell in ("rock-single", "rock-dual", "orange-single", "orange-dual")
            and spec["cell"] == cell, "cell")
    for field in ("board", "kernel", "suite", "scene", "audio", "engine", "limits",
                  "governor", "affinity", "cooling", "run"):
        identity(spec[field])
    devices = data["devices"]
    require(len(devices) == (2 if cell.endswith("dual") else 1) and
            len({d["port"] for d in devices}) == len({d["locator"] for d in devices}) == len(devices),
            "device count")
    require(data["allowlist"] == [{"board": spec["board"], "cell": cell, "devices": devices,
                                   "run": spec["run"], "actions": ["board", "restore"]}],
            "equipment not approved")
    for dev in devices:
        for field in ("model", "firmware", "speed", "endpoint", "serial_hash", "driver",
                      "scene_id", "sync_id"):
            identity(dev[field])
        require(re.fullmatch(r"[1-9]\d*-\d+(\.\d+)*", dev["port"]) and
                re.fullmatch(r"bus:[1-9]\d{0,2}:[1-9]\d{0,2}", dev["locator"]) and
                dev["port"].split("-")[0] == dev["locator"].split(":")[1] and
                all(re.fullmatch("[0-9a-f]{4}", dev[k]) for k in ("vendor", "product")) and
                re.fullmatch(r"[0-9a-f]{64}", dev["serial_hash"]), "device identity")
    for key in ("scene_id", "sync_id"):
        require(len({d[key] for d in devices}) == len(devices), "leg identity")


def serial_digest(path: Path) -> str:
    # Match the native grant: only a missing attribute denotes no serial.
    try:
        path.lstat()
    except FileNotFoundError:
        return hashlib.sha256(b"").hexdigest()
    raw = path.read_bytes()
    require(bool(raw) and b"\0" not in raw, "device identity")
    return hashlib.sha256(raw).hexdigest()


def check_state(data: Document) -> None:
    spec = data["bench"]
    require(os.uname().nodename == spec["board"] and os.uname().release == spec["kernel"],
            "board identity")
    for dev in data["devices"]:
        base = Path("/sys/bus/usb/devices") / dev["port"]
        bus = (base / "busnum").read_text().strip()
        addr = (base / "devnum").read_text().strip()
        require(f"bus:{bus}:{addr}" == dev["locator"] and serial_digest(base / "serial") == dev["serial_hash"]
                and (base / "idVendor").read_text().strip() == dev["vendor"]
                and (base / "idProduct").read_text().strip() == dev["product"]
                and (base / "speed").read_text().strip() == dev["speed"]
                and (base / "bcdDevice").read_text().strip() == dev["firmware"], "device identity")
        for interface in ("1.0", "1.1"):
            driver = Path(f"{base}:{interface}/driver").resolve(strict=True)
            require(driver.name == dev["driver"], "driver state")


def capture(data: Document, out: Path, fd: int) -> None:
    args = launch_args(data)
    out.mkdir(mode=0o700)
    (out / "custody").write_text(grant(data))
    paths = {k: verify(v, k).resolve() for k, v in data["artifacts"].items()}
    env = {"HOME": str(out.resolve()), "GST_REGISTRY": str(out.resolve() / "registry.bin"),
           "GST_PLUGIN_SYSTEM_PATH": "", "GST_REGISTRY_FORK": "no", "CERALIVE_BOARD_TEST": "1",
           "QUALITY_CUSTODY": fingerprint(data), "QUALITY_CELL": data["bench"]["cell"],
           "QUALITY_LOCK_FD": str(fd),
           "QUALITY_LIBRARY": str(paths["library"]), "LD_LIBRARY_PATH": str(paths["library"].parent)}
    for i, dev in enumerate(data["devices"]):
        env[f"QUALITY_DEVICE_{i}"] = device_grant(dev)
    with (out / "probe.log").open("x") as stdout, (out / "diagnostics").open("x") as stderr:
        try:
            subprocess.run(args, timeout=185, check=True, env=env, stdout=stdout, stderr=stderr,
                           pass_fds=(fd,))
        finally:
            # subprocess.run reaps the child on timeout as well as normal exit.
            (out / "teardown").write_text(fingerprint(data) + "\n")
    require(not (out / "diagnostics").stat().st_size, "probe diagnostics")
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    check_state(data)
    lines = (out / "probe.log").read_text().splitlines()
    require(lines[-1] == "RUN_COMPLETE", "terminal marker")
    for key, name in zip(("plugin", "library"), lines[:2], strict=True):
        require(Path(name).resolve() == paths[key], "loaded " + key)
    records, bounds = select(data, [parse(s) for s in lines[2:-1]])
    receipt = {"schema": 1, "manifest": fingerprint(data), "loaded": {k: sha(v) for k, v in paths.items()},
               "process_cpu_s_including_startup": usage.ru_utime + usage.ru_stime,
               "peak_rss_kib": usage.ru_maxrss, "records": records, "coverage": bounds,
               "terminal": "RUN_COMPLETE"}
    (out / "ledger.json").write_text(json.dumps(receipt))
    print("CAPTURED isolated source; independent witnesses required RUN_COMPLETE")


def check_deliveries(events: list[Document], inputs: list[Document]) -> None:
    offset = 0
    for i, event in enumerate(events):
        require(number(event["sequence"], 2**32), "sequence")
        require(number(event["arrival"]) and (not i or event["arrival"] > events[i-1]["arrival"]),
                "arrival order")
        if i:
            require(event["sequence"] == (events[i-1]["sequence"]+1) % 2**32, "delivery gap")
        require(event["packet_error"] is False and isinstance(event["offsets"], list),
                "damaged delivery")
        if not event["offsets"]:
            require(event["suppression"] == "parameters" or
                    (not offset and event["suppression"] == "pre-idr"), "suppression")
        for index in event["offsets"]:
            require(event["suppression"] == "" and number(index) and index == offset < len(inputs),
                    "delivery offset")
            mark = inputs[offset]
            require(number(mark["sequence"], 2**32) and mark["sequence"] == event["sequence"] and
                    mark["arrival"] == event["arrival"], "delivery identity")
            offset += 1
    require(offset == len(inputs), "incomplete deliveries")


def compare(data: Document, receipts: tuple[Document, Document], report=None, *,
            paired_stalls: Stalls | None = None, paired_timing: list[Timing] | None = None) -> list[int]:
    """Score samples only. This function cannot issue a physical verdict."""
    log, witness = receipts
    run = fingerprint(data)
    for receipt in receipts:
        require(isinstance(receipt, dict) and receipt.get("manifest") == run, "physical receipt")
    try:
        physical(data, log, witness)
    except Invalid as exc:
        if str(exc) in {"schema video.sha256", "schema marker.au_sha256"}:
            raise Invalid("AU hash") from exc
        raise
    require(log["loaded"] == {k: v["sha256"] for k, v in data["artifacts"].items()}, "loaded pair")
    _, _, _, num, den = data["tuples"][0]
    legs = len(data["devices"])
    require(len(log["records"]) == len(witness["records"]), "incomplete interval")
    for items in (log["records"], witness["records"], witness["deliveries"]):
        require(isinstance(items, list) and all(number(r["leg"], legs) for r in items), "leg")
    require(len(log["coverage"]) == legs, "coverage leg")
    start, end = intersect(log["coverage"])
    counts, channels, summaries, timings = [], [], [], []
    first_pts = []
    for leg in range(legs):
        rows = [r for r in log["records"] if r["leg"] == leg]
        inputs = [r for r in witness["records"] if r["leg"] == leg]
        require(len(rows) == len(inputs) > 0, "incomplete leg")
        events = [d for d in witness["deliveries"] if d["leg"] == leg]
        check_deliveries(events, inputs)
        bound = log["coverage"][leg]
        device = data["devices"][leg]
        first_pts.append(rows[0]["pts"])
        require(all(bound["first"] <= row["output"] <= bound["last"]
                    for row in rows), "video window")
        for previous, current in zip(inputs, inputs[1:]):
            require(current["receiver"] > previous["receiver"] or
                    (current["sequence"] == previous["sequence"] and
                     current["receiver"] == previous["receiver"]), "receiver order")
            require(current["audio_marker"] > previous["audio_marker"], "audio order")
        for i, (row, source) in enumerate(zip(rows, inputs, strict=True)):
            require(all(source[k] == device[k] for k in ("serial_hash", "scene_id", "sync_id")),
                    "leg identity")
            require(row["offset"] == i and row["sha256"] == source["au_sha256"]
                    and row["size"] > 0,
                    "probe identity")
            require(source["packet_error"] is False and
                    all(number(source[k]) for k in ("input_id", "decoded_id", "program_id")) and
                    source["input_id"] == source["decoded_id"]
                    == source["program_id"], "decoded identity")
        stats = account(rows, inputs, (start, end), num, den, paired_stalls=paired_stalls, guards=bound)
        counts.append(stats["count"])
        timings.append(stats["timing"])
        if report is not None:
            stats.update(observe(rows, inputs, events, start, end))
            summaries.append(stats)
        channels.append(([r["sha256"] for r in rows], [r["input_id"] for r in inputs],
                         [r["audio_marker"] for r in inputs[1:-1]]))
    copies = independent(channels)
    if paired_timing is not None:
        paired_timing.extend(timings)
    if report is not None:
        starts = [b["first"] for b in log["coverage"]]
        report.update(legs=summaries, similarity=copies, start_skew_ns=max(starts)-min(starts),
                      first_pts_skew_ns=max(first_pts)-min(first_pts), coverage=log["coverage"],
                      timing=summary(timings))
    return counts


def observe(rows, marks, events, start, end):
    """Diagnostics are not admission thresholds. Preserve the signed clock offsets."""
    return dict(
        audio_offset_ns=distribution([m["audio_marker"]-r["output"] for r, m in zip(rows, marks)]),
        transit_ns=distribution([r["output"]-m["arrival"] for r, m in zip(rows, marks)]),
        pts_drift_ns=distribution([(r["pts"]-rows[0]["pts"])-(r["output"]-rows[0]["output"]) for r in rows]),
        pts_dts_ns=distribution([r["pts"]-r["dts"] for r in rows]),
        pts_step_ns=distribution([b["pts"]-a["pts"] for a, b in zip(rows, rows[1:])]),
        duration_ns=distribution([r["duration"] for r in rows]),
        arrival_lead_ns=start-events[0]["arrival"], receiver_tail_ns=marks[-1]["receiver"]-end,
        burst_step_ns=distribution([rows[i]["pts"]-rows[i-1]["pts"] for i in range(1, len(rows))
                                    if marks[i]["sequence"] == marks[i-1]["sequence"]]))


def bench(command: str, data: Document, cell: str, manifest: Path) -> None:
    out = local(data["output"])
    if command == "compare":
        approved(data, data["bench"]["cell"])
        from quality_pairs import paired
        receipts = attest(data, out)
        report = {}
        try:
            result = "pictures only; no adoption"
            if data["order"] == [data["reference"]]:
                counts = compare(data, receipts, report)
            else:
                result = "matched " + paired(data, receipts, manifest, report)
                counts = report["current_counts"]
        finally:
            print("OBSERVATIONS", json.dumps(report, sort_keys=True))
        print("PASS physical picture ledger", data["bench"]["cell"], data["bench"]["run"],
              counts, result, "RUN_COMPLETE")
        return
    require(command in ("board", "restore"), "not replay evidence")
    approved(data, cell)
    require(os.environ.get("CERALIVE_BOARD_TEST") == "1" and
            os.environ.get("QUALITY_CUSTODY") == fingerprint(data), "custody")
    # One externally provisioned, board-wide custody file, never a per-lane lock.
    path = Path("/run/uvc-quality.lock")
    trusted(path)
    with path.open("r") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        require(lock.read(16385) == grant(data), "custody")
        check_state(data)
        if command == "restore":
            require((out / "custody").read_text() == grant(data) and
                    (out / "teardown").read_text() == fingerprint(data) + "\n", "restore identity")
            with (out / "restoration.json").open("x") as stream:
                json.dump(restoration(data), stream)
            print("PASS staged process gone, original drivers verified RUN_COMPLETE")
        else:
            capture(data, out, lock.fileno())
