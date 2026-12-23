# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
# How to run: python3 tests/qa/header_corpus.py build/headers
"""Generate synthetic Annex-B cases independently of the plugin and decode them."""
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path


def encode(codec: str, geometry: str, index: int) -> list[bytes]:
    colour = ["red", "green", "blue"][index]
    offset = 2 if index == 2 else 0
    encoder, options = (
        ("x264", f"threads=1:chroma-qp-offset={offset}") if codec == "h264" else
        ("x265", f"pools=2:frame-threads=1:wpp=1:cbqpoffs={offset}")
    )
    command = ["ffmpeg", "-nostdin", "-hide_banner", "-filter_threads", "1", "-f", "lavfi",
               "-i", f"color=c={colour}:s={geometry}:r=30", "-frames:v", "1",
               "-c:v", "lib" + encoder, f"-{encoder}-params",
               "keyint=1:repeat-headers=1:slices=2:" + options,
               "-f", "h264" if codec == "h264" else "hevc", "-"]
    print(command, flush=True)
    raw = subprocess.check_output(command, timeout=15)
    units = re.split(rb"\x00\x00\x00?\x01", raw)[1:]
    kinds = [n[0] & 31 if codec == "h264" else n[0] >> 1 & 63 for n in units]
    kept = [(k, b"\0\0\0\1" + n) for k, n in zip(kinds, units, strict=True) if k not in (6, 39)]
    print(codec, geometry, colour, kinds, flush=True)
    if [k for k, _ in kept] not in ([7, 8, 5, 5], [32, 33, 34, 20, 20], [32, 33, 34, 19, 19]):
        raise RuntimeError(kinds)
    return [n for _, n in kept]


def generate(root: Path, codec: str, geometry: str) -> None:
    folder = root / (codec + "-" + geometry)
    folder.mkdir()
    red, green, blue = [encode(codec, geometry, i) for i in range(3)]
    if red[:-2] != green[:-2] or red[:-3] != blue[:-3] or red[-3] == blue[-3]:
        raise RuntimeError("not a PPS-only update")
    frames = [b"".join(red), b"".join(green), b"".join(blue)]
    for i, data in enumerate([frames[0], *green[:-2], b"".join(green[-2:]),
                              blue[-3], b"".join(blue[-2:])]):
        (folder / f"delivery{i}").write_bytes(data)
    stream = folder / ("sequence." + codec)
    stream.write_bytes(frames[0] + frames[1] + b"".join(blue[-3:]))
    probe = subprocess.check_output(
        ["ffprobe", "-v", "error", "-count_frames", "-show_entries",
         "stream=width,height,nb_read_frames", "-of", "json", stream], timeout=10)
    width, height = map(int, geometry.split("x"))
    if json.loads(probe)["streams"] != [{"width": width, "height": height, "nb_read_frames": "3"}]:
        raise RuntimeError(probe)
    (folder / "probe.json").write_bytes(probe)
    decoded = subprocess.check_output(
        ["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-threads", "1", "-i", stream,
         "-threads", "1", "-f", "framehash", "-"], timeout=10)
    hashes = [line.split()[-1] for line in decoded.decode().splitlines() if not line.startswith("#")]
    if len(hashes) != 3 or len(set(hashes)) != 3:
        raise RuntimeError(hashes)
    (folder / "decoded.txt").write_bytes(decoded)
    expected = {"rights": "Original synthetic solid colours, CC0-1.0; no recording",
                "generator": subprocess.check_output(["ffmpeg", "-version"], timeout=5,
                                                     text=True).splitlines()[0],
                "prefix": ["SPS", "PPS"] if codec == "h264" else ["VPS", "SPS", "PPS"],
                "pictures": [{"id": name, "sha256": hashlib.sha256(pic).hexdigest(),
                              "size": len(pic), "decoded": digest}
                             for name, pic, digest in zip(["red", "green", "blue"], frames,
                                                          hashes, strict=True)],
                "files": {f.name: hashlib.sha256(f.read_bytes()).hexdigest()
                          for f in sorted(folder.iterdir())}}
    (folder / "expected.json").write_text(json.dumps(expected, indent=2))
    print("PASS", folder, "decoded=3 slices=2 repeated=1 pps-only=1")


if __name__ == "__main__":
    destination = Path(sys.argv[1])
    destination.mkdir()
    for fmt in ("h264", "h265"):
        for size in ("320x256", "384x320"):
            generate(destination, fmt, size)
