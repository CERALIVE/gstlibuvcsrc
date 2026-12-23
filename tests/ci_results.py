"""Check CTest's selections, then compare the selected shard with its JUnit."""

import json
import sys
import xml.etree.ElementTree as ET
from collections import Counter
from pathlib import Path


def check_paths(tests: list[dict]) -> None:
    owners: dict[Path, str] = {}
    errors: list[str] = []
    for test in tests:
        name = test["name"]
        env = [
            entry
            for prop in test.get("properties", [])
            if prop["name"] == "ENVIRONMENT"
            for entry in prop["value"]
        ]
        for key in ("HOME", "GST_REGISTRY", "TMPDIR"):
            paths = [v.split("=", 1)[1] for v in env if v.startswith(key + "=")]
            if len(paths) != 1 or not Path(paths[0]).is_absolute():
                errors.append(f"{name}: need one absolute {key}, got {paths}")
                continue
            path = Path(paths[0]).resolve()
            if path in owners:
                errors.append(f"{name}: shared {key} with {owners[path]}: {path}")
            else:
                owners[path] = name
    if errors:
        sys.exit("\n".join(errors))


def inventory(directory: Path, label: str) -> set[str]:
    tests = json.loads((directory / f"{label}.json").read_text())["tests"]
    if label == "full":
        check_paths(tests)
    counts = Counter(test["name"] for test in tests)
    if not counts:
        sys.exit(f"Empty inventory: {label}")
    repeated = sorted(name for name, count in counts.items() if count != 1)
    if repeated:
        sys.exit(f"Duplicates in {label}: {repeated}")
    return set(counts)


def check_partition(directory: Path) -> None:
    full = inventory(directory, "full")
    picture = inventory(directory, "picture")
    capture = inventory(directory, "capture")
    for name in ("av_mux_jitter", "av_mux_jitter_audio_only"):
        if name not in full:
            sys.exit(f"Missing mux case: {name} (install ffmpeg before configuring)")
    union = picture | capture
    if picture & capture or full != union:
        sys.exit(
            f"Overlap: {sorted(picture & capture)}, missing: {sorted(full - union)}, "
            f"unexpected: {sorted(union - full)}"
        )
    print(
        f"Union: {len(picture)} picture + {len(capture)} capture = {len(full)} unique tests"
    )


def check_results(directory: Path, shard: str) -> None:
    expected = Counter(inventory(directory, shard))
    actual: Counter[str] = Counter()
    for case in ET.parse(directory / "results.xml").iter("testcase"):
        name = case.attrib["name"]
        if case.get("status") != "run" or any(
            case.find(tag) is not None for tag in ("skipped", "failure", "error")
        ):
            sys.exit(f"Did not pass: {name}")
        actual[name] += 1
    if actual != expected:
        sys.exit(
            f"Missing: {expected - actual}, unexpected or repeated: {actual - expected}"
        )
    print(f"JUnit: {len(actual)} {shard} tests passed exactly once")


if __name__ == "__main__":
    root = Path(sys.argv[1])
    if len(sys.argv) == 2:
        check_partition(root)
    else:
        check_results(root, sys.argv[2])
