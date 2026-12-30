"""The MFJ-998 on a cable in the FlexRadio's rear USB port (--mfj998 radio):
the mock Flex's usb_cable passthrough bridged to the simulated tuner."""

import subprocess
import time

import pytest
import requests

from mfj998_sim import Tuner
from test_rfkit import _free_port, _start, _wait, bench  # noqa: F401
from test_web_login import WFWEB_BIN, _Reader, _drain_until, _ws, _ws_send

AMP, TUN = "AMPCAT01", "TUNER001"


@pytest.fixture()
def station(bench, tmp_path):  # noqa: F811
    env, radio, amp, procs = bench
    subprocess.run([str(WFWEB_BIN), "--add-user", "tom"], input=b"tom-password-1\n", env=env, check=True, timeout=20,
                   capture_output=True)
    tuner = Tuner()
    radio.add_usb_cable(AMP, "cat", "Amplifier")
    radio.add_usb_cable(TUN, "cat", "", tty=tuner.slave_path)

    def start():
        proc, port = _start(env, radio, amp, ("--mfj998", "radio", "--mfj998-control"))
        procs.append(proc)
        r = requests.post(f"https://127.0.0.1:{port}/login", data={"user": "tom", "password": "tom-password-1"},
                          verify=False, allow_redirects=False, timeout=10)
        _, sock, buf = _ws(port, r.cookies["wfweb_session"])
        return proc, sock, _Reader(sock, buf)
    try:
        yield radio, tuner, start
    finally:
        tuner.stop()


def _sets(radio):
    return [c for c in radio.commands if c.startswith("usb_cable set ")]


def _tuner(rd, pred, timeout=25):
    return _drain_until(rd, lambda m: m.get("type") == "tuner" and pred(m), timeout=timeout)


def test_connect_sets_the_cable_up_and_the_tuner_answers(station):
    radio, tuner, start = station
    proc, sock, rd = start()
    m = _tuner(rd, lambda m: m.get("viaRadio") and len(m.get("radioCables", [])) == 2)
    assert m, "the cables were not listed"
    assert m["radioCableState"] == "pick" and not m["connected"]
    time.sleep(2)
    assert _sets(radio) == [] and not radio.usb_cables[TUN]["writes"], "nothing is touched before CONNECT"

    _ws_send(sock, {"cmd": "tunerCable", "serial": TUN})
    m = _tuner(rd, lambda m: m.get("connected") and (m.get("lc") or {}).get("lUh"))
    assert m and m["radioCableState"] == "ready"
    # Type first, then only what differs; the amplifier's cable is never touched.
    assert _sets(radio) == [f"usb_cable set {TUN} type=passthrough", f"usb_cable set {TUN} speed=4800"]
    assert radio.usb_cables[AMP]["type"] == "cat" and not radio.usb_cables[AMP]["writes"]
    # A read is one write: 21 zero bytes, then the frame.
    reads = [d for _, d in radio.usb_cables[TUN]["writes"]]
    assert reads and all(len(d) == 29 and d[:21] == bytes(21) and d[21] == 0xFE for d in reads), [d.hex() for d in reads[:4]]

    # A command: 00, the tuner's FA, a second 00, then the frame - once.
    before = len(radio.usb_cables[TUN]["writes"])
    n = len(tuner.frames_received)
    _ws_send(sock, {"cmd": "tunerControl", "action": "bypass"})
    assert _tuner(rd, lambda m: m.get("networkRead") == "bypass"), "bypass was not read back"
    w = [d for _, d in radio.usb_cables[TUN]["writes"][before:]]
    i = next(k for k, d in enumerate(w) if len(d) == 8 and d[2] == 0x05)
    assert w[i - 2] == b"\x00" and w[i - 1] == b"\x00", [d.hex() for d in w[:i + 1]]
    t = [t for t, _ in radio.usb_cables[TUN]["writes"][before:]]
    assert 0.040 <= t[i] - t[i - 1] <= 0.090, t[i] - t[i - 1]
    assert sum(1 for x in tuner.frames_received[n:] if x[1][2] == 0x05) == 1
    # On the air, on a steady low-power carrier: a step is 00 and the frame
    # 55 ms later, sent once whatever comes back.
    _ws_send(sock, {"cmd": "tunerControl", "action": "restore"})
    assert _tuner(rd, lambda m: m.get("networkRead") == "in"), "not restored"
    tuner.rf_on(10.0)
    time.sleep(3)
    n = len(tuner.frames_received)
    _ws_send(sock, {"cmd": "tunerControl", "action": "cUp"})
    m = _tuner(rd, lambda m: (m.get("lastCommand") or {}).get("what", "").lower().startswith("c up")
               and m["lastCommand"]["result"] != "sending", timeout=12)
    steps = [x for x in tuner.frames_received[n:] if x[1][2] == 0x02]
    assert m and len(steps) == 1, (m and m["lastCommand"], steps)
    assert m["lastCommand"]["ok"] or steps[0][2] != "answered", m["lastCommand"]
    tuner.rf_off()
    _ws_send(sock, {"cmd": "tunerQuietOnAir", "on": False})
    assert m.get("quietOnAir") is True and _tuner(rd, lambda m: m.get("quietOnAir") is False), "the tick box"
    time.sleep(1)
    sock.close()

    # A restart: the saved cable already reads passthrough 4800 8N1, so it is
    # used as it is - no setting sent.
    proc.terminate(); proc.wait(timeout=10)
    radio.commands.clear()
    proc, sock, rd = start()
    m = _tuner(rd, lambda m: m.get("connected") and "lUh" in (m.get("lc") or {}))
    assert m and m.get("quietOnAir") is False, "the tick box is not kept"
    assert _sets(radio) == []
    sock.close()

    # Another program made it a CAT cable again: not taken back without CONNECT.
    proc.terminate(); proc.wait(timeout=10)
    radio.usb_cables[TUN]["type"] = "cat"
    radio.commands.clear()
    writes = len(radio.usb_cables[TUN]["writes"])
    proc, sock, rd = start()
    m = _tuner(rd, lambda m: m.get("radioCableState") == "connect")
    assert m and not m["connected"]
    time.sleep(3)
    assert _sets(radio) == [] and len(radio.usb_cables[TUN]["writes"]) == writes
    sock.close()


