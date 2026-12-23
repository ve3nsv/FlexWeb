"""Web login (webAuth): named users, the login page, the session cookie on
the page / API / WebSocket, sign-out, the lockout, and the REST port on
127.0.0.1 only. Runs wfweb against the mock Flex radio; needs ./wfweb."""

from __future__ import annotations

import asyncio
import base64
import json
import os
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest
import requests
import urllib3

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mock_flex_radio import MockFlexRadio  # noqa: E402

urllib3.disable_warnings()
PROJECT_ROOT = Path(__file__).resolve().parent.parent
WFWEB_BIN = PROJECT_ROOT / "wfweb"
PASSWORD = "hunter2-long"


def _free_port() -> int:
    """A free port whose next one is free too: wfweb's plain REST server
    listens on the web port + 1, and a port taken there failed a CI run."""
    for _ in range(50):
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        if port >= 65535:
            continue
        try:
            with socket.socket() as s2:
                s2.bind(("127.0.0.1", port + 1))
        except OSError:
            continue
        return port
    raise RuntimeError("no pair of free ports")


def _wait(pred, timeout=20.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            v = pred()
            if v:
                return v
        except (requests.RequestException, ValueError, OSError):
            pass
        time.sleep(0.25)
    return None


def _ws(port: int, cookie: str | None, path: str = "/"):
    """WebSocket handshake on the HTTPS port; returns (status line, socket).
    path "/?amp=1" is the amplifier page's connection (punch list 89)."""
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    sock = ctx.wrap_socket(socket.create_connection(("127.0.0.1", port), timeout=5))
    key = base64.b64encode(os.urandom(16)).decode()
    extra = f"Cookie: wfweb_session={cookie}\r\n" if cookie else ""
    sock.sendall((f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n"
                  f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n{extra}"
                  "Sec-WebSocket-Version: 13\r\n\r\n").encode())
    head = b""
    while b"\r\n\r\n" not in head:
        chunk = sock.recv(4096)
        if not chunk:
            break
        head += chunk
    status = head.split(b"\r\n", 1)[0].decode(errors="replace")
    # Anything after the headers is the start of the frame stream.
    rest = head.split(b"\r\n\r\n", 1)[1] if b"\r\n\r\n" in head else b""
    return status, sock, rest


class _Reader:
    """Server text frames (unmasked) from one socket, keeping partial
    frames between calls."""

    def __init__(self, sock, buf: bytes = b""):
        self.sock, self.buf = sock, buf

    def frames(self, timeout=8.0):
        for op, payload in self.all(timeout):
            if op == 1:
                yield payload.decode(errors="replace")

    def all(self, timeout=8.0):
        """(opcode, payload) for every frame until timeout."""
        self.sock.settimeout(0.2)
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            msg = self._one()
            if msg is not None:
                yield msg
                continue
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                continue
            if not chunk:
                return
            self.buf += chunk

    def _one(self):
        buf = self.buf
        while len(buf) >= 2:
            b0, b1 = buf[0], buf[1]
            n, off = b1 & 0x7F, 2
            if n == 126:
                if len(buf) < 4:
                    return None
                n, off = struct.unpack(">H", buf[2:4])[0], 4
            elif n == 127:
                if len(buf) < 10:
                    return None
                n, off = struct.unpack(">Q", buf[2:10])[0], 10
            if len(buf) < off + n:
                return None
            payload, buf = buf[off:off + n], buf[off + n:]
            self.buf = buf
            return b0 & 0x0F, payload
        return None


def _ws_text_frames(sock, buf: bytes, timeout=8.0):
    """Yield server text frames (unmasked) until timeout."""
    sock.settimeout(0.5)
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        while len(buf) >= 2:
            b0, b1 = buf[0], buf[1]
            n, off = b1 & 0x7F, 2
            if n == 126:
                if len(buf) < 4:
                    break
                n, off = struct.unpack(">H", buf[2:4])[0], 4
            elif n == 127:
                if len(buf) < 10:
                    break
                n, off = struct.unpack(">Q", buf[2:10])[0], 10
            if len(buf) < off + n:
                break
            payload, buf = buf[off:off + n], buf[off + n:]
            if b0 & 0x0F == 1:
                yield payload.decode(errors="replace")
            elif b0 & 0x0F == 8:
                return
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            continue
        if not chunk:
            return
        buf += chunk


@pytest.fixture(scope="module")
def server():
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    home = "/tmp/wfweb-web-login-test"
    subprocess.run(["rm", "-rf", home])
    os.makedirs(home)
    # WFWEB_CONFIG_DIR: users in an ini file here on every platform (macOS
    # QSettings ignores $HOME and would leak the users into other tests).
    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=f"{home}/.config", WFWEB_NO_TUI="1",
               WFWEB_CONFIG_DIR=home)

    # Users from the command line; a pipe gives the password on one line.
    add = subprocess.run([str(WFWEB_BIN), "--add-user", "tom"], input=(PASSWORD + "\n").encode(),
                         capture_output=True, env=env, timeout=20)
    assert add.returncode == 0, add.stdout + add.stderr
    short = subprocess.run([str(WFWEB_BIN), "--add-user", "amy"], input=b"short\n",
                           capture_output=True, env=env, timeout=20)
    assert short.returncode != 0
    amy = subprocess.run([str(WFWEB_BIN), "--add-user", "amy"], input=b"amy-password\n",
                         capture_output=True, env=env, timeout=20)
    assert amy.returncode == 0
    lst = subprocess.run([str(WFWEB_BIN), "--list-users"], capture_output=True, env=env, timeout=20)
    assert lst.stdout.decode().split() == ["amy", "tom"]
    stored = (Path(home) / "webusers.ini").read_text()
    assert PASSWORD not in stored and "pbkdf2-sha256$" in stored

    loop = asyncio.new_event_loop()
    radio = MockFlexRadio()
    loop.run_until_complete(radio.start())
    thread = threading.Thread(target=loop.run_forever, daemon=True)
    thread.start()
    port = _free_port()
    proc = subprocess.Popen([str(WFWEB_BIN), "-p", str(port), "--manufacturer", "3", "--lan", "127.0.0.1",
                             "--lan-control", str(radio.control_port), "--lan-audio", str(radio.vita_port)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    base = f"https://127.0.0.1:{port}"
    try:
        if not _wait(lambda: requests.get(f"http://127.0.0.1:{port + 1}/api/v1/radio/info", timeout=2).ok):
            proc.terminate()
            pytest.fail("wfweb did not start:\n" + proc.communicate(timeout=5)[0].decode(errors="replace"))
        yield base, port, env, radio
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        loop.call_soon_threadsafe(loop.stop)
        thread.join(timeout=2)


def _ws_send(sock, obj, opcode=1) -> None:
    data = obj if isinstance(obj, bytes) else json.dumps(obj).encode()
    mask = os.urandom(4)
    head = bytes([0x80 | opcode])
    n = len(data)
    head += bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n)
    sock.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))


def _drain_until(reader, pred, timeout=6.0):
    for text in reader.frames(timeout):
        try:
            msg = json.loads(text)
        except ValueError:
            continue
        if pred(msg):
            return msg
    return None


def _login(base, user, password, remember=True):
    data = {"user": user, "password": password}
    if remember:
        data["remember"] = "1"
    return requests.post(f"{base}/login", data=data, verify=False, allow_redirects=False, timeout=10)


