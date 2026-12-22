"""YSF digital voice, the C station in resources/ysf-src (punch list 100).

Built with plain gcc (no Qt): tests/ysf_loop.c sends VW speech through the
TX path into a simulated FM channel and back through the receiver;
tests/ysf_dn.c builds DN / V/D-1 frames with random AMBE+2 voice and checks
the receiver and its DG-ID squelch. The real-signal check (a Yaesu DN over,
decoded first try) is in docs/PUNCHLIST.md item 100; its recording is not in
the repo."""
import json
import os
import re
import shutil
import subprocess
import time
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
YSF = ROOT / "resources" / "ysf-src"

# The same C sources wfweb.pro builds (YSF block).
SOURCES = (["ysf_host.c"]
           + sorted(str(p.relative_to(YSF)) for p in (YSF / "ysf").glob("*.c"))
           + sorted(str(p.relative_to(YSF)) for p in (YSF / "fec").glob("*.c"))
           + ["dmr/ambe/ambeFec.c"]
           + sorted(str(p.relative_to(YSF)) for p in (YSF / "mbe").glob("*.c"))
           + ["mbelib/" + n for n in ("mbelib.c", "ambe3600x2450.c", "ecc.c",
                                      "imbe7200x4400.c", "imbe7100x4400.c", "ambe3600x2400.c")])


def _build(tmp_path, name):
    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        pytest.skip("no C compiler")
    exe = tmp_path / name
    cmd = [cc, "-std=gnu11", "-O2", "-I", str(YSF), "-I", str(YSF / "fec"), "-I", str(YSF / "ysf"),
           "-I", str(YSF / "mbelib"), str(ROOT / "tests" / f"{name}.c")]
    cmd += [str(YSF / s) for s in SOURCES] + ["-lm", "-o", str(exe)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-3000:]
    return exe


@pytest.fixture(scope="module")
def bins(tmp_path_factory):
    d = tmp_path_factory.mktemp("ysf")
    return {"loop": _build(d, "ysf_loop"), "dn": _build(d, "ysf_dn")}


