"""Deterministic proof-boundary tests. No live permit or device operations."""
import copy
import hashlib
import json
import subprocess
from pathlib import Path

from quality_manifest import Document, Invalid, validate


def swap_test(data: Document, root: Path, snapshot: tuple[Document, Document]) -> None:
    from quality_board import compare

    for name in ("witness.json", "ledger.json"):
        file = root / name
        original = file.read_bytes()
        replacement = json.loads(original)
        replacement["records"][0].clear()
        file.write_text(json.dumps(replacement))
        try:
            compare(data, snapshot)
        except (AttributeError, KeyError, TypeError, Invalid) as exc:
            raise AssertionError("unverified replacement influenced scoring") from exc
        finally:
            file.write_bytes(original)
        print("PASS verified snapshot ignores swapped", name)


def native_identity(probe: Path, root: Path) -> list[str]:
    base = root / "identity"
    port = base / "1-2"
    port.mkdir(parents=True)
    attrs = {"busnum": "1", "devnum": "2", "serial": "original", "idVendor": "1234",
             "idProduct": "abcd", "bcdDevice": "0100", "speed": "480"}
    for name, value in attrs.items():
        (port / name).write_text(value + "\n")
    (base / "uvcvideo").mkdir()
    for i in (0, 1):
        parent = base / f"1-2:1.{i}"
        parent.mkdir()
        (parent / "driver").symlink_to("../uvcvideo")
    digest = hashlib.sha256(b"original\n").hexdigest()
    grant = f"bus:1:2,1-2,1234,abcd,{digest},0100,480,uvcvideo"
    errors = []
    for field in ["current", *attrs, "port", "driver"]:
        if field in attrs:
            (port / field).write_text("changed\n")
        if field == "port":
            port.rename(base / "1-3")
        if field == "driver":
            (base / "1-2:1.1/driver").unlink()
        result = subprocess.run([probe, "identity-fixture", base, grant], timeout=5, check=False,
                                capture_output=True, text=True)
        if field in attrs:
            (port / field).write_text(attrs[field] + "\n")
        if field == "port":
            (base / "1-3").rename(port)
        expected = (0, "MATCH\n", "") if field == "current" else (2, "", "FAIL: device identity\n")
        print("native identity", field, result.returncode, result.stdout.strip(), result.stderr.strip())
        if (result.returncode, result.stdout, result.stderr) != expected:
            errors.append("native " + field)
    return errors


def fields(doc: Document, section: str, check) -> int:
    """Every object member in one representative row of each record type."""
    count = 0
    for name in sorted(doc):
        original = doc[name]
        key = section+"."+name
        mutations = [("null", None), ("empty", ""), ("wrong-type", True), ("missing", None)]
        if type(original) is bool:
            mutations[2] = ("wrong-type", 1)
        if original == "":
            mutations[1] = ("empty", [])
        if isinstance(original, list):
            mutations.append(("empty-list", []))
        if isinstance(original, dict):
            mutations.append(("empty-object", {}))
        for label, value in mutations:
            if label == "missing":
                del doc[name]
            else:
                doc[name] = value
            try:
                check()
            except Invalid as exc:
                if str(exc) != "schema " + key:
                    raise AssertionError((key, label, str(exc))) from exc
            else:
                raise AssertionError(("accepted", key, label))
            finally:
                doc[name] = original
            count += 1
        print("FIELD", key, ",".join(label for label, _ in mutations), "REJECT schema", key)
    return count


def sweep(data: Document, log: Document, witness: Document) -> list[str]:
    from quality_board import approved
    from quality_schema import physical
    from quality_pairs import schedule
    validate(data)
    approved(data, data["bench"]["cell"])
    def check() -> None:
        physical(data, log, witness)
    check()
    total = 0
    for section, sample in [
        ("manifest", data), ("bench", data["bench"]), ("device", data["devices"][0]),
        ("permit", data["allowlist"][0]), ("artifacts", data["artifacts"]),
        ("artifact", data["artifacts"]["plugin"]), ("ledger", log), ("loaded", log["loaded"]),
        ("coverage", log["coverage"][0]), ("witness", witness), ("video", log["records"][0]),
        ("marker", witness["records"][0]),
        ("delivery", witness["deliveries"][0]),
    ]:
        n = fields(sample, section, check)
        total += n
        print("SWEEP", section, n, "rejected with exact field reasons")
    print("SWEEP structural total", total)
    order = ["A"]*10 + list("ABBAABBAAB")
    schedule("A", "B", order)
    for label, bad in [("missing AA", order[2:]), ("short AB", order[:-2]),
                       ("repeated AB", ["A"]*10+list("AB"*5)), ("wrong variant", order[:-1]+["C"])]:
        try:
            schedule("A", "B", bad)
        except Invalid as exc:
            if str(exc) != "paired order":
                raise
            print("REJECT", label)
        else:
            raise AssertionError(label)
    for label, key, bad in (
        ("device substitution", "serial_hash", "f"*64),
        ("port substitution", "port", "1-7"),
        ("locator substitution", "locator", "bus:1:8"),
        ("vendor substitution", "vendor", "abcd"),
        ("product substitution", "product", "1111"),
    ):
        changed = dict(data, devices=copy.deepcopy(data["devices"]))
        changed["devices"][0][key] = bad
        try:
            approved(changed, data["bench"]["cell"])
        except Invalid as exc:
            if str(exc) != "equipment not approved":
                raise
            print("REJECT", label)
        else:
            raise AssertionError(label)
    print("SWEEP schedule and permit total 9")
    from quality_pair_test import pair_cases
    pair_cases()
    check()
    print("PASS unmodified structural sample after mutations")
    return []


def host_cases(good: Document, path: Path, run) -> None:
    for value in ({}, "", None, 0, False, [{}], ["au"], [None]):
        bad = copy.deepcopy(good)
        bad["records"][0]["aus"] = value
        path.write_text(json.dumps(bad))
        run("compare", "AU collection" if type(value) is not list else "AU fields")
    for key in good["records"][2]["aus"][0]:
        bad = copy.deepcopy(good)
        del bad["records"][2]["aus"][0][key]
        path.write_text(json.dumps(bad))
        run("compare", "AU fields")
    for value, reason in [([], "lost picture"), (["bad"], "AU fields"), ([{}], "AU fields")]:
        bad = copy.deepcopy(good)
        bad["records"][2]["aus"] = value
        path.write_text(json.dumps(bad))
        run("compare", reason)
    path.write_text(json.dumps(good))
