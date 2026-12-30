"""BYPASS WHEN I DISCONNECT: the MFJ-998 is put in bypass once after the last
operator left, against the simulated tuner (mfj998_sim.py) and mock Flex."""

import subprocess
import time

import pytest
import requests

from mfj998_sim import Tuner
from test_rfkit import _start, bench  # noqa: F401
from test_web_login import WFWEB_BIN, _Reader, _drain_until, _ws, _ws_send

LEAVE_S = 4


@pytest.fixture()
def station(bench, tmp_path):  # noqa: F811
    env, radio, amp, procs = bench
    conf = tmp_path / ".config" / "wfweb"
    conf.mkdir(parents=True, exist_ok=True)
    (conf / "tuner.conf").write_text(f"[General]\nBypassLeaveSecs={LEAVE_S}\n")
    subprocess.run([str(WFWEB_BIN), "--add-user", "tom"], input=b"tom-password-1\n", env=env, check=True, timeout=20,
                   capture_output=True)
    tuner = Tuner()
    proc, port = _start(env, radio, amp, ("--mfj998", tuner.slave_path, "--mfj998-control"))
    procs.append(proc)
    r = requests.post(f"https://127.0.0.1:{port}/login", data={"user": "tom", "password": "tom-password-1"},
                      verify=False, allow_redirects=False, timeout=10)
    try:
        yield port, r.cookies["wfweb_session"], tuner
    finally:
        tuner.stop()


def _toggles(tuner):
    return sum(1 for x in tuner.frames_received if x[1][2] == 0x05)


def _open(port, cookie, on=None):
    _, sock, buf = _ws(port, cookie)
    rd = _Reader(sock, buf)
    assert _drain_until(rd, lambda m: m.get("type") == "flexDsp", timeout=20)
    if on is not None:
        _ws_send(sock, {"cmd": "tunerBypassOnLeave", "on": on})
        assert _drain_until(rd, lambda m: m.get("type") == "tuner" and m.get("bypassOnLeave") is on
                            and (m.get("lc") or {}).get("lUh"), timeout=20)
    return sock, rd


def test_bypassed_once_after_leaving_and_restored_on_return(station):
    port, cookie, tuner = station
    sock, _ = _open(port, cookie, True)
    sock.close()
    time.sleep(LEAVE_S / 2)              # a page reload: nothing happens
    sock, _ = _open(port, cookie)
    time.sleep(LEAVE_S + 2)
    assert _toggles(tuner) == 0
    sock.close()
    time.sleep(LEAVE_S + 8)
    assert _toggles(tuner) == 1
    # Back: the tuner's own toggle is sent once, without a key pressed, and
    # the tuner brings back the setting it had.
    _, sock, buf = _ws(port, cookie)
    rd = _Reader(sock, buf)
    m = _drain_until(rd, lambda m: m.get("type") == "tuner" and not m.get("leftBypassed")
                     and m.get("networkRead") == "in", timeout=25)
    assert m and not m.get("restoreDiffers"), m
    time.sleep(6)
    assert _toggles(tuner) == 2
    sock.close()


def test_restore_that_brings_back_another_setting_is_said(station):
    """The tuner comes back with another L / C than it had when it was
    bypassed at the disconnect: said on the page until the next tune."""
    port, cookie, tuner = station
    sock, _ = _open(port, cookie, True)
    sock.close()
    time.sleep(LEAVE_S + 8)
    assert _toggles(tuner) == 1 and tuner.saved
    tuner.saved = (tuner.saved[0] + 3, tuner.saved[1] + 2)     # e.g. changed at the front panel meanwhile
    _, sock, buf = _ws(port, cookie)
    rd = _Reader(sock, buf)
    m = _drain_until(rd, lambda m: m.get("type") == "tuner" and m.get("restoreDiffers"), timeout=25)
    assert m and m["networkRead"] == "in" and "before the bypass" in m["restoreDiffers"], m
    assert _toggles(tuner) == 2
    sock.close()


