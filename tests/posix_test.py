# SPDX-License-Identifier: GPL-3.0-or-later
"""POSIX directory backend checks. All fixtures live under one temporary root."""
import os
from pathlib import Path
import sqlite3
import sys
import tempfile
import time

from integration import Server, await_paths, check, once, require_paths


def check_metadata(db, entry):
    with sqlite3.connect(db) as conn:
        row = conn.execute("SELECT size,mtime FROM entries WHERE name=?",
                           (entry.name,)).fetchone()
    conn.close()
    status = entry.stat()
    check(row == (status.st_size, status.st_mtime_ns), (entry, row, status))


def has_inotify(server):
    # A container may not expose procfs or the kernel may reject inotify.
    # Check only the child we launched. The fallback must pass the same
    # path checks but is expected to visit every folder.
    if not sys.platform.startswith("linux"):
        return False
    try:
        for fd in Path(f"/proc/{server.proc.pid}/fd").iterdir():
            try:
                if os.readlink(fd) == "anon_inode:inotify":
                    return True
            except FileNotFoundError:
                continue
    except OSError:
        pass
    return False


def live_changes(exe, sandbox):
    root = sandbox / "live"
    left, right = root / "left", root / "right"
    left.mkdir(parents=True)
    right.mkdir()
    cold = right / "未修改"
    cold.mkdir()
    db = sandbox / "live.osb"
    shared, alias = left / "linked.one", cold / "linked.two"
    shared.write_bytes(b"a")
    os.link(shared, alias)
    inbound = sandbox / "new-tree"
    (inbound / "nested").mkdir(parents=True)
    (inbound / "nested" / "early.tmp").touch()

    with Server(exe, root, db, watch=True) as server:
        native = has_inotify(server)
        plain = left / "新建😀.tmp"
        plain.touch()
        await_paths(server, "ext:tmp", {plain}, "existing nested watch")
        if native:
            # This operation visits the root and left, not right or cold.
            timing = server.command("stats")["last_commit"]
            check(timing["scanned"] == 2, timing)
        shared.write_bytes(b"12345678")
        await_paths(server, "size:8", {shared, alias}, "cross-directory hardlink metadata")
        moved = right / "新名.tmp"
        plain.rename(moved)
        await_paths(server, "ext:tmp", {moved}, "cross-directory file rename")

        incoming = left / "tree"
        inbound.rename(incoming)
        early = incoming / "nested" / "early.tmp"
        await_paths(server, "ext:tmp", {moved, early}, "pre-populated directory move-in")
        late = early.with_name("late.tmp")
        late.touch()
        await_paths(server, "ext:tmp", {moved, early, late}, "new subtree remains watched")
        retired = right / "retired"
        incoming.rename(retired)
        await_paths(server, "ext:tmp", {moved, retired / "nested" / "early.tmp",
                    retired / "nested" / "late.tmp"}, "directory watch path invalidation")
        retired.rename(inbound)
        await_paths(server, "ext:tmp", {moved}, "recursive directory move-out")
        (inbound / "nested" / "foreign.tmp").touch()
        burst = left / "快速" / "deeper"
        burst.mkdir(parents=True)
        # Create and remove files while child watches are still being installed.
        for i in range(32):
            temporary = burst / f"{i}.tmp"
            temporary.touch()
            temporary.unlink()
        kept = burst / "kept.tmp"
        kept.touch()
        expected = {moved, kept}
        await_paths(server, "ext:tmp", expected, "burst across watch installation")
        server.command("validate")
    require_paths(once(exe, "search", db, "ext:tmp"), expected)
    print("PASS directory events, recursive moves, alias updates, bursts and shutdown",
          "(inotify)" if native else "(portable)")


