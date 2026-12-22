"""Transmit guard (punch list 104) on the mock Flex: whatever keyed the radio,
it is unkeyed when that source is gone or the time limit passes, and nobody
else can cut in. Needs the built server; run with `pytest tests/test_tx_guard.py`."""
import json
import socket
import threading
import time

import pytest
import requests

from test_flex import _free_port, _wait, flex_session
from test_web_login import _Reader, _ws, _ws_send


class Browser:
    """A page: keeps reading, and sends "hb" once a second until silenced."""

    def __init__(self, rest):
        port = int(rest.split(":")[2].split("/")[0]) - 1
        status, self.s, buf = _ws(port, None)
        assert " 101" in status
        self.r = _Reader(self.s, buf)
        self.msgs, self.alive, self.hb = [], True, True
        self.lock = threading.Lock()
        threading.Thread(target=self._read, daemon=True).start()
        threading.Thread(target=self._beat, daemon=True).start()
        assert _wait(lambda: self.got("flexDsp"), timeout=10)

    def _read(self):
        try:
            while self.alive:
                for t in self.r.frames(1):
                    try:
                        self.msgs.append(json.loads(t))
                    except ValueError:
                        pass
        except OSError:
            pass

    def _beat(self):
        while self.alive:
            if self.hb:
                try:
                    self.send(cmd="hb")
                except OSError:
                    return
            time.sleep(1)

    def send(self, **cmd):
        with self.lock:
            _ws_send(self.s, cmd)

    def ptt(self, on):
        self.send(cmd="setPTT", value=on)

    def got(self, kind):
        return [m for m in self.msgs if m.get("type") == kind]

    def close(self):
        self.alive = False
        self.s.close()


RIGCTL_PORT = 0


def _sent(radio, since, what):
    return [c for c in map(str, radio.commands[since:]) if what in c]


def _rigctl(port, *lines):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    for ln in lines:
        s.sendall((ln + "\n").encode())
        time.sleep(0.2)
    return s


@pytest.fixture
def flex(monkeypatch, request):
    """A server of its own for each test, so none starts with the radio keyed."""
    limit = getattr(request, "param", None)
    if limit:
        monkeypatch.setenv("WFWEB_TX_LIMIT_SECS", str(limit))
    global RIGCTL_PORT
    RIGCTL_PORT = _free_port()
    monkeypatch.setenv("WFWEB_TEST_ARGS", f"--rigctld-port {RIGCTL_PORT}")
    yield from flex_session()


def test_split_keys_vfo_b(flex):
    radio, rest = flex
    b = Browser(rest)
    b.send(cmd="selectVFO", value="B")
    assert _wait(lambda: radio.slice_b.get("in_use") == "1", timeout=5)
    b.send(cmd="setSplit", value=True)
    assert _wait(lambda: radio.slice_b.get("tx") == "1", timeout=5)
    n = len(radio.commands)
    b.ptt(True)
    assert _wait(lambda: _sent(radio, n, "xmit 1"), timeout=3)
    time.sleep(0.3)
    assert radio.slice_b.get("tx") == "1"
    assert radio.slice.get("tx") != "1"
    b.ptt(False)
    b.close()


def test_silent_browser_is_unkeyed_and_a_live_one_is_not(flex):
    radio, rest = flex
    b = Browser(rest)
    n = len(radio.commands)
    b.ptt(True)
    time.sleep(8)                                  # its heartbeat goes on: still keyed
    assert _sent(radio, n, "xmit 1") and not _sent(radio, n, "xmit 0")
    b.hb = False
    t = time.time()
    assert _wait(lambda: _sent(radio, n, "xmit 0"), timeout=9)
    assert 3 < time.time() - t < 8
    assert _wait(lambda: b.got("txCut"), timeout=2)
    b.close()


def test_tab_closed_during_tune(flex):
    radio, rest = flex
    b = Browser(rest)
    n = len(radio.commands)
    b.send(cmd="flexDsp", key="tune", index=0, value=1)
    assert _wait(lambda: _sent(radio, n, "transmit tune 1"), timeout=3)
    b.close()
    assert _wait(lambda: _sent(radio, n, "transmit tune 0"), timeout=3)


@pytest.mark.parametrize("flex", [3], indirect=True)
@pytest.mark.parametrize("source", ["ptt", "tune", "rest"])
def test_time_limit(flex, source):
    radio, rest = flex
    b = Browser(rest)
    n = len(radio.commands)
    on, off = ("transmit tune 1", "transmit tune 0") if source == "tune" else ("xmit 1", "xmit 0")
    if source == "ptt":
        b.ptt(True)
    elif source == "tune":
        b.send(cmd="flexDsp", key="tune", index=0, value=1)
    else:
        assert requests.put(f"{rest}/ptt", json={"transmitting": True}, timeout=3).status_code == 202
    assert _wait(lambda: _sent(radio, n, on), timeout=3)
    t = time.time()
    assert _wait(lambda: _sent(radio, n, off), timeout=6)
    assert time.time() - t > 2
    if source != "rest":
        assert _wait(lambda: any(m["reason"] == "limit" for m in b.got("txCut")), timeout=2)
    b.close()


