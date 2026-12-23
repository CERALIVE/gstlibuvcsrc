"""Asymmetric cameras, tight acquisition reserve, and rule inventory controls."""
import hashlib
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import quality_rules as rules
from quality_binding_test import captures
from quality_board import approved, check_state, compare
from quality_custody import device_grant
from quality_manifest import Invalid
from quality_pairs import bind_runs
from quality_regressions import fixtures, leg
from quality_samples import NS, envelope, stream
from quality_stall_test import paired
from quality_window import WARMUP, timing

MS = 10**6


class Cameras(unittest.TestCase):
    def setUp(self) -> None:
        self.build = Path(os.environ["QUALITY_BUILD"])
        tmp = tempfile.TemporaryDirectory(dir=self.build)
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve().relative_to(Path.cwd())
        self.data = fixtures(self.build, self.root)

    def test_paired(self) -> None:
        entries, samples = captures(self.data, self.root, stagger=NS)
        first = Path(entries[0]["manifest"])

        def score() -> None:
            bind_runs(first, *samples[first], entries, samples.__getitem__)

        for camera in (0, 1):
            for metric, delta in (("latency_ns", 30*MS), ("cadence_ns", 4*MS), ("skew_ns", 70*MS)):
                for peer in (delta+MS, delta, 0):
                    with self.subTest(camera=camera, metric=metric, peer=peer):
                        for entry in entries:
                            log, witness = samples[Path(entry["manifest"])][1]
                            for row, mark in zip(log["records"], witness["records"], strict=True):
                                other = row["leg"] != camera
                                change = peer if other else 0
                                set_clock(row, mark, metric, change, other)
                            entry["metrics"].update(timing(log, witness, 1, 1))
                        score()
                        for row, mark in zip(leg(log["records"], camera), leg(witness["records"], camera), strict=True):
                            set_clock(row, mark, metric, delta, False)
                        entry["metrics"].update(timing(log, witness, 1, 1))
                        with self.assertRaisesRegex(Invalid, "^"+metric+"$"):
                            score()
                        print("REJECT masked", camera, metric, peer)

    def test_identity(self) -> None:
        left, right = self.data["devices"]
        right["serial_hash"] = left["serial_hash"]
        approved(self.data, "rock-dual")
        for key, reason in (("port", "device count"), ("locator", "device count"),
                            ("scene_id", "leg identity"), ("sync_id", "leg identity")):
            with patch.dict(right, {key: left[key]}), self.assertRaisesRegex(Invalid, "^"+reason+"$"):
                approved(self.data, "rock-dual")

    def test_camera_allowance(self) -> None:
        entries, samples = captures(self.data, self.root)
        first = Path(entries[0]["manifest"])
        # Only camera 1 varies in A/A. Camera 0 must not spend its allowance.
        for index, camera, delay in ((1, 1, 20*MS), (19, 0, MS)):
            entry = entries[index]
            log, witness = samples[Path(entry["manifest"])][1]
            for mark in leg(witness["records"], camera):
                mark["receiver"] += delay
            entry["metrics"].update(timing(log, witness, 1, 1))
        with self.assertRaisesRegex(Invalid, "^latency_ns$"):
            bind_runs(first, *samples[first], entries, samples.__getitem__)

    def test_input_latency_and_signed_marker(self) -> None:
        tracks = [stream(self.data, self.root, k) for k in range(2)]
        for event in tracks[0]:
            event["arrival"] -= 20*MS
        log, witness = envelope(self.data, tracks, 10*MS)
        for mark in leg(witness["records"], 0):
            mark["audio_marker"] -= 2*MS+1
        report = {}
        compare(self.data, (log, witness), report)
        values = report["legs"][0]["timing"]
        self.assertEqual(values["latency_ns"], 30*MS)
        self.assertEqual(values["skew_ns"], 2*MS+1)

    def test_absent(self) -> None:
        self.data["bench"].update(board=os.uname().nodename, kernel=os.uname().release)
        self.data["allowlist"][0]["board"] = os.uname().nodename
        (self.root / "uvcvideo").mkdir()
        for dev in self.data["devices"]:
            dev["serial_hash"] = hashlib.sha256(b"").hexdigest()
            port = self.root / dev["port"]
            port.mkdir()
            for name, value in dict(busnum="1", devnum=dev["locator"].split(":")[2], idVendor="1234",
                                    idProduct="abcd", bcdDevice="0100", speed="480").items():
                (port / name).write_text(value+"\n")
            for i in range(2):
                interface = self.root / f"{dev['port']}:1.{i}"
                interface.mkdir()
                (interface / "driver").symlink_to("../uvcvideo")
        with self.subTest(path="python"), patch("quality_board.Path", side_effect=self.synthetic_path):
            check_state(self.data)
            with patch.dict(self.data["devices"][0], serial_hash="a"*64), self.assertRaisesRegex(
                    Invalid, "^device identity$"):
                check_state(self.data)
        with self.subTest(path="approval"):
            approved(self.data, "rock-dual")
        for dev in self.data["devices"]:
            for expected in (0, 2):
                with self.subTest(port=dev["port"], expected=expected):
                    if expected:
                        (self.root / dev["port"] / "serial").write_text("unexpected\n")
                        with patch("quality_board.Path", side_effect=self.synthetic_path), self.assertRaisesRegex(
                                Invalid, "^device identity$"):
                            check_state(self.data)
                    result = subprocess.run([self.build / "tests/quality_probe", "identity-fixture",
                                             self.root, device_grant(dev)], capture_output=True, timeout=5)
                    self.assertEqual((result.returncode, result.stdout, result.stderr),
                                     (2, b"", b"FAIL: device identity\n") if expected else (0, b"MATCH\n", b""))
                if expected:
                    (self.root / dev["port"] / "serial").unlink()

    def synthetic_path(self, name: str) -> Path:
        return self.root if name == "/sys/bus/usb/devices" else Path(name)

    def test_window_edges(self) -> None:
        sample = dict(self.data, tuples=[["h264", 320, 240, 25, 1]])
        tracks = [stream(sample, self.root, k, phase=k*NS, reserve=1) for k in range(2)]
        for event in tracks[0]:
            event["arrival"] -= 21*MS
        for matched in (False, True):
            with self.subTest(transit=21, matched=matched):
                score_tail(sample, *envelope(sample, tracks, 10*MS), matched)
        for event in tracks[0]:
            event["arrival"] += 21*MS
        log, witness = envelope(sample, tracks, 10*MS)
        opening = log["coverage"][0]["start"] + WARMUP
        for mark in leg(witness["records"], 0):
            mark["receiver"] = max(mark["receiver"], opening+180*MS+mark["input_id"]*MS)
        for matched in (False, True):
            with self.subTest(hold=180, matched=matched), self.assertRaisesRegex(Invalid, "^receiver stall$"):
                score_tail(sample, log, witness, matched)

    def test_closing(self) -> None:
        for num, den in rules.RATES:
            sample = dict(self.data, tuples=[["h264", 320, 240, num, den]])
            streams = [stream(sample, self.root, k, phase=k*NS, reserve=1) for k in range(2)]
            log, witness = envelope(sample, streams)
            end = log["coverage"][0]["end"]
            for mark, event in zip(witness["records"], witness["deliveries"], strict=True):
                mark["arrival"] = event["arrival"] = event["arrival"] - NS*den//num
            compare(sample, (log, witness))
            for i, mark in enumerate(reversed(leg(witness["records"], 0)), 1):
                mark["receiver"] = min(mark["receiver"], end-i)
            with self.assertRaisesRegex(Invalid, "^missing closing witness$"):
                compare(sample, (log, witness))
            limit = 2*NS*den//num
            source = streams[0]
            original = source[-2]["aus"][0]["output"]
            last = source[-1]["arrival"]
            for gap in (limit, limit+1):
                for i, event in enumerate(source[-11:-1], 1):
                    event["arrival"] = event["aus"][0]["pts"] - (original-end+gap)*i//10
                for closed in (False, True):
                    # Leave the sink unchanged. Only the last arrival closes input.
                    source[-1]["arrival"] = last if closed else end-1
                    log, witness = envelope(sample, streams, 12*MS)
                    for mark in leg(witness["records"], 1):
                        mark["receiver"] += 30*MS
                    for matched in (False, True):
                        with self.subTest(rate=num, gap=gap, closed=closed, matched=matched):
                            if closed and gap == limit:
                                score_tail(sample, log, witness, matched)
                            else:
                                why = "input stall" if closed else "missing closing witness"
                                with self.assertRaisesRegex(Invalid, "^"+why+"$"):
                                    score_tail(sample, log, witness, matched)
                            print("TAIL", num, gap, closed, matched)

    def test_contract(self) -> None:
        with patch.object(rules, "RULES", [*rules.RULES, rules.RULES[0]]), self.assertRaisesRegex(
                ValueError, rules.RULES[0].key):
            rules.table()
        for keys in ({"cadence_ns", "cadence_cap"}, {"stall"}, {"receiver"},
                     {f"{stage}{n}" for stage in ("input", "rx") for n, _ in rules.RATES}):
            with self.subTest(keys=sorted(keys)), patch.object(
                    rules, "RULES", [r for r in rules.RULES if r.key not in keys]):
                with self.assertRaises(ValueError) as caught:
                    rules.table()
                for key in keys:
                    self.assertIn(key, str(caught.exception))
        with patch.dict(rules.EXTERNAL):
            quote = rules.EXTERNAL.pop("stricter limits")
            with patch.object(rules, "NON_RULES", rules.NON_RULES | {quote}):
                with self.assertRaisesRegex(ValueError, "stricter limits"):
                    rules.table()


def score_tail(sample: dict, log: dict, witness: dict, matched: bool) -> None:
    stalls = {} if matched else None
    compare(sample, (log, witness), paired_stalls=stalls)
    if stalls is not None:
        paired(stalls)


def set_clock(row: dict, mark: dict, metric: str, delta: int, other: bool) -> None:
    t = row["pts"]
    row["output"] = t + (delta if metric == "cadence_ns" and row["offset"] % 2 else 0)
    mark["receiver"] = t + (13 if other else 12)*MS + (delta if metric == "latency_ns" else 0)
    mark["audio_marker"] = row["output"] + 4*MS + (delta if metric == "skew_ns" else 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
