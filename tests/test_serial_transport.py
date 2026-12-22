"""Runs tests/serial_transport_sim.mjs: the Standalone build's Web Serial
transport against a fake port - read errors, unplugged on the air, close,
VFO B, TX audio output."""

import shutil
import subprocess
from pathlib import Path

import pytest


def test_serial_transport():
    node = shutil.which("node")
    if not node:
        pytest.skip("node is not installed")
    r = subprocess.run([node, str(Path(__file__).resolve().parent / "serial_transport_sim.mjs")],
                       capture_output=True, text=True, timeout=90)
    assert r.returncode == 0, r.stdout + r.stderr[-3000:]
