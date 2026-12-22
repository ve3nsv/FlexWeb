"""Runs tests/recorder_error_page.cjs: a recording that ends in an error
keeps what it captured. Skipped without playwright and its browser."""

import os
import shutil
import subprocess
from pathlib import Path

import pytest


def test_error_keeps_the_recording():
    node = shutil.which("node")
    if not node:
        pytest.skip("node is not installed")
    env = dict(os.environ)
    env.setdefault("NODE_PATH", subprocess.run(["npm", "root", "-g"], capture_output=True, text=True).stdout.strip())
    r = subprocess.run([node, str(Path(__file__).resolve().parent / "recorder_error_page.cjs")],
                       capture_output=True, text=True, timeout=90, env=env)
    if r.returncode == 3:
        pytest.skip(r.stdout.strip())
    assert r.returncode == 0, r.stdout + r.stderr[-3000:]
