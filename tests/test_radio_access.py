"""Who may use which radio: --radio "...;users=a,b". A signed-in user sees and
uses only their radios (admins all); a browser whose user may not use the
radio in use gets nothing of it and may only ask for one of its own."""
import asyncio
import os
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest
import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_flex_radio import MockFlexRadio  # noqa: E402
from mock_radio import MockIcomRadio  # noqa: E402
from test_radio_switch import _first, _free_port, _get_ok, _wait  # noqa: E402
from test_web_login import WFWEB_BIN, _Reader, _ws, _ws_send  # noqa: E402

requests.packages.urllib3.disable_warnings()


def _login(port, user):
    r = requests.post(f"https://127.0.0.1:{port}/login", data={"user": user, "password": f"{user}-password-1"},
                      verify=False, allow_redirects=False, timeout=10)
    return r.cookies["wfweb_session"]


def _open(port, cookie, path="/"):
    st, sock, buf = _ws(port, cookie, path)
    assert " 101" in st, st
    return sock, _Reader(sock, buf)


def test_radio_access(tmp_path):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    loop = asyncio.new_event_loop()
    flex, icom = MockFlexRadio(), MockIcomRadio()
    loop.run_until_complete(flex.start())
    loop.run_until_complete(icom.start())
    threading.Thread(target=loop.run_forever, daemon=True).start()
    env = dict(os.environ, HOME=str(tmp_path), WFWEB_CONFIG_DIR=str(tmp_path), WFWEB_NO_TUI="1")
    for u in ("tom", "ann", "bob"):
        subprocess.run([str(WFWEB_BIN), "--add-user", u], input=f"{u}-password-1\n".encode(), env=env, check=True,
                       timeout=20, capture_output=True)
    users = tmp_path / "webusers.ini"
    assert users.exists(), list(tmp_path.iterdir())
    users.write_text(users.read_text() + "\n[roles]\ntom=admin\nann=operator\nbob=operator\n")
    web_port = _free_port()
    log = tmp_path / "wfweb.log"
    proc = subprocess.Popen(
        [str(WFWEB_BIN), "--station", "off", "-p", str(web_port), "-s", str(tmp_path / "wfweb.ini"), "-l", str(log), "--on-demand", "2",
         "--radio-list", "stacked",
         "--radio", f"name=Flex;type=flex;host=127.0.0.1;port={flex.control_port};audioport={flex.vita_port};users=Ann",
         "--radio", f"name=Icom;type=icomlan;host=127.0.0.1;port={icom.control_port};user=testuser;pass=testpass;users=bob"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    socks = []

    def tail():
        return log.read_text(errors="replace")[-5000:]
    try:
        assert _wait(lambda: _get_ok(f"http://127.0.0.1:{web_port + 1}/api/v1/radio/info"), 30), tail()
        tom, ann, bob = (_login(web_port, u) for u in ("tom", "ann", "bob"))

        # ann: the Flex is hers, the Icom is an empty place in her list.
        a, ra = _open(web_port, ann)
        socks.append(a)
        info = _first(ra, lambda m: m.get("type") == "rigInfo", timeout=20)
        assert info, tail()
        assert info["radioListStyle"] == "stacked"
        assert info["radios"][0]["name"] == "Flex" and info["radios"][1] == {"hidden": True}, info["radios"]
        _ws_send(a, {"cmd": "selectRadio", "index": 1})
        ref = _first(ra, lambda m: m.get("type") == "radioRefused", timeout=5)
        assert ref and ref["reason"] == "notallowed", ref
        assert _wait(lambda: flex.find("client gui"), 20), tail()

        # bob: the radio in use is not his - only the list of his own.
        b, rb = _open(web_port, bob)
        socks.append(b)
        first = _first(rb, lambda m: True, timeout=5)
        assert first and first["type"] == "radioBarred", first
        assert first["radios"][0] == {"hidden": True} and first["radios"][1]["name"] == "Icom", first
        n = len(flex.commands)
        _ws_send(b, {"cmd": "setFrequency", "value": 7123000})
        _ws_send(b, {"cmd": "setPTT", "value": True})
        seen = [m.get("type") for m in iter(lambda: _first(rb, lambda m: True, timeout=2), None)]
        assert set(seen) <= {"radioBarred"}, seen                  # nothing of the radio's reaches him
        assert not any("7.123" in c or "xmit 1" in c for c in flex.commands[n:]), flex.commands[n:]
        # Not from under ann; her radio is not named to him.
        _ws_send(b, {"cmd": "selectRadio", "index": 1})
        ref = _first(rb, lambda m: m.get("type") == "radioRefused", timeout=5)
        assert ref and ref["reason"] == "inuse" and "Flex" not in ref["text"] and "ann" in ref["text"], ref
        # His sign-in gets nothing from the REST API of a radio that is not his.
        r = requests.get(f"https://127.0.0.1:{web_port}/api/v1/radio/status", cookies={"wfweb_session": bob}, verify=False, timeout=5)
        assert r.status_code == 403, r.status_code

        # ann leaves: bob takes his radio.
        a.close()
        time.sleep(1.0)
        _ws_send(b, {"cmd": "selectRadio", "index": 1})
        assert _first(rb, lambda m: m.get("type") == "radiosChanged", timeout=40), tail()
        b.close()
        b, rb = _open(web_port, bob)
        socks.append(b)
        info = _first(rb, lambda m: m.get("type") == "rigInfo", timeout=20)
        assert info and info["radioIndex"] == 1 and info["radios"][0] == {"hidden": True}, info
        # ann is the one kept out now; the admin sees both.
        a, ra = _open(web_port, ann)
        socks.append(a)
        first = _first(ra, lambda m: True, timeout=5)
        assert first and first["type"] == "radioBarred" and first["radios"][0]["name"] == "Flex", first
        t, rt = _open(web_port, tom, "/?standby=1")
        socks.append(t)
        info = _first(rt, lambda m: m.get("type") == "rigInfo", timeout=20)
        assert [r.get("name") for r in info["radios"]] == ["Flex", "Icom"], info["radios"]
    finally:
        for s in socks:
            try:
                s.close()
            except OSError:
                pass
        proc.terminate()
        proc.wait(timeout=15)
        loop.call_soon_threadsafe(loop.stop)