def test_page_needs_login(server):
    base, port, _, _ = server
    r = requests.get(base + "/", verify=False, allow_redirects=False, timeout=5)
    assert r.status_code == 303 and r.headers["Location"] == "/login"
    r = requests.get(base + "/login", verify=False, timeout=5)
    assert r.status_code == 200 and 'name="password"' in r.text
    assert "View only" not in r.text   # guest view is off unless asked
    assert requests.get(base + "/api/v1/radio/info", verify=False, timeout=5).status_code == 401
    status, sock, _ = _ws(port, None)
    sock.close()
    assert " 101" not in status, status


def test_page_files_compressed_and_kept(server):
    """A reload (every radio switch) must not download the page again."""
    base, port, _, _ = server
    s = requests.Session()
    s.trust_env = False      # a CA bundle in the environment beats verify
    s.verify = False
    s.cookies.update(_login(base, "tom", PASSWORD).cookies)
    plain = s.get(base + "/", headers={"Accept-Encoding": "identity"}, timeout=5)
    assert plain.status_code == 200 and "Content-Encoding" not in plain.headers
    small = s.get(base + "/", headers={"Accept-Encoding": "gzip, deflate, br"}, timeout=5)
    assert small.headers["Content-Encoding"] == "deflate" and small.content == plain.content
    assert int(small.headers["Content-Length"]) < len(plain.content) / 3
    assert "no-cache" in small.headers["Cache-Control"] and "no-store" not in small.headers["Cache-Control"]
    tag = small.headers["ETag"]
    again = s.get(base + "/", headers={"If-None-Match": tag}, timeout=5)
    assert again.status_code == 304 and not again.content
    assert s.get(base + "/", headers={"If-None-Match": '"old build"'}, timeout=5).status_code == 200
    # The first request for a file since the server started, with a good copy.
    js = s.get(base + "/ctcss.js", timeout=5).headers["ETag"]
    assert js != tag and s.get(base + "/ctcss.js", headers={"If-None-Match": js}, timeout=5).status_code == 304
    # Still behind the sign-in, copy or not.
    r = requests.get(base + "/", headers={"If-None-Match": tag}, verify=False, allow_redirects=False, timeout=5)
    assert r.status_code == 303


def test_rest_port_is_local_only(server):
    _, port, _, _ = server
    # Reachable on 127.0.0.1 (scripts, the launcher) without a login...
    assert requests.get(f"http://127.0.0.1:{port + 1}/api/v1/radio/info", timeout=5).ok
    # ...and not on any other address of this machine.
    try:
        other = socket.gethostbyname(socket.gethostname())
    except OSError:
        other = ""
    if other and not other.startswith("127."):
        with pytest.raises(requests.ConnectionError):
            requests.get(f"http://{other}:{port + 1}/api/v1/radio/info", timeout=3)


def test_wrong_password(server):
    base, _, _, _ = server
    r = _login(base, "tom", "nope")
    assert r.status_code == 401 and "Wrong user name or password" in r.text
    assert "Set-Cookie" not in r.headers
    assert _login(base, "nobody", PASSWORD).status_code == 401


def test_sign_in_and_out(server):
    base, port, _, _ = server
    r = _login(base, "tom", PASSWORD)
    assert r.status_code == 303 and r.headers["Location"] == "/"
    sc = r.headers["Set-Cookie"]
    assert "HttpOnly" in sc and "Secure" in sc and "SameSite=Strict" in sc and "Max-Age=" in sc
    token = r.cookies["wfweb_session"]
    jar = {"wfweb_session": token}
    page = requests.get(base + "/", cookies=jar, verify=False, timeout=5)
    assert page.status_code == 200 and "<html" in page.text.lower()
    assert requests.get(base + "/api/v1/radio/info", cookies=jar, verify=False, timeout=5).ok

    status, sock, buf = _ws(port, token)
    assert " 101" in status, status
    user = None
    for text in _ws_text_frames(sock, buf):
        msg = json.loads(text)
        if msg.get("type") == "rigInfo":
            user = msg.get("webUser")
            assert msg.get("webLogin") is True
            break
    sock.close()
    assert user == "tom"

    out = requests.get(base + "/logout", cookies=jar, verify=False, allow_redirects=False, timeout=5)
    assert out.status_code == 303 and "Max-Age=0" in out.headers["Set-Cookie"]
    assert requests.get(base + "/api/v1/radio/info", cookies=jar, verify=False, timeout=5).status_code == 401
    status, sock, _ = _ws(port, token)
    sock.close()
    assert " 101" not in status


def test_password_change_signs_out(server):
    base, _, env, _ = server
    token = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    jar = {"wfweb_session": token}
    assert requests.get(base + "/api/v1/radio/info", cookies=jar, verify=False, timeout=5).ok
    ch = subprocess.run([str(WFWEB_BIN), "--passwd", "tom"], input=(PASSWORD + "\n").encode(),
                        capture_output=True, env=env, timeout=20)
    assert ch.returncode == 0
    # The running server sees the change made by another process.
    assert _wait(lambda: requests.get(base + "/api/v1/radio/info", cookies=jar, verify=False,
                                      timeout=5).status_code == 401, timeout=5)


def test_tx_lock(server):
    """One browser transmits at a time; the others see who, cannot key over
    it, and their release does not unkey it."""
    base, port, _, radio = server
    tok_tom = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    tok_amy = _login(base, "amy", "amy-password").cookies["wfweb_session"]
    st, a, abuf = _ws(port, tok_tom)
    assert " 101" in st
    st, b, bbuf = _ws(port, tok_amy)
    assert " 101" in st
    ra, rb = _Reader(a, abuf), _Reader(b, bbuf)
    try:
        assert _drain_until(ra, lambda m: m.get("type") == "rigInfo")
        assert _drain_until(rb, lambda m: m.get("type") == "rigInfo")
        before = len(radio.find("xmit"))

        _ws_send(a, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: radio.find("xmit")[before:] == ["xmit 1"], timeout=5)
        seen = _drain_until(rb, lambda m: m.get("type") == "txState" and m.get("on"))
        assert seen and seen["by"] == "tom" and seen["mine"] is False

        # amy presses PTT: refused, told who has the radio; her release
        # must not unkey tom.
        _ws_send(b, {"cmd": "setPTT", "value": True})
        busy = _drain_until(rb, lambda m: m.get("type") == "txBusy")
        assert busy and busy["by"] == "tom"
        _ws_send(b, {"cmd": "setPTT", "value": False})
        time.sleep(1.0)
        assert radio.find("xmit")[before:] == ["xmit 1"]

        _ws_send(a, {"cmd": "setPTT", "value": False})
        assert _wait(lambda: radio.find("xmit")[before:] == ["xmit 1", "xmit 0"], timeout=5)
        free = _drain_until(rb, lambda m: m.get("type") == "txState" and not m.get("on"))
        assert free

        # Now amy may key.
        _ws_send(b, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: radio.find("xmit")[before:][-1:] == ["xmit 1"], timeout=5)
        _ws_send(b, {"cmd": "setPTT", "value": False})
        assert _wait(lambda: radio.find("xmit")[before:][-1:] == ["xmit 0"], timeout=5)
    finally:
        a.close()
        b.close()


