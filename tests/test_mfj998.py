"""The MFJ-998 connection (src/mfj998connection.cpp) against a simulated tuner
on a pty (tests/mfj998_sim.py), through tests/mfj998conn_harness.cpp, which
runs it on a thread of its own as webServer does.

What is checked is the host's side: when it wakes the tuner, when it sends
each frame, what it does when a reply is lost or late, and how long the page
waits for a value. The simulator's failure models are assumptions (see its
docstring); the timing rules are the v0.7 handoff's (2026-12-20).

  pytest tests/test_mfj998.py
  python3 tests/test_mfj998.py --compare <git-rev>   old vs new on the same scenarios
"""

import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from mfj998_sim import Tuner  # noqa: E402


def _moc():
    for m in ("/usr/lib/qt5/bin/moc", "/usr/lib/x86_64-linux-gnu/qt5/bin/moc", shutil.which("moc") or ""):
        if m and Path(m).exists():
            return m
    return None


def build_harness(src_root, out_dir):
    """Builds the harness against src_root's connection and protocol code."""
    moc = _moc()
    if not shutil.which("g++") or not shutil.which("pkg-config") or not moc:
        pytest.skip("compiler / pkg-config / moc unavailable")
    flags = subprocess.run(["pkg-config", "--cflags", "--libs", "Qt5Core", "Qt5SerialPort"],
                           capture_output=True, text=True)
    if flags.returncode:
        pytest.skip("Qt5 SerialPort development package unavailable")
    src_root, out_dir = Path(src_root), Path(out_dir)
    moc_cpp = out_dir / "moc_mfj998connection.cpp"
    subprocess.run([moc, str(src_root / "include/mfj998connection.h"), "-o", str(moc_cpp)], check=True)
    exe = out_dir / "mfj998conn_harness"
    subprocess.run([
        "g++", "-std=c++17", "-fPIC", "-O1", "-I", str(src_root / "include"), "-I", str(ROOT / "include"),
        "-I", str(src_root / "src"), str(ROOT / "tests/mfj998conn_harness.cpp"),
        str(src_root / "src/mfj998connection.cpp"), str(src_root / "src/mfj998protocol.cpp"),
        str(ROOT / "src/logcategories.cpp"), str(moc_cpp), *flags.stdout.split(), "-o", str(exe),
    ], check=True)
    return exe


