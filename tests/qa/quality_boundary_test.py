"""Execute the callable in every rule row and require the exact refusal."""
import json
from pathlib import Path

from quality_board import compare
from quality_manifest import Invalid
from quality_rules import RULES, RATES, checked_rows
from quality_samples import NS, envelope, stream, transcript
import quality_window as window


def boundaries(context):
    errors = []
    if not RULES:
        raise AssertionError("missing rules")
    try:
        checked_rows(RULES)
    except ValueError as exc:
        raise AssertionError(str(exc)) from exc
    for rule in RULES:
        for tick, reason in zip((-1, 0, 1), rule.reasons, strict=True):
            actual = None
            try:
                rule.stimulus(rule, rule.limit+tick, context)
            except Invalid as exc:
                actual = str(exc)
            print("BOUNDARY", rule.key, tick, "N" if reason else "Y", "N" if actual else "Y",
                  actual or "accept")
            if actual != reason:
                errors.append((rule.key, tick, reason, actual))
    if errors:
        raise AssertionError(errors)
    rejected = sum(sum(bool(s) for s in r.reasons) for r in RULES)
    print("RULES", len(RULES), "checks", 3*len(RULES), "rejections", rejected)


def suite(data: dict, root: Path, base: list[dict], terminal) -> None:
    from quality_binding_test import bindings
    from quality_phase_test import sweep_phase
    context = dict(data=data, base=base, binding=bindings(data, root), terminal=terminal)

    def register(host, rows):
        context["host"] = host, rows

    burst = stream(data, root, 0, double=True, host_case=register)
    context["multi"] = (data, *envelope(data, [burst, stream(data, root, 1)]))
    for num, den in RATES:
        sample = dict(data, tuples=[["h264", 320, 240, num, den]])
        streams = [stream(sample, root, leg, phase=leg*1000000, precision=1000, reserve=1) for leg in range(2)]
        log, witness = envelope(sample, streams, latency=10000000)
        if len(log["records"]) != sum(len(s)-1 for s in streams):
            raise AssertionError("off-grid video lost its independent witness")
        context[f"rate{num}"] = sample, log, witness
        counts = compare(sample, (log, witness))
        for leg, bound in enumerate(log["coverage"]):
            actual = sum(bound["start"]+15*NS <= au["output"] < bound["end"]
                         for event in streams[leg] for au in event["aus"])
            if actual != counts[leg]:
                raise AssertionError((actual, counts))
        metrics = window.timing(log, witness, num, den)
        if metrics["latency_ns"] != 10000000 or metrics["cadence_ns"] > 1000:
            raise AssertionError(metrics)
        print("PASS callback phase 1ms precision 1us receiver 10ms", num, den, counts)
        sweep_phase(log, witness, num, den)
        if num == 25:
            examples(sample, root, streams)
    boundaries(context)


def examples(data: dict, root: Path, streams: list) -> None:
    right = stream(data, root, 1)
    for shift in (-1000000, -1, 0, 1, 1000000):
        # The midpoint convention puts the end half a period before the old edge.
        left = stream(data, root, 0, closing=shift-20000000)
        log, witness = envelope(data, [left, right])
        counts = compare(data, (log, witness))
        if counts != [3000+int(shift < 0), 3000]:
            raise AssertionError(("closing", shift, counts))
        print("CLOSING", shift, counts)
    batch = stream(data, root, 0, double=True)
    if batch[2]["aus"][1]["pts"] != batch[2]["aus"][0]["pts"]+1:
        raise AssertionError("not a true multi-picture callback")
    raw, marks = envelope(data, [batch, streams[1]], latency=10000000)
    compare(data, (raw, marks))
    print("PASS simultaneous AU emission with 1 ns PTS spacing")
    for tick in (-1, 0, 1):
        raw["records"][2].update(pts=raw["records"][1]["pts"]+1+tick,
                                 dts=raw["records"][1]["pts"]+1+tick)
        report = {}
        compare(data, (raw, marks), report)
        if report["legs"][0]["burst_step_ns"]["max"] != 1+tick:
            raise AssertionError("burst report")
    raw["records"][2].update(pts=batch[2]["aus"][1]["pts"], dts=batch[2]["aus"][1]["dts"])
    raw["records"][2]["output"] += 40000000
    marks["records"][2]["receiver"] += 40000000
    marks["records"][2]["audio_marker"] += 40000000
    compare(data, (raw, marks))
    print("PASS paced sink retains callback burst PTS")
    for length, shift in ((2, 0), (31, 0), (33, 0), (33, 17), (1, 9), (1, -1), (1, 1), (1, 0)):
        log, witness = envelope(data, streams)
        first, second = [[r for r in log["records"] if r["leg"] == leg] for leg in (0, 1)]
        marks = [r for r in witness["records"] if r["leg"] == 1]
        for i in range(500, 500+length):
            second[i]["sha256"] = marks[i]["au_sha256"] = first[i+shift]["sha256"]
        report = {}
        compare(data, (log, witness), report)
        stats = report["similarity"]
        if (stats["shared"], stats["longest"], stats["displaced"]) != (length, length, length if shift else 0):
            raise AssertionError(stats)
        print("REPORT splice", length, shift, stats)
    for count in (0, 1, 2, 33, 34):
        left, right = list(range(200)), list(range(200, 400))
        for i in range(count):
            right[3*i] = left[3*i]
        stats = window.independent([(left, left, left), (right, list(range(400, 600)), right)])
        if stats["shared"] != count or stats["longest"] != int(bool(count)):
            raise AssertionError(stats)
        print("REPORT isolated matches", count, stats)


