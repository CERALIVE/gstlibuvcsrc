# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
# How to run: bash tests/qa/uvc-quality.sh selftest
"""Replay captures and independently score immutable receipts."""
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

from quality_manifest import (Document, Invalid, digest, local, number, oracle_digest,
                              parse, read_json, require, sha, snapshot, validate)


def loaded(data: Document, observed: Document) -> None:
    require(isinstance(observed, dict) and observed.keys() == data["artifacts"].keys(), "loaded artifacts")
    for role, item in data["artifacts"].items():
        require(observed[role] == item["sha256"], "loaded " + role)


def package_files(data: Document) -> None:
    """Require the exact plugin and libuvc bytes in the staged Debian package."""
    import tarfile
    import tempfile

    archive_path = local(data["package"]["path"]).resolve()
    subprocess.run(["bash", "tests/package-contract.sh", archive_path],
                   timeout=15, check=True, capture_output=True)
    with tempfile.TemporaryFile(dir=local(data["output"]).parent) as archive:
        subprocess.run(["dpkg-deb", "--fsys-tarfile", archive_path],
                       stdout=archive, timeout=15, check=True)
        archive.seek(0)
        with tarfile.open(fileobj=archive, mode="r:") as tar:
            for role in ("plugin", "library"):
                item = data["artifacts"][role]
                matches = [m for m in tar if m.isfile() and Path(m.name).name == Path(item["path"]).name]
                require(len(matches) == 1 and matches[0].size <= 67108864, "package payload")
                with tar.extractfile(matches[0]) as payload:
                    require(hashlib.sha256(payload.read()).hexdigest() == item["sha256"], "package hash")


