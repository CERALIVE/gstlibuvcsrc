"""The scorer callables and stimuli here drive both the table and the tests."""
import re
import sys
from typing import Callable, NamedTuple

import quality_probes as probe
import quality_window as window
from quality import score, terminal
from quality_board import approved, check_deliveries, compare
from quality_custody import verify_capture
from quality_manifest import local, validate
from quality_pairs import bind_runs, evaluate, schedule

INTERVAL = ("Use the same stable conditions, identical 15 s warmup excluded, five interleaved paired "
            "120 s windows alternating AB/BA per eligible tuple and comparison.")
AA = "Pre-register baseline variability with five A/A pairs per reference; retain failed, throttled and inconclusive runs."
QUALITY = ("Reject any quality regression: no new >2-frame stalls; p99 absolute cadence error no more than "
           "paired reference +1 ms; p99 end-to-end latency, absolute A/V skew, Stop, recovery, system CPU per "
           "picture and peak memory no worse than reference plus measured baseline repeatability "
           "(largest absolute paired reference difference), no sustained backlog growth.")
CPU = ("For an optimization adopt only if all five paired runs improve on the targeted tuple(s), "
       "median relative CPU reduction ≥10% and greater than maximum absolute relative A/A variation, "
       "with no regression outside that target beyond the same noise band.")
ATTR = "Reject missing/inconsistent baseline or attribution."
PROOF = ("Include raw metrics, verdict and terminal marker; reject missing data, unknown schemas, wrong loaded "
         "hashes, unresolved identity, incomplete intervals and absent marker.")
IDENTITY = "Identify legs with distinct advancing scene counters and sync markers."
CLEAN = "No uncontrolled duplicates, corruption or missing expected pictures outside explicit failure windows."
CLOCK = "Time via monotonic witnesses, not PTS/offset alone."
REPLAY = ("Require exact equivalence against D0 for optimization replay, including order, non-VCL placement, "
          "malformed tails, time under identical clock, documented suppressions, and stable ownership after callback return.")
CONTROL = "Baseline vs baseline and a known unequal-output negative control precede candidate scoring."
CUSTODY = "Require exclusive custody and known restoration target before opening."
LEGS = ("Both boards require single and simultaneous dual compressed cameras, 1080p30 H.264 baseline, H.265 on "
        "supported devices, 1080p25/50/60, 2160p30 and exact fractional modes where advertised and allowed, "
        "both bulk and ISO where available.")
NS = 10**9
MEASUREMENT = ("Measure process CPU seconds per verified delivered picture (all threads, both legs with separate "
               "counts and fixed mix); record whole-system CPU and IRQ separately, receiver latency, capture gap "
               "distribution, skew, RSS/queue growth, decoded picture counts, startup, Stop and rejoin.")
MANIFEST = ("Manifest per cell binds board, kernel, runtime suite, USB port/speed/endpoint, camera model/firmware, "
            "codec, caps, rates, camera count, scene, audio route, engine build, process limits, governor, "
            "affinity, cooling and variant order.")
REPAIR = "No benefit required of a correctness-only repair; quantify its cost, hold release for unexplained regression."
LOCAL = "Stage external artifacts as immutable inputs, never reference sibling paths in repo scripts."
CLASS = "`compare` checks the requested evidence class (host, physical, package), never promotes host evidence."
BENCH = "Board/restore run on approved bench only; no ambient device discovery as permission, no production install."
FIXTURE = "Use approved controllable fixtures for camera loss/return and synchronized video/audio marker, no human cue required for proof."
FIELDS = ("`M` is a lane-local JSON file with schema version, case, exact artifact paths and hashes, reference, "
          "variant, supported tuples, run order, private output dir, device locators and scoped equipment allowlist.")


class Rule(NamedTuple):
    key: str
    sentence: str
    code: Callable
    stimulus: Callable
    limit: int
    unit: str
    reasons: tuple[str | None, ...]


RULES: list[Rule] = []


