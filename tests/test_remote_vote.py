"""The receiver vote in the server, against a mock FLEX and mock KiwiSDRs.

Members come and go without connecting the others afresh, AF 0 does not
start the vote over, CW and digital modes hold it, and what the vote changed
on the radio (AF) or held back (AGC) goes to that radio before its link is
closed - at DISCONNECT, at shutdown, or when it next connects.
"""

from __future__ import annotations

import asyncio
import base64
import hashlib
import json
import math
import os
import random
import signal
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest
import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_flex_radio import MockFlexRadio  # noqa: E402
from test_flex import _wait  # noqa: E402
from test_web_login import _Reader, _free_port, _ws, _ws_send  # noqa: E402

WFWEB_BIN = Path(__file__).resolve().parent.parent / "wfweb"


class MockKiwi:
    """Just enough of a KiwiSDR: /status, and a sound stream of noise."""

    def __init__(self):
        self.port = 0
        self.connections = 0
        self.paused = False            # the stream stops, the link stays up

    async def start(self):
        server = await asyncio.start_server(self._serve, "127.0.0.1", 0)
        self.port = server.sockets[0].getsockname()[1]

    async def _serve(self, r, w):
        try:
            head = await r.readuntil(b"\r\n\r\n")
            if b"upgrade: websocket" not in head.lower():
                body = b"status=active\noffline=no\nname=Mock\nusers=0\nusers_max=4\n"
                w.write(b"HTTP/1.1 200 OK\r\nServer: KiwiSDR\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % len(body) + body)
                await w.drain()
                w.close()
                return
            key = next(ln.split(b":", 1)[1].strip() for ln in head.split(b"\r\n")
                       if ln.lower().startswith(b"sec-websocket-key:"))
            accept = base64.b64encode(hashlib.sha1(key + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest())
            w.write(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    b"Sec-WebSocket-Accept: " + accept + b"\r\n\r\n")
            self.connections += 1
            drain = asyncio.ensure_future(self._drain(r))
            self._send(w, b"MSG badp=0")
            self._send(w, b"MSG audio_init=0 audio_rate=12000")
            t, n = time.monotonic(), 0
            while not drain.done():
                if self.paused:
                    await asyncio.sleep(0.02)
                    t, n = time.monotonic(), 0
                    continue
                pcm = struct.pack(">512h", *(random.randint(-800, 800) for _ in range(512)))
                self._send(w, b"SND\x00\x01\x00\x00\x00\x02\x9e" + pcm)
                await w.drain()
                n += 1
                await asyncio.sleep(max(0, t + n * 512 / 12000 - time.monotonic()))
        except (ConnectionError, asyncio.IncompleteReadError):
            pass
        finally:
            w.close()

    @staticmethod
    async def _drain(r):
        try:
            while await r.read(4096):
                pass
        except ConnectionError:
            pass

    @staticmethod
    def _send(w, data):
        head = bytes([0x82, len(data)]) if len(data) < 126 else b"\x82\x7e" + struct.pack(">H", len(data))
        w.write(head + data)


class Page:
    """A radio page's WebSocket: the last message of each type."""

    def __init__(self, port):
        status, self.sock, rest = _ws(port, None)
        assert " 101 " in status, status
        self.last, self.seen = {}, []
        self.audio = []                # (when, all zeros) per RX audio frame
        self.pcm = None                # a bytearray to collect it in
        self._stop = False
        reader = _Reader(self.sock, rest)

        def run():
            while not self._stop:
                try:
                    for op, data in reader.all(0.5):
                        if op == 2 and data[:1] == b"\x02":
                            self.audio.append((time.monotonic(), not any(data[6:])))
                            if self.pcm is not None:
                                self.pcm += data[6:]
                        if op != 1:
                            continue
                        msg = json.loads(data)
                        self.last[msg.get("type")] = msg
                        self.seen.append(msg)
                except (OSError, ValueError):
                    return
        self.thread = threading.Thread(target=run, daemon=True)
        self.thread.start()

    def send(self, **cmd):
        _ws_send(self.sock, cmd)

    def close(self):
        self._stop = True
        self.thread.join(timeout=3)
        self.sock.close()


class Bench:
    def __init__(self, tmp):
        self.loop = asyncio.new_event_loop()
        self.radio = MockFlexRadio()
        self.kiwis = [MockKiwi() for _ in range(3)]
        for x in (self.radio, *self.kiwis):
            self.loop.run_until_complete(x.start())
        self.thread = threading.Thread(target=self.loop.run_forever, daemon=True)
        self.thread.start()
        self.env = {**os.environ, "HOME": str(tmp), "WFWEB_CONFIG_DIR": str(tmp / "cfg"),
                    "XDG_CONFIG_HOME": str(tmp / "xdg"), "WFWEB_NO_TUI": "1"}
        self.log = tmp / "wfweb.log"
        self.proc = None

    def start(self, other=None):
        """other: a second radio profile (another mock)."""
        flags = ["--manufacturer", "3", "--lan", "127.0.0.1",
                 "--lan-control", str(self.radio.control_port), "--lan-audio", str(self.radio.vita_port)]
        if other:
            flags = ["--station", "off"]
            for name, r in (("One", self.radio), ("Two", other)):
                flags += ["--radio", f"name={name};type=flex;host=127.0.0.1;port={r.control_port};audioport={r.vita_port}"]
        self.port = _free_port()
        self.rest = f"http://127.0.0.1:{self.port + 1}/api/v1/radio"
        self.proc = subprocess.Popen(
            [str(WFWEB_BIN), "-p", str(self.port), "-l", str(self.log), *flags],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=self.env)
        assert _wait(lambda: requests.get(f"{self.rest}/info", timeout=2).status_code == 200, timeout=30), "wfweb did not start"
        self.page = Page(self.port)
        assert _wait(lambda: (requests.get(f"{self.rest}/status", timeout=2).json().get("frequency") or 0) > 0, timeout=30), \
            "wfweb did not connect"
        self.page.send(cmd="enableAudio", value=True)

    def stop(self, sig=signal.SIGTERM):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(sig)
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.proc = None

    def level(self):
        """The slice's audio level as last set."""
        sets = [c for c in self.radio.commands if "audio_level=" in c]
        return int(sets[-1].split("audio_level=")[1].split()[0]) if sets else None

    def af(self, percent):
        self.page.send(cmd="setAfGain", value=round(percent * 255 / 100))

    def vote(self, n=2):
        """AF 30 on the radio, then the radio and n receivers voting."""
        self.af(30)
        assert _wait(lambda: self.level() == 30, timeout=5), "AF did not reach the radio"
        time.sleep(0.5)
        have = [r["id"] for r in (self.page.last.get("remoteRx") or {}).get("list", [])]
        if not have:
            for k in self.kiwis:
                self.page.send(cmd="remoteRxAdd", url=f"http://127.0.0.1:{k.port}", kind="kiwi", name=f"K{k.port}")
            assert _wait(lambda: len(self.page.last.get("remoteRx", {}).get("list", [])) == 3, timeout=5)
            have = [r["id"] for r in self.page.last["remoteRx"]["list"]]
            for i in have[:n]:
                self.page.send(cmd="remoteVoteMember", id=i, on=True)
        self.ids = have
        self.page.send(cmd="remoteRxSelect", id="vote")
        assert _wait(lambda: len(self.members(live=True)) == n + 1, timeout=10), f"the vote did not start: {self.page.last.get('remoteVote')}"
        assert _wait(lambda: self.level() == 50, timeout=5), "the vote sets the radio's audio level itself"

    def members(self, live=False):
        return [m["id"] for m in self.page.last.get("remoteVote", {}).get("members", []) if m["live"] or not live]


@pytest.fixture
def bench(tmp_path):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    b = Bench(tmp_path)
    try:
        b.start()
        yield b
    finally:
        b.stop()
        b.loop.call_soon_threadsafe(b.loop.stop)
        b.thread.join(timeout=2)


def test_vote_runs_on(bench):
    """One vote through member changes, AF 0, CW, a digital mode and its end."""
    b = bench
    b.vote()
    k1, k2, k3 = b.kiwis
    assert (k1.connections, k2.connections, k3.connections) == (1, 1, 0)

    # A third one joins: the others stay connected.
    b.page.send(cmd="remoteVoteMember", id=b.ids[2], on=True)
    assert _wait(lambda: b.ids[2] in b.members(live=True), timeout=8), "the third receiver did not join"
    assert (k1.connections, k2.connections, k3.connections) == (1, 1, 1), "the other receivers were connected afresh"

    # One is removed from the list: the vote carries on.
    b.page.send(cmd="remoteRxRemove", id=b.ids[0])
    assert _wait(lambda: b.members() == ["radio", b.ids[1], b.ids[2]], timeout=5), b.members()
    time.sleep(0.5)
    assert b.page.last["remoteRx"]["selected"] == "vote", "removing one receiver ended the vote"
    assert (k2.connections, k3.connections) == (1, 1)

    # AF 0 is silence asked for, not a stuck vote.
    b.af(0)
    time.sleep(5)
    assert (k2.connections, k3.connections) == (1, 1), "AF 0 started the vote over"
    assert "starting it over" not in b.log.read_text(errors="replace")
    b.af(80)

    # CW and digital modes: one receiver is kept, and the page says so.
    hold = lambda: b.page.last["remoteVote"].get("hold")
    assert hold() is None
    b.page.send(cmd="setMode", value="CW")
    assert _wait(lambda: hold() == "cw", timeout=5)
    assert _wait(lambda: b.page.last["remoteVote"]["heard"] == "radio", timeout=5), b.page.last["remoteVote"]
    b.page.send(cmd="setMode", value="USB")
    assert _wait(lambda: hold() is None, timeout=5)
    b.page.send(cmd="remoteVoteHold", on=True)
    assert _wait(lambda: hold() == "digital", timeout=5)
    # A data mode hears the receiver kept as it came: the radio's tone (1 kHz
    # at a quarter of full scale) at its level and exact pitch, nothing added.
    assert _wait(lambda: b.page.last["remoteVote"]["heard"] == "radio", timeout=5), b.page.last["remoteVote"]
    time.sleep(1)
    b.page.pcm = bytearray()
    time.sleep(3)
    pcm, b.page.pcm = b.page.pcm, None
    assert 2.7 * 96000 < len(pcm) < 3.3 * 96000, len(pcm)
    x = struct.unpack("<%dh" % (len(pcm) // 2), pcm)[:96000]
    ref = [(math.cos(2 * math.pi * k / 48), math.sin(2 * math.pi * k / 48)) for k in range(48)]
    fit = lambda y: [2 / len(y) * sum(v * ref[k % 48][j] for k, v in enumerate(y)) for j in (0, 1)]
    c, s = fit(x)
    rest = math.sqrt(sum((v - c * ref[k % 48][0] - s * ref[k % 48][1]) ** 2 for k, v in enumerate(x)) / len(x))
    assert abs(math.hypot(c, s) / 8192 - 1) < 0.02 and rest < 20, (math.hypot(c, s), rest)
    b.page.send(cmd="remoteVoteHold", on=False)
    assert _wait(lambda: hold() is None, timeout=5)

    # MUTE ON TX lasts as long as the vote holds the audio back, not 300 ms.
    held = b.page.last["remoteVote"]["radioHoldMs"] / 1000
    assert held > 0.05
    b.page.send(cmd="setPTT", value=True)
    assert _wait(lambda: b.radio.transmitting, timeout=5, step=0.02)
    time.sleep(1)
    b.page.send(cmd="setPTT", value=False)
    assert _wait(lambda: not b.radio.transmitting, timeout=5, step=0.005)
    off = time.monotonic()
    time.sleep(2.5)
    sound = [t - off for t, zero in b.page.audio if t > off and not zero]
    assert sound and held + 0.22 < sound[0] < held + 1.0, f"heard again {sound[:1]} s after the unkey, held {held} s"

    # The end: the AF the radio had, not the vote's volume (80), and the AGC
    # asked for meanwhile.
    b.page.send(cmd="setAGC", value=3)
    time.sleep(0.5)
    n = len([c for c in b.radio.commands if "agc_mode=" in c])
    b.page.send(cmd="remoteRxSelect", id="")
    assert _wait(lambda: b.level() == 30, timeout=5), f"the radio got AF {b.level()} back, had 30"
    assert _wait(lambda: len([c for c in b.radio.commands if "agc_mode=" in c]) == n + 1, timeout=5)
    assert _wait(lambda: round(b.page.last["update"].get("afGain", 77) * 100 / 255) == 30 or
                 any(round(m.get("afGain", 0) * 100 / 255) == 30 for m in b.page.seen[-40:] if m.get("type") == "update"), timeout=3)


def test_log_says_who_went_quiet(bench):
    """Two receivers stop together for 3 s: one line for both, one when they
    are back, and that the cause is one they share."""
    b = bench
    b.vote()
    time.sleep(2)
    text = lambda: b.log.read_text(errors="replace")
    assert "no audio from" not in text()
    for k in b.kiwis[:2]:
        k.paused = True
    line = lambda what: [ln for ln in text().splitlines() if what in ln]
    assert _wait(lambda: line("vote - no audio from"), timeout=4), "the gap is not in the log"
    for k in b.kiwis[:2]:
        k.paused = False
    assert _wait(lambda: line("vote - back:"), timeout=8), "their return is not in the log"
    gone, back = line("vote - no audio from"), line("vote - back:")
    names = [f"K{k.port}" for k in b.kiwis[:2]]
    assert len(gone) == 1 and all(n in gone[0] for n in names), gone
    assert all(any(n in ln for ln in back) for n in names), back
    assert "at the same moment" in gone[0], "a shared gap is not named"


def test_given_back_before_disconnect(bench):
    b = bench
    b.vote()
    b.af(80)
    time.sleep(0.3)
    b.page.send(cmd="leaveSession")
    assert _wait(lambda: b.radio._writer is None, timeout=8), "DISCONNECT did not release the radio"
    assert b.level() == 30, f"released with the vote's audio level {b.level()}"


def test_given_back_at_shutdown_or_next_time(bench):
    b = bench
    b.vote()
    b.stop(signal.SIGTERM)
    assert b.level() == 30, f"shut down with the vote's audio level {b.level()}"

    # Killed while voting: given back when the radio is next connected.
    b.start()
    b.vote()
    b.stop(signal.SIGKILL)
    assert b.level() == 50
    time.sleep(1)
    b.start()
    assert _wait(lambda: b.level() == 30, timeout=10), "the radio was not given its AF back on the next connection"


def test_switching_radios_gives_back_first(bench):
    """The first radio gets its AF back, the second none of it."""
    b = bench
    b.stop()
    two = MockFlexRadio()
    asyncio.run_coroutine_threadsafe(two.start(), b.loop).result(5)
    b.start(other=two)
    b.vote()
    b.page.send(cmd="setAGC", value=1)
    b.af(80)
    time.sleep(0.3)
    b.page.send(cmd="selectRadio", index=1)
    assert _wait(lambda: two.find("slice create"), timeout=15), "did not switch"
    assert b.level() == 30, f"left with the vote's audio level {b.level()}"
    assert any("agc_mode=" in c for c in b.radio.commands), "the AGC asked for did not reach the radio it was for"
    time.sleep(3)
    assert not [c for c in two.commands if "audio_level=" in c or "agc_mode=" in c], "the first radio's values went to the second"


def test_level_set_after_release_and_reconnect(bench):
    """DISCONNECT, back on the same radio, AF untouched: the vote still sets
    the radio's audio level. The radio reports the same level as before, the
    cache says nothing about an unchanged value, and the vote waited for
    ever for it (1.0.329: the radio 9 dB under the receivers all evening)."""
    b = bench
    b.stop()
    two = MockFlexRadio()
    asyncio.run_coroutine_threadsafe(two.start(), b.loop).result(5)
    b.start(other=two)
    time.sleep(2)
    b.page.send(cmd="leaveSession")
    assert _wait(lambda: b.radio._writer is None, timeout=8), "DISCONNECT did not release the radio"
    time.sleep(1)
    b.page.close()
    b.page = Page(b.port)
    assert _wait(lambda: b.radio._writer is not None, timeout=15), "the radio was not connected again"
    time.sleep(3)
    b.page.send(cmd="enableAudio", value=True)
    seen = len(b.radio.commands)
    for k in b.kiwis:
        b.page.send(cmd="remoteRxAdd", url=f"http://127.0.0.1:{k.port}", kind="kiwi", name=f"K{k.port}")
    assert _wait(lambda: len(b.page.last.get("remoteRx", {}).get("list", [])) == 3, timeout=5)
    for r in b.page.last["remoteRx"]["list"][:2]:
        b.page.send(cmd="remoteVoteMember", id=r["id"], on=True)
    b.page.send(cmd="remoteRxSelect", id="vote")
    assert _wait(lambda: len(b.members(live=True)) == 3, timeout=10), "the vote did not start"
    assert _wait(lambda: any("audio_level=" in c for c in b.radio.commands[seen:]), timeout=8), \
        "the vote never set the radio's audio level"
