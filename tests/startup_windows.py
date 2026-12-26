# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise production launch and validate the timing probe against an existing fixture."""
import ctypes
from pathlib import Path
import subprocess
import sys
import tempfile

from gui_windows import check, launch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))
from startup_run import fingerprint, paired, sample, schedule, stats, ticks


def exercise(gui, probe, index):
    before = fingerprint(index)
    with launch(gui, index) as app:
        app.expect(1_001_110)
        app.search("ext:txt", 250_000)
        app.search("", 1_001_110)

    counter = ctypes.WinDLL("kernel32", use_last_error=True).QueryPerformanceCounter
    with tempfile.TemporaryDirectory(prefix="startup-", dir=Path.cwd()) as temp:
        for mode in ("launch", "ready"):
            output = Path(temp) / (mode + ".csv")
            subprocess.run([probe, index, output, mode, str(ticks(counter))], timeout=25, check=True)
            with output.open(encoding="utf-8-sig", newline="") as stream:
                row = sample(stream)
            check(row["cells"] >= 4 * row["checked_rows"], row)
            check(0 < row["paint_us"] <= row["first_paint_us"] <= row["open_us"] <= row["total_us"], row)
            check(0 < row["restore_us"] < row["open_us"] and 0 < row["query_us"] < row["open_us"], row)
            check(row["generation"] == 1, row)
    check(before == fingerprint(index), "The offline fixture changed")


if __name__ == "__main__":
    check(schedule(["a", "b"], 2) == [["a", "b"], ["b", "a"]], "Order is unbalanced")
    check(stats(range(1, 21))["p95"] == 19, "Nearest-rank P95")
    check(paired([-1] * 20)["median_ci95"] == [-1, -1], "Paired median interval")
    check(paired([-2, 0, -1])["sign_p"] == 0.5, "Sign test should exclude ties")
    exercise(*(Path(name).resolve(strict=True) for name in sys.argv[1:]))
