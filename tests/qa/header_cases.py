# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
# How to run: python3 tests/qa/header_cases.py build/headers build/qa build/private/lib/libuvc.so
"""Freeze the bytes sent by the callback, separately from decoder and lab checks."""
import hashlib
import json
import sys
from pathlib import Path

from quality_selftest import artifact
from quality_corpus import CONFIGS, inventory
from quality_manifest import Invalid, local, oracle_digest


def register(folder: Path, build: Path, library: Path) -> None:
    codec, size = folder.name.split("-")
    other = folder.parent / (codec + ("-384x320" if size == "320x256" else "-320x256"))
    expected = json.loads((folder / "expected.json").read_text())
    seals = inventory(folder.parent)
    inputs = sorted(folder.glob("delivery*"))
    n = len(expected["prefix"])
    if [p.name for p in inputs] != [f"delivery{i}" for i in range(n + 4)]:
        raise RuntimeError("incomplete deliveries")
    headers = [p.read_bytes() for p in inputs[1:n+1]]
    slices = inputs[n+1].read_bytes()
    replacement = (other / f"delivery{n-1}").read_bytes()
    sps = headers[-2]
    pps = headers[-1]
    lead = b"".join(headers[:-2])
    damaged = sps[:4] + bytes([sps[4] | 128]) + sps[5:]
    short = sps[:5 if codec == "h264" else 6]
    # Drop only the invalid SPS. Never fill a partial update from saved or default sets.
    without_sps = lead + pps
    cases = {
        "truncate": (lead + short + pps, without_sps),
        "oversize": (lead + sps.ljust(1025, b"x") + pps, without_sps),
        "reorder": (lead + pps + sps, lead + sps + pps),
        "forbidden": (lead + damaged + pps, without_sps),
        "interrupted": (replacement, replacement),
        "reuse-id": (lead + replacement + pps, lead + replacement + pps),
    }
    if codec == "h265":
        temporal = lead + sps[:5] + b"\0" + sps[6:] + pps
        cases["temporal"] = temporal, without_sps
    for case in ["valid", *cases]:
        root = folder / case
        root.mkdir()
        if case == "valid":
            files = inputs
            pictures = {i: {k: pic[k] for k in ("id", "sha256", "size")}
                        for i, pic in zip([0, n+1, n+3], expected["pictures"], strict=True)}
            # The fixture index reconstructs a full blue IDR. Only its PPS changed on the wire.
            blue = inputs[n+2].read_bytes() + inputs[n+3].read_bytes()
            pictures[n+3].update(size=len(blue), sha256=hashlib.sha256(blue).hexdigest())
        else:
            candidate, prefix = cases[case]
            fault = root / "fault.bin"
            fault.write_bytes(candidate)
            files = [fault, inputs[n+1]]
            if case in ("interrupted", "reuse-id"):
                files.insert(0, inputs[0])
            output = prefix + slices
            pictures = {len(files)-1: {"id": "green", "size": len(output),
                                       "sha256": hashlib.sha256(output).hexdigest()}}
            if case in ("interrupted", "reuse-id"):
                pictures[0] = {k: expected["pictures"][0][k] for k in ("id", "sha256", "size")}
        deliveries = [{"id": i, "sequence": i, "arrival": 1000000000 + i * 33333333,
                       "delay": 0, "packet_error": False, "input": artifact(file),
                       "suppression": "" if i in pictures else "parameters",
                       "pictures": [pictures[i]] if i in pictures else []}
                      for i, file in enumerate(files)]
        manifest = {"schema": 1, "class": "host", "case": folder.name + "-" + case,
                    "corpus": {"root": str(folder.parent), "indices": seals},
                    "variant": "raw", "reference": "raw", "order": ["raw"],
                    "tuples": [[codec, *map(int, size.split("x")), 30, 1]],
                    "devices": [], "allowlist": [], "output": str(root / "result"),
                    "artifacts": {"helper": artifact(build / "tests/test_uvc_quality"),
                                  "plugin": artifact(build / "gstreamer-1.0/libgstlibuvch264src.so"),
                                  "library": artifact(library)}, "deliveries": deliveries}
        oracle = root / "raw-oracle.json"
        oracle.write_text(json.dumps({"reference": "raw", "digest": oracle_digest(manifest)}))
        manifest["oracle"] = artifact(oracle)
        (root / "manifest.json").write_text(json.dumps(manifest, indent=2))
        structural = case in ("truncate", "oversize", "forbidden", "temporal")
        policy = {"production": "flow; reject structural candidate" if structural else
                  "flow; preserve partial wire updates, never mix committed tuples",
                  "lab_observation": "valid including PPS-only; preserve flow" if case == "valid" else
                  "report " + case + "; preserve flow",
                  "strict_replay": "emit red and green; withhold changed PPS-only blue" if case == "valid"
                  else "withhold affected picture until verified complete IDR"}
        (root / "policy.json").write_text(json.dumps(policy, indent=2))
        print("REGISTER", root, policy)


if __name__ == "__main__":
    try:
        root = local(sys.argv[1])
        for config in CONFIGS:
            register(root / config, Path(sys.argv[2]), Path(sys.argv[3]))
    except (Invalid, OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
        sys.exit(f"FAIL: corpus: {exc}")
