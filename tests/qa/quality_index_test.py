"""Tiny crafted inputs test inventory checks only, never decoder conformance."""
import hashlib
import json
import subprocess
from pathlib import Path

from quality_manifest import Document, sha


def make_inputs(folder: Path, codec: str) -> None:
    folder.mkdir()
    sets = ([b"\x40\x01\xaa"] if codec == "h265" else []) + (
        [b"\x42\x01\xab", b"\x44\x01\xab"] if codec == "h265" else [b"\x67a", b"\x68b"])
    headers = [b"\0\0\0\1" + s for s in sets]
    slices = b"\0\0\0\1" + (b"\x28\x01" if codec == "h265" else b"\x65") + b"\x88"
    first = b"".join(headers) + slices + b"a"
    pieces = [first, *headers, slices+b"b", headers[-1]+b"c", slices+b"c"]
    for i, piece in enumerate(pieces):
        (folder / f"delivery{i}").write_bytes(piece)
    (folder / ("sequence."+codec)).write_bytes(b"".join(pieces))
    for name in ("decoded.txt", "probe.json"):
        (folder / name).write_text("fixture")
    frames = [first, b"".join(headers)+pieces[-3], b"".join(headers[:-1]+pieces[-2:])]
    meta = {"prefix": (["VPS"] if codec == "h265" else []) + ["SPS", "PPS"],
            "files": {p.name: sha(p) for p in folder.iterdir()},
            "pictures": [{"id": label, "size": len(pic), "sha256": hashlib.sha256(pic).hexdigest()}
                         for label, pic in zip(("red", "green", "blue"), frames, strict=True)]}
    (folder / "expected.json").write_text(json.dumps(meta))


def index_cases(build: Path, root: Path, data: Document) -> list[str]:
    errors = []
    corpus = root / "corpus"
    corpus.mkdir()
    for codec in ("h264", "h265"):
        for size in ("320x256", "384x320"):
            make_inputs(corpus / f"{codec}-{size}", codec)
    folder = corpus / "h264-320x256"
    index = folder / "expected.json"
    original = index.read_bytes()
    register = ["python3", "-B", "tests/qa/header_cases.py", corpus, build,
                data["artifacts"]["library"]["path"]]
    manifest = folder / "oversize/manifest.json"
    replay = ["bash", "tests/qa/uvc-quality.sh", "replay", "--manifest", manifest]
    subprocess.run(register, check=True, capture_output=True, timeout=10)
    initial = json.loads(manifest.read_bytes())
    for case in ("missing", "extra", "unknown", "green replaced"):
        meta = json.loads(original)
        if case in ("missing", "green replaced"):
            del meta["files"]["delivery3"]
        if case == "extra":
            (folder / "delivery7").write_bytes(b"x")
            meta["files"]["delivery7"] = sha(folder / "delivery7")
        if case == "unknown":
            meta["files"]["other"] = "0"*64
        if case == "green replaced":
            (folder / "delivery3").write_bytes((folder / "delivery5").read_bytes())
        index.write_text(json.dumps(meta))
        # A fresh registration must fail before any case is derived.
        fresh = root / ("fresh" + case.replace(" ", ""))
        import shutil
        shutil.copytree(corpus, fresh, ignore=lambda d, names: [
            n for n in names if Path(d) != corpus and (Path(d) / n).is_dir()])
        for name, command in [("register", [*register[:3], fresh, *register[4:]]), ("replay", replay)]:
            manifest.write_text(json.dumps(dict(initial, output=str(root / f"output-{fresh.name}"))))
            result = subprocess.run(command, text=True, capture_output=True, timeout=10, check=False)
            ok = result.returncode == 1 and "corpus" in result.stderr and not result.stdout
            print(name, case, "rejected" if ok else "unexpected", result.returncode)
            if not ok:
                errors.append(name + case)
        if case == "extra":
            (folder / "delivery7").unlink()
    index.write_bytes(original)
    make_inputs(root / "clean", "h264")
    (folder / "delivery3").write_bytes((root / "clean/delivery3").read_bytes())
    manifest.write_text(json.dumps(dict(initial, reference="corrected", order=["raw", "corrected"])))
    result = subprocess.run(replay, text=True, capture_output=True, timeout=10, check=False)
    if result.returncode != 1 or result.stderr.strip() != "FAIL: reference oracle":
        errors.append("raw relabel")
    print("raw relabel", result.returncode, result.stderr.strip())
    return errors
