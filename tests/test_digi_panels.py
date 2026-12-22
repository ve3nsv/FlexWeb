"""FT8 / FT4, JS8 and packet panels in a real browser (tests/digi_panels.mjs):
TX taken off when a panel closes or the dial moves, slot timing and compound
calls through the codec, logging, suspended audio, JS8's automatic transmissions
and speed changes. Skipped without node, Playwright, a Chromium or ft8ts."""

import shutil
import subprocess
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parent / "digi_panels.mjs"


@pytest.mark.parametrize("fork", ["web", "web-standalone"])
def test_digi_panels(fork):
    node = shutil.which("node")
    if not node or subprocess.run([node, str(SCRIPT), "--probe"], capture_output=True).returncode != 0:
        pytest.skip("node, Playwright, Chromium or ft8ts unavailable")
    result = subprocess.run([node, str(SCRIPT), fork], capture_output=True, text=True, timeout=300)
    assert result.returncode == 0, result.stdout[-6000:] + result.stderr[-3000:]
