"""Hardware-free adversarial cases for the public CLI and physical scorer."""
import copy
import json
import os
import subprocess
import tempfile
from pathlib import Path

from quality_board import compare, fingerprint
from quality_custody import grant, verify_capture
from quality_manifest import Document, Invalid, sha
from quality_selftest import artifact, library_path
from quality_index_test import index_cases
from quality_samples import envelope, stream, transcript


def fixtures(build: Path, root: Path) -> Document:
    probe = build / "tests/quality_probe"
    plugin = build / "gstreamer-1.0/libgstlibuvch264src.so"
    helper = build / "tests/test_uvc_quality"
    lib = library_path(helper, plugin)
    bench = dict.fromkeys(("board", "kernel", "suite", "scene", "audio", "engine",
                           "limits", "governor", "affinity", "cooling", "run"), "fixture")
    bench["cell"] = "rock-dual"
    devices = [{"port": f"1-{i+2}", "locator": f"bus:1:{i+2}", "serial_hash": ch * 64,
                "driver": "uvcvideo", "speed": "480", "endpoint": "81",
                "model": "fixture", "firmware": "0100", "scene_id": ch, "sync_id": ch+"1",
                "vendor": "1234", "product": "abcd"}
               for i, ch in enumerate("ab")]
    return {"schema": 1, "case": "synthetic", "class": "physical", "reference": "raw",
            "order": ["raw"], "variant": "raw", "output": str(root), "bench": bench,
            "devices": devices, "tuples": [["h264", 320, 240, 1, 1]],
            "artifacts": {"plugin": artifact(plugin), "helper": artifact(probe),
                          "library": lib},
            "allowlist": [{"board": "fixture", "cell": "rock-dual", "devices": devices,
                           "run": "fixture", "actions": ["board", "restore"]}]}


def binding_cases(data: Document, root: Path, log: Document, streams: list) -> None:
    # Check the independent receipt format without provisioning a trust anchor.
    (root / "custody").write_text(grant(data))
    (root / "teardown").write_text(fingerprint(data) + "\n")
    restored = dict(manifest=fingerprint(data), cell="rock-dual", drivers=["uvcvideo"]*2,
                    exclusive=True, restored=True, terminal="RUN_COMPLETE")
    (root / "restoration.json").write_text(json.dumps(restored))
    paths = [str(Path(data["artifacts"][key]["path"]).resolve()) for key in ("plugin", "library")]
    raw = transcript(streams)
    (root / "probe.log").write_text("\n".join([*paths, *map(json.dumps, raw), "RUN_COMPLETE"]))
    anchor = {"schema": 1, "manifest": fingerprint(data), "cell": data["bench"]["cell"],
              "allowlist": data["allowlist"], "loaded": log["loaded"], "terminal": "RUN_COMPLETE",
              "files": {name: sha(root / name) for name in
                        ("custody", "probe.log", "ledger.json", "witness.json", "teardown", "restoration.json")}}
    snapshot = verify_capture(data, root, anchor)
    from quality_sweep import swap_test
    swap_test(data, root, snapshot)
    for field in ("exclusive", "restored"):
        changed = root / "restoration.json"
        original = changed.read_bytes()
        changed.write_text(json.dumps({**restored, field: False}))
        negative = copy.deepcopy(anchor)
        negative["files"][changed.name] = sha(changed)
        try:
            verify_capture(data, root, negative)
        except Invalid as exc:
            if str(exc) != "restoration":
                raise
            print("REJECT restoration", field)
        else:
            raise AssertionError(field)
        finally:
            changed.write_bytes(original)
    from quality_pairs import paired
    try:
        paired(data, snapshot)
    except Invalid as exc:
        if str(exc) != "requires hardware-provisioned evidence":
            raise
        print("REJECT single run without matched hardware evidence")
    else:
        raise AssertionError("unpaired physical credit")
    for key, value in (("cell", "orange-dual"), ("allowlist", []), ("loaded", {}),
                       ("files", dict(anchor["files"], teardown="0"*64))):
        try:
            verify_capture(data, root, {**anchor, key: value})
        except Invalid as exc:
            if str(exc) != "capture provenance":
                raise
            print("REJECT synthetic custody mismatch", key)
        else:
            raise AssertionError(key)


