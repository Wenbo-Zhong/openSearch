# SPDX-License-Identifier: GPL-3.0-or-later
"""Run visible scroll/live probes, optionally alternating old and new builds."""
import argparse
import csv
import json
import math
import subprocess
from collections import Counter, defaultdict
from pathlib import Path


def check(ok, description):
    if not ok:
        raise ValueError(description)


def read(path, live, strict):
    raw = path.read_text("utf8").splitlines()
    marker = "# passed step=84 " if live else "# passed views=269 "
    check(raw and raw[-1].startswith(marker), f"Unfinished probe: {path}")
    rows = list(csv.DictReader(raw[:-1]))
    events = Counter(row["event"] for row in rows)
    if live:
        check(events == dict.fromkeys(("create_before", "delete_before", "rename_selected",
                                       "delete_selected"), 21), "Missing live events")
        for row in rows:
            check(row["paths_ok"] == row["visible_ok"] == "1", "Mixed index generations")
            if strict:
                check(row["selection_ok"] == row["anchor_visible"] == "1", "Lost selection or viewport")
    else:
        check(events == dict(baseline=1, first_screen=1, burst_jump=23, boundary_jump=23,
                             adjacent=180, replace=42), "Unexpected scroll events")
        check(int(raw[-1].split("checked_rows=")[-1]) == sum(int(r["visible_rows"]) for r in rows),
              "Unchecked visible rows")
        check(all(r["cross_page"] == "1" for r in rows if r["event"] == "boundary_jump"),
              "Page boundary not crossed")
    check(all(int(row["cached_pages"]) <= 12 for row in rows), "Cache overflow")
    return rows


def summarize(rows):
    groups = defaultdict(list)
    for row in rows:
        groups[row["event"]].append(row)
    summary = {}
    for event, items in groups.items():
        result = {"n": len(items)}
        for field in ("elapsed_us", "last_us", "verify_us", "worker_us", "working_bytes",
                      "peak_working_bytes", "private_bytes", "cached_pages", "page_replies"):
            if field not in items[0]:
                continue
            values = sorted(int(row[field]) for row in items)
            result[field] = dict(p50=values[(len(items)-1)//2], p95=values[math.ceil(.95*len(items))-1],
                                 max=values[-1])
        for field in ("selection_ok", "anchor_visible", "total", "visible_rows", "page_replies"):
            if field in items[0]:
                result[field + "_sum"] = sum(int(row[field]) for row in items)
        summary[event] = result
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="Build containing scroll_probe and refresh_probe")
    parser.add_argument("database", type=Path, help="Existing synthetic million OSB from desktop_fixture")
    parser.add_argument("output", type=Path, help="Must be a new directory")
    parser.add_argument("--baseline", type=Path, help="v0.6.0-dev built with the same probes")
    parser.add_argument("--rounds", type=int, choices=range(1, 11), default=1)
    args = parser.parse_args()
    index = args.database.resolve(strict=True)
    builds = [("next", args.build)]
    if args.baseline:
        builds.insert(0, ("base", args.baseline))
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    data = defaultdict(list)
    for i in range(1, args.rounds + 1):
        for name, build in (builds if i % 2 else reversed(builds)):
            for probe in ("scroll", "refresh"):
                key = f"{name}-{probe}-{i}"
                path = output / (key + ".csv")
                live = probe == "refresh"
                temp = output / (key + "-tmp")
                params = [path, temp] if live else [index, path]
                print(key, flush=True)
                subprocess.run([build.resolve() / (probe + "_probe.exe"), *params],
                               timeout=100, check=True)
                check(not temp.exists(), "Unexpected fixture left over")
                data[name].extend(read(path, live, name == "next"))
    results = {name: summarize(items) for name, items in data.items()}
    (output / "summary.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf8")
    for name, summary in results.items():
        for key, row in summary.items():
            print(name, key, row["n"], row["elapsed_us"])


if __name__ == "__main__":
    main()