def test_disconnect_button_bypasses_before_the_radio_is_let_go(station):
    """DISCONNECT releases the radio, and the tuner is reached through it: the
    bypass goes out at once (not after the 30 s wait) and exactly once."""
    radio, tuner, start = station
    proc, sock, rd = start()
    assert _tuner(rd, lambda m: m.get("viaRadio") and len(m.get("radioCables", [])) == 2)
    _ws_send(sock, {"cmd": "tunerCable", "serial": TUN})
    assert _tuner(rd, lambda m: m.get("connected") and (m.get("lc") or {}).get("lUh"))
    _ws_send(sock, {"cmd": "tunerBypassOnLeave", "on": True})
    assert _tuner(rd, lambda m: m.get("bypassOnLeave") is True)
    n = len(tuner.frames_received)
    _ws_send(sock, {"cmd": "leaveSession"})
    assert _drain_until(rd, lambda m: m.get("type") == "leaveResult" and m.get("released"), timeout=10)
    t0 = time.time()
    while time.time() - t0 < 12 and not any(x[1][2] == 0x05 for x in tuner.frames_received[n:]):
        time.sleep(0.2)
    took = time.time() - t0
    time.sleep(6)
    sock.close()
    toggles = [x for x in tuner.frames_received[n:] if x[1][2] == 0x05]
    assert len(toggles) == 1 and took < 10, (len(toggles), took)
    assert tuner.bypassed if hasattr(tuner, "bypassed") else True


def _login(port):
    r = requests.post(f"https://127.0.0.1:{port}/login", data={"user": "tom", "password": "tom-password-1"},
                      verify=False, allow_redirects=False, timeout=10)
    _, sock, buf = _ws(port, r.cookies["wfweb_session"])
    return sock, _Reader(sock, buf)


