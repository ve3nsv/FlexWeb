"""FUNC > SERVER: the log download, UPGRADE and GO BACK, each behind the
admin's password; the root helper (packaging/upgrade/flexweb-upgrade) against
a made-up package tree, release and systemctl."""

from __future__ import annotations

import hashlib
import http.server
import io
import json
import os
import shutil
import subprocess
import sys
import threading
import time
import zipfile
from pathlib import Path

import pytest
import requests
import urllib3

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_web_login import WFWEB_BIN, _free_port, _wait  # noqa: E402

urllib3.disable_warnings()
ROOT = Path(__file__).resolve().parent.parent
HELPER = ROOT / "packaging/upgrade/flexweb-upgrade"
PW = "correct-horse-9"

pytestmark = pytest.mark.skipif(sys.platform != "linux", reason="the Ubuntu package only")

# ---- the helper -----------------------------------------------------------

# Stands in for dpkg / apt / systemctl. "Installing" a package copies the
# build number inside it into build.json; restarting FlexWeb reports ready,
# unless that build is marked broken.
FAKE = r'''#!/usr/bin/python3
import json, os, sys
R = os.environ["FLEXWEB_UPGRADE_ROOT"]; me = os.path.basename(sys.argv[0]); a = sys.argv[1:]
open(R + "/calls", "a").write(" ".join([me] + a) + "\n")
B = R + "/usr/share/flexweb/build.json"
if me == "dpkg-deb" and a[0] == "-f":
    print({"Package": json.load(open(a[1]))["name"], "Architecture": "amd64"}[a[2]])
elif me == "dpkg-deb":
    b = json.load(open(B)); json.dump({"name": "wfweb", "build": b["build"]}, open(a[-1], "w"))
elif me == "dpkg":
    print("amd64")
elif me == "dpkg-query" and a[0] == "-s":
    print("Package: wfweb\nStatus: install ok installed\nVersion: 1")
elif me == "apt-get":
    p = json.load(open(a[-1]))
    if p.get("bad"): print("E: broken package"); sys.exit(100)
    b = json.load(open(B)); b["build"] = p["build"]; json.dump(b, open(B, "w"))
elif me == "systemctl":
    if a[0] == "is-active": sys.exit(0)
    if a[0] == "restart":
        n = json.load(open(B))["build"]
        if n != int(os.environ.get("BROKEN", 0)): open(R + "/var/lib/flexweb/request/ready", "w").write(str(n))
'''


@pytest.fixture
def box(tmp_path):
    root, web, bin_ = tmp_path / "root", tmp_path / "web", tmp_path / "bin"
    for d in (root / "var/lib/flexweb/request", root / "usr/share/flexweb", web, bin_):
        d.mkdir(parents=True)
    for n in ("dpkg", "dpkg-deb", "dpkg-query", "apt-get", "systemctl"):
        (bin_ / n).write_text(FAKE)
        (bin_ / n).chmod(0o755)

    class H(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a):
            super().__init__(*a, directory=str(web))

        def log_message(self, *a):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()

    class Box:
        state = root / "var/lib/flexweb"
        env = dict(os.environ, FLEXWEB_UPGRADE_ROOT=str(root), PATH=f"{bin_}:{os.environ['PATH']}",
                   FLEXWEB_UPGRADE_READY_WAIT="1", FLEXWEB_UPGRADE_STEADY="0", FLEXWEB_UPGRADE_IDLE_WAIT="1", no_proxy="*")

        def publish(self, build, **over):
            p = {"name": "wfweb", "build": build, **over.pop("package", {})}
            data = json.dumps(p).encode()
            (web / "new.deb").write_bytes(data)
            m = {"build": build, "file": "new.deb", "size": len(data), "sha256": hashlib.sha256(data).hexdigest(), **over}
            (web / "latest.json").write_text(json.dumps(m))

        def run(self, what, idle=True, **env):
            (self.state / "request/go").write_text(what)
            p = subprocess.Popen([sys.executable, "-I", str(HELPER)], env={**self.env, **env})
            while p.poll() is None:
                if idle and self.status().get("state") == "waiting":
                    (self.state / "request/idle").write_text("1")
                time.sleep(0.02)
            assert p.returncode == 0
            return self.status()

        def status(self):
            try:
                return json.loads((self.state / "status.json").read_text())
            except (OSError, ValueError):
                return {}

        def build(self):
            return json.loads((root / "usr/share/flexweb/build.json").read_text())["build"]

        def calls(self):
            return (root / "calls").read_text() if (root / "calls").exists() else ""

    (root / "usr/share/flexweb/build.json").write_text(json.dumps(
        {"build": 10, "ready": 1, "base": f"http://127.0.0.1:{srv.server_port}/", "manifest": "latest.json"}))
    yield Box()
    srv.shutdown()