def add(key, sentence, code, stimulus, limit, unit, reason, pattern="NYN"):
    reasons = tuple(None if flag == "Y" else reason if isinstance(reason, str) else reason[i]
                    for i, flag in enumerate(pattern))
    RULES.append(Rule(key, sentence, code, stimulus, limit, unit, reasons))


add("warmup", INTERVAL, window.measured, probe.window, 15*NS, "ns", "not measured", "NYY")
add("end", INTERVAL, window.measured, probe.window, 135*NS, "ns", "not measured", "YNN")
add("span", INTERVAL, window.intersect, probe.window, 135*NS, "ns available", "short interval", "NYY")
add("aa", AA, schedule, probe.schedule, 5, "pairs", "paired order")
add("ab", INTERVAL, schedule, probe.schedule, 5, "pairs", "paired order")
add("alternation", INTERVAL, schedule, probe.schedule, 0, "swap second / intact / swap fourth", "paired order")
add("stall", QUALITY, compare, probe.sink_gap, 80000000, "sink ns at 25 Hz", "capture stall", "YYN")
add("receiver", CLOCK, window.transport, probe.clock, 0, "transit ns", "latency", "NYY")
add("p99", QUALITY, window.percentile99, probe.clock, 99, "in limit per 100", "p99", "NYY")
add("sequence", "Correlate packet/sequence holes with expected drops.", check_deliveries,
    probe.sequence, 0, "after uint32 maximum: repeat / wrap / skip", "delivery gap")
add("schema", PROOF, validate, probe.manifest, 1, "version", "schema")
add("tuples", ATTR, validate, probe.manifest, 1, "tuple per capture", "tuple")
add("origin", CLASS,
    validate, probe.manifest, 0, "host / physical / package with bench fields", ("host fields", None, "package evidence"))
for key, count in (("single", 1), ("dual", 2)):
    add(key, LEGS, approved, probe.manifest, count, "devices", "device count")
for key, value, unit, reason, pattern in (
    ("target", 1000, "bp saved", "CPU threshold", "NYY"),
    ("variation", 1200, "bp saved", "CPU threshold", "NNY"),
    ("aa_noise", 2000, "noise bp", "CPU threshold", "YNN"),
    ("every", 0, "ns saved", "paired CPU", "NNY"),
    ("other", 200, "bp regression", "outside noise", "YYN"),
):
    add(key, CPU, evaluate, probe.policy, value, unit, reason, pattern)
add("pairgap", INTERVAL, evaluate, probe.policy, 135*NS, "ns between starts", "run overlap", "NYY")
for key, seconds in (("start_ns", 15), ("span_ns", 120)):
    add(key, INTERVAL, evaluate, probe.policy, seconds*NS, "ns", "measurement interval")
for key, quote in (("exclusive", CUSTODY), ("restored", CUSTODY), ("eligible", LEGS), ("complete", PROOF),
                   ("equal_control", CONTROL), ("unequal_rejected", CONTROL), ("backlog_growth", QUALITY),
                   ("conditions", INTERVAL), ("failure_windows", CLEAN), ("throttled", AA)):
    add(key, quote, evaluate, probe.policy, 0, "bad reference / intact / bad candidate", key.replace("_", " ")
        if key == "failure_windows" else key)
for key in ("system_ns", "rss_kib", "latency_ns", "skew_ns", "stop_ns", "recovery_ns"):
    add(key, QUALITY, evaluate, probe.policy, 100, "KiB added" if key == "rss_kib" else "ns added", key, "YYN")
for key, limit, field in (("ms", 1000000, "latency_ns"), ("rejoin", NS, "recovery_ns"),
                          ("cadence_ns", 1000000, "cadence_ns"), ("cadence_cap", 1000000, "cadence_ns")):
    add(key, QUALITY, evaluate, probe.policy, limit, "ns added", field, "YYN")
for key, limit, unit, reason in (
    ("paths", 20, "paths", "paired runs"), ("current", 1, "current references", "manifest path"),
    ("companion", 1, "companion references", "manifest path"),
    ("helper", 0, "first / no / last substitution", "helper attribution"),
    ("deployments", 2, "loaded pairs", "variant artifacts"),
    ("count", 120, "declared pictures", "paired binding"), ("peak", 100, "KiB", "peak RSS attribution"),
):
    add(key, ATTR, bind_runs, probe.binding, limit, unit, reason)
