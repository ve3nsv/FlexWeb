"""The Flex's link itself: a radio that stops answering, a link lost on the
air, an automatic address that changes, another MultiFlex station keying,
lost audio packets, the scope's span after a drag (audit 6.7 - 6.11).

Every test runs a wfweb of its own against tests/mock_flex_radio.py.
"""

from __future__ import annotations

import asyncio
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest
import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_flex_radio import MockFlexRadio, vita_header  # noqa: E402
from test_flex import WFWEB_BIN, _free_port, _wait  # noqa: E402
from test_web_login import _Reader, _ws, _ws_send  # noqa: E402

OTHER = 0x5B2E0C11


class Station:
    def __init__(self, tmp_path, host="127.0.0.1"):
        self.loop = asyncio.new_event_loop()
        self.radios = []
        self.radio = self.add_radio()
        threading.Thread(target=self.loop.run_forever, daemon=True).start()
        self.port = _free_port()
        self.rest = f"http://127.0.0.1:{self.port + 1}/api/v1/radio"
        self.log = tmp_path / "wfweb.log"
        env = dict(os.environ, HOME=str(tmp_path), XDG_CONFIG_HOME=f"{tmp_path}/.config", WFWEB_NO_TUI="1",
                   WFWEB_CONFIG_DIR=str(tmp_path))
        cmd = [str(WFWEB_BIN), "-p", str(self.port), "--manufacturer", "3", "--lan", host, "-l", str(self.log),
               "--lan-audio", str(self.radio.vita_port)]
        if host != "auto":
            cmd += ["--lan-control", str(self.radio.control_port)]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)

    def add_radio(self) -> MockFlexRadio:
        r = MockFlexRadio()
        if self.loop.is_running():
            asyncio.run_coroutine_threadsafe(r.start(), self.loop).result(5)
        else:
            self.loop.run_until_complete(r.start())
        self.radios.append(r)
        return r

    def call(self, fn, *a, **kw):
        self.loop.call_soon_threadsafe(lambda: fn(*a, **kw))

    def text(self) -> str:
        return self.log.read_text(errors="replace")

    def up(self, radio=None, timeout=25):
        r = radio or self.radio
        assert _wait(lambda: r.slice.get("in_use") == "1" and requests.get(f"{self.rest}/status", timeout=2)
                     .json().get("frequency"), timeout=timeout), self.text()[-3000:]

    def ws(self):
        st, sock, buf = _ws(self.port, None)
        assert " 101" in st, st
        return sock, _Reader(sock, buf)

    def close(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        self.loop.call_soon_threadsafe(self.loop.stop)


@pytest.fixture
def make(tmp_path):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    made = []

    def _make(**kw):
        made.append(Station(tmp_path, **kw))
        return made[-1]

    yield _make
    for s in made:
        s.close()


def _until(reader, pred, timeout=6.0):
    for t in reader.frames(timeout):
        m = json.loads(t)
        if pred(m):
            return m
    return None


def test_silent_radio_is_reconnected_and_unkeyed(make):
    """The radio stops answering while keyed, the TCP link stays: a few
    seconds of it are survived, more is a lost link - off the air
    everywhere, connected again, and xmit 0 before anything else."""
    s = make()
    s.up()
    r = s.radio
    r.dead = True
    time.sleep(4)
    r.dead = False
    time.sleep(1.5)
    assert len(r.find("client gui")) == 1, "a radio busy for 4 s was given up"

    sock, reader = s.ws()
    try:
        requests.put(f"{s.rest}/ptt", json={"transmitting": True}, timeout=5)
        assert _until(reader, lambda m: m.get("type") == "onAir" and m["value"]), s.text()[-2000:]
        r.dead = True
        off = _until(reader, lambda m: m.get("type") == "onAir" and not m["value"], timeout=14)
        assert off, "still on the air on a dead link"
        assert _wait(lambda: requests.get(f"{s.rest}/ptt", timeout=2).json().get("transmitting") is False, timeout=3)
        n = len(r.commands)
        r.dead = False
        assert _wait(lambda: len(r.find("client gui")) == 2, timeout=12), s.text()[-2000:]
        assert r.commands[n] == "xmit 0", r.commands[n:n + 5]
        time.sleep(1)
        assert "xmit 1" not in r.commands[n:], "the reconnect keyed the radio"
    finally:
        sock.close()


def test_link_dropped_on_air(make):
    s = make()
    s.up()
    sock, reader = s.ws()
    try:
        requests.put(f"{s.rest}/ptt", json={"transmitting": True}, timeout=5)
        assert _until(reader, lambda m: m.get("type") == "onAir" and m["value"])
        s.call(s.radio.drop_client)
        assert _until(reader, lambda m: m.get("type") == "onAir" and not m["value"], timeout=3), "on air sticks"
    finally:
        sock.close()


def test_other_station_is_not_ours(make):
    """MultiFlex: another client's transmission is not our own."""
    s = make()
    s.up()
    r = s.radio
    sock, reader = s.ws()
    try:
        s.call(r.status, f"interlock tx_client_handle=0x{OTHER:08X} state=TRANSMITTING source=SW")
        seen = []
        assert _until(reader, lambda m: seen.append(m.get("type")) or (m.get("type") == "otherTx" and m["value"]))
        time.sleep(0.3)
        assert requests.get(f"{s.rest}/ptt", timeout=2).json().get("transmitting") is False
        assert "onAir" not in seen
        s.call(r.status, "interlock tx_client_handle=0x00000000 state=READY source=")
        assert _until(reader, lambda m: seen.append(m.get("type")) or (m.get("type") == "otherTx" and not m["value"]))
        assert "onAir" not in seen
        # Our own handle is us.
        s.call(r.status, f"interlock tx_client_handle=0x{r.handle:08X} state=TRANSMITTING source=SW")
        assert _until(reader, lambda m: m.get("type") == "onAir" and m["value"])
        s.call(r.status, f"interlock tx_client_handle=0x{r.handle:08X} state=READY source=SW")
        assert _until(reader, lambda m: m.get("type") == "onAir" and not m["value"])
    finally:
        sock.close()


def _discovery(sock, port, serial):
    text = f"model=FLEX-6400 serial={serial} version=3.8.0.0 nickname=Test ip=127.0.0.1 port={port}".encode()
    text += b"\0" * (-len(text) % 4)
    sock.sendto(vita_header(3, 0x800, 0xFFFF, len(text) // 4, 0) + text, ("127.0.0.1", 4992))


def test_auto_address_follows_the_radio(make):
    """"auto": after a lost link the radio is looked for again, and only the
    same one is taken."""
    s = make(host="auto")
    air = {s.radio.control_port: "1111-1111"}
    run = [True]

    def announce():
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as u:
            while run[0]:
                for p, serial in list(air.items()):
                    _discovery(u, p, serial)
                time.sleep(0.3)

    t = threading.Thread(target=announce, daemon=True)
    t.start()
    try:
        s.up()
        other, moved = s.add_radio(), s.add_radio()
        air.clear()
        air[other.control_port] = "2222-2222"
        s.loop.call_soon_threadsafe(s.radio._server.close)      # nobody at the old address
        s.call(s.radio.drop_client)
        time.sleep(5)
        assert not other.commands, "took another radio"
        air[moved.control_port] = "1111-1111"
        s.up(moved, timeout=12)
        assert not other.commands
    finally:
        run[0] = False
        t.join(timeout=2)


def test_lost_audio_is_counted_and_filled(make):
    """Three packets (16 ms) lost now and then: the browser's audio keeps its
    length and has no steps in it."""
    s = make()
    s.up()
    r = s.radio
    sock, reader = s.ws()
    try:
        _ws_send(sock, {"cmd": "enableAudio", "value": True})
        r.drop_audio = {n + k for n in range(100, 100000, 50) for k in range(3)}
        pcm, t0, c0, rate = [], None, 0, 48000
        for op, p in reader.all(12.0):
            if op != 2 or len(p) <= 6 or p[0] != 0x02:
                continue
            now = time.monotonic()
            if t0 is None:
                t0 = now                    # let it settle
            if now - t0 < 1.0:
                c0 = r._audio_count
                continue
            rate = struct.unpack("<H", p[4:6])[0] * 1000
            pcm += struct.unpack(f"<{(len(p) - 6) // 2}h", p[6:6 + (len(p) - 6) // 2 * 2])
            if now - t0 > 9.0:
                break
        sent = (r._audio_count - c0)
        assert sent > 1000
        # The mock's last packet of each 50 ms tick is short: compare times.
        got = len(pcm) / rate
        assert got == pytest.approx(8.0, abs=0.2), (got, sent)
        assert max(abs(a - b) for a, b in zip(pcm, pcm[1:])) < 3000
        assert _wait(lambda: "audio-lost=" in s.text(), timeout=11), "losses not counted"
    finally:
        sock.close()


def _axis(reader, pred, timeout=5.0):
    span = None
    end = time.monotonic() + timeout
    for op, p in reader.all(timeout):
        if op == 2 and p[0] == 0x01 and len(p) > 12:
            lo, hi = struct.unpack("<ff", p[4:12])
            span = hi - lo
            if pred(span):
                return span
        if time.monotonic() > end:
            break
    return span


def test_axis_follows_the_dragged_span(make):
    s = make()
    s.up()
    r = s.radio
    sock, reader = s.ws()
    try:
        for hz in (180_000, 150_000, 100_000):
            _ws_send(sock, {"cmd": "flexDsp", "key": "panBandwidth", "index": 0, "value": hz})
        span = _axis(reader, lambda v: abs(v - 0.1) < 0.001)
        assert span == pytest.approx(0.1, abs=0.001), "the axis kept the old span"
        # (The axis moves at once; the radio reads the commands after it.)
        end = time.monotonic() + 5
        while float(r.pan_scale["bandwidth"]) != pytest.approx(0.1) and time.monotonic() < end:
            time.sleep(0.05)
        assert float(r.pan_scale["bandwidth"]) == pytest.approx(0.1)
        # One the radio refuses: the axis stays where the radio is.
        r.max_bw = 7.0
        _ws_send(sock, {"cmd": "flexDsp", "key": "panBandwidth", "index": 0, "value": 9_000_000})
        time.sleep(0.8)
        span = _axis(reader, lambda v: False, timeout=1.5)
        assert span == pytest.approx(0.1, abs=0.001), span
    finally:
        sock.close()
