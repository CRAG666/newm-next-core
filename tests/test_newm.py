import ctypes
import json
import os
import pty
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import zlib
from pathlib import Path

from harness import CLIENT, TIMEOUT, Test

PANEL = sys.argv[4]
CONFIG = {
    "anim_time": .1,
    "panels": {"lock": {"cmd": "true"}, "launcher": {"cmd": "true"}},
    "launcher": {"entries": {"Text editor": "editor", "Terminal": "terminal"}, "shortcuts": {"1": ["Files", "files"]}},
}


class NewmTest(Test):
    def setUp(self) -> None:
        self.config = tempfile.NamedTemporaryFile("w+", suffix=".json")
        self.addCleanup(self.config.close)
        self.configure(CONFIG)
        self.arguments = ["-c", self.config.name]
        super().setUp()

    def configure(self, config) -> None:
        self.config.seek(0)
        self.config.truncate()
        json.dump(config, self.config)
        self.config.flush()

    def rects(self) -> dict[str, tuple[int, ...]]:
        return {w["title"]: tuple(w["rect"].values()) for w in self.query("windows")}

    def expect(self, **rects: tuple[int, ...]) -> None:
        try:
            self.wait_for(lambda: self.rects() == rects)
        except AssertionError:
            self.assertEqual(self.rects(), rects)

    def open_two(self) -> None:
        self.open_window("a", "ff0000")
        self.expect(a=(486, 326, 948, 628))
        self.open_window("b", "00ff00")
        self.expect(a=(6, 326, 948, 628), b=(966, 326, 948, 628))

    def connect(self) -> socket.socket:
        sock = socket.socket(socket.AF_UNIX)
        sock.settimeout(TIMEOUT)
        sock.connect(os.path.join(self.runtime.name, f"newm-{self.host.pid}.sock"))
        self.addCleanup(sock.close)
        return sock

    def receive(self, lines, kind: str):
        return next(m for m in map(json.loads, lines) if m["type"] == kind)

    def focused(self) -> str:
        window = self.query("active-window")
        return window["title"] if window else ""

    def test_tiling(self) -> None:
        self.open_two()
        self.assertEqual(self.focused(), "b")
        self.ctl("move", "-1", "0")
        self.wait_for(lambda: self.focused() == "a")
        self.ctl("resize_focused_view", "0", "1")
        self.expect(a=(6, 6, 948, 1268), b=(966, 6, 948, 628))
        self.ctl("toggle_fullscreen")
        self.wait_for(lambda: self.query("active-window")["fullscreen"])
        self.wait_for(lambda: self.rects()["a"][2:] == (1920, 1280) or self.rects()["a"][3] == 1280)
        self.ctl("toggle_fullscreen")
        self.expect(a=(6, 6, 948, 1268), b=(966, 6, 948, 628))
        self.ctl("window", "title:b", "close")
        self.wait_for(lambda: list(self.rects()) == ["a"])

    def test_zoom_in_ends_at_the_focus(self) -> None:
        self.open_two()
        for title in ("b", "a"):
            self.ctl("window", f"title:{title}", "focus")
            self.wait_for(lambda: self.focused() == title)
            self.ctl("basic_scale", "-1")
            self.wait_for(lambda: self.rects()[title] == (6, 6, 1908, 1268))
            self.ctl("basic_scale", "1")
            self.expect(a=(6, 326, 948, 628), b=(966, 326, 948, 628))

    def view_at(self) -> tuple[float, ...]:
        return tuple(self.query("workspaces")[0][key] for key in ("i", "j", "size"))

    def swipe(self, dx: float, dy: float) -> None:
        """Three fingers, to the next window"""
        i, j, _ = self.view_at()
        for _ in range(8):
            self.eval("swipe", dx * 35, dy * 35)
            time.sleep(.02)
        self.wait_for(lambda: abs(self.view_at()[0] - i) + abs(self.view_at()[1] - j) > .7)
        self.eval("swipe")

    def open_tall(self) -> None:
        """a above b, to the right of them c, which is as high as both"""
        a, b, c = (self.open_window(title, "0000ff") for title in "abc")
        self.ctl("arrange", json.dumps([{"id": a, "i": 0, "j": 0}, {"id": b, "i": 0, "j": 1}, {"id": c, "i": 1, "j": 0, "h": 2}]))
        self.ctl("window", "title:a", "focus")
        self.wait_for(lambda: self.places() == {"a": (0, 0, 1, 1), "b": (0, 1, 1, 1), "c": (1, 0, 1, 2)})
        while self.view_at()[2] > 1:
            self.ctl("basic_scale", "-1")
            time.sleep(.2)
        self.wait_for(lambda: self.view_at() == (0, 0, 1))

    def test_move_keeps_the_zoom(self) -> None:
        self.open_tall()
        for direction, at, title in (
            ((1, 0), (1, 0, 1), "c"), ((0, 1), (1, 1, 1), "c"), ((-1, 0), (0, 1, 1), "b"), ((1, 0), (1, 1, 1), "c"),
            ((0, -1), (1, 0, 1), "c"), ((-1, 0), (0, 0, 1), "a"), ((0, 1), (0, 1, 1), "b"),
        ):
            with self.subTest(direction=direction, title=title):
                self.ctl("move", *map(str, direction))
                self.wait_for(lambda: (self.view_at(), self.focused()) == (at, title))

    def test_moves_at_once(self) -> None:
        """The second one starts from where the first one goes"""
        self.open_tall()
        sock = self.connect()
        command = json.dumps({"cmd": "move", "arg": "1 0"}), json.dumps({"cmd": "move", "arg": "0 1"})
        sock.sendall("".join(line + "\n" for line in command).encode())
        self.wait_for(lambda: (self.view_at(), self.focused()) == ((1, 1, 1), "c"))

    def overview(self, shown: bool) -> None:
        self.ctl("toggle_overview")
        self.wait_for(lambda: self.query("workspaces")[0]["overview"] == shown)

    def test_overview_keeps_the_zoom(self) -> None:
        self.open_tall()
        for direction, at in (((1, 0), (1, 0, 1)), ((0, 1), (1, 1, 1))):
            with self.subTest(at=at):
                self.ctl("move", *map(str, direction))
                self.wait_for(lambda: self.view_at() == at)
                self.overview(True)
                self.overview(False)
                self.wait_for(lambda: self.view_at() == at)
                time.sleep(.3)
                self.assertEqual(self.view_at(), at)
        self.overview(True)
        self.ctl("window", "title:a", "focus")
        self.wait_for(lambda: self.focused() == "a")
        self.overview(False)
        self.wait_for(lambda: self.view_at() == (0, 0, 1))

    def at_rest(self) -> dict:
        """Everything about windows and workspaces, once nothing moves any more"""
        last = None
        while (now := (self.query("windows"), self.query("workspaces"))) != last:
            last = now
            time.sleep(.15)
        windows, workspaces = last
        kept = "i", "j", "w", "h", "rect", "focused", "fullscreen", "floating", "pinned", "block", "workspace"
        return {w["title"]: {key: w[key] for key in kept} for w in windows} | {"workspaces": workspaces}

    def run_steps(self, *steps: str) -> dict:
        for step in steps:
            self.ctl(*step.split())
            self.at_rest()
        return self.at_rest()

    def test_round_trips(self) -> None:
        """What is undone ends up where it has been"""
        self.open_tall()
        overview, fullscreen, floating = ("toggle_overview",) * 2, ("toggle_fullscreen",) * 2, ("toggle_focused_view_floating",) * 2
        pin = ("pin_focused_view left",) * 2
        lower_half = ("move 1 0", "move 0 1")
        for start, there_and_back, end in (
            ((), overview, ()), ((), fullscreen, ()), ((), pin, ()), ((), ("move_next_view 1", "move_next_view -1"), ()),
            ((), ("lock", "unlock"), ()),
            (("toggle_fullscreen",), overview, ("toggle_fullscreen",)),
            (("toggle_overview",), floating, ("toggle_overview",)),
            (("toggle_focused_view_floating",), pin, ("toggle_focused_view_floating",)),
            (("group_focused_view",), pin, ("dissolve_focused_block",)),
            (("pin_focused_view left",), fullscreen, ("pin_focused_view left",)),
            (("toggle_focused_view_floating", "pin_focused_view left"), fullscreen, ("pin_focused_view left", "toggle_focused_view_floating")),
            (lower_half, ("move_focused_view -1 0", "move_focused_view 1 0"), ("move 0 -1", "move -1 0")),
            (lower_half, ("group_focused_view", "dissolve_focused_block"), ("move 0 -1", "move -1 0")),
        ):
            with self.subTest(start=start, there_and_back=there_and_back):
                self.ctl("window", "title:a", "focus")
                before = self.run_steps(*start)
                self.assertEqual(self.run_steps(*there_and_back), before)
                self.run_steps(*end)

    def test_clients_know_about_fullscreen(self) -> None:
        self.open_two()
        for steps, fullscreen in ((("toggle_fullscreen",), True), (("toggle_overview",), True), (("toggle_overview",), True), (("basic_scale", "1"), False)):
            with self.subTest(steps=steps):
                self.ctl(*steps)
                self.at_rest()
                self.assertEqual(self.windows("fullscreen"), {"a": fullscreen, "b": fullscreen})

    def test_overview_leads_back_to_fullscreen(self) -> None:
        """Whatever has been done there apart from going to another window"""
        self.open_two()
        self.open_window("c", "0000ff")
        self.run_steps("move_to_scratchpad", "toggle_scratchpad", "window title:b focus", "toggle_fullscreen")
        fullscreen = self.at_rest()
        self.run_steps("toggle_overview", "window title:c focus", "move_to_scratchpad")
        self.assertEqual(self.focused(), "b")
        self.ctl("jump", json.dumps(list(self.windows("id").values())))
        self.wait_for(lambda: not self.windows("hidden")["c"])
        self.at_rest()
        self.assertTrue(self.windows("fullscreen")["b"])
        self.client("press", "Escape")
        self.wait_for(lambda: self.windows("hidden")["c"])
        self.run_steps("toggle_overview")
        after = self.at_rest()
        self.assertEqual((after["b"], after["workspaces"]), (fullscreen["b"], fullscreen["workspaces"]))

    def test_fullscreen_ends_in_the_overview(self) -> None:
        self.open_two()
        before = self.at_rest()
        self.run_steps("toggle_fullscreen", "toggle_overview", "toggle_fullscreen false")
        self.assertTrue(self.query("workspaces")[0]["overview"])
        self.assertEqual(self.windows("fullscreen"), {"a": False, "b": False})
        self.assertEqual(self.run_steps("toggle_overview"), before)

    def test_fullscreen_of_the_focused_window(self) -> None:
        self.open_two()
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("workspaces")) == 2)
        self.run_steps("window title:b focus", "toggle_overview")
        there = next(output["rect"] for output in self.query("outputs") if output["name"] == "virt-1")
        self.eval("pointer", there["x"] + 100 - self.query("cursor")["x"], there["y"] + 100 - self.query("cursor")["y"])
        self.wait_for(lambda: [w["id"] for w in self.query("workspaces") if w["active"]] == [1])
        self.assertEqual(self.focused(), "b")
        self.run_steps("toggle_fullscreen")
        self.assertEqual({w["id"]: (w["overview"], w["fullscreen"]) for w in self.query("workspaces")}, {0: (False, True), 1: (True, False)})

    def test_opens_fullscreen(self) -> None:
        """If it asks for it, and what has been there before is not left like that"""
        self.open_two()
        for steps in ((), ("basic_scale -1",), ("toggle_fullscreen",)):
            with self.subTest(steps=steps):
                self.run_steps(*steps)
                before = self.at_rest()
                self.spawn("fullscreen", "video")
                self.wait_for(lambda: self.focused() == "video")
                self.at_rest()
                self.assertEqual((self.rects()["video"], self.windows("fullscreen")["video"]), ((0, 0, 1920, 1280), True))
                self.run_steps("window title:video close")
                self.wait_for(lambda: "video" not in self.rects())
                self.assertEqual(self.at_rest(), before)
        self.run_steps("toggle_fullscreen", "window title:a close", "window title:b close")
        self.spawn("fullscreen", "video")
        self.wait_for(lambda: self.focused() == "video")
        self.run_steps("window title:video close")
        self.wait_for(lambda: not self.rects())
        self.open_window("c", "00ff00")
        self.at_rest()
        self.assertFalse(self.windows("fullscreen")["c"])

    def test_focus_after_unlocking(self) -> None:
        self.open_tall()
        self.run_steps("basic_scale 1", "cursor 1500 640")  # Over c
        self.ctl("window", "title:a", "focus")
        self.wait_for(lambda: self.focused() == "a")
        for acts in ((), ("group_focused_view",), ("dissolve_focused_block",)):  # While it still fades out
            with self.subTest(acts=acts):
                self.ctl("lock")
                self.wait_for(self.locked)
                self.ctl("unlock")
                for act in acts:
                    self.ctl(act)
                self.at_rest()
                self.assertEqual(self.focused(), "a")

        client = self.spawn("lock", "000000")
        self.wait_for(self.locked)
        client.terminate()
        self.wait_for(lambda: not self.locked())
        self.at_rest()
        self.assertEqual(self.focused(), "a")

        self.ctl("lock")
        self.wait_for(self.locked)
        self.ctl("unlock")
        self.open_window("d", "00ff00")
        self.wait_for(lambda: self.focused() == "d")

    def test_hidden_window_stays_without_focus(self) -> None:
        self.open_window("a", "0000ff")
        self.wait_for(lambda: self.focused() == "a")
        self.run_steps("move_to_scratchpad", "lock", "unlock")
        self.assertEqual(self.focused(), "")

    def test_close_returns_to_the_opener(self) -> None:
        self.open_tall()
        for direction in (("1", "0"), ("0", "1")):
            self.ctl("move", *direction)
        self.wait_for(lambda: self.view_at() == (1, 1, 1))
        child = self.open_window("d", "00ff00")
        self.wait_for(lambda: self.focused() == "d")
        self.at_rest()
        self.ctl("window", str(child), "close")
        self.wait_for(lambda: (self.focused(), self.view_at()) == ("c", (1, 1, 1)))

    def test_close_returns_to_an_opener_which_has_moved(self) -> None:
        a, b, wide = (self.open_window(title, "0000ff") for title in ("a", "b", "wide"))
        self.ctl("arrange", json.dumps([{"id": a, "i": 0, "j": 0}, {"id": b, "i": 1, "j": 0}, {"id": wide, "i": 2, "j": 0, "w": 2}]))
        self.wait_for(lambda: self.places()["wide"] == (2, 0, 2, 1))
        while self.view_at()[2] > 1:
            self.run_steps("basic_scale -1")
        self.run_steps("window title:b focus", "move 1 0")
        self.assertEqual(self.view_at(), (2, 0, 1))
        child = self.open_window("d", "00ff00")
        self.at_rest()
        self.run_steps(f"window {b} close", f"window {child} close")
        self.assertEqual((self.focused(), self.places()["wide"], self.view_at()), ("wide", (1, 0, 2, 1), (1, 0, 1)))

    def test_open_next_to_pinned(self) -> None:
        self.open_tall()
        self.run_steps("basic_scale 1", "window title:c focus", "pin_focused_view right")
        self.open_window("d", "00ff00")
        self.at_rest()
        self.assertEqual(self.rects()["d"], (6, 6, 948, 628))

    def test_open_from_fullscreen_next_to_pinned(self) -> None:
        self.open_two()
        self.run_steps("pin_focused_view left", "window title:a focus", "resize_focused_view 0 1", "toggle_fullscreen")
        self.open_window("c", "00ff00")
        self.at_rest()
        self.assertEqual((self.focused(), self.rects()["b"][:2], self.rects()["c"][0]), ("c", (6, 6), 966))

    def test_unpinned_is_visible(self) -> None:
        for title in "abc":
            self.open_window(title, "0000ff")
        self.ctl("arrange", json.dumps([{"id": id, "i": i, "j": 0, "w": 1, "h": 1} for i, (_, id) in enumerate(sorted(self.windows("id").items()))]))
        self.run_steps("window title:a focus", "pin_focused_view right", "move -1 0", "move 1 0", "move 1 0", "move 1 0")
        self.assertEqual(self.focused(), "a")
        self.run_steps("toggle_focused_view_floating")
        x, _, width, _ = self.rects()["a"]
        self.assertTrue(0 <= x and x + width <= 1920, self.rects())

    def test_move_to_output(self) -> None:
        """Together with its size, and an overview goes on"""
        self.open_tall()
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("workspaces")) == 2)
        self.run_steps("window title:c focus", "toggle_overview True", "change_focused_view_workspace 1")
        self.assertEqual((self.places()["c"][2:], self.windows("workspace")["c"]), ((1, 2), "1"))
        self.assertEqual([w["overview"] for w in self.query("workspaces")], [True, True])
        self.run_steps("toggle_overview True")

        # Without that output it is next to the others
        self.run_steps("window title:a focus", "toggle_fullscreen", "window title:c focus")
        self.ctl("close-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("workspaces")) == 1)
        state = self.at_rest()
        self.assertEqual(self.focused(), "c")
        self.assertEqual({w["workspace"] for title, w in state.items() if title != "workspaces"}, {"0"})
        self.assertEqual(self.windows("fullscreen"), dict.fromkeys("abc", state["workspaces"][0]["fullscreen"]))
        rect = state["c"]["rect"]
        self.assertTrue(0 <= rect["x"] < 1920 and rect["y"] < 1280, rect)
        self.assertEqual(len({place[:2] for place in self.places().values()}), 3)

    def test_opens_where_the_focused_window_went(self) -> None:
        self.open_two()
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("workspaces")) == 2)
        self.run_steps("change_focused_view_workspace 1")
        self.assertEqual([w["id"] for w in self.query("workspaces") if w["active"]], [1])
        self.open_window("c", "0000ff")
        self.at_rest()
        self.assertEqual(self.windows("workspace"), {"a": "0", "b": "1", "c": "1"})

        # There it is the one used last
        self.run_steps("change_focused_view_workspace 1", "window title:b focus", "move_workspace 1")
        self.assertEqual(self.focused(), "c")
        self.run_steps("window title:a focus", "window title:b focus", "change_focused_view_workspace 1", "move_workspace 1", "move_workspace 1")
        self.assertEqual(self.focused(), "b")

    def test_scratchpad_from_pinned_fullscreen(self) -> None:
        self.open_two()
        self.run_steps("pin_focused_view left", "toggle_fullscreen", "move_to_scratchpad")
        self.assertEqual((self.windows("floating")["b"], self.windows("hidden")["b"]), (True, True))
        self.run_steps("toggle_scratchpad")
        self.assertEqual(self.rects()["b"][2:], (1152, 896))

    def test_panel_is_started_once(self) -> None:
        started, program = Path(self.runtime.name, "started"), Path(self.runtime.name, "panel")
        program.write_text(f"#!/bin/sh\necho $$ >> {started}\n[ $(wc -l < {started}) -gt 1 ] && exec sleep 60\n")
        program.chmod(0o755)
        self.with_panels(lock={"cmd": False}, launcher={"cmd": str(program)})
        self.wait_for(lambda: started.exists())
        time.sleep(.5)
        self.ctl("update-config")
        self.wait_for(lambda: len(started.read_text().splitlines()) == 2)
        time.sleep(26)  # It would have been tried again after 25
        self.assertEqual(len(started.read_text().splitlines()), 2)

    def test_resized_in_the_overview(self) -> None:
        self.open_tall()
        self.overview(True)
        self.ctl("resize_focused_view", "0", "1")
        self.wait_for(lambda: self.places()["a"] == (0, 0, 1, 2))
        self.overview(False)
        self.wait_for(lambda: self.view_at() == (0, 0, 2))

    def test_swipe_moves_the_focus(self) -> None:
        self.configure(CONFIG | {"blend_time": .1})  # Gestures wait for the end of fading in
        self.ctl("update_config")
        self.open_tall()
        self.ctl("cursor", "2", "640")  # Between the windows
        for direction, at, title in (
            ((-1, 0), (1, 0, 1), "c"), ((0, -1), (1, 1, 1), "c"), ((1, 0), (0, 1, 1), "b"), ((0, 1), (0, 0, 1), "a"),
        ):
            with self.subTest(direction=direction, title=title):
                self.swipe(*direction)
                self.wait_for(lambda: (self.view_at(), self.focused()) == (at, title))
                time.sleep(.3)  # It still settles, which another one does not interrupt

    @unittest.skipIf(os.environ.get("WLR_RENDERER") == "pixman", "needs shaders")
    def test_gradient_pauses_while_there_is_nothing_to_see(self) -> None:
        gradient = {"primary": "#ff0000", "secondary": "#0000ff", "loop": True, "loop_time": 1}
        self.configure(CONFIG | {"focus": {"gradient": gradient}})
        self.ctl("update_config")
        self.open_window("a", "00ff00")
        self.expect(a=(486, 326, 948, 628))
        time.sleep(.5)
        output = self.query("outputs")[0]["name"]

        def is_turning() -> bool:
            pictures = set()
            for _ in range(3):
                self.ctl("screenshot", path := os.path.join(self.runtime.name, "border.png"))
                with open(path, "rb") as picture:
                    pictures.add(picture.read())
                time.sleep(.13)
            return len(pictures) > 1

        def switches() -> int:
            with open(f"/proc/{self.host.pid}/status") as status:
                return next(int(line.split()[1]) for line in status if line.startswith("voluntary_ctxt_switches"))

        self.assertTrue(is_turning())
        self.ctl("output", output, "power", "off")
        time.sleep(.3)
        before = switches()
        time.sleep(1)
        self.assertLess(switches() - before, 10)
        self.ctl("output", output, "power", "on")
        time.sleep(.3)
        self.assertTrue(is_turning())

    @unittest.skipIf(os.environ.get("WLR_RENDERER") == "pixman", "needs shaders")
    def test_turning_border_is_no_change(self) -> None:
        """And a picture is not taken while it still moves to another window"""
        self.configure(CONFIG | {"focus": {"anim_time": .6, "animate_on_change": True, "gradient": {"primary": "#ff0000", "secondary": "#0000ff", "loop": True, "loop_time": 1}}})
        self.ctl("update_config")
        self.open_two()
        self.wait_for(lambda: int(self.ctl("output", "HEADLESS-1", "rest").stdout.strip().strip('"')) > 300)
        self.ctl("mcp", "on", stdin="right\n")
        for name, arguments in (("wait", {"seconds": 0}), ("window", {"window": self.windows("id")["a"], "action": "focus"})):
            with self.subTest(name=name):
                steps = [{"tool": name} | arguments, {"tool": "screenshot"}]
                replies = self.mcp(*(("tools/call", {"name": name, "arguments": arguments}) for name, arguments in (
                    ("steps", {"steps": steps}), ("wait", {"seconds": .7, "changes": True}))))
                self.assertIn("Nothing has changed", replies[1]["result"]["content"][-1].get("text", "A picture"))

    def test_slow_window(self) -> None:
        self.open_window("a", "ff0000")
        self.expect(a=(486, 326, 948, 628))
        time.sleep(1.5)  # Until nothing else keeps newm busy
        self.spawn("slow", "b")
        self.expect(a=(6, 326, 948, 628), b=(966, 326, 948, 628))

    def test_resize_moves_others(self) -> None:
        self.open_two()
        self.ctl("window", "title:a", "focus")
        self.ctl("resize_focused_view", "1", "0")
        self.wait_for(lambda: self.rects()["a"][2] == 1908)
        self.ctl("window", "title:b", "focus")
        self.wait_for(lambda: self.rects()["b"][0] - self.rects()["a"][0] == 1920)
        self.ctl("window", "title:a", "focus")
        self.ctl("resize_focused_view", "-1", "0")
        self.expect(a=(6, 326, 948, 628), b=(966, 326, 948, 628))

    def tool(self, name: str, /, **arguments) -> tuple[bool, str]:
        self.ctl("mcp", "on", stdin="right\n")
        result = self.mcp(("tools/call", {"name": name, "arguments": arguments}))[0]["result"]
        self.assertEqual([item["type"] for item in result["content"][1:]], ["image"] if arguments.get("screenshot") or name == "screenshot" and not result["isError"] else [])
        return not result["isError"], result["content"][0]["text"]

    def test_mcp_windows(self) -> None:
        self.open_two()
        ids = {w["title"]: w["id"] for w in self.query("windows")}
        success, windows = self.tool("arrange", windows=[{"id": ids["a"], "i": 0, "j": 1, "w": 2}, {"id": ids["b"], "i": 0, "j": 0}])
        self.assertTrue(success, windows)
        self.assertEqual({w["title"]: [float(w[key]) for key in "ijwh"] for w in self.table(windows)}, {"a": [0, 1, 2, 1], "b": [0, 0, 1, 1]})
        self.assertNotIn("marks", windows)
        self.ctl("mark", "x")
        self.ctl("mark", "y")
        self.assertEqual(sorted(w["marks"] for w in self.table(self.tool("windows")[1])), ["", "x y"])
        self.assertFalse(self.tool("arrange", windows=[{"id": 99, "i": 0}])[0])
        self.assertFalse(self.tool("arrange", windows=[{"i": 0}])[0])

        self.assertEqual(self.tool("action", name="toggle_focused_view_floating", window=ids["a"]), (True, "Done"))
        self.assertEqual(self.focused(), "a")
        self.wait_for(lambda: {w["title"]: w["floating"] for w in self.query("windows")} == {"a": True, "b": False})
        self.assertFalse(self.tool("action", name="press_binding", arguments=["L-nothing"])[0])
        self.assertEqual(self.tool("action", name="name-block", arguments=["x"]), (True, "Done"))
        started = os.path.join(self.runtime.name, "started")
        for name in ("spawn", "launcher", "launch_app", "start-panel", "start_panel", "eval", "set", "window", "output", "clipboard", "dispatch"):
            self.assertIn("There is no action", self.tool("action", name=name, arguments=[f"touch {started}"])[1])
        self.assertEqual(self.tool("window", window=ids["b"], action="close"), (True, "Done"))
        self.assertEqual(list(self.rects()), ["a"])
        self.assertEqual(self.tool("state", what="outputs")[1].splitlines()[:2], ["[1]:", "  - name: HEADLESS-1"])

    def test_mcp_keys(self) -> None:
        self.configure(CONFIG | {"key_bindings": ["L-", "L-space", "L-S-h", "L-a n", "L-A", "L-Return", "Print"]})
        self.ctl("update-config")
        self.assertIn("Nothing has the keyboard", self.tool("type", text="a")[1])
        child = subprocess.Popen([CLIENT, "input", "a"], env=self.env, stdout=subprocess.PIPE, text=True)
        self.addCleanup(child.stdout.close)
        self.children.append(child)
        self.wait_for(lambda: self.focused() == "a")
        window = self.query("windows")[0]["id"]
        bindings = ((["super+space"], "L-space"), (["super+shift+h"], "L-S-h"), (["super+a", "n"], "L-a n"), (["super+shift+a"], "L-A"),
                    (["super+enter"], "L-Return"), (["super"], "L-"), (["b", "Print", "c"], "Print"))
        for keys, _ in bindings:
            self.assertTrue(self.tool("key", keys=keys)[0], keys)
        listed = [binding["keys"] for binding in self.table(self.tool("state", what="binds")[1]) if binding["action"] == "function an argument"]
        self.assertEqual(listed, ["L-", "L-space", "L-S-h", "L-a n", "L-A", "L-Return", "Print"])
        for keys in listed:
            self.assertTrue(self.tool("key", keys=[keys])[0], keys)
        self.assertRegex(self.tool("key", keys=["L-space"])[1], rf"^This is a key binding of newm\. The keyboard is at window {window}, .*: a$")
        self.assertEqual(self.tool("action", name="press_binding", arguments=["L-a n"]), (True, "Done"))
        for target in ({}, {"window": window}):
            for keys in (["C-l"], ["Tab", "Tab", "enter"], ["super+x"], ["ctrl++"], ["-"]):
                success, said = self.tool("key", **target, keys=keys)
                self.assertTrue(success, said)
                expected = "Only the window got it, for key bindings of newm press it without window" if target and keys == ["super+x"] else "Sent, but nothing has changed there yet"
                self.assertEqual(said.split(". ")[0], expected)
            for keys in (["Super", "space"], ["ctrl", "shift", "t"]):
                self.assertIn(f"{keys[0]}+{keys[1]}", self.tool("key", **target, keys=keys)[1])
        self.assertIn("Unknown key", self.tool("key", keys=["nose"])[1])
        self.assertIn("Only the window got it", self.tool("key", window=window, keys=["super+space"])[1])
        self.assertRegex(self.tool("type", text="d")[1], r"^Sent, .*\. The keyboard is at .*: a$")
        self.log.seek(0)
        self.assertEqual([line for line in self.log.read().splitlines() if line.startswith("PRINT")],
                         [f'PRINT [ "{keys}", "an argument" ]' for keys in (*(binding for _, binding in bindings), *listed, "L-space", "L-a n")])
        self.ctl("window", str(window), "close")
        keys = [line for line in child.stdout.read().splitlines() if line.startswith("key") and "Super" not in line]
        others = ["key Control_L", "key ctrl+l", "key Tab", "key Tab", "key Return", "key x", "key Control_L", "key ctrl+Shift_L", "key ctrl+plus", "key minus"]
        self.assertEqual(keys, ["key Shift_L"] * 2 + ["key b", "key c", "key Shift_L", "key Shift_L", *others, *others, "key space", "key d"])

    def test_keys_of_another_layout(self) -> None:
        self.configure(CONFIG | {"key_bindings": ["L-ntilde", "L-z"]})
        self.ctl("update-config")
        self.ctl("input", "xkb-layout", "es")
        self.eval("keyboard")
        child = subprocess.Popen([CLIENT, "input", "a"], env=self.env, stdout=subprocess.PIPE, text=True)
        self.addCleanup(child.stdout.close)
        self.children.append(child)
        self.wait_for(lambda: self.focused() == "a")
        for _ in range(2):
            self.ctl("keyboard", "key", "super+\u00f1", "super+z", "a", "shift+ntilde", "~")
            self.ctl("keyboard", "type", "\u00f1;\u20ac")
        self.ctl("window", "active", "close")
        self.log.seek(0)
        self.assertEqual([line for line in self.log.read().splitlines() if line.startswith("PRINT")], ['PRINT [ "L-ntilde", "an argument" ]', 'PRINT [ "L-z", "an argument" ]'] * 2)
        keys = [line[4:] for line in child.stdout.read().splitlines() if line.startswith("key") and "Super" not in line]
        self.assertEqual(keys, ["a", "Shift_L", "Ntilde", "Shift_L", "asciitilde", "ntilde", "semicolon", "U20AC"] * 2)

    def test_mcp_screen(self) -> None:
        self.open_two()
        for title in ("a", "b", "a"):
            x, y, width, height = self.rects()[title]
            scale = 1344 / 1920  # 48x32 patches, one more would be too much
            place = {"x": (x + width / 2) * scale, "y": (y + height / 2) * scale}
            self.assertRegex(self.tool("click", **place)[1], rf"^Sent\. The keyboard is at .*: {title}$")
            self.wait_for(lambda: self.focused() == title)
        self.assertTrue(self.tool("scroll", **place, down=1, output="HEADLESS-1")[0])
        self.assertTrue(self.tool("drag", **place, to_x=place["x"] + 100, to_y=place["y"])[0])
        for name, arguments, said in (("click", place | {"screenshot": True}, r"Sent\. "), ("wait", {"seconds": 0, "screenshot": True}, r"Done\. "), ("screenshot", {}, "")):
            self.assertRegex(self.tool(name, **arguments)[1], rf"^{said}The keyboard is at .*: a$")
        self.assertIn("HEADLESS-1", self.tool("click", **place, output="nose")[1])
        self.assertFalse(self.tool("click", **place, output="HEADLESS-1", window=1)[0])

    @unittest.skipUnless(shutil.which("wl-copy"), "needs wl-copy")
    def test_mcp_clipboard(self) -> None:
        self.assertIn("Nothing has been copied", self.tool("clipboard")[1])

        def copy(text: str) -> None:
            program = subprocess.Popen(["wl-copy", "--foreground"], env=self.env, stdin=subprocess.PIPE, text=True)
            self.children.append(program)
            program.stdin.write(text)
            program.stdin.close()

        for text in ("a \u00e9\n b", "x" * 200_000):
            copy(text)
            self.wait_for(lambda: self.tool("clipboard") == (True, text))

        steps = {"tool": "key", "window": self.open_window("a", "ff0000"), "keys": ["ctrl+c"]}, {"tool": "clipboard"}
        self.assertIn("before your last action", self.steps(*steps)[1][2])
        threading.Timer(.5, copy, ["new"]).start()
        self.assertEqual(self.steps(*steps)[1][1:], ["2 clipboard: new"])

    def test_mcp_layers(self) -> None:
        launcher = self.spawn("launcher")
        self.wait_for(lambda: self.query("layers"))
        layer = int(self.table(self.tool("state", what="layers")[1])[0]["id"])
        self.assertTrue(self.tool("click", window=layer, x=0, y=0)[0])
        self.assertIn("Nothing has the keyboard", self.tool("type", window=layer, text="a")[1])
        window = self.open_window("a", "ff0000")
        launcher.send_signal(signal.SIGUSR1)
        self.wait_for(lambda: self.tool("type", window=layer, text="a")[0])
        self.assertTrue(self.tool("screenshot", window=layer)[0])
        for name, arguments in (("window", {"action": "focus"}), ("type", {"text": "a"})):
            success, said = self.tool(name, window=window, **arguments)
            self.assertFalse(success)
            self.assertIn(f"does not take the focus. The keyboard is at layer {layer}, ", said)
            self.assertIn("Escape", said)

    def test_mcp_key_binding_opens_launcher(self) -> None:
        self.open_window("a", "ff0000")
        launcher = self.spawn("launcher")
        self.wait_for(lambda: self.query("layers"))
        self.ctl("window", "title:a", "focus")
        self.configure(CONFIG | {"key_bindings": ["L-space"]})
        self.ctl("update-config")
        threading.Timer(.2, launcher.send_signal, [signal.SIGUSR1]).start()
        self.assertRegex(self.tool("key", keys=["L-space"])[1], r"^This is a key binding of newm\. The keyboard is at layer ")

    def test_mcp_enter_in_launcher(self) -> None:
        self.open_window("a", "ff0000")
        launcher = self.spawn("launcher")
        self.wait_for(lambda: self.query("layers"))
        for name, arguments in (("key", {"keys": ["b", "enter"]}), ("type", {"text": "b\n"})):
            launcher.send_signal(signal.SIGUSR1)
            self.wait_for(lambda: "at layer" in self.ctl("keyboard", "focus").stdout)
            threading.Timer(.2, launcher.send_signal, [signal.SIGUSR1]).start()
            threading.Timer(.7, self.spawn, ["window", name, "00ff00"]).start()
            self.assertRegex(self.tool(name, **arguments)[1], rf": {name}$")

    def test_mcp_wait(self) -> None:
        a, b = self.open_window("a", "ff0000"), self.open_window("b", "00ff00")
        self.assertEqual(self.table(self.tool("wait", window=a, text="a", screenshot=True)[1])[0]["id"], str(a))
        self.assertFalse(self.tool("wait", window=b, text="a", seconds=.2)[0])
        self.assertTrue(self.tool("wait", window=b, seconds=0, screenshot=True)[0])

    def steps(self, *steps: dict) -> tuple[bool, list[str]]:
        self.ctl("mcp", "on", stdin="right\n")
        result = self.mcp(("tools/call", {"name": "steps", "arguments": {"steps": list(steps)}}))[0]["result"]
        return not result["isError"], [item.get("text", "image") for item in result["content"]]

    def test_mcp_steps(self) -> None:
        a = self.open_window("a", "ff0000")
        success, told = self.steps({"tool": "screenshot", "window": a}, {"tool": "windows"}, {"tool": "screenshot"})
        self.assertTrue(success, told)
        self.assertEqual([text.split(":")[0] for text in told], ["1 screenshot", "2 windows", "image"])
        b, tab = self.open_window("b", "00ff00"), {"tool": "key", "keys": ["Tab"]}
        told = self.steps(tab, tab, {"tool": "window", "window": a, "action": "focus"}, tab, {"tool": "window", "window": b, "action": "close"})[1]
        self.assertEqual([re.search("(?<=The keyboard is at ).*(?=, )|$", text)[0] for text in told], [f"window {b}", "", f"window {a}", "", ""], told)
        close = {"tool": "window", "window": a, "action": "close"}
        for wrong in ({"tool": "click", "window": 99, "x": 1, "y": 1}, {"tool": "click", "window": a}, {"tool": "nonsense"}, {}):
            success, told = self.steps({"tool": "windows"}, wrong, close)
            self.assertFalse(success)
            self.assertRegex(told[-1], "[Ss]tep 2")
        self.assertEqual(list(self.rects()), ["a"])

    def test_mcp_wait_for_change(self) -> None:
        a = self.open_window("a", "ff0000")
        self.expect(a=(486, 326, 948, 628))
        key, wait = {"tool": "key", "window": a, "keys": ["F5"]}, {"tool": "wait", "change": True}
        self.assertTrue(self.steps(wait | {"window": a})[0])
        success, told = self.steps(key, wait | {"window": a, "seconds": .6})
        self.assertFalse(success)
        self.assertIn("Nothing has changed", told[1])

        threading.Timer(.8, self.spawn, ["window", "b", "00ff00"]).start()
        self.assertTrue(self.steps(key, wait)[0])
        self.assertEqual(sorted(self.rects()), ["a", "b"])
        self.assertIn("still does", self.steps({"tool": "action", "name": "toggle_focused_view_floating"}, wait | {"seconds": .2})[1][1])

    def test_mcp_wait_while_busy(self) -> None:
        """An animation which has got stuck is not over"""
        self.ctl("mcp", "on", stdin="right\n")
        self.configure(CONFIG | {"anim_time": 1.})
        self.ctl("update-config")
        a = self.open_window("a", "ff0000")
        places = []
        waiting = threading.Thread(target=lambda: places.append((self.steps({"tool": "wait", "change": True, "window": a})[0], self.rects()["a"])))
        waiting.start()
        time.sleep(.25)
        os.kill(self.host.pid, signal.SIGSTOP)
        time.sleep(.6)
        os.kill(self.host.pid, signal.SIGCONT)
        waiting.join()
        self.assertEqual(places, [(True, (486, 326, 948, 628))])

    def test_mcp_places_after_animation(self) -> None:
        self.configure(CONFIG | {"anim_time": .5})
        self.ctl("update-config")
        self.applications(a="window a ff0000", b="window b ff0000")
        a, b = (self.table(self.tool("open", application=title)[1])[0] for title in "ab")
        self.assertEqual([(w["rect.width"], w["rect.height"]) for w in (a, b)], [("948", "628")] * 2)
        windows = self.tool("arrange", windows=[{"id": int(a["id"]), "i": 0, "j": 0, "w": 2}, {"id": int(b["id"]), "i": 0, "j": 1}])[1]
        places = {w["title"]: tuple(int(w[f"rect.{key}"]) for key in ("x", "y", "width", "height")) for w in self.table(windows)}
        time.sleep(.6)
        self.assertEqual(places, self.rects())

    def applications(self, **commands: str) -> None:
        self.env |= {"XDG_DATA_HOME": os.path.join(self.runtime.name, "data"), "XDG_DATA_DIRS": self.runtime.name}
        directory = os.path.join(self.env["XDG_DATA_HOME"], "applications")
        os.makedirs(directory)
        for name, command in commands.items():
            with open(os.path.join(directory, f"id-{name}.desktop"), "w") as file:
                file.write(f"[Desktop Entry]\nType=Application\nName={name.replace('_', ' ')}\nExec={os.path.abspath(CLIENT)} {command}\n")

    def test_mcp_open(self) -> None:
        self.applications(Some_Editor="window a ff0000", Editor="window %f 00ff00", Some_Viewer="nonsense")
        success, window = self.tool("open", application="some editor", screenshot=True)
        self.assertTrue(success, window)
        self.assertEqual(self.table(window)[0]["title"], "a")
        started = os.path.join(self.runtime.name, "started")
        file = f"{self.runtime.name}/it's $(touch {started}) %f; touch {started}"
        self.assertEqual(self.table(self.tool("open", application="Editor", file=file)[1])[0]["title"], file)
        self.assertRegex(self.tool("open", application="Some")[1], "^There are several: (Some Editor, Some Viewer|Some Viewer, Some Editor)$")
        for command in ("nothing", f"touch {started}", f"Editor; touch {started}", ""):
            self.assertEqual(self.tool("open", application=command), (False, f"There is no application {command}"))
        self.assertIn("There is no new window", self.tool("open", application="Some Viewer", seconds=.5)[1])
        self.assertFalse(os.path.exists(started))

    def test_open(self) -> None:
        start = time.monotonic()
        for command, said in (("no-such-program", "There is no such command"), ("exit 3", "failed with status 3")):
            failed = self.ctl("open", command, check=False)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(said, failed.stderr)
        self.assertLess(time.monotonic() - start, 5)
        self.assertEqual(json.loads(self.ctl("open", CLIENT, "window", "a", "ff0000").stdout)["title"], "a")

    def test_words_of_actions(self) -> None:
        self.open_window("a", "ff0000")
        self.ctl("group_focused_view")
        self.wait_for(lambda: json.loads(self.query("views"))[0].get("block"))
        self.ctl("name_block", "two words")
        self.assertEqual(json.loads(self.query("views"))[0]["block_name"], "two words")

    def windows(self, key: str) -> dict:
        return {w["title"]: w[key] for w in self.query("windows")}

    def test_marks(self) -> None:
        self.open_two()
        ids = self.windows("id")
        self.ctl("mark", "1")
        self.ctl("mark", "editor", str(ids["b"]))
        self.assertEqual(self.windows("marks"), {"a": [], "b": ["1", "editor"]})
        self.ctl("mark", "1", str(ids["a"]))
        self.assertEqual(self.windows("marks"), {"a": ["1"], "b": ["editor"]})
        self.ctl("focus_mark", "1")
        self.wait_for(lambda: self.focused() == "a")
        self.ctl("toggle_mark", "1")
        self.ctl("toggle_mark", "x")
        self.assertEqual(self.windows("marks"), {"a": ["x"], "b": ["editor"]})
        for command in (("mark",), ("mark", "y", "99"), ("unmark", "1"), ("focus_mark", "1")):
            self.assertNotEqual(self.ctl(*command, check=False).returncode, 0)

        self.assertEqual(self.sway(0, 'mark --add "a;b"; [con_mark="^edi"] focus'), [{"success": True}] * 2)
        self.wait_for(lambda: self.focused() == "b")
        self.assertEqual(sorted(self.sway(5)), ["a;b", "editor", "x"])
        self.assertEqual(self.sway(0, '[title="^a$"] mark z; unmark editor'), [{"success": True}] * 2)
        self.assertEqual(self.windows("marks"), {"a": ["z"], "b": []})
        self.ctl("window", "title:a", "close")
        self.wait_for(lambda: list(self.rects()) == ["b"])
        self.assertNotEqual(self.ctl("focus_mark", "z", check=False).returncode, 0)

    def test_scratchpad(self) -> None:
        self.open_two()
        shown = (384, 192, 1152, 896)
        self.assertNotEqual(self.ctl("toggle_scratchpad", check=False).returncode, 0)
        self.ctl("move_to_scratchpad")
        self.wait_for(lambda: self.windows("hidden") == {"a": False, "b": True} and self.focused() == "a")
        self.wait_for(lambda: self.rects()["a"] == (486, 326, 948, 628) and self.rects()["b"][2:] == (0, 0))
        self.ctl("toggle_scratchpad")
        self.expect(a=(486, 326, 948, 628), b=shown)
        self.wait_for(lambda: self.focused() == "b")
        self.ctl("toggle_scratchpad")
        self.wait_for(lambda: self.windows("hidden")["b"] and self.focused() == "a")

        # First the one which has been there for longer
        self.assertEqual(self.sway(0, "move container to scratchpad"), [{"success": True}])
        self.wait_for(lambda: self.windows("hidden") == {"a": True, "b": True} and self.focused() == "")
        for title in "ba":
            self.ctl("toggle_scratchpad")
            self.wait_for(lambda: self.focused() == title and self.rects()[title] == shown)
            self.assertEqual(self.sway(0, "scratchpad show"), [{"success": True}])
            self.wait_for(lambda: self.windows("hidden") == {"a": True, "b": True})

        self.ctl("window", "title:a", "focus")
        self.wait_for(lambda: self.focused() == "a" and self.rects()["a"] == shown)
        self.ctl("toggle_focused_view_floating")
        self.wait_for(lambda: self.windows("scratchpad") == {"a": False, "b": True})
        self.wait_for(lambda: not self.windows("floating")["a"])
        self.ctl("window", "title:b", "close")
        self.wait_for(lambda: list(self.rects()) == ["a"])
        self.assertNotEqual(self.ctl("toggle_scratchpad", check=False).returncode, 0)

    def test_scratchpad_moves_along(self) -> None:
        self.open_two()
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("outputs")) == 2)
        self.ctl("move_to_scratchpad")
        self.wait_for(lambda: self.windows("hidden")["b"])
        self.ctl("toggle_fullscreen", "true")
        self.wait_for(lambda: self.rects()["a"][2:] == (1920, 1280))
        self.ctl("move_to_scratchpad")
        self.wait_for(lambda: self.windows("hidden") == {"a": True, "b": True} and not self.windows("fullscreen")["a"])
        self.ctl("close-virtual-output", "virt-1")
        self.ctl("toggle_scratchpad")
        self.wait_for(lambda: self.focused() == "b" and self.rects()["b"] == (384, 192, 1152, 896))

    def test_pin(self) -> None:
        self.open_two()
        self.open_window("c", "0000ff")
        self.expect(a=(6, 6, 948, 628), b=(966, 6, 948, 628), c=(6, 646, 948, 628))
        self.assertNotEqual(self.ctl("pin_focused_view", "up", check=False).returncode, 0)
        self.ctl("pin_focused_view", "left")
        self.wait_for(lambda: self.rects()["c"] == (6, 6, 948, 1268))
        self.assertEqual(self.windows("pinned"), {"a": None, "b": None, "c": "left"})

        # The others move next to it, in both directions
        self.ctl("window", "title:a", "focus")
        self.expect(a=(966, 326, 948, 628), b=(1926, 326, 948, 628), c=(6, 6, 948, 1268))
        self.ctl("move", "1", "0")
        self.expect(a=(6, 326, 948, 628), b=(966, 326, 948, 628), c=(6, 6, 948, 1268))
        self.wait_for(lambda: self.focused() == "b")
        self.ctl("move", "-1", "0")
        self.expect(a=(966, 326, 948, 628), b=(1926, 326, 948, 628), c=(6, 6, 948, 1268))
        self.ctl("move", "-1", "0")
        self.wait_for(lambda: self.focused() == "c")
        self.ctl("toggle_fullscreen")
        self.wait_for(lambda: self.windows("pinned")["c"] is None and self.rects()["c"][2:] == (1920, 1280))
        self.ctl("toggle_fullscreen")

        self.ctl("pin_focused_view", "right")
        self.wait_for(lambda: self.rects()["c"] == (966, 6, 948, 1268))
        self.ctl("window", "title:a", "focus")
        self.ctl("toggle_fullscreen")
        self.wait_for(lambda: self.rects()["a"] == (0, 0, 1920, 1280) and self.rects()["c"][2:] == (0, 0))
        self.ctl("toggle_fullscreen")
        self.expect(a=(6, 326, 948, 628), b=(966, 326, 948, 628), c=(966, 6, 948, 1268))

        # Another one takes its place, it returns to the wall
        self.ctl("pin_focused_view", "right")
        self.wait_for(lambda: self.windows("pinned") == {"a": "right", "b": None, "c": None})
        self.ctl("pin_focused_view", "right")
        self.wait_for(lambda: set(self.windows("pinned").values()) == {None})
        places = [r for r in self.rects().values()]
        self.assertEqual(len(set(places)), 3)

    def places(self) -> dict[str, tuple[float, ...]]:
        return {view["title"]: tuple(view[key] for key in "ijwh") for view in json.loads(self.query("views"))}

    def test_pin_single(self) -> None:
        for title in "abcd":
            self.open_window(title, "0000ff")
        row = [{"id": id, "i": i, "j": 0, "w": 1, "h": 1} for i, (_, id) in enumerate(sorted(self.windows("id").items()))]
        self.ctl("arrange", json.dumps(row))
        self.ctl("window", "title:b", "focus")
        before = {"a": (0, 0, 1, 1), "b": (1, 0, 1, 1), "c": (2, 0, 1, 1), "d": (3, 0, 1, 1)}
        self.wait_for(lambda: self.places() == before)
        self.ctl("basic_scale", "-1")
        self.ctl("window", "title:b", "focus")
        whole = (6, 6, 1908, 1268)
        self.wait_for(lambda: self.rects()["b"] == whole)

        # Half of the screen for each of them, all of its height
        self.ctl("pin_focused_view", "left")
        b, c = (6, 6, 948, 1268), (966, 6, 948, 1268)
        self.wait_for(lambda: (self.rects()["b"], self.rects()["c"]) == (b, c))
        self.assertEqual(self.query("workspaces")[0]["size"], 1)

        # A third, two thirds
        self.ctl("resize_focused_view", "-1", "0")
        self.wait_for(lambda: self.rects()["b"][2] == b[2] - 320 and self.rects()["c"][2] == b[2] + 320)
        self.ctl("resize_focused_view", "-1", "0")
        self.ctl("resize_focused_view", "1", "0")
        self.wait_for(lambda: self.rects()["b"][2] == b[2] and self.rects()["c"][2] == b[2])
        self.ctl("resize_focused_view", "1", "0")
        self.wait_for(lambda: self.rects()["b"][2] == b[2] + 320 and self.rects()["c"][2] == b[2] - 320)

        # The others move past it, and it changes sides
        self.ctl("window", "title:d", "focus")
        self.wait_for(lambda: self.rects()["d"] == (c[0] + 320, c[1], c[2] - 320, c[3]))
        self.ctl("window", "title:b", "focus")
        self.ctl("pin_focused_view", "right")
        self.wait_for(lambda: self.rects()["b"][0] == whole[0] + 640 and self.rects()["d"][0] == whole[0])

        # In an overview it keeps its aspect ratio
        self.ctl("toggle_overview")
        self.wait_for(lambda: self.query("workspaces")[0]["overview"])
        time.sleep(.5)
        x, y, w, h = self.rects()["b"]
        self.assertAlmostEqual(w / h, (b[2] + 320) / b[3], delta=.05)
        self.ctl("toggle_overview")
        self.wait_for(lambda: self.rects()["b"][0] == whole[0] + 640)

        self.ctl("window", "title:b", "focus")
        self.ctl("pin_focused_view", "right")
        self.wait_for(lambda: self.rects()["b"] == whole)
        self.assertEqual(self.places(), before)
        self.assertEqual(self.query("workspaces")[0]["size"], 1)

        # Closing it leaves the zoom alone
        self.ctl("pin_focused_view", "left")
        self.wait_for(lambda: self.rects()["b"][2] < 960)
        self.ctl("window", "title:b", "close")
        self.wait_for(lambda: whole in self.rects().values())

    def test_pin_place_taken(self) -> None:
        self.open_two()
        self.open_window("c", "0000ff")
        self.ctl("window", "title:b", "focus")
        self.ctl("pin_focused_view", "right")
        self.wait_for(lambda: self.windows("pinned")["b"] == "right")
        ids = self.windows("id")
        self.ctl("arrange", json.dumps([{"id": ids["a"], "i": 0, "j": 0, "w": 2, "h": 1}]))
        self.wait_for(lambda: self.places()["a"] == (0, 0, 2, 1))
        self.ctl("window", "title:b", "focus")
        self.ctl("pin_focused_view", "right")
        self.wait_for(lambda: self.windows("pinned")["b"] is None)
        places = self.places()
        self.assertGreaterEqual(places["b"][0], places["a"][0] + places["a"][2])

    def test_jump(self) -> None:
        self.open_two()
        self.open_window("c", "0000ff")
        self.expect(a=(6, 6, 948, 628), b=(966, 6, 948, 628), c=(6, 646, 948, 628))
        for key, title in (("a", "a"), ("s", "b"), ("d", "c")):
            self.ctl("jump")
            self.client("press", key)
            self.wait_for(lambda: self.focused() == title)
        self.ctl("jump", "tiled")
        self.client("press", "Shift_L", "Escape")
        time.sleep(.3)
        self.assertEqual(self.focused(), "c")
        self.expect(a=(6, 6, 948, 628), b=(966, 6, 948, 628), c=(6, 646, 948, 628))

        # More of them than keys, and some are not visible
        self.ctl("set", '{"jump": {"keys": "xy"}}')
        self.ctl("resize_focused_view", "1", "1")
        self.ctl("move_to_scratchpad")
        self.wait_for(lambda: self.windows("hidden")["c"])
        self.ctl("jump", json.dumps(list(self.windows("id").values())))
        self.wait_for(lambda: self.query("workspaces")[0]["overview"] and not self.windows("hidden")["c"])
        self.client("press", "y", "x")
        self.wait_for(lambda: not self.query("workspaces")[0]["overview"])
        self.wait_for(lambda: list(self.windows("hidden").values()).count(True) == (self.focused() != "c"))
        self.assertNotEqual(self.ctl("jump", "nothing", check=False).returncode, 0)

    def test_jump_to_closed(self) -> None:
        self.open_two()
        self.ctl("move_to_scratchpad")
        self.wait_for(lambda: self.windows("hidden")["b"])
        self.open_window("c", "0000ff")
        self.ctl("move_to_scratchpad")
        self.wait_for(lambda: self.windows("hidden")["c"])
        self.ctl("jump", "scratchpad")
        self.wait_for(lambda: self.query("workspaces")[0]["overview"])
        self.ctl("window", "title:b", "close")
        self.wait_for(lambda: "b" not in self.rects())
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("outputs")) == 2 and self.windows("hidden") == {"a": False, "c": True})
        self.wait_for(lambda: self.rects()["a"] == (486, 326, 948, 628) and self.rects()["c"][2:] == (0, 0))

    def test_blocks(self) -> None:
        self.open_two()
        self.ctl("basic_scale", "2")
        self.ctl("group_focused_view")
        self.wait_for(lambda: self.rects()["b"][2] < self.rects()["a"][2])
        self.ctl("name-block", "work")
        blocks = {view["title"]: view.get("block") for view in json.loads(self.query("views"))}
        self.assertEqual(blocks, {"a": None, "b": 1})
        self.ctl("dissolve_focused_block")
        self.wait_for(lambda: self.rects()["b"][2:] == self.rects()["a"][2:])

    def test_blocks_follow_their_colors(self) -> None:
        def is_shown(color: int) -> bool:
            self.client("capture-output", path := os.path.join(self.runtime.name, "output.raw"))
            return color in {pixel & 0xffffff for pixel in memoryview(Path(path).read_bytes()).cast("I")}

        def set_color(color: str) -> None:
            self.ctl("set", json.dumps({"blocks": {"colors": [color], "width": 20}}))

        set_color("#123456")
        self.open_window("a", "ff0000")
        self.ctl("basic_scale", "2")
        self.ctl("group_focused_view")
        self.wait_for(lambda: is_shown(0x123456))
        set_color("#654321")
        self.wait_for(lambda: is_shown(0x654321))
        self.ctl("color-block", "#abcdef")
        set_color("#123456")
        self.wait_for(lambda: is_shown(0xabcdef))

    def test_next_block(self) -> None:
        def go(start: str, delta: int, end: str) -> None:
            self.ctl("window", f"title:{start}", "focus")
            self.wait_for(lambda: self.focused() == start)
            self.ctl("go_to_next_block", str(delta))
            time.sleep(.3)
            self.assertEqual(self.focused(), end, f"{delta} from {start}")

        self.open_two()
        self.open_window("c", "0000ff")
        go("b", 1, "b")
        self.ctl("window", "title:b", "focus")
        self.wait_for(lambda: self.focused() == "b")
        self.ctl("group_focused_view")
        self.wait_for(lambda: self.windows("block")["b"])
        for start in "abc":
            for delta in (1, -1):
                go(start, delta, "b")
        self.ctl("window", "title:c", "focus")
        self.wait_for(lambda: self.focused() == "c")
        self.ctl("group_focused_view")
        self.wait_for(lambda: self.windows("block")["c"])
        go("b", 1, "c")
        go("c", 1, "b")
        go("a", 1, "b")
        go("a", -1, "c")

    def test_more_blocks_than_colors(self) -> None:
        for i in range(9):
            self.open_window(str(i), "ff0000")
            self.ctl("group_focused_view")
        self.wait_for(lambda: len(self.rects()) == 9)

    def test_bars(self) -> None:
        self.open_window("a", "ff0000")
        self.expect(a=(486, 326, 948, 628))
        top_bar = {"native": {"enabled": True, "height": 40}}
        self.configure(CONFIG | {"panels": CONFIG["panels"] | {"top_bar": top_bar}})
        self.ctl("update-config")
        self.expect(a=(486, 356, 948, 608))
        self.ctl("window", "active", "fullscreen")
        self.expect(a=(0, 0, 1920, 1280))
        self.ctl("window", "active", "fullscreen")
        self.expect(a=(486, 356, 948, 608))
        self.configure(CONFIG | {"panels": CONFIG["panels"] | {"top_bar": top_bar | {"visible_normal": False}}})
        self.ctl("update-config")
        self.expect(a=(486, 326, 948, 628))

    def test_layers(self) -> None:
        self.client("tiny")
        self.addCleanup(self.spawn("wallpaper", "00ff00").terminate)
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 00ff00")
        self.ctl("output", "HEADLESS-1", "mode", "1280x720")
        self.wait_for(lambda: [layer["size"] for layer in self.query("layers")] == [{"width": 1280, "height": 720}])
        self.assertEqual(json.loads(self.query("views")), [])

    def test_resident_launcher(self) -> None:
        launcher = subprocess.Popen([CLIENT, "launcher"], env=self.env, stdout=subprocess.PIPE, text=True)
        self.addCleanup(launcher.stdout.close)
        self.children.append(launcher)
        self.wait_for(lambda: self.query("layers"))
        time.sleep(.2)
        launcher.send_signal(signal.SIGUSR1)
        self.assertEqual(launcher.stdout.readline(), "enter\n")
        launcher.send_signal(signal.SIGUSR1)
        self.assertEqual(launcher.stdout.readline(), "leave\n")

        self.open_window("a", "ff0000")
        self.wait_for(lambda: self.focused() == "a")
        launcher.send_signal(signal.SIGUSR1)
        self.assertEqual(launcher.stdout.readline(), "enter\n")
        window = self.sway(4)["nodes"][0]["nodes"][0]["nodes"][0]
        self.assertTrue(window["focused"])
        self.assertTrue(window["foreign_toplevel_identifier"])
        self.assertEqual(self.sway(0, "mark --add below"), [{"success": True}])
        self.assertEqual(self.windows("marks"), {"a": ["below"]})
        for command in ("floating toggle", "floating disable", "fullscreen enable", "fullscreen disable"):
            self.assertEqual(self.sway(0, command), [{"success": True}])
            self.wait_for(lambda: self.windows("floating" if "floating" in command else "fullscreen") == {"a": command.endswith(("toggle", "enable"))})
            if "fullscreen" in command:
                self.wait_for(lambda: self.rects()["a"][2] == (1920 if "enable" in command else 948))
        self.ctl("resize_focused_view", "1", "0")
        self.wait_for(lambda: self.rects()["a"][2] == 1908)
        self.ctl("resize_focused_view", "-1", "0")
        self.wait_for(lambda: self.rects()["a"][2] == 948)
        launcher.send_signal(signal.SIGUSR1)
        self.assertEqual(launcher.stdout.readline(), "leave\n")
        self.ctl("window", "title:a", "fullscreen", "on")
        self.wait_for(lambda: self.rects()["a"][2] == 1920)
        for line in ("enter\n", "leave\n", "enter\n"):
            launcher.send_signal(signal.SIGUSR1)
            self.assertEqual(launcher.stdout.readline(), line)
        self.ctl("window", "title:a", "fullscreen", "off")
        self.open_window("b", "00ff00")
        self.ctl("window", "title:a", "focus")
        time.sleep(.3)
        self.assertEqual(self.focused(), "")
        launcher.send_signal(signal.SIGUSR1)
        self.assertEqual(launcher.stdout.readline(), "leave\n")
        self.wait_for(lambda: self.focused() == "b")

    def test_configuration(self) -> None:
        self.open_two()
        self.configure(CONFIG | {"view": {"padding": 20}})
        self.ctl("update-config")
        self.expect(a=(20, 340, 920, 600), b=(980, 340, 920, 600))
        self.configure(None)
        os.truncate(self.config.name, 1)
        self.assertEqual(self.ctl("update-config", check=False).returncode, 1)
        self.expect(a=(20, 340, 920, 600), b=(980, 340, 920, 600))

    def test_lock(self) -> None:
        self.open_two()
        lines = self.connect().makefile()
        self.receive(lines, "auth_done")
        self.ctl("lock", "anim")
        self.wait_for(lambda: self.query("locked")["locked"])
        self.assertEqual(self.receive(lines, "auth")["kind"], "auth_request_cred")
        self.assertIsNone(self.query("active-window"))
        self.ctl("unlock")
        self.receive(lines, "auth_done")
        self.wait_for(lambda: self.focused() == "b")

        self.configure(CONFIG | {"enable_unlock_command": False})
        self.ctl("update-config")
        self.ctl("lock")
        self.wait_for(lambda: self.query("locked")["locked"])
        self.assertEqual(self.ctl("unlock", check=False).returncode, 1)

    def test_password(self) -> None:
        for account, password, unlocks in (("", "wrong", False), ("", "right", True), ("expired", "right", False), ("old password", "right", True)):
            with self.subTest(account=account, password=password):
                self.stop()
                self.start(FAKE_ACCOUNT=account)
                self.ctl("lock")
                self.wait_for(self.locked)
                shell = self.connect()
                lines = shell.makefile()
                request = self.receive(lines, "auth")
                shell.sendall(json.dumps({"auth": request["id"], "reply": {"cred": password}}).encode() + b"\n")
                if unlocks:
                    self.receive(lines, "auth_done")
                    self.wait_for(lambda: not self.locked())
                else:
                    self.assertGreater(self.receive(lines, "auth")["id"], request["id"])
                    self.assertTrue(self.locked())

    def test_password_of_agents(self) -> None:
        allow = lambda password: self.ctl("mcp", "on", check=False, stdin=password + "\n").returncode
        allowed = lambda: self.ctl("mcp", "status").stdout == "on\n"
        self.assertEqual((allow("wrong"), allowed()), (1, False))
        self.assertEqual((allow(""), allowed()), (1, False))
        self.assertEqual((allow("right"), allowed()), (0, True))
        self.ctl("mcp", "off")
        self.assertFalse(allowed())
        self.ctl("lock")
        self.wait_for(self.locked)
        self.assertEqual((allow("right"), allowed()), (1, False))

    def test_broken_shader(self) -> None:
        for broken in ("taps", "halfpixel"):
            with self.subTest(broken=broken):
                self.stop()
                self.start(FAKE_BROKEN_SHADER=broken)
                self.spawn("wallpaper", "00ff00")
                self.wait_for(lambda: self.client("capture-output") == "1920x1280 00ff00")

    @unittest.skipIf(os.environ.get("WLR_RENDERER") == "pixman", "needs shaders")
    def test_color_profile(self) -> None:
        path = os.path.join(self.runtime.name, "swapped.icc").encode()
        lcms = ctypes.CDLL("liblcms2.so.2")
        for name in ("cmsBuildParametricToneCurve", "cmsCreateRGBProfile"):
            getattr(lcms, name).restype = ctypes.c_void_p
        doubles = lambda *values: (ctypes.c_double * len(values))(*values)
        curve = lcms.cmsBuildParametricToneCurve(None, 4, doubles(2.4, 1 / 1.055, .055 / 1.055, 1 / 12.92, .04045))
        # sRGB, but the blue pixels of this display are in the place of the red ones
        profile = lcms.cmsCreateRGBProfile(doubles(.3127, .329, 1), doubles(.15, .06, 1, .3, .6, 1, .64, .33, 1), (ctypes.c_void_p * 3)(curve, curve, curve))
        self.assertTrue(lcms.cmsSaveProfileToFile(ctypes.c_void_p(profile), path))

        self.spawn("wallpaper", "ff0000")
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 ff0000")
        self.eval("set", {"outputs": [{"name": "HEADLESS-1", "icc": path.decode()}]})
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 0000ff")
        self.eval("set", {"outputs": [{"name": "HEADLESS-1", "icc": path.decode() + ".missing"}]})
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 ff0000")

    def locked(self) -> bool:
        return self.query("locked")["locked"]

    def with_panels(self, **panels) -> None:
        self.configure(CONFIG | {"panels": panels, "background": {"path": False}, "energy": {"idle_times": [], "suspend_command": False}})
        self.ctl("update-config")

    def test_no_panels(self) -> None:
        self.with_panels(lock={"cmd": False}, launcher={"cmd": False})
        self.assertIn("no lock screen", self.ctl("lock", check=False).stderr)
        self.assertFalse(self.locked())
        self.assertIn("no launcher", self.ctl("enter_launcher_overlay", check=False).stderr)
        self.ctl("start-panel", "lock", "sleep", "60")
        self.ctl("lock")
        self.wait_for(self.locked)
        self.ctl("unlock")
        self.wait_for(lambda: not self.locked())

    def test_missing_lock_program(self) -> None:
        self.with_panels(lock={"cmd": "/nonexistent/lock"}, launcher={"cmd": False})
        self.wait_for(lambda: self.ctl("lock", check=False).returncode == 1)
        self.wait_for(lambda: not self.locked())

    def test_other_lock_screen(self) -> None:
        self.open_two()
        pid_file = os.path.join(self.runtime.name, "pid")
        self.with_panels(lock={"action": f"echo $$ > {pid_file}; exec {CLIENT} lock 0000ff"}, launcher={"cmd": False})
        self.ctl("lock")
        self.wait_for(self.locked)
        self.wait_for(lambda: self.client("capture-output").endswith(" 0000ff"))
        self.assertEqual(self.ctl("unlock", check=False).returncode, 1)
        self.assertTrue(self.locked())

        def pid() -> int:
            with open(pid_file) as file:
                return int(file.read() or 0)

        crashed = pid()
        os.kill(crashed, signal.SIGKILL)
        self.wait_for(lambda: pid() not in (0, crashed))
        self.wait_for(lambda: self.client("capture-output").endswith(" 0000ff"))
        os.kill(pid(), signal.SIGTERM)
        self.wait_for(lambda: not self.locked())

    def test_idle(self) -> None:
        path = os.path.join(self.runtime.name, "idle")
        self.ctl("inhibit-idle")
        self.configure(CONFIG | {"panels": {"lock": {"action": f"touch {path}"}}, "energy": {"idle_times": [.2, .4, 1000]}})
        self.ctl("update-config")
        time.sleep(.8)
        self.assertFalse(os.path.exists(path))
        self.ctl("finish-inhibit-idle")
        self.wait_for(lambda: os.path.exists(path))

    def test_inhibit_idle(self) -> None:
        self.configure(CONFIG | {"energy": {"idle_times": [.2]}, "log": ["idle"]})
        self.eval("inhibit_idle", True)
        self.ctl("update-config")
        time.sleep(.5)
        self.assertNotIn(["idle"], self.printed("idle"))
        self.eval("inhibit_idle", False)
        self.wait_for(lambda: ["idle"] in self.printed("idle"))

    def test_slow_client(self) -> None:
        self.env["WAYLAND_DEBUG"] = "client"
        self.open_window("a", "ff0000")
        self.expect(a=(486, 326, 948, 628))
        del self.env["WAYLAND_DEBUG"]

        def sizes() -> list[str]:
            with open(self.log.name) as log:
                return re.findall(r"xdg_toplevel[@#]\d+\.configure\((\d+, \d+)", log.read())

        before = len(sizes())
        self.assertGreater(before, 0)
        self.children[0].send_signal(signal.SIGSTOP)
        for delta in ("1", "-1") * 3 + ("1",):
            self.ctl("resize_focused_view", "0", delta)
            time.sleep(.25)
        self.children[0].send_signal(signal.SIGCONT)
        self.wait_for(lambda: self.query("windows")[0]["size"] == {"width": 948, "height": 1268})
        self.assertLessEqual(len(set(sizes()[before:])), 2)
        self.assertLessEqual(len(sizes()) - before, 3)

    def test_sway_ipc(self) -> None:
        self.open_two()
        with self.sway_connect() as sock:
            request = b'["workspace", "output"]'
            sock.sendall(b"i3-ipc" + len(request).to_bytes(4, sys.byteorder) + (2).to_bytes(4, sys.byteorder) + request)
            self.assertEqual(self.sway_receive(sock), (2, {"success": True}))
            time.sleep(.2)
            window = self.sway(4)["nodes"][0]["nodes"][0]["nodes"][0]["id"]
            self.assertEqual(self.sway(0, f"[con_id={window}] focus")[0], {"success": True})
            self.ctl("open-virtual-output", "virt-1")
            changes = set()
            while changes != {"focus", "reload", "unspecified"}:
                changes.add(self.sway_receive(sock)[1]["change"])
        self.assertEqual(len(self.sway(1)), 2)
        path = os.path.join(self.runtime.name, "spawned")
        self.assertEqual(self.sway(0, f"exec echo 'a; b' > {path}"), [{"success": True}])
        self.wait_for(lambda: os.path.exists(path) and open(path).read() == "a; b\n")

    def test_sway_floating(self) -> None:
        self.open_two()
        for mode, floating in (("toggle", True), ("enable", True), ("disable", False), ("disable", False), ("enable", True), ("toggle", False)):
            with self.subTest(mode=mode, floating=floating):
                self.assertEqual(self.sway(0, f"floating {mode}"), [{"success": True}])
                self.wait_for(lambda: self.windows("floating") == {"a": False, "b": floating})
        self.assertFalse(self.sway(0, "floating maybe")[0]["success"])

    def test_sway_move_to_output(self) -> None:
        self.open_two()
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("workspaces")) == 2)
        places = {o["name"]: o["rect"]["x"] for o in self.query("outputs")}
        left, right = sorted(places, key=lambda name: places[name])

        def is_on(name: str) -> bool:
            window = self.query("active-window")
            return window["title"] == "b" and window["outputs"] == [name]

        there, back = ("right", "left") if left == "HEADLESS-1" else ("left", "right")
        for command, output in (
            (f"move container to output {there}", "virt-1"), (f"move window to output {back}", "HEADLESS-1"),
            ("move output virt-1", "virt-1"), ("move container to output virt-1", "virt-1"), ("move to output HEADLESS-1", "HEADLESS-1"),
        ):
            with self.subTest(command=command):
                self.assertEqual(self.sway(0, command), [{"success": True}])
                self.wait_for(lambda: is_on(output))
        for command in (f"move container to output {back}", "move container to output up", "move container to output nothing",
                        "move workspace to output left", "move left", "move container to workspace 2"):
            with self.subTest(command=command):
                self.assertFalse(self.sway(0, command)[0]["success"])
        self.assertTrue(is_on("HEADLESS-1"))

    def test_shell_socket(self) -> None:
        sock = self.connect()
        lines = sock.makefile()
        self.assertEqual(self.receive(lines, "state")["windows"], [])
        self.open_window("a", "ff0000")
        while [w["title"] for w in self.receive(lines, "state")["windows"]] != ["a"]:
            pass
        sock.sendall(b'garbage\n{"cmd": "current-window-title"}\n{"cmd": "emit", "arg": "hello"}\n')
        self.assertEqual(self.receive(lines, "result")["msg"], "a")
        self.assertEqual(self.receive(lines, "event")["name"], "hello")

    def test_outputs(self) -> None:
        self.open_two()
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("workspaces")) == 2)
        self.ctl("change_focused_view_workspace", "1")
        self.wait_for(lambda: sorted(len(w["windows"]) for w in self.query("workspaces")) == [1, 1])
        self.ctl("close-virtual-output", "virt-1")
        self.wait_for(lambda: [sorted(w["windows"]) for w in self.query("workspaces")] == [[1, 2]])

    def test_output_names(self) -> None:
        output, = json.loads(self.eval("outputs"))
        self.assertEqual((output["name"], output["description"]), ("HEADLESS-1", "Unknown Unknown Unknown"))

        def mode_with(*outputs) -> str:
            self.eval("set", {"outputs": outputs})
            mode = self.query("outputs")[0]["current_mode"]
            return f"{mode['width']}x{mode['height']}@{mode['refresh']}"

        named = {"name": output["description"], "mode": "800x600@59.94Hz"}
        self.assertEqual(mode_with(named), "800x600@59940")
        self.assertEqual(mode_with({"name": "*", "mode": "640x480@60"}, named), "800x600@59940")
        self.assertEqual(mode_with(named, {"name": "HEADLESS-1", "mode": "640x480@60"}), "640x480@60000")
        self.assertEqual(mode_with(named, {"name": "DP-7", "mode": "640x480@60"}), "800x600@59940")

        self.ctl("output", output["description"], "scale", "2")
        after, = self.query("outputs")
        self.assertEqual((after["scale"], after["current_mode"]["width"]), (2.0, 800))
        self.assertEqual(mode_with(named | {"mode": "nonsense"}), "1920x1280@0")

    def picture(self) -> tuple[int, int, bytes]:
        path = os.path.join(self.runtime.name, "picture")
        width, height = map(int, self.client("capture-output", path).split()[0].split("x"))
        with open(path, "rb") as file:
            return width, height, file.read()

    def looks_like(self, expected: bytes) -> bool:
        return max(abs(a - b) for a, b in zip(self.picture()[2], expected)) <= 2

    def still_picture(self) -> bytes:
        before, data = b"", self.picture()[2]
        while data != before:
            time.sleep(.2)
            before, data = data, self.picture()[2]
        return data

    @unittest.skipIf(os.environ.get("WLR_RENDERER") == "pixman", "needs shaders")
    def test_kept_blur(self) -> None:
        self.configure(CONFIG | {"view": {"rules": {"opacity": .5, "blur": {"radius": 5, "passes": 3}}}, "background": {"path": False}})
        self.ctl("update-config")
        self.spawn("pattern", "a")
        self.wait_for(lambda: "a" in self.rects())
        self.open_window("b", "00ff00")
        ids = {w["title"]: str(w["id"]) for w in self.query("windows")}
        wallpaper = None
        for change in ("nothing", "float", "below", "move", "wallpaper", "no wallpaper"):
            with self.subTest(change):
                match change:
                    case "float":
                        self.ctl("toggle_focused_view_floating")
                    case "below":
                        self.ctl("focus_view", ids["a"])
                    case "move":
                        self.ctl("move_focused_view", "1", "0")
                    case "wallpaper":
                        wallpaper = self.spawn("wallpaper", "ff0000")
                    case "no wallpaper":
                        wallpaper.terminate()
                time.sleep(.5)
                kept = self.still_picture()
                self.ctl("output", "HEADLESS-1", "power", "off")
                self.ctl("output", "HEADLESS-1", "power", "on")
                computed = self.still_picture()
                self.assertLessEqual(max(abs(x - y) for x, y in zip(kept, computed)), 2)

    def in_rounded_box(self, x: int, y: int, scale: float) -> bool:
        """The one of 'client glass', 20 is its radius"""
        x, y = (x + .499) / scale - 300, (y + .499) / scale - 200  # Edges in the middle of a pixel are rounded up
        if not (0 <= x < 600 and 0 <= y < 400):
            return False
        x, y = max(20 - int(min(x, 599 - int(x))), 0), max(20 - int(min(y, 399 - int(y))), 0)
        return not x or not y or x * x + y * y <= 400

    @unittest.skipIf(os.environ.get("WLR_RENDERER") == "pixman", "needs shaders")
    def test_background_effect(self) -> None:
        self.configure(CONFIG | {"background": {"path": False}, "view": {"shadow": {"enabled": False}}})
        self.ctl("update-config")
        self.spawn("pattern", "a")
        self.wait_for(lambda: "a" in self.rects())
        self.ctl("basic_scale", "-1")
        self.wait_for(lambda: self.rects()["a"][2] == 1908)
        for scale in (1, 1.5):
            with self.subTest(scale=scale):
                self.ctl("output", "HEADLESS-1", "scale", str(scale))
                time.sleep(.5)
                plain = self.still_picture()
                glass = subprocess.Popen([CLIENT, "glass"], env=self.env, stdout=subprocess.PIPE, text=True)
                self.children.append(glass)
                self.addCleanup(glass.stdout.close)
                self.assertEqual(glass.stdout.readline(), "capabilities 1\n")
                self.wait_for(lambda: self.picture()[2] != plain)
                blurred = self.still_picture()
                inside = changed = 0
                for at in range(0, len(plain), 4):
                    if self.in_rounded_box(at // 4 % 1920, at // 7680, scale):
                        inside += 1
                        changed += plain[at:at + 4] != blurred[at:at + 4]
                    elif plain[at:at + 4] != blurred[at:at + 4]:
                        self.assertLessEqual(max(abs(a - b) for a, b in zip(plain[at:at + 4], blurred[at:at + 4])), 2)
                self.assertGreater(changed, .99 * inside)

                self.ctl("output", "HEADLESS-1", "power", "off")
                self.ctl("output", "HEADLESS-1", "power", "on")
                self.assertLessEqual(max(abs(a - b) for a, b in zip(self.still_picture(), blurred)), 2)

                for expected in (plain, blurred, plain):
                    glass.send_signal(signal.SIGUSR1)
                    self.wait_for(lambda: self.looks_like(expected))
                glass.terminate()

    @unittest.skipIf(os.environ.get("WLR_RENDERER") == "pixman", "needs shaders")
    def test_background_effect_turned_off(self) -> None:
        self.configure(CONFIG | {"view": {"corner_radius": 0, "shadow": {"enabled": False}}, "focus": {"enabled": False}})
        self.ctl("update-config")
        self.spawn("pattern", "a")
        self.wait_for(self.pattern_sizes)
        plain = self.still_picture()
        glass = subprocess.Popen([CLIENT, "glass"], env=self.env, stdout=subprocess.PIPE, text=True)
        self.children.append(glass)
        self.addCleanup(glass.stdout.close)
        self.assertEqual(glass.stdout.readline(), "capabilities 1\n")
        self.wait_for(lambda: self.picture()[2] != plain)
        self.eval("set", {"wm": {"blur": {"radius": 0}}})
        self.assertEqual(glass.stdout.readline(), "capabilities 0\n")
        self.wait_for(lambda: self.looks_like(plain))

    def pattern_sizes(self, turns: int = 0) -> list[tuple[int, int]]:
        """Of the parts of the picture which are those of a client drawing the pattern, unchanged"""
        width, height, data = self.picture()
        pixels = memoryview(data).cast("I")
        lines = [pixels[y * width:(y + 1) * width].tolist() for y in range(height)]
        for _ in range(turns):
            lines = list(zip(*lines[::-1]))
        width, height = len(lines[0]), len(lines)
        data = b"".join(struct.pack(f"{width}I", *line) for line in lines)
        data = b"".join(data[i:i + 3] for i in range(0, len(data), 4))
        row = lambda y, n: b"".join(bytes(((x ^ y ^ (x >> 8) * 29 ^ (y >> 8) * 53) & 255, 151 * y & 255, 73 * x & 255)) for x in range(n))
        first = row(0, width)
        sizes, at = [], data.find(first[:48])
        while at >= 0:
            x, y = at // 3 % width, at // 3 // width
            line = data[at:(y + 1) * width * 3]
            columns = next((n for n in range(width - x) if line[3 * n:3 * n + 3] != first[3 * n:3 * n + 3]), width - x)
            rows = 0
            while y + rows < height and data[at + rows * width * 3:][:3 * columns] == row(rows, columns):
                rows += 1
            sizes.append((columns, rows))
            at = data.find(first[:48], at + 1)
        return sizes

    def test_exact_pixels(self) -> None:
        self.configure(CONFIG | {"view": {"corner_radius": 0, "shadow": {"enabled": False}}, "focus": {"enabled": False}})
        self.ctl("update-config")
        for title in "ab":
            self.spawn("pattern", title)
            self.wait_for(lambda: title in self.rects())
        for scale, transform, turns in ((1, "normal", 0), (1.25, "normal", 0), (1.5, "90", 1), (1.75, "normal", 0), (1.8, "normal", 0), (2, "normal", 0), (1, "270", 3)):
            with self.subTest(scale=scale, transform=transform):
                self.ctl("output", "HEADLESS-1", "scale", str(scale), "transform", transform)
                width, height = (int(length / scale) for length in ((1280, 1920) if turns else (1920, 1280)))
                size = round(round(width / 2 - 12) * scale), round(round(height / 2 - 12) * scale)
                self.wait_for(lambda: self.pattern_sizes(turns) == [size, size])

    def test_exact_pixels_beyond_windows(self) -> None:
        """Whatever else a client displays is told the scale as well, also if it changes meanwhile"""
        self.configure(CONFIG | {"view": {"corner_radius": 0, "shadow": {"enabled": False}}, "focus": {"enabled": False}})
        self.ctl("update-config")
        self.spawn("compose", "a")
        for scale in (1, 1.5, 2):
            with self.subTest(popup=scale):
                self.ctl("output", "HEADLESS-1", "scale", str(scale))
                self.wait_for(lambda: self.pattern_sizes() == [(200 * scale, 100 * scale)])
        self.ctl("window", "title:a", "close")
        lock = self.spawn("lock-pattern")
        for scale in (2, 1.5, 1):
            with self.subTest(lock=scale):
                self.ctl("output", "HEADLESS-1", "scale", str(scale))
                self.wait_for(lambda: self.pattern_sizes() == [(1920, 1280)])
        lock.terminate()

    def test_drag_icon(self) -> None:
        self.configure(CONFIG | {"view": {"corner_radius": 0, "shadow": {"enabled": False}}, "focus": {"enabled": False}, "background": {"path": False}})
        self.ctl("update-config")
        path = os.path.join(self.runtime.name, "icons")
        with open(path, "w") as output:
            self.children.append(subprocess.Popen([CLIENT, "drag", "a"], env=self.env, stdout=output, stderr=self.log))
        self.wait_for(lambda: "a" in self.rects())
        for scale in (1, 1.5, 2):
            with self.subTest(scale=scale):
                self.ctl("output", "HEADLESS-1", "scale", str(scale))
                time.sleep(.5)
                x, y = (int(length / scale) // 2 for length in (1920, 1280))
                self.ctl("window", "app:newm-test", "press", "100", "100")
                self.ctl("cursor", str(x), str(y))
                wanted = tuple(round(length * scale) for length in (x - 10, y - 5, 40, 20))
                self.wait_for(lambda: self.lit_box() == wanted)
                self.assertEqual(Path(path).read_text().splitlines()[-1], f"icon {scale:g}")
                self.ctl("window", "app:newm-test", "release", "100", "100")
                self.wait_for(lambda: self.lit_box() is None)

    def lit_box(self) -> tuple[int, int, int, int] | None:
        """Around everything which is not black"""
        width, height, data = self.picture()
        lines = [data[y * width * 4:(y + 1) * width * 4] for y in range(height)]
        black = lines[0][:4] * width
        rows = [y for y in range(height) if lines[y] != black]
        if not rows:
            return None
        columns = [x for x in range(width) if any(lines[y][x * 4:x * 4 + 4] != black[:4] for y in (rows[0], rows[-1]))]
        return columns[0], rows[0], columns[-1] - columns[0] + 1, rows[-1] - rows[0] + 1

    def show_positions(self, width: int, height: int) -> None:
        """A background whose pixels tell their position, four at a time have the same one"""
        path = os.path.join(self.runtime.name, "positions.png")
        rows = b"".join((b"\0" + b"".join(bytes((x & 255, y & 255, x >> 8 | y >> 8 << 4)) * 2 for x in range(width))) * 2 for y in range(height))
        chunk = lambda kind, data: struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
        with open(path, "wb") as picture:
            picture.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 2 * width, 2 * height, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))
        self.configure(CONFIG | {"corner_radius": 0, "background": {"path": path, "depth": 1, "transition_time": 0}})
        self.ctl("update-config")

    def position_offsets(self) -> set[tuple[int, int]]:
        width, height, data = self.picture()
        return {(r + (b % 16) * 256 - x, g + (b // 16) * 256 - y) for y in range(0, height, 7) for x in range(0, width, 7)
                for b, g, r, _ in (data[(y * width + x) * 4:(y * width + x) * 4 + 4],)}

    def test_exact_background(self) -> None:
        """At the usual size, each pixel of the picture is one of the monitor"""
        self.show_positions(2264, 1509)  # 1.179 times the monitor
        self.wait_for(lambda: len(self.position_offsets()) == 1)

    def test_background_of_another_shape(self) -> None:
        """What is never in sight is not kept, the middle of the picture stays the one of the monitor"""
        self.show_positions(2264, 2264)
        self.wait_for(lambda: self.position_offsets() == {(172, 492)})

    def test_supersample(self) -> None:
        self.configure(CONFIG | {"view": {"corner_radius": 0, "shadow": {"enabled": False}}, "focus": {"enabled": False}})
        self.ctl("update-config")
        self.spawn("pattern", "a")
        self.wait_for(lambda: self.pattern_sizes() == [(948, 628)])
        self.eval("set", {"outputs": [{"name": "HEADLESS-1", "supersample": 2}]})
        self.wait_for(lambda: self.pattern_sizes() == [])
        self.assertEqual(self.rects()["a"][2:], (948, 628))
        self.eval("set", {"outputs": [{"name": "HEADLESS-1"}]})
        self.wait_for(lambda: self.pattern_sizes() == [(948, 628)])

    def test_direct_scanout(self) -> None:
        scanned_out = lambda: self.query("outputs")[0]["direct_scanout"]
        self.configure(CONFIG | {"corner_radius": 0})
        self.ctl("update-config")
        self.open_window("below", "0000ff")
        self.spawn("pattern", "a")
        self.wait_for(lambda: "a" in self.rects())
        self.assertFalse(scanned_out())
        self.ctl("toggle_fullscreen")
        self.wait_for(scanned_out)
        self.assertEqual(self.pattern_sizes(), [(1920, 1280)])
        self.ctl("toggle_fullscreen")
        self.wait_for(lambda: not scanned_out())
        time.sleep(.3)
        self.assertEqual(self.client("capture-output"), "1920x1280 000000")

    def test_covered(self) -> None:
        path = os.path.join(self.runtime.name, "frames")
        with open(path, "w") as output:
            self.children.append(subprocess.Popen([CLIENT, "frames", "a"], env=self.env, stdout=output, stderr=self.log))
        self.expect(a=(486, 326, 948, 628))
        self.open_window("b", "00ff00")
        self.ctl("move_to_scratchpad")
        self.wait_for(lambda: self.rects()["a"][:2] == (486, 326))

        def frames(seconds: float) -> int:
            time.sleep(.5)
            before = os.path.getsize(path)
            time.sleep(seconds)
            return (os.path.getsize(path) - before) // len("frame\n")

        def states() -> list[str]:
            with open(path) as lines:
                return [line for line in lines.read().split() if line != "frame"]

        self.assertGreater(frames(.5), 10)
        self.ctl("toggle_scratchpad")
        self.wait_for(lambda: self.rects()["b"] == (384, 192, 1152, 896))
        self.assertEqual(frames(.5), 0)
        self.assertEqual(states(), [])

        time.sleep(TIMEOUT)
        self.wait_for(lambda: states() == ["suspended"])
        self.assertEqual(self.client("capture", "a"), "948x628 808080")
        self.wait_for(lambda: states() == ["suspended", "resumed"])
        time.sleep(TIMEOUT)
        self.wait_for(lambda: states() == ["suspended", "resumed", "suspended"])
        self.ctl("toggle_scratchpad")
        self.wait_for(lambda: states()[3:] == ["resumed"])
        self.assertGreater(frames(.5), 10)

    def test_dock(self) -> None:
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("workspaces")) == 2)
        docked = {"outputs": [{"name": "HEADLESS-1", "enabled": False}]}
        self.eval("on", "outputs", "print")
        for _ in range(3):
            self.eval("set", docked)
        self.wait_for(lambda: [o["name"] for o in json.loads(self.eval("outputs"))] == ["virt-1"])
        time.sleep(.1)
        self.assertEqual(len(self.printed("on")), 1, "Setting the same again changes nothing")
        self.ctl("close-virtual-output", "virt-1")
        self.wait_for(lambda: [o["name"] for o in json.loads(self.eval("outputs"))] == ["HEADLESS-1"])

    def test_fullscreen_event(self) -> None:
        self.open_two()
        self.eval("on", "fullscreen", "print")
        for _ in range(2):
            self.ctl("toggle_fullscreen")
            time.sleep(.3)
        self.wait_for(lambda: self.printed("on") == [[True], [False]])

    def eval(self, *words) -> str:
        return self.ctl("-p", "eval", json.dumps(words)).stdout.strip()

    def printed(self, name: str) -> list:
        self.log.flush()
        with open(self.log.name) as log:
            lines = [json.loads(line.removeprefix("PRINT ")) for line in log if line.startswith("PRINT ") and line.endswith("\n")]
        return [line[1:] for line in lines if line[0] == name]

    def test_events(self) -> None:
        self.configure(CONFIG | {"log": ["window_open", "window_focus", "window_close", "outputs", "lock"]})
        self.ctl("update-config")
        self.open_two()
        self.wait_for(lambda: [w["title"] for w, in self.printed("window_open")] == ["a", "b"])
        self.wait_for(lambda: [w["title"] for w, in self.printed("window_focus")] == ["a", "b"])
        self.ctl("window", "title:b", "close")
        self.wait_for(lambda: [(w["title"], w["app_id"], w["i"]) for w, in self.printed("window_close")] == [("b", "newm-test", 1)])
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: self.printed("outputs"))
        self.assertEqual(len(json.loads(self.eval("outputs"))), 2)

        self.configure(CONFIG | {"log": ["nonsense"]})
        self.assertEqual(self.ctl("update-config", check=False).returncode, 1)
        self.open_window("c", "0000ff")
        self.wait_for(lambda: len(self.printed("window_open")) == 3)
        self.configure(CONFIG)
        self.ctl("update-config")
        self.open_window("d", "0000ff")
        self.wait_for(lambda: self.focused() == "d")
        self.assertEqual(len(self.printed("window_open")), 3)

    def test_timers(self) -> None:
        self.eval("after", .05, "print")
        self.wait_for(lambda: self.printed("after") == [[]])
        timer = int(self.eval("every", .02, "print"))
        self.wait_for(lambda: len(self.printed("every")) > 3)
        self.assertEqual(self.eval("cancel", timer), "true")
        n = len(self.printed("every"))
        time.sleep(.1)
        self.assertEqual((len(self.printed("every")), len(self.printed("after"))), (n, 1))
        self.assertEqual(self.eval("cancel", timer), "false")
        self.eval("every", .02, "print")
        self.ctl("update-config")
        n = len(self.printed("every"))
        time.sleep(.1)
        self.assertEqual(len(self.printed("every")), n)

    def test_exec(self) -> None:
        self.eval("exec", "seq 50000; sleep 5 & exit 3", "print")
        self.wait_for(lambda: self.printed("exec"))
        (output, status), = self.printed("exec")
        self.assertEqual((len(output.split()), status), (50000, 3))
        self.eval("exec", "sleep 5", "print")

    def test_huge_pages(self) -> None:
        """Without them itself, whereas the programs it starts are not to be affected"""
        status = lambda path: re.search(r"THP_enabled:\s*(\d)", Path(path).read_text())[1]
        self.assertEqual(status(f"/proc/{self.host.pid}/status"), "0")
        self.eval("exec", "grep THP_enabled /proc/self/status", "print")
        self.wait_for(lambda: self.printed("exec"))
        self.assertEqual(self.printed("exec")[0][0].split(), ["THP_enabled:", "1"])
        panel, told = (Path(self.runtime.name) / name for name in ("panel", "told"))
        panel.write_text(f"#!/bin/sh\ngrep THP_enabled /proc/self/status > {told}.new && mv {told}.new {told}\nexec sleep 60\n")
        panel.chmod(0o700)
        self.configure(CONFIG | {"panels": CONFIG["panels"] | {"launcher": {"cmd": str(panel)}}})
        self.ctl("update-config")
        self.wait_for(told.exists)
        self.assertEqual(status(told), "1")
        self.assertEqual(status(f"/proc/{self.host.pid}/status"), "0")

    def test_set(self) -> None:
        self.open_two()
        self.eval("set", {"view": {"padding": 20}})
        self.expect(a=(20, 340, 920, 600), b=(980, 340, 920, 600))
        self.eval("set", {"view": {"corner_radius": 0}, "wm": {"natural_scroll": False}})
        self.expect(a=(20, 340, 920, 600), b=(980, 340, 920, 600))
        self.ctl("update-config")
        self.expect(a=(6, 326, 948, 628), b=(966, 326, 948, 628))

    def test_arrange(self) -> None:
        self.open_two()
        a, b = sorted(json.loads(self.eval("views")), key=lambda w: w["title"])
        self.assertEqual((a["i"], a["j"], a["w"], a["h"], b["i"]), (0, 0, 1, 1, 1))
        self.eval("arrange", [a | {"h": 2}, b | {"i": 1, "j": 1}, {"id": 77, "i": 3}, "nonsense"])
        self.expect(a=(6, 6, 948, 1268), b=(966, 646, 948, 628))
        self.eval("arrange", [{"id": b["id"], "tiled": False, "w": 400, "h": 300}])
        self.wait_for(lambda: self.rects()["b"][2:] == (400, 300))
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(json.loads(self.eval("workspaces"))) == 2)
        self.eval("arrange", [{"id": a["id"], "workspace": 1}])
        self.wait_for(lambda: sorted(w["windows"] for w in self.query("workspaces")) == [[1], [2]])

    def test_popup(self) -> None:
        window = self.spawn("popup", "a", "ff0000")
        self.expect(a=(486, 326, 948, 628))
        self.ctl("toggle_fullscreen")
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 0000ff")
        window.send_signal(signal.SIGUSR1)
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 ff0000")
        self.ctl("window", "title:a", "close")

    def test_background(self) -> None:
        cover = self.spawn("wallpaper", "00ff00")
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 00ff00")
        picture = os.path.join(self.runtime.name, "green.png")
        self.ctl("screenshot", picture)
        cover.terminate()
        self.wait_for(lambda: self.client("capture-output") != "1920x1280 00ff00")

        self.configure(CONFIG | {"background": {"path": picture}})
        self.ctl("update-config")
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 00ff00")
        self.ctl("open-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("outputs")) == 2)
        self.ctl("close-virtual-output", "virt-1")
        self.wait_for(lambda: len(self.query("outputs")) == 1)
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 00ff00")

        self.configure(CONFIG | {"background": {"path": picture + ".missing"}})
        self.ctl("update-config")
        self.wait_for(lambda: self.client("capture-output") == "1920x1280 000000")

    def test_change_background(self) -> None:
        pictures = {}
        for color in ("ff0000", "0000ff"):
            cover = self.spawn("wallpaper", color)
            self.wait_for(lambda: self.client("capture-output") == f"1920x1280 {color}")
            pictures[color] = os.path.join(self.runtime.name, f"{color}.png")
            self.ctl("screenshot", pictures[color])
            cover.terminate()
            self.wait_for(lambda: self.client("capture-output") != f"1920x1280 {color}")

        def change(path: str, **options) -> None:
            self.eval("set", {"background": {"path": path, "transition_time": .3, **options}})

        def color() -> str:
            return self.client("capture-output").split()[1]

        change(pictures["ff0000"], anim=False)
        self.wait_for(lambda: color() == "ff0000")
        change(pictures["0000ff"], transition_time=2)
        mixed = []
        self.wait_for(lambda: mixed.append(color()) or mixed[-1] == "0000ff")
        self.assertTrue(any(c[:2] not in ("00", "ff") and c[4:] not in ("00", "ff") for c in mixed), mixed)
        self.assertNotIn("000000", mixed)

        # The last one wins, and one which cannot be loaded changes nothing
        for path in ("ff0000", "0000ff", "ff0000"):
            change(pictures[path], transition="grow")
        self.wait_for(lambda: color() == "ff0000")
        broken = os.path.join(self.runtime.name, "broken.png")
        with open(broken, "w") as file:
            file.write("nothing")
        change(broken)
        time.sleep(.5)
        self.assertEqual(color(), "ff0000")

    def panel(self, name: str) -> int:
        pid, terminal = pty.fork()
        if pid == 0:
            os.execve(PANEL, [PANEL, name], self.env | {"NEWM_SOCKET": os.path.join(self.runtime.name, f"newm-{self.host.pid}.sock")})
        self.addCleanup(os.waitpid, pid, 0)
        self.addCleanup(os.close, terminal)
        return terminal

    def read_until(self, terminal: int, text: str) -> None:
        screen = ""
        while text not in screen:
            self.assertTrue(select.select([terminal], [], [], TIMEOUT)[0], screen)
            screen += os.read(terminal, 4096).decode(errors="replace")

    def test_panels(self) -> None:
        launcher = self.panel("launcher")
        self.read_until(launcher, "Files")
        os.write(launcher, b"term")
        self.read_until(launcher, "+ Terminal")

        lock = self.panel("lock")
        time.sleep(.2)
        self.ctl("lock")
        self.read_until(lock, "Password?")
        os.write(lock, b"abc")
        self.read_until(lock, "***")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[5:]])