def test_upgrade_then_back(box):
    box.publish(11)
    s = box.run("upgrade")
    assert (s["state"], box.build()) == ("done", 11), s
    assert json.loads((box.state / "previous.json").read_text())["build"] == 10
    s = box.run("back")
    assert (s["state"], box.build()) == ("done", 10), s
    assert not (box.state / "previous.deb").exists() and not (box.state / "work").exists()
    assert "no earlier version" in box.run("back")["text"]


def test_a_build_that_does_not_start_is_undone(box):
    box.publish(11)
    s = box.run("upgrade", BROKEN="11")
    assert s["state"] == "failed" and "version from before is back" in s["text"]
    assert box.build() == 10 and not (box.state / "previous.deb").exists()


def test_never_restarted_while_transmitting(box):
    box.publish(11)
    s = box.run("upgrade", idle=False)
    assert s["state"] == "failed" and "kept transmitting" in s["text"]
    assert box.build() == 10 and "systemctl restart" not in box.calls()


@pytest.mark.parametrize("over,why", [
    ({"sha256": "0" * 64}, "not complete"),
    ({"size": 5}, "not complete"),
    ({"file": "../../etc/x.deb"}, "makes no sense"),
    ({"file": "missing.deb"}, "did not work"),
    ({"package": {"name": "other"}}, "not FlexWeb"),
    ({"package": {"bad": 1}}, "version from before is back"),
])
def test_bad_downloads_change_nothing(box, over, why):
    box.publish(11, **over)
    s = box.run("upgrade")
    assert s["state"] == "failed" and why in s["text"], s
    assert box.build() == 10


def test_only_newer_builds_and_only_known_words(box):
    box.publish(10)
    assert "newest" in box.run("upgrade")["text"]
    (box.state / "status.json").unlink()
    box.run("install http://example.com/x.deb")
    assert box.status() == {} and "apt-get" not in box.calls()


def test_a_link_or_a_pipe_is_not_followed(box, tmp_path):
    box.publish(11)
    (tmp_path / "word").write_text("upgrade")
    go = box.state / "request/go"
    for make in (lambda: go.symlink_to(tmp_path / "word"), lambda: os.mkfifo(go)):
        make()
        subprocess.run([sys.executable, "-I", str(HELPER)], env=box.env, timeout=10, check=True)
        assert not os.path.lexists(go) and box.build() == 10
    assert (tmp_path / "word").exists()


# ---- the server -----------------------------------------------------------