def test_disconnect_leaves_radio_to_other_user(server):
    """Punch list 87b: one user's DISCONNECT (leaveSession) does not take the
    radio from another signed-in user - only this browser leaves."""
    base, port, _, radio = server
    tok_tom = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    tok_amy = _login(base, "amy", "amy-password").cookies["wfweb_session"]
    st, a, abuf = _ws(port, tok_tom)
    assert " 101" in st
    st, b, bbuf = _ws(port, tok_amy)
    assert " 101" in st
    ra = _Reader(a, abuf)
    try:
        assert _drain_until(ra, lambda m: m.get("type") == "rigInfo")
        assert radio._writer is not None
        _ws_send(a, {"cmd": "leaveSession"})
        r = _drain_until(ra, lambda m: m.get("type") == "leaveResult")
        assert r and r["released"] is False and r.get("otherUsers") == "amy", r
        time.sleep(1.0)
        assert radio._writer is not None, "tom's DISCONNECT released the radio amy is using"
    finally:
        a.close()
        b.close()


def test_intercom(server):
    """While tom transmits: amy on OPERATOR hears tom's microphone (flagged
    as intercom) instead of the receiver; on ON-AIR she hears the radio,
    whose MON is switched on for the transmission and off again after."""
    if sys.platform == "darwin":
        # Raw-socket audio timing on the shared macOS runner is too erratic;
        # the routing is the same code everywhere and runs on Linux.
        pytest.skip("audio routing test is timing-sensitive on the macOS runner")
    base, port, _, radio = server
    tok_tom = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    tok_amy = _login(base, "amy", "amy-password").cookies["wfweb_session"]
    st, a, abuf = _ws(port, tok_tom)
    st2, b, bbuf = _ws(port, tok_amy)
    assert " 101" in st and " 101" in st2
    ra, rb = _Reader(a, abuf), _Reader(b, bbuf)
    try:
        assert _drain_until(ra, lambda m: m.get("type") == "rigInfo")
        assert _drain_until(rb, lambda m: m.get("type") == "rigInfo")
        for sock, r in ((a, ra), (b, rb)):
            _ws_send(sock, {"cmd": "enableAudio", "value": True})
            st_msg = _drain_until(r, lambda m: m.get("type") == "audioStatus")
            assert st_msg, "no audioStatus"
            if not st_msg.get("enabled"):
                pytest.skip(f"browser audio unavailable here: {st_msg.get('reason')}")
        _ws_send(b, {"cmd": "setTxListen", "mode": "op"})
        _ws_send(a, {"cmd": "enableMic", "value": True})
        time.sleep(0.5)

        # Before TX amy gets ordinary receiver audio.
        kinds = [p[1] for op, p in rb.all(1.0) if op == 2 and len(p) > 6 and p[0] == 0x02]
        assert 0 in kinds and 1 not in kinds

        _ws_send(a, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: radio.find("xmit")[-1:] == ["xmit 1"], timeout=5)
        tone = struct.pack("<480h", *([1000, -1000] * 240))
        for i in range(40):
            _ws_send(a, bytes([0x03, 0x00]) + struct.pack("<HH", i, 0) + tone, opcode=2)
            time.sleep(0.01)
        # By order, not by time (CI machines are slow): once the operator's
        # audio has started, no receiver audio may follow it while keyed.
        intercom, rx_after = 0, 0
        for op, p in rb.all(2.0):
            if op == 2 and len(p) > 6 and p[0] == 0x02:
                if p[1] == 1:
                    intercom += 1
                elif intercom:
                    rx_after += 1
        assert intercom >= 1, "the operator's audio never reached the listener"
        assert rx_after == 0, rx_after
        _ws_send(a, {"cmd": "setPTT", "value": False})
        assert _wait(lambda: radio.find("xmit")[-1:] == ["xmit 0"], timeout=5)

        # ON-AIR: MON comes on for the transmission only.
        _ws_send(b, {"cmd": "setTxListen", "mode": "air"})
        time.sleep(0.3)
        mons = len(radio.find("transmit set mon="))
        _ws_send(a, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: "transmit set mon=1" in radio.find("transmit set mon=")[mons:], timeout=5)
        _ws_send(a, {"cmd": "setPTT", "value": False})
        assert _wait(lambda: radio.find("transmit set mon=")[mons:][-1:] == ["transmit set mon=0"], timeout=5)
    finally:
        a.close()
        b.close()


def test_opus_tx_voice(server):
    """AUDIO > QUALITY OPUS: the page sends its voice as 0x09 Opus frames; the
    server decodes them and they take the same path as 0x03 PCM (here: on to
    the OPERATOR listener while keyed)."""
    if sys.platform == "darwin":
        pytest.skip("audio routing test is timing-sensitive on the macOS runner")
    base, port, _, radio = server
    tok_tom = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    tok_amy = _login(base, "amy", "amy-password").cookies["wfweb_session"]
    st, a, abuf = _ws(port, tok_tom)
    st2, b, bbuf = _ws(port, tok_amy)
    assert " 101" in st and " 101" in st2
    ra, rb = _Reader(a, abuf), _Reader(b, bbuf)
    try:
        info = _drain_until(ra, lambda m: m.get("type") == "rigInfo")
        assert info and info.get("txOpus") is True
        assert _drain_until(rb, lambda m: m.get("type") == "rigInfo")
        for sock, r in ((a, ra), (b, rb)):
            _ws_send(sock, {"cmd": "enableAudio", "value": True})
            st_msg = _drain_until(r, lambda m: m.get("type") == "audioStatus")
            assert st_msg, "no audioStatus"
            if not st_msg.get("enabled"):
                pytest.skip(f"browser audio unavailable here: {st_msg.get('reason')}")
        _ws_send(b, {"cmd": "setTxListen", "mode": "op"})
        _ws_send(a, {"cmd": "enableMic", "value": True})
        time.sleep(0.5)
        _ws_send(a, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: radio.find("xmit")[-1:] == ["xmit 1"], timeout=5)
        # A one-byte Opus packet: TOC 0xF8 (CELT fullband 20 ms, mono, one
        # frame) with an empty frame - decodes to 960 samples of silence.
        for i in range(25):
            _ws_send(a, bytes([0x09, 0x00]) + struct.pack("<HH", i, 0) + bytes([0xF8]), opcode=2)
            time.sleep(0.02)
        intercom = sum(1 for op, p in rb.all(2.0) if op == 2 and len(p) > 6 and p[0] == 0x02 and p[1] == 1)
        assert intercom >= 1, "decoded Opus voice never reached the listener"
        _ws_send(a, {"cmd": "setPTT", "value": False})
        assert _wait(lambda: radio.find("xmit")[-1:] == ["xmit 0"], timeout=5)
    finally:
        a.close()
        b.close()


