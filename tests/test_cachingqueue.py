"""Builds and runs tests/cachingqueue_test.cpp (needs moc and Qt5)."""

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]


def test_cachingqueue(tmp_path):
    from test_remoterx import _moc
    moc = _moc()
    flags = subprocess.run(["pkg-config", "--cflags", "--libs", "Qt5Core", "Qt5Gui", "Qt5Network", "Qt5SerialPort", "Qt5Multimedia"],
                           capture_output=True, text=True)
    if not moc or not shutil.which("g++") or flags.returncode:
        pytest.skip("moc / g++ / Qt5 unavailable")
    out = tmp_path / "moc_cachingqueue.cpp"
    subprocess.run([moc, "-I", str(ROOT / "include"), str(ROOT / "include" / "cachingqueue.h"), "-o", str(out)], check=True)
    exe = tmp_path / "cachingqueue_test"
    subprocess.run(["g++", "-std=c++17", "-fPIC", "-I", str(ROOT / "include"), str(ROOT / "tests" / "cachingqueue_test.cpp"),
                    str(ROOT / "src" / "cachingqueue.cpp"), str(ROOT / "src" / "logcategories.cpp"), str(out), *flags.stdout.split(), "-o", str(exe)], check=True, cwd=ROOT)
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stdout + r.stderr[-2000:]