@pytest.fixture
def server(tmp_path):
    if not WFWEB_BIN.exists():
        pytest.skip("wfweb binary not built")
    root = tmp_path / "root"
    state = root / "var/lib/flexweb"
    (state / "request").mkdir(parents=True)
    (root / "usr/share/flexweb").mkdir(parents=True)
    (root / "usr/share/flexweb/build.json").write_text(json.dumps(
        {"build": 10, "ready": 1, "base": "http://127.0.0.1:9/", "manifest": "x.json"}))
    port = _free_port()
    env = dict(os.environ, HOME=str(tmp_path), XDG_CONFIG_HOME=str(tmp_path / "c"), XDG_DATA_HOME=str(tmp_path / "d"),
               WFWEB_CONFIG_DIR=str(tmp_path / "cfg"), FLEXWEB_UPGRADE_ROOT=str(root), WFWEB_NO_TUI="1",
               WFWEB_NO_AUTOCONNECT="1", QT_QPA_PLATFORM="offscreen")
    for u in ("boss", "op"):
        subprocess.run([str(WFWEB_BIN), "--add-user", u], input=f"{PW}\n{PW}\n", text=True, env=env, check=True,
                       capture_output=True, timeout=30)
    users = tmp_path / "cfg/webusers.ini"
    kept = [x for x in users.read_text().split("[") if x and not x.startswith("roles]")]
    users.write_text("".join("[" + x for x in kept) + "\n[roles]\nboss=admin\nop=operator\n")
    log = tmp_path / "logs" / "server.log"
    log.parent.mkdir()
    log.write_text("the run before\n")
    p = subprocess.Popen([str(WFWEB_BIN), "-p", str(port), "-l", str(log), "-s", str(tmp_path / "s.ini")], env=env,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    base = f"https://127.0.0.1:{port}"

    def login(user):
        s = requests.Session()
        s.verify = False
        s.trust_env = False
        r = s.post(base + "/login", data={"user": user, "password": PW}, allow_redirects=False)
        return s if r.status_code == 303 else None

    try:
        yield base, _wait(lambda: login("boss")), login, state, log
    finally:
        p.terminate()
        p.wait(20)


def _ask(s, base, action, password=PW):
    return s.post(base + "/api/server", json={"action": action, "password": password}, timeout=20)


def test_log_download(server):
    base, boss, login, state, log = server
    assert log.with_name("server.log.1").read_text() == "the run before\n"
    r = _ask(boss, base, "log")
    assert r.status_code == 200, r.text
    z = zipfile.ZipFile(io.BytesIO(r.content))
    assert z.testzip() is None
    assert z.read("wfweb-server-previous.log") == b"the run before\n"
    now = z.read("wfweb-server.log").decode()
    assert "Web HTTPS server listening" in now and PW not in log.read_text()


def test_password_and_role(server):
    base, boss, login, state, log = server
    r = _ask(boss, base, "upgrade", "nope")
    assert r.status_code == 403 and "Wrong password" in r.text
    assert not (state / "request/go").exists()
    assert _ask(login("op"), base, "log").status_code == 403
    out = requests.Session()
    out.trust_env = False
    assert out.post(base + "/api/server", json={"action": "log", "password": PW}, verify=False).status_code == 401
    r = boss.post(base + "/api/server", json={"action": "log", "password": PW}, headers={"Origin": "https://evil.example"})
    assert r.status_code == 403
    assert _ask(boss, base, "rm").status_code == 400
    # the lockout counts these guesses too
    codes = [_ask(boss, base, "log", "guess").status_code for _ in range(6)]
    assert codes[-1] == 429, codes


def test_upgrade_request_and_idle(server):
    base, boss, login, state, log = server
    assert (state / "request/ready").exists()
    assert _ask(boss, base, "upgrade").status_code == 200
    assert (state / "request/go").read_text() == "upgrade"
    assert _ask(boss, base, "back").status_code == 409        # one at a time

    def put(**o):
        (state / "s").write_text(json.dumps({**o, "time": int(time.time()) + 1}))
        os.replace(state / "s", state / "status.json")
    put(state="installing")
    time.sleep(1)
    assert not (state / "request/idle").exists()
    put(state="waiting")
    _wait(lambda: (state / "request/idle").exists(), 5)
    put(state="failed", text="x")
    _wait(lambda: "Upgrade: failed x" in log.read_text(), 5)
    assert _ask(boss, base, "back").status_code == 200
