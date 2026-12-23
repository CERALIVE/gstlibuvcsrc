"""Closed JSON shapes for physical artifacts. No bool-as-integer coercion."""
import math
from collections.abc import Callable

from quality_manifest import Document, Invalid, Value, digest, number, require


def text(value: Value) -> bool:
    return isinstance(value, str) and bool(value.strip())


def array(value: Value) -> bool:
    return isinstance(value, list) and bool(value)


def record(value: Value) -> bool:
    return isinstance(value, dict) and bool(value)


def positive(value: Value) -> bool:
    return type(value) in (float, int) and 0 < value < 2**62 and math.isfinite(value)


def shape(section: str, row: Document, rules: dict[str, Callable]) -> None:
    require(isinstance(row, dict), "schema "+section)
    for key, check in rules.items():
        if key not in row or not check(row[key]):
            raise Invalid(f"schema {section}.{key}")
    require(row.keys() == rules.keys(), "schema "+section+" fields")


def physical_manifest(data: Document) -> None:
    shape("manifest", data, {
        "class": lambda s: s == "physical", "schema": lambda n: number(n) and n == 1,
        "case": text, "order": array, "variant": text, "reference": text,
        "output": text, "bench": record, "devices": array, "tuples": array,
        "artifacts": record, "allowlist": array,
    })
    shape("bench", data["bench"], dict.fromkeys(
        "board kernel suite scene audio engine limits governor affinity cooling run cell".split(), text))
    for dev in data["devices"]:
        shape("device", dev, {**dict.fromkeys(
            "locator port driver speed endpoint model firmware scene_id sync_id vendor product".split(), text),
            "serial_hash": digest})
    for permit in data["allowlist"]:
        shape("permit", permit, {"board": text, "cell": text, "devices": array,
                                 "run": text, "actions": array})
    shape("artifacts", data["artifacts"], dict.fromkeys(("plugin", "library", "helper"), record))
    for item in data["artifacts"].values():
        shape("artifact", item, {"path": text, "sha256": digest})


def offsets(value: Value) -> bool:
    return isinstance(value, list) and all(number(n) for n in value)


def physical(data: Document, log: Document, witness: Document) -> None:
    physical_manifest(data)
    common = {"schema": lambda n: number(n) and n == 1, "manifest": digest,
              "terminal": lambda s: s == "RUN_COMPLETE", "records": array}
    shape("ledger", log, {**common, "loaded": record, "coverage": array, "process_cpu_s_including_startup": positive,
                         "peak_rss_kib": lambda n: number(n) and n > 0})
    for bound in log["coverage"]:
        require(isinstance(bound, dict), "schema coverage")
        shape("coverage", bound, dict.fromkeys(("leg", "start", "end", "first", "last"), number))
        require(bound["first"] <= bound["start"] < bound["end"] <= bound["last"], "coverage guards")
    shape("loaded", log["loaded"], dict.fromkeys(("plugin", "library", "helper"), digest))
    shape("witness", witness, {**common, "deliveries": array})
    video = {**dict.fromkeys("leg offset pts dts duration output size".split(), number), "sha256": digest}
    marker = {**dict.fromkeys("leg arrival sequence input_id decoded_id program_id audio_marker receiver".split(),
                              number),
              "serial_hash": digest, "scene_id": text, "sync_id": text, "au_sha256": digest,
              "packet_error": lambda v: type(v) is bool}
    delivery = {"leg": number, "sequence": number, "arrival": number,
                "packet_error": lambda v: type(v) is bool,
                "suppression": lambda v: v in ("", "parameters", "pre-idr"), "offsets": offsets}
    for row in log["records"]:
        shape("video", row, video)
    for row in witness["records"]:
        shape("marker", row, marker)
    for event in witness["deliveries"]:
        shape("delivery", event, delivery)
        require(bool(event["offsets"]) != bool(event["suppression"]), "schema delivery.offsets")
