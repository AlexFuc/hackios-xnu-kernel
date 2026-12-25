#!/usr/bin/env python3
"""Read-only analysis of the exact W44 acceptance report (no device, no raw reconstruction)."""
import argparse
import hashlib
import json
from pathlib import Path

EXPECTED_SHA = "06df9be6eff71c7f90eb9d3e3709bf5614fe66a8bcadbd82bea1a3969b4d56e6"
SOURCE = "0d6515c79b1c3972a6590b319d13bc6aa54f1e82"
MACH_HZ = 24_000_000
REQUEST_RATES = {"accel": 200, "gyro": 200, "mag": 50}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("report", type=Path)
    data = ap.parse_args().report.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest != EXPECTED_SHA:
        raise SystemExit("not the exact W44 report; refusing to infer its evidence")
    report = json.loads(data)
    if report["identity"]["source_commit"] != SOURCE:
        raise SystemExit("wrong source identity")
    rows = {row["id"]: row for row in report["results"]}
    estimate = 0.0
    for sensor, nominal_hz in REQUEST_RATES.items():
        points = rows["sensors." + sensor]["metrics"]["points"]
        assert len(points) == 12 and all(p["probe_rc"] == 0 for p in points)
        seq = int(points[-1]["sequence"]) - int(points[0]["sequence"])
        ticks = int(points[-1]["mach_tick"]) - int(points[0]["mach_tick"])
        requested_periods = ticks * nominal_hz / MACH_HZ
        missing_nominal = requested_periods - seq
        estimate += missing_nominal
        stale_edges = []
        exact_nominal_edges = 0
        for a, b in zip(points, points[1:]):
            ds = int(b["sequence"]) - int(a["sequence"])
            dt = int(b["mach_tick"]) - int(a["mach_tick"])
            assert ds == b["sequence_advance"] and dt == b["mach_tick_delta"]
            if ds == 0 and dt == 0:
                stale_edges.append(int(b["sample"]))
            if dt > 0 and (dt * nominal_hz) % MACH_HZ == 0:
                exact_nominal_edges += 1
        print(f"{sensor}: seq+{seq} mapped_span_ticks={ticks} "
              f"nominal_requested_periods={requested_periods:.2f} "
              f"nominal_gap={missing_nominal:.2f} "
              f"exact_nominal_edges={exact_nominal_edges}/11 stale_sample_indices={stale_edges}")
    for field in ("anchors", "late", "duplicates", "rejected", "unmapped", "untimed", "recovery_reports", "rebases"):
        m = rows["motion.clock." + field]["metrics"]
        assert m["source_commit"] == SOURCE
        assert m["after"] - m["before"] == m["delta"]
        print(f"clock.{field}: delta={m['delta']} bracket_ms={m['host_read_bracket_ms']:.3f}")
    print(f"nominal_gap_sum={estimate:.2f} (estimated from requested rates, not a measured physical sample-loss rate)")
    print("No raw SSC ticks, transport arrival timestamps, or rejected sample directions in this report.")


if __name__ == "__main__":
    main()