def test_radio_switch_bypasses_before_the_radio_is_let_go(station, bench, tmp_path):  # noqa: F811
    """RADIO menu, the tuner's Flex to another radio: bypassed and read back
    before the Flex goes (1.0.343 let it go at once and found the tuner
    "offline" 30 s later), and restored when the Flex is selected again."""
    radio, tuner, _ = station
    env, _, _, procs = bench
    port = _free_port()
    log = tmp_path / "switch.log"
    procs.append(subprocess.Popen(
        [str(WFWEB_BIN), "-p", str(port), "-l", str(log), "--station", "off", "--on-demand", "30", "--mfj998", "radio", "--mfj998-control",
         "--radio", f"name=Flex;type=flex;host=127.0.0.1;port={radio.control_port};audioport={radio.vita_port}",
         "--radio", "name=Icom;type=icomlan;host=127.0.0.1;port=1;user=u;pass=p"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env))
    assert _wait(lambda: requests.get(f"http://127.0.0.1:{port + 1}/api/v1/radio/info", timeout=2).ok)
    sock, rd = _login(port)
    assert _tuner(rd, lambda m: m.get("viaRadio") and len(m.get("radioCables", [])) == 2)
    _ws_send(sock, {"cmd": "tunerCable", "serial": TUN})
    assert _tuner(rd, lambda m: m.get("connected") and (m.get("lc") or {}).get("lUh"))
    _ws_send(sock, {"cmd": "tunerBypassOnLeave", "on": True})
    assert _tuner(rd, lambda m: m.get("bypassOnLeave") is True)

    def toggles():
        return len([x for x in tuner.frames_received if x[1][2] == 0x05])
    n = toggles()
    _ws_send(sock, {"cmd": "selectRadio", "index": 1})
    assert _drain_until(rd, lambda m: m.get("type") == "radioSwitching", timeout=5)
    t0 = time.time()
    assert _drain_until(rd, lambda m: m.get("type") == "radioSwitched", timeout=20)
    took = time.time() - t0
    assert tuner.network == 0 and toggles() == n + 1, (tuner.network, toggles() - n)
    assert took < 10, took
    text = log.read_text(errors="replace")
    assert text.index("toggle: now bypass") < text.index("Radio: switching from"), "the Flex went first"
    sock.close()

    sock, rd = _login(port)
    _ws_send(sock, {"cmd": "selectRadio", "index": 0})
    assert _drain_until(rd, lambda m: m.get("type") == "radioSwitched", timeout=30)
    sock.close()
    sock, rd = _login(port)
    assert _tuner(rd, lambda m: m.get("networkRead") == "in", timeout=30), log.read_text(errors="replace")[-3000:]
    assert tuner.network == 1 and toggles() == n + 2
    assert "not bypassed" not in log.read_text(errors="replace")
    sock.close()


def test_a_report_cut_between_two_messages_is_not_taken_for_stray_bytes(station):
    """The radio hands the cable's bytes over in status messages ~50 ms
    apart, and a power report is often cut between two: the reads still go
    through, nothing is called unexpected."""
    radio, tuner, start = station
    radio.usb_split = 0.05
    proc, sock, rd = start()
    assert _tuner(rd, lambda m: m.get("viaRadio") and len(m.get("radioCables", [])) == 2)
    _ws_send(sock, {"cmd": "tunerCable", "serial": TUN})
    assert _tuner(rd, lambda m: m.get("connected") and (m.get("lc") or {}).get("lUh"), timeout=40)
    for action, want in (("bypass", "bypass"), ("restore", "in"), ("bypass", "bypass"), ("restore", "in")):
        _ws_send(sock, {"cmd": "tunerControl", "action": action})
        if not _tuner(rd, lambda m: m.get("networkRead") == want, timeout=30):
            proc.terminate()
            out = proc.communicate(timeout=10)[0].decode(errors="replace")
            pytest.fail(action + " was not read back:\n" + "\n".join(ln[12:] for ln in out.splitlines() if "MFJ-998" in ln)[-3000:])
        time.sleep(4)                       # as an operator presses: the read-back done, a round of reads between
    sock.close()
    proc.terminate()
    out = proc.communicate(timeout=10)[0].decode(errors="replace")
    bad = [ln for ln in out.splitlines() if "MFJ-998" in ln and "unexpected" in ln]
    assert not bad, bad[:5]


def test_nothing_goes_to_the_tuner_while_the_radio_transmits(station):
    """MOX from the page, then the radio keyed by something else (footswitch,
    another program): SSB with pauses, not one write to the cable. After each
    unkey L / C / side are read. A silence of the radio is logged."""
    radio, tuner, start = station
    proc, sock, rd = start()
    assert _tuner(rd, lambda m: m.get("viaRadio") and len(m.get("radioCables", [])) == 2)
    _ws_send(sock, {"cmd": "tunerCable", "serial": TUN})
    assert _tuner(rd, lambda m: m.get("connected") and (m.get("lc") or {}).get("lUh"))
    time.sleep(8)                            # the connect round
    writes = radio.usb_cables[TUN]["writes"]

    def words(n):
        for i in range(n):
            tuner.rf_on(60)
            time.sleep(0.6)
            tuner.rf_off()
            time.sleep((0.3, 0.8, 2.6)[i % 3])
            _ws_send(sock, {"cmd": "hb"})

    def over(key, unkey):
        key()
        time.sleep(0.5)
        n = len(writes)
        words(6)
        tuner.cs += 4                        # a recall: the tuner says nothing
        assert len(writes) == n, [d.hex() for _, d in writes[n:]]
        assert radio.transmitting
        n = len(tuner.frames_received)
        unkey()
        want = tuner.cs * 31 // 2
        assert _tuner(rd, lambda m: (m.get("lc") or {}).get("cPf") == want, timeout=30), "not read after unkey"   # (behind the backlog)
        time.sleep(2)
        asked = {x[1][2:4].hex() for x in tuner.frames_received[n:]}
        assert {"1041", "1042", "1102"} <= asked, asked

    over(lambda: _ws_send(sock, {"cmd": "setPTT", "value": True}), lambda: _ws_send(sock, {"cmd": "setPTT", "value": False}))

    def interlock(on):
        radio.transmitting = on
        radio._loop_call(lambda: radio.status("interlock state=" + ("TRANSMITTING source=SW" if on else "READY")))
    over(lambda: interlock(True), lambda: interlock(False))

    # The radio's whole output stops for 1.5 s, then goes on.
    radio.mute = True
    time.sleep(1.5)
    radio.mute = False
    time.sleep(1)
    sock.close()
    proc.terminate()
    out = proc.communicate(timeout=10)[0].decode(errors="replace")
    line = [ln for ln in out.splitlines() if "nothing came from the radio for" in ln]
    assert len(line) == 1 and "receiving" in line[0] and "tuner command" in line[0], line or out[-1500:]
