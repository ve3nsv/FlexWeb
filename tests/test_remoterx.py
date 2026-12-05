"""Punch list 103: the remote receiver client against mock KiwiSDR and
UberSDR servers on loopback (tests/remoterx_test.cpp).

Built here like the units in test_cpp_units.py, plus moc (RemoteRx is a
QObject), the vendored speex resampler and libopus.
"""

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]


def _moc():
    for m in ("/usr/lib/qt5/bin/moc", "/usr/lib/x86_64-linux-gnu/qt5/bin/moc", shutil.which("moc") or ""):
        if m and Path(m).exists():
            return m
    return None


def test_remoterx(tmp_path):
    moc = _moc()
    if not shutil.which("g++") or not shutil.which("gcc") or not shutil.which("pkg-config") or not moc:
        pytest.skip("compiler / pkg-config / moc unavailable")
    flags = subprocess.run(["pkg-config", "--cflags", "--libs", "Qt5Core", "Qt5Network", "Qt5WebSockets", "opus"],
                           capture_output=True, text=True)
    if flags.returncode:
        pytest.skip("Qt5 WebSockets / opus development packages unavailable")
    moc_cpp = tmp_path / "moc_remoterx.cpp"
    subprocess.run([moc, str(ROOT / "include/remoterx.h"), "-o", str(moc_cpp)], check=True)
    resample_o = tmp_path / "resample.o"
    subprocess.run(["gcc", "-c", "-O2", "-DOUTSIDE_SPEEX", "-DRANDOM_PREFIX=wf", "-DFLOATING_POINT",
                    str(ROOT / "src/audio/resampler/resample.c"), "-o", str(resample_o)], check=True)
    exe = tmp_path / "remoterx_test"
    subprocess.run([
        "g++", "-std=c++17", "-fPIC", "-DOUTSIDE_SPEEX", "-DRANDOM_PREFIX=wf",
        "-I", str(ROOT / "include"), "-I", str(ROOT / "src"), "-I", str(ROOT / "src/audio"),
        str(ROOT / "tests/remoterx_test.cpp"), str(ROOT / "src/remoterx.cpp"),
        str(ROOT / "src/remoterxprotocol.cpp"), str(ROOT / "src/logcategories.cpp"),
        str(moc_cpp), str(resample_o), *flags.stdout.split(), "-o", str(exe),
    ], check=True, cwd=ROOT)
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120,
                       env={"QT_QPA_PLATFORM": "offscreen", "PATH": "/usr/bin:/bin"})
    print(r.stdout)
    assert r.returncode == 0, r.stdout + r.stderr