def independent_mutations(data: dict, root: Path) -> None:
    """QA's five second-leg positions and three extra non-representative rows."""
    import hashlib
    sample = dict(data, tuples=[["h264", 320, 240, 4, 1]])
    log, witness = envelope(sample, [stream(sample, root, leg) for leg in range(2)])
    total = 0

    def mutate(row, key, value, reason):
        nonlocal total
        old = row[key]
        if json.dumps(old) == json.dumps(value):
            raise AssertionError("unchanged field")
        row[key] = value
        try:
            report = {}
            compare(sample, (log, witness), report)
        except Invalid as exc:
            if str(exc) != reason:
                raise AssertionError((key, reason, str(exc))) from exc
        else:
            if reason or report["legs"][1][{"pts": "pts_dts_ns", "duration": "duration_ns"}[key]]["max"] != (
                    1 if key == "pts" else value):
                raise AssertionError((key, "accepted"))
            print("REPORT independent", key, value)
        finally:
            row[key] = old
        total += 1

    if compare(sample, (log, witness)) != [480, 480]:
        raise AssertionError("control")
    video, markers, deliveries = ([row for row in records if row["leg"] == 1]
                                  for records in (log["records"], witness["records"], witness["deliveries"]))
    step = NS//4
    for i in (64, 127, 152, 309, 519):
        a, b, c = video[i], markers[i], deliveries[i]
        for section, row in (("video", a), ("marker", b), ("delivery", c)):
            for key, value in row.items():
                if isinstance(value, list):
                    other = [float(value[0])]
                elif type(value) is bool:
                    other = "false"
                elif type(value) is int:
                    other = float(value)
                else:
                    other = "z"+value[1:] if len(value) == 64 else "   "
                why = "AU hash" if key in ("sha256", "au_sha256") else f"schema {section}.{key}"
                mutate(row, key, other, why)
        wrong = hashlib.sha256(f"wrong-{i}".encode()).hexdigest()
        for row, key, value, why in (
            (a, "offset", i-1, "probe identity"), (a, "sha256", wrong, "probe identity"),
            (a, "duration", step+1, ""), (a, "output", 145*NS+100, "latency"),
            (a, "pts", a["pts"]+1, ""), (b, "sequence", b["sequence"]+1, "delivery identity"),
            (b, "audio_marker", b["audio_marker"]-step, "audio order"),
            (b, "program_id", b["program_id"]+2, "decoded identity"),
            (b, "serial_hash", wrong, "leg identity"), (b, "receiver", b["receiver"]+2*step, "receiver order"),
            (c, "offsets", [i+1, i], "delivery offset"), (c, "sequence", c["sequence"]+2, "delivery gap"),
            (c, "packet_error", True, "damaged delivery"), (c, "arrival", c["arrival"]-step, "arrival order"),
        ):
            mutate(row, key, value, why)
    for i in (100, 214, 335):
        for key in ("offset", "pts", "dts", "size", "output"):
            for value in (None, ""):
                mutate(video[i], key, value, "schema video."+key)
    if total != 235 or compare(sample, (log, witness)) != [480, 480]:
        raise AssertionError(total)
    print("PASS independent mutations", total)


def protocol(data: dict, root: Path) -> None:
    from quality_pair_test import measurements
    from quality_custody import grant, restoration
    from quality_manifest import sha
    from quality_edges_test import edges

    edges(data, root)
    streams = [stream(data, root, leg, reserve=1) for leg in range(2)]
    log, witness = envelope(data, streams)
    capture = root / "snapshot"
    capture.mkdir()
    run = log["manifest"]
    paths = [str(Path(data["artifacts"][k]["path"]).resolve()) for k in ("plugin", "library")]
    contents = {"ledger.json": json.dumps(log), "witness.json": json.dumps(witness),
                "custody": grant(data), "restoration.json": json.dumps(restoration(data)), "teardown": run+"\n"}

    def terminal(code, key: str, value: int) -> None:
        count = value if key == "terminal" else 1
        files = dict(contents)
        if key == "before" and value:
            files["custody" if value < 0 else "teardown"] = "foreign\n"
        if key == "restore" and value:
            state = restoration(data)
            state["exclusive" if value < 0 else "restored"] = False
            files["restoration.json"] = json.dumps(state)
        for name, content in files.items():
            (capture / name).write_text(content)
        lines = [*paths, *map(json.dumps, transcript(streams)), *(["RUN_COMPLETE"]*count)]
        (capture / "probe.log").write_text("\n".join(lines))
        anchor = dict(schema=1, manifest=run, cell=data["bench"]["cell"], allowlist=data["allowlist"],
                      loaded=log["loaded"], terminal="RUN_COMPLETE",
                      files={p.name: sha(p) for p in capture.iterdir()})
        code(data, capture, anchor)

    suite(data, root, measurements(), terminal)