def interval_cases(data, streams):
    """Use real probe offsets and scale the whole clock, including both guards."""
    from quality_window import SPAN
    for label, length, skew, reason in (
        ("134", 134000000000, 0, "common window"),
        ("134.5", 134500000000, 0, "common window"),
        ("staggered", 137000000000, 20001000000, "common window"),
        ("short tick", SPAN-1, 0, "common window"),
        ("exact", SPAN, 0, ""),
        ("150", 150000000000, 0, ""),
    ):
        shifted = copy.deepcopy(streams)
        for leg, events in enumerate(shifted):
            for i, event in enumerate(events):
                time = 10**10 + skew*leg + length*i//(len(events)-1)
                event["arrival"] = time
                event["aus"][0].update(output=time, pts=time, dts=time)
        try:
            compare(data, envelope(data, shifted))
        except Invalid as exc:
            if str(exc) != reason:
                raise
        else:
            if reason:
                raise AssertionError(label)
        print("INTERSECTION", label, reason or "accept")


def leg(items, index):
    return [item for item in items if item["leg"] == index]


def copy_fixture(case, rows, marks, deliveries):
    left, right = leg(rows, 0), leg(rows, 1)
    first, second = leg(marks, 0), leg(marks, 1)
    if case == "clone":
        for items in (rows, marks, deliveries):
            originals = leg(items, 0)
            items[:] = originals + [dict(row, leg=1) for row in originals]
    elif case == "cloned audio":
        for original, copied in zip(first, second, strict=True):
            copied["audio_marker"] = original["audio_marker"]
    elif case == "shifted IDs":
        for i, mark in enumerate(second):
            mark.update(input_id=i+3, decoded_id=i+3, program_id=i+3)
    else:
        offset = int(case == "shifted hashes")
        length = len(left) - int(case != "copied content")
        for i in range(length):
            right[i]["sha256"] = second[i]["au_sha256"] = left[i+offset]["sha256"]


def clock_fixture(case, rows, marks):
    if case == "clock shift":
        for row in leg(rows, 1):
            row["pts"] += 180*10**9
            row["dts"] = row["pts"]
    elif case == "marker drift":
        for mark in leg(marks, 0)[1:-1]:
            mark["audio_marker"] += 800000000
    elif case == "warmup drift":
        for row, mark in zip(leg(rows, 0)[1:-1], leg(marks, 0)[1:-1], strict=True):
            row["output"] += 400000000
            mark["receiver"] += 400000000
    else:
        for mark in marks:
            mark["receiver" if case == "receiver outside" else "audio_marker"] += 180000000000