class Host:
    """The harness process: commands in, lines out (timestamped here, on the
    simulator's clock)."""

    def __init__(self, exe, tuner, port_suffix="", config_dir=None):
        self.tuner = tuner
        self.lines = []
        env = dict(os.environ, XDG_CONFIG_HOME=config_dir or tempfile.mkdtemp(), QT_QPA_PLATFORM="offscreen")
        self.p = subprocess.Popen([str(exe), tuner.slave_path + port_suffix], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True, env=env)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.p.stdout:
            self.lines.append((round(self.tuner.now() * 1000, 1), line.rstrip("\n")))

    def cmd(self, text):
        self.p.stdin.write(text + "\n")
        self.p.stdin.flush()

    def wait_for(self, pred, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            for t, line in list(self.lines):
                if pred(line):
                    return t, line
            time.sleep(0.01)
        return None

    def logs(self, needle):
        return [(t, l) for t, l in self.lines if l.startswith("LOG") and needle in l]

    def lc_after(self, t0):
        return [(t, l) for t, l in self.lines if l.startswith("LC ") and t >= t0]

    def close(self):
        try:
            self.cmd("quit")
            self.p.wait(5)
        except Exception:
            self.p.kill()


def answered(tuner, since=0.0):
    fr = [x for x in tuner.frames_received if x[0] * 1000 >= since]
    return sum(1 for x in fr if x[2] == "answered"), len(fr)


# ---------------------------------------------------------------- scenarios
# Each returns a dict of measurements; the tests assert on them, --compare
# prints them for two builds.

def scenario_idle_round(exe):
    """Connect and read everything with no RF: how long the first full round
    takes, wakes lost to the FB race, reads that failed."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        ev = tuner.events
        overlap = sum(1 for e in ev if e[1] == "wake_while_awake")
        deaf = sum(1 for e in ev if e[1] == "deaf")
        ok, n = answered(tuner)
        frames = [x[0] for x in tuner.frames_received]
        return {"frames": n, "answered": ok, "wake_while_awake": overlap, "deaf": deaf,
                "round_s": round(frames[-1] - frames[0], 2) if len(frames) > 1 else None,
                "no_fa": len(host.logs("no FA after the wake byte"))}
    finally:
        host.close()
        tuner.stop()


def scenario_front_panel(exe):
    """A front-panel L press: how long until the page shows the new L."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        before = tuner.ls
        t0 = tuner.now() * 1000
        tuner.front_panel_l_up()
        want = int((before + 1) * 9.5) / 100.0
        hit = host.wait_for(lambda l: l.startswith("LC ") and abs(float(l.split()[2]) - want) < 0.001, 6.0)
        return {"shown_ms": round(hit[0] - t0) if hit else None}
    finally:
        host.close()
        tuner.stop()


def scenario_button(exe):
    """L up with no RF: reply shown at once, the read-back after."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        want = int((tuner.ls + 1) * 9.5) / 100.0
        t0 = tuner.now() * 1000
        host.cmd("control lUp")
        hit = host.wait_for(lambda l: l.startswith("LC ") and abs(float(l.split()[2]) - want) < 0.001, 3.0)
        done = host.wait_for(lambda l: "L up - " in l and ("ok:" in l or "no change" in l), 3.0)
        writes = [x for x in tuner.frames_received if x[1][2] == 0x03]
        return {"shown_ms": round(hit[0] - t0) if hit else None,
                "readback_ms": round(done[0] - t0) if done else None, "l_frames": len(writes)}
    finally:
        host.close()
        tuner.stop()


def scenario_on_air_reads(exe):
    """Key a carrier for 3 s and count what the host asks."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        t0 = tuner.now() * 1000
        tuner.rf_on(10)
        for _ in range(12):
            time.sleep(0.25)
        fr = [x for x in tuner.frames_received if x[0] * 1000 >= t0]
        lost = sum(1 for x in fr if x[2] == "collision")
        ok = sum(1 for x in fr if x[2] == "answered")
        tuner.rf_off()
        time.sleep(1.5)
        return {"on_air_frames": len(fr), "answered": ok, "collisions": lost}
    finally:
        host.close()
        tuner.stop()


def scenario_lost_write(exe):
    """On the air, the tuner drops one L up: sent once, never again; the
    read-back says it was not done."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        tuner.rf_on(10)
        time.sleep(1.5)
        t0 = tuner.now() * 1000
        tuner.drop_next_write = True
        host.cmd("control lUp")
        for _ in range(8):
            time.sleep(0.2)
        sent = [x for x in tuner.frames_received if x[0] * 1000 >= t0 and x[1][2] == 0x03]
        res = host.wait_for(lambda l: "L up - " in l and ("not carried out" in l or "no reply;" in l or "ok:" in l), 2.0)
        tuner.rf_off()
        return {"l_frames_sent": len(sent), "result": res[1].split("MFJ-998: ", 1)[-1] if res else None}
    finally:
        host.close()
        tuner.stop()


def scenario_tune_once(exe):
    """A tune request the tuner does not answer: sent once."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        tuner.rf_on(10)
        time.sleep(1.0)
        t0 = tuner.now() * 1000
        tuner.drop_next_write = True
        host.cmd("tune")
        for _ in range(8):
            time.sleep(0.25)
        sent = [x for x in tuner.frames_received if x[0] * 1000 >= t0 and x[1][2] == 0x06]
        tuner.rf_off()
        return {"tune_frames_sent": len(sent)}
    finally:
        host.close()
        tuner.stop()


def scenario_late_reply(exe):
    """A read answered 600 ms late (after its timeout): the late reply must
    not be taken as the answer to the request after it."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        tuner.late_next_read_ms = 600
        tuner.ls += 2                      # what a correct L read now shows
        tuner.front_panel_l_up()           # starts the quick read round
        time.sleep(3.0)
        host.cmd("snap")
        snap = host.wait_for(lambda l: l.startswith("SNAP "), 2.0)
        import json
        lc = json.loads(snap[1][5:]).get("lc", {}) if snap else {}
        return {"lUh": lc.get("lUh"), "want_lUh": int(tuner.ls * 9.5) / 100.0,
                "cPf": lc.get("cPf"), "want_cPf": int(tuner.cs * 31 // 2)}
    finally:
        host.close()
        tuner.stop()


def scenario_baud(exe, tuner_baud=57600):
    """The tuner at 57600: never taken unless pinned (4800 only, 2026-12-20);
    pinned as @57600 it answers."""
    tuner = Tuner(baud=tuner_baud)
    host = Host(exe, tuner)
    try:
        time.sleep(5.0)
        unpinned = any("answering at" in l for _, l in host.lines)
    finally:
        host.close()
        tuner.stop()
    tuner = Tuner(baud=tuner_baud)
    host = Host(exe, tuner, port_suffix="@%d" % tuner_baud)
    try:
        hit = host.wait_for(lambda l: "answering at %d" % tuner_baud in l, 8.0)
        time.sleep(2.0)
        ok, n = answered(tuner)
        return {"unpinned_answered": unpinned, "found_ms": round(hit[0]) if hit else None, "answered": ok}
    finally:
        host.close()
        tuner.stop()


def scenario_restore(exe):
    """BYPASS then RESTORE with idle power reports: both go, one toggle each."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        host.cmd("bypass")
        ok1 = host.wait_for(lambda l: "bypass (05 01) - ok: bypassed" in l, 6.0)
        time.sleep(3.0)
        host.cmd("restore")
        ok2 = host.wait_for(lambda l: "restore (05 01)" in l and "ok: restored" in l, 6.0)
        toggles = [x for x in tuner.frames_received if x[1][2] == 0x05]
        return {"bypassed": bool(ok1), "restored": bool(ok2), "toggles": len(toggles)}
    finally:
        host.close()
        tuner.stop()


def scenario_bypass_after_restore(exe, delay):
    """BYPASS pressed while the RESTORE is still being sent or read back: it
    goes after it, once (it was refused as "bypassed" for up to 2 s)."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        host.cmd("bypass")
        host.wait_for(lambda l: "bypass (05 01) - ok: bypassed" in l, 6.0)
        time.sleep(3.0)
        n = len(host.lines)
        _do(host, "restore")
        time.sleep(delay)
        res = _do(host, "bypass")
        again = _do(host, "bypass")        # a second press adds nothing
        restored = _wait_new(host, n, lambda l: "ok: restored" in l, 6.0)
        bypassed = _wait_new(host, n, lambda l: "ok: bypassed" in l, 6.0)
        time.sleep(1.0)
        toggles = [x for x in tuner.frames_received if x[1][2] == 0x05]
        return {"result": res, "again": again, "restored": bool(restored), "bypassed": bool(bypassed),
                "in_order": bool(restored and bypassed and restored[0] < bypassed[0]), "toggles": len(toggles)}
    finally:
        host.close()
        tuner.stop()


def scenario_restore_power(exe):
    """RESTORE with garbled power reports coming in: the toggle is not sent."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        host.cmd("bypass")
        host.wait_for(lambda l: "bypass (05 01) - ok: bypassed" in l, 6.0)
        time.sleep(2.5)
        n = len(host.lines)
        host.cmd("restore")
        for _ in range(12):
            tuner.bad_record()
            time.sleep(0.2)
        stopped = _wait_new(host, n, lambda l: ("restore (05 01)" in l and "stopped" in l)
                            or (l.startswith("RESULT restore refused")), 3.0)
        toggles = [x for x in tuner.frames_received if x[1][2] == 0x05]
        return {"stopped": bool(stopped), "toggles": len(toggles)}
    finally:
        host.close()
        tuner.stop()


def _wait_new(host, start, pred, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        for t, line in list(host.lines)[start:]:
            if pred(line):
                return t, line
        time.sleep(0.01)
    return None


def _do(host, cmd, timeout=3.0):
    """Send a command; its RESULT line."""
    start = len(host.lines)
    host.cmd(cmd)
    r = _wait_new(host, start, lambda l: l.startswith("RESULT "), timeout)
    return r[1] if r else None


def scenario_handoff_rules(exe):
    """Integration handoff 0.7.8 rules, one tuner session."""
    out = {}
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        # Rule 9: a report with bad digits = power unknown, controls held.
        tuner.bad_record()
        time.sleep(0.1)
        out["bad_digits"] = _do(host, "bypass")
        time.sleep(2.5)
        # Rule 2: RESTORE survives a carrier under 5 W (no AUTO tune).
        n = len(host.lines)
        _do(host, "bypass")
        _wait_new(host, n, lambda l: "ok: bypassed" in l, 6.0)
        tuner.rf_on(3)
        time.sleep(1.0)
        tuner.rf_off()
        time.sleep(2.0)
        n = len(host.lines)
        _do(host, "restore")
        out["restore_after_rf"] = bool(_wait_new(host, n, lambda l: "ok: restored" in l, 6.0))
        # RF on another band (the tuner's own 11 80 reading): what was read
        # before the bypass no longer checks the result. (The L / C read
        # after the restore comes first: BYPASS straight after it was
        # refused as "bypassed" and this never tested a second bypass.)
        time.sleep(2.0)
        n = len(host.lines)
        out["second_bypass"] = _do(host, "bypass")
        out["second_bypassed"] = bool(_wait_new(host, n, lambda l: "ok: bypassed" in l, 6.0))
        time.sleep(1.0)
        tuner.freq_khz = 14200
        tuner.rf_on(3)
        time.sleep(1.0)
        tuner.rf_off()
        _wait_new(host, len(host.lines), lambda l: "another band" in l, 8.0)
        # RESTORE is the tuner's own toggle: still there, the tuner brings
        # back its own last setting.
        time.sleep(2.5)
        n = len(host.lines)
        out["restore_after_band"] = _do(host, "restore")
        out["restore_after_band_done"] = bool(_wait_new(host, n, lambda l: "ok: restored" in l and "own last setting" in l, 6.0))
        time.sleep(1.0)
        # Rule 7: STORE needs a carrier; a carrier under 5 W refuses an
        # on-air step.
        out["store_no_rf"] = _do(host, "control store")
        tuner.rf_on(3)
        time.sleep(1.0)
        out["step_3w"] = _do(host, "control lUp")
        tuner.rf_off()
        time.sleep(3.0)                    # past the 1.5 s hold after an over
        # The amp relay and AUTO lock each other out (1106 / 1114): a
        # relay disable is refused while the tuner is in AUTO.
        out["to_auto"] = _do(host, "control mode auto")
        time.sleep(1.5)
        out["relay_off"] = _do(host, "control ampRelay 0")
        return out
    finally:
        host.close()
        tuner.stop()


def scenario_tune_window(exe):
    """TUNE: 5 to 100 W from the tuner's own reading (manual, with
    foldback), lit on the page (tuneReady); L / C steps still under 20 W."""
    import json
    tuner = Tuner()
    host = Host(exe, tuner)
    out = {}
    def snap():
        start = len(host.lines); host.cmd("snap")
        r = _wait_new(host, start, lambda l: l.startswith("SNAP "), 3.0)
        return json.loads(r[1][5:]) if r else {}
    try:
        time.sleep(7.0)
        out["idle"] = snap().get("tuneWhy")
        tuner.rf_on(50)
        time.sleep(1.5)
        s = snap()
        out["ready_50"], out["why_50"] = s.get("tuneReady"), s.get("tuneWhy")
        out["step_50"] = _do(host, "control lUp")
        tuner.rf_off()
        time.sleep(2.5)
        tuner.rf_on(120)
        time.sleep(1.5)
        out["tune_120"] = _do(host, "tune")
        tuner.rf_off()
        time.sleep(2.5)
        # SSB speech: the power swings 6-60 W within the 5-100 W window.
        # TUNE is never lit and refused: only a steady carrier tunes.
        import random
        rnd = random.Random(7)
        tuner.rf_on(30)
        ready, end = [], time.monotonic() + 3.0
        while time.monotonic() < end:
            with tuner.lock:
                tuner.rf_watts = rnd.uniform(6, 60)
            time.sleep(0.1)
            if len(ready) < 12 and time.monotonic() > end - 2.4:
                ready.append(snap().get("tuneReady"))
        out["speech_ready"] = ready
        out["speech_tune"] = _do(host, "tune")
        tuner.rf_off()
        return out
    finally:
        host.close()
        tuner.stop()


def scenario_tune_label(exe):
    """Who started a tune: AUTO (06 01 01 00 from the tuner) or this page."""
    import json
    tuner = Tuner()
    host = Host(exe, tuner)
    out = {}
    def snap():
        start = len(host.lines); host.cmd("snap")
        r = _wait_new(host, start, lambda l: l.startswith("SNAP "), 3.0)
        return json.loads(r[1][5:]) if r else {}
    try:
        time.sleep(7.0)
        tuner.rf_on(30)
        time.sleep(1.0)
        tuner.auto_tune(2.0)
        time.sleep(0.5)
        s = snap()
        out["auto"] = (s.get("tuning"), s.get("tuneBy"))
        time.sleep(3.5)
        out["tune"] = _do(host, "tune")
        time.sleep(0.6)
        s = snap()
        out["ours"] = (s.get("tuning"), s.get("tuneBy"))
        tuner.rf_off()
        return out
    finally:
        host.close()
        tuner.stop()


def scenario_store_ack(exe):
    """STORE on a 10 W carrier: the tuner's echo reads as acknowledged."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        tuner.rf_on(10)
        time.sleep(1.5)
        n = len(host.lines)
        res = _do(host, "control store")
        ack = _wait_new(host, n, lambda l: "store memory - " in l, 5.0)
        tuner.rf_off()
        return {"result": res, "log": ack[1].split("MFJ-998: ", 1)[-1] if ack else None}
    finally:
        host.close()
        tuner.stop()


def scenario_skipped_reports(exe):
    """No idle reports, only the one after each 10 43 read: BYPASS and
    RESTORE still go, reading 10 43 again when the 0 W report is stale."""
    tuner = Tuner()
    tuner.records_every = 1000
    host = Host(exe, tuner)
    try:
        time.sleep(9.0)
        n = len(host.lines)
        host.cmd("bypass")
        b = _wait_new(host, n, lambda l: "bypass (05 01) - ok: bypassed" in l or "bypass (05 01) - stopped" in l, 10.0)
        time.sleep(2.0)
        n = len(host.lines)
        host.cmd("restore")
        r = _wait_new(host, n, lambda l: "ok: restored" in l or ("restore (05 01)" in l and "stopped" in l), 10.0)
        # No report at all: 10 43 read again twice, then stopped, no toggle.
        time.sleep(2.0)
        tuner.trailing_1043 = False
        time.sleep(2.5)
        toggles = len([x for x in tuner.frames_received if x[1][2] == 0x05])
        n = len(host.lines)
        host.cmd("bypass")
        st = _wait_new(host, n, lambda l: "bypass (05 01) - stopped" in l or "ok: bypassed" in l, 10.0)
        rereads = len([l for _, l in host.lines[n:] if "reading 10 43 again" in l])
        return {"bypassed": bool(b and "ok:" in b[1]), "restored": bool(r and "ok:" in r[1]),
                "no_report_stopped": bool(st and "stopped" in st[1]), "rereads": rereads,
                "toggles_after": len([x for x in tuner.frames_received if x[1][2] == 0x05]) - toggles}
    finally:
        host.close()
        tuner.stop()


def scenario_lock(exe):
    """A sent write with no reply locks the controls until a later read."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        tuner.drop_next_write = True
        host.cmd("control lUp")
        locked = host.wait_for(lambda l: "controls locked" in l, 5.0)
        refused = _do(host, "control lUp")
        unlocked = host.wait_for(lambda l: "controls unlocked" in l, 8.0)
        l_frames = len([x for x in tuner.frames_received if x[1][2] == 0x03])
        return {"locked": bool(locked), "second": refused, "unlocked": bool(unlocked), "l_frames": l_frames}
    finally:
        host.close()
        tuner.stop()



# ------------------------------------------- event-driven refresh (2026-12-22)
# Byte scenarios from the refresh handoff, on the simulated tuner. FA / FB
# here are what the tuner sends; the host never sends them.

def _snap(host):
    import json
    start = len(host.lines); host.cmd("snap")
    r = _wait_new(host, start, lambda l: l.startswith("SNAP "), 3.0)
    return json.loads(r[1][5:]) if r else {}


def _rounds(host):
    return _snap(host).get("refresh", {}).get("rounds", 0)


def _settle(tuner, quiet_s=1.0, timeout=8.0):
    """Wait until the host has sent nothing for quiet_s."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        last = tuner.frames_received[-1][0] if tuner.frames_received else 0
        if tuner.now() - last >= quiet_s:
            return
        time.sleep(0.1)


def scenario_six_presses(exe):
    """Six L presses (2026-12-15 042019): the first and last with an FF
    report, the four between FA FB only; long and short gaps."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        t0 = tuner.now()
        r0 = _rounds(host)
        plan = [("l+", True, 1.5), ("l+", False, 0.3), ("l+", False, 0.3), ("l-", False, 1.5),
                ("l+", False, 1.5), ("l+", True, 0.0)]
        for change, rec, gap in plan:
            while tuner.awake:
                time.sleep(0.01)
            tuner.panel(change, record=rec)
            time.sleep(gap)
        while tuner.awake:
            time.sleep(0.01)
        t_last = tuner.now()
        want = int(tuner.ls * 9.5) / 100.0
        hit = host.wait_for(lambda l: l.startswith("LC ") and abs(float(l.split()[2]) - want) < 0.001
                            and float(l.split()[1]) >= 0, 6.0)
        _settle(tuner, 1.5)
        req = tuner.requests(t0)
        last_lc = [l for _, l in host.lines if l.startswith("LC ")][-1]
        return {"requests": len(req), "rounds": _rounds(host) - r0,
                "final_ok": abs(float(last_lc.split()[2]) - want) < 0.001,
                "shown_after_last_ms": round(hit[0] - t_last * 1000) if hit else None,
                "pending": _snap(host).get("pending")}
    finally:
        host.close()
        tuner.stop()


def scenario_no_self_trigger(exe):
    """After the connect round drains, our own wakes, idle FF reports and
    late FBs start nothing until the 60 s check."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        t0 = tuner.now()
        time.sleep(10.0)
        return {"requests": len(tuner.requests(t0))}
    finally:
        host.close()
        tuner.stop()


def scenario_steady_rf(exe):
    """An over: reports every 200 ms for 5 s, then unkey. Meters only,
    nothing asked; C / L / side and the frequency once after it."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        t0 = tuner.now()
        tuner.rf_on(10)
        time.sleep(5.0)
        t1 = tuner.now()
        tuner.rf_off()
        time.sleep(4.0)
        return {"on_air": len(tuner.requests(t0)) - len(tuner.requests(t1)),
                "after": [q for _, q in tuner.requests(t1)], "pending": _snap(host).get("pending")}
    finally:
        host.close()
        tuner.stop()


def scenario_superseded(exe):
    """A flag change while a C read is on the line, then that (older) reply:
    C stays pending and one merged follow-up reads it again."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        t0 = tuner.now()
        snap0 = _snap(host).get("refresh", {})
        tuner.late_next_read_ms = 600
        tuner.panel("c+", record=False)
        end = time.monotonic() + 5
        while time.monotonic() < end and not any(q == "10 41" for _, q in tuner.requests(t0)):
            time.sleep(0.005)
        time.sleep(0.15)
        with tuner.lock:
            tuner.network ^= 1                  # the network bit changes ...
        tuner.flags_record()                     # ... in a report while the C reply is late
        time.sleep(4.0); _settle(tuner)
        s = _snap(host)
        r = s.get("refresh", {})
        return {"c_reads": sum(1 for _, q in tuner.requests(t0) if q == "10 41"),
                "net_reads": sum(1 for _, q in tuner.requests(t0) if q == "10 43"),
                "net_ok": s.get("networkRead") == ("in" if tuner.network else "bypass"),
                "superseded": r.get("superseded", 0) - snap0.get("superseded", 0),
                "rounds": r.get("rounds", 0) - snap0.get("rounds", 0), "pending": s.get("pending"),
                "c_ok": s.get("lc", {}).get("cPf") == int(tuner.cs * 31 // 2)}
    finally:
        host.close()
        tuner.stop()


def scenario_mode_flags(exe):
    """AUTO / SEMI / AUTO from the front panel: flags 1C, 3C, 1C, shown
    from the reports without a read of 11 14."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        t0 = tuner.now()
        seen = []
        for _ in range(3):
            while tuner.awake:
                time.sleep(0.01)
            tuner.panel("mode", record=True)
            time.sleep(2.0)
            seen.append(_snap(host).get("lc", {}).get("mode"))
        _settle(tuner)
        req = tuner.requests(t0)
        return {"mode_reads": sum(1 for _, q in req if q == "11 14"), "requests": len(req), "modes": seen,
                "sim_mode": "semi" if tuner.mode else "auto"}
    finally:
        host.close()
        tuner.stop()


def scenario_idle_wake_02(exe):
    """An idle wake reporting 0.2 W (FF 00 02 00 00 3C) then FB: no over, no
    TUNE offered."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        tuner.panel(None, record=True, fwd10=2)
        time.sleep(0.05)
        s1 = _snap(host)
        time.sleep(1.5)
        s2 = _snap(host)
        return {"over": "over" in s1 or "overDone" in s2, "tune_ready": s1.get("tuneReady"),
                "rf": s1.get("rfConfirmed")}
    finally:
        host.close()
        tuner.stop()


def scenario_tune_quiet(exe):
    """An AUTO tune (06 01 01 00 ... 06 00 00 10): no reads while it runs,
    one round after it."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        r0 = _rounds(host)
        t0 = tuner.now()
        tuner.auto_tune(2.0)
        time.sleep(2.0)
        t1 = tuner.now()
        time.sleep(3.0); _settle(tuner)
        return {"during": len(tuner.requests(t0)) - len(tuner.requests(t1)), "rounds": _rounds(host) - r0,
                "after": [q for _, q in tuner.requests(t1)]}
    finally:
        host.close()
        tuner.stop()


def scenario_bounded_retry(exe):
    """Reads go unanswered: one retry 2 s on, then nothing until the next
    event or the fallback; nothing written."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        snap0 = _snap(host).get("refresh", {})
        t0 = tuner.now()
        real = tuner.answer
        tuner.answer = lambda b1, b2, b3, b4: None if b1 in (0x10, 0x11) else real(b1, b2, b3, b4)
        tuner.panel("l+", record=True)
        time.sleep(9.0)
        r = _snap(host)
        req = tuner.requests(t0)
        return {"rounds": r.get("refresh", {}).get("rounds", 0) - snap0.get("rounds", 0),
                "retries": r.get("refresh", {}).get("retries", 0) - snap0.get("retries", 0),
                "writes": sum(1 for _, q in req if q[:2] not in ("10", "11")),
                "requests": len(req), "stale": r.get("stale")}
    finally:
        host.close()
        tuner.stop()


def scenario_receive_only(exe):
    """Reads off: panel keys, an over and a tune - not one byte sent."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        _do(host, "reads 0")
        t0 = tuner.now()
        tuner.panel("l+", record=False); time.sleep(1.0)
        tuner.panel("ant", record=True); time.sleep(1.0)
        tuner.rf_on(10); time.sleep(1.5); tuner.rf_off(); time.sleep(1.0)
        tuner.auto_tune(1.0); time.sleep(3.0)
        return {"requests": len(tuner.requests(t0))}
    finally:
        host.close()
        tuner.stop()


REFRESH_SCENARIOS = [scenario_six_presses, scenario_no_self_trigger, scenario_steady_rf, scenario_superseded,
                     scenario_mode_flags, scenario_idle_wake_02, scenario_tune_quiet, scenario_bounded_retry,
                     scenario_receive_only]


SCENARIOS = [scenario_idle_round, scenario_front_panel, scenario_button, scenario_on_air_reads,
             scenario_lost_write, scenario_tune_once, scenario_late_reply, scenario_baud,
             scenario_restore, scenario_restore_power, scenario_handoff_rules, scenario_skipped_reports,
             scenario_lock] + REFRESH_SCENARIOS


# -------------------------------------------------------------------- tests

@pytest.fixture(scope="module")
def exe(tmp_path_factory):
    return build_harness(ROOT, tmp_path_factory.mktemp("mfj"))


def test_idle_round(exe):
    m = scenario_idle_round(exe)
    print(m)
    assert m["wake_while_awake"] == 0 and m["deaf"] == 0 and m["no_fa"] == 0
    assert m["answered"] == m["frames"] and m["frames"] >= 12
    assert m["round_s"] < 3.5


def test_front_panel_shown_fast(exe):
    m = scenario_front_panel(exe)
    print(m)
    assert m["shown_ms"] is not None and m["shown_ms"] < 1500


def test_button(exe):
    m = scenario_button(exe)
    print(m)
    assert m["l_frames"] == 1 and m["shown_ms"] is not None and m["shown_ms"] < 300
    assert m["readback_ms"] is not None and m["readback_ms"] < 800


def test_no_reads_at_key_down(exe):
    m = scenario_on_air_reads(exe)
    print(m)
    # Since 2026-12-30 nothing is asked on the air (test_nothing_asked_on_ssb).
    assert m["on_air_frames"] == 0, m


def test_lost_write_not_resent(exe):
    m = scenario_lost_write(exe)
    print(m)
    assert m["l_frames_sent"] == 1
    assert m["result"] and "not carried out" in m["result"]


def test_tune_sent_once(exe):
    m = scenario_tune_once(exe)
    print(m)
    assert m["tune_frames_sent"] == 1


def test_late_reply_answers_nothing(exe):
    m = scenario_late_reply(exe)
    print(m)
    assert m["lUh"] == m["want_lUh"] and m["cPf"] == m["want_cPf"]


def test_baud_4800_only(exe):
    m = scenario_baud(exe)
    print(m)
    assert not m["unpinned_answered"]
    assert m["found_ms"] is not None and m["answered"] >= 10


def test_bypass_restore(exe):
    m = scenario_restore(exe)
    print(m)
    assert m["bypassed"] and m["restored"] and m["toggles"] == 2


def test_bypass_right_after_restore(exe):
    from concurrent.futures import ThreadPoolExecutor
    with ThreadPoolExecutor(3) as pool:
        for r in pool.map(lambda d: scenario_bypass_after_restore(exe, d), (0.0, 1.0, 1.6)):
            print(r)
            assert "ok" in r["result"] and "busy" in r["again"]
            assert r["restored"] and r["bypassed"] and r["in_order"] and r["toggles"] == 3


def test_one_missed_wake_is_not_no_answer(exe):
    """The tuner misses one wake byte as it falls asleep after an over: read
    again 2 s later, never shown as NO ANSWER. Off for good: shown."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        tuner.rf_on(20); time.sleep(1.0); tuner.rf_off()
        tuner.deaf_wakes = 1
        time.sleep(7.0)
        assert tuner.deaf_wakes == 0, "no wake byte was sent"
        assert not host.logs("not answering")
        assert host.logs("no FA after the wake byte")
        tuner.deaf_wakes = 99
        tuner.rf_on(20); time.sleep(1.0); tuner.rf_off()
        assert host.wait_for(lambda l: "not answering" in l, 12.0)
    finally:
        host.close(); tuner.stop()


def test_handoff_rules(exe):
    m = scenario_handoff_rules(exe)
    print(m)
    assert m["bad_digits"] and "powerunknown" in m["bad_digits"]
    assert m["restore_after_rf"]
    assert m["second_bypassed"], m["second_bypass"]
    assert m["restore_after_band_done"], m["restore_after_band"]
    assert m["store_no_rf"] and "storenorf" in m["store_no_rf"]
    assert m["step_3w"] and "lowpower" in m["step_3w"]
    assert m["to_auto"] and " ok" in m["to_auto"], m
    assert m["relay_off"] and "relayauto" in m["relay_off"]


def test_skipped_reports(exe):
    m = scenario_skipped_reports(exe)
    print(m)
    assert m["bypassed"] and m["restored"]
    assert m["no_report_stopped"] and m["rereads"] == 2 and m["toggles_after"] == 0


def test_lock_after_lost_write(exe):
    m = scenario_lock(exe)
    print(m)
    assert m["locked"] and m["second"] and "locked" in m["second"] and m["unlocked"] and m["l_frames"] == 1


def test_restore_needs_fresh_zero_power(exe):
    m = scenario_restore_power(exe)
    print(m)
    assert m["stopped"] and m["toggles"] == 1

# ---------------------------------------------------------------- nothing is asked on the air (2026-12-30)

def _sent(tuner, t0, t1=None):
    """Everything the host put on the line in the window: frames and lone wakes."""
    t1 = t1 if t1 is not None else tuner.now()
    return [e for e in list(tuner.host_bytes) if t0 <= e < t1]


def _reads(tuner, t0):
    return [q for _, q in tuner.requests(t0)]


def _ssb(tuner, words):
    for on, gap in words:
        tuner.rf_on(60)
        time.sleep(on)
        tuner.rf_off()
        time.sleep(gap)


SSB = [(0.5, 0.3), (0.4, 0.7), (0.9, 1.0), (0.3, 0.2), (0.6, 2.6), (0.5, 0.4), (0.4, 3.4), (0.7, 0.5)]


def test_nothing_asked_on_ssb(exe):
    """A long SSB over, pauses of up to 3.4 s, a recall in it: not one byte
    to the tuner; after unkey C / L / side once, and the page is right."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        host.cmd("tx 1")
        time.sleep(0.15)
        t0 = tuner.now()
        tuner.rf_on(60)
        time.sleep(0.4)
        tuner.cs += 9                      # the recall: no frame, no flag
        tuner.rf_off()
        time.sleep(0.3)
        for _ in range(2):
            _ssb(tuner, SSB)
        t1 = tuner.now()
        assert _sent(tuner, t0, t1) == [], len(_sent(tuner, t0, t1))
        host.cmd("tx 0")
        want = tuner.cs * 31 // 2
        hit = host.wait_for(lambda l: l.startswith("LC ") and float(l.split()[3]) == want, 3.0)
        assert hit and hit[0] / 1000 - t1 < 1.5, hit
        time.sleep(1.5)
        req = _reads(tuner, t1)
        assert sorted(req) == sorted(["10 41", "10 42", "11 02", "11 80"]), req
    finally:
        host.close()
        tuner.stop()


def test_tick_box_brings_the_reads_back(exe):
    """'No tuner reads while transmitting' off: asked on the air as before;
    on again, still keyed: quiet at once."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        host.cmd("quiet 0")
        host.cmd("tx 1")
        time.sleep(0.2)
        t0 = tuner.now()
        _ssb(tuner, SSB)
        assert len(_reads(tuner, t0)) >= 6, _reads(tuner, t0)
        host.cmd("quiet 1")
        time.sleep(1.0)                    # what was on its way
        t1 = tuner.now()
        _ssb(tuner, SSB)
        assert _sent(tuner, t1) == []
        host.cmd("tx 0")
        time.sleep(3.0)
        assert "10 41" in _reads(tuner, t1)
    finally:
        host.close()
        tuner.stop()


def test_nothing_asked_with_another_radio(exe):
    """Power with the radio not known to be keyed: quiet through the pauses
    between words, read once the power has been gone for 2 s."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        t0 = tuner.now()
        _ssb(tuner, [w for w in SSB if w[1] < 1.5] * 2)
        t1 = tuner.now()
        assert _sent(tuner, t0, t1) == []
        time.sleep(3.5)
        assert "10 41" in _reads(tuner, t1)
    finally:
        host.close()
        tuner.stop()


def test_operator_step_on_the_air_while_keyed(exe):
    """FlexWeb's own L up on a carrier, the radio keyed: done and shown at once."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        host.cmd("tx 1")
        tuner.rf_on(10)
        time.sleep(1.5)
        t0 = tuner.now()
        want = int((tuner.ls + 1) * 9.5) / 100.0
        host.cmd("control lUp")
        hit = host.wait_for(lambda l: l.startswith("LC ") and abs(float(l.split()[2]) - want) < 0.001, 3.0)
        assert hit and hit[0] / 1000 - t0 < 1.5, hit
        time.sleep(1.0)
        t1 = tuner.now()
        time.sleep(4.0)
        assert _sent(tuner, t1) == []       # its check done, quiet again
        tuner.rf_off()
        host.cmd("tx 0")
    finally:
        host.close()
        tuner.stop()


def test_tune_reads(exe):
    """The operator's TUNE is read back on the air, once. The tuner's own
    AUTO tune is read after unkey, StickyTune with it."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        host.cmd("tx 1")
        tuner.rf_on(10)
        time.sleep(1.2)
        t0 = tuner.now()
        host.cmd("tune")
        assert host.wait_for(lambda l: "tune finished" in l, 5.0)
        time.sleep(2.0)
        reads = [r for r in _reads(tuner, t0) if not r.startswith("06")]
        assert sorted(reads) == ["10 41", "10 42", "11 02"], reads
        t1 = tuner.now()
        assert {"cPf", "lUh"} <= set(_snap(host)["lc"])
        tuner.auto_tune()
        time.sleep(4.0)
        assert _sent(tuner, t1) == []
        assert not {"cPf", "lUh", "cSide"} & set(_snap(host)["lc"]), "the setting before the tune is still shown"
        tuner.rf_off()
        host.cmd("tx 0")
        t2 = tuner.now()
        time.sleep(2.5)
        assert {"10 41", "10 42", "11 02", "11 05"} <= set(_reads(tuner, t2)), _reads(tuner, t2)
        assert {"cPf", "lUh", "cSide"} <= set(_snap(host)["lc"]), _snap(host)["lc"]
    finally:
        host.close()
        tuner.stop()


def test_each_reading_reaches_the_meter(exe):
    """A steady carrier: every report is a new reading for the page (atMs),
    though the power is the same."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        host.cmd("tx 1")
        tuner.rf_on(30)
        time.sleep(1.0)
        seen = set()
        for _ in range(8):
            live = _snap(host)["live"]
            assert live["watts"] == 30
            seen.add(live["atMs"])
            time.sleep(0.25)
        assert len(seen) >= 7, seen
        host.cmd("tx 0")
    finally:
        host.close()
        tuner.stop()


def test_status_from_reports_alone(exe):
    """Bypass, antenna and mode pressed at the front panel: shown from the
    tuner's own report, never asked for."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        t0 = tuner.now()
        s = _snap(host)
        assert s["networkRead"] == "in" and s["lc"]["antenna"] == 1 and s["lc"]["mode"] == "semi", s
        for what in ("net", "ant", "mode"):
            tuner.panel(what)
            time.sleep(2.5)
        s = _snap(host)
        assert s["networkRead"] == "bypass" and s["lc"]["antenna"] == 2 and s["lc"]["mode"] == "auto", s
        req = set(_reads(tuner, t0))
        assert not req & {"10 43", "10 44", "11 03", "11 14"}, req
    finally:
        host.close()
        tuner.stop()


def test_keyed_during_a_round(exe):
    """MOX in the middle of the connect round: only the read already on its
    way; the rest after unkey."""
    tuner = Tuner()
    host = Host(exe, tuner)
    try:
        deadline = time.monotonic() + 8
        while len(tuner.frames_received) < 3 and time.monotonic() < deadline:
            time.sleep(0.005)
        host.cmd("tx 1")
        time.sleep(0.3)
        t0 = tuner.now()
        _ssb(tuner, SSB[:5])
        t1 = tuner.now()
        assert _sent(tuner, t0, t1) == []
        host.cmd("tx 0")
        time.sleep(6.0)
        got = set(_reads(tuner, 0))
        assert {"10 41", "10 42", "11 02", "11 03", "11 05", "11 06", "11 08", "11 14", "11 16", "11 80"} <= got, got
    finally:
        host.close()
        tuner.stop()


if __name__ == "__main__" and len(sys.argv) == 3 and sys.argv[1] == "--compare":
    rev = sys.argv[2]
    with tempfile.TemporaryDirectory() as d:
        old = Path(d) / "old"
        for f in ("include/mfj998connection.h", "include/mfj998protocol.h", "src/mfj998connection.cpp",
                  "src/mfj998protocol.cpp"):
            (old / f).parent.mkdir(parents=True, exist_ok=True)
            (old / f).write_bytes(subprocess.run(["git", "show", f"{rev}:{f}"], cwd=ROOT,
                                                 capture_output=True, check=True).stdout)
        builds = {"old " + rev: build_harness(old, Path(d)), "new": None}
        (Path(d) / "new").mkdir()
        builds["new"] = build_harness(ROOT, Path(d) / "new")
        for sc in SCENARIOS:
            for name, x in builds.items():
                print(f"{sc.__name__:24s} {name:12s} {sc(x)}", flush=True)


def test_tune_window(exe):
    m = scenario_tune_window(exe)
    print(m)
    assert m["idle"] == "norf"
    assert m["ready_50"] is True, m
    assert m["step_50"] and "power" in m["step_50"]
    assert m["tune_120"] and "tunepower" in m["tune_120"]
    assert m["speech_ready"] and not any(m["speech_ready"]), m["speech_ready"]
    assert m["speech_tune"] and "notsteady" in m["speech_tune"]


def scenario_high_power(exe):
    """Power over 1000 W (the A digit), the overpower bypass, and the
    amp relay / AUTO interlock from SEMI (findings of 2026-12-21)."""
    import json
    tuner = Tuner()
    host = Host(exe, tuner)
    out = {}
    def snap():
        start = len(host.lines); host.cmd("snap")
        r = _wait_new(host, start, lambda l: l.startswith("SNAP "), 3.0)
        return json.loads(r[1][5:]) if r else {}
    try:
        time.sleep(7.0)
        tuner.rf_on(1200)
        time.sleep(1.0)
        s = snap()
        out["unknown_1200"] = bool(s.get("powerUnknown"))
        tuner.rf_on(1600)
        time.sleep(0.8)
        with tuner.lock:
            tuner.network = 0                  # 1C -> 0C right after A6 00
        time.sleep(0.8)
        tuner.rf_off()
        time.sleep(0.5)
        s = snap()
        out["bypass_w"] = s.get("overpowerBypassW")
        out["log"] = any("overpower bypass" in l for _, l in host.lines)
        time.sleep(1.5)
        # SEMI: the relay may be disabled; then AUTO is refused; enabling
        # it again re-reads StickyTune (the tuner turns it off).
        out["relay_off"] = _do(host, "control ampRelay 0")
        time.sleep(1.5)
        out["auto_off"] = _do(host, "control mode auto")
        time.sleep(1.0)
        out["relay_on"] = _do(host, "control ampRelay 1")
        return out
    finally:
        host.close()
        tuner.stop()


def test_high_power(exe):
    m = scenario_high_power(exe)
    print(m)
    assert m["unknown_1200"] is False, m
    assert m["bypass_w"] and m["bypass_w"] >= 1500, m
    assert m["log"]
    assert m["relay_off"] and " ok" in m["relay_off"], m
    assert m["auto_off"] and "autorelay" in m["auto_off"], m
    assert m["relay_on"] and " ok" in m["relay_on"], m


def test_tune_label(exe):
    m = scenario_tune_label(exe)
    print(m)
    assert m["auto"] == (True, "auto")
    assert m["tune"] and " ok" in m["tune"]
    assert m["ours"] == (True, "flexweb")


def test_store_ack(exe):
    m = scenario_store_ack(exe)
    print(m)
    assert m["result"] and " ok" in m["result"]
    assert m["log"] and "acknowledged by the tuner" in m["log"]


def test_refresh_six_presses(exe):
    m = scenario_six_presses(exe)
    print(m)
    assert m["final_ok"] and m["shown_after_last_ms"] is not None and m["shown_after_last_ms"] < 1500, m
    assert not m["pending"], m
    assert m["rounds"] <= 6, m           # rapid bursts merge


def test_refresh_no_self_trigger(exe):
    m = scenario_no_self_trigger(exe)
    print(m)
    assert m["requests"] == 0, m


def test_refresh_steady_rf(exe):
    m = scenario_steady_rf(exe)
    print(m)
    assert m["on_air"] == 0, m
    assert sorted(m["after"]) == ["10 41", "10 42", "11 02", "11 80"], m
    assert not m["pending"], m


def test_refresh_superseded(exe):
    m = scenario_superseded(exe)
    print(m)
    assert m["superseded"] >= 1 and m["c_reads"] >= 2 and m["net_reads"] == 0, m
    assert m["net_ok"], m                # from the report
    assert not m["pending"] and m["c_ok"], m


def test_refresh_mode_flags(exe):
    m = scenario_mode_flags(exe)
    print(m)
    assert m["mode_reads"] == 0 and m["modes"] == ["auto", "semi", "auto"], m   # the report says it
    assert m["modes"][-1] == m["sim_mode"], m


def test_refresh_idle_wake(exe):
    m = scenario_idle_wake_02(exe)
    print(m)
    assert not m["over"] and not m["tune_ready"] and not m["rf"], m


def test_refresh_tune_quiet(exe):
    m = scenario_tune_quiet(exe)
    print(m)
    assert m["during"] == 0 and m["rounds"] == 1, m


def test_refresh_bounded_retry(exe):
    m = scenario_bounded_retry(exe)
    print(m)
    assert m["writes"] == 0 and m["retries"] == 1 and m["rounds"] == 2, m
    assert m["stale"], m


def test_refresh_receive_only(exe):
    m = scenario_receive_only(exe)
    print(m)
    assert m["requests"] == 0, m


# --- the 2026-12-22 review of logs, handoffs and manual -----------------

class SlowFa(Tuner):
    """FA 250 ms after the 00 (the handoff allows about 350 ms)."""
    stays = True                       # awake for its usual ~100 ms after FA; else FB at once
    def _late(self):
        if self.stays:
            self.last_rx = self.now()
        self.wake("host 00 (slow)")

    def on_byte(self, b):
        t = self.now()
        if not self.awake and b == 0x00 and t - self.last_fb > 0.010 and self.host_baud() == self.baud:
            self.last_rx = t
            self.at(0.25, self._late)
            return None
        return Tuner.on_byte(self, b)


class SplitRecords(Tuner):
    """Each FF report in two pieces 8 ms apart, as a USB adapter delivers it."""
    held = None                        # one line: what comes meanwhile goes after the tail
    def send(self, data, what=""):
        if self.held is not None:
            self.held.append((data, what))
        elif data[:1] == b"\xFF" and len(data) == 6:
            Tuner.send(self, data[:2], what)
            self.held = [(data[2:], "record tail")]
            self.at(0.008, self._tail)
        else:
            Tuner.send(self, data, what)

    def _tail(self):
        held, self.held = self.held, None
        Tuner.send(self, *held[0])
        for d, w in held[1:]:
            self.send(d, w)


def _writes(tuner, since):
    return [f for _, f in tuner.requests(since) if not f.startswith(("10", "11"))]


def test_no_relay_write_in_a_pause(exe):
    """The tuner sleeps in every SSB pause: nothing may switch there, nor for
    1.5 s after the over; after that it may."""
    tuner = Tuner(); host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        tuner.rf_on(50); time.sleep(1.0); tuner.rf_off()
        end = time.monotonic() + 1.0
        while tuner.awake and time.monotonic() < end:
            time.sleep(0.01)
        assert not tuner.awake
        time.sleep(0.05)
        t0 = tuner.now()
        for c in ("control cUp", "control cSide", "control mode auto",
                  "control ampRelay 0", "bypass"):
            assert "refused rf" in _do(host, c), c
        assert not _writes(tuner, t0)
        time.sleep(2.5)
        assert " ok" in _do(host, "control cUp")
    finally:
        host.close(); tuner.stop()


def test_step_not_on_stale_power(exe):
    """The key-down record repeats the last over's 10 W while 1500 W is on
    its way: no step goes out, pressed just before or just after key-down."""
    tuner = Tuner(); host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        for before in (False, True):
            tuner.rf_on(10); time.sleep(1.0); tuner.rf_off(); time.sleep(3.0)
            t0 = tuner.now()
            if before:
                host.cmd("control cUp")
            with tuner.lock:
                tuner.rf, tuner.rf_watts, tuner.awake, tuner.fb_at = True, 1500.0, True, None
                tuner.send(b"\xFA", "FA")
                tuner.record(100, 0)
                tuner.next_record = tuner.now() + 0.200
            time.sleep(0.03)
            if not before:
                assert "refused" in _do(host, "control cUp")
            time.sleep(1.0)
            assert not _writes(tuner, t0), before
            tuner.rf_off(); time.sleep(3.0)
    finally:
        host.close(); tuner.stop()


def test_relay_interlock_uses_live_flags(exe):
    """AUTO from the front panel: AMP BYP OFF is refused before the mode is read."""
    tuner = Tuner(); host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        assert tuner.mode == 1
        tuner.panel("mode")
        time.sleep(0.25)
        assert "refused relayauto" in _do(host, "control ampRelay 0")
        assert tuner.relay == 1
    finally:
        host.close(); tuner.stop()


def test_slow_wake_answer(exe):
    tuner = SlowFa(); host = Host(exe, tuner)
    try:
        time.sleep(12.0)
        r = _snap(host)["refresh"]
        print(r)
        assert r["reads"] >= 10 and r["failed"] == 0 and r["rounds"] <= 3
    finally:
        host.close(); tuner.stop()


def test_no_wake_loop(exe):
    """A tuner that sleeps again before any frame: a few tries, not a loop
    (each late FA was taken for a front-panel key and started a new round)."""
    tuner = SlowFa(); tuner.stays = False; host = Host(exe, tuner)
    try:
        time.sleep(20.0)
        r = _snap(host)["refresh"]
        print(r)
        assert r["rounds"] <= 6
    finally:
        host.close(); tuner.stop()


def test_split_reports(exe):
    tuner = SplitRecords(); host = Host(exe, tuner)
    try:
        time.sleep(7.0)
        for _ in range(6):
            tuner.panel("l+"); time.sleep(2.0)
        r = _snap(host)["refresh"]
        print(r)
        assert r["failed"] == 0 and not host.logs("unexpected")
    finally:
        host.close(); tuner.stop()


def test_lost_sleep_byte(exe):
    """An FA whose FB is lost: the reads and controls come back by themselves."""
    tuner = Tuner(); host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        t0 = tuner.now()
        tuner.send(b"\xFA", "FA")
        time.sleep(65.0)                   # the 60 s check at the latest
        assert host.logs("no FB after the tuner's wake")
        assert len(tuner.requests(t0)) >= 10
        time.sleep(1.0)
        assert " ok" in _do(host, "control cUp")
    finally:
        host.close(); tuner.stop()


def test_missed_tune_start(exe):
    """2026-12-22 00:08:05 (160 m): the tuner began a tune at key-down, its
    06 01 never came, and three reads went into it. Nothing may be sent until
    it reports again; the SWR it ended with is kept."""
    tuner = Tuner(); tuner.tune_result = 0x26; host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        tuner.rf_on(19)
        time.sleep(0.35)
        tuner.auto_tune(secs=8.0, announce=False)
        t0 = tuner.now(); time.sleep(0.05); t1 = tuner.now()
        time.sleep(7.5)
        assert not tuner.requests(t1), tuner.requests(t1)
        assert not host.logs("no FB after the tuner's wake")
        time.sleep(1.5)
        assert not tuner.requests(t1), tuner.requests(t1)      # still keyed
        tuner.rf_off(); time.sleep(3.5)
        assert "10 41" in [q for _, q in tuner.requests(t1)], "read after unkey"
        s = _snap(host)
        assert s["lastTune"]["swr"] == 2.6 and s["targetSwr"] == 1.5, s
    finally:
        host.close(); tuner.stop()


def test_tune_start_during_a_read(exe):
    """A tune start that comes while a read is in flight is logged, shown at
    once and stops the reads."""
    tuner = Tuner(); host = Host(exe, tuner)
    try:
        time.sleep(7.0); _settle(tuner)
        tuner.rf_on(19)
        time.sleep(1.5)
        end = time.monotonic() + 3.0
        t0 = tuner.now()
        host.cmd("control lUp")
        while not tuner.requests(t0) and time.monotonic() < end:
            time.sleep(0.002)              # the step or its read-back is on its way
        assert tuner.requests(t0)
        tuner.auto_tune(secs=3.0)
        time.sleep(0.05); t1 = tuner.now()
        assert host.logs("tune started by AUTO")
        time.sleep(2.5)
        assert _snap(host)["tuning"]
        assert not tuner.requests(t1), tuner.requests(t1)
    finally:
        host.close(); tuner.stop()