add("process", ATTR, bind_runs, probe.binding, NS, "ns total", "CPU exceeds process total", "YYN")
add("rawgap", CUSTODY, bind_runs, probe.binding, 0, "ns between raw custody intervals", "raw custody overlap", "NYY")
add("stalls", QUALITY, evaluate, probe.policy, 1, "reported candidate vs one reference stall", "stalls", "YYN")
add("scope", MEASUREMENT, evaluate, probe.policy, 10000, "system ns including 10000 process ns",
    "system CPU attribution", "NYY")
for key, role in (("denominator", "A/A"), ("reference_cpu", "reference"), ("candidate_cpu", "candidate")):
    add(key, ATTR, evaluate, probe.policy, 0, role+" CPU ns",
        ("schema measurement.cpu_ns", "CPU baseline denominator", None), "NNY")
add("startup", MEASUREMENT, evaluate, probe.policy, 0, "absent / zero / boolean", "schema measurement.startup_ns")
add("fixed_mix", MEASUREMENT, evaluate, probe.policy, 2, "leg counts, fixed configuration not ratio", "picture counts")
add("correctness", REPAIR, evaluate, probe.policy, 0, "latency / cost only / skew", ("latency_ns", None, "skew_ns"))
add("order", MANIFEST, approved, probe.ordered, 0, "bad reference / scheduled / bad candidate", "paired order")
add("path", LOCAL, local, probe.local_path, 0, "traversal / local / external", ("path", None, "path outside checkout: /tmp/x"))
add("host_terminal", PROOF, terminal, probe.host_marker, 0, "missing / complete / early", "terminal marker")
add("transit", CLOCK, compare, probe.integrity, 0, "output minus arrival ns", "latency", "NYY")
add("pictures", REPLAY, score, probe.host, 2, "AUs", ("lost picture", None, "extra picture"))
add("offset", REPLAY, score, probe.host, 2, "AU offset", "offset")
add("clock", REPLAY, score, probe.host, 0, "ns PTS difference", "timing")
add("non_vcl", REPLAY, score, probe.host, 0, "changed preceding AU / intact / changed SEI AU", "picture identity")
add("suppression", REPLAY, score, probe.host, 0, "parameters / emitted / pre-idr", "delivery identity")
add("deadline", QUALITY, score, probe.host, 2*NS, "delay ns at 1 Hz", "callback delay 2000000001 ns", "YYN")
add("terminal", PROOF, verify_capture, probe.custody, 1, "markers", ("probe terminal", None, "invalid JSON"))
add("before", CUSTODY, verify_capture, probe.custody, 0, "wrong grant / intact / wrong teardown", "custody record")
add("restore", CUSTODY, verify_capture, probe.custody, 0, "no exclusive / intact / not restored", "restoration")
for key, quote, unit, reason in (
    ("duplicate", CLEAN, "previous AU / intact / next AU", "duplicate AU"),
    ("audio_order", CLOCK, "backwards / intact / frozen", "audio order"),
    ("receiver_order", CLOCK, "backwards / intact / frozen", "receiver order"),
    ("counter", CLEAN, "duplicate / advances / missing", "input gap or duplicate"),
    ("packet", CLEAN, "corrupt previous / intact / corrupt next", "damaged delivery"),
    ("loaded", PROOF, "wrong plugin / intact / wrong library", "loaded pair"),
    ("identity", IDENTITY, "wrong scene / intact / wrong sync", "leg identity"),
    ("shared_ids", IDENTITY, "overlap by one shift / disjoint / overlap by two shifts", "copied observations"),
):
    add(key, quote, compare, probe.integrity, 0, unit, reason)
