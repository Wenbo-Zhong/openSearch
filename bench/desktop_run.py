# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure only the generated desktop_fixture corpus, never a system volume."""
import argparse
import csv
import json
import math
from collections import defaultdict
from pathlib import Path
import subprocess
import sys


def percentile(values, q):
    return sorted(values)[math.ceil(q * len(values)) - 1]


def summarize(output):
    groups = defaultdict(list)
    for path in sorted(output.glob("gui-*.csv")):
        raw = path.read_text("utf8").splitlines()
        if not raw or raw[-1] != "# passed step=208":
            raise ValueError(f"Probe did not finish: {path}")
        for row in csv.DictReader(raw[:-1]):
            groups[row.pop("event")].append({key: int(value) for key, value in row.items()})
    summary = {}
    for key, rows in groups.items():
        metrics = {"n": len(rows)}
        for field in ("elapsed_us", "worker_us", "working_bytes", "private_bytes", "peak_working_bytes",
                      "cached_pages", "cells"):
            values = [r[field] for r in rows]
            metrics[field] = {"p50": percentile(values, .50), "p95": percentile(values, .95),
                              "max": max(values)}
        summary[key] = metrics
        print(key, len(rows), metrics["elapsed_us"], flush=True)
    (output / "gui-summary.json").write_text(json.dumps(summary, indent=2) + "\n", "utf8")


def run(build, database, output, repetitions):
    output.mkdir(parents=True, exist_ok=False)
    fixture = build / "desktop_fixture.exe"
    probe = build / "desktop_probe.exe"
    for op in ("verify", "bench"):
        with (output / ("verified.log" if op == "verify" else "core.jsonl")).open("xb") as log:
            subprocess.run([fixture, op, database], stdout=log, check=True, timeout=180)
    for i in range(repetitions):
        path = output / f"gui-{i+1}.csv"
        print(f"Visible window {i+1}/{repetitions}", flush=True)
        subprocess.run([probe, database, path], check=True, timeout=90)
    summarize(output)


if __name__ == "__main__":
    if sys.platform != "win32":
        sys.exit("Use a Windows desktop with the probe window visible.")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("database", type=Path, help="OSB produced by desktop_fixture create")
    parser.add_argument("output", type=Path, help="New directory for the measurements")
    parser.add_argument("--runs", type=int, choices=range(1, 21), default=3)
    args = parser.parse_args()
    run(args.build.resolve(), args.database.resolve(strict=True), args.output.resolve(), args.runs)
