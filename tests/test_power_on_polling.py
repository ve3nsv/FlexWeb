"""Power On pressed while the rig is already on keeps the polls (punch
list 92). servermain::powerRigOn started the power probe - queue cleared,
one frequency read every 2 s - and only an off -> on change restored the
polls, so after a Power On on a rig that was on the S meter (and every
other polled value) ran at that rate for the rest of the session."""
import time

from test_meter_polling import _reads
from test_web_login import _Reader, _ws, _ws_send


def test_power_on_while_on_keeps_polling(wfweb_instance, mock_radio):
    _, web_port = wfweb_instance
    st, sock, buf = _ws(web_port, None)
    assert " 101" in st, st
    try:
        _ws_send(sock, {"cmd": "setPower", "value": True})
        time.sleep(6.0)                    # past powerRigOn's 5 s timer
        start = len(mock_radio.civ_log)
        time.sleep(3.0)
        s_reads = len(_reads(mock_radio, 0x02, start))
        assert s_reads >= 5, f"S meter polled {s_reads} times in 3 s after Power On"
    finally:
        sock.close()


def _freq_reads(mock, since):
    # FE FE 98 E1 25 00 FD: the Main receiver's frequency read, which the
    # power probe (startPowerProbe) repeats at Highest.
    return [f for f in mock.civ_log[since:] if len(f) == 7 and f[4:6] == b"\x25\x00"]


def test_power_on_after_off_drops_the_probe(wfweb_instance, mock_radio):
    """Power Off, then Power On: the polls come back without the power
    probe's frequency read (punch list 98). It was left at Highest and took
    every other turn from the S meter for the rest of the session."""
    proc, web_port = wfweb_instance
    st, sock, buf = _ws(web_port, None)
    assert " 101" in st, st

    def server_log():
        keys = ("power", "Power", "Periodic", "probe", "interval", "polling")
        lines = [l for l in list(getattr(proc, "log_tail", [])) if any(k in l for k in keys)]
        return "\n".join(lines[-40:]) or "(no server output kept)"

    try:
        _ws_send(sock, {"cmd": "setPower", "value": False})
        time.sleep(1.0)
        _ws_send(sock, {"cmd": "setPower", "value": True})
        # powerRigOn's 5 s timer puts the polls back, and every recurring
        # poll first queues one immediate read (~60 on an IC-7610, ~4 s at
        # 70 ms) in which the S meter gets no turn (CI 185 / 186 measured
        # inside it: 0 and 6 reads). Measure after that burst.
        time.sleep(14.0)
        start = len(mock_radio.civ_log)
        time.sleep(3.0)
        s_reads = len(_reads(mock_radio, 0x02, start))
        f_reads = len(_freq_reads(mock_radio, start))
        assert s_reads >= 5, (
            f"S meter polled {s_reads} times in 3 s after Power On ({f_reads} frequency reads)"
            f"\n--- server ---\n{server_log()}")
        assert f_reads * 3 <= s_reads, (
            f"Main frequency read {f_reads} times against {s_reads} S meter reads in 3 s:"
            f" the power probe is still at Highest\n--- server ---\n{server_log()}")
    finally:
        sock.close()
