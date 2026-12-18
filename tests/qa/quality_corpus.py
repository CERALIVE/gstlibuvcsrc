"""Validate the complete generator inventory before deriving or consuming faults."""
import hashlib
from pathlib import Path

from quality_manifest import Document, local, read_json, require, sha

CONFIGS = tuple(f"{codec}-{size}" for codec in ("h264", "h265")
                for size in ("320x256", "384x320"))


def inventory(root: Path) -> dict[str, str]:
    seals = {}
    require(sorted(p.name for p in root.glob("h26*-*")) == list(CONFIGS), "incomplete header corpus")
    for config in CONFIGS:
        folder = root / config
        codec = config.split("-")[0]
        prefix = (["VPS"] if codec == "h265" else []) + ["SPS", "PPS"]
        index = folder / "expected.json"
        meta = read_json(index)
        require(meta["prefix"] == prefix, "corpus prefix")
        n = len(prefix)
        names = [f"delivery{i}" for i in range(n+4)]
        expected = {*names, "decoded.txt", "probe.json", "sequence."+codec}
        require(meta["files"].keys() == expected and
                {p.name for p in folder.iterdir() if p.is_file()} == expected | {"expected.json"},
                "corpus inventory")
        for name in sorted(expected):
            path = local(str(folder / name))
            require(path.is_file() and 0 < path.stat().st_size <= 67108864 and
                    sha(path) == meta["files"][name], "stale corpus")
        parts = [(folder / name).read_bytes() for name in names]
        require(b"".join(parts) == (folder / ("sequence."+codec)).read_bytes(), "corpus order")
        frames = (parts[0], b"".join(parts[1:n+2]), b"".join(parts[1:n]+parts[-2:]))
        for name, frame, picture in zip(("red", "green", "blue"), frames, meta["pictures"], strict=True):
            require(picture["id"] == name and picture["size"] == len(frame) and
                    picture["sha256"] == hashlib.sha256(frame).hexdigest(), "corpus picture")
        seals[config] = sha(index)
    return seals


def verify_corpus(data: Document) -> None:
    corpus = data["corpus"]
    require(isinstance(corpus, dict) and corpus.keys() == {"root", "indices"} and
            isinstance(corpus["indices"], dict), "corpus seal")
    root = local(corpus["root"])
    require(corpus["indices"] == inventory(root), "corpus seal")
    config = next((c for c in CONFIGS if data["case"].startswith(c + "-")), None)
    require(config is not None, "corpus case")
    folder = root / config
    case = data["case"][len(config)+1:]
    n = 3 if config.startswith("h265") else 2
    names = ([folder / f"delivery{i}" for i in range(n+4)] if case == "valid" else
             ([folder / "delivery0"] if case in ("interrupted", "reuse-id") else []) +
             [folder / case / "fault.bin", folder / f"delivery{n+1}"])
    require([local(d["input"]["path"]) for d in data["deliveries"]] == names, "corpus delivery")
