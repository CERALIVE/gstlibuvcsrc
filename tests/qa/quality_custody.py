"""Only a separately provisioned bench receipt can attest to physical capture."""
import hashlib
import json
import stat
from pathlib import Path

from quality_manifest import Document, number, parse, read_json, require, snapshot
from quality_window import acquisition, select


def fingerprint(data: Document) -> str:
    return hashlib.sha256(json.dumps(data, sort_keys=True).encode()).hexdigest()


def trusted(path: Path) -> None:
    require(path.is_file() and path.resolve() == path, "capture provenance")
    for item in (path, *path.parents):
        info = item.stat()
        require(info.st_uid == 0 and not info.st_mode & (stat.S_IWGRP | stat.S_IWOTH),
                "capture provenance")


def launch_args(data: Document) -> list[str]:
    paths = {k: str(Path(v["path"]).resolve()) for k, v in data["artifacts"].items()}
    codec, width, height, num, den = data["tuples"][0]
    caps = f"video/x-{codec},width={width},height={height},framerate={num}/{den}"
    count = acquisition(num, den)
    require(2 <= count <= 20000 and Path(paths["helper"]).name == "quality_probe", "capture bounds")
    return [paths["helper"], paths["plugin"], caps, str(count), *[d["locator"] for d in data["devices"]]]


def device_grant(dev: Document) -> str:
    return ",".join(dev[k] for k in ("locator", "port", "vendor", "product", "serial_hash",
                                    "firmware", "speed", "driver"))


def grant(data: Document) -> str:
    artifacts = data["artifacts"]
    parts = [fingerprint(data), data["bench"]["cell"], *launch_args(data),
             str(Path(artifacts["library"]["path"]).resolve()),
             *(artifacts[k]["sha256"] for k in ("helper", "plugin", "library")),
             *(device_grant(dev) for dev in data["devices"])]
    return "\n".join(parts) + "\n"


def attest(data: Document, out: Path) -> tuple[Document, Document]:
    run = fingerprint(data)
    anchor = Path("/etc/uvc-quality/receipts") / f"{run}.json"
    trusted(anchor)
    return verify_capture(data, out, read_json(anchor))


def verify_capture(data: Document, out: Path, anchor: Document) -> tuple[Document, Document]:
    """The independent custodian pins the files after observing probe exit."""
    files = ("custody", "probe.log", "ledger.json", "witness.json", "teardown", "restoration.json")
    raw = {name: snapshot(out / name, "capture provenance") for name in files}
    run = fingerprint(data)
    require(number(anchor.get("schema")) and
            anchor == {"schema": 1, "manifest": run, "cell": data["bench"]["cell"],
                       "allowlist": data["allowlist"],
                       "loaded": {k: v["sha256"] for k, v in data["artifacts"].items()},
                       "files": {name: hashlib.sha256(content).hexdigest() for name, content in raw.items()},
                       "terminal": "RUN_COMPLETE"}, "capture provenance")
    require(raw["custody"] == grant(data).encode() and
            raw["teardown"] == (run + "\n").encode(), "custody record")
    restored = parse(raw["restoration.json"])
    require(restored == restoration(data) and restored["exclusive"] is True and
            restored["restored"] is True, "restoration")
    log, witness = parse(raw["ledger.json"]), parse(raw["witness.json"])
    require(log.get("loaded") == anchor["loaded"], "loaded pair")
    lines = raw["probe.log"].decode().splitlines()
    require(len(lines) >= 4 and lines[-1] == "RUN_COMPLETE", "probe terminal")
    for key, name in zip(("plugin", "library"), lines[:2], strict=True):
        require(Path(name).resolve() == Path(data["artifacts"][key]["path"]).resolve(), "loaded " + key)
    transcript = [parse(s) for s in lines[2:-1]]
    count = acquisition(*data["tuples"][0][-2:])
    for leg in range(len(data["devices"])):
        require(sum(r.get("leg") == leg for r in transcript) == count, "probe count")
    rows, bounds = select(data, transcript)
    require(json.dumps([rows, bounds], sort_keys=True) ==
            json.dumps([log.get("records"), log.get("coverage")], sort_keys=True),
            "probe transcript")
    return log, witness


def restoration(data: Document) -> Document:
    return {"manifest": fingerprint(data), "cell": data["bench"]["cell"],
            "drivers": [dev["driver"] for dev in data["devices"]],
            "exclusive": True, "restored": True, "terminal": "RUN_COMPLETE"}
