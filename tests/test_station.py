"""One operator, one radio: with several --radio profiles every radio has a
FlexWeb of its own behind one port (stationfront), the first to operate a
radio has it, everyone else listens, and an administrator can take it over."""
import asyncio
import json
import os
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path
from types import SimpleNamespace

import pytest
import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_flex_radio import MockFlexRadio  # noqa: E402
from mock_radio import MockIcomRadio  # noqa: E402
from test_radio_access import _login  # noqa: E402
from test_radio_switch import _free_port, _wait  # noqa: E402
from test_web_login import WFWEB_BIN, _Reader, _ws, _ws_send  # noqa: E402

requests.packages.urllib3.disable_warnings()
HOLD, WARN = 3.0, 2.0


class Page:
    """A browser's connection, read all the time: the newest message of each type."""
    def __init__(self, port, cookie, path):
        self.status, self.sock, buf = _ws(port, cookie, path)
        self.last, self.seen, self.closed = {}, [], False
        self._r = _Reader(self.sock, buf)
        if " 101" in self.status:
            threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        try:
            while not self.closed:
                t = time.monotonic()
                for text in self._r.frames(1.0):
                    try:
                        m = json.loads(text)
                    except ValueError:
                        continue
                    self.last[m.get("type")] = m
                    self.seen.append(m)
                if time.monotonic() - t < 0.8:
                    break                        # the server ended it
        except (OSError, ValueError):
            pass
        self.closed = True

    def send(self, **cmd):
        _ws_send(self.sock, cmd)

    def close(self):
        self.closed = True
        self.sock.close()

    def station(self):
        """Who has the radio, as this page was last told."""
        for m in reversed(self.seen):
            if m.get("type") == "station":
                return m
            if m.get("type") == "rigInfo" and "station" in m:
                return m["station"]
        return {}

    def radios(self):
        for m in reversed(self.seen):
            if "radios" in m:
                return m["radios"]
        return []


