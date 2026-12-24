"""The TX level of every mode, as it reaches a (mock) Flex.

Data modes have one level of their own whatever MIC says: the slider is put
low, then high, and must not move them. Run with -s for the table.
"""
import math
import os
import shutil
import struct
import subprocess
import time
from pathlib import Path

import pytest
import requests

from test_flex import _wait, flex_session
from test_web_login import _ws, _ws_send

FM_FULL_SCALE_HZ = 5160.0       # DFM deviation of a full-scale signal, measured off the air


@pytest.fixture(scope="module")
def flex():
    yield from flex_session()


def _level(radio):
    """(peak, rms) in dBFS of what was sent, without the first and last 0.3 s."""
    x = []
    for p in list(radio.dax_tx):
        x += struct.unpack(f">{(len(p) - 28) // 4}f", p[28:])[::2]
    on = [i for i, v in enumerate(x) if abs(v) > 0.003]
    assert on, "nothing sent"
    x = x[on[0]:on[-1]]
    if len(x) > 24000:
        x = x[7200:-7200]
    db = lambda v: 20 * math.log10(v + 1e-9)
    return db(max(map(abs, x))), db(math.sqrt(sum(v * v for v in x) / len(x)))


def test_levels(flex):
    radio, rest = flex
    node = shutil.which("node")
    if not node:
        pytest.skip("node unavailable")
    web = int(rest.split(":")[2].split("/")[0]) - 1
    requests.put(f"{rest}/station", json={"callsign": "N0CALL", "grid": "AA00"}, timeout=5)
    _, sock, _ = _ws(web, None)
    got = {}
    say = lambda **k: _ws_send(sock, k)

    def mode(m):
        say(cmd="setMode", value=m)
        assert _wait(lambda: requests.get(f"{rest}/status", timeout=5).json()["mode"] == m, timeout=6), m

    def voice(secs=3.0, amp=9000):
        """A syllabic buzz for a voice, keyed as a browser keys."""
        radio.dax_tx.clear()
        say(cmd="setPTT", value=True)
        assert _wait(lambda: radio.transmitting, timeout=5)
        t0 = time.monotonic()
        for i in range(int(secs * 50)):
            pcm = [int(amp / 3 * sum(math.sin(2 * math.pi * 120 * k * (i * 960 + j) / 48000) / (1 + abs(k - 5)) for k in range(1, 12)))
                   for j in range(960)]
            _ws_send(sock, b"\x03\x00" + struct.pack("<HH", i & 0xffff, 0) + struct.pack("<960h", *pcm), 2)
            time.sleep(max(0, t0 + (i + 1) * 0.02 - time.monotonic()))
        say(cmd="setPTT", value=False)
        assert _wait(lambda: not radio.transmitting, timeout=6)
        return _level(radio)

    try:
        say(cmd="enableMic", value=True)
        for mic in (60, 255):
            say(cmd="setMicGain", value=mic, temp=True)
            r = got.setdefault(mic, {})
            for m in ("USB", "AM", "FM"):
                mode(m)
                r["voice " + m] = voice(1.2)
            mode("USB")
            for m in ("RADEV2", "RADE", "700D", "700E", "1600"):
                say(cmd="setFreeDV", enabled=True, mode=m)
                time.sleep(1.0)
                r["FreeDV " + m] = voice()
            say(cmd="setFreeDV", enabled=False)
            for m in ("ysf", "p25"):
                say(cmd="setYsf", enabled=True, mode=m, p25Id=3029999)
                time.sleep(1.0)
                r[m.upper()] = voice()
            say(cmd="setYsf", enabled=False, p25Id=0)
            say(cmd="packetEnable", value=True)
            for baud, m in ((300, "USB"), (1200, "FM"), (9600, "FM")):
                mode(m)
                say(cmd="packetSetMode", value=baud)
                time.sleep(0.6)
                radio.dax_tx.clear()
                say(cmd="packetTx", src="N0CALL", dst="TEST", info="level check " * (2 if baud == 300 else 12))
                assert _wait(lambda: radio.transmitting, timeout=5)
                assert _wait(lambda: not radio.transmitting, timeout=12)
                r[f"packet {baud} {m}"] = _level(radio)
            say(cmd="packetEnable", value=False)
            mode("USB")
            env = dict(os.environ)
            env.setdefault("NODE_PATH", subprocess.run(["npm", "root", "-g"], capture_output=True, text=True).stdout.strip())
            p = subprocess.Popen([node, str(Path(__file__).with_name("tx_levels_page.cjs")), f"https://127.0.0.1:{web}/"],
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env)
            for line in p.stdout:
                what, _, name = line.strip().partition(" ")
                if what == "SKIP":
                    p.kill()
                    pytest.skip("no browser for the page: " + name)
                assert what in ("ON", "OFF"), line + p.stdout.read()
                if what == "ON":
                    radio.dax_tx.clear()
                else:
                    assert _wait(lambda: not radio.transmitting, timeout=5), name
                    r[name] = _level(radio)
                p.stdin.write("\n"); p.stdin.flush()
            assert p.wait(timeout=10) == 0
    finally:
        say(cmd="setMicGain", value=191, temp=True)
        say(cmd="enableMic", value=False)
        sock.close()

    print("\n%-16s %22s %22s" % ("dBFS peak / rms", "MIC 24 %", "MIC 100 %"))
    for m in got[60]:
        a, b = got[60][m], got[255][m]
        dev = "  +-%.2f kHz" % (FM_FULL_SCALE_HZ / 1000 * 10 ** (b[0] / 20)) if m in ("YSF", "P25") or m.endswith(" FM") else ""
        print("%-16s %10.1f %10.1f %11.1f %10.1f%s" % (m, *a, *b, dev))
    for m in got[60]:
        if m.startswith("voice"):
            continue
        a, b = got[60][m], got[255][m]
        assert abs(a[1] - b[1]) < 0.5, f"{m} follows MIC: {a} {b}"
        assert b[0] < -0.5, f"{m} near clipping: {b}"
    for m in ("FT8", "FT4", "JS8", "SSTV", "digital TUNE", "packet 300 USB"):
        assert abs(got[255][m][0] + 2.0) < 0.4, (m, got[255][m])
    for m in got[60]:
        if m.startswith("FreeDV"):
            assert -4.5 < got[255][m][0] < -1.5, (m, got[255][m])
    for m in ("packet 1200 FM", "packet 9600 FM"):
        assert abs(got[255][m][0] - 20 * math.log10(3000 / FM_FULL_SCALE_HZ)) < 0.4, (m, got[255][m])
