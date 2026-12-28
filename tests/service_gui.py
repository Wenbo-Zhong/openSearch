# SPDX-License-Identifier: GPL-3.0-or-later
"""Opt-in Windows service/GUI test with a private endpoint and two temporary roots."""
from contextlib import contextmanager
import ctypes as ct
from pathlib import Path
from queue import Queue, Empty
from threading import Thread
import os
import subprocess
import sys
import tempfile
import time
import uuid

from gui_windows import Window, WM_CLOSE, WM_SETTEXT, check, text, get_class


@contextmanager
def gui(exe, base, env, *args):
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 4  # SW_SHOWNOACTIVATE
    child = subprocess.Popen([exe, *args], cwd=base, env=env, startupinfo=startup)
    app = Window(child)
    try:
        app.attach()
        yield app
        app.message(app.frame, WM_CLOSE)
        check(child.wait(timeout=8) == 0, f"GUI exit code {child.returncode}")
    finally:
        if child.poll() is None:
            child.terminate()
            child.wait(timeout=8)


@contextmanager
def console(exe, db, roots, env):
    child = subprocess.Popen([exe, "--console", db, *roots], cwd=db.parent, env=env,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        line = Queue()
        Thread(target=lambda: line.put(child.stdout.readline()), daemon=True).start()
        try:
            ready = line.get(timeout=15).strip()
        except Empty:
            raise AssertionError("Service endpoint startup timed out") from None
        check(ready == b"READY", f"Service startup failed: {ready!r}")
        yield
        child.communicate(input=b"\n", timeout=10)
        check(child.returncode == 0, f"Service exit code {child.returncode}")
    finally:
        if child.poll() is None:
            child.terminate()
            child.wait(timeout=8)


def exercise(client, service):
    env = dict(os.environ, OPEN_SEARCH_TEST_PIPE=uuid.uuid4().hex)
    with tempfile.TemporaryDirectory(dir=Path.cwd(), prefix="disks-") as folder:
        base = Path(folder).resolve()
        db, first, second = base / "indices", base / "根甲", base / "根乙"
        for path in (db, first, second):
            path.mkdir()
        for path in (first, second):
            (path / "共享文件.txt").write_bytes(b"one")
        (second / "文件夹").mkdir()
        (second / "文件夹" / "beta.md").touch()
        with gui(client, base, env, "--all") as app:
            app.wait(lambda: "无法连接后台索引服务" in app.status(), "service unavailable")
        with console(service, db, (first, second), env):
            start = time.perf_counter()
            with gui(client, base, env) as app:
                app.expect(4)
                print(f"GUI launched and four rows reported in {(time.perf_counter()-start)*1000:.2f} ms")
                check(any(s.startswith("全部磁盘") for s in app.status()), "No combined index label")
                app.select(2, 1)
                app.select(1, 3)
                app.select(0, 4)
                app.search("共享文件", 2)
                app.search("path:根乙 ext:txt", 1)
                # Replace in-flight pipe requests without waiting for prior replies.
                for term in ("file:", "path:根甲", "ext:txt", "folder:"):
                    buf = ct.create_unicode_buffer(term)
                    check(app.message(app.entry, WM_SETTEXT, 0, ct.addressof(buf)), "Edit failed")
                app.search("file:", 3)
                app.search("size:bad", None)
                app.search("新增", 0)
                added = first / "新增.txt"
                added.touch()
                app.expect(1)
                added.rename(second / "移入.txt")
                app.expect(0)
                app.search("移入", 1)
                (second / "移入.txt").unlink()
                app.expect(0)
                buttons = [h for h in app.windows(app.frame) if text(h, get_class) == "Button"
                           and text(h) == "全部磁盘"]
                check(len(buttons) == 1, "Expected one all-disks button")
                app.message(buttons[0], 0x00F5)  # BM_CLICK
                app.expect(4)
            with gui(client, base, env, "--all") as app:
                app.expect(4)
                app.search("beta.md", 1)
    print("Service unavailability, auto-connect, combined queries, live updates and --all passed")


if __name__ == "__main__":
    exercise(*(Path(name).resolve(strict=True) for name in sys.argv[1:]))
