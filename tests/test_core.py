import base64
import itertools
import json
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import time
import unittest
import zlib
from pathlib import Path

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

    def test_previous_socket(self) -> None:
        self.env["NEWMCTL_SOCKET"] = os.path.join(self.runtime.name, "newmctl-1.sock")
        self.ctl("version")
        self.assertNotEqual(self.ctl("-s", self.env["NEWMCTL_SOCKET"], "version", check=False).returncode, 0)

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

    def test_exact_place(self) -> None:
        self.open_window("red", "ff0000")
        raw = Path(self.runtime.name) / "raw"
        width = self.query("outputs")[0]["current_mode"]["width"]
        # The last step of an animation, just a rounding error, is one pixel further
        for x, first in (("99.4999998", 99), ("99.5", 100)):
            self.ctl("place", x)
            self.client("capture-output", str(raw))
            row = raw.read_bytes()[100 * width * 4:101 * width * 4]
            self.assertEqual(row.index(b"\x00\x00\xff\xff") // 4, first)

    def open_input(self) -> tuple[int, subprocess.Popen[str]]:
        child = subprocess.Popen([CLIENT, "input", "input"], env=self.env, stdout=subprocess.PIPE, text=True)
        self.addCleanup(child.stdout.close)
        self.children.append(child)
        self.wait_for(lambda: self.query("windows"))
        return self.query("windows")[0]["id"], child

    def test_remote_input(self) -> None:
        window, child = self.open_input()
        for args in (("click", "10", "20"), ("click", "30.5", "20", "right", "2"), ("scroll", "5", "5", "2", "-1"), ("drag", "10", "10", "400", "10"),
                     ("type", "aB\n\u00f1"), ("key", "ctrl+l", "shift+Tab", "ctrl++")):
            self.ctl("window", str(window), *args)
        self.ctl("window", str(window), "type", "-", stdin="-\u00e9")
        for stdin in ("", "a\0b"):
            self.assertEqual(self.ctl("window", str(window), "type", "-", check=False, stdin=stdin).returncode, 1)
        for args in (("click", "10"), ("click", "1", "1", "nose"), ("click", "1", "1", "left", "9"), ("click", "900", "1"), ("key", "nose"),
                     ("type", "\x07"), ("scroll", "1", "1")):
            self.assertEqual(self.ctl("window", str(window), *args, check=False).returncode, 1, args)
        self.ctl("window", str(window), "close")
        lines = child.stdout.read().splitlines()
        self.assertEqual(lines[:12], ["at 10 20", "button 110 1", "button 110 0", "at 30.5 20", *["button 111 1", "button 111 0"] * 2,
                                      "at 5 5", "axis 0 30", "axis 1 -15", "at 10 10"])
        self.assertEqual(lines[12], "button 110 1")
        self.assertIn("at 400 10", lines)
        released = lines.index("button 110 0", 12)
        self.assertEqual(lines[released + 1:], ["key " + key for key in ("a", "Shift_L", "B", "Return", "ntilde", "Control_L", "ctrl+l",
                                                "Shift_L", "ISO_Left_Tab", "Control_L", "ctrl+Shift_L", "ctrl+plus", "minus", "eacute")])

    def test_input_at_output(self) -> None:
        window, child = self.open_input()
        self.ctl("output", "HEADLESS-1", "scale", "2")
        self.wait_for(lambda: self.query("windows")[0]["rect"]["width"] == 300)
        rect = self.query("windows")[0]["rect"]
        at = lambda x, y: (str(2 * (rect["x"] + x)), str(2 * (rect["y"] + y)))
        output = ("output", "HEADLESS-1")
        self.assertEqual(json.loads(self.ctl("-j", *output, "click", *at(10, 20)).stdout), str(window))
        self.ctl(*output, "click", *at(10, 20), "right", "1", "ctrl+shift")
        self.ctl(*output, "scroll", *at(5, 5), "1")
        self.ctl(*output, "press", *at(5, 5))
        self.ctl(*output, "hover", *at(400, 5))
        self.ctl(*output, "release", *at(400, 5))
        for args in (("click", *at(400, 5)), ("click", "99999", "1"), ("click", "1")):
            self.assertEqual(self.ctl(*output, *args, check=False).returncode, 1, args)
        self.ctl("window", str(window), "close")
        press = lambda button: [f"button {button} 1", f"button {button} 0"]
        self.assertEqual(child.stdout.read().splitlines(), ["at 10 20", *press("110"), "key Control_L", "key ctrl+Shift_L", *press("111"), "at 5 5", "axis 0 15",
                                                            "button 110 1", "at 400 5", "button 110 0"])

    def test_screenshot(self) -> None:
        window = self.open_window("red", "ff0000")
        self.open_window("green", "00ff00")
        path = os.path.join(self.runtime.name, "shot.png")
        sizes = {}
        for target in ("title:red", "output:HEADLESS-1"):
            self.ctl("screenshot", path, target)
            with open(path, "rb") as file:
                header = file.read(24)
            self.assertEqual(header[:8], b"\x89PNG\r\n\x1a\n")
            sizes[target] = struct.unpack(">II", header[16:])
        mode = self.query("outputs")[0]["current_mode"]
        self.assertEqual(sizes, {"title:red": (300, 200), "output:HEADLESS-1": (mode["width"], mode["height"])})
        raw = os.path.join(self.runtime.name, "raw")
        self.ctl("window", str(window), "capture", raw, "30")
        with open(raw, "rb") as file:
            self.assertEqual(file.read(), b"\x00\x00\xff\xff" * 30 * 20)
        self.assertEqual(self.ctl("window", str(window), "size").stdout.strip(), '"300x200"')
        self.wait_for(lambda: float(json.loads(self.ctl("output", "active", "rest").stdout)) > 50)
        for args in (("1", "2"), ("-1",), ("0", "300", "0", "1", "1"), ("0", "0", "0", "0", "1")):
            self.assertEqual(self.ctl("window", str(window), "capture", raw, *args, check=False).returncode, 1, args)

    def test_part_of_a_screen(self) -> None:
        self.open_window("green", "00ff00")
        raw = os.path.join(self.runtime.name, "raw")
        for transform in ("normal", "90", "flipped-270"):
            with self.subTest(transform):
                self.ctl("output", "HEADLESS-1", "transform", transform)
                rect = self.query("windows")[0]["rect"]
                corner = [str(rect[key]) for key in ("x", "y")]
                for args, size in ((("0", *corner, "20", "10"), "20x10"), (("10", *corner, "20", "10"), "10x5")):
                    self.assertEqual(json.loads(self.ctl("-j", "output", "active", "capture", raw, *args).stdout), size)
                    with open(raw, "rb") as file:
                        self.assertEqual(set(struct.iter_unpack("4s", file.read())), {(b"\x00\xff\x00\xff",)})
                self.ctl("output", "active", "capture", raw, "0", str(rect["x"] + rect["width"] - 2), corner[1], "4", "1")
                with open(raw, "rb") as file:
                    self.assertEqual(file.read(8), b"\x00\xff\x00\xff" * 2)
                    self.assertNotIn(b"\x00\xff\x00\xff", file.read())

    def test_locked_windows_are_out_of_reach(self) -> None:
        window = self.open_window("red", "ff0000")
        raw = os.path.join(self.runtime.name, "raw")
        lock = self.spawn("lock", "0000ff")
        self.wait_for(lambda: self.query("locked")["locked"])
        for args in (("capture", raw), ("size",), ("rest",), ("click", "1", "1"), ("type", "a")):
            self.assertIn("locked", self.ctl("window", str(window), *args, check=False).stderr)
        for args in (("key", "a"), ("type", "a")):
            self.assertIn("locked", self.ctl("keyboard", *args, check=False).stderr)
        lock.send_signal(signal.SIGTERM)
        self.wait_for(lambda: not self.query("locked")["locked"])

    def test_refused_settings_are_forgotten(self) -> None:
        self.assertEqual(self.ctl("output", "HEADLESS-1", "disable", check=False).returncode, 1)
        self.ctl("output", "HEADLESS-1", "scale", "2")
        self.assertEqual([(o["active"], o["scale"]) for o in self.query("outputs")], [(True, 2)])

    def test_help(self) -> None:
        source = lambda path: (Path(__file__).parent.parent / "src" / path).read_text()
        tables = [source("newm/actions.c").split("} actions[] = {")[1], source("newm/helpers.c").split("} helpers[] = {")[1],
                  source("wm/wm_ipc.c").split("} commands[] = {")[1], source("wm/wm_ipc.c").split("} queries[] = {")[1]]
        names = {name for table in tables for name in re.findall(r'\{ "([a-z_-]+)"', table.split("};")[0])}
        names |= set(re.findall(r'strcmp\(command, "([a-z-]+)"\)', source("newm/layout.c")))
        events = set(re.findall(r'[A-Z]+, "([a-z]+)"\)', source("wm/wm_ipc.c").split("#define EVENTS(X)")[1].split("\n")[0]))
        names -= {"allow-agents", "refuse-agents"}  # newmctl mcp on, off
        self.assertGreater(len(names), 90)  # Else the source looks different
        told = set(re.findall(r"[\w-]+", self.ctl("--help").stdout))
        self.assertEqual((names | events) - told, set())
        for name in names:
            self.assertIn(name, self.ctl(name, "-h").stdout)
        self.assertIn("ctrl+shift", self.ctl("window", "--help").stdout)
        self.assertNotIn("window", self.ctl("clipboard", "-h").stdout)
        self.assertIn("no command nonsense", self.ctl("nonsense", "-h", check=False).stderr)

    def test_mcp_switch(self) -> None:
        status = lambda: self.ctl("mcp", "status").stdout.strip()
        modern = {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28"}}
        requests = (("initialize", {}), ("server/discover", modern), ("tools/list", {}), ("tools/call", {"name": "windows"}))
        self.assertEqual(status(), "off")
        *described, listed, called = [r["result"] for r in self.mcp(*requests)]
        self.assertEqual((listed["tools"], called["isError"]), ([], True))
        self.assertFalse([r for r in described if "instructions" in r])
        refused = self.ctl("mcp", "toggle", check=False, stdin="wrong\n")
        self.assertEqual((refused.returncode, status()), (1, "off"))
        self.assertEqual(self.ctl("mcp", "toggle", stdin="right\n").stdout.strip(), "on")
        *_, listed, called = [r["result"] for r in self.mcp(*requests)]
        self.assertEqual((listed["tools"][0]["name"], called["isError"]), ("windows", False))
        self.assertEqual(status(), "on")
        self.assertEqual(self.ctl("mcp", "toggle").stdout.strip(), "off")
        self.assertEqual(self.ctl("mcp", "nonsense", check=False).returncode, 1)

    def test_mcp_tells_about_switch(self) -> None:
        server = subprocess.Popen([CTL, "mcp"], env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.addCleanup(server.wait)
        self.addCleanup(server.stdout.close)
        self.addCleanup(server.stdin.close)
        send = lambda **message: server.stdin.write(json.dumps({"jsonrpc": "2.0"} | message) + "\n")
        receive = lambda: json.loads(server.stdout.readline())
        changed = {"jsonrpc": "2.0", "method": "notifications/tools/list_changed", "params": {}}
        subscribed = {"_meta": {"io.modelcontextprotocol/subscriptionId": "a"}}

        send(method="notifications/initialized")
        send(id=1, method="ping")
        self.assertEqual(receive()["id"], 1)
        self.ctl("mcp", "on", stdin="right\n")
        self.assertEqual(receive(), changed)
        send(id="a", method="subscriptions/listen", params={"notifications": {"toolsListChanged": True, "promptsListChanged": True}})
        self.assertEqual(receive(), {"jsonrpc": "2.0", "method": "notifications/subscriptions/acknowledged",
                                     "params": subscribed | {"notifications": {"toolsListChanged": True}}})
        self.ctl("mcp", "off")
        self.assertEqual([receive(), receive()], [changed, changed | {"params": subscribed}])
        send(method="notifications/cancelled", params={"requestId": "a"})
        send(id=2, method="ping")
        self.assertEqual(receive()["id"], 2)
        self.ctl("mcp", "on", stdin="right\n")
        self.assertEqual(receive(), changed)
        send(id=3, method="ping")
        self.assertEqual(receive()["id"], 3)

    def decode_png(self, png: bytes) -> tuple[int, int, set[bytes]]:
        """Size and colors of an RGB one, with the filter newmctl uses"""
        chunks, at = {}, 8
        while at < len(png):
            size, kind = struct.unpack_from(">I4s", png, at)
            data = png[at + 8:at + 8 + size]
            self.assertEqual(struct.unpack_from(">I", png, at + 8 + size)[0], zlib.crc32(kind + data))
            chunks[kind] = chunks.get(kind, b"") + data
            at += size + 12
        width, height = struct.unpack_from(">II", chunks[b"IHDR"])
        rows, previous, colors = zlib.decompress(chunks[b"IDAT"]), bytes(3 * width), set()
        for start in range(0, len(rows), 3 * width + 1):
            row = rows[start + 1:start + 1 + 3 * width]
            if rows[start]:
                row = bytes((a + b) & 255 for a, b in zip(row, previous))
            previous = row
            colors |= {row[i:i + 3] for i in range(0, len(row), 3)}
        return width, height, colors

    def test_mcp(self) -> None:
        self.ctl("mcp", "on", stdin="right\n")
        orange = self.open_window("orange", "ff8000")
        window, child = self.open_input()
        modern = {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28"}}
        call = lambda name, **arguments: ("tools/call", {"name": name, "arguments": arguments})
        replies = self.mcp(("initialize", {"protocolVersion": "2025-06-18"}), ("server/discover", modern),
                           ("tools/list", {"_meta": {"io.modelcontextprotocol/protocolVersion": "1900-01-01"}}), ("tools/list", modern),
                           ("nonsense", {}), call("nonsense"), call("windows"), call("click", window=window, x=7, y=8, screenshot=True),
                           call("click", window=window, x="7", y=8), call("click", window=99, x=7, y=8), call("wait", text="INP"), call("screenshot", window=orange),
                           call("screenshot", window=orange, region=[290, 0, 20, 5]))
        self.assertEqual(replies[0]["result"]["protocolVersion"], "2025-06-18")
        self.assertIn("2026-07-28", replies[1]["result"]["supportedVersions"])
        self.assertEqual([replies[i]["error"]["code"] for i in (2, 4, 5)], [-32022, -32601, -32602])
        self.assertIn("click", [tool["name"] for tool in replies[3]["result"]["tools"]])
        results = [r["result"] for r in replies[6:]]
        self.assertEqual([r["isError"] for r in results], [False, False, True, True, False, False, False])
        self.assertEqual(self.table(results[0]["content"][0]["text"])[0]["id"], str(window))
        pictures = [self.decode_png(base64.b64decode(results[i]["content"][-1]["data"], validate=True)) for i in (1, 5, 6)]
        self.assertEqual(pictures, [(300, 200, {bytes(3)}), (300, 200, {b"\xff\x80\x00"}), (40, 20, {b"\xff\x80\x00"})])
        self.ctl("window", str(window), "close")
        self.assertEqual(child.stdout.read().splitlines(), ["at 7 8", "button 110 1", "button 110 0"])

    def test_mcp_region(self) -> None:
        """Its pixels are those of the window, however large it is shown"""
        self.ctl("mcp", "on", stdin="right\n")
        window, child = self.open_input()
        call = lambda name, **arguments: ("tools/call", {"name": name, "arguments": arguments | {"window": window}})
        region = [100, 50, 40, 20]
        shown, *used, wrong, both = [r["result"] for r in self.mcp(
            call("screenshot", region=region), call("click", region=region, x=80, y=40), call("drag", region=region, x=0, y=0, to_x=4, to_y=8),
            call("click", region=[1, 2, 3], x=0, y=0), call("screenshot", region=region, changes=True))]
        self.assertFalse(self.mcp(("tools/call", {"name": "click", "arguments": {"x": 203, "y": 133}}))[0]["result"]["isError"])  # Of the screen, 0.7 as large
        self.assertEqual(self.decode_png(base64.b64decode(shown["content"][1]["data"]))[:2], (160, 80))
        self.assertEqual([r["isError"] for r in (*used, wrong, both)], [False, False, True, True])
        self.ctl("window", str(window), "close")
        lines = child.stdout.read().splitlines()
        self.assertEqual([lines[0], next(line for line in lines[3:] if line.startswith("at"))], ["at 120 60", "at 100 50"])
        self.assertEqual([line for line in lines if line.startswith("at")][-2:], ["at 101 52", "at 290 190"])

    def serve_mcp(self):
        """What it returns calls a tool, for its texts and pictures. It is always the same server, which knows the last ones"""
        server = subprocess.Popen([CTL, "mcp"], env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.addCleanup(server.wait)
        self.addCleanup(server.stdout.close)
        self.addCleanup(server.stdin.close)

        def call(name: str, **arguments) -> tuple[str, list[tuple[int, int, set[bytes]]]]:
            server.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": name, "arguments": arguments}}) + "\n")
            content = json.loads(server.stdout.readline())["result"]["content"]
            pictures = [self.decode_png(base64.b64decode(item["data"])) for item in content if item["type"] == "image"]
            return "\n".join(item.get("text", "") for item in content), pictures

        return call

    def test_mcp_changes(self) -> None:
        self.ctl("mcp", "on", stdin="right\n")
        red = self.open_window("red", "ff0000")
        call = self.serve_mcp()
        self.assertEqual(call("screenshot", changes=True)[1][0][:2], (1344, 896))
        told, pictures = call("screenshot", changes=True)
        self.assertEqual(pictures, [])
        self.assertIn("Nothing has changed", told)
        # A picture which has not been returned does not count
        steps = [{"tool": "screenshot", "window": red}, {"tool": "screenshot", "changes": True}]
        for x, color, act in ((300, "00ff00", lambda: call("screenshot", changes=True)), (600, "0000ff", lambda: call("steps", steps=steps))):
            self.open_window(color, color)
            told, ((columns, rows, colors),) = act()
            left, top, width, height, _ = json.loads(re.search(r"region (\[.*\])", told)[1])
            self.assertTrue(x * .7 - 84 < left <= x * .7 and (x + 300) * .7 <= left + width < (x + 300) * .7 + 84, told)
            self.assertTrue(top == 0 and 140 <= height < 224, told)
            self.assertLessEqual(-(-columns // 28) * -(-rows // 28), 256)
            self.assertIn(bytes.fromhex(color), colors)
        self.assertEqual(call("screenshot", window=red, changes=True)[1], [(300, 200, {b"\xff\x00\x00"})])

    def test_mcp_changes_far_apart(self) -> None:
        """Each of them is a picture, not all there is in between"""
        self.ctl("mcp", "on", stdin="right\n")
        window, child = self.open_input()
        others = [self.open_window(color, color) for color in ("00ff00", "0000ff", "ffff00", "00ffff")]
        call = self.serve_mcp()
        call("screenshot")
        for other in others[1::2]:
            self.ctl("window", str(other), "close")
        self.wait_for(lambda: len(self.query("windows")) == 3)
        told, pictures = call("screenshot", changes=True)
        regions = [json.loads(region) for region in re.findall(r"region (\[.*\])", told)]
        self.assertEqual([region[:2] for region in regions], [[364, 0], [784, 0]])
        self.assertEqual(len(regions), len(pictures))
        self.assertLessEqual(sum(-(-width // 28) * -(-height // 28) for width, height, _ in pictures), 256)
        region = [0, 0, 280, 140, 1]
        self.assertEqual(call("screenshot", region=region)[1][0][:2], (280, 140))
        call("click", region=region, x=70, y=35)
        self.ctl("window", str(window), "close")
        self.assertEqual(child.stdout.read().splitlines()[0], "at 100 50")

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
