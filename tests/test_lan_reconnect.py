"""The Icom LAN link comes back by itself (audit 6.1 / 6.5) and never leaves
the radio keyed (audit 1.16), and a damaged CI-V frame costs only itself
(audit 6.6). A server of its own per test, against mock_radio.py."""
import asyncio
import os
import random
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest
import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_radio import MockIcomRadio  # noqa: E402

WFWEB_BIN = Path(__file__).resolve().parent.parent / "wfweb"


def _wait(pred, timeout, step=0.1):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            v = pred()
            if v:
                return v
        except (requests.RequestException, ValueError):
            pass
        time.sleep(step)
    return None


class Station:
    def __init__(self, tmp_path):
        self.loop = asyncio.new_event_loop()
        self.radio = MockIcomRadio()
        self.loop.run_until_complete(self.radio.start())
        self.thread = threading.Thread(target=self.loop.run_forever, daemon=True)
        self.thread.start()
        from test_web_login import _free_port
        port = _free_port()
        self.rest = f"http://127.0.0.1:{port + 1}/api/v1/radio"
        self.log = tmp_path / "wfweb.log"
        env = dict(os.environ, HOME=str(tmp_path), XDG_CONFIG_HOME=f"{tmp_path}/.config", WFWEB_NO_TUI="1",
                   WFWEB_CONFIG_DIR=str(tmp_path))
        self.proc = subprocess.Popen(
            [str(WFWEB_BIN), "-p", str(port), "-l", str(self.log), "--lan", "127.0.0.1",
             "--lan-control", str(self.radio.control_port), "--lan-user", "testuser",
             "--lan-pass", "testpass", "--civ", "0x98"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)

    def call(self, fn, *a):
        self.loop.call_soon_threadsafe(fn, *a)

    def freq(self):
        return requests.get(f"{self.rest}/frequency", timeout=2).json().get("hz")

    def ptt(self, on):
        assert requests.put(f"{self.rest}/ptt", json={"transmitting": on}, timeout=5).status_code == 202

    def text(self):
        return self.log.read_text(errors="replace")[-6000:] if self.log.exists() else ""

    def count(self, what):
        return sum(1 for _, e in self.radio.events if e == what)

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.loop.call_soon_threadsafe(self.loop.stop)
        self.thread.join(timeout=2)


@pytest.fixture
def station(tmp_path):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    s = Station(tmp_path)
    try:
        assert _wait(lambda: s.freq() == 14_074_000, 30), s.text()
        yield s
    finally:
        s.stop()


def test_dead_link_reconnects_and_unkeys(station):
    """The radio goes away while keyed and restarts: FlexWeb says so after
    ~10 s, logs in once, and the first CI-V set it sends is PTT off."""
    r = station.radio
    station.ptt(True)
    assert _wait(lambda: r.ptt, 5), station.text()
    r.dead = True
    logins = r.logins
    # The page is told the transmission is over, though the radio cannot say so.
    assert _wait(lambda: "link to 127.0.0.1 lost" in station.text(), 16), station.text()
    assert _wait(lambda: not requests.get(f"{station.rest}/ptt", timeout=2).json().get("transmitting"), 3)
    time.sleep(3)
    r.ptt_log.clear()
    r.restart()
    r.ptt = True                    # worst case: it is still on the air
    r.set_frequency(7_100_000)
    t0 = len(r.civ_log)
    assert _wait(lambda: r.ptt_log, 15), station.text()
    first_set = next(f for f in r.civ_log[t0:] if len(f) > 6 and f[4] == 0x1C and len(f) == 8)
    assert first_set[6] == 0 and r.civ_log[t0] == first_set, "PTT off is the first frame"
    assert _wait(lambda: station.freq() == 7_100_000, 10), station.text()
    time.sleep(2)
    assert r.logins == logins + 1, station.text()
    assert not any(on for _, on in r.ptt_log), "a reconnect never keys"
    assert not r.ptt


def test_short_silence_keeps_the_link(station):
    r = station.radio
    r.dead = True
    time.sleep(6)
    r.dead = False
    r.set_frequency(7_050_000)
    assert _wait(lambda: station.freq() == 7_050_000, 8), station.text()
    assert r.logins == 1 and "lost" not in station.text()


def test_login_without_streams_is_retried_slowly(station):
    """The radio takes the login but opens nothing (it still holds the lost
    session): one login every ~30 s and more, each logged out before the next."""
    r = station.radio
    r.withhold_status = True
    station.call(r.refuse_token)
    assert _wait(lambda: r.logins == 2, 10), station.text()
    assert _wait(lambda: r.logins == 3, 45), station.text()
    t = [at for at, e in r.events if e == "login"]
    assert t[2] - t[1] > 29
    between = [e for at, e in r.events if t[1] < at < t[2]]
    assert "token removed" in between and "disconnect" in between
    r.withhold_status = False
    r.set_frequency(7_080_000)
    assert _wait(lambda: station.freq() == 7_080_000, 45), station.text()


def test_token_refused(station):
    """One CI-V stream afterwards, not two: logged out, then one new login."""
    r = station.radio
    streams = set(r.civ_clients)
    station.call(r.refuse_token)
    assert _wait(lambda: len(r.civ_clients) == 2, 10), station.text()
    assert station.count("token removed") == 1 and station.count("disconnect") >= 1
    assert r.logins == 2 and len(streams) == 1
    # The first stream is closed: only the new one still sends.
    r.civ_clients.clear()
    r.set_frequency(7_070_000)
    assert _wait(lambda: station.freq() == 7_070_000, 8), station.text()
    assert "refused the token renewal" in station.text()


def test_close_while_keyed_unkeys_first(station):
    r = station.radio
    station.ptt(True)
    assert _wait(lambda: r.ptt, 5)
    r.events.clear()
    station.proc.terminate()
    station.proc.wait(timeout=10)
    assert not r.ptt, station.text()
    out = next((t for t, e in r.events if e in ("token removed", "disconnect")), None)
    assert out is not None and r.ptt_log[-1][0] < out, "PTT off goes out before the logout"


def test_close_while_receiving_sends_no_ptt(station):
    station.ptt(False)              # known to be receiving
    time.sleep(3)
    n = len(station.radio.ptt_log)
    station.proc.terminate()
    station.proc.wait(timeout=10)
    assert len(station.radio.ptt_log) == n


def test_damaged_frames(station):
    r = station.radio
    good = lambda hz: bytes.fromhex("fefe009800") + bytes(  # noqa: E731
        ((hz // 10 ** (2 * i + 1)) % 10) << 4 | (hz // 10 ** (2 * i)) % 10 for i in range(5)) + b"\xfd"
    r.mute_freq = True              # only the frames sent here say a frequency
    for hz, damaged in ((7_010_000, good(7_010_000)[1:]),                       # one FE lost
                        (7_020_000, b"\x12\x34\xfd" + good(7_020_000)),         # rubbish in front
                        (7_030_000, b"\xfe\xfe\xfd\xfe\xfd\xfd" + good(7_030_000)),
                        (7_040_000, b"\x55\xaa" + good(7_040_000))):
        station.call(r.send_civ, damaged)
        assert _wait(lambda: station.freq() == hz, 5), station.text()
    # Fuzz: cut, garbled and random frames of every command the rig uses.
    rnd = random.Random(6)
    cmds = [b"\x00", b"\x01", b"\x03", b"\x04", b"\x0f", b"\x11", b"\x12", b"\x14\x01", b"\x14\x0a", b"\x15\x02",
            b"\x15\x12", b"\x16\x02", b"\x19\x00", b"\x1a\x00", b"\x1a\x01", b"\x1a\x03", b"\x1a\x05", b"\x1b\x00",
            b"\x1c\x00", b"\x21\x00", b"\x25", b"\x26", b"\x27\x00", b"\x27\x14", b"\x27\x15", b"\x27\x19",
            b"\x29", b"\x29\x00", b"\x29\x00\x25", b"\x29\x01\x27\x00", b"\xfa", b"\xfb", b""]

    def burst():
        for _ in range(200):
            body = rnd.choice(cmds) + bytes(rnd.randrange(256) for _ in range(rnd.choice((0, 0, 1, 2, 3, 5, 12, 60, 300))))
            f = rnd.choice((b"\xfe\xfe", b"\xfe", b"", b"\xfe\xfe\xfe")) + rnd.choice((b"\xe1\x98", b"\x00\x98", b"\xe0")) + body
            r.send_civ(f + rnd.choice((b"\xfd", b"", b"\xfd\xfd")))
    for _ in range(30):
        station.call(burst)
        time.sleep(0.1)
    assert station.proc.poll() is None, station.text()
    r.mute_freq = False
    r.set_frequency(14_250_000)
    assert _wait(lambda: station.freq() == 14_250_000, 15), station.text()