def test_intercom_talk(server):
    """TALK: amy's microphone (0x06) reaches tom as 0x07 with a talker id,
    never comes back to amy, never keys the radio, and both browsers are
    told who is talking (and when she stops)."""
    base, port, _, radio = server
    tok_tom = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    tok_amy = _login(base, "amy", "amy-password").cookies["wfweb_session"]
    st, a, abuf = _ws(port, tok_tom)
    st2, b, bbuf = _ws(port, tok_amy)
    assert " 101" in st and " 101" in st2
    ra, rb = _Reader(a, abuf), _Reader(b, bbuf)
    try:
        assert _drain_until(ra, lambda m: m.get("type") == "rigInfo")
        assert _drain_until(rb, lambda m: m.get("type") == "rigInfo")
        for sock, r in ((a, ra), (b, rb)):
            _ws_send(sock, {"cmd": "enableAudio", "value": True})
            st_msg = _drain_until(r, lambda m: m.get("type") == "audioStatus")
            assert st_msg, "no audioStatus"
            if not st_msg.get("enabled"):
                pytest.skip(f"browser audio unavailable here: {st_msg.get('reason')}")
        xmits = len(radio.find("xmit 1"))
        tone = struct.pack("<480h", *([1000, -1000] * 240))
        for i in range(20):
            _ws_send(b, bytes([0x06, 0x00]) + struct.pack("<HH", i, 0) + tone, opcode=2)
            time.sleep(0.01)

        talk, talkers = [], []
        for op, p in ra.all(2.0):
            if op == 2 and p[:1] == b"\x07":
                talk.append(p)
            elif op == 1:
                m = json.loads(p)
                if m.get("type") == "talkers":
                    talkers.append(m)
        assert talk, "amy's talk audio never reached tom"
        assert talk[0][1] != 0 and struct.unpack("<H", talk[0][4:6])[0] == 48
        assert talk[0][6:] == tone
        assert any(m["who"] == ["amy"] and not m["me"] for m in talkers), talkers
        # She stopped sending: the talker list empties again.
        assert any(m["who"] == [] for m in talkers), talkers

        back = [p for op, p in rb.all(0.5) if op == 2 and p[:1] == b"\x07"]
        assert not back, "the talker heard herself"
        assert len(radio.find("xmit 1")) == xmits, "talk keyed the radio"
    finally:
        a.close()
        b.close()


def test_lockout(server):
    base, _, _, _ = server
    # The earlier sign-ins reset the count: five wrong passwords lock.
    codes = [_login(base, "tom", f"bad{i}").status_code for i in range(5)]
    assert codes[:4] == [401] * 4 and codes[4] == 429, codes
    # Even the right password is refused while locked out.
    r = _login(base, "tom", PASSWORD)
    assert r.status_code == 429 and "Try again" in r.text



@pytest.fixture()
def guest_server(tmp_path):
    """A server with --guest-view, user tom and the mock Flex."""
    yield from _guest_server(tmp_path, [])


@pytest.fixture()
def guest_tune_server(tmp_path):
    """The same with --guest-tune: guests may tune while no user is on."""
    yield from _guest_server(tmp_path, ["--guest-tune"])


