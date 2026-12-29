"""The standalone voter end to end against two mock KiwiSDRs
(voter/tests/voter_test.cpp). Needs qmake, Qt5 WebSockets and Opus."""
import shutil
import subprocess
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent


def test_voter(tmp_path):
    qmake = shutil.which("qmake") or shutil.which("qmake-qt5")
    if not qmake:
        pytest.skip("qmake not found")
    subprocess.run([qmake, str(HERE / "voter_test.pro")], check=True, cwd=tmp_path)
    subprocess.run(["make", "-j4"], check=True, cwd=tmp_path, capture_output=True)
    r = subprocess.run([str(tmp_path / "voter_test")], capture_output=True, text=True, timeout=240)
    print(r.stdout)
    assert r.returncode == 0, r.stdout + r.stderr[-2000:]
