# SPDX-License-Identifier: GPL-3.0-or-later
"""Interleave two or three Windows startup probes on the same offline OSB.

python bench/startup_run.py million.osb new-report old=build-a new=build-b --rounds 20 --mode ready
Each sample launches a fresh visible process. File hashes are read before the
first round, so this is a warm-cache comparison, not a cold disk benchmark.
"""
import argparse
import csv
import ctypes
import hashlib
from itertools import combinations
import json
from math import comb
from pathlib import Path
import re
import subprocess
import sys

REQUIRED = {"total_us", "open_us", "restore_us", "query_us", "paint_us",
            "checked_rows", "records", "generation", "cells", "peak_bytes"}


def fingerprint(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    stat = path.stat()
    return dict(path=str(path), sha256=digest.hexdigest(), mtime_ns=stat.st_mtime_ns, size=stat.st_size)


def schedule(labels, rounds):
    # AB, BA or ABC, BCA, CAB, CBA, ACB, BAC. Each position is balanced
    # every two/three rounds and each pair's order every two/six rounds.
    rotations = [labels[i:] + labels[:i] for i in range(len(labels))]
    cycle = rotations if len(labels) == 2 else rotations + [order[::-1] for order in rotations]
    return [cycle[i % len(cycle)] for i in range(rounds)]


def sample(stream):
    header, values = csv.reader(stream)
    if len(set(header)) != len(header) or not REQUIRED.issubset(header) or len(values) != len(header):
        raise ValueError("Invalid or incomplete startup probe columns")
    row = dict(zip(header, map(int, values)))
    if (min(row.values()) < 0 or row["records"] != 1_001_110 or row["generation"] == 0
            or not 0 < row["checked_rows"] <= row["cells"] or row["total_us"] == 0):
        raise ValueError(f"Invalid startup probe sample: {row}")
    return row


def stats(values):
    ordered = sorted(values)
    n = len(ordered)
    return dict(n=n, p50=ordered[(n - 1) // 2], p95=ordered[(95 * n - 1) // 100],
                min=ordered[0], max=ordered[-1])


def paired(deltas):
    faster = sum(d < 0 for d in deltas)
    slower = sum(d > 0 for d in deltas)
    n = faster + slower  # Exact two-sided sign test excludes ties.
    tail = sum(comb(n, i) for i in range(min(faster, slower) + 1))
    p = min(1.0, 2 * tail / (1 << n))
    # Conservative, distribution-free 95% interval for the paired median.
    # Fewer than six pairs cannot yield a finite interval at this level.
    ordered = sorted(deltas)
    count, mass, interval = len(ordered), 0, None
    for i in range(count // 2):
        mass += comb(count, i)
        if 40 * mass > (1 << count):
            break
        interval = [ordered[i], ordered[-1 - i]]
    return dict(**stats(deltas), faster=faster, slower=slower, ties=count - n,
                sign_p=p, median_ci95=interval, by_round=deltas)


def summarize(rows):
    first = next(iter(rows.values()))[0]
    metrics = [field for field in first if field.endswith("_us") or field == "peak_bytes"]
    versions = {label: {field: stats([r[field] for r in runs]) for field in metrics}
                for label, runs in rows.items()}
    pairs = []
    for a, b in combinations(rows, 2):
        differences = {field: paired([new[field] - old[field] for old, new in zip(rows[a], rows[b])])
                       for field in metrics if field.endswith("_us")}
        pairs.append(dict(baseline=a, candidate=b, **differences))
    return dict(quantile="nearest rank", versions=versions, pairs=pairs,
                difference="candidate minus baseline in each round; negative is faster",
                sign_test="two-sided exact, ties excluded, unadjusted")


def ticks(call):
    value = ctypes.c_longlong()
    if not call(ctypes.byref(value)):
        raise ctypes.WinError(ctypes.get_last_error())
    return value.value


def save(path, data):
    with path.open("x", encoding="utf-8") as stream:
        json.dump(data, stream, ensure_ascii=False, indent=2)
        stream.write("\n")


def run(index, output, probes, rounds, mode):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    counter = kernel.QueryPerformanceCounter
    order = schedule(list(probes), rounds)
    rows = {label: [] for label in probes}
    original = fingerprint(index)
    builds = {label: fingerprint(exe) for label, exe in probes.items()}
    output.mkdir(parents=True, exist_ok=False)
    save(output / "manifest.json", dict(index=original, probes=builds, mode=mode, order=order,
                                       rounds=rounds, qpc_hz=ticks(kernel.QueryPerformanceFrequency)))
    reference = None
    with (output / "trials.csv").open("x", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream)
        for number, labels in enumerate(order, 1):
            for position, label in enumerate(labels, 1):
                exe = probes[label]
                trial = output / f"round-{number:03d}-{position}-{label}.csv"
                command = [str(exe), str(index), str(trial), mode]
                cwd = exe.parent
                start = ticks(counter)
                subprocess.run([*command, str(start)], cwd=cwd, check=True, timeout=90)
                with trial.open(encoding="utf-8-sig", newline="") as raw:
                    row = sample(raw)
                if reference is None:
                    reference = row
                    writer.writerow(["round", "position", "label", "file", "parent_qpc_ticks", *row])
                if row.keys() != reference.keys() or row["generation"] != reference["generation"]:
                    raise ValueError(f"Different probe schema or OSB generation in {trial}")
                rows[label].append(row)
                writer.writerow([number, position, label, trial.name, start, *(row[k] for k in reference)])
                stream.flush()
                print(number, label, "total_us", row["total_us"], "open_us", row["open_us"], flush=True)
    if fingerprint(index) != original or any(fingerprint(p) != builds[k] for k, p in probes.items()):
        raise RuntimeError("Index or executable changed during measurement; results not comparable")
    summary = summarize(rows)
    save(output / "summary.json", dict(mode=mode, rounds=rounds, **summary))
    for label, metrics in summary["versions"].items():
        print(label, "total_us", metrics["total_us"], "open_us", metrics["open_us"])
    for pair in summary["pairs"]:
        for field in ("total_us", "open_us"):
            r = pair[field]
            print(pair["candidate"], "-", pair["baseline"], field, "p50", r["p50"],
                  "median_ci95", r["median_ci95"], "sign_p", r["sign_p"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("index", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("builds", nargs="+", metavar="LABEL=BUILD_DIR")
    parser.add_argument("--rounds", type=int, default=20)
    parser.add_argument("--mode", choices=("ready", "launch"), default="ready")
    args = parser.parse_args()
    if sys.platform != "win32" or args.rounds < 1 or len(args.builds) not in (2, 3):
        parser.error("Use Windows, 2 or 3 builds, and a positive number of rounds")
    index = args.index.resolve(strict=True)
    if index.suffix.lower() != ".osb" or not index.is_file():
        parser.error("Expected a desktop_fixture .osb snapshot")
    probes = {}
    for item in args.builds:
        label, _, directory = item.partition("=")
        if (not re.fullmatch(r"\w[\w.-]*", label) or not directory
                or label.casefold() in {key.casefold() for key in probes}):
            parser.error("Use distinct alphanumeric labels and explicit build paths")
        probes[label] = (Path(directory) / "startup_probe.exe").resolve(strict=True)
    run(index, args.output.resolve(), probes, args.rounds, args.mode)