def _guest_server(tmp_path, extra):
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    home = str(tmp_path)
    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=f"{home}/.config", WFWEB_NO_TUI="1",
               WFWEB_CONFIG_DIR=home)
    add = subprocess.run([str(WFWEB_BIN), "--add-user", "tom"], input=(PASSWORD + "\n").encode(),
                         capture_output=True, env=env, timeout=20)
    assert add.returncode == 0
    loop = asyncio.new_event_loop()
    radio = MockFlexRadio()
    loop.run_until_complete(radio.start())
    thread = threading.Thread(target=loop.run_forever, daemon=True)
    thread.start()
    port = _free_port()
    proc = subprocess.Popen([str(WFWEB_BIN), "-p", str(port), "--manufacturer", "3", "--lan", "127.0.0.1",
                             "--lan-control", str(radio.control_port), "--lan-audio", str(radio.vita_port),
                             "--guest-view"] + extra,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    try:
        assert _wait(lambda: requests.get(f"http://127.0.0.1:{port + 1}/api/v1/radio/info", timeout=2).ok)
        yield f"https://127.0.0.1:{port}", port, radio
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        loop.call_soon_threadsafe(loop.stop)
        thread.join(timeout=2)


def _guest_token(base):
    r = requests.post(base + "/login", data={"guest": "1"}, verify=False, allow_redirects=False, timeout=10)
    assert r.status_code == 303 and r.headers["Location"] == "/"
    return r.cookies["wfweb_session"]


def test_guest_view(guest_server):
    """--guest-view: the login page's "View only" button gives a session that
    sees everything but is refused every command that changes the radio, keys
    it or reaches other browsers (punch list 2)."""
    base, port, radio = guest_server
    page = requests.get(base + "/login", verify=False, timeout=5)
    assert "View only (no password)" in page.text and 'name="guest"' in page.text
    token = _guest_token(base)
    jar = {"wfweb_session": token}
    assert requests.get(base + "/", cookies=jar, verify=False, timeout=5).status_code == 200
    assert requests.get(base + "/api/v1/radio/info", cookies=jar, verify=False, timeout=5).ok
    # nothing changes through the API on the web port
    assert requests.put(base + "/api/v1/radio/frequency", json={"value": 7100000}, cookies=jar,
                        verify=False, timeout=5).status_code == 403

    st, sock, buf = _ws(port, token)
    assert " 101" in st, st
    rd = _Reader(sock, buf)
    try:
        info = _drain_until(rd, lambda m: m.get("type") == "rigInfo")
        assert info and info.get("guest") is True and info.get("webUser") == "guest"
        before = list(radio.commands)
        for cmd in ({"cmd": "setFrequency", "value": 7100000}, {"cmd": "setPTT", "value": True},
                    {"cmd": "setMode", "value": "CW"}, {"cmd": "ampOperate", "value": True},
                    {"cmd": "flexDsp", "key": "tune", "index": 0, "value": 1}):
            _ws_send(sock, cmd)
            ref = _drain_until(rd, lambda m: m.get("type") == "guestRefused")
            assert ref and ref["cmd"] == cmd["cmd"], (cmd, ref)
        # binary (mic / intercom) is dropped
        _ws_send(sock, bytes([0x03, 0, 0, 0, 0, 0]) + bytes(960), opcode=2)
        # read-only requests still answer
        _ws_send(sock, {"cmd": "timePing", "t0": 1})
        assert _drain_until(rd, lambda m: m.get("type") == "timePong")
        time.sleep(0.5)
        # what the refused commands would have sent (startup's own
        # "slice create ... freq=" may still land in this window)
        new = [c for c in radio.commands[len(before):]
               if c.startswith("xmit") or c.startswith("slice tune") or "mode=CW" in c or "tune=1" in c]
        assert new == [], new
    finally:
        sock.close()


def test_guest_hears_operator_and_who_is_on(guest_server):
    """A guest is on TX LISTEN OPERATOR from the start (punch list 23): while
    tom transmits it gets tom's microphone; asking for ON-AIR is taken as
    OPERATOR, so the radio's MON is not switched on. Every browser gets the
    list of who is connected (punch list 22)."""
    if sys.platform == "darwin":
        pytest.skip("audio routing test is timing-sensitive on the macOS runner")
    base, port, radio = guest_server
    tok_tom = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    st, a, abuf = _ws(port, tok_tom)
    st2, g, gbuf = _ws(port, _guest_token(base))
    assert " 101" in st and " 101" in st2
    ra, rg = _Reader(a, abuf), _Reader(g, gbuf)
    try:
        assert _drain_until(ra, lambda m: m.get("type") == "rigInfo"), "tom: no rigInfo"
        assert _drain_until(rg, lambda m: m.get("type") == "rigInfo"), "guest: no rigInfo"
        cl = _drain_until(ra, lambda m: m.get("type") == "clients" and len(m.get("list", [])) == 2)
        assert cl, "no clients list"
        names = sorted((e["name"], e["you"], e["guest"]) for e in cl["list"])
        assert names == [("guest", False, True), ("tom", True, False)], names
        for sock, r in ((a, ra), (g, rg)):
            _ws_send(sock, {"cmd": "enableAudio", "value": True})
            st_msg = _drain_until(r, lambda m: m.get("type") == "audioStatus")
            assert st_msg, "no audioStatus"
            if not st_msg.get("enabled"):
                pytest.skip(f"browser audio unavailable here: {st_msg.get('reason')}")
        _ws_send(a, {"cmd": "enableMic", "value": True})
        time.sleep(0.5)
        _ws_send(a, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: radio.find("xmit")[-1:] == ["xmit 1"], timeout=5), ("first key-up", radio.find("xmit")[-4:])
        tone = struct.pack("<480h", *([1000, -1000] * 240))
        for i in range(40):
            _ws_send(a, bytes([0x03, 0x00]) + struct.pack("<HH", i, 0) + tone, opcode=2)
            time.sleep(0.01)
        intercom = sum(1 for op, p in rg.all(2.0) if op == 2 and len(p) > 6 and p[0] == 0x02 and p[1] == 1)
        assert intercom >= 1, "the guest did not hear the operator"
        _ws_send(a, {"cmd": "setPTT", "value": False})
        assert _wait(lambda: radio.find("xmit")[-1:] == ["xmit 0"], timeout=5), ("unkey", radio.find("xmit")[-4:])
        time.sleep(0.5)

        # ON-AIR from a guest is OPERATOR: MON stays as it was
        _ws_send(g, {"cmd": "setTxListen", "mode": "air"})
        assert not _drain_until(rg, lambda m: m.get("type") == "guestRefused", timeout=1.0)
        mons = len(radio.find("transmit set mon="))
        _ws_send(a, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: radio.find("xmit")[-1:] == ["xmit 1"], timeout=8), ("second key-up", radio.find("xmit")[-4:])
        time.sleep(1.0)
        assert "transmit set mon=1" not in radio.find("transmit set mon=")[mons:]
        _ws_send(a, {"cmd": "setPTT", "value": False})
    finally:
        a.close()
        g.close()


def test_guest_tune(guest_tune_server):
    """--guest-tune (punch list 40): with no signed-in user on, a guest may
    tune and change the receive side but never transmit; when the last guest
    leaves the radio goes back as it was. A signed-in user connecting puts the
    radio back at once and makes the guests view-only again."""
    base, port, radio = guest_tune_server
    assert _wait(lambda: radio.slice.get("RF_frequency") is not None, timeout=10)
    time.sleep(1.0)
    start = f'{float(radio.slice.get("RF_frequency")):.6f}'
    st, g, gbuf = _ws(port, _guest_token(base))
    assert " 101" in st, st
    rg = _Reader(g, gbuf)
    try:
        info = _drain_until(rg, lambda m: m.get("type") == "rigInfo")
        assert info and info.get("guest") is True and info.get("guestTune") is True, info
        _ws_send(g, {"cmd": "setFrequency", "value": 7123000})
        assert _wait(lambda: "slice tune 0 7.123000" in radio.commands, timeout=5), radio.commands[-8:]
        # never transmit, nor change the transmit side
        for cmd in ({"cmd": "setPTT", "value": True}, {"cmd": "setRfPower", "value": 0.5},
                    {"cmd": "flexDsp", "key": "tune", "index": 0, "value": 1},
                    {"cmd": "flexDsp", "key": "micLevel", "index": 0, "value": 10},
                    {"cmd": "flexMemory", "action": "remove", "id": 1},
                    {"cmd": "ampOperate", "value": True}, {"cmd": "sendCW", "text": "TEST"}):
            _ws_send(g, cmd)
            ref = _drain_until(rg, lambda m: m.get("type") == "guestRefused")
            assert ref and ref["cmd"] == cmd["cmd"], (cmd, ref)
        assert not radio.find("xmit 1") and not radio.find("transmit tune 1")
    finally:
        g.close()
    # the last guest left: back where it was
    assert _wait(lambda: f"slice tune 0 {start}" in radio.commands, timeout=5), (start, radio.commands[-8:])

    # A guest tunes, then tom signs in: the radio goes back and the guest is view-only.
    st, g, gbuf = _ws(port, _guest_token(base))
    rg = _Reader(g, gbuf)
    tok_tom = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    a = None
    try:
        assert _drain_until(rg, lambda m: m.get("type") == "rigInfo")
        _ws_send(g, {"cmd": "setFrequency", "value": 7155000})
        assert _wait(lambda: "slice tune 0 7.155000" in radio.commands, timeout=5)
        n = len(radio.commands)
        st2, a, abuf = _ws(port, tok_tom)
        assert " 101" in st2
        mode = _drain_until(rg, lambda m: m.get("type") == "guestMode")
        assert mode and mode["tune"] is False, mode
        assert _wait(lambda: f"slice tune 0 {start}" in radio.commands[n:], timeout=5), radio.commands[n:]
        _ws_send(g, {"cmd": "setFrequency", "value": 7166000})
        ref = _drain_until(rg, lambda m: m.get("type") == "guestRefused")
        assert ref and ref["cmd"] == "setFrequency"
        # tom leaves: the guest may tune again
        a.close()
        a = None
        mode = _drain_until(rg, lambda m: m.get("type") == "guestMode")
        assert mode and mode["tune"] is True, mode
    finally:
        g.close()
        if a:
            a.close()


class _NtfyStub:
    """A local stand-in for ntfy.sh: records each POST (path, headers, body)."""

    def __init__(self):
        import http.server
        posts = self.posts = []

        class H(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                n = int(self.headers.get("Content-Length", 0))
                posts.append((self.path, dict(self.headers), self.rfile.read(n).decode()))
                self.send_response(200)
                self.send_header("Content-Length", "2")
                self.end_headers()
                self.wfile.write(b"{}")

            def log_message(self, *a):
                pass

        self.httpd = http.server.HTTPServer(("127.0.0.1", 0), H)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()


@pytest.fixture()
def request_server(tmp_path):
    """--allow-requests with a settings file: ntfy pointed at a local stub."""
    stub = _NtfyStub()
    ini = tmp_path / "flexweb.ini"
    ini.write_text("[Web]\nStationRules=Be nice on the air.\n"
                   f"[Notify]\nNtfyServer=http://127.0.0.1:{stub.port}\nNtfyTopic=fltest\n")
    for v in _guest_server(tmp_path, ["--allow-requests", "-s", str(ini)]):
        yield v + (stub,)
    stub.httpd.shutdown()


def test_request_access_and_roles(request_server):
    """Punch list 41: a ham requests access from the sign-in page; the admin
    is told (ntfy push, a count on the page), approves as LISTENER (receive
    only, tunes while no operator is on), promotes to OPERATOR, suspends."""
    base, port, radio, stub = request_server
    assert 'href="/request"' in requests.get(base + "/login", verify=False, timeout=5).text
    page = requests.get(base + "/request", verify=False, timeout=5).text
    assert "Be nice on the air." in page and 'name="call"' in page

    form = {"call": "k0tst", "name": "Terry Test", "email": "t@example.com", "password": "longpassword1",
            "note": "Club member", "rules": "1"}
    no_rules = dict(form)
    del no_rules["rules"]
    r = requests.post(base + "/request", data=no_rules, verify=False, timeout=10)
    assert r.status_code == 400 and "station rules" in r.text
    r = requests.post(base + "/request", data=form, verify=False, timeout=10)
    assert r.status_code == 200 and "Request sent" in r.text, r.text[-400:]
    r = requests.post(base + "/request", data=form, verify=False, timeout=10)
    assert r.status_code == 400 and "already waiting" in r.text
    # the push: no lookup configured for a US call, so it goes at once
    assert _wait(lambda: stub.posts, timeout=20), "no ntfy push"
    path, headers, body = stub.posts[0]
    assert path == "/fltest" and "K0TST requests access" in body and "Terry Test" in body, stub.posts
    assert "access request" in headers.get("Title", "")
    # not approved yet
    r = _login(base, "K0TST", "longpassword1")
    assert r.status_code == 401 and "waiting for the station owner" in r.text
    # rate limit: three per address per hour (the refused one without the
    # rules box did not count)
    assert requests.post(base + "/request", data=dict(form, call="X"), verify=False, timeout=10).status_code == 400
    assert requests.post(base + "/request", data=dict(form, call="K0TSU"), verify=False, timeout=10).status_code == 429

    tok_tom = _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    st, a, abuf = _ws(port, tok_tom)
    ra = _Reader(a, abuf)
    k = None
    try:
        info = _drain_until(ra, lambda m: m.get("type") == "rigInfo")
        assert info["role"] == "admin" and info["guest"] is False
        cnt = _drain_until(ra, lambda m: m.get("type") == "accessRequests")
        assert cnt and cnt["count"] == 1, cnt
        _ws_send(a, {"cmd": "usersList"})
        lst = _drain_until(ra, lambda m: m.get("type") == "usersResult")
        assert [q["call"] for q in lst["requests"]] == ["K0TST"]
        q = lst["requests"][0]
        assert q["name"] == "Terry Test" and q["note"] == "Club member" and "hash" not in q
        assert q.get("lookup", {}).get("found") is False
        _ws_send(a, {"cmd": "userApprove", "name": "K0TST", "role": "listener"})
        res = _drain_until(ra, lambda m: m.get("type") == "usersResult" and m.get("cmd") == "userApprove")
        assert res["ok"] and res["requests"] == []
        assert {"K0TST": "listener", "tom": "admin"} == {u["name"]: u["role"] for u in res["users"]}

        # The listener: receive only; view only while tom (admin) is on.
        tok_k = _login(base, "K0TST", "longpassword1").cookies["wfweb_session"]
        st2, k, kbuf = _ws(port, tok_k)
        rk = _Reader(k, kbuf)
        kinfo = _drain_until(rk, lambda m: m.get("type") == "rigInfo")
        assert kinfo["role"] == "listener" and kinfo["guest"] is True and kinfo["guestTune"] is False
        assert kinfo["webUser"] == "K0TST"
        _ws_send(k, {"cmd": "setFrequency", "value": 7111000})
        assert _drain_until(rk, lambda m: m.get("type") == "guestRefused")
        _ws_send(k, {"cmd": "usersList"})
        assert _drain_until(rk, lambda m: m.get("type") == "guestRefused" and m.get("cmd") == "usersList")
        # nothing changes through the API either
        assert requests.put(base + "/api/v1/radio/frequency", json={"value": 7100000}, cookies={"wfweb_session": tok_k},
                            verify=False, timeout=5).status_code == 403
        a.close()
        a = None
        mode = _drain_until(rk, lambda m: m.get("type") == "guestMode")
        assert mode and mode["tune"] is True, mode
        _ws_send(k, {"cmd": "setFrequency", "value": 7111000})
        assert _wait(lambda: "slice tune 0 7.111000" in radio.commands, timeout=5)
        _ws_send(k, {"cmd": "setPTT", "value": True})
        assert _drain_until(rk, lambda m: m.get("type") == "guestRefused" and m.get("cmd") == "setPTT")
        assert not radio.find("xmit 1")

        # tom promotes K0TST: the open browser follows at once.
        st, a, abuf = _ws(port, tok_tom)
        ra = _Reader(a, abuf)
        assert _drain_until(ra, lambda m: m.get("type") == "rigInfo")
        _ws_send(a, {"cmd": "userSetRole", "name": "K0TST", "role": "operator"})
        res = _drain_until(ra, lambda m: m.get("type") == "usersResult" and m.get("cmd") == "userSetRole")
        assert res["ok"], res
        kinfo = _drain_until(rk, lambda m: m.get("type") == "rigInfo" and m.get("role") == "operator")
        assert kinfo and kinfo["guest"] is False
        # the admin cannot demote or remove itself
        _ws_send(a, {"cmd": "userSetRole", "name": "tom", "role": "listener"})
        res = _drain_until(ra, lambda m: m.get("type") == "usersResult" and m.get("cmd") == "userSetRole")
        assert res["ok"] is False
        # suspended: the browser is closed and signing in is refused
        _ws_send(a, {"cmd": "userSetRole", "name": "K0TST", "role": "suspended"})
        assert _drain_until(ra, lambda m: m.get("type") == "usersResult" and m.get("ok") is True)
        r = _login(base, "K0TST", "longpassword1")
        assert r.status_code == 401 and "suspended" in r.text
    finally:
        if a:
            a.close()
        if k:
            k.close()


# ─── Audit 2.2, 2.4, 2.5, 2.6 ──────────────────────────────────────────────


@pytest.fixture()
def rest_server(tmp_path):
    """--rest and three users: tom (admin), lis (listener), sus (suspended)."""
    for v in _guest_server(tmp_path, ["--rest"]):
        env = _env(tmp_path)
        for name in ("lis", "sus", "op"):
            subprocess.run([str(WFWEB_BIN), "--add-user", name], input=(PASSWORD + "\n").encode(),
                           capture_output=True, env=env, timeout=20, check=True)
        token = _login(v[0], "tom", PASSWORD).cookies["wfweb_session"]
        st, admin, buf = _ws(v[1], token)
        rd = _Reader(admin, buf)
        for name, role in (("lis", "listener"), ("sus", "suspended"), ("op", "operator")):
            _set_role(admin, rd, name, role)
        yield v + (env, admin, rd)
        admin.close()


def _env(home):
    return dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=f"{home}/.config", WFWEB_NO_TUI="1",
                WFWEB_CONFIG_DIR=str(home))


def _set_role(admin, rd, name, role):
    _ws_send(admin, {"cmd": "userSetRole", "name": name, "role": role})
    res = _drain_until(rd, lambda m: m.get("type") == "usersResult" and m.get("cmd") == "userSetRole")
    assert res and res["ok"], res


def _own_address():
    """An address of this machine that is not loopback, without any traffic."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.connect(("192.0.2.1", 9))
            a = s.getsockname()[0]
        except OSError:
            return None
    return None if a.startswith("127.") else a


def test_other_sites_are_refused(guest_server):
    """2.4: a page of another web site can neither use the REST port of this
    computer nor open the WebSocket; scripts and the server's own page can."""
    base, port, _ = guest_server
    rest = f"http://127.0.0.1:{port + 1}/api/v1/radio"
    evil = {"Origin": "https://evil.example"}

    def put(headers, url=rest):
        return requests.put(url + "/ptt", json={}, headers=headers, timeout=5)
    # An empty body is a 400 once the request is let through.
    assert put({}).status_code == 400
    for h in (evil, {"Origin": "null"}, {"Sec-Fetch-Site": "cross-site"}):
        assert put(h).status_code == 403, h
        assert requests.get(rest + "/info", headers=h, timeout=5).status_code == 403, h
    assert put({"Origin": f"http://127.0.0.1:{port}"}).status_code == 400
    assert put({"Origin": f"https://127.0.0.1:{port}", "Sec-Fetch-Site": "same-site"}).status_code == 400
    # a name pointed at 127.0.0.1 from outside
    assert put({"Origin": "http://evil.example", "Host": "evil.example"}).status_code == 403
    r = requests.get(rest + "/info", timeout=5)
    assert r.ok and "Access-Control-Allow-Origin" not in r.headers
    pre = requests.options(rest + "/ptt", headers=dict(evil, **{"Access-Control-Request-Method": "PUT"}), timeout=5)
    assert pre.status_code == 403 and "Access-Control-Allow-Origin" not in pre.headers

    # The web port behind a proxy that renames the host.
    jar = {"wfweb_session": _login(base, "tom", PASSWORD).cookies["wfweb_session"]}

    def web(headers):
        return requests.put(base + "/api/v1/radio/ptt", json={}, headers=headers, cookies=jar, verify=False, timeout=5)
    assert web(evil).status_code == 403
    assert web({"Origin": "https://radio.example"}).status_code == 403
    assert web({"Origin": "https://radio.example", "X-Forwarded-Host": "radio.example"}).status_code == 400
    assert web({"Origin": "https://radio.example", "Sec-Fetch-Site": "same-origin"}).status_code == 400
    assert requests.post(base + "/login", data={"user": "tom", "password": PASSWORD}, headers=evil,
                         verify=False, allow_redirects=False, timeout=5).status_code == 403

    # WebSocket: the handshake of another site's page gets no radio.
    def rig_info(origin):
        st, sock, buf = _ws(port, jar["wfweb_session"] + "\r\nOrigin: " + origin)
        try:
            return _drain_until(_Reader(sock, buf), lambda m: m.get("type") == "rigInfo", timeout=3)
        finally:
            sock.close()
    assert rig_info(f"https://127.0.0.1:{port}")
    assert rig_info(f"http://127.0.0.1:{port + 1}")
    assert not rig_info("https://evil.example")


def test_allowed_origin(tmp_path):
    """2.4: an origin named in the settings file gets the CORS headers, for
    itself only."""
    ini = tmp_path / "allowed.ini"
    ini.write_text("[Web]\nAllowedOrigins=https://dash.example, http://other.example:3000\n")
    for base, port, _ in _guest_server(tmp_path, ["-s", str(ini)]):
        ptt = f"http://127.0.0.1:{port + 1}/api/v1/radio/ptt"
        mine = {"Origin": "https://dash.example", "Access-Control-Request-Method": "PUT"}
        pre = requests.options(ptt, headers=mine, timeout=5)
        assert pre.status_code in (200, 204) and pre.headers["Access-Control-Allow-Origin"] == "https://dash.example"
        r = requests.put(ptt, json={}, headers={"Origin": "http://other.example:3000"}, timeout=5)
        assert r.status_code == 400 and r.headers["Access-Control-Allow-Origin"] == "http://other.example:3000"
        assert requests.put(ptt, json={}, headers={"Origin": "http://dash.example"}, timeout=5).status_code == 403


def test_rest_follows_the_roles(rest_server):
    """2.5: --rest gives a listener or a suspended user no more than the page."""
    base, port, radio, env, admin, rd = rest_server
    addr = _own_address()
    if not addr:
        pytest.skip("this machine has only a loopback address")
    ptt = f"http://{addr}:{port + 1}/api/v1/radio/ptt"

    def put(user, on, pw=PASSWORD):
        return requests.put(ptt, json={"transmitting": on}, auth=(user, pw), timeout=5).status_code
    assert requests.put(ptt, json={"transmitting": True}, timeout=5).status_code == 401
    assert requests.get(ptt, auth=("lis", PASSWORD), timeout=5).ok
    assert put("lis", True) == 403
    assert put("sus", True) == 401
    assert requests.get(ptt, auth=("sus", PASSWORD), timeout=5).status_code == 401
    assert not radio.find("xmit 1")
    # The operator may; suspended while keyed over REST = unkeyed, refused.
    assert put("op", True) == 202
    assert _wait(lambda: radio.find("xmit 1"), timeout=5)
    radio.commands.clear()
    _set_role(admin, rd, "op", "suspended")
    assert _wait(lambda: radio.find("xmit 0"), timeout=4), radio.commands
    assert put("op", True) == 401
    # A new password ends the remembered sign-in at once.
    _set_role(admin, rd, "op", "operator")
    assert put("op", False) == 202
    subprocess.run([str(WFWEB_BIN), "--passwd", "op"], input=b"another-password\n", capture_output=True,
                   env=env, timeout=20, check=True)
    assert put("op", False) == 401
    assert put("op", False, "another-password") == 202


def test_open_pages_follow_the_account(rest_server):
    """2.6: a user who is suspended, demoted or gets a new password (from
    another program) loses the open page's rights at once; while he
    transmits, the radio is unkeyed."""
    base, port, radio, env, admin, rd = rest_server

    def key(user, pw=PASSWORD):
        st, sock, buf = _ws(port, _login(base, user, pw).cookies["wfweb_session"])
        r = _Reader(sock, buf)
        assert _drain_until(r, lambda m: m.get("type") == "rigInfo")
        _ws_send(sock, {"cmd": "setPTT", "value": True})
        assert _wait(lambda: radio.find("xmit 1"), timeout=5)
        radio.commands.clear()
        return sock, r

    def closed(reader):
        return any(op == 8 for op, _ in reader.all(timeout=5))

    sock, r = key("op")
    _set_role(admin, rd, "op", "listener")
    assert _wait(lambda: radio.find("xmit 0"), timeout=3), radio.commands
    _ws_send(sock, {"cmd": "setPTT", "value": True})
    assert _drain_until(r, lambda m: m.get("type") == "guestRefused")
    sock.close()

    _set_role(admin, rd, "op", "operator")
    sock, r = key("op")
    _set_role(admin, rd, "op", "suspended")
    assert _wait(lambda: radio.find("xmit 0"), timeout=3), radio.commands
    # A page that ignores the close keys nothing more.
    _ws_send(sock, {"cmd": "setPTT", "value": True})
    assert closed(r)
    sock.close()
    assert not radio.find("xmit 1")

    _set_role(admin, rd, "op", "operator")
    sock, r = key("op")
    subprocess.run([str(WFWEB_BIN), "--passwd", "op"], input=b"another-password\n", capture_output=True,
                   env=env, timeout=20, check=True)
    assert _wait(lambda: radio.find("xmit 0"), timeout=4), radio.commands
    assert closed(r)
    sock.close()


def _tls(port, rcvbuf=0):
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    return ctx.wrap_socket(s)


def _status(sock):
    try:
        return sock.recv(200).split(b"\r\n", 1)[0].decode(errors="replace")
    except (ConnectionError, ssl.SSLError, socket.timeout) as e:
        return repr(e)


def test_page_files_share_a_connection(guest_server):
    """A lost connection held a page load up for 20 s when every file had one
    of its own: the files keep it open, everything else still closes it."""
    base, port, _ = guest_server
    cookie = "Cookie: wfweb_session=" + _login(base, "tom", PASSWORD).cookies["wfweb_session"]
    s = _tls(port)
    f = s.makefile("rb")

    def ask(path, *extra, after=b""):
        s.sendall("\r\n".join([f"GET {path} HTTP/1.1", "Host: x", cookie, *extra, "", ""]).encode() + after)
        head = {}
        code = int(f.readline().split()[1])
        while (line := f.readline().strip()):
            k, v = line.decode().split(": ", 1)
            head[k.lower()] = v
        body = f.read(int(head.get("content-length", 0)))
        return code, head, body

    code, head, body = ask("/ctcss.js")
    assert code == 200 and head["connection"] == "keep-alive" and body
    assert ask("/ctcss.js", "If-None-Match: " + head["etag"])[0] == 304
    assert ask("/nothing.js")[0] == 404
    assert ask("/packet.js", "Accept-Encoding: deflate")[1]["content-encoding"] == "deflate"
    code, head, _ = ask("/ctcss.js", "Connection: close")
    assert code == 200 and head["connection"] == "close" and f.read() == b""
    s.close()

    s = _tls(port)                      # a second request sent ahead: answered once, closed
    f = s.makefile("rb")
    assert ask("/ctcss.js", after=b"GET /dxcc.js HTTP/1.1\r\nHost: x\r\n\r\n")[1]["connection"] == "close"
    assert f.read() == b""
    s.close()

    s = _tls(port)                      # the session is looked at on every request
    f = s.makefile("rb")
    assert ask("/ctcss.js")[0] == 200
    requests.get(base + "/logout", headers={"Cookie": cookie[8:]}, verify=False, timeout=5, allow_redirects=False)
    assert ask("/ctcss.js")[0] == 401
    s.close()


def test_request_limits(guest_server):
    """2.6: sizes before a login, a request that never ends, too many
    connections; a signed-in logbook import may be large."""
    base, port, _ = guest_server
    slow = _tls(port)
    slow.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n")
    t0 = time.monotonic()

    s = _tls(port)
    s.sendall(b"POST /login HTTP/1.1\r\nHost: x\r\nContent-Length: 50000000\r\n\r\nuser=")
    assert " 401 " in _status(s)
    s.close()
    s = _tls(port)
    s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\nX: " + b"a" * 40000)
    assert " 431 " in _status(s)
    s.close()
    s = _tls(port)
    s.sendall(b"POST /login HTTP/1.1\r\nHost: x\r\nContent-Length: -5\r\n\r\n")
    assert " 400 " in _status(s)
    s.close()

    jar = {"wfweb_session": _login(base, "tom", PASSWORD).cookies["wfweb_session"]}
    big = b"x" * 3_000_000
    r = requests.post(base + "/api/v1/logbook/adif", data=big, cookies=jar, verify=False, timeout=15)
    assert r.status_code == 202, r.text
    assert requests.post(f"http://127.0.0.1:{port + 1}/api/v1/logbook/adif", data=big, timeout=15).status_code == 202

    socks = [socket.create_connection(("127.0.0.1", port), timeout=5) for _ in range(300)]
    time.sleep(1)
    gone = 0
    for x in socks:
        x.setblocking(False)
        try:
            gone += x.recv(1) == b""
        except BlockingIOError:
            pass
        except OSError:
            gone += 1
    assert gone >= 40, gone
    for x in socks:
        x.close()
    assert _wait(lambda: requests.get(base + "/login", verify=False, timeout=3).ok, timeout=10)

    slow.settimeout(30)
    assert _status(slow) == "" or "Reset" in _status(slow)
    assert 15 < time.monotonic() - t0 < 25
    slow.close()


def test_a_browser_that_stops_reading(rest_server):
    """2.6: audio for a browser that does not read is skipped, not queued
    without end; its messages still arrive once it reads again."""
    base, port, radio, env, admin, rd = rest_server
    st, slow, buf = _ws(port, _login(base, "tom", PASSWORD).cookies["wfweb_session"])
    sr = _Reader(slow, buf)
    assert _drain_until(sr, lambda m: m.get("type") == "rigInfo")
    _ws_send(slow, {"cmd": "enableAudio", "value": True})
    time.sleep(0.5)
    # Intercom frames of 24 kB from the other browser: 48 MB in all.
    frame = b"\x06\x00\x00\x00\x00\x00" + os.urandom(24000)
    for i in range(2000):
        _ws_send(admin, frame, opcode=2)
        if i % 50 == 0:
            for _ in rd.all(timeout=0.02):
                pass
    _set_role(admin, rd, "lis", "operator")      # someone's message in between
    got = 0
    for op, payload in sr.all(timeout=6):
        if op == 2 and payload[:1] == b"\x07":
            got += len(payload)
    slow.close()
    assert 0 < got < 24_000_000, got


def test_guesses_at_once(guest_server):
    """2.6: twenty guesses sent together are not twenty tries."""
    from concurrent.futures import ThreadPoolExecutor
    base, _, _ = guest_server
    with ThreadPoolExecutor(20) as ex:
        codes = list(ex.map(lambda i: _login(base, "tom", f"bad{i}").status_code, range(20)))
    assert codes.count(401) <= 5 and codes.count(429) >= 15, codes
    assert _login(base, "tom", PASSWORD).status_code == 429


@pytest.mark.parametrize("damage", ["cert", "key", "pair"])
def test_damaged_certificate_is_replaced(tmp_path, damage):
    """2.2: a damaged certificate used to turn encryption off at every start."""
    if not WFWEB_BIN.exists():
        pytest.skip(f"wfweb binary not found at {WFWEB_BIN}")
    env = dict(_env(tmp_path), XDG_DATA_HOME=str(tmp_path / "data"))

    def run_once():
        port = _free_port()
        log = tmp_path / f"{port}.log"
        proc = subprocess.Popen([str(WFWEB_BIN), "-p", str(port), "-l", str(log), "--manufacturer", "3",
                                 "--lan", "127.0.0.1", "--lan-control", "1"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        try:
            ok = _wait(lambda: requests.get(f"https://127.0.0.1:{port}/", verify=False, timeout=2).ok, timeout=10)
        finally:
            proc.terminate()
            proc.wait(timeout=8)
        return ok, log.read_text(errors="replace")
    ok, log = run_once()
    certs = list(Path(tmp_path).rglob("wfweb-web.crt"))
    if not certs:
        pytest.skip("the certificate is kept outside $HOME here")
    assert ok, log
    cert, key = certs[0], certs[0].with_suffix(".key")
    if os.name == "posix":
        assert key.stat().st_mode & 0o077 == 0
    before = cert.read_text()
    if damage == "cert":
        cert.write_text(before[:len(before) // 2])
    elif damage == "key":
        key.write_text("")
    else:   # two good files that do not belong together
        key.write_text((PROJECT_ROOT / "tests" / "smartlink_test_key.pem").read_text())
    ok, log = run_once()
    assert ok, "no HTTPS after the damage:\n" + log[-3000:]
    assert "making a new certificate" in log
    assert cert.with_suffix(".crt.bad").exists() and key.with_suffix(".key.bad").exists()
    assert cert.read_text() != before
    again = cert.read_text()
    ok, log = run_once()                          # once, not at every start
    assert ok and cert.read_text() == again
