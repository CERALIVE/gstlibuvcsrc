"""Boundary stimuli. Rules supply the callable, value and exact expected outcome."""
import copy
from quality_manifest import require

NS = 10**9


def window(rule, value, context):
    if rule.key == "span":
        rule.code([dict(leg=0, start=0, end=value)])
    else:
        require(rule.code(value, (0, 135*NS)), "not measured")


def schedule(rule, value, context):
    order = ["A"]*(2*value if rule.key == "aa" else 10)
    pairs = list("ABBAABBAABBA"[:2*value if rule.key == "ab" else 10])
    if rule.key == "alternation" and value:
        i = 2 if value < 0 else 6
        pairs[i:i+2] = reversed(pairs[i:i+2])
    rule.code("A", "B", order+pairs)


def savings(rows, key, value):
    if key in ("target", "variation"):
        if key == "variation":
            rows[1]["cpu_ns"] += 1200
        for row in rows:
            if row["variant"] == "B":
                row["cpu_ns"] = 10000-value
    elif key == "every":
        rows[-1]["cpu_ns"] = 10000-value
    elif key == "other":
        rows[1]["cpu_ns"] = 9800
        rows[-1]["cpu_ns"] = 10000+value
    elif key == "aa_noise":
        rows[1]["cpu_ns"] -= value


def policy(rule, value, context):
    rows = copy.deepcopy(context["base"])
    key = rule.key
    if key in ("target", "variation", "every", "other", "aa_noise"):
        savings(rows, key, value)
    elif key == "pairgap":
        rows[1]["start"] = value
    elif key == "conditions":
        rows[10+value]["conditions"] = {-1: "b", 0: "a", 1: "c"}[value]*64
    elif key in ("start_ns", "span_ns"):
        rows[-1]["warmup_ns" if key == "start_ns" else "measured_ns"] = value
    elif key in ("exclusive", "restored", "backlog_growth", "eligible", "complete",
                 "equal_control", "unequal_rejected", "throttled"):
        if value:
            rows[10+value][key] = not rows[10+value][key]
    elif key == "failure_windows":
        if value:
            rows[10+value][key] = [[0, 1]]
    elif key == "stalls":
        rows[10]["stalls"] = 1
        rows[11]["stalls"] = value
    elif key == "scope":
        rows[1]["system_ns"] = value
    elif key in ("denominator", "reference_cpu", "candidate_cpu"):
        rows[{"denominator": 1, "reference_cpu": 18, "candidate_cpu": 19}[key]]["cpu_ns"] = value
        rule.code("A", "B", rows, purpose="target" if key == "candidate_cpu" else "correctness")
        return
    elif key == "fixed_mix":
        rows[-1]["counts"] = rows[-1]["decoded"] = [3600]*value
    elif key == "correctness":
        rows[-1]["cpu_ns"] = 11600
        if value:
            rows[-1]["latency_ns" if value < 0 else "skew_ns"] += 1
        rule.code("A", "B", rows, purpose="correctness")
        return
    elif key == "startup":
        if value < 0:
            del rows[-1]["startup_ns"]
        else:
            rows[-1]["startup_ns"] = False if value else 0
    elif key in ("ms", "rejoin", "cadence_cap", "system_ns", "rss_kib", "latency_ns",
                 "skew_ns", "stop_ns", "recovery_ns", "cadence_ns"):
        field = {"ms": "latency_ns", "rejoin": "recovery_ns", "cadence_cap": "cadence_ns"}.get(key, key)
        rows[1][field] += {"ms": 1000000, "rejoin": NS, "cadence_cap": 1000001}.get(key, 100)
        rows[-1][field] += value
    else:
        raise AssertionError(("unregistered policy stimulus", key))
    rule.code("A", "B", rows, purpose="outside" if key == "other" else "target")


def host(rule, value, context):
    source, records = copy.deepcopy(context["host"])
    aus = records[2]["aus"]
    if rule.key == "pictures":
        records[2]["aus"] = (aus*2)[:value]
    elif rule.key == "clock":
        aus[0]["pts"] += value
    elif rule.key == "offset":
        aus[0]["offset"] = value
    elif rule.key == "non_vcl":
        if value:
            # Corrupt the AU before or containing the SEI prefix.
            aus[int(value > 0)]["sha256"] = "0"*64
    elif rule.key == "suppression":
        records[2]["suppression"] = {-1: "parameters", 0: "", 1: "pre-idr"}[value]
    elif rule.key == "deadline":
        source["deliveries"][-1]["delay"] = value
        records[-1]["callback"] += value
        for field in ("output", "pts", "dts"):
            records[-1]["aus"][0][field] += value
    rule.code(source, records)


def sequence(rule, value, context):
    events = [dict(sequence=seq, arrival=i, offsets=[], suppression="parameters", packet_error=False)
              for i, seq in enumerate((2**32-1, value % 2**32))]
    rule.code(events, [])


