# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the same queries in both the CLI and a long-lived process."""
from pathlib import Path
import subprocess
import sys
import tempfile

from integration import Server, check, once, require_paths, decode


def exercise(exe, enabled):
    version = subprocess.check_output([exe, "--version"], timeout=10).decode()
    check(("+PCRE2" if enabled else "-PCRE2") in version, version)
    notice = subprocess.check_output([exe, "--license"], timeout=10)
    check(b"GPL-3.0-or-later" in notice, notice)
    with tempfile.TemporaryDirectory(prefix="opens-features-") as tmp:
        base = Path(tmp)
        root = base / "items"
        directory = root / "分组"
        directory.mkdir(parents=True)
        report = directory / "报告 2026.PDF"
        other = directory / "报告 2026.txt"
        for f in [report, other, root / "old.PDF"]:
            f.write_text("item", encoding="utf-8")
        pattern = r'file:regex:"^报告 \d{4}\.pdf$" path:分组'
        for ext in (".osb", ".db"):
            db = base / ("files" + ext)
            with Server(exe, root, db) as server:
                require_paths(server.find("报告 ext:pdf"), {report})
                if enabled:
                    require_paths(server.find(pattern), {report})
                    require_paths(server.find("folder:regex:^分组$"), {directory})
                    require_paths(server.find("file:报告 !regex:pdf$"), {other})
                # A query failure must not tear down the session or mutate the index.
                server.proc.stdin.write(b"find\t12\t!regex:(\n")
                server.proc.stdin.flush()
                err = decode(server.lines.get(timeout=10), ok=False)
                check("regex" in err["error"], err)
                require_paths(server.find("file:报告"), {report, other})
                check(server.command("validate")["generation"] == server.start["generation"], "generation")
            reply = once(exe, "search", db, pattern, ok=enabled)
            if enabled:
                require_paths(reply, {report})
            else:
                check("PCRE2" in reply["error"], reply)
        print("Feature switches, regex, error recovery and reopened indexes passed")


if __name__ == "__main__":
    exercise(Path(sys.argv[1]).resolve(strict=True), sys.argv[2] == "1")
