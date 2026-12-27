import json, sys
inventory = json.load(sys.stdin)["tests"]
for case in "normal latch commit resume repeat remove reserved flush publish early range limit exhausted".split():
    name = "clock_reset_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "GST_CHECKS=test_" + name in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing clock reset case: " + name)
for case in "trail aud gate types short_idr tails gate3 gate4 time3 time4 gate0 time0".split():
    name = "au_hevc_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "GST_CHECKS=test_" + name in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing HEVC picture case: " + name)
for case in "avc hevc growth refused".split():
    name = "nal_scan_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "GST_CHECKS=test_" + name in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing scan case: " + name)
for case in "avc hevc leading bound start next memory silence unplug".split():
    name = "loss_hold_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "GST_CHECKS=test_" + name in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing lost picture case: " + name)
for case in ("atomic short close rename denied selector component empty unset relative root "
             "root_link parent retry orphan symlink partial snapshot limits "
             "directory_link directory_warnings").split():
    name = "cache_publish_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "CACHE_CASE=" + case in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing cache publication case: " + name)
for case in ("avc hevc codec selector geometry reopen restart reload setter bus pending "
             "builtin_2160 builtin_1080 builtin_unmatched builtin_other builtin_live "
             "builtin_nocache builtin_file builtin_modes builtin_rate builtin_answer "
             "builtin_retry builtin_shared builtin_no_rate builtin_shared_live "
             "builtin_no_rate_reopen builtin_no_rate_change resize resize_between "
             "resize_bound resize_retry resize_other").split():
    name = "cache_session_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "GST_CHECKS=test_session_" + case in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing cache session case: " + name)
for case in "avc hevc limit io readers".split():
    name = "cache_load_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "LOAD_CASE=" + case in p["value"] and "GST_CHECKS=test_cache_load" in p["value"]
        for p in tests[0]["properties"]):
        sys.exit("Missing saved header file case: " + name)
for case in ("late split partial delta conflict carry repeat gate start4 start3 cold "
             "twice long_first forbidden temporal short empty zero tail limit "
             "padded padded_split padded_twice padded_first over "
             "avc avc_start4 avc_start3 avc_cold avc_twice avc_long_first "
             "avc_padded avc_padded_split avc_padded_twice avc_padded_first avc_over "
             "flush gap restart reopen alloc map fill cancel sibling overtaken").split():
    name = "live_headers_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "HEADER_CASE=" + case in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing live header case: " + name)
for case in ("normal restart start_refused reopen_refused rejoin_start_refused reset_start_refused "
             "fallback unrelated count_refused caps_refused pipeline no_maximum live_same live_hint live_mode resume").split():
    name = "stream_control_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "GST_CHECKS=test_" + name in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing stream control case: " + name)
if not any(t["name"] == "reconnect_toggle_tsan" and any(
    p["name"] == "ENVIRONMENT" and "GST_CHECKS=test_reconnect_toggle" in p["value"]
    for p in t["properties"]) for t in inventory):
    sys.exit("Missing reconnect toggle race check")
for case in "stop start deadline resume interrupt address concurrent".split():
    name = "driver_hold_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "GST_CHECKS=test_" + name in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing driver hold case: " + name)
for case in "ladder junk order empty_idr sei deadline silent default zero stop flush held credit late lookup unplug wait resumed reset_noise delivery edge forced log success".split():
    name = "recovery_budget_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "GST_CHECKS=test_" + name in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing recovery budget case: " + name)
for case in ("order whole broadcast range ambiguous answer empty hint reopen fallback "
             "upper lower unfixed fraction rounding offstep retry_ticks reopen_ticks "
             "alias alias_reopen peer peer_reopen peer_retry capacity "
             "range25 range30 above30 ceiling quirk "
             "streams new60 new24 new15 narrow "
             "limit30 limit60 replacement changed_range "
             "rounded_60 rounded_24 rounded_15 rounded_30 rounded_step rounded_reopen rounded_retry "
             "event event_reopen event_retry event_linked event_flushing area offset").split():
    name = "frame_rate_" + case
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "RATE_CASE=" + case in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing frame rate case: " + name)
socket = [("socket_" + case, "GST_CHECKS=test_socket_" + case) for case in
          "stop_silent_client silent_client_bound auto_names auto_exhausted configuration runtime_dir".split()]
for group, cases in (("occupied", "live prelisten stale file symlink"),
                     ("release", "chmod listen lstat replaced")):
    socket += [("socket_" + group + "_" + case, "SOCKET_CASE=" + case) for case in cases.split()]
ptz = [("ptz_" + case, "GST_CHECKS=test_ptz_" + case) for case in
       "rejoin reset unknown_position empty_position short_answer capture_failure shutdown "
       "silent late_answer".split()]
for group, cases in (("race", "stop rejoin"), ("write", "native action socket"),
                     ("empty_zoom", "min max res cur"), ("no_terminal", "start rejoin command")):
    ptz += [("ptz_" + group + "_" + case, "PTZ_CASE=" + case) for case in cases.split()]
for case, setting in socket + ptz:
    twins = ("_asan", "_tsan") if case.startswith("socket_") else ("_tsan",)
    for name in [case] + [case + twin for twin in twins]:
        tests = [t for t in inventory if t["name"] == name]
        if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
            setting in p["value"] for p in tests[0]["properties"]):
            sys.exit("Missing control case: " + name)
refusals = "no_device no_mem busy access".split()
steps = "init find open negotiate fallback".split()
for case in (refusals + [step + "/" + error for step in steps for error in refusals]
             + ["negotiate/invalid_mode", "fallback/invalid_mode"]):
    name = "mock_start_error_" + case.replace("/", "_")
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "ENVIRONMENT" and
        "START_ERROR=" + case in p["value"] for p in tests[0]["properties"]):
        sys.exit("Missing start error case: " + name)
labels = {"picture-ledger", "physical-witnesses", "corpus-integrity", "feeder", "custody"}
labels.update({"shared-window", "device-identity", "matched-pairs", "schema-sweep"})
labels.update({"protocol-boundaries", "fractional-clock", "index-symmetry"})
labels.update({"phase-sweep", "report-only", "input-stalls"})
sweep = {"picture-ledger", "receiver-stalls", "raw-custody", "closing-witness", "report-only", "schema-sweep"}
stalls = {"picture-ledger", "window-overlap", "stall-profiles", "positive-cpu", "contract-coverage"}
legs = {"picture-ledger", "asymmetric-legs", "closing-witness", "device-identity", "rule-inventory"}
for name, required in (("uvc_quality_selftest", labels), ("uvc_quality_mutations", sweep),
                       ("uvc_quality_stalls", stalls), ("uvc_quality_legs", legs)):
    tests = [t for t in inventory if t["name"] == name]
    if len(tests) != 1 or not any(p["name"] == "LABELS" and required <= set(p["value"])
        for p in tests[0]["properties"]):
        sys.exit("Missing required picture check: " + name)
