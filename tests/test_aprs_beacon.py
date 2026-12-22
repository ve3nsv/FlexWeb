"""The periodic APRS beacon and the page (audit 1.9), and a logbook the server
cannot write (audit 5.5), on the shared mock IC-7610.

The beacon runs in the server without a browser, so the page must be told its
real state, and it must not go out on another frequency or mode than the one it
was enabled on."""
import os
import subprocess
import time

import pytest
import requests

from test_web_login import _Reader, _drain_until, _ws, _ws_send


def _connect(port):
    status, sock, rest = _ws(port, None)
    assert "101" in status, status
    return sock, _Reader(sock, rest)


def _put(rest_url, what, body):
    assert requests.put(f"{rest_url}/{what}", json=body, timeout=5).ok


def _qsy(rest_url, hz):
    """Tune and wait for the readback; asked again if the set got lost."""
    for _ in range(4):
        _put(rest_url, "frequency", {"hz": hz})
        end = time.time() + 6
        while time.time() < end:
            if requests.get(f"{rest_url}/status", timeout=5).json().get("frequency") == hz:
                return
            time.sleep(0.2)
    pytest.fail(f"the radio is not on {hz}")


def _snapshot(port):
    sock, reader = _connect(port)
    msg = _drain_until(reader, lambda m: m.get("type") == "aprsSnapshot")
    sock.close()
    assert msg is not None, "no aprsSnapshot on connect"
    return msg["beacon"]


BEACON = {"cmd": "aprsBeaconConfig", "enabled": True, "intervalSec": 600, "src": "N0CALL-9", "lat": 42.0, "lon": -71.0,
          "symTable": "/", "symCode": "-", "comment": "test", "path": []}


@pytest.fixture
def beacon_off(wfweb_instance, rest_url):
    yield
    # as the other tests expect the shared radio
    _qsy(rest_url, 14074000)
    _put(rest_url, "mode", {"mode": "USB", "filter": 1})
    sock, _ = _connect(wfweb_instance[1])
    _ws_send(sock, dict(BEACON, enabled=False))
    time.sleep(0.3)
    sock.close()


def _is_beacon(on):
    return lambda m: m.get("type") == "aprsBeacon" and m["beacon"]["enabled"] is on


def test_beacon_state_reaches_a_new_page(wfweb_instance, rest_url, beacon_off):
    port = wfweb_instance[1]
    _qsy(rest_url, 14105000)
    assert _snapshot(port)["enabled"] is False
    sock, reader = _connect(port)
    _ws_send(sock, BEACON)
    assert _drain_until(reader, _is_beacon(True)), "the page is not told that the beacon is on"
    assert _snapshot(port) == {"enabled": True, "intervalSec": 600, "src": "N0CALL-9"}
    _ws_send(sock, {"cmd": "aprsClearStations"})
    cleared = _drain_until(reader, lambda m: m.get("type") == "aprsSnapshot")
    assert cleared["beacon"]["enabled"] is True
    sock.close()


@pytest.mark.parametrize("what", ["frequency", "mode"])
def test_beacon_does_not_follow_the_radio(wfweb_instance, rest_url, beacon_off, what):
    port = wfweb_instance[1]
    _put(rest_url, "mode", {"mode": "USB", "filter": 1})
    _qsy(rest_url, 14105000)
    time.sleep(1.0)
    sock, reader = _connect(port)
    _ws_send(sock, BEACON)
    assert _drain_until(reader, _is_beacon(True))
    _qsy(rest_url, 14105300)     # a small correction is not a QSY
    assert _drain_until(reader, _is_beacon(False), timeout=6) is None
    if what == "frequency":
        _qsy(rest_url, 14200000)
    else:
        _put(rest_url, "mode", {"mode": "LSB", "filter": 1})
    off = _drain_until(reader, _is_beacon(False), timeout=12)
    assert off, f"the beacon goes on after the {what} changed"
    assert "changed" in off["reason"]
    assert _snapshot(port)["enabled"] is False
    sock.close()


def test_page_is_told_when_the_logbook_cannot_be_written(tmp_path):
    from conftest import WFWEB_BIN
    from test_web_login import _free_port, _wait
    if not WFWEB_BIN.exists():
        pytest.skip("wfweb binary not built")
    port = _free_port()
    log = tmp_path / "logbook.adi"
    env = dict(os.environ, HOME=str(tmp_path), XDG_CONFIG_HOME=str(tmp_path / ".config"), WFWEB_NO_TUI="1",
               WFWEB_CONFIG_DIR=str(tmp_path))
    out = open(tmp_path / "out.txt", "wb")
    proc = subprocess.Popen([str(WFWEB_BIN), "-p", str(port), "--logbook", str(log), "--lan", "127.0.0.1",
                             "--lan-control", "9"], stdout=out, stderr=out, env=env)
    base = f"http://127.0.0.1:{port + 1}/api/v1/logbook"
    try:
        assert _wait(lambda: requests.get(base, timeout=2).ok), (tmp_path / "out.txt").read_text()
        sock, reader = _connect(port)
        qso = {"call": "K1TEST", "date": "20260101", "time": "000000", "mode": "FT8", "freq": 14074000}
        # Root writes through file permissions: a directory in its place is
        # refused for everyone.
        log.unlink()
        log.mkdir()
        _ws_send(sock, {"cmd": "qsoLogged", "qso": qso})
        failed = _drain_until(reader, lambda m: m.get("type") in ("qsoSaveFailed", "qsoAdded"))
        assert failed and failed["type"] == "qsoSaveFailed" and failed["qso"]["call"] == "K1TEST"
        _ws_send(sock, {"cmd": "mergeLogbook", "entries": [qso]})
        merged = _drain_until(reader, lambda m: m.get("type") in ("qsoSaveFailed", "logbookMerged"))
        assert merged["type"] == "qsoSaveFailed", "the browser would drop its only copy"
        log.rmdir()
        _ws_send(sock, {"cmd": "mergeLogbook", "entries": [qso]})
        assert _drain_until(reader, lambda m: m.get("type") == "logbookMerged")["added"] == 1
        assert "K1TEST" in log.read_text()
        sock.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        out.close()
