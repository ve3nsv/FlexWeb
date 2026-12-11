"""A packet lost just before the sequence number wraps must not freeze the
LAN link (wfview 08df1b2b, ported).

icomUdpBase recorded the missing sequence numbers with a quint16 loop
counter running up to the packet that arrived. When that packet is 0xFFFF
the counter can never exceed it, so the loop never ended and held the
receive mutexes: the stream froze. On the audio stream a wrap comes about
every 22 minutes. Here the mock's CI-V stream starts at 0xFFF0 and loses
0xFFFE; the server must still be talking to the radio well past the wrap."""
import asyncio
import os
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_radio import MockIcomRadio  # noqa: E402

WFWEB_BIN = Path(__file__).resolve().parent.parent / "wfweb"


def _find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def test_loss_before_seq_wrap_does_not_freeze(tmp_path):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    loop = asyncio.new_event_loop()
    radio = MockIcomRadio()
    radio._civ_seq = 0xFFF0
    radio.civ_drop_seqs = {0xFFFE}
    loop.run_until_complete(radio.start())
    t = threading.Thread(target=loop.run_forever, daemon=True)
    t.start()

    home = str(tmp_path)
    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=f"{home}/.config", WFWEB_NO_TUI="1",
               WFWEB_CONFIG_DIR=home)
    logfile = tmp_path / "wfweb.log"
    outfile = open(tmp_path / "stdout.txt", "wb")
    web_port = _find_free_port()
    proc = subprocess.Popen(
        [str(WFWEB_BIN), "-p", str(web_port), "-l", str(logfile), "--lan", "127.0.0.1",
         "--lan-control", str(radio.control_port), "--lan-user", "testuser",
         "--lan-pass", "testpass", "--civ", "0x98"],
        stdout=outfile, stderr=subprocess.STDOUT, env=env)

    def evidence():
        text = ""
        for f in (logfile, tmp_path / "stdout.txt"):
            if f.exists():
                text += f"\n=== {f.name} ===\n" + f.read_text(errors="replace")[-5000:]
        exit_code = proc.poll()
        return f"(server {'exited ' + str(exit_code) if exit_code is not None else 'running'})" + text

    try:
        end = time.monotonic() + 30.0
        while time.monotonic() < end and not radio.civ_wrapped:
            time.sleep(0.2)
        assert radio.civ_wrapped, "the mock's CI-V sequence never reached the wrap " + evidence()
        # The 0xFFFF reply was handled (or the loop hung on it). Requests
        # must keep coming: a frozen receive thread stops the link.
        time.sleep(1.0)
        before = len(radio.civ_log)
        time.sleep(3.0)
        after = len(radio.civ_log)
        assert after > before + 5, (f"CI-V requests stopped after the wrap ({before} -> {after}) "
                                    + evidence())
        assert proc.poll() is None, "the server exited " + evidence()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        outfile.close()
        loop.call_soon_threadsafe(loop.stop)
        t.join(timeout=2)
