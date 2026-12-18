"""Versioned, lane-relative input format. No commands or environment in JSON."""
import hashlib
import json
import re
from pathlib import Path
from typing import TypeAlias

Value: TypeAlias = "str | int | float | bool | None | list[Value] | dict[str, Value]"
Document: TypeAlias = dict[str, Value]


class Invalid(Exception):
    """One violated qualification invariant."""


def require(condition: bool, reason: str) -> None:
    if not condition:
        raise Invalid(reason)


def unique(pairs: list[tuple[str, Value]]) -> Document:
    result = dict(pairs)
    require(len(result) == len(pairs), "duplicate key")
    return result


def local(name: str) -> Path:
    if isinstance(name, str) and Path(name).is_absolute():
        require(Path(name).is_relative_to(Path.cwd()), "path outside checkout: "+ascii(name)[1:-1])
        name = str(Path(name).relative_to(Path.cwd()))
    require(isinstance(name, str) and not name.startswith("-") and len(name) < 2048 and
            re.fullmatch(r"[a-zA-Z0-9_./+-]+", name) is not None, "path")
    path = Path(name)
    require(not path.is_absolute() and ".." not in path.parts and
            path.resolve() == Path.cwd() / path and len(path.parts) > 1, "path")
    return path


def snapshot(path: Path, reason: str = "missing or oversized JSON") -> bytes:
    limit = 67108864
    require(path.is_file() and not path.is_symlink(), reason)
    with path.open("rb") as stream:
        raw = stream.read(limit+1)
    require(0 < len(raw) <= limit, reason)
    return raw


def parse(raw: bytes | str) -> Document:
    try:
        data = json.loads(raw, object_pairs_hook=unique, parse_constant=invalid_constant)
    except (UnicodeError, ValueError, RecursionError) as exc:
        raise Invalid("invalid JSON") from exc
    require(isinstance(data, dict), "invalid JSON")
    return data


def invalid_constant(token: str) -> None:
    raise Invalid("invalid JSON")


def read_json(path: Path) -> Document:
    return parse(snapshot(path))


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def identity(value: str) -> None:
    require(isinstance(value, str) and value.lower() not in ("unknown", "unresolved", "none") and
            re.fullmatch(r"[\w.+:-]{1,128}", value) is not None, "identity")


def number(value: int, limit: int = 2**62) -> bool:
    return type(value) is int and 0 <= value < limit


def digest(value: Value) -> bool:
    return isinstance(value, str) and re.fullmatch("[0-9a-f]{64}", value) is not None


def verify(item: Document, role: str) -> Path:
    require(isinstance(item, dict) and item.keys() == {"path", "sha256"}, "artifact fields")
    path = local(item["path"])
    require(path.is_file(), "missing " + role)
    require(path.stat().st_size > 0, "empty " + role)
    require(digest(item["sha256"]) and path.stat().st_size <= 67108864 and
            sha(path) == item["sha256"], role + " hash")
    return path


def deliveries(rows: list[Document]) -> None:
    require(isinstance(rows, list) and 0 < len(rows) <= 50000, "zero cases")
    previous = -1
    pictures = set()
    for i, row in enumerate(rows):
        require(isinstance(row, dict) and row.keys() == {"id", "sequence", "arrival", "delay", "packet_error",
                              "input", "suppression", "pictures"}, "delivery fields")
        require(number(row["id"]) and row["id"] == i and number(row["sequence"], 2**32),
                "delivery identity")
        if i:
            require(row["sequence"] == (rows[i-1]["sequence"] + 1) % 2**32, "sequence gap")
        require(number(row["arrival"]) and number(row["delay"], 10**10) and
                row["arrival"] >= previous, "arrival")
        previous = row["arrival"] + row["delay"]
        require(row["suppression"] in ("", "pre-idr", "parameters", "packet-error") and
                row["packet_error"] is (row["suppression"] == "packet-error") and
                isinstance(row["pictures"], list) and
                bool(row["pictures"]) != bool(row["suppression"]), "suppression")
        verify(row["input"], "input")
        for pic in row["pictures"]:
            require(isinstance(pic, dict) and pic.keys() == {"id", "size", "sha256"}, "picture fields")
            identity(pic["id"])
            require(pic["id"] not in pictures and
                    number(pic["size"]) and pic["size"] > 0 and
                    digest(pic["sha256"]), "picture")
            pictures.add(pic["id"])
    require(bool(pictures), "zero pictures")


def oracle_digest(data: Document) -> str:
    """Exclude staging paths and candidate identity from the reference seal."""
    rows = [dict(row, input=row["input"]["sha256"]) for row in data["deliveries"]]
    oracle = [data["reference"], data["case"], data["tuples"], rows]
    return hashlib.sha256(json.dumps(oracle, sort_keys=True).encode()).hexdigest()


def validate(data: Document) -> None:
    fields = {"schema", "case", "class", "variant", "reference", "order", "tuples",
              "output", "devices", "allowlist", "artifacts"}
    require(fields <= data.keys(), "manifest fields")
    require(number(data["schema"]) and data["schema"] == 1, "schema")
    for key in ("case", "reference", "variant"):
        identity(data[key])
    require(isinstance(data["order"], list) and data["variant"] in data["order"]
            and data["reference"] in data["order"], "order")
    for variant in data["order"]:
        identity(variant)
    require(isinstance(data["tuples"], list) and len(data["tuples"]) == 1 and
            isinstance(data["tuples"][0], list) and len(data["tuples"][0]) == 5, "tuple")
    codec, *values = data["tuples"][0]
    require(codec in ("h264", "h265") and len(values) == 4 and
            all(number(v, 1000001) and v > 0 for v in values), "tuple")
    local(data["output"])
    roles = {"helper", "plugin", "library"}
    if data["class"] in ("host", "package"):
        from quality_corpus import CONFIGS, verify_corpus
        if "oracle" in data:
            fields.add("oracle")
        else:
            require(data["reference"] == "raw", "reference oracle")
        if "corpus" in data or data["case"].startswith(CONFIGS):
            require("corpus" in data and "oracle" in data, "corpus seal")
            require(isinstance(data.get("deliveries"), list) and
                    all(isinstance(row, dict) and isinstance(row.get("input"), dict)
                        and "path" in row["input"] for row in data["deliveries"]), "delivery fields")
            verify_corpus(data)
            fields.add("corpus")
    match data["class"]:
        case "host":
            require(data.keys() == fields | {"deliveries"} and
                    data["devices"] == data["allowlist"] == [], "host fields")
            deliveries(data["deliveries"])
        case "physical":
            require(data.keys() == fields | {"bench"}, "physical fields")
            from quality_schema import physical_manifest
            physical_manifest(data)
        case "package":
            require(data.keys() == fields | {"package", "deliveries"} and
                    data["devices"] == data["allowlist"] == [], "package evidence")
            verify(data["package"], "package")
            deliveries(data["deliveries"])
        case _:
            raise Invalid("evidence class")
    require(isinstance(data["artifacts"], dict) and data["artifacts"].keys() == roles, "artifacts")
    if "oracle" in data:
        item = data["oracle"]
        require(isinstance(item, dict) and item.keys() == {"path", "sha256"}, "reference oracle")
        raw = snapshot(local(item["path"]), "reference oracle")
        require(hashlib.sha256(raw).hexdigest() == item["sha256"], "reference oracle")
        oracle = parse(raw)
        require(oracle == {"reference": data["reference"], "digest": oracle_digest(data)},
                "reference oracle")
    for name in sorted(roles):
        verify(data["artifacts"][name], name)
