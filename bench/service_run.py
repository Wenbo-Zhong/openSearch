# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure the Windows service on two controlled filesystem roots. No SCM install."""
import ctypes as ct
from pathlib import Path
import os
import sys
import time
import uuid
import json
import tempfile
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tests"))
from service_gui import gui, console
from gui_windows import check, WM_SETTEXT, LVM_GETITEMCOUNT, visible


def report(key, values):
    xs = sorted(values)
    n = len(xs)
    print(json.dumps(dict(metric=key, n=n, p50_ms=round(xs[(n-1)//2],3),
                          p95_ms=round(xs[(95*n-1)//100],3), max_ms=round(xs[-1],3))),flush=True)


def wait(app, count, start):
    while time.perf_counter() - start < 12:
        if (app.message(app.table,LVM_GETITEMCOUNT)==count and
                bool(visible(app.table))==bool(count) and
                any(s.startswith(f"{count:,} 个结果") for s in app.status())):
            return 1000 * (time.perf_counter()-start)
        time.sleep(.002)
    raise RuntimeError(f"No updated list with {count} results")


def run(build, first_parent, second_parent):
    client=build/"opensearch-gui.exe"
    server=build/"opensearch-service.exe"
    env=dict(os.environ,OPEN_SEARCH_TEST_PIPE=uuid.uuid4().hex)
    with tempfile.TemporaryDirectory(prefix="os-test-",dir=first_parent) as a, \
         tempfile.TemporaryDirectory(prefix="os-test-",dir=second_parent) as b:
        roots = [Path(a)/"first", Path(b)/"second"]
        db=Path(b)/"index"
        db.mkdir()
        for root in roots:
            root.mkdir()
            for i in range(300):
                (root/f"共同文档-{i:04d}.txt").touch()
        print(json.dumps(dict(volumes=[p.drive for p in roots],files=600)), flush=True)
        for restart in (False,True):
            start=time.perf_counter()
            with console(server,db,roots,env):
                report("reopen_ready" if restart else "build_ready", [1000*(time.perf_counter()-start)])
                if restart:
                    break
                stats=subprocess.check_output([server,"--bench","ext:txt"],env=env)
                check(b"total 600 page 128" in stats, "Incorrect query total")
                print(stats.decode("utf8").splitlines()[-1],flush=True)
                start=time.perf_counter()
                with gui(client,db,env) as app:
                    report("gui_launch_to_rows",[wait(app,600,start)])
                    check(any(s.startswith("全部磁盘") for s in app.status()), "No service label")
                    times=[]
                    for text,count in [("path:second",300),("文档-0239",2),
                                       ("path:first 文档-0100",1),("ext:txt",600)]*6:
                        data=ct.create_unicode_buffer(text)
                        t=time.perf_counter()
                        app.message(app.entry,WM_SETTEXT,0,ct.addressof(data))
                        times.append(wait(app,count,t))
                    report("gui_query_to_rows",times)
                    changes=[]
                    for i in range(6):
                        item=roots[i%2]/"inserted.txt"
                        item.touch()
                        changes.append(wait(app,601,time.perf_counter()))
                        item.unlink()
                        changes.append(wait(app,600,time.perf_counter()))
                    report("gui_change_to_rows",changes)


if __name__=="__main__":
    if len(sys.argv)!=4:
        sys.exit("service_run.py BUILD FIRST_EXISTING_TEMP_PARENT SECOND_EXISTING_TEMP_PARENT")
    run(*(Path(p).resolve(strict=True) for p in sys.argv[1:]))