def replay(data: Document, out: Path) -> tuple[list[Document], Document]:
    artifacts = data["artifacts"]
    codec, width, height, num, den = data["tuples"][0]
    cmd = [artifacts["helper"]["path"], artifacts["plugin"]["path"],
           codec, str(width), str(height), str(10**9 * den // num)]
    schedule = "".join(f"{r['sequence']} {r['arrival']} {r['delay']} "
                       f"{int(r['packet_error'])} {r['input']['path']}\n" for r in data["deliveries"])
    result = subprocess.run(cmd, input=schedule, text=True, timeout=30, capture_output=True,
                            check=False, env={"HOME": str(out.resolve()), "GST_PLUGIN_SYSTEM_PATH": "",
                            "GST_REGISTRY": str(out.resolve() / "registry.bin"),
                            "LD_LIBRARY_PATH": str(Path(artifacts["library"]["path"]).resolve().parent),
                            "ASAN_OPTIONS": os.environ.get("ASAN_OPTIONS", "detect_leaks=0:halt_on_error=1")})
    if result.stderr:
        (out / "diagnostics").write_text(result.stderr)
    require(result.returncode == 0 and not result.stderr, "callback driver")
    lines = result.stdout.splitlines()
    require(len(lines) >= 3 and lines[-1] == "RUN_COMPLETE", "terminal marker")
    observed = {"helper": sha(Path(cmd[0]))}
    for name, path in zip(("library", "plugin"), lines[:2], strict=True):
        require(Path(path).resolve() == local(artifacts[name]["path"]).resolve(), "loaded " + name)
        observed[name] = sha(Path(path))
    loaded(data, observed)
    records = [parse(line) for line in lines[2:-1]]
    require(len(records) == len(data["deliveries"]), "incomplete interval")
    for row, event in zip(records, data["deliveries"], strict=True):
        require(row.keys() == {"sequence", "arrival", "callback", "packet_error", "sha256", "aus"},
                "callback fields")
        check_aus(row["aus"])
        row.update(id=event["id"], suppression=event["suppression"],
                   expected=[p["id"] for p in event["pictures"]])
    return records, observed


def check_aus(aus: list[Document]) -> None:
    require(isinstance(aus, list), "AU collection")
    numeric = {"size", "pts", "dts", "duration", "offset", "end", "output"}
    for au in aus:
        require(isinstance(au, dict) and au.keys() == numeric | {"sha256"}, "AU fields")
        require(all(number(au[k]) for k in numeric) and au["size"] > 0 and
                au["duration"] > 0 and digest(au["sha256"]), "AU values")


def score(data: Document, records: list[Document]) -> int:
    require(isinstance(records, list) and len(records) == len(data["deliveries"]) > 0, "incomplete interval")
    offset, last = 0, -1
    _, _, _, num, den = data["tuples"][0]
    duration = 10**9 * den // num
    for event, row in zip(data["deliveries"], records, strict=True):
        require(isinstance(row, dict) and row.keys() == {"id", "sequence", "arrival", "callback",
                "packet_error", "sha256", "aus", "suppression", "expected"}, "record fields")
        check_aus(row["aus"])
        require(number(row["sequence"]) and row["sequence"] == event["sequence"], "sequence gap")
        require(row["sha256"] == event["input"]["sha256"], "input fallback")
        require(row["packet_error"] is event["packet_error"] and
                row["suppression"] == event["suppression"] and number(row["id"]) and
                row["id"] == event["id"] and row["expected"] == [p["id"] for p in event["pictures"]],
                "delivery identity")
        require(number(row["arrival"]) and row["arrival"] == event["arrival"] and
                number(row["callback"]), "arrival")
        delay = row["callback"] - row["arrival"]
        require(delay == event["delay"] and 0 <= delay*num <= 2*10**9*den, f"callback delay {delay} ns")
        require(len(row["aus"]) == len(event["pictures"]), "lost picture" if
                len(row["aus"]) < len(event["pictures"]) else "extra picture")
        for pic, au in zip(event["pictures"], row["aus"], strict=True):
            require(au["sha256"] == pic["sha256"] and au["size"] == pic["size"], "picture identity")
            last = max(last + 1, row["callback"])
            require(au["pts"] == au["dts"] == last and au["duration"] == duration and
                    au["output"] == row["callback"], "timing")
            require((au["offset"], au["end"]) == (offset, offset + 1), "offset")
            offset += 1
    return offset


def terminal(receipt: Document) -> None:
    require(receipt.get("terminal") == "RUN_COMPLETE", "terminal marker")


def run(command: str, manifest: Path, cell: str) -> None:
    raw = snapshot(manifest)
    digest = hashlib.sha256(raw).hexdigest()
    data = parse(raw)
    validate(data)
    out = local(data["output"])
    if command in ("board", "restore") or data["class"] == "physical":
        require(data["class"] == "physical" and bool(data["allowlist"]), "equipment not approved")
        from quality_board import bench
        bench(command, data, cell, manifest)
        return
    if data["class"] == "package":
        package_files(data)
    log = out / "ledger.json"
    if command == "replay":
        require(not out.exists(), "output exists")
        out.mkdir(mode=0o700)
        records, observed = replay(data, out)
        receipt = {"schema": 1, "manifest": digest, "loaded": observed,
                   "records": records, "terminal": "RUN_COMPLETE"}
        with log.open("x") as stream:
            json.dump(receipt, stream, indent=2)
        print("CAPTURED", len(records), "deliveries RUN_COMPLETE")
        return
    receipt = read_json(log)
    terminal(receipt)
    require(receipt.keys() == {"schema", "manifest", "records", "terminal", "loaded"}, "receipt fields")
    require(type(receipt["schema"]) is int and receipt["schema"] == 1 and
            receipt["manifest"] == digest, "receipt identity")
    loaded(data, receipt["loaded"])
    count = score(data, receipt["records"])
    print("PASS", data["class"], data["case"], "variant="+data["variant"],
          "reference="+data["reference"], "oracle="+oracle_digest(data),
          "sealed" if "oracle" in data else "single-manifest", f"pictures={count} RUN_COMPLETE")


def main(args: list[str]) -> None:
    match args:
        case ["selftest"]:
            from quality_selftest import selftest
            selftest()
        case ["replay" | "compare" as command, "--manifest", path]:
            run(command, local(path), "")
        case ["board" | "restore" as command, "--manifest", path, "--cell", cell]:
            run(command, local(path), cell)
        case _:
            raise Invalid("arguments")


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except Invalid as exc:
        sys.exit(f"FAIL: {exc}")
    except subprocess.TimeoutExpired:
        sys.exit("FAIL: timeout")
    except (OSError, ValueError, TypeError, AttributeError, KeyError, IndexError, subprocess.CalledProcessError):
        sys.exit("FAIL: malformed or unavailable evidence")
