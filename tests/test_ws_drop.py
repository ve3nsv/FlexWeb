"""A short network drop between the browser and the server (audit 6.12):
tests/ws_drop_page.cjs drives the real page in Chromium through a TCP proxy
that this test cuts. Skipped without playwright and its browser."""

from __future__ import annotations

import os
import shutil
import socket
import subprocess
import sys
import threading
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_flex_link import make  # noqa: E402,F401  (fixture)

HERE = Path(__file__).resolve().parent


class Proxy:
    """127.0.0.1:port -> the server; cut() drops every connection open now."""

    def __init__(self, target: int):
        self.target = target
        self.pairs = []
        self.srv = socket.create_server(("127.0.0.1", 0))
        self.port = self.srv.getsockname()[1]
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                a, _ = self.srv.accept()
                b = socket.create_connection(("127.0.0.1", self.target))
            except OSError:
                return
            self.pairs.append((a, b))
            for x, y in ((a, b), (b, a)):
                threading.Thread(target=self._pump, args=(x, y), daemon=True).start()

    @staticmethod
    def _pump(x, y):
        try:
            while data := x.recv(65536):
                y.sendall(data)
        except OSError:
            pass
        for s in (x, y):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def cut(self):
        pairs, self.pairs = self.pairs, []
        for p in pairs:
            for s in p:
                try:
                    s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass


def test_audio_and_mic_come_back(make):  # noqa: F811
    node = shutil.which("node")
    if not node:
        pytest.skip("node unavailable")
    s = make()
    s.up()
    proxy = Proxy(s.port)
    env = dict(os.environ)
    env.setdefault("NODE_PATH", subprocess.run(["npm", "root", "-g"], capture_output=True, text=True).stdout.strip())
    p = subprocess.Popen([node, str(HERE / "ws_drop_page.cjs"), f"https://127.0.0.1:{proxy.port}/"],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    out = []
    timer = threading.Timer(90, p.kill)
    timer.start()
    try:
        for line in p.stdout:
            out.append(line)
            if line.startswith("DROP"):
                proxy.cut()
        rc = p.wait()
    finally:
        timer.cancel()
        proxy.srv.close()
    if rc == 3:
        pytest.skip(out[-1].strip())
    assert rc == 0, "".join(out)
    assert not s.radio.transmitting
