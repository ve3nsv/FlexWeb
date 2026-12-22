"""Builds and runs tests/freedvreporter_test.cpp (needs moc and Qt5)."""

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]


def test_freedvreporter(tmp_path):
    from test_remoterx import _moc
    moc = _moc()
    flags = subprocess.run(["pkg-config", "--cflags", "--libs", "Qt5Core", "Qt5Network", "Qt5WebSockets"],
                           capture_output=True, text=True)
    if not moc or not shutil.which("g++") or flags.returncode:
        pytest.skip("moc / g++ / Qt5 unavailable")
    mocs = []
    for h in ("freedvreporter", "spotreporter"):
        out = tmp_path / f"moc_{h}.cpp"
        subprocess.run([moc, "-I", str(ROOT / "include"), str(ROOT / "include" / f"{h}.h"), "-o", str(out)], check=True)
        mocs.append(str(out))
    exe = tmp_path / "freedvreporter_test"
    subprocess.run(["g++", "-std=c++17", "-fPIC", "-I", str(ROOT / "include"), str(ROOT / "tests/freedvreporter_test.cpp"),
                    str(ROOT / "src/freedvreporter.cpp"), str(ROOT / "src/logcategories.cpp"), *mocs,
                    *flags.stdout.split(), "-o", str(exe)], check=True, cwd=ROOT)
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stdout + r.stderr[-2000:]
