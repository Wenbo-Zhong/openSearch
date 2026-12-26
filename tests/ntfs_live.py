# SPDX-License-Identifier: GPL-3.0-or-later
"""Opt-in only. Exercises the existing NTFS journal. Never creates or resets one."""
import json
from pathlib import Path
import os
import subprocess
import sys
import tempfile
from integration import Server, check, once, require_paths, await_paths


def test(exe, sandbox):
    data = sandbox / "data"
    db = sandbox / "index.db"
    folder = data / "初始"
    folder.mkdir(parents=True)
    (data / "unrelated").mkdir()
    first = folder / "test-one.txt"
    first.write_bytes(b"abc")
    strict = "--backend=ntfs"
    p = subprocess.run([exe, "build", data, db, strict], stdout=subprocess.PIPE, timeout=300)
    reply = json.loads(p.stdout)
    if p.returncode:
        msg = reply.get("error", "")
        if not any(code in msg for code in ("Windows 5)", "Windows 1179)", "Windows 1178)",
                                            "requires NTFS", "Windows 1314)")):
            raise RuntimeError(reply)
        check(not db.exists(), "strict probe should not create a database")
        fallback = once(exe, "build", data, db, "--backend=auto")
        check(fallback.get("fallback") and fallback["backend"] == "directory", fallback)
        require_paths(once(exe, "search", db, "file:"), {first})
        print("PASS strict failure and auto fallback.", msg)
        print("SKIP live MFT and USN. No volume or journal settings were changed.")
        return 77
    check(reply["backend"] == "ntfs" and reply["mode"] == "rebuild" and
          reply["mft_records"] > 0 and reply["records"] == 3, reply)
    print("PASS MFT build, microseconds", reply["micros"])
    require_paths(once(exe, "search", db, "file:"), {first})

    second = folder / "two.bin"
    second.write_bytes(b"1234")
    renamed = folder / "renamed.txt"
    first.rename(renamed)
    replay = once(exe, "sync", data, db, strict)
    check(replay["mode"] == "replay" and replay["usn_records"] > 0 and
          replay["cursor"] > reply["cursor"] and not replay["mft_records"], replay)
    require_paths(once(exe, "search", db, "file:"), {renamed, second})
    print("PASS offline USN catch-up, directories read", replay["scanned"])
    live = Server(exe, data, db, watch=True)
    live.args.append(strict)
    with live as server:
        check(server.start["backend"] == "ntfs", server.start)
        second.unlink()
        await_paths(server, "file:", {renamed}, "delete")
        renamed.write_bytes(b"123456")
        await_paths(server, "size:6", {renamed}, "resize")
        target = data / "new-parent"
        folder.rename(target)
        await_paths(server, "file:", {target / renamed.name}, "subtree rename")
        server.command("validate")
    print("PASS live USN watch and shutdown")
    return 0


if __name__ == "__main__":
    if os.name != "nt" or len(sys.argv) != 2:
        raise SystemExit("Usage on Windows: python ntfs_live.py PATH_TO_EXE")
    binary = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(dir=binary.parent, prefix="ntfs-live-") as folder:
        status = test(binary, Path(folder).resolve())
    raise SystemExit(status)
