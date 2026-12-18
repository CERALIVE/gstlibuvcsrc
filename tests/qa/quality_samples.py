"""Physical test envelopes around independently checked callback emissions."""
import hashlib
from pathlib import Path

from quality import replay, score
from quality_custody import fingerprint
from quality_selftest import artifact
from quality_window import acquisition

NS = 10**9


def stream(data: dict, folder: Path, leg: int, *, double=False, parameters=False,
           jitter=0, phase=0, closing=0, precision=1, host_case=None, noise=False, reserve=0) -> list:
    """Create guard, scored deliveries and trailing guard on the injected clock."""
    _, _, _, num, den = data["tuples"][0]
    count = acquisition(num, den, reserve)
    helper = Path(data["artifacts"]["helper"]["path"]).with_name("test_uvc_quality")
    queue = []
    inputs = folder / "inputs"
    inputs.mkdir(exist_ok=True)
    params = bytes.fromhex("000000016764ab0000000168eeab")
    for i in range(count):
        if double and i == 3:
            continue
        now = 10*NS + (i-1)*NS*den//num + phase
        if i == count-2:
            now += closing
        if 1 < i < count-2:
            now += jitter
        if noise:
            now += ((i*7919 + leg*17123) % 401-200)*1000
        now = now//precision*precision
        key = f"{leg}-{i}"
        payload = bytes.fromhex("0000016188") + key.encode()
        if i == 0:
            payload = params + bytes.fromhex("000000016588ab") + key.encode()
        pictures = [payload]
        if double and i == 2:
            pictures.append(bytes.fromhex("00000106800000016188") + key.encode())
            key += "-double"
        if parameters and i == 2:
            path = inputs / "params"
            path.write_bytes(params)
            queue.append(dict(id=len(queue), sequence=len(queue), arrival=now-1, delay=0,
                              input=artifact(path), packet_error=False, suppression="parameters", pictures=[]))
        path = inputs / key
        if not path.exists():
            path.write_bytes(b"".join(pictures))
        expected = dict(path=str(path), sha256=hashlib.sha256(b"".join(pictures)).hexdigest())
        queue.append(dict(id=len(queue), sequence=len(queue), arrival=now, delay=0,
                          input=expected, packet_error=False, suppression="",
                          pictures=[dict(id=f"{key}.{j}", size=len(pic), sha256=hashlib.sha256(pic).hexdigest())
                                    for j, pic in enumerate(pictures)]))
    host = dict(data, artifacts=dict(data["artifacts"], helper=artifact(helper)), deliveries=queue)
    records, _ = replay(host, folder)
    if score(host, records) != count:
        raise AssertionError("callback count")
    if host_case is not None:
        host_case(host, records)
    return records


def transcript(streams: list) -> list:
    return [dict(leg=leg, **{k: v for k, v in au.items() if k != "end"})
            for leg, records in enumerate(streams) for event in records for au in event["aus"]]


def envelope(data: dict, streams: list, latency=0) -> tuple:
    from quality_window import select
    rows, coverage = select(data, transcript(streams))
    marks, events = [], []
    for leg, records in enumerate(streams):
        dev = data["devices"][leg]
        selected = [row for row in rows if row["leg"] == leg]
        by_time = {(row["pts"], row["sha256"]): row for row in selected}
        for event in records:
            offsets = []
            for au in event["aus"]:
                row = by_time.get((au["pts"], au["sha256"]))
                if row is None:
                    continue
                offsets.append(row["offset"])
                counter = leg*100000 + row["offset"]
                marks.append(dict(leg=leg, sequence=event["sequence"], arrival=event["arrival"],
                                  input_id=counter, decoded_id=counter, program_id=counter,
                                  scene_id=dev["scene_id"], sync_id=dev["sync_id"],
                                  serial_hash=dev["serial_hash"], au_sha256=au["sha256"],
                                  audio_marker=au["pts"] + leg, receiver=au["output"] + latency,
                                  packet_error=False))
            if offsets or event["suppression"]:
                events.append(dict(leg=leg, sequence=event["sequence"], arrival=event["arrival"],
                                   offsets=offsets, suppression=event["suppression"], packet_error=False))
    stamp = dict(schema=1, manifest=fingerprint(data), terminal="RUN_COMPLETE")
    log = dict(stamp, records=rows, coverage=coverage, peak_rss_kib=100,
               process_cpu_s_including_startup=1,
               loaded={k: v["sha256"] for k, v in data["artifacts"].items()})
    return log, dict(stamp, records=marks, deliveries=events)