def test(exe, sandbox):
    root = sandbox / "索引 root"
    root.mkdir()
    db = sandbox / "测试.db"
    outside = sandbox / "outside"
    outside.mkdir()
    external = outside / "outside.txt"
    external.touch()

    # Use readdir's spelling of accented names on normalizing filesystems.
    (root / "Café").mkdir()
    branch = next(root.iterdir())
    child = branch / "报告😀.txt"
    child.write_bytes(b"abc")
    literal = root / r"one\two.txt"
    literal.touch()
    entry = root / "one" / "two.txt"
    entry.parent.mkdir()
    entry.write_bytes(b"data")
    hardlink = root / "linked.bin"
    os.link(child, hardlink)
    (root / "loop").symlink_to(root)
    (root / "alias").symlink_to(outside)
    (root / "indirect").symlink_to(external)
    (root / "dangling").symlink_to(sandbox / "absent")
    os.mkfifo(root / "pipe")
    expected = {branch, child, literal, entry.parent, entry, hardlink}

    alias = sandbox / "root-alias"
    alias.symlink_to(root)
    for bad in (root / "self.db", branch / "nested.db", alias / "indirect.db"):
        once(exe, "build", root, bad, ok=False)
        check(not bad.exists(), bad)
    once(exe, "build", alias, db, ok=False)
    once(exe, "build", external, db, ok=False)
    once(exe, "search", db, "", ok=False)
    check(not db.exists(), "a rejected operation created the database")
    first = once(exe, "build", root, db)
    check(first["records"] == len(expected) and first["folders"] == 2, first)
    require_paths(once(exe, "search", db, ""), expected)
    require_paths(once(exe, "search", db, "cafe/报告 ext:txt size:3"), {child})
    require_paths(once(exe, "search", db, "报告?.txt"), {child})
    require_paths(once(exe, "search", db, r"one\two"), {literal})
    require_paths(once(exe, "search", db, "one/two"), {entry})
    require_paths(once(exe, "search", db, r"path:*/one\two.txt"), {literal})
    check_metadata(db, child)
    once(exe, "build", outside, db, ok=False)
    indirect_db = sandbox / "db-link"
    indirect_db.symlink_to(db)
    once(exe, "search", indirect_db, "", ok=False)
    print("PASS UTF-8 paths, symlink and FIFO exclusion, hardlinks, database guards")

    stable = once(exe, "sync", root, db)
    check(stable["generation"] == first["generation"], stable)
    # A metadata-only edit needs to survive a reload, even without a size change.
    stamp = child.stat().st_mtime_ns - 5_000_000_000
    os.utime(child, ns=(stamp, stamp))
    changed = once(exe, "sync", root, db)
    check(changed["generation"] > stable["generation"], changed)
    check_metadata(db, child)
    check_metadata(db, hardlink)
    if sys.platform.startswith("linux"):
        invalid = root / os.fsdecode(b"invalid-\xff")
        invalid.touch()
        once(exe, "sync", root, db, ok=False)
        invalid.unlink()
        saved = once(exe, "search", db, "")
        require_paths(saved, expected)
        check(saved["generation"] == changed["generation"], saved)
    print("PASS unchanged snapshot, timestamp update and transaction integrity")

    with Server(exe, root, db, watch=True) as server:
        require_paths(server.find(), expected)
        once(exe, "search", db, "", ok=False)
        fresh = root / "fresh.dat"
        fresh.write_bytes(b"12345")
        await_paths(server, "ext:dat size:5", {fresh}, "watch create")
        fresh.write_bytes(b"abc")
        await_paths(server, "ext:dat size:3", {fresh}, "watch resize")
        fresh.unlink()
        moved = root / "moved"
        branch.rename(moved)
        expected.difference_update({branch, child})
        expected.update({moved, moved / child.name})
        await_paths(server, "", expected, "watch delete and rename")
        moved.rename(sandbox / "retired")
        moved.symlink_to(outside)
        expected.difference_update({moved, moved / child.name})
        await_paths(server, "", expected, "directory replaced by symlink")

        hidden = sandbox / "hidden"
        snapshot = server.find()
        root.rename(hidden)
        until = time.monotonic() + 10
        while not server.command("stats")["stale"]:
            check(time.monotonic() < until, "unavailable root was not reported")
            time.sleep(0.05)
        saved = server.find()
        require_paths(saved, expected)
        check(saved["generation"] == snapshot["generation"], saved)
        root.mkdir()
        replacement = root / "replacement.txt"
        replacement.touch()
        await_paths(server, "", {replacement}, "watch root replacement")
        last = server.command("validate")
        check(last["records"] == 1, last)
        server.crash()

    replacement.unlink()
    saved = once(exe, "search", db, "")
    require_paths(saved, {replacement})
    check(saved["generation"] == last["generation"], saved)
    with Server(exe, root, db) as server:
        require_paths(server.find(), set())
        check(server.start["generation"] > saved["generation"], server.start)
    print("PASS monitoring, replacement, locking, crash recovery and offline search")


if __name__ == "__main__":
    if len(sys.argv) != 2 or os.name != "posix":
        raise SystemExit("Usage on Linux or macOS: python3 posix_test.py PATH_TO_OPENSEARCH")
    with tempfile.TemporaryDirectory(prefix="opens-posix-") as tmp:
        exe, sandbox = Path(sys.argv[1]).resolve(strict=True), Path(tmp).resolve()
        test(exe, sandbox)
        live_changes(exe, sandbox)
