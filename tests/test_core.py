import itertools
import json
import os
import signal
import socket
import subprocess
import sys
import time
import unittest

from harness import CLIENT, CTL, TIMEOUT, Test


class CoreTest(Test):
    def test_outputs(self) -> None:
        output, = self.query("outputs")
        self.assertEqual((output["name"], output["active"], output["focused"], output["workspaces"]), ("HEADLESS-1", True, True, ["1"]))
        self.assertEqual(self.query("-t", "get_outputs"), [output])
        pretty = self.ctl("-p", "outputs").stdout
        self.assertIn("Output HEADLESS-1", pretty)
        self.assertIn("  Power: on", pretty)

    def test_output_settings(self) -> None:
        self.ctl("output", "HEADLESS-1", "mode", "800x600@50", "scale", "2", "transform", "90", "position", "-10", "5")
        output, = self.query("outputs")
        self.assertEqual(output["current_mode"], {"width": 800, "height": 600, "refresh": 50000})
        self.assertEqual(output["rect"], {"x": -10, "y": 5, "width": 300, "height": 400})
        self.assertEqual((output["scale"], output["transform"]), (2.0, "90"))

        self.ctl("output", "HEADLESS-1", "power", "off")
        self.assertFalse(self.query("outputs")[0]["power"])
        self.ctl("output", "HEADLESS-1", "power", "toggle")
        self.assertTrue(self.query("outputs")[0]["power"])

    def test_invalid_requests_change_nothing(self) -> None:
        before = self.query("outputs")
        for args in (("scale", "0"), ("scale", "nan"), ("mode", "800"), ("mode", "800x600@50x"), ("scale", "2", "transform", "45"),
                     ("position", "1"), ("power", "maybe"), ("disable",), ("nonsense",)):
            res = self.ctl("output", "HEADLESS-1", *args, check=False)
            self.assertEqual(res.returncode, 1, args)
            self.assertIn("newmctl: ", res.stderr)
        self.assertEqual(self.query("outputs"), before)
        self.assertEqual(self.ctl("output", "DP-7", "scale", "2", check=False).returncode, 1)
        self.assertEqual(self.ctl("get", "nonsense", check=False).returncode, 1)

    def test_windows(self) -> None:
        first = self.open_window("first", "ff0000")
        second = self.open_window("second", "00ff00")
        windows = self.query("windows")
        self.assertEqual([w["id"] for w in windows], [second, first])
        self.assertEqual((windows[0]["app_id"], windows[0]["type"], windows[0]["workspace"]), ("newm-test", "xdg", "1"))
        self.assertEqual(windows[0]["pid"], self.children[1].pid)

        self.ctl("window", str(first), "focus")
        self.assertEqual((self.query("active-window")["id"], self.query("active-window")["workspace"]), (first, "1"))
        self.ctl("window", "title:SECO", "focus")
        self.assertEqual(self.query("active-window")["id"], second)
        self.ctl("window", "active", "fullscreen", "on")
        self.assertTrue(self.query("active-window")["fullscreen"])

        self.ctl("window", str(first), "close")
        self.assertEqual(self.children[0].wait(TIMEOUT), 0)
        self.ctl("window", str(second), "kill")
        self.assertEqual(self.children[1].wait(TIMEOUT), -signal.SIGKILL)
        self.wait_for(lambda: self.query("windows") == [])

    def test_frontend(self) -> None:
        self.assertEqual(self.ctl("-p", "echo", "a \"b\"").stdout, "a \"b\"\n")
        self.assertEqual(self.ctl("nonsense", check=False).returncode, 1)
        self.assertEqual(self.query("workspaces")[0]["name"], "1")

    def test_batch(self) -> None:
        res = self.ctl("-r", "--batch", "cursor 20 30 ; cursor; echo hi")
        cursor, echo = map(json.loads, res.stdout.splitlines())
        self.assertEqual((cursor["x"], cursor["y"], echo), (20, 30, "hi"))

    def test_subscribe(self) -> None:
        monitor = subprocess.Popen([CTL, "-r", "-m", "subscribe", "window", "output", "shutdown"], env=self.env, stdout=subprocess.PIPE, text=True)
        self.addCleanup(monitor.stdout.close)
        self.children.append(monitor)
        time.sleep(.2)
        window = self.open_window("watched", "ff0000")
        self.ctl("window", str(window), "focus")
        self.ctl("output", "HEADLESS-1", "scale", "2")
        self.ctl("window", str(window), "close")
        self.wait_for(lambda: self.query("windows") == [])
        self.ctl("terminate")
        events = [json.loads(line) for line in monitor.stdout]
        self.assertEqual([(e["event"], e["change"]) for e in events],
                         [("window", "new"), ("window", "focus"), ("output", "change"), ("window", "close"), ("shutdown", "exit")])

    def test_garbage_does_not_break_the_socket(self) -> None:
        path = os.path.join(self.runtime.name, f"newmctl-{self.host.pid}.sock")
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        with socket.socket(socket.AF_UNIX) as sock:
            sock.connect(path)
            sock.sendall(b'garbage\n[]\n{"command": []}\n{"command": [1]}\n{"query": "ver')
            sock.sendall(b'sion"}\n')
            replies = [json.loads(line) for line in itertools.islice(sock.makefile(), 5)]
        self.assertEqual([r["success"] for r in replies], [False] * 4 + [True])
        with socket.socket(socket.AF_UNIX) as sock:
            sock.connect(path)
            try:
                sock.sendall(b"x" * 200000)
            except OSError:
                pass
        self.query("version")

    def test_capture(self) -> None:
        self.open_window("red", "ff0000")
        self.open_window("green", "00ff00")
        self.assertEqual(self.client("capture", "red"), "300x200 ff0000")
        self.assertEqual(self.client("capture", "green"), "300x200 00ff00")
        self.assertTrue(self.client("capture-output").endswith(" ff0000"))

    def test_session_lock(self) -> None:
        self.open_window("secret", "ff0000")
        lock = self.spawn("lock", "0000ff")
        self.wait_for(lambda: self.query("locked")["locked"])
        self.wait_for(lambda: self.client("capture-output").endswith(" 0000ff"))
        self.assertIsNone(self.query("active-window"))
        self.ctl("window", "title:secret", "focus")
        self.assertIsNone(self.query("active-window"))

        lock.send_signal(signal.SIGTERM)
        self.wait_for(lambda: not self.query("locked")["locked"])
        self.wait_for(lambda: self.client("capture-output").endswith(" ff0000"))

    def test_sway_ipc(self) -> None:
        a = self.open_window("a", "ff0000")
        b = self.open_window("b b", "00ff00")
        self.assertEqual([(w["name"], w["focused"], w["output"]) for w in self.sway(1)], [("1", True, "HEADLESS-1")])
        output = self.sway(3)[0]
        self.assertEqual((output["name"], output["current_workspace"], output["dpms"]), ("HEADLESS-1", "1", True))
        workspace = self.sway(4)["nodes"][0]["nodes"][0]
        self.assertEqual({(w["id"], w["name"]) for w in workspace["nodes"]}, {(a, "a"), (b, "b b")})
        self.assertEqual(self.sway(7)["variant"], "newm")
        self.assertFalse(self.sway(1000)["success"])

        focused = lambda: (self.query("active-window") or {}).get("title")
        self.assertEqual(self.sway(0, f"[con_id={a}] focus"), [{"success": True}])
        self.wait_for(lambda: focused() == "a")
        self.assertEqual(self.sway(0, 'nop; [title="^b b$"] focus')[1], {"success": True})
        self.wait_for(lambda: focused() == "b b")
        self.assertFalse(self.sway(0, "[title=nothing] focus")[0]["success"])
        self.assertEqual(self.sway(0, "output * dpms off, output * dpms on"), [{"success": True}] * 2)

        with self.sway_connect() as sock:
            request = b'["window", "mode"]'
            message = b"i3-ipc" + len(request).to_bytes(4, sys.byteorder) + (2).to_bytes(4, sys.byteorder) + request
            sock.sendall(message[:9])
            time.sleep(.05)
            sock.sendall(message[9:])
            self.assertEqual(self.sway_receive(sock), (2, {"success": True}))
            self.sway(0, f"[con_id={a}] kill")
            kind, event = self.sway_receive(sock)
            self.assertEqual((kind, event["change"], event["container"]["id"]), (0x80000003, "close", a))

    def test_stays_locked_if_the_client_dies(self) -> None:
        self.open_window("secret", "ff0000")
        lock = self.spawn("lock", "0000ff")
        self.wait_for(lambda: self.query("locked")["locked"])
        lock.kill()
        lock.wait(TIMEOUT)
        self.wait_for(lambda: self.client("capture-output").endswith(" 000000"))
        self.assertTrue(self.query("locked")["locked"])


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[4:]])