@pytest.fixture
def station(tmp_path, request):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    loop = asyncio.new_event_loop()
    flex, icom = MockFlexRadio(), MockIcomRadio()
    loop.run_until_complete(flex.start())
    loop.run_until_complete(icom.start())
    threading.Thread(target=loop.run_forever, daemon=True).start()
    root = tmp_path / "root"             # FUNC > SERVER > UPGRADE (test_server_upgrade.py)
    (root / "var/lib/flexweb/request").mkdir(parents=True)
    (root / "usr/share/flexweb").mkdir(parents=True)
    (root / "usr/share/flexweb/build.json").write_text(json.dumps(
        {"build": 10, "ready": 1, "base": "http://127.0.0.1:9/", "manifest": "x.json"}))
    env = dict(os.environ, HOME=str(tmp_path), WFWEB_CONFIG_DIR=str(tmp_path), WFWEB_NO_TUI="1", FLEXWEB_UPGRADE_ROOT=str(root),
               WFWEB_CLAIM_HOLD_MS=str(int(HOLD * 1000)), WFWEB_TAKE_WARN_MS=str(int(getattr(request, "param", WARN) * 1000)))
    for u in ("alex", "sam", "kim", "lee"):
        subprocess.run([str(WFWEB_BIN), "--add-user", u], input=f"{u}-password-1\n".encode(), env=env, check=True,
                       timeout=20, capture_output=True)
    users = tmp_path / "webusers.ini"
    users.write_text(users.read_text() + "\n[roles]\nalex=admin\nsam=operator\nkim=operator\nlee=listener\n")
    port = _free_port()
    log = tmp_path / "wfweb.log"
    proc = subprocess.Popen(
        [str(WFWEB_BIN), "-p", str(port), "-s", str(tmp_path / "wfweb.ini"), "-l", str(log), "--on-demand", "2",
         "--logbook", str(tmp_path / "log.adi"), "--guest-view",
         "--radio", f"name=My Flex;type=flex;host=127.0.0.1;port={flex.control_port};audioport={flex.vita_port}",
         "--radio", f"name=IC-7610;type=icomlan;host=127.0.0.1;port={icom.control_port};user=testuser;pass=testpass"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    pages = []

    def tail():
        return "".join(f"\n--- {p.name}\n" + p.read_text(errors="replace")[-3500:] for p in sorted(tmp_path.glob("wfweb*.log")))

    def page(user, path):
        p = Page(port, s.cookies.get(user), path)
        assert " 101" in p.status, p.status + tail()
        pages.append(p)
        return p
    s = SimpleNamespace(port=port, flex=flex, icom=icom, proc=proc, tail=tail, page=page, cookies={}, dir=tmp_path,
                        flexlog=tmp_path / "wfweb-My-Flex.log", icomlog=tmp_path / "wfweb-IC-7610.log")
    try:
        assert _wait(lambda: log.exists() and "every radio's FlexWeb is up" in log.read_text(errors="replace"), 40), tail()
        for u in ("alex", "sam", "kim", "lee"):
            s.cookies[u] = _login(port, u)
        yield s
    finally:
        for p in pages:
            p.close()
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(20)
        except subprocess.TimeoutExpired:
            proc.kill()
        loop.call_soon_threadsafe(loop.stop)


def _claims(s, page):
    return {r["name"]: r.get("user", "") for r in page.radios()}


def _workers(pid):
    out = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True, text=True).stdout.split()
    return [int(x) for x in out]


def test_two_radios_two_operators(station):
    s = station
    lobby = s.page("kim", "/?standby=1")
    assert _wait(lambda: _claims(s, lobby) == {"My Flex": "", "IC-7610": ""}), lobby.seen[-2:]
    assert _wait(lambda: [r.get("reach") for r in lobby.radios()] == ["up", "up"], 15), lobby.radios()
    assert not s.flex.find("client gui"), "the start page opened a radio"

    # Each on their own radio, at the same time.
    alex, sam = s.page("alex", "/?radio=My%20Flex&op=1"), s.page("sam", "/?radio=IC-7610&op=1")
    assert _wait(lambda: alex.station().get("mine") and sam.station().get("mine")), s.tail()
    assert alex.last["rigInfo"]["guest"] is False and sam.last["rigInfo"]["guest"] is False
    assert _wait(lambda: s.flex.find("slice create"), 20), s.tail()
    assert _wait(lambda: s.icom.civ_log, 20), s.tail()
    assert _wait(lambda: _claims(s, lobby) == {"My Flex": "alex", "IC-7610": "sam"}), lobby.radios()
    assert _wait(lambda: all(r.get("freq") for r in lobby.radios()), 20), lobby.radios()

    # Kim listens to Sam's radio: nothing Kim sends changes it.
    kim = s.page("kim", "/?radio=IC-7610&op=1")       # asked to operate, but it is taken
    assert _wait(lambda: "listening" in kim.station()), kim.seen[-3:]
    assert kim.station()["listening"] and kim.station()["user"] == "sam" and kim.last["rigInfo"]["guest"]
    kim.send(cmd="setFrequency", value=7123000)
    kim.send(cmd="setPTT", value=True)
    kim.send(cmd="setPagePrefs", radio={"wfSpeed": "FAST"})
    assert _wait(lambda: sum(m.get("type") == "guestRefused" for m in kim.seen) >= 2), kim.seen[-3:]
    assert "7.123" not in str(lobby.radios()) and not any("xmit 1" in c for c in s.flex.commands)
    r = requests.put(f"https://127.0.0.1:{s.port}/api/v1/radio/frequency?radio=IC-7610", json={"frequency": 7123000},
                     cookies={"wfweb_session": s.cookies["kim"]}, verify=False, timeout=5)
    assert r.status_code == 409, (r.status_code, r.text)

    # Sam disconnects: Kim goes on hearing it and may have it now.
    sam.send(cmd="leaveSession")
    assert _wait(lambda: "leaveResult" in sam.last), sam.seen[-3:]
    assert sam.last["leaveResult"]["released"] is False and sam.last["leaveResult"]["listening"] == 1
    assert _wait(lambda: kim.station().get("user") == ""), kim.station()
    kim.send(cmd="operate")
    assert _wait(lambda: kim.station().get("mine") and kim.last["rigInfo"]["guest"] is False), kim.station()
    # A listener never has a radio, an unknown radio is never another one.
    lee = s.page("lee", "/?radio=My%20Flex&op=1")
    assert _wait(lambda: "listening" in lee.station()) and lee.station()["listening"] and lee.station()["user"] == "alex"
    assert " 503" in Page(s.port, s.cookies["kim"], "/?radio=IC-9999&op=1").status


def test_two_minutes_and_take_over(station):
    s = station
    lobby = s.page("alex", "/?standby=1")
    kim = s.page("kim", "/?radio=IC-7610&op=1")
    assert _wait(lambda: kim.station().get("mine")), s.tail()
    # The browser closes: Kim's for the hold, then free.
    kim.close()
    time.sleep(HOLD / 2)
    sam = s.page("sam", "/?radio=IC-7610&op=1")
    assert _wait(lambda: sam.station().get("listening")), sam.station()
    kim = s.page("kim", "/?radio=IC-7610&op=1")
    assert _wait(lambda: kim.station().get("mine")), kim.station()
    time.sleep(HOLD)
    assert kim.station()["mine"] and sam.station()["user"] == "kim"
    kim.close()
    assert _wait(lambda: sam.station().get("user") == "", HOLD + 3), sam.station()
    assert _wait(lambda: _claims(s, lobby)["IC-7610"] == ""), lobby.radios()

    # Take over: Sam operates, only the administrator may, Sam is warned.
    sam.send(cmd="operate")
    kim = s.page("kim", "/?radio=IC-7610")
    assert _wait(lambda: sam.station().get("mine") and kim.station().get("listening")), sam.station()
    kim.send(cmd="takeOver")
    alex = s.page("alex", "/?radio=IC-7610")
    assert _wait(lambda: alex.station().get("listening")), alex.station()
    assert "take" not in sam.station()
    alex.send(cmd="takeOver")
    assert _wait(lambda: sam.station().get("take", {}).get("by") == "alex"), sam.station()
    assert sam.station()["mine"] and 0 < sam.station()["take"]["secs"] <= WARN
    alex.send(cmd="takeOverCancel")
    assert _wait(lambda: "take" not in sam.station()), sam.station()
    time.sleep(WARN + 0.5)
    assert sam.station()["mine"]
    # Not in the middle of a transmission.
    assert _wait(lambda: sam.last["rigInfo"].get("lanConnected") or s.icom.civ_log, 20)
    sam.send(cmd="setPTT", value=True)
    assert _wait(lambda: alex.last.get("txState", {}).get("on")), sam.seen[-3:]
    alex.send(cmd="takeOver")
    assert _wait(lambda: sam.station().get("take", {}).get("waits"), WARN + 3), sam.station()
    beat = time.monotonic()
    while time.monotonic() < beat + 1.5:
        sam.send(cmd="hb")
        time.sleep(0.3)
    assert sam.station()["mine"], "taken over in the middle of a transmission"
    sam.send(cmd="setPTT", value=False)
    assert _wait(lambda: alex.station().get("mine") and sam.station().get("listening")), alex.station()
    assert sam.last["rigInfo"]["guest"] is True and alex.last["rigInfo"]["guest"] is False
    # Let go now, without waiting.
    alex.send(cmd="leaveSession")
    assert _wait(lambda: sam.station().get("user") == ""), sam.station()
    sam.send(cmd="operate")
    assert _wait(lambda: sam.station().get("mine"))
    alex.send(cmd="takeOver")
    assert _wait(lambda: "take" in sam.station())
    t = time.monotonic()
    sam.send(cmd="letGo")
    assert _wait(lambda: alex.station().get("mine"), 5, 0.05) and time.monotonic() - t < WARN / 2


def test_one_page_for_all(station):
    """The page, the log book and the server's log are the station's."""
    s = station
    url = f"https://127.0.0.1:{s.port}"
    ck = {"wfweb_session": s.cookies["sam"]}
    # A kept connection goes to whichever radio each request names.
    with requests.Session() as web:
        web.trust_env = False
        web.verify = False
        web.cookies.update(ck)
        assert "startupOverlay" in web.get(url + "/", timeout=10).text
        for q, name in (("My%20Flex", "My Flex"), ("IC-7610", "IC-7610"), ("My%20Flex", "My Flex")):
            assert web.get(f"{url}/api/v1/radio/info?radio={q}", timeout=5).json()["name"] == name
            assert web.get(url + "/theme.css", timeout=5).ok
    # Nobody reaches a radio's own FlexWeb round the front, nor claims an address.
    ports = [int(l.split()[1].split(":")[1], 16) for pid in _workers(s.proc.pid)
             for l in _listening(pid)]
    assert len(ports) >= 4, ports
    for p in ports:
        try:
            r = requests.get(f"http://127.0.0.1:{p}/login", headers={"X-Flexweb-Peer": "10.9.9.9", "X-Flexweb-Key": "x"}, timeout=3)
            assert "startupOverlay" not in r.text and "password" not in r.text.lower(), (p, r.text[:200])
        except requests.RequestException:
            pass
    requests.get(url + "/login", headers={"X-Flexweb-Peer": "10.9.9.9"}, verify=False, timeout=5)
    assert "10.9.9.9" not in s.tail()

    # One log book: a QSO from either radio is there for both, none is lost.
    a, b = s.page("alex", "/?radio=My%20Flex&op=1"), s.page("sam", "/?radio=IC-7610&op=1")
    assert _wait(lambda: a.station().get("mine") and b.station().get("mine")), s.tail()
    for i in range(6):
        (a, b)[i % 2].send(cmd="qsoLogged", qso={"call": f"K{i}AA", "date": "20261230", "time": f"12{i:02}00", "freq": 14.074,
                                                 "mode": "FT8", "rstSent": "-10", "rstRcvd": "-12"})
    assert _wait(lambda: a.last.get("logbook", {}).get("count", 0) == 6 or a.last.get("qsoAdded", {}).get("count") == 6), \
        (a.last.get("logbook"), a.last.get("qsoAdded"), s.tail())
    assert (s.dir / "log.adi").read_text().count("<EOR>") == 6 or (s.dir / "log.adi").read_text().lower().count("<eor>") == 6

    # The log download has the front's and both radios'.
    import io
    import zipfile
    r = requests.post(url + "/api/server", json={"action": "log", "password": "alex-password-1"},
                      cookies={"wfweb_session": s.cookies["alex"]}, verify=False, timeout=20)
    names = zipfile.ZipFile(io.BytesIO(r.content)).namelist()
    assert {"wfweb.log", "wfweb-My-Flex.log", "wfweb-IC-7610.log"} <= set(names), names

    # A radio's FlexWeb that dies is started again; the other goes on.
    pids = _workers(s.proc.pid)
    victim = [p for p in pids if b"WFWEB_STATION_RADIO=1" in Path(f"/proc/{p}/environ").read_bytes()][0]
    os.kill(victim, signal.SIGKILL)
    assert _wait(lambda: b.closed, 5)
    assert not a.closed
    assert _wait(lambda: " 101" in Page(s.port, s.cookies["sam"], "/?radio=IC-7610&op=1").status, 30, 1.0), s.tail()

    # Stop: every process goes, the radios are let go.
    pids = _workers(s.proc.pid)
    s.proc.send_signal(signal.SIGTERM)
    s.proc.wait(20)
    assert _wait(lambda: not any(Path(f"/proc/{p}").exists() for p in pids), 5), pids


def test_upgrade_waits_for_every_radio(station):
    """Asked for from the Flex's page while the IC-7610 is transmitting."""
    s = station
    req = s.dir / "root/var/lib/flexweb/request"
    assert _wait(lambda: (req / "ready").exists(), 5)
    alex, sam = s.page("alex", "/?radio=My%20Flex&op=1"), s.page("sam", "/?radio=IC-7610&op=1")
    assert _wait(lambda: s.icom.civ_log and sam.station().get("mine"), 20), s.tail()
    sam.send(cmd="setPTT", value=True)
    assert _wait(lambda: sam.last.get("txState", {}).get("on")), sam.seen[-3:]
    beat = threading.Event()

    def hb():
        while not beat.wait(0.3):
            sam.send(cmd="hb")
    threading.Thread(target=hb, daemon=True).start()
    try:
        def ask():
            return requests.post(f"https://127.0.0.1:{s.port}/api/server?radio=My%20Flex",
                                 json={"action": "upgrade", "password": "alex-password-1"},
                                 cookies={"wfweb_session": s.cookies["alex"]}, verify=False, timeout=20)
        r = ask()
        assert r.status_code == 409 and "transmitting" in r.text and not (req / "go").exists(), r.text
        sam.send(cmd="setPTT", value=False)
        assert _wait(lambda: not sam.last["txState"]["on"]) and _wait(lambda: ask().status_code == 200, 5, 0.5)
        assert (req / "go").exists()
        sam.send(cmd="setPTT", value=True)
        assert _wait(lambda: sam.last["txState"]["on"])
        time.sleep(0.5)
        (s.dir / "s").write_text(json.dumps({"state": "waiting", "time": int(time.time()) + 1}))
        os.replace(s.dir / "s", req.parent / "status.json")
        time.sleep(2)
        assert not (req / "idle").exists(), "restarted in the middle of a transmission"
        sam.send(cmd="setPTT", value=False)
        assert _wait(lambda: (req / "idle").exists(), 5)
    finally:
        beat.set()


def _listening(pid):
    inodes = set()
    for fd in Path(f"/proc/{pid}/fd").iterdir():
        try:
            t = os.readlink(fd)
        except OSError:
            continue
        if t.startswith("socket:["):
            inodes.add(t[8:-1])
    for l in Path("/proc/net/tcp").read_text().splitlines()[1:]:
        f = l.split()
        if f[3] == "0A" and f[9] in inodes:
            yield l


@pytest.mark.parametrize("station", [30], indirect=True)       # as the operators get
def test_start_page_in_the_browser(station):
    s = station
    node = os.environ.get("NODE", "node")
    r = subprocess.run([node, str(Path(__file__).parent / "station_page.cjs"), f"https://127.0.0.1:{s.port}/",
                        s.cookies["alex"], s.cookies["sam"], s.cookies["lee"], os.environ.get("WFWEB_PICTURES", "")],
                       capture_output=True, text=True, timeout=170,
                       env=dict(os.environ, NODE_PATH=os.environ.get("NODE_PATH", "/opt/node22/lib/node_modules")))
    if r.returncode == 3:
        pytest.skip(r.stdout.strip())
    assert r.returncode == 0, r.stdout + r.stderr[-2000:] + s.tail()
