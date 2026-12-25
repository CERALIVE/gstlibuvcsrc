"""Exercise the public commands, including mutations of sealed callback output."""
import copy
import hashlib
import json
import os
import subprocess
import tempfile
from pathlib import Path
from quality_manifest import Invalid, require


def inside(path, label):
    resolved = path.resolve()
    require(resolved.is_relative_to(Path.cwd()),
            f"{label} outside checkout: {resolved}; stage under {Path.cwd()}")
    return resolved.relative_to(Path.cwd())


def artifact(path: Path, label="artifact") -> dict[str, str]:
    name = inside(path, label)
    require(name.is_file(), f"missing {label}: {name.resolve()}")
    return {"path": str(name), "sha256": hashlib.sha256(name.read_bytes()).hexdigest()}


def library_path(helper, plugin):
    result = subprocess.run([helper, plugin, "identify"], capture_output=True, text=True, timeout=5)
    require(not result.returncode and not result.stderr and result.stdout.strip(),
            f"cannot identify private libuvc for {plugin.resolve()}: {result.stderr.strip()}")
    return artifact(Path(result.stdout.strip()), "private libuvc")


def exercise(root: Path, build: Path) -> None:
    manifest = root / "manifest.json"
    plugin = build / "gstreamer-1.0/libgstlibuvch264src.so"
    helper = build / "tests/test_uvc_quality"
    artifacts = {"helper": artifact(helper), "plugin": artifact(plugin),
                 "library": library_path(helper, plugin)}
    if artifacts["library"]["sha256"] != (build / "tests/quality-lib.sha256").read_text().strip():
        raise AssertionError("loaded library differs from configured dependency")
    probe = build / "tests/quality_probe"
    result = subprocess.run([probe, "fixture"], text=True, capture_output=True, timeout=5,
                            env={"GST_PLUGIN_SYSTEM_PATH": "", "HOME": str(root.resolve()),
                                 "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                 "GST_REGISTRY": str(root.resolve() / "fixture.bin")}, check=True)
    lines = result.stdout.splitlines()
    if (result.stderr or lines[-1] != "RUN_COMPLETE" or
            sorted((json.loads(s)["leg"], json.loads(s)["size"]) for s in lines[:-1])
            != [(0, 16), (0, 16), (1, 16), (1, 16)]):
        raise AssertionError(result)
    print("PASS dual synthetic pad witnesses 2+2")
    params = bytes.fromhex("000000016764ab0000000168eeab")
    slices = bytes.fromhex("000000016588ab0000016542ab")
    a = bytes.fromhex("0000016188ac")
    b = bytes.fromhex("00000106800000016188ad")
    events = []
    for i, (data, reason, pictures) in enumerate([
        (a, "pre-idr", []), (params, "parameters", []),
        (slices, "", [params + slices]), (b, "packet-error", []),
        (a + slices + b, "", [slices, b]), (params + slices + b"\0\0\1", "", [params + slices + b"\0\0\1"]),
    ]):
        file = root / f"input{i}"
        file.write_bytes(data)
        events.append({"id": i, "sequence": 21 + i, "arrival": 1000000000 + i * 33333333,
                       "delay": 0, "packet_error": reason == "packet-error",
                       "suppression": reason, "input": artifact(file),
                       "pictures": [{"id": f"{i}.{j}", "size": len(pic),
                                     "sha256": hashlib.sha256(pic).hexdigest()}
                                    for j, pic in enumerate(pictures)]})
    data = {"schema": 1, "case": "mixed", "class": "host", "reference": "raw",
            "variant": "raw", "order": ["raw"], "tuples": [["h264", 320, 240, 30, 1]],
            "output": str(root / "result"), "devices": [], "allowlist": [],
            "artifacts": artifacts, "deliveries": events}
    log = root / "result/ledger.json"

    def run(command: str, reason: str = "") -> None:
        args = ["bash", "tests/qa/uvc-quality.sh", command, "--manifest", str(manifest)]
        if command in ("board", "restore"):
            args.extend(["--cell", "rock-single"])
        result = subprocess.run(args, capture_output=True, text=True, timeout=10, check=False)
        if (result.returncode != (1 if reason else 0) or
                (reason and result.stderr.strip() != "FAIL: " + reason) or
                (not reason and not result.stdout.endswith("RUN_COMPLETE\n"))):
            raise AssertionError((command, reason, result.returncode, result.stdout, result.stderr))
        message = result.stdout.strip()
        if "PASS physical" in message:
            raise AssertionError("synthetic evidence received physical credit")
        print("REJECT" if reason else "PASS", command, reason or message)

    manifest.write_text(json.dumps(dict(data, output="/tmp/x")))
    run("replay", "path outside checkout: /tmp/x")
    manifest.write_text(json.dumps(data))
    run("replay")
    run("compare")
    good = json.loads(log.read_text())
    from quality_sweep import host_cases
    host_cases(good, log, run)
    package = {**data, "class": "package", "package": {"path": "-stage/file.deb", "sha256": "0"*64}}
    manifest.write_text(json.dumps(package))
    run("replay", "path")
    manifest.write_text(json.dumps(data))
    rows = good["records"]
    if ([len(r["aus"]) for r in rows] != [0, 0, 1, 0, 2, 1] or
            [r["suppression"] for r in rows] != ["pre-idr", "parameters", "", "packet-error", "", ""]):
        raise AssertionError(rows)
    print("PASS multi-slice=1 held-after-loss=1 two-pictures=2 bad=0 parameters=0 pre-idr=0 malformed-tail=1")
    run("replay", "output exists")
    stale = copy.deepcopy(data)
    stale["artifacts"]["helper"]["sha256"] = "0" * 64
    manifest.write_text(json.dumps(stale))
    run("replay", "helper hash")
    manifest.write_text(json.dumps(data))
    for command in ("board", "restore"):
        run(command, "equipment not approved")
    for reason in ("lost picture", "picture identity", "loaded library", "terminal marker",
                   "incomplete interval", "timing", "sequence gap", "input fallback"):
        bad = copy.deepcopy(good)
        records = bad["records"]
        match reason:
            case "lost picture":
                records[4]["aus"].pop()
                records[5]["aus"][0].update(offset=2, end=3)
            case "picture identity":
                records[4]["aus"][1]["sha256"] = records[4]["aus"][0]["sha256"]
            case "loaded library":
                bad["loaded"]["library"] = "0" * 64
            case "terminal marker":
                del bad["terminal"]
            case "incomplete interval":
                records.pop()
            case "timing":
                records[2]["aus"][0]["pts"] += 1
            case "sequence gap":
                records[2]["sequence"] += 1
            case "input fallback":
                records[2]["sha256"] = hashlib.sha256(bytes(79)).hexdigest()
        log.write_text(json.dumps(bad))
        run("compare", reason)
    log.write_bytes(b'{"schema":')
    run("compare", "invalid JSON")
    for key, value, reason in [("schema", 2, "schema"), ("deliveries", [], "zero cases"),
                               ("case", "", "identity"), ("class", "package", "package evidence"),
                               ("tuples", [], "tuple")]:
        manifest.write_text(json.dumps({**data, key: value}))
        run("replay", reason)
    manifest.write_text("{}")
    run("replay", "manifest fields")
    manifest.write_text("{")
    run("replay", "invalid JSON")
    data["output"] = str(root / "late")
    events[-1]["delay"] = 90000000
    manifest.write_text(json.dumps(data))
    run("replay")
    run("compare", "callback delay 90000000 ns")
    data["output"] = str(root / "missing")
    file = root / "input2"
    manifest.write_text(json.dumps(data))
    file.write_bytes(b"wrong")
    run("replay", "input hash")
    file.write_bytes(b"")
    run("replay", "empty input")
    file.unlink()
    run("replay", "missing input")
    # Exercise the offline scorer with invented counters, never a board command
    # admitted for hardware. The fixture and its receipts die with this directory.
    from quality_board import compare
    from quality_samples import envelope, stream
    bench = dict.fromkeys(("board", "kernel", "suite", "scene", "audio", "engine",
                           "limits", "governor", "affinity", "cooling", "run"), "fixture")
    bench["cell"] = "rock-single"
    devices = [{"port": "1-2", "locator": "bus:1:2", "serial_hash": "a"*64,
                "driver": "uvcvideo", "speed": "480", "endpoint": "81",
                "model": "fixture", "firmware": "0100", "scene_id": "a", "sync_id": "a1",
                "vendor": "1234", "product": "abcd"}]
    del data["deliveries"]
    data.update({"class": "physical", "bench": bench, "devices": devices,
                 "tuples": [["h264", 320, 240, 1, 1]], "output": str(root / "offline"),
                 "allowlist": [{"board": "fixture", "cell": "rock-single", "devices": devices,
                                "run": "fixture", "actions": ["board", "restore"]}]})
    artifacts["helper"] = artifact(probe)
    manifest.write_text(json.dumps(data))
    run("board", "custody")
    run("restore", "custody")
    out = root / "offline"
    out.mkdir()
    ledger, observation = envelope(data, [stream(data, out, 0)])
    (out / "ledger.json").write_text(json.dumps(ledger))
    witness = out / "witness.json"
    witness.write_text(json.dumps(observation))
    run("compare", "capture provenance")
    compare(data, (json.loads((out / "ledger.json").read_bytes()), json.loads(witness.read_bytes())))
    print("PASS synthetic offline witness only")
    observation["records"][-1]["program_id"] -= 1
    witness.write_text(json.dumps(observation))
    try:
        compare(data, (json.loads((out / "ledger.json").read_bytes()), json.loads(witness.read_bytes())))
    except Invalid as exc:
        if str(exc) != "decoded identity":
            raise
        print("REJECT synthetic decoded identity")
    else:
        raise AssertionError("accepted duplicate decoded picture")


def selftest() -> None:
    os.environ.pop("CERALIVE_BOARD_TEST", None)
    os.environ.pop("QUALITY_CUSTODY", None)
    build = inside(Path(os.environ.get("QUALITY_BUILD", "build/qa")), "QUALITY_BUILD")
    for name in ("tests/test_uvc_quality", "tests/quality_probe", "tests/quality-lib.sha256",
                 "gstreamer-1.0/libgstlibuvch264src.so"):
        item = inside(build / name, "QUALITY_BUILD")
        require(item.is_file(), f"QUALITY_BUILD missing {item.resolve()}")
    try:
        artifact(Path("/outside/libuvc.so"), "private libuvc")
    except Invalid as exc:
        if "private libuvc outside checkout: /outside/libuvc.so" not in str(exc):
            raise
        print("REJECT external private libuvc with resolved location")
    else:
        raise AssertionError("external library")
    from quality_regressions import regressions
    regressions(build)
    with tempfile.TemporaryDirectory(dir=build, prefix="quality-") as tmp:
        exercise(Path(tmp).relative_to(Path.cwd()) if Path(tmp).is_absolute() else Path(tmp), build)
    print("PASS selftest RUN_COMPLETE")