def test_one_operator(flex):
    """Another browser, a script: neither keys over nor unkeys the operator."""
    radio, rest = flex
    a, b = Browser(rest), Browser(rest)
    a.ptt(True)
    assert _wait(lambda: _sent(radio, 0, "xmit 1"), timeout=3)
    n = len(radio.commands)
    b.ptt(True)
    assert _wait(lambda: b.got("txBusy"), timeout=3)
    b.ptt(False)
    b.send(cmd="sendCW", text="TEST")
    b.send(cmd="disconnectLan")
    assert requests.put(f"{rest}/ptt", json={"transmitting": True}, timeout=3).status_code == 409
    assert requests.post(f"{rest}/cw", json={"text": "TEST"}, timeout=3).status_code == 409
    b.close()                                      # leaving does not cut it either
    time.sleep(1)
    assert not _sent(radio, n, "xmit") and not _sent(radio, n, "cwx")
    assert requests.get(f"{rest}/info", timeout=3).json().get("connected")
    # off over REST always works: a script that asks for it means it
    assert requests.put(f"{rest}/ptt", json={"transmitting": False}, timeout=3).status_code == 202
    assert _wait(lambda: _sent(radio, n, "xmit 0"), timeout=3)
    a.close()


def test_disconnect_unkeys_first(flex):
    radio, rest = flex
    a = Browser(rest)
    n = len(radio.commands)
    a.ptt(True)
    assert _wait(lambda: _sent(radio, n, "xmit 1"), timeout=3)
    a.send(cmd="disconnectLan")
    assert _wait(lambda: _sent(radio, n, "xmit 0"), timeout=3)
    a.close()


def test_rigctld_client(flex):
    """A program refused while a browser transmits must not crash the server
    (it did), and one that keyed and went away is unkeyed."""
    radio, rest = flex
    port = RIGCTL_PORT
    a = Browser(rest)
    n = len(radio.commands)
    a.ptt(True)
    assert _wait(lambda: _sent(radio, n, "xmit 1"), timeout=3)
    s = _rigctl(port, "T 1", "T 0")
    time.sleep(0.5)
    assert requests.get(f"{rest}/info", timeout=3).json().get("connected")
    assert not _sent(radio, n, "xmit 0")
    s.close()
    a.ptt(False)
    assert _wait(lambda: _sent(radio, n, "xmit 0"), timeout=3)
    n = len(radio.commands)
    s = _rigctl(port, "f")
    time.sleep(3.2)
    s.sendall(b"T 1\n")
    assert _wait(lambda: _sent(radio, n, "xmit 1"), timeout=3)
    s.close()
    assert _wait(lambda: _sent(radio, n, "xmit 0"), timeout=3)
    n = len(radio.commands)                        # "rigctl T 1" and leave: stays keyed
    _rigctl(port, "T 1").close()
    assert _wait(lambda: _sent(radio, n, "xmit 1"), timeout=3)
    time.sleep(1)
    assert not _sent(radio, n, "xmit 0")
    requests.put(f"{rest}/ptt", json={"transmitting": False}, timeout=3)
    a.close()


@pytest.mark.parametrize("how", ["ysf off", "mode change"])
def test_ysf_ends_off_the_air(flex, how):
    """YSF switched off, or the mode leaving FM, while transmitting: the radio
    is unkeyed first. It used to stay keyed with the open mic as plain FM."""
    radio, rest = flex
    a, b = Browser(rest), Browser(rest)
    base = rest.rsplit("/", 1)[0]
    assert requests.put(f"{base}/station", json={"callsign": "N0CALL"}, timeout=3).ok
    a.send(cmd="setYsf", enabled=True)
    assert _wait(lambda: any(m.get("enabled") for m in a.got("ysfStatus")), timeout=5)
    time.sleep(2.5)                                # past the mode-change grace
    n = len(radio.commands)
    a.ptt(True)
    assert _wait(lambda: _sent(radio, n, "xmit 1"), timeout=3)
    time.sleep(1)
    b.send(cmd="setYsf", enabled=False)            # not another browser's to end
    assert _wait(lambda: b.got("txBusy"), timeout=3)
    assert not _sent(radio, n, "xmit 0")
    if how == "ysf off":
        a.send(cmd="setYsf", enabled=False)
    else:
        a.send(cmd="setMode", value="USB")
    assert _wait(lambda: _sent(radio, n, "xmit 0"), timeout=3)
    assert _wait(lambda: not a.got("ysfStatus")[-1].get("enabled"), timeout=3)
    a.close()
    b.close()