def fixture_cases(data: Document, root: Path):
    streams = [stream(data, root, leg) for leg in range(2)]
    good, observations = envelope(data, streams)
    interval_cases(data, streams)
    raw, marks, events = good["records"], observations["records"], observations["deliveries"]
    stamp = dict(schema=1, manifest=fingerprint(data), terminal="RUN_COMPLETE")
    cases = [
        ("valid", ""), ("unauthenticated", "capture provenance"),
        ("empty", "AU hash"), ("null", "AU hash"), ("arrival", "arrival order"),
        ("receiver", "receiver order"), ("audio", "audio order"),
        ("clone", "leg identity"), ("copied content", ""),
        ("two pictures", ""), ("parameters", ""), ("gap", "delivery gap"),
        ("overflow", "sequence"), ("decoded", "decoded identity"),
        ("receiver outside", "receiver stall"), ("audio outside", ""),
        ("shifted IDs", "copied observations"), ("shifted hashes", ""),
        ("partial hashes", ""), ("jitter", ""),
        ("warmup drift", ""), ("duplicate AU", "duplicate AU"),
        ("clock shift", ""), ("stuck PTS", ""),
        ("video outside", "video window"), ("shifted arrival", ""),
        ("marker drift", ""), ("duration mismatch", ""),
        ("leg swap", "leg identity"), ("hash drift", "probe identity"),
        ("camera corruption", "damaged delivery"), ("loaded hash", "loaded pair"),
        ("duplicate delivery", "delivery gap"), ("reordered delivery", "arrival order"),
        ("cloned audio", ""), ("deleted sample", "incomplete interval"),
        ("cut measurement", "latency"), ("timestamp drift", ""),
        ("undeclared failure", "schema witness fields"),
    ]
    for case, expected in cases:
        bounds = good["coverage"]
        rows, witnesses, deliveries = copy.deepcopy((raw, marks, events))
        if case in ("two pictures", "parameters", "jitter"):
            first = stream(data, root, 0, double=case == "two pictures", parameters=case == "parameters",
                           jitter=120000 if case == "jitter" else 0)
            variant, observations = envelope(data, [first, streams[1]])
            rows, witnesses, deliveries = variant["records"], observations["records"], observations["deliveries"]
            bounds = variant["coverage"]
        match case:
            case "clock shift" | "marker drift" | "warmup drift" | "receiver outside" | "audio outside":
                clock_fixture(case, rows, witnesses)
            case "clone" | "cloned audio" | "shifted IDs" | "shifted hashes" | "partial hashes" | "copied content":
                copy_fixture(case, rows, witnesses, deliveries)
            case "stuck PTS":
                rows[3].update(pts=rows[2]["pts"], dts=rows[2]["pts"])
            case "timestamp drift":
                rows[3].update(pts=rows[3]["pts"]+100000000, dts=rows[3]["dts"]+100000000)
            case "leg swap":
                witnesses[-1]["serial_hash"] = witnesses[1]["serial_hash"]
            case "hash drift":
                witnesses[5]["au_sha256"] = "1"*64
            case "camera corruption":
                deliveries[5]["packet_error"] = True
            case "duplicate delivery":
                deliveries[5]["sequence"] = deliveries[4]["sequence"]
            case "reordered delivery":
                # Keep offset and sequence intact so the order check, not
                # the earlier offset check, catches this reversed pair.
                a, b = deliveries[4]["arrival"], deliveries[5]["arrival"]
                deliveries[4]["arrival"] = witnesses[4]["arrival"] = b
                deliveries[5]["arrival"] = witnesses[5]["arrival"] = a
            case "cut measurement":
                rows[15]["output"] -= 1
            case "shifted arrival":
                deliveries[0]["arrival"] -= 2000000001
                witnesses[0]["arrival"] -= 2000000001
            case "duplicate AU":
                rows[1]["sha256"] = witnesses[1]["au_sha256"] = rows[0]["sha256"]
            case "empty" | "null":
                rows[4]["sha256"] = witnesses[4]["au_sha256"] = "" if case == "empty" else None
            case "arrival":
                deliveries[4]["arrival"] = witnesses[4]["arrival"] = witnesses[3]["arrival"]-1
            case "receiver":
                witnesses[3]["receiver"] += 2000000000
            case "audio":
                for mark in witnesses:
                    mark["audio_marker"] = 0
            case "gap":
                deliveries.pop(1)
            case "overflow":
                for item in deliveries + witnesses:
                    item["sequence"] += 2**32
            case "decoded":
                witnesses[1]["program_id"] = 0
        log = dict(stamp, records=rows, coverage=bounds, process_cpu_s_including_startup=1, peak_rss_kib=100,
                   loaded={k: v["sha256"] for k, v in data["artifacts"].items()})
        witness = dict(stamp, records=witnesses, deliveries=deliveries)
        if case == "video outside":
            rows[-1]["output"] = bounds[-1]["last"]+1
        if case == "deleted sample":
            rows.pop()
        if case == "duration mismatch":
            rows[3]["duration"] = 10**9*1001//30000
        if case == "loaded hash":
            log["loaded"]["plugin"] = "a"*64
        if case == "undeclared failure":
            witness["failure_windows"] = [[10, 120]]
        yield case, expected, log, witness


def diagnostics(case, report, length):
    first = report["legs"][0]
    if case in ("copied content", "partial hashes", "shifted hashes", "cloned audio"):
        copies = report["similarity"]
        if case == "cloned audio":
            actual, wanted = copies["equal_sync"], True
        else:
            n = length-int(case != "copied content")
            wanted = n, n, n if case == "shifted hashes" else 0
            actual = copies["shared"], copies["longest"], copies["displaced"]
    elif case in ("valid", "clock shift"):
        actual, wanted = ((report["start_skew_ns"], 0) if case == "valid" else
                          (report["first_pts_skew_ns"], 180000000000))
    else:
        key, stat, wanted = {
            "two pictures": ("burst_step_ns", None, dict(min=1, max=1, p99=1)),
            "parameters": ("input_gap_ns", "max", 10**9),
            "jitter": ("output_gap_ns", "max", 1000120000),
            "receiver outside": ("receiver_tail_ns", None, 181500000000),
            "audio outside": ("audio_offset_ns", "min", 180000000000),
            "warmup drift": ("pts_drift_ns", "min", -400000000),
            "stuck PTS": ("pts_step_ns", "min", 0),
            "shifted arrival": ("context_stalls", None, [dict(stage="input", index=-14, gap_ns=3000000001)]),
            "marker drift": ("audio_offset_ns", "max", 800000000),
            "duration mismatch": ("duration_ns", "min", 33366666),
            "timestamp drift": ("pts_drift_ns", "max", 100000000),
        }[case]
        actual = first[key] if stat is None else first[key][stat]
    if actual != wanted:
        raise AssertionError((case, actual, wanted))
    print("OBSERVED", case, actual)


