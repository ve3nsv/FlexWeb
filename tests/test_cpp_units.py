"""Build and run the self-contained C++ unit tests (no rig, no server).

Each entry is a test program under tests/ plus the sources it needs.  They
link only against Qt5Core, so a plain g++ + pkg-config is enough.
"""

import shutil
import subprocess
from pathlib import Path

import pytest


ROOT = Path(__file__).resolve().parents[1]

UNITS = {
    # WSJT-X NetworkMessage serialization, checked by deserializing with Qt's
    # own schema-3 representation.
    "wsjtx_protocol": ["src/wsjtxmessage.cpp"],
    # ADIF parse/append/rewrite, chronological index, paging, merge.
    "logbook": ["src/logbook.cpp"],
    # Terminal status page layout at every terminal size.
    "consolestatus": ["src/consolestatus.cpp"],
    # FlexRadio SmartSDR line parser, VITA-49 decoders, DAX TX packets.
    "flexprotocol": ["src/radio/flexprotocol.cpp"],
    # RF-KIT (RF2K-S) amplifier REST/JSON codec.
    "rfkitprotocol": ["src/rfkitprotocol.cpp"],
    # MFJ-998 IntelliTuner serial codec, against bytes from real captures.
    "mfj998protocol": ["src/mfj998protocol.cpp"],
    # Windows launcher helpers: wfweb command line composed from the form,
    # and the server log lines the launcher reacts to.
    "launcher": ["launcher/src/launchconfig.cpp", "launcher/src/logparser.cpp",
                 "launcher/src/portowner.cpp"],
    # Web login: PBKDF2 hashes, users, sessions, cookie parsing, lockout.
    "webauth": ["src/webauth.cpp"],
    # Callsign lookup for access requests: zip reader, ISED list, HamQTH / QRZ XML.
    # The LAN rig address as typed: "--lan host", URLs, ports, slashes.
    "lanhost": [],
    # The voice into and out of YSF / P25 at one loudness.
    "voiceleveller": [],
    # The --radio profiles: one server, several radios (punch list 73).
    "radioprofile": [],
    # Remote receiver as the RX antenna: KiwiSDR / UberSDR wire (punch list 103).
    "remoterxprotocol": ["src/remoterxprotocol.cpp"],
    "calllookup": ["src/calllookupparse.cpp", "src/thirdparty/tinf/tinflate.c", "src/thirdparty/tinf/crc32.c"],
    # Receiver voting: a simulated net heard on four receivers (delays,
    # jitter, AGC, static, fading, a stalled stream).
    "rxvoter": ["src/rxvoter.cpp"],
}

# Units that simulate minutes of audio: built optimised.
OPTIMISE = {"rxvoter", "voiceleveller"}

# Units that need more than Qt5Core.
MODULES = {"webauth": ["Qt5Core", "Qt5Network"], "calllookup": ["Qt5Core", "Qt5Network"]}


@pytest.mark.parametrize("unit", sorted(UNITS))
def test_cpp_unit(unit, tmp_path):
    if not shutil.which("g++") or not shutil.which("pkg-config"):
        pytest.skip("C++ compiler/pkg-config unavailable")
    flags = subprocess.run(
        ["pkg-config", "--cflags", "--libs", *MODULES.get(unit, ["Qt5Core"])],
        check=False,
        capture_output=True,
        text=True,
    )
    if flags.returncode:
        pytest.skip("Qt5 development package unavailable")

    executable = tmp_path / f"{unit}_test"
    command = [
        "g++", "-std=c++17", "-fPIC", *(["-O2"] if unit in OPTIMISE else []),
        "-I", str(ROOT / "include"),
        str(ROOT / "tests" / f"{unit}_test.cpp"),
        *(str(ROOT / src) for src in UNITS[unit]),
        *flags.stdout.split(),
        "-o", str(executable),
    ]
    subprocess.run(command, check=True, cwd=ROOT)
    env = None
    if unit == "webauth":
        # QSettings writes here: keep the real user's settings out of it.
        import os
        # WFWEB_CONFIG_DIR too: conftest.py points every test at one shared
        # empty directory, and the users this test adds must not land there.
        env = dict(os.environ, HOME=str(tmp_path), XDG_CONFIG_HOME=str(tmp_path / "cfg"),
                   WFWEB_CONFIG_DIR=str(tmp_path))
    subprocess.run([str(executable)], check=True, cwd=ROOT, env=env)