def integrity(rule, value, context):
    data, log, witness = copy.deepcopy(context["multi"])
    mark = witness["records"][2]
    if rule.key == "duplicate" and value:
        rows = log["records"]
        rows[2]["sha256"] = mark["au_sha256"] = rows[2+value]["sha256"]
    elif rule.key in ("receiver_order", "audio_order") and value:
        key = "receiver" if rule.key == "receiver_order" else "audio_marker"
        witness["records"][4][key] = witness["records"][3][key]+min(value, 0)
    elif rule.key == "transit":
        mark = witness["records"][4]
        mark["arrival"] -= value
        witness["deliveries"][3]["arrival"] = mark["arrival"]
    elif rule.key == "counter":
        for key in ("input_id", "decoded_id", "program_id"):
            mark[key] += value
    elif rule.key == "packet":
        witness["deliveries"][2+value]["packet_error"] = bool(value)
    elif rule.key == "loaded":
        if value:
            log["loaded"]["plugin" if value < 0 else "library"] = "0"*64
    elif rule.key == "identity":
        if value:
            mark["scene_id" if value < 0 else "sync_id"] = "foreign"
    elif rule.key == "shared_ids":
        if value:
            for item in witness["records"]:
                if item["leg"]:
                    for key in ("input_id", "decoded_id", "program_id"):
                        item[key] -= 100000 - (1 if value < 0 else 2)
    rule.code(data, (log, witness))


def host_marker(rule, value, context):
    rule.code(({}, {"terminal": "RUN_COMPLETE"}, {"terminal": "early"})[value+1])


def local_path(rule, value, context):
    rule.code(("../outside", "build/fixture", "/tmp/x")[value+1])


def ordered(rule, value, context):
    data = context["data"]
    order = ["A"]*10+list("ABBAABBAAB")
    if value:
        order[10+value] = "unknown"
    rule.code(dict(data, order=order, reference="A"), "rock-dual")


def gap_edge(rule, value, context):
    data, log, witness = context[rule.key.replace("rx", "rate")]
    marks = witness["records"]
    index = len(marks)//4
    # Delay and catch up without reordering. Preserve constant propagation.
    old = [m["receiver"] for m in marks[index:index+2]]
    delay = marks[index-1]["receiver"]+value-old[0]
    try:
        marks[index]["receiver"] += delay
        marks[index+1]["receiver"] += delay//2
        rule.code(data, (log, witness))
    finally:
        marks[index]["receiver"], marks[index+1]["receiver"] = old


def sink_gap(rule, value, context):
    data, log, witness = context["rate25"]
    rows = [r for r in log["records"] if r["leg"] == 0]
    marks = [m for m in witness["records"] if m["leg"] == 0]
    index = len(rows)//2
    a, b = rows[index:index+2]
    previous = a["output"], b["output"]
    # Keep arrival and receiver spacing unchanged. Leave room for the
    # sink to catch up without crossing either neighbouring observation.
    for mark in marks:
        mark["receiver"] += value
    try:
        a["output"] = rows[index-1]["output"]+value
        b["output"] += (a["output"]-previous[0])//2
        rule.code(data, (log, witness))
    finally:
        a["output"], b["output"] = previous
        for mark in marks:
            mark["receiver"] -= value


def manifest(rule, value, context):
    data = context["data"]
    if rule.key == "schema":
        rule.code(dict(data, schema=value))
    elif rule.key == "tuples":
        rule.code(dict(data, tuples=data["tuples"]*value))
    elif rule.key == "origin":
        rule.code({**data, "class": {-1: "host", 0: "physical", 1: "package"}[value]})
    else:
        cell = "rock-"+rule.key
        devices = data["devices"][:value]
        if value == 3:
            devices.append(dict(devices[1], port="1-4", locator="bus:1:4"))
        rule.code(dict(data, bench=dict(data["bench"], cell=cell), devices=devices,
                       allowlist=[dict(data["allowlist"][0], cell=cell, devices=devices)]), cell)


def binding(rule, value, context):
    context["binding"](rule.code, rule.key, value)


def custody(rule, value, context):
    context["terminal"](rule.code, rule.key, value)


def rate(rule, value, context):
    data, log, witness = context[rule.key]
    changed = copy.deepcopy(data)
    changed["tuples"][0][-2] = value
    rule.code(changed, (log, witness))


def input_gap(rule, value, context):
    from quality_phase_test import input_edge
    input_edge(rule.code, value, *context[rule.key.replace("input", "rate")])


def clock(rule, value, context):
    if rule.key == "receiver":
        rule.code(NS, NS+value)
    elif rule.key == "p99":
        require(rule.code([0]*value + [1]*(100-value)) == 0, "p99")