def board_cases(data: Document, root: Path) -> list[str]:
    errors = []
    manifest = root / "manifest.json"
    manifest.write_text(json.dumps(data))
    negatives = 0
    for case, expected, log, witness in fixture_cases(data, root):
        negatives += bool(expected)
        if case == "valid":
            from quality_sweep import sweep
            errors.extend(sweep(data, log, witness))
        actual = ""
        if case == "unauthenticated":
            padded = [stream(data, root, leg, reserve=1) for leg in range(2)]
            log, witness = envelope(data, padded)
            (root / "ledger.json").write_text(json.dumps(log))
            (root / "witness.json").write_text(json.dumps(witness))
            try:
                binding_cases(data, root, log, padded)
            except AssertionError as exc:
                errors.append(str(exc))
            result = subprocess.run(["bash", "tests/qa/uvc-quality.sh", "compare", "--manifest", manifest],
                                    capture_output=True, text=True, timeout=10, check=False)
            if result.returncode == 1 and not result.stdout:
                actual = result.stderr.strip().removeprefix("FAIL: ")
        else:
            report = {}
            if case == "receiver outside":
                compare(data, (log, witness), report, paired_stalls={})
                diagnostics(case, report, len(leg(log["records"], 0)))
            try:
                compare(data, (log, witness), report)
            except Invalid as exc:
                actual = str(exc)
            else:
                if not expected:
                    diagnostics(case, report, len(leg(log["records"], 0)))
        print("physical fixture", case, "expected", expected or "accept", "got", actual or "accept")
        if actual != expected:
            errors.append(case)
    print("SWEEP physical total", negatives)
    return errors


def native_cases(build: Path, root: Path) -> list[str]:
    errors = []
    from quality_sweep import native_identity
    errors.extend(native_identity(build / "tests/quality_probe", root))
    # A nonexistent module also makes this safe against the ungated parent.
    env = {"CERALIVE_BOARD_TEST": "1", "GST_PLUGIN_SYSTEM_PATH": "",
           "GST_REGISTRY": str(root.resolve() / "registry"), "HOME": str(root.resolve()),
           "ASAN_OPTIONS": os.environ.get("ASAN_OPTIONS", "detect_leaks=0:halt_on_error=1")}
    result = subprocess.run([build / "tests/quality_probe", root / "absent.so", "video/x-h264",
                             "1", "bus:1:2"], capture_output=True, text=True, env=env, timeout=5,
                            check=False)
    print("native without custody", result.returncode, result.stderr.strip())
    if result.returncode != 2 or result.stderr.strip() != "FAIL: native custody":
        errors.append("native custody")
    (root / "empty").touch()
    (root / "single").write_bytes(b"\0\0\0\1\x65\x88")
    for file, count in [("absent", 0), ("empty", 0), ("single", 1), ("default", 1)]:
        result = subprocess.run([build / "tests/test_uvc_quality", "feeder", root / file],
                                capture_output=True, text=True, env=env, timeout=5, check=False)
        print("feeder", file, result.returncode, result.stdout.strip())
        if (result.returncode or result.stdout.strip() != f"JOINED callbacks={count}" or
                result.stderr.strip() != ("" if count else "MOCK_UVC_ES_FILE: missing, empty or unreadable input")):
            errors.append("feeder " + file)
    return errors


def regressions(build: Path) -> None:
    with tempfile.TemporaryDirectory(dir=build) as temp:
        root = Path(temp).resolve().relative_to(Path.cwd())
        data = fixtures(build, root)
        from quality_boundary_test import protocol
        protocol(data, root)
        errors = board_cases(data, root)
        errors.extend(index_cases(build, root, data))
        errors.extend(native_cases(build, root))
        if errors:
            raise AssertionError(errors)


if __name__ == "__main__":
    regressions(Path(os.environ["QUALITY_BUILD"]))