def _run(exe, *args):
    r = subprocess.run([str(exe), *map(str, args)], capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, r.stdout + r.stderr
    return r.stdout


def _loop(out):
    m = re.search(r"rx frames (\d+) fich_fail (\d+) .*?speech (\d+) samples .*?src=(\S*) dest=(\S*)", out)
    lvl = re.search(r"speech rms in (\d+) out (\d+)", out)
    end = re.search(r"call end: .* frames=(\d+) voice=(\d+) bad=(\d+) late=(\d)", out)
    assert m and lvl and end, out
    return {"frames": int(m[1]), "fich_fail": int(m[2]), "speech": int(m[3]), "src": m[4],
            "rms_in": int(lvl[1]), "rms_out": int(lvl[2]), "voice": int(end[2]), "late": int(end[4])}


@pytest.mark.parametrize("args", [(), (1500,), (3000,), (0, 4000), (0, 0, 0.3), (1500, 0, 1, 20)],
                         ids=["clean", "noise1500", "noise3000", "offset4000", "level0.3", "noise-before"])
def test_vw_loopback(bins, args):
    r = _loop(_run(bins["loop"], *args))
    assert r["src"] == "VE3NSV", r
    assert r["frames"] >= 32 and r["fich_fail"] == 0, r
    assert r["voice"] >= 150, r
    assert r["late"] == 0, f"header not recovered: {r}"
    # the IMBE round trip keeps the speech level (within 25 %)
    assert 0.75 * r["rms_in"] <= r["rms_out"] <= 1.25 * r["rms_in"], r


def _polarity(out):
    m = re.search(r"rx polarity (-?\d+)", out)
    assert m, out
    return int(m[1])


# The FLEX-6400's DFM audio (through a 2 m transverter) came out inverted:
# the receiver finds the polarity on the frame syncs (two in a row inverted),
# and a transmitter inverts its own audio for such a radio.
@pytest.mark.parametrize("args,env,late,pol", [
    ((0, 0, -1), {}, 1, -1),                                  # found on the air: the header is two frames back
    ((1500, 0, -1), {}, 1, -1),
    ((0, 4000, -0.3), {}, 1, -1),
    ((0, 0, -1), {"YSF_LOOP_RX_POL": "-1"}, 0, -1),           # known from before: nothing lost
    ((0, 0, 1), {"YSF_LOOP_TX_INVERT": "1"}, 1, -1),          # transmitted inverted, received upright
    ((0, 0, -1), {"YSF_LOOP_TX_INVERT": "1"}, 0, 1),          # inverted twice: upright
], ids=["rx-inverted", "rx-inverted-noise", "rx-inverted-offset-level", "rx-polarity-known",
        "tx-invert", "tx-invert-rx-inverted"])
def test_polarity(bins, args, env, late, pol):
    r = subprocess.run([str(bins["loop"]), *map(str, args)], capture_output=True, text=True, timeout=120,
                       env={**os.environ, **env})
    assert r.returncode == 0, r.stdout + r.stderr
    d = _loop(r.stdout)
    assert d["src"] == "VE3NSV", d
    assert d["frames"] >= 30 and d["fich_fail"] == 0, d
    assert d["voice"] >= 145, d
    assert d["late"] == late, d
    assert _polarity(r.stdout) == pol, r.stdout


# A receive path that is not flat in phase (YSF_LOOP_CHANNEL=smear: a low
# shelf and an all-pass near the band edge) closes the eye; the equalizer in
# ysf_modem.c learns it on the frame syncs. Before it, nothing decoded here.
@pytest.mark.parametrize("args", [(0, 0, 1), (0, 0, -1), (1000, 0, 1), (0, 0, 0.3)],
                         ids=["smear", "smear-inverted", "smear-noise", "smear-level0.3"])
def test_equalizer(bins, args):
    r = subprocess.run([str(bins["loop"]), *map(str, args)], capture_output=True, text=True, timeout=120,
                       env={**os.environ, "YSF_LOOP_CHANNEL": "smear"})
    assert r.returncode == 0, r.stdout + r.stderr
    d = _loop(r.stdout)
    assert d["src"] == "VE3NSV", d
    assert d["frames"] >= 24 and d["fich_fail"] == 0, d
    assert d["voice"] >= 110, d


# A second transmission at another level after loud open-squelch noise (the
# user's SDR: a narrow over after a wide one). The equalizer's levels must
# not stay where the noise or the first over left them.
@pytest.mark.parametrize("again,channel", [(0.5, ""), (2.0, ""), (0.5, "smear")],
                         ids=["narrow-after-wide", "wide-after-narrow", "narrow-after-wide-smear"])
def test_level_change(bins, again, channel):
    env = {**os.environ, "YSF_LOOP_AGAIN": str(again)}
    if channel:
        env["YSF_LOOP_CHANNEL"] = channel
    r = subprocess.run([str(bins["loop"])], capture_output=True, text=True, timeout=120, env=env)
    assert r.returncode == 0, r.stdout + r.stderr
    m = re.search(r"rx frames (\d+) fich_fail (\d+) starts \d+ updates \d+ ends (\d+)", r.stdout)
    assert m, r.stdout
    frames, fails, ends = int(m[1]), int(m[2]), int(m[3])
    assert ends == 2, r.stdout
    assert frames >= (58 if channel else 62) and fails <= 1, r.stdout


@pytest.mark.parametrize("dt,frames", [(2, 20), (0, 11)], ids=["DN", "V/D-1"])
def test_dn_receive(bins, dt, frames):
    out = _run(bins["dn"], dt)
    m = re.search(r"end: src=(\S+) dest=\S+ down=(\S+) dt=(\d) dg=(\d+) frames=(\d+) voice=(\d+) late=(\d) played=(\d)", out)
    assert m, out
    assert (m[1], m[2], int(m[3])) == ("VA3XYZ", "VE3RPT", dt), out
    assert int(m[5]) == frames and int(m[6]) > 0 and m[7] == "0" and m[8] == "1", out


@pytest.mark.parametrize("tx,rx,played", [(33, 33, 1), (33, 0, 1), (33, 44, 0)],
                         ids=["same-dgid", "rx-open", "other-dgid"])
def test_dgid_squelch(bins, tx, rx, played):
    out = _run(bins["dn"], 2, tx, rx)
    m = re.search(r"dg=(\d+) frames=\d+ voice=(\d+) late=\d played=(\d)", out)
    assert m and int(m[1]) == tx and int(m[3]) == played, out
    assert (int(m[2]) > 0) == bool(played), out


# --- The server (wfweb + the mock IC-7610) ------------------------------------

def _ysf_status(reader, secs, want=None):
    """The last ysfStatus within secs (the first matching `want`, if given)."""
    last = None
    for text in reader.frames(secs):
        m = json.loads(text)
        st = m if m.get("type") == "ysfStatus" else m.get("ysf") if m.get("type") == "rigInfo" else None
        if st is not None:
            last = st
            if want and all(st.get(k) == v for k, v in want.items()):
                return st
    return last


def test_server_ysf_on_off(wfweb_instance, mock_radio):
    from test_web_login import _Reader, _ws, _ws_send
    _, web_port = wfweb_instance
    st, sock, buf = _ws(web_port, None)
    assert " 101" in st, st
    reader = _Reader(sock, buf)
    try:
        _ws_send(sock, {"cmd": "getYsf"})
        s = _ysf_status(reader, 5.0)
        assert s and s.get("available"), f"YSF not available: {s}"

        start = len(mock_radio.civ_log)
        _ws_send(sock, {"cmd": "setYsf", "enabled": True, "txDgid": 12, "rxDgid": 0,
                        "narrow": True, "dest": "va3xyz"})
        s = _ysf_status(reader, 5.0, {"enabled": True})
        assert s and s["enabled"], s
        assert (s["txDgid"], s["narrow"], s["dest"]) == (12, True, "VA3XYZ"), s
        assert "level" not in s, s                # the TX level is fixed
        # The mock sits in USB: YSF takes the radio to FM (05), as 26 or 06.
        time.sleep(1.0)
        fm = [bytes(f) for f in mock_radio.civ_log[start:]
              if (len(f) >= 7 and f[4] == 0x26 and f[6] == 0x05) or (len(f) >= 6 and f[4] == 0x06 and f[5] == 0x05)]
        assert fm, "YSF on did not set FM"

        # Without a station callsign YSF must not key (YSF identifies every over).
        if not s.get("callsign"):
            _ws_send(sock, {"cmd": "setPTT", "value": True})
            refused = any(json.loads(t).get("type") == "ysfRefused" for t in reader.frames(3.0))
            assert refused, "PTT keyed YSF without a station callsign"
    finally:
        _ws_send(sock, {"cmd": "setPTT", "value": False})
        _ws_send(sock, {"cmd": "setYsf", "enabled": False})
        s = _ysf_status(reader, 5.0, {"enabled": False})
        sock.close()
    assert s and not s["enabled"], s


def test_unkey_waits_for_the_lan_buffer(tmp_path):
    """Audit 4.6: a LAN Icom plays our audio a buffer (150 ms) behind; the
    unkey after the terminator leaves the time for it."""
    from test_lan_reconnect import WFWEB_BIN, Station, _wait
    from test_web_login import _Reader, _ws, _ws_send
    if not WFWEB_BIN.exists():
        pytest.skip("wfweb binary not found")
    s = Station(tmp_path)
    try:
        assert _wait(lambda: s.freq() == 14_074_000, 30), s.text()
        st, sock, buf = _ws(int(s.rest.split(":")[2].split("/")[0]) - 1, None)
        assert " 101" in st, st
        reader = _Reader(sock, buf)
        _ws_send(sock, {"cmd": "setStationCallsign", "callsign": "N0CALL", "grid": "AA00"})
        _ws_send(sock, {"cmd": "setYsf", "enabled": True})
        assert _ysf_status(reader, 8.0, {"enabled": True, "available": True})
        time.sleep(1)
        _ws_send(sock, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: s.radio.ptt, 3)
        time.sleep(1.5)
        _ws_send(sock, {"cmd": "setPTT", "value": False})
        assert _wait(lambda: not s.radio.ptt, 5)
        keyed = next(t for t, on in s.radio.ptt_log if on)
        off = next(t for t, on in s.radio.ptt_log if not on and t > keyed)
        last = max(t for t, p in list(s.radio.tx_audio) if t < off and any(p))
        assert 0.10 < off - last < 0.6, off - last
        sock.close()
    finally:
        s.stop()


def test_transmit_asks_first_on_other_radios(wfweb_instance):
    import os
    node = shutil.which("node")
    if not node:
        pytest.skip("node unavailable")
    _, web_port = wfweb_instance
    env = dict(os.environ)
    env.setdefault("NODE_PATH", subprocess.run(["npm", "root", "-g"], capture_output=True, text=True).stdout.strip())
    r = subprocess.run([node, str(Path(__file__).with_name("ysf_confirm_page.cjs")), f"https://127.0.0.1:{web_port}/"],
                       capture_output=True, text=True, env=env, timeout=90)
    if r.returncode == 3:
        pytest.skip(r.stdout.strip())
    assert r.returncode == 0, r.stdout + r.stderr
