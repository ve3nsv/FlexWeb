"""The radio check (punch list 95): with a radio page open, the server asks
every radio of the RADIO menu whether it is there, every 30 s, and the page
marks the ones that do not answer.

Two Icom LAN profiles: "Gone" at a UDP port where nothing listens (the
IC-7610 that dropped off Steve's network) and "Here" at the mock radio.
"Gone" is the selected one, so its link never comes up and it is checked
like any other. The check must not log in to a radio, and must send nothing
while no browser is open."""
import asyncio
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_radio import MockIcomRadio  # noqa: E402
from test_web_login import _Reader, _ws  # noqa: E402
from test_radio_switch import _first, _free_port, _get_ok, _wait  # noqa: E402

WFWEB_BIN = Path(__file__).resolve().parent.parent / "wfweb"


def _dead_udp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def test_radio_check_marks_the_radio_that_does_not_answer(tmp_path):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    loop = asyncio.new_event_loop()
    radio = MockIcomRadio()
    loop.run_until_complete(radio.start())
    thread = threading.Thread(target=loop.run_forever, daemon=True)
    thread.start()

    home = str(tmp_path)
    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=f"{home}/.config", WFWEB_NO_TUI="1",
               WFWEB_CONFIG_DIR=home)
    log = tmp_path / "wfweb.log"
    web_port = _free_port()
    proc = subprocess.Popen(
        [str(WFWEB_BIN), "--station", "off", "-p", str(web_port), "-s", str(tmp_path / "wfweb.ini"), "-l", str(log),
         "--radio", f"name=Gone;type=icomlan;host=127.0.0.1;port={_dead_udp_port()};user=u;pass=p",
         "--radio", f"name=Here;type=icomlan;host=127.0.0.1;port={radio.control_port};user=u;pass=p"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)

    def server_log():
        try:
            return log.read_text(errors="replace")[-5000:]
        except OSError:
            return ""

    sock = None
    try:
        assert _wait(lambda: _get_ok(f"http://127.0.0.1:{web_port + 1}/api/v1/radio/info"), 30), \
            "wfweb did not start:\n" + server_log()
        time.sleep(2.0)
        assert radio.are_you_there == 0, "a radio was checked with no browser open"

        st, sock, buf = _ws(web_port, None)
        assert " 101" in st, st
        reader = _Reader(sock, buf)

        def settled(m):
            if m.get("type") != "radioReach":
                return False
            r = {x["name"]: x for x in m.get("radios", [])}
            return r.get("Gone", {}).get("reach") == "down" and r.get("Here", {}).get("reach") == "up"
        m = _first(reader, settled, timeout=15)
        assert m, "no radioReach with Gone down and Here up:\n" + server_log()
        assert {x["name"]: x for x in m["radios"]}["Gone"].get("reachWhy") == "no answer", m
        assert radio.are_you_there >= 1
        assert radio.logins == 0, "the check logged in to the radio"
        text = server_log()
        assert 'Radio check: "Gone" (127.0.0.1) is not answering (no answer)' in text, text
        assert 'Radio check: "Here" (127.0.0.1) is answering' in text, text
    finally:
        if sock is not None:
            sock.close()
        proc.terminate()
        try:
            proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            proc.kill()
        loop.call_soon_threadsafe(loop.stop)
        thread.join(timeout=2)


class _FlakyIcom:
    """A control port that hears every "Are you there" and answers only when
    told to; keeps the source ports the checks came from."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.answer = False
        self.sources = []          # (monotonic time, source port)
        threading.Thread(target=self._run, daemon=True).start()

    def _run(self):
        while True:
            try:
                d, addr = self.sock.recvfrom(2048)
            except OSError:
                return
            if len(d) == 16 and d[4] == 0x03:
                self.sources.append((time.monotonic(), addr[1]))
                if self.answer:
                    self.sock.sendto(d[:4] + b"\x04\x00" + d[6:8] + b"\x01\x02\x03\x04" + d[8:12], addr)


def _flex_broadcast():
    """What a Flex sends by itself about once a second."""
    msg = b"discovery_protocol_version=3.0.0.2 model=FLEX-6400 serial=1111-2222-3333-4444 nickname=Mock ip=127.0.0.1 port=4992"
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.sendto(msg, ("127.0.0.1", 4992))


def _states(m):
    return {x["name"]: x.get("reach") for x in m.get("radios", [])}


def test_auto_flex_retry_and_reload(tmp_path):
    """Audit 8.1 / 8.3 / 8.5: a Flex set to "auto" is up while its broadcast
    is heard and never connected to; a radio that failed is asked again after
    5 s, not 30; a reload asks from the same UDP port and shows the last
    result; SmartLink without a list is "none" (not checked)."""
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    late = _FlakyIcom()
    home = str(tmp_path)
    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=f"{home}/.config", WFWEB_NO_TUI="1", WFWEB_CONFIG_DIR=home)
    log = tmp_path / "wfweb.log"
    web_port = _free_port()
    proc = subprocess.Popen(
        [str(WFWEB_BIN), "--station", "off", "-p", str(web_port), "-s", str(tmp_path / "wfweb.ini"), "-l", str(log),
         "--radio", f"name=Late;type=icomlan;host=127.0.0.1;port={late.port};user=u;pass=p",
         "--radio", "name=Auto;type=flex;host=auto", "--radio", "name=Far;type=smartlink;host=Shack"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    stop = threading.Event()

    def open_page():
        st, sock, buf = _ws(web_port, None, "/?standby=1")
        assert " 101" in st, st
        return sock, _Reader(sock, buf)

    def reach(reader, timeout, **want):
        return _first(reader, lambda m: m.get("type") in ("radioReach", "rigInfo") and m.get("radios")
                      and all(_states(m)[k] == v for k, v in want.items()), timeout=timeout)
    sock = None
    try:
        assert _wait(lambda: _get_ok(f"http://127.0.0.1:{web_port + 1}/api/v1/radio/info"), 30)
        sock, reader = open_page()
        assert reach(reader, 3, Late="checking", Auto="checking"), "a first check is not shown as such"
        assert reach(reader, 14, Late="down", Auto="down", Far="none"), log.read_text()[-3000:]
        failed = time.monotonic()
        late.answer = True

        def talk():
            while not stop.wait(1.0):
                _flex_broadcast()
        threading.Thread(target=talk, daemon=True).start()
        _flex_broadcast()
        assert reach(reader, 11, Auto="up", Late="up"), log.read_text()[-3000:]
        assert time.monotonic() - failed < 11
        ports = {p for _, p in late.sources}
        assert len(ports) == 1
        # Reload: the result is there at once, and the next check asks from the same port.
        sock.close()
        time.sleep(2)
        n = len(late.sources)
        time.sleep(1)
        assert len(late.sources) == n, "a radio was checked with no page open"
        sock, reader = open_page()
        first = _first(reader, lambda m: m.get("type") == "rigInfo", timeout=3)
        assert first and _states(first)["Late"] == "up" and _states(first)["Auto"] == "up", first
        assert _wait(lambda: len(late.sources) > n, 5)
        assert {p for _, p in late.sources} == ports, "the reload asked from a new port"
        assert "Flex: " not in log.read_text(errors="replace"), "the check opened a Flex session"
    finally:
        stop.set()
        late.sock.close()
        if sock is not None:
            sock.close()
        proc.terminate()
        try:
            proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            proc.kill()


def test_radio_state_words():
    """Audit 8.2 / 8.4: each radio's state in words on the button."""
    if not shutil.which("node"):
        pytest.skip("node unavailable")
    run = subprocess.run(["node", str(Path(__file__).with_name("radio_state_sim.mjs"))], capture_output=True,
                         text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr


def test_smartlink_radios_checked_before_any_is_connected(tmp_path):
    """On the start screen no radio link holds a SmartLink session: the check
    asks SmartLink for the account's radios itself (the stored sign-in). A
    radio named as a person types it is found; one that is not on the account
    is "down"; the radio itself is never connected to."""
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    from mock_flex_radio import MockFlexRadio, MockSmartLink, tls_context
    loop = asyncio.new_event_loop()
    tls = tls_context()
    radio = MockFlexRadio()
    loop.run_until_complete(radio.start(tls=tls))
    broker = MockSmartLink(radio, tls)
    loop.run_until_complete(broker.start())
    threading.Thread(target=loop.run_forever, daemon=True).start()
    home = str(tmp_path)
    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=f"{home}/.config", WFWEB_NO_TUI="1", WFWEB_CONFIG_DIR=home,
               WFWEB_SMARTLINK_AUTH=f"https://127.0.0.1:{broker.auth_port}/oauth/token",
               WFWEB_SMARTLINK_SERVER=f"127.0.0.1:{broker.server_port}")
    good = subprocess.run([str(WFWEB_BIN), "--smartlink-login", MockSmartLink.EMAIL],
                          input=(MockSmartLink.PASSWORD + "\n").encode(), capture_output=True, env=env, timeout=40)
    assert good.returncode == 0, good.stdout.decode(errors="replace")
    log = tmp_path / "wfweb.log"
    web_port = _free_port()
    typed = radio.model.replace("-", " ").title()          # "Flex 6400" for FLEX-6400
    proc = subprocess.Popen(
        [str(WFWEB_BIN), "--station", "off", "-p", str(web_port), "-s", str(tmp_path / "wfweb.ini"), "-l", str(log),
         "--radio", f"name=Dead;type=icomlan;host=127.0.0.1;port={_dead_udp_port()};user=u;pass=p",
         "--radio", f"name=Typed;type=smartlink;host={typed}",
         "--radio", "name=Serial;type=smartlink;host=1234-5678",
         "--radio", "name=Other;type=smartlink;host=Somebody Else"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    sock = None
    try:
        assert _wait(lambda: _get_ok(f"http://127.0.0.1:{web_port + 1}/api/v1/radio/info"), 30)
        st, sock, buf = _ws(web_port, None, "/?standby=1")
        assert " 101" in st, st
        reader = _Reader(sock, buf)
        m = _first(reader, lambda m: m.get("type") in ("radioReach", "rigInfo") and m.get("radios")
                   and _states(m).get("Typed") == "up" and _states(m).get("Serial") == "up"
                   and _states(m).get("Other") == "down", timeout=20)
        assert m, log.read_text()[-3000:]
        assert not radio.commands, "the check connected to the radio"
        # The sign-in is still good for the radio's own link afterwards.
        assert "refreshToken" in (tmp_path / "smartlink.ini").read_text()
    finally:
        if sock:
            sock.close()
        proc.terminate()
        proc.wait(timeout=15)
        loop.call_soon_threadsafe(loop.stop)
