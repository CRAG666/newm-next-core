import json
import os
import pty
import re
import select
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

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
