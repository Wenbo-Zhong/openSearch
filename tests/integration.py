# SPDX-License-Identifier: GPL-3.0-or-later
"""Black-box Windows integration checks. Usage: python integration.py PATH_TO_EXE.

All roots, files and databases belong to a newly created temporary directory.
Only subprocesses started by this test are stopped.
"""
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time


def check(condition, info):
    if not condition:
        raise AssertionError(info)


def decode(line, ok=True):
    try:
        message = json.loads(line.decode("utf-8"))
    except (ValueError, UnicodeError) as exc:
        raise AssertionError(f"expected one UTF-8 JSON reply, got {line[:260]!r}") from exc
    check(message.get("ok") is ok, message)
    return message


def once(exe, *args, ok=True):
    proc = subprocess.run([exe, *map(str, args)], capture_output=True,
                          timeout=20, stdin=subprocess.DEVNULL)
    check((proc.returncode == 0) is ok,
          (args, proc.returncode, proc.stdout[:260], proc.stderr[:260]))
    return decode(proc.stdout, ok)


class Server:
    def __init__(self, exe, root, db, watch=False):
        self.args = [exe, "serve", root, db] + (["--watch"] if watch else [])

    def __enter__(self):
        self.lines = queue.Queue()
        self.proc = subprocess.Popen(self.args, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        # A blocking readline in the main thread would hang if startup or a command
        # deadlocks. Keep draining even when the response exceeds the pipe capacity.
        def reader():
            try:
                for raw in self.proc.stdout:
                    self.lines.put(raw)
            finally:
                self.lines.put(None)
        self.thread = threading.Thread(target=reader, daemon=True)
        self.thread.start()
        self.killed = False
        try:
            self.start = self.reply()
            return self
        except BaseException:
            self.stop()
            raise

    def reply(self):
        try:
            line = self.lines.get(timeout=20)
        except queue.Empty as exc:
            raise AssertionError("no server reply within 20 seconds") from exc
        check(line is not None, f"server exited early, status {self.proc.poll()}")
        return decode(line)

    def command(self, cmd):
        self.proc.stdin.write((cmd + "\n").encode("utf-8"))
        self.proc.stdin.flush()
        return self.reply()

    def find(self, expr="", limit=5000):
        return self.command(f"find\t{limit}\t{expr}")

    def crash(self):
        check(self.proc.poll() is None, "server already stopped")
        self.proc.kill()
        check(self.proc.wait(timeout=10) != 0, "unexpected normal exit")
        self.killed = True

    def stop(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=10)
        self.thread.join(timeout=5)
        self.proc.stdin.close()
        self.proc.stdout.close()

    def __exit__(self, exc_type, *_):
        try:
            if not self.killed and exc_type is None:
                self.command("quit")
                check(self.proc.wait(timeout=10) == 0, "quit failed")
        finally:
            self.stop()


def exact(reply, expected):
    actual = reply["paths"]
    return (reply["total"] == len(expected) == len(actual)
            and set(actual) == {str(p) for p in expected})


def require_paths(reply, expected):
    check(exact(reply, expected), (reply["total"], reply["paths"][:5], list(expected)[:5]))


def await_paths(server, expr, expected, phase):
    # Deliberately do not call sync: these changes must arrive via --watch.
    until = time.monotonic() + 20
    while True:
        result = server.find(expr)
        if exact(result, expected):
            return result["generation"]
        if time.monotonic() >= until:
            raise AssertionError((phase, expr, len(expected), result["total"], result["paths"][:5]))
        time.sleep(0.08)


def verify(server, root):
    paths = set(root.rglob("*"))
    require_paths(server.find(), paths)
    stats = server.command("stats")
    check(stats["records"] == len(paths), stats)
    check(stats["folders"] == sum(p.is_dir() for p in paths), stats)
    valid = server.command("validate")
    check(valid["records"] == len(paths) and valid["generation"] == stats["generation"], valid)
    return stats["generation"]


def rename(source, target, sandbox):
    check(sandbox in source.resolve().parents and sandbox in target.resolve().parents,
          "rename must stay inside the temporary sandbox")
    source.rename(target)


def test(exe, sandbox, binary=False):
    root = sandbox / "测试 root"
    root.mkdir()
    db = sandbox / ("索引.osb" if binary else "索引.db")
    other = sandbox / "different"
    other.mkdir()
    one = root / "Café NOTES.txt"
    one.write_bytes(b"123")
    once(exe, "build", root, root / "inside.db", ok=False)
    check(not (root / "inside.db").exists(), "self-contained DB was created")
    once(exe, "build", sandbox / "missing", db, ok=False)
    first = once(exe, "build", root, db)
    check(first["storage"] == ("binary" if binary else "sqlite"), first)
    check(first["records"] == 1 and first["generation"] > 0, first)
    once(exe, "build", other, db, ok=False)
    require_paths(once(exe, "search", db, 'file: "Cafe notes" size:3'), {one})
    print("PASS: initial build, invalid roots, self-index guard and UTF-8 search", flush=True)

    with Server(exe, root, db, watch=True) as server:
        check(server.start["generation"] == first["generation"], server.start)
        once(exe, "build", root, db, ok=False)
        once(exe, "search", db, "notes", ok=False)
        check(server.command("sync")["generation"] == first["generation"], "no-op sync changed generation")
        branch = root / "new"
        deep = branch / "子目录"
        deep.mkdir(parents=True)
        child = deep / "项目😀.bin"
        child.write_bytes(b"abc")
        generation = await_paths(server, "size:3 ext:bin", {child}, "create")
        check(generation > first["generation"], "watch did not advance the generation")
        child.write_bytes(b"123456789")
        await_paths(server, "size:9 *.bin", {child}, "size")
        require_paths(server.find("size:3"), {one})
        rename(branch, root / "moved", sandbox)
        branch = root / "moved"
        child = branch / deep.name / child.name
        await_paths(server, "ext:bin", {child}, "rename subtree")
        await_paths(server, "path:moved/子目录", {child.parent, child}, "nested paths")
        require_paths(server.find("项目?.bin"), {child})
        child.unlink()
        child.parent.rmdir()
        branch.rmdir()
        await_paths(server, "", {one}, "delete subtree")

        # Reuse exactly the same path before the notification queue drains.
        slot = root / "slot"
        slot.write_bytes(b"xyz")
        await_paths(server, "file:slot", {slot}, "slot file")
        slot.unlink()
        slot.mkdir()
        nested = slot / "inside.txt"
        nested.touch()
        await_paths(server, "", {one, slot, nested}, "file becomes directory")
        require_paths(server.find("folder:slot"), {slot})
        nested.unlink()
        slot.rmdir()
        slot.touch()
        await_paths(server, "file:slot", {slot}, "directory becomes file")
        await_paths(server, "", {one, slot}, "removed descendant")
        verify(server, root)
        print("PASS: exclusive lock, watch create/resize/rename/delete and type replacements", flush=True)

        batch = root / "bulk"
        batch.mkdir()
        paths = [batch / f"block-{i:04}.dat" for i in range(1057)]
        for p in paths[::2] + paths[1::2]:
            p.touch()
        await_paths(server, "ext:dat", set(paths), "bulk insert")
        result = server.find("block-*.dat", limit=7)
        check(result["total"] == len(paths) and result["paths"] == list(map(str, paths[:7])), result)
        verify(server, root)
        for p in paths[1:-1]:
            p.unlink()
        await_paths(server, "ext:dat", {paths[0], paths[-1]}, "bulk remove")
        stable = verify(server, root)
        check(server.command("sync")["generation"] == stable, "post-watch no-op sync changed generation")
        print("PASS: 1057 additions, limited results, 1055 removals, invariants", flush=True)

    # Offline searches must see the committed snapshot even if the root is gone.
    hidden = sandbox / "unavailable"
    rename(root, hidden, sandbox)
    saved = once(exe, "search", db, "ext:dat", 10)
    require_paths(saved, {paths[0], paths[-1]})
    check(saved["generation"] == stable, saved)
    rename(hidden, root, sandbox)
    one.unlink()
    pending = root / "unsynced.txt"
    pending.touch()
    require_paths(once(exe, "search", db, "ext:txt"), {one})
    with Server(exe, root, db) as server:
        committed = verify(server, root)
        check(committed > stable, server.start)
        require_paths(server.find("ext:txt"), {pending})
        check(server.command("sync")["generation"] == committed, "no-op sync after recovery")
        late = root / "not-published.txt"
        late.touch()
        require_paths(server.find("ext:txt"), {pending})
        server.crash()
    saved = once(exe, "search", db, "ext:txt")
    check(saved["generation"] == committed, saved)
    require_paths(saved, {pending})
    with Server(exe, root, db) as server:
        recovered = verify(server, root)
        check(recovered > committed, server.start)
        require_paths(server.find("ext:txt"), {pending, late})
        check(server.command("sync")["generation"] == recovered, "post-crash no-op sync")
    print("PASS: offline snapshot, unsynced changes, forced process exit and restart", flush=True)

    # ReadDirectoryChangesW does not reliably signal renames of its root.
    with Server(exe, root, db, watch=True) as server:
        snapshot = server.find()
        rename(root, hidden, sandbox)
        until = time.monotonic() + 10
        while True:
            current = server.find()
            if current["stale"]:
                check(current["generation"] == snapshot["generation"] and
                      current["paths"] == snapshot["paths"], current)
                break
            check(time.monotonic() < until, "missing stale flag after root moved")
            time.sleep(.05)
        root.mkdir()
        replacement = root / "replacement.txt"
        replacement.touch()
        await_paths(server, "", {replacement}, "root replacement")
        stats = server.command("stats")
        check(not stats["stale"] and stats["rescans"] >= 1, stats)
        (hidden / "other.txt").touch()
        fresh = root / "new.txt"
        fresh.touch()
        await_paths(server, "", {replacement, fresh}, "new root handle")
    print("PASS: watched root moves offline, replacement, rescan and watch reattachment", flush=True)


def reused_writer_crash(exe, sandbox):
    # The offline reader cannot heal an incomplete generation by scanning
    # the directory. Race a two-row rename against a forced process exit.
    root = sandbox / "pinned"
    root.mkdir()
    db = sandbox / "pinned.osb"
    for trial, delay in enumerate((0, 0.0002, 0.0008, 0.003, 0.025)):
        with Server(exe, root, db) as server:
            expected = set(root.iterdir())
            require_paths(server.find("file:"), expected)
            # Startup may already have appended the rename from a killed writer.
            caught_up = server.start["last_commit"]["generation"] > 0
            for i in range(3):
                src = root / f"{trial}-{i}.txt"
                src.write_bytes(b"content")
                expected.add(src)
                server.command("sync")
                state = server.command("stats")
                timing = state["last_commit"]
                check(timing["generation"] == state["generation"], state)
                check(timing["reused"] is (caught_up or i != 0), timing)
                check(sum(timing[k] for k in ("prepare_us", "write_us", "flush_us"))
                      <= timing["commit_us"], timing)
                require_paths(server.find("file:"), expected)
            dest = root / f"{trial}-renamed.txt"
            src.rename(dest)
            server.proc.stdin.write(b"sync\n")
            server.proc.stdin.flush()
            if delay:
                time.sleep(delay)
            server.crash()
        saved = once(exe, "search", db, "file:", 100)
        advance = saved["generation"] - state["generation"]
        check(advance in (0, 1), saved)
        require_paths(saved, (expected - {src}) | {dest} if advance else expected)
    with Server(exe, root, db) as server:
        require_paths(server.find("file:"), set(root.iterdir()))
        server.command("validate")
    print("PASS: forced exit around 5 renames on reused OSB handles", flush=True)


if __name__ == "__main__":
    if sys.argv[2:] not in ([], ["--binary"]) or len(sys.argv) < 2 or os.name != "nt":
        raise SystemExit("Windows usage: python integration.py PATH_TO_OPENSEARCH_EXE [--binary]")
    executable = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="opens-integration-") as tmp:
        test(executable, Path(tmp).resolve(), len(sys.argv) == 3)
        if len(sys.argv) == 3:
            reused_writer_crash(executable, Path(tmp).resolve())