RATES = [(n, 1) for n in (24, 25, 30, 50, 60)] + [(n, 1001) for n in (24000, 30000, 60000)]
for n, d in RATES:
    add(f"rate{n}", LEGS, compare, probe.rate, n, f"manifest numerator / {d} vs receipt", "physical receipt")
    add(f"input{n}", QUALITY, compare, probe.input_gap, 2*NS*d//n, f"arrival gap ns at {n}/{d}", "input stall", "YYN")
    add(f"rx{n}", QUALITY, compare, probe.gap_edge, 2*NS*d//n, f"receiver gap ns at {n}/{d}", "receiver stall", "YYN")

EXTERNAL = {
    "reference checks": 'For L use LTEST real static fixture traces imported as data into the manifest as well as replaying P output.',
    "corrected reference": "Correctness fixes are not held to byte equivalence with bugs.",
    "matrix": "Use distinct `rock-single`, `rock-dual`, `orange-single`, `orange-dual` cells.",
    "controlled equipment": FIXTURE,
    "absent preconditions": "If preconditions absent keep the gate open.",
    "nonproduction": "No production stream.",
    "frozen eligibility": "Freeze presently working tuples, not just survivors.",
    "untested": "Record unsupported separately; an untested target cannot be marked passed.",
    "claim limits": "No VBUS, battery or full qualification inference.",
    "failed trials": "Retain a failed or noisy result explicitly, exclude change from delivery; do not average away harms.",
    "interactions": ("Compare each isolated optimization and final combined subset independently; on interaction failure "
                     "keep verified corrected reference rather than a speculative combination."),
    "USB decision": "No production adoption of USB trials in this plan, even on success.",
    "bench authority": BENCH,
    "secret handling": "Validate before use, keep secrets out.",
    "pre-registration": "Pre-register actual supported tuples before results.",
    "availability and hardware modes": LEGS,
    "real codecs": "Require real H.265 and fractional evidence before those claims.",
    "ISO and DMA": "For trials require eligible ISO, and actual mapped allocation for DMA; fallback separately.",
    "engine": "For each cell test isolated source and E streaming (passthrough and MPP/RGA transcode where supported) to a controlled receiver.",
    "drills": "Test disconnect/rejoin in both directions, dual remaining leg/audio continuity, sole loss black standby, no-camera Start rejection, stop and restart.",
    "PTZ": "Run PTZ on a capable authorized fixture.",
    "control chronology": CONTROL,
    "reference provenance": "Keep raw and corrected reference outputs separate.",
    "actual D0 and ownership": REPLAY,
    "custody chronology": CUSTODY,
    "operation order": ('**BOARD** = `bash tests/qa/uvc-quality.sh board --manifest "$M" --cell "$CELL"` on the approved '
                        'test board, `bash tests/qa/uvc-quality.sh compare --manifest "$M"` on collected receipts, '
                        'finally `bash tests/qa/uvc-quality.sh restore --manifest "$M" --cell "$CELL"` even after failure.'),
    "driver checks": "Verify each loaded pair and driver state before/after.",
    "staging": "Use isolated staged plugin/library pairs and fresh private registries, no global overwrites.",
    "stricter limits": "Existing stricter product limits always win.",
    "external attribution": ATTR,
}

CONTRACT = {
    "commands": ('`bash tests/qa/uvc-quality.sh selftest`, `replay --manifest "$M"`, `compare --manifest "$M"`, '
                 '`board --manifest "$M" --cell "$CELL"`, `restore --manifest "$M" --cell "$CELL"` (same script prefix throughout).',
                 "quality.main", "quality_selftest.exercise"),
    "replay order": ('**REPLAY** = `bash tests/qa/uvc-quality.sh replay --manifest "$M" && bash tests/qa/uvc-quality.sh compare --manifest "$M"` from P using row 2.',
                     "quality.run", "quality_selftest.exercise"),
    "offline": ("Compare supports offline immutable logs.", "quality_custody.verify_capture", "quality_sweep.swap_test"),
    "manifest": (FIELDS, "quality_manifest.validate", "quality_sweep.sweep"),
    "attribution": (MEASUREMENT, "quality_pairs.per_picture", "quality_pair_test.pair_cases"),
    "closing witness": (CLEAN, "quality_window.account", "quality_review_test.last_picture"),
    "closing clocks": (PROOF, "quality_window.clock_window", "quality_leg_test.Cameras.test_closing: input and receiver pictures at or beyond the exclusive end"),
    "port binding": (MANIFEST, "quality_board.check_state", "quality_leg_test.Cameras.test_absent: exact attachment even without a serial"),
    "distinct legs": (IDENTITY, "quality_board.approved", "quality_leg_test.Cameras.test_identity: distinct scene and sync identities"),
    "per-camera timing": (QUALITY, "quality_pairs.quality_values", "quality_leg_test.Cameras.test_paired: compare each camera against its own reference and A/A spread; cadence +1 ms"),
    "matched stalls": (QUALITY, "quality_pairs.compare_stalls", "quality_stall_test.profiles: per camera and stage, no extra stalls or longer k-th largest measured duration; ignore ordinal"),
    "standalone stalls": (QUALITY, "quality_window.account", "absolute inside measured window; no paired reference"),
    "context gaps": (INTERVAL, "quality_window.clock_window", "quality_stall_test.edges and quality_leg_test.Cameras.test_window_edges: clip each stage including initial silence; report warmup and reserve"),
    "output order": (CLOCK, "quality_window.select", "quality_review_test: reversed probe times"),
}

# Independent of the declarations above: dropping a clause must fail even
# when another row still quotes its sentence.
REQUIRED = {
    INTERVAL: "warmup end span ab alternation pairgap start_ns span_ns conditions",
    AA: "aa throttled",
    QUALITY: ("stall p99 backlog_growth system_ns rss_kib latency_ns skew_ns stop_ns recovery_ns ms rejoin "
              "cadence_ns cadence_cap stalls deadline input24 rx24 input25 rx25 input30 rx30 input50 rx50 "
              "input60 rx60 input24000 rx24000 input30000 rx30000 input60000 rx60000"),
    CLOCK: "receiver transit audio_order receiver_order",
    "Correlate packet/sequence holes with expected drops.": "sequence",
    PROOF: "schema complete host_terminal terminal loaded",
    ATTR: ("tuples paths current companion helper deployments count peak process denominator "
           "reference_cpu candidate_cpu"),
    CLASS: "origin",
    LEGS: "single dual eligible rate24 rate25 rate30 rate50 rate60 rate24000 rate30000 rate60000",
    CPU: "target variation aa_noise every other",
    CUSTODY: "exclusive restored rawgap before restore",
    CONTROL: "equal_control unequal_rejected",
    CLEAN: "failure_windows duplicate counter packet",
    MEASUREMENT: "scope startup fixed_mix",
    REPAIR: "correctness",
    MANIFEST: "order",
    LOCAL: "path",
    REPLAY: "pictures offset clock non_vcl suppression",
    IDENTITY: "identity shared_ids",
}
REQUIRED_HOLDS = {
    "availability and hardware modes": LEGS, "control chronology": CONTROL,
    "actual D0 and ownership": REPLAY, "custody chronology": CUSTODY,
    "external attribution": ATTR, "stricter limits": "Existing stricter product limits always win.",
}
REQUIRED_MAPPINGS = {
    "attribution": MEASUREMENT, "closing witness": CLEAN, "closing clocks": PROOF,
    "port binding": MANIFEST, "distinct legs": IDENTITY, "per-camera timing": QUALITY,
    "matched stalls": QUALITY, "standalone stalls": QUALITY, "context gaps": INTERVAL, "output order": CLOCK,
}
EXEMPTIONS = frozenset({
    "These are lab measurement windows selected to expose order/thermal effects, not product timeouts.",
    "Conservative local decision rule, not a user-promised speedup.",
})
NON_RULES = set(EXEMPTIONS)


def citations() -> set[str]:
    return {r.sentence for r in RULES} | set(EXTERNAL.values()) | {x[0] for x in CONTRACT.values()}


# Standalone rendering has no access to external documents. Freeze the
# registered inventory; the supplied source is authoritative during audit.
REGISTERED = frozenset(citations() | NON_RULES)


def sentences(text: str) -> set[str]:
    lines = []
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line == "### Matched proof protocol":
            continue
        line = line.removeprefix("- Runner contract: ").removeprefix("* ")
        lines.append(line)
    if not lines:
        raise ValueError("missing contract")
    return set(re.split(r"(?<=\.)\s+", " ".join(lines)))


def checked_rows(rules: list[Rule]) -> dict[str, str]:
    rows = {}
    for rule in rules:
        if rule.key in rows:
            raise ValueError("duplicate rule: "+rule.key)
        if not any(rule.reasons) or None not in rule.reasons:
            raise ValueError("untested rule: "+rule.key)
        rows[rule.key] = rule.sentence
    return rows


def check_contract(text: str | None = None) -> None:
    expected = REGISTERED if text is None else sentences(text)
    missing = (citations() | NON_RULES).symmetric_difference(expected)
    rows = checked_rows(RULES)
    missing.update(key for quote, keys in REQUIRED.items() for key in keys.split() if rows.get(key) != quote)
    missing.update(key for key, quote in REQUIRED_HOLDS.items() if EXTERNAL.get(key) != quote)
    missing.update(key for key, quote in REQUIRED_MAPPINGS.items()
                   if key not in CONTRACT or CONTRACT[key][0] != quote)
    missing.update(EXEMPTIONS.symmetric_difference(NON_RULES))
    if missing:
        raise ValueError("unmapped or absent rule: "+"; ".join(sorted(missing)))

REPORT = {
    "context_stalls": "raw gaps over two periods with no more than two periods inside measurement",
    "count, nominal_counts, nominal": "actual half-open counts and floor/ceil(120 n/d) membership per leg",
    "picture_mix": "relative contributions per run, not a fixed count ratio",
    "start_skew_ns, coverage": "guard separation and surplus capture time",
    "audio_offset_ns, receiver_tail_ns": "absolute clocks and drain beyond the measurement",
    "transit_ns, arrival_lead_ns": "queue latency and lead before the selected interval",
    "first_pts_skew_ns, pts_drift_ns, pts_dts_ns, pts_step_ns, burst_step_ns": "clock diagnostics, not physical identity",
    "duration_ns": "buffer metadata, not negotiation proof",
    "similarity": "shared hash count and ratio, longest consecutive run, displaced matches and equal sync times",
    "cadence_spread_ns": "A/A spread, not the cadence allowance",
    "irq_ns, startup_ns, cpu_savings": "IRQ and startup; correctness-only cost has no speed threshold",
}


def table():
    check_contract()
    lines = ["| Test | Protocol sentence | Code | Stimulus | Below | At | Above |", "|---|---|---|---|---|---|---|"]
    for r in RULES:
        cases = " | ".join(f"{r.key}({r.limit+i}): "+("reject "+why if why else "accept")
                           for i, why in zip((-1, 0, 1), r.reasons, strict=True))
        lines.append(f"| {r.key} | {r.sentence} | {r.code.__module__}.{r.code.__name__} | "
                     f"{r.stimulus.__name__}: {r.unit} | {cases} |")
    lines.extend(f"| {key} | {quote} | requires hardware-provisioned evidence | held | N/A | N/A | N/A |"
                 for key, quote in EXTERNAL.items())
    lines.extend(f"| {key} | {quote} | {code} | {test} | N/A | N/A | N/A |"
                 for key, (quote, code, test) in CONTRACT.items())
    lines.extend(f"| explanatory | {sentence} | reviewed non-rule | none | N/A | N/A | N/A |"
                 for sentence in sorted(NON_RULES))
    return "\n".join(lines)


if __name__ == "__main__":
    if sys.argv[1:] == ["--check-contract"]:
        try:
            check_contract(sys.stdin.read())
        except ValueError as exc:
            sys.exit(str(exc))
    elif sys.argv[1:] not in ([], ["--report-only"]):
        sys.exit("expected --check-contract or --report-only")
    if sys.argv[1:] == ["--report-only"]:
        print("| Observation | Report only |\n|---|---|")
        for label, note in REPORT.items():
            print(f"| {label} | {note} |")
    else:
        print(table())
