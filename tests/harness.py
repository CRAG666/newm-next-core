import csv
import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

HOST, CLIENT, CTL = sys.argv[1:4]
TIMEOUT = 10


class Test(unittest.TestCase):
    arguments: list[str] = []

    def setUp(self) -> None:
        self.runtime = tempfile.TemporaryDirectory()
        self.addCleanup(self.runtime.cleanup)
        self.env = {k: v for k, v in os.environ.items() if k not in ("WAYLAND_DISPLAY", "DISPLAY", "NEWMCTL_SOCKET", "DBUS_SESSION_BUS_ADDRESS")}
        self.env |= {"XDG_RUNTIME_DIR": self.runtime.name, "WLR_BACKENDS": "headless", "WLR_LIBINPUT_NO_DEVICES": "1"}
        self.log = open(os.path.join(self.runtime.name, "log"), "w+")
        self.addCleanup(self.log.close)
        self.children: list[subprocess.Popen[bytes]] = []
        self.start()

    def start(self, **env: str) -> None:
        self.env.pop("WAYLAND_DISPLAY", None)
        self.host = subprocess.Popen([HOST, *self.arguments], env=self.env | env, stderr=self.log)
        self.addCleanup(self.stop)
        self.wait_for(lambda: self.ctl("version", check=False).returncode == 0)
        self.env["WAYLAND_DISPLAY"] = self.query("version")["wayland_display"]

    def stop(self) -> None:
        self.ctl("terminate", check=False)
        try:
            status = self.host.wait(TIMEOUT)
        except subprocess.TimeoutExpired:
            self.host.kill()
            status = self.host.wait()
        for child in self.children:
            child.wait(TIMEOUT)
        self.log.seek(0)
        self.assertEqual(status, 0, self.log.read()[-6000:])

    def wait_for(self, condition) -> None:
        end = time.monotonic() + TIMEOUT
        while not condition():
            self.log.flush()
            self.assertIsNone(self.host.poll(), "newm is gone")
            self.assertLess(time.monotonic(), end, "timeout")
            time.sleep(.02)

    def ctl(self, *args: str, check: bool = True, stdin: str | None = None) -> subprocess.CompletedProcess[str]:
        res = subprocess.run([CTL, *args], env=self.env, input=stdin, capture_output=True, text=True, timeout=TIMEOUT, start_new_session=True) # Without a terminal to ask at
        if check:
            self.assertEqual(res.returncode, 0, res.stderr)
        return res

    def query(self, *args: str):
        return json.loads(self.ctl("-j", *args).stdout)

    def spawn(self, *args: str) -> subprocess.Popen[bytes]:
        child = subprocess.Popen([CLIENT, *args], env=self.env, stderr=self.log)
        self.children.append(child)
        return child

    def open_window(self, title: str, color: str) -> int:
        self.spawn("window", title, color)
        self.wait_for(lambda: any(w["title"] == title for w in self.query("windows")))
        return next(w["id"] for w in self.query("windows") if w["title"] == title)

    def sway_connect(self) -> socket.socket:
        sock = socket.socket(socket.AF_UNIX)
        sock.settimeout(TIMEOUT)
        sock.connect(os.path.join(self.runtime.name, f"newmctl-{self.host.pid}.sock"))
        self.addCleanup(sock.close)
        return sock

    def sway_receive(self, sock: socket.socket):
        header = sock.recv(14, socket.MSG_WAITALL)
        self.assertEqual(header[:6], b"i3-ipc")
        length, kind = struct.unpack("=II", header[6:])
        return kind, json.loads(sock.recv(length, socket.MSG_WAITALL))

    def sway(self, kind: int, payload: str = ""):
        with self.sway_connect() as sock:
            sock.sendall(b"i3-ipc" + struct.pack("=II", len(payload.encode()), kind) + payload.encode())
            reply, value = self.sway_receive(sock)
            self.assertEqual(reply, kind)
            return value

    def client(self, *args: str) -> str:
        res = subprocess.run([CLIENT, *args], env=self.env, capture_output=True, text=True, timeout=TIMEOUT)
        self.assertEqual(res.returncode, 0, res.stderr)
        return res.stdout.strip()

    def table(self, toon: str) -> list[dict[str, str]]:
        """The rows of a list, without what is within the values"""
        header, *rows = toon.splitlines()
        columns = re.sub(r"(\w+)\{([^{}]*)\}", lambda m: ",".join(f"{m[1]}.{key}" for key in m[2].split(",")), header[header.index("{") + 1:-2]).split(",")
        values = list(csv.reader((row.strip() for row in rows), escapechar="\\"))
        self.assertEqual({len(row) for row in values}, {len(columns)})
        return [dict(zip(columns, row)) for row in values]

    def mcp(self, *requests: tuple[str, dict]) -> list[dict]:
        lines = "".join(json.dumps({"jsonrpc": "2.0", "id": i, "method": m, "params": p}) + "\n" for i, (m, p) in enumerate(requests))
        res = subprocess.run([CTL, "mcp"], env=self.env, input=lines, capture_output=True, text=True, timeout=2 * TIMEOUT)
        self.assertEqual(res.returncode, 0, res.stderr)
        replies = [json.loads(line) for line in res.stdout.splitlines()]
        self.assertEqual([r["id"] for r in replies], list(range(len(requests))))
        return replies
