"""P25 Phase 1 receive (resources/ysf-src/p25_host.c, MODE > P25).

tests/p25_loop.c (plain gcc, no Qt) builds P25 calls, runs them through a
simulated FM channel and back through the receiver; the server test has the
mock Flex play such a call. The receiver was also checked against recordings
of real P25 transmissions, which are not in the repo."""
import json
import math
import re
import shutil
import struct
import subprocess
import time
from pathlib import Path

import pytest

from test_flex import _wait, flex_session

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "resources" / "ysf-src"
SOURCES = ["p25_host.c", "p25/p25_unit.c"]
SOURCES += ["fec/" + n + ".c" for n in ("bch63", "gf64", "rs63", "imbe_frame", "golay", "hamming")]
SOURCES += sorted(str(p.relative_to(SRC)) for p in (SRC / "mbe").glob("*.c"))


@pytest.fixture(scope="module")
def loop(tmp_path_factory):
    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        pytest.skip("no C compiler")
    exe = tmp_path_factory.mktemp("p25") / "p25_loop"
    r = subprocess.run([cc, "-std=gnu11", "-O2", "-Wall", "-I", str(SRC), str(ROOT / "tests" / "p25_loop.c"),
                        *[str(SRC / s) for s in SOURCES], "-lm", "-o", str(exe)], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-3000:]

    def run(args=""):
        r = subprocess.run([str(exe), *args.split()], capture_output=True, text=True, timeout=60)
        assert r.returncode == 0, r.stdout + r.stderr
        m = re.search(r"starts (\d+) updates \d+ ends (\d+) units (\d+) coasted (\d+) voice (\d+) of (\d+) polarity (-?\d+)", r.stdout)
        lvl = re.search(r"speech rms in (\d+) out (\d+)", r.stdout)
        calls = [dict(kv.split("=") for kv in line[5:].split()) for line in r.stdout.splitlines() if line.startswith("end: ")]
        return {"starts": int(m[1]), "ends": int(m[2]), "voice": int(m[5]), "of": int(m[6]), "pol": int(m[7]),
                "rms_in": int(lvl[1]), "rms_out": int(lvl[2]), "calls": calls, "out": r.stdout}
    return run


# Every voice frame of the call, header and IDs: at any level or offset,
# upside down, in noise, with the far clock off, and through the receive path
# that once closed the eye for YSF (the FLEX-6400's DFM audio).
@pytest.mark.parametrize("args,pol", [
    ("", 1), ("noise=1000", 1), ("offset=4000", 1), ("gain=0.1", 1), ("gain=-1", -1), ("ppm=20", 1), ("ppm=-50", 1),
    ("smear=1", 1), ("smear=1 gain=-1", -1), ("smear=1 noise=600", 1), ("calls=4 again=0.2 noise=100", 1),
    ("smear=1 calls=3 again=0.4", 1)])
def test_whole_calls(loop, args, pol):
    r = loop(args)
    assert r["voice"] == r["of"] and r["starts"] == r["ends"] == len(r["calls"]) and r["pol"] == pol, r["out"]
    for c in r["calls"]:
        assert (c["nac"], c["tg"], c["src"], c["enc"], c["late"], c["bad"]) == ("293", "4711", "3021234", "0", "0", "0"), r["out"]
    assert 0.75 * r["rms_in"] < r["rms_out"] < 1.25 * r["rms_in"], r["out"]


def test_weak_signal_and_fade(loop):
    r = loop("noise=2000")
    assert r["voice"] == r["of"] and int(r["calls"][0]["bad"]) < 45, r["out"]
    r = loop("fade=6000:900")
    assert r["starts"] == 1 and r["voice"] == r["of"] and int(r["calls"][0]["bad"]) < 12, r["out"]


def test_joined_mid_call(loop):
    c = loop("cut=9000")
    assert c["calls"][0]["late"] == "1" and c["calls"][0]["src"] == "3021234" and c["voice"] >= 36, c["out"]


def test_unit_call(loop):
    c = loop("unit=1")["calls"][0]
    assert (c["unit"], c["dst"], c["src"]) == ("1", "302123", "3021234"), c


# Joined in the middle too: nothing is played before the call is known to be clear.
@pytest.mark.parametrize("args", ["alg=81", "alg=81 cut=9000"])
def test_encrypted_is_not_played(loop, args):
    r = loop(args)
    assert r["voice"] == 0 and r["calls"][0]["enc"] == "1", r["out"]


