# SPDX-License-Identifier: GPL-3.0-or-later
"""Opt-in Windows GUI smoke test. Run with the path to opensearch-gui.exe.

Requires an interactive desktop. All messages target controls in the child
process. No synthetic keyboard/mouse events or clipboard operations are used.
"""
import ctypes as ct
from ctypes import wintypes as wt
from contextlib import contextmanager
from pathlib import Path
import subprocess
import sys
import tempfile
import time

if sys.platform != "win32":
    raise SystemExit("Requires the Windows desktop")

user = ct.WinDLL("user32", use_last_error=True)
Visitor = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)


def api(name, result, *args):
    fn = getattr(user, name)
    fn.restype, fn.argtypes = result, args
    return fn


enum_windows = api("EnumWindows", wt.BOOL, Visitor, wt.LPARAM)
enum_children = api("EnumChildWindows", wt.BOOL, wt.HWND, Visitor, wt.LPARAM)
get_pid = api("GetWindowThreadProcessId", wt.DWORD, wt.HWND, ct.POINTER(wt.DWORD))
visible = api("IsWindowVisible", wt.BOOL, wt.HWND)
get_text = api("GetWindowTextW", ct.c_int, wt.HWND, wt.LPWSTR, ct.c_int)
get_class = api("GetClassNameW", ct.c_int, wt.HWND, wt.LPWSTR, ct.c_int)
get_parent = api("GetParent", wt.HWND, wt.HWND)
control_id = api("GetDlgCtrlID", ct.c_int, wt.HWND)
get_style = api("GetWindowLongW", wt.LONG, wt.HWND, ct.c_int)
send = api("SendMessageTimeoutW", wt.LPARAM, wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM,
           wt.UINT, wt.UINT, ct.POINTER(ct.c_size_t))

WM_CLOSE, WM_SETTEXT, WM_COMMAND = 0x0010, 0x000C, 0x0111
CB_SETCURSEL, CBN_SELENDOK = 0x014E, 9
LVM_GETITEMCOUNT, LVS_OWNERDATA, GWL_STYLE = 0x1004, 0x1000, -16
SMTO_ABORTIFHUNG = 2


def check(condition, detail):
    if not condition:
        raise AssertionError(detail)


def text(hwnd, read=get_text):
    buf = ct.create_unicode_buffer(512)
    read(hwnd, buf, len(buf))
    return buf.value


class Window:
    def __init__(self, process):
        self.process = process
        self.frame = None
        self.labels = []

    def owns(self, hwnd):
        pid = wt.DWORD()
        return get_pid(hwnd, ct.byref(pid)) and pid.value == self.process.pid

    def message(self, hwnd, code, wparam=0, lparam=0):
        check(self.process.poll() is None and self.owns(hwnd), "Not a child-process control")
        result = ct.c_size_t()
        if not send(hwnd, code, wparam, lparam, SMTO_ABORTIFHUNG, 3000, ct.byref(result)):
            raise OSError(f"Window message {code:#x} failed, Win32 error {ct.get_last_error()}")
        return result.value

    def windows(self, parent=None):
        found = []

        @Visitor
        def collect(hwnd, _):
            if self.owns(hwnd):
                found.append(hwnd)
            return True

        if parent:
            enum_children(parent, collect, 0)
        else:
            enum_windows(collect, 0)
        return found

    def status(self):
        return [text(h) for h in self.labels if visible(h) and self.owns(h)]

    def wait(self, test, expected):
        end = time.monotonic() + 10
        while time.monotonic() < end:
            check(self.process.poll() is None, f"GUI exited early: {self.process.returncode}")
            if test():
                return
            time.sleep(0.03)
        raise AssertionError(f"Timed out waiting for {expected}, labels={self.status()!r}")

    def attach(self):
        def find_frame():
            self.frame = next((h for h in self.windows() if visible(h) and text(h) == "openSearch"), None)
            return self.frame

        self.wait(find_frame, "main window")
        children = {}
        for h in self.windows(self.frame):
            children.setdefault(text(h, get_class), []).append(h)
        self.labels = children["Static"]
        self.entry, = children["Edit"]
        self.scope, = children["ComboBox"]
        self.table, = children["SysListView32"]
        check(get_style(self.table, GWL_STYLE) & LVS_OWNERDATA, "List is not virtual")

    def expect(self, count):
        def ready():
            return (any(s.startswith(f"{count:,} 个结果") for s in self.status())
                    and self.message(self.table, LVM_GETITEMCOUNT) == count
                    and bool(visible(self.table)) == bool(count))

        self.wait(ready, f"{count} displayed results")

    def search(self, term, count):
        buf = ct.create_unicode_buffer(term)
        check(self.message(self.entry, WM_SETTEXT, 0, ct.addressof(buf)), "Search field rejected text")
        if count is None:
            self.wait(lambda: "查询失败" in self.status() and not visible(self.table), "query error")
        else:
            self.expect(count)

    def select(self, index, count):
        check(self.message(self.scope, CB_SETCURSEL, index) == index, "Cannot set scope")
        # Setting the native selection programmatically does not send a notification.
        command = (CBN_SELENDOK << 16) | (control_id(self.scope) & 0xffff)
        self.message(get_parent(self.scope), WM_COMMAND, command, self.scope)
        self.expect(count)


@contextmanager
def launch(exe, db, *root):
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 4  # SW_SHOWNOACTIVATE
    child = subprocess.Popen([exe, db, *root], cwd=db.parent, startupinfo=startup)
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


def exercise(exe):
    with tempfile.TemporaryDirectory(prefix="gui-test-", dir=Path.cwd()) as folder:
        base = Path(folder).resolve()
        db = base / "检索 快照.osb"
        root = base / "测试 文件夹"
        nested = root / "资料"
        nested.mkdir(parents=True)
        (nested / "季度报告.txt").write_text("报告", encoding="utf-8")
        (root / "说明.md").write_bytes(b"demo")
        with launch(exe, db, root) as app:
            app.expect(3)
            check(any(s.startswith("实时") for s in app.status()), "Expected live mode")
            app.select(2, 1)  # folders
            app.select(1, 2)  # files
            app.select(0, 3)
            app.search("报告 ext:txt", 1)
            app.search("regex:(", None)
            app.search("实时旧名", 0)
            old = nested / "实时旧名.txt"
            old.write_bytes(b"change")
            app.expect(1)
            old.rename(nested / "已改名.txt")
            app.expect(0)
            app.search("已改名", 1)
            app.search("删除样本", 0)
            doomed = nested / "删除样本.tmp"
            doomed.touch()
            app.expect(1)
            doomed.unlink()
            app.expect(0)
            app.search("", 4)

        check(db.stat().st_size > 0, "Missing snapshot")
        (root / "快照外.txt").touch()
        with launch(exe, db) as app:
            app.expect(4)
            check(any(s.startswith("快照") for s in app.status()), "Expected offline mode")
            app.search("已改名", 1)
            app.search("实时旧名", 0)
            app.search("ext:txt", 2)
            app.search("删除样本", 0)
            app.search("季度报告", 1)
            app.search("快照外", 0)
    print("GUI virtual list, type filters, query recovery, live changes and OSB restart passed")


if __name__ == "__main__":
    exercise(Path(sys.argv[1]).resolve(strict=True))