def test_restored_on_return_after_a_server_restart(bench, tmp_path):  # noqa: F811
    """The server is restarted while the tuner sits in the bypass: the
    operator who comes back still gets the RESTORE, and the comparison."""
    env, radio, amp, procs = bench
    conf = tmp_path / ".config" / "wfweb"
    conf.mkdir(parents=True, exist_ok=True)
    (conf / "tuner.conf").write_text(f"[General]\nBypassLeaveSecs={LEAVE_S}\n")
    subprocess.run([str(WFWEB_BIN), "--add-user", "tom"], input=b"tom-password-1\n", env=env, check=True, timeout=20,
                   capture_output=True)
    tuner = Tuner()
    try:
        cookies = []
        for run in range(2):
            proc, port = _start(env, radio, amp, ("--mfj998", tuner.slave_path, "--mfj998-control"))
            procs.append(proc)
            r = requests.post(f"https://127.0.0.1:{port}/login", data={"user": "tom", "password": "tom-password-1"},
                              verify=False, allow_redirects=False, timeout=10)
            cookie = r.cookies["wfweb_session"]
            if run == 0:
                sock, _ = _open(port, cookie, True)
                sock.close()
                time.sleep(LEAVE_S + 8)
                assert _toggles(tuner) == 1
                proc.terminate()
                proc.wait(timeout=15)
            else:
                _, sock, buf = _ws(port, cookie)
                rd = _Reader(sock, buf)
                m = _drain_until(rd, lambda m: m.get("type") == "tuner" and m.get("networkRead") == "in"
                                 and not m.get("leftBypassed"), timeout=40)
                assert m and not m.get("restoreDiffers"), m
                assert _toggles(tuner) == 2
                sock.close()
    finally:
        tuner.stop()


def test_disconnect_button_with_a_second_page_open(station):
    port, cookie, tuner = station
    other, _ = _open(port, cookie, True)
    sock, _ = _open(port, cookie)
    _ws_send(sock, {"cmd": "leaveSession"})
    time.sleep(0.5)
    sock.close()
    time.sleep(LEAVE_S + 8)
    assert _toggles(tuner) == 1
    other.close()


@pytest.mark.parametrize("why", ["off", "rf"])
def test_not_bypassed(station, why):
    """Off by default; and not when another program transmits after leaving."""
    port, cookie, tuner = station
    sock, _ = _open(port, cookie, True if why == "rf" else None)
    sock.close()
    if why == "rf":
        time.sleep(1.5)
        tuner.rf_on(10.0)
        time.sleep(1.0)
        tuner.rf_off()
    time.sleep(LEAVE_S + 7)
    assert _toggles(tuner) == 0


def test_follows_the_radio_the_tuner_belongs_to(bench, tmp_path):  # noqa: F811
    """Two radios, the tuner on the first: an operator who selects the other
    radio has left the tuner (bypass), and selecting its radio again is the
    return (restore) - with the page open throughout."""
    env, radio, amp, procs = bench
    conf = tmp_path / ".config" / "wfweb"
    conf.mkdir(parents=True, exist_ok=True)
    (conf / "tuner.conf").write_text(f"[General]\nBypassLeaveSecs={LEAVE_S}\n")
    subprocess.run([str(WFWEB_BIN), "--add-user", "tom"], input=b"tom-password-1\n", env=env, check=True, timeout=20,
                   capture_output=True)
    tuner = Tuner()
    where = f"type=flex;host=127.0.0.1;port={radio.control_port};audioport={radio.vita_port}"
    try:
        proc, port = _start(env, radio, amp, ("--mfj998", tuner.slave_path, "--mfj998-control",
                                              "--station", "off", "--radio", f"name=Mine;{where};tuner=1", "--radio", f"name=Other;{where}"))
        procs.append(proc)
        r = requests.post(f"https://127.0.0.1:{port}/login", data={"user": "tom", "password": "tom-password-1"},
                          verify=False, allow_redirects=False, timeout=10)
        cookie = r.cookies["wfweb_session"]
        sock, rd = _open(port, cookie, True)

        def select(index, want):
            _ws_send(sock, {"cmd": "selectRadio", "index": index})
            assert _drain_until(rd, lambda m: m.get("type") == "radioSwitched", timeout=30), "no radioSwitched"
            end = time.time() + LEAVE_S + 20
            while time.time() < end and _toggles(tuner) < want:
                _drain_until(rd, lambda m: False, timeout=1)
            time.sleep(3)
            assert _toggles(tuner) == want, tuner.frames_received[-6:]

        time.sleep(LEAVE_S + 3)
        assert _toggles(tuner) == 0          # on the tuner's radio: nothing
        select(1, 1)                         # the other radio: bypassed once
        select(0, 2)                         # its own radio again: restored once
        sock.close()
    finally:
        tuner.stop()