def test_nac_squelch(loop):
    assert loop("rxnac=293")["voice"] == 90
    r = loop("rxnac=294")
    assert r["voice"] == 0 and r["calls"][0]["played"] == "0" and r["calls"][0]["nac"] == "293", r["out"]


def test_noise_and_tones_are_no_call(loop):
    assert loop("only=1 noise=3000 ldus=100")["starts"] == 0


# --- The server, with the mock Flex playing a call ----------------------------

@pytest.fixture(scope="module")
def flex():
    yield from flex_session()


def _up3(pcm):
    """8 kHz int16 -> 24 kHz +-1, windowed sinc."""
    half = 8
    taps = [[(math.sin(math.pi * (k + p / 3)) / (math.pi * (k + p / 3)) if k + p / 3 else 1.0)
             * (0.5 + 0.5 * math.cos(math.pi * (k + p / 3) / (half + 1))) for k in range(-half, half + 1)] for p in range(3)]
    x = [0] * half + [v / 32768 for v in pcm] + [0] * half
    return [sum(t * x[i + half - k] for k, t in zip(range(-half, half + 1), taps[p]))
            for i in range(len(pcm)) for p in range(3)]


def test_server_receives_p25(loop, flex, tmp_path):
    from test_web_login import _Reader, _ws, _ws_send
    radio, rest = flex
    raw = tmp_path / "air.raw"
    loop(f"calls=1 ldus=14 gain=-0.5 smear=1 out={raw}")
    data = raw.read_bytes()
    air = _up3(struct.unpack(f"<{len(data) // 2}h", data))

    port = int(rest.split(":")[2].split("/")[0]) - 1
    st, sock, buf = _ws(port, None)
    assert " 101" in st, st
    reader = _Reader(sock, buf)

    def status(secs, **want):
        for t in reader.frames(secs):
            m = json.loads(t)
            if m.get("type") == "ysfStatus" and all(m.get(k) == v for k, v in want.items()):
                return m
        return None

    try:
        _ws_send(sock, {"cmd": "enableAudio", "value": True})
        _ws_send(sock, {"cmd": "setYsf", "enabled": True, "mode": "p25", "p25Nac": "293"})
        assert status(8, enabled=True, mode="p25", p25Nac="293")
        assert _wait(lambda: "slice set 0 mode=DFM" in radio.commands, timeout=5), radio.commands[-20:]
        time.sleep(0.5)
        radio.rx_play.extend(air)

        calls, loud, inverted = [], 0, False
        for op, payload in reader.all(6.0):
            if op == 1:
                m = json.loads(payload)
                if m.get("type") == "ysfCall":
                    calls.append(m)
                    if m["event"] == "end":
                        break
                inverted |= m.get("type") == "ysfStatus" and m.get("rxPolarity") == "inverted"
            elif payload[:1] == b"\x02":
                pcm = struct.unpack(f"<{(len(payload) - 6) // 2}h", payload[6:len(payload) // 2 * 2])
                loud += sum(1 for v in pcm if abs(v) > 1000)
        assert [c["event"] for c in calls][:1] == ["start"] and calls[-1]["event"] == "end", calls
        c = calls[-1]
        assert (c["mode"], c["nac"], c["tg"], c["src"], c["played"], c["encrypted"]) == ("p25", "293", 4711, 3021234, True, False), c
        assert c["voice"] == 126 and c["bad"] == 0, c
        assert loud > 5000, f"no speech reached the browser ({loud})"
        assert inverted

        # Receive only: PTT does not key the radio.
        n = len(radio.commands)
        _ws_send(sock, {"cmd": "setPTT", "value": True})
        assert any(json.loads(t).get("reason") == "p25" for t in reader.frames(3.0) if '"ysfRefused"' in t)
        assert not [x for x in radio.commands[n:] if x.startswith("xmit 1")], radio.commands[n:]

        # Straight over to YSF, and off.
        _ws_send(sock, {"cmd": "setYsf", "enabled": True, "mode": "ysf"})
        assert status(5, enabled=True, mode="ysf")
    finally:
        _ws_send(sock, {"cmd": "setYsf", "enabled": False, "p25Nac": ""})
        off = status(5, enabled=False)
        sock.close()
    assert off and off["p25Nac"] == "", off
