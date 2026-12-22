"""Yaesu and Kenwood over a USB CAT port that goes away and comes back, a
close while transmitting, the Yaesu tuner state and odd Kenwood replies
(audit 1.16, section 9). tests/mock_yaesu_rig.py on a pseudo-terminal, from
rigs/FT-991A.rig and rigs/TS-590SG.rig."""

import os
import subprocess
import sys
import time
from pathlib import Path

import pytest
import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_yaesu_rig import MockYaesuRig  # noqa: E402
from test_web_login import WFWEB_BIN, PROJECT_ROOT, _free_port, _wait  # noqa: E402

pytestmark = pytest.mark.skipif(not sys.platform.startswith("linux"), reason="pseudo-terminal test runs on Linux")


class Kenwood(MockYaesuRig):
    """TS-590SG: TX; and RX; key and unkey, IF; carries the PTT state."""

    def __init__(self, rig_file, link):
        self.ptt = False
        super().__init__(rig_file, link)
        self.values.update({"ID": "023", "FA": "00014200000", "FB": "00007100000", "MD": "2"})

    def _reply(self, c):
        if c in ("TX", "TX0", "TX1", "RX"):
            self.ptt = c != "RX"
            return None
        if c == "IF":
            return "IF" + "00014200000" + " " * 5 + "+0000" + "00000" + ("1" if self.ptt else "0") + "2000000 "
        return super()._reply(c)


class Yaesu(MockYaesuRig):
    @property
    def ptt(self):
        return self.values["TX"] != "0"


class Server:
    def __init__(self, tmp_path, cls, rig_file, manufacturer):
        self.rig = cls(PROJECT_ROOT / "rigs" / rig_file, tmp_path / "ttyRig")
        env = dict(os.environ, HOME=str(tmp_path), XDG_CONFIG_HOME=f"{tmp_path}/.config", WFWEB_NO_TUI="1",
                   WFWEB_CONFIG_DIR=str(tmp_path))
        port = _free_port()
        self.rest = f"http://127.0.0.1:{port + 1}/api/v1/radio"
        self.log = tmp_path / "wfweb.log"
        self.proc = subprocess.Popen([str(WFWEB_BIN), "-p", str(port), "-l", str(self.log), "--manufacturer", manufacturer,
                                      "--serial-port", self.rig.slave_name],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)

    def get(self, what):
        return requests.get(f"{self.rest}/{what}", timeout=2).json()

    def hz(self):
        return self.get("frequency").get("hz")

    def key(self):
        requests.put(f"{self.rest}/ptt", json={"transmitting": True}, timeout=5)
        assert _wait(lambda: self.rig.ptt, timeout=5), self.text()

    def text(self):
        return self.log.read_text(errors="replace")[-3000:] if self.log.exists() else ""

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


@pytest.fixture(params=["yaesu", "kenwood"])
def server(request, tmp_path):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    s = Server(tmp_path, Yaesu, "FT-991A.rig", "2") if request.param == "yaesu" else \
        Server(tmp_path, Kenwood, "TS-590SG.rig", "1")
    s.name = request.param
    try:
        assert _wait(lambda: s.hz() == 14_200_000, timeout=40), s.text()
        yield s
    finally:
        s.close()
        s.rig.close()


def test_unplugged_on_air_and_back(server):
    s = server
    s.key()
    time.sleep(1)
    s.rig.unplug()
    assert _wait(lambda: s.get("ptt").get("transmitting") is False, timeout=4), "still shown transmitting"
    assert "is gone" in s.text()
    time.sleep(1)
    n = len(s.rig.commands)
    s.rig.replug()
    assert _wait(lambda: not s.rig.ptt, timeout=8), s.text()
    off = "TX0" if s.name == "yaesu" else "RX"
    assert s.rig.commands[n] == off, s.rig.commands[n:n + 5]
    keys = ("TX1", "TX2") if s.name == "yaesu" else ("TX", "TX0", "TX1")   # a Yaesu's bare TX is a status read
    assert not [c for c in s.rig.commands[n:] if c in keys], "keyed again"
    s.rig.values["FA"] = "007100000" if s.name == "yaesu" else "00007100000"
    assert _wait(lambda: s.hz() == 7_100_000, timeout=8), s.text()


def test_close_while_keyed_unkeys(server):
    s = server
    s.key()
    s.close()
    time.sleep(0.3)
    assert not s.rig.ptt


def test_odd_replies(server):
    s = server
    if s.name == "yaesu":
        # Tuner on (AC 010), tuning (011), off.
        for reply, shown in (("010", 1), ("011", 2), ("000", 0)):
            s.rig.values["AC"] = reply
            assert _wait(lambda: s.get("tx").get("tuner") == shown, timeout=10), s.get("tx")
        return
    # A command the rig file does not have, right behind an IF that says
    # receive, with a 1 where IF has its PTT; and an IF cut short.
    odd = (s.rig._reply("IF") + ";ZZ" + "0" * 24 + "1000000000;IF000142;").encode()
    seen = []
    for _ in range(30):
        os.write(s.rig.master, odd)
        time.sleep(0.03)
        seen.append(s.get("ptt").get("transmitting"))
    assert not any(seen), "taken for the IF before it: transmitting"
    assert s.hz() == 14_200_000
