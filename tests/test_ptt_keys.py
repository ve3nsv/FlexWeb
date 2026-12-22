"""The transmit keys of both pages (tests/ptt_keys_page.js) in a headless
Chromium. Skipped where node or playwright is not installed."""
import shutil
import subprocess
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent


@pytest.mark.parametrize("page", ["web", "web-standalone"])
def test_ptt_keys(page):
    if not shutil.which("node") or subprocess.run(
            ["node", "-e", "require('playwright')"], cwd=HERE, capture_output=True).returncode:
        pytest.skip("node with playwright is not installed")
    r = subprocess.run(["node", "ptt_keys_page.js", page], cwd=HERE, capture_output=True, text=True, timeout=90)
    assert r.returncode == 0, r.stdout + r.stderr
