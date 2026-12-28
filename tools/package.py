# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the Windows CLI and optional desktop from a clean source archive."""
from pathlib import Path
import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile
import zipfile


ROOT = Path(__file__).resolve().parents[1]
WX_ARCHIVE = "build-wx-deps/wxWidgets-3.4.0.7z"
NOTICES = (
    "BUILD.md", "LICENSE", "NOTICE.md", "THIRD_PARTY.md",
    "third_party/PCRE2-LICENCE.md", "third_party/EFSW-LICENSE.txt",
    "third_party/GCC-RUNTIME-EXCEPTION.txt", "third_party/MINGW-COPYING.txt",
    "third_party/WINPTHREADS-LICENSE.txt",
    "third_party/wx/wxWidgets-LICENCE.txt", "third_party/wx/wxWidgets-LGPL.txt",
    "third_party/wx/libpng-LICENSE.txt", "third_party/wx/zlib-LICENSE.txt",
    "third_party/wx/NanoSVG-LICENSE.txt",
)


def sources():
    yield from NOTICES
    yield from (
        "CMakeLists.txt", "third_party/CMakeLists.txt", "third_party/pcre2-10.50.tar.gz",
        "third_party/efsw-1.7.5.tar.gz", "bench/restore_probe.cpp", "bench/volume_replay.cpp",
        "tests/integration.py", "tests/posix_test.py", "tests/ntfs_live.py",
        "tests/features.py", "tools/package.py", "tools/build-wx.ps1", "tests/gui_windows.py",
        "bench/desktop_fixture.cpp", "bench/desktop_probe.cpp", "bench/desktop_run.py", "docs/ui.md",
        "bench/refresh_probe.cpp", "bench/scroll_probe.cpp", "bench/refresh_run.py",
        "bench/startup_probe.cpp", "bench/startup_run.py", "tests/startup_windows.py",
        "bench/multi_bench.cpp", "bench/service_run.py", "tests/service_gui.py",
        "tools/install-service.ps1", "docs/service.md",
        "src/desktop/CMakeLists.txt", "src/desktop/desktop.rc",
        "README.md", "docs/query.md", "docs/posix.md", "docs/benchmarks.md",
    )
    for path in sorted((ROOT / "src").rglob("*")):
        if path.suffix in (".hpp", ".cpp"):
            yield path.relative_to(ROOT).as_posix()
    for path in sorted((ROOT / "tests").glob("*_test.cpp")):
        yield path.relative_to(ROOT).as_posix()


def add(archive, name, path):
    if path.is_symlink() or not path.is_file() or not path.resolve().is_relative_to(ROOT):
        raise ValueError(f"Unexpected package entry: {name}")
    archive.write(path, name)


def run(*args):
    subprocess.run(args, check=True, cwd=ROOT)


def package(desktop, output=None):
    if sys.platform != "win32":
        raise SystemExit("The win64 distribution is built on Windows.")
    out = output.resolve() if output else ROOT / ("build-desktop" if desktop else "build-gpl") / "packages"
    out.mkdir(parents=True, exist_ok=output is None)
    if desktop:
        digest = hashlib.sha256((ROOT / WX_ARCHIVE).read_bytes()).hexdigest()
        if digest != "374190ddb662baaa8dfd186bff75b9d484641f307f9b8da72872cf50f5a4a433":
            raise ValueError("Unexpected wxWidgets archive, run tools/build-wx.ps1")
    with tempfile.TemporaryDirectory(prefix="verify-", dir=out) as tmp:
        stage = Path(tmp)
        version = re.search(r"project\(openSearch VERSION ([0-9.]+) ", (ROOT / "CMakeLists.txt").read_text("utf8"))[1]
        name = f"openSearch-{version}-dev" + ("-desktop" if desktop else "")
        src = stage / f"{name}-source.zip"
        binary = stage / f"{name}-win64.zip"
        with zipfile.ZipFile(src, "x", compression=zipfile.ZIP_DEFLATED) as archive:
            for member in sources():
                add(archive, member, ROOT / member)
            if desktop:
                add(archive, WX_ARCHIVE, ROOT / WX_ARCHIVE)
        source, build = stage / "source", stage / "build"
        with zipfile.ZipFile(src) as archive:
            archive.extractall(source)
        options = []
        if desktop:
            options = ["-DOPENSEARCH_GUI=ON", "-DwxWidgets_USE_STATIC=ON",
                       f"-DCMAKE_PREFIX_PATH={(ROOT / 'build-wx-deps/install').as_posix()}"]
        run("cmake", "-S", source, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
            "-DOPENSEARCH_REGEX=ON", "-DOPENSEARCH_TEST_LIVE_NTFS=OFF", *options)
        run("cmake", "--build", build, "--parallel", "8")
        run("ctest", "--test-dir", build, "--output-on-failure", "-j", "4")
        exe = build / "opensearch.exe"
        programs = [exe, build / "opensearch-service.exe"] + ([build / "opensearch-gui.exe"] if desktop else [])
        run(exe, "--version")
        with zipfile.ZipFile(binary, "x", compression=zipfile.ZIP_DEFLATED) as archive:
            for program in programs:
                add(archive, program.name, program)
            for member in NOTICES:
                add(archive, member, source / member)
            for member in ("tools/install-service.ps1", "docs/service.md"):
                add(archive, member, source / member)
            add(archive, src.name, src)
        manifest = stage / "SHA256SUMS.txt"
        manifest.write_text("".join(f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}\n"
                                    for p in (src, binary, *programs)), encoding="ascii")
        for path in (src, binary, *programs, manifest):
            os.replace(path, out / path.name)
        print((out / manifest.name).read_text("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--desktop", action="store_true")
    parser.add_argument("--output", type=Path, help="Write into a new directory, preserving prior builds")
    args = parser.parse_args()
    package(args.desktop, args.output)
