"""The S meter has the Highest polling slot to itself (punch list 96).

The cachingQueue gives the Highest priority every other tick (140 ms on a
LAN rig); everything at Highest shares that slot in turn. The IC-7610's rig
file had the S meter on both receivers plus Overflow Status there, so the
main S meter came every 420 ms while the scope drew every 120 ms. The web
server keeps receiver 0's reading only (webServer::receiveCache), so a sub
receiver S meter poll is wasted. Every rig file that polls the S meter at
Highest must poll it for receiver 0 only, and nothing else at Highest."""
import configparser
from pathlib import Path

RIGS = Path(__file__).resolve().parent.parent / "rigs"


def _periodic(path):
    cp = configparser.RawConfigParser(strict=False)
    cp.optionxform = str
    cp.read(path, encoding="utf-8")
    rx = 1
    for sect in cp.sections():
        if cp.has_option(sect, "NumberOfReceivers"):
            rx = int(cp.get(sect, "NumberOfReceivers") or 1)
    items = {}
    for sect in cp.sections():
        for key, val in cp.items(sect):
            parts = key.split("\\")
            if len(parts) == 3 and parts[0] == "Periodic":
                items.setdefault(parts[1], {})[parts[2]] = val
    return list(items.values()), rx


def test_s_meter_alone_in_the_highest_slot():
    bad = []
    for rig in sorted(RIGS.glob("*.rig")):
        per, rx = _periodic(rig)
        highest = [p for p in per if p.get("Priority") == "Highest"]
        smeter = [p for p in highest if p.get("Command") == "S Meter"]
        if not smeter:
            continue
        others = [p.get("Command") for p in highest if p.get("Command") != "S Meter"]
        if others:
            bad.append(f"{rig.name}: shares Highest with {others}")
        # VFO -1 = every receiver: the same single poll on a one-receiver rig.
        if any(p.get("VFO") != "0" and not (p.get("VFO") == "-1" and rx == 1) for p in smeter):
            bad.append(f"{rig.name}: S Meter polled for VFO {[p.get('VFO') for p in smeter]}, not 0")
    assert not bad, "\n".join(bad)


def test_rf_gain_polled_for_main_only():
    """The web server drops receiver 1's RF Gain (punch list 97), so a
    second-receiver poll is wasted. The IC-7610 and IC-7760 polled it on
    both receivers at High, a third of that slot with TX status, while every
    other rig polls it at Medium for receiver 0 (punch list 98)."""
    bad = []
    for rig in sorted(RIGS.glob("*.rig")):
        per, rx = _periodic(rig)
        for p in per:
            if p.get("Command") != "RF Gain":
                continue
            if p.get("VFO") != "0" and not (p.get("VFO") == "-1" and rx == 1):
                bad.append(f"{rig.name}: RF Gain polled for VFO {p.get('VFO')}, not 0")
            if p.get("Priority") in ("Highest", "High"):
                bad.append(f"{rig.name}: RF Gain polled at {p.get('Priority')}")
    assert not bad, "\n".join(bad)
