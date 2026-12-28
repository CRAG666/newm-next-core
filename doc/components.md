# Your own bar, launcher, lock screen, ..

Nothing around the windows is tied to a certain program. For each part there are the same three choices:

| Part                  | From newm (default)                       | Another one                                          | None                              |
|-----------------------|-------------------------------------------|------------------------------------------------------|-----------------------------------|
| Lock screen           | `newm-panel lock` in alacritty            | `panels.lock.action`, or `panels.lock.cmd`           | `panels.lock.cmd = False`         |
| Launcher              | `newm-panel launcher` in alacritty        | `panels.launcher.action`, or `panels.launcher.cmd`   | `panels.launcher.cmd = False`     |
| Bars                  | none, or `panels.top_bar.native`          | `panels.bar.cmd`, or started in `on_startup`         | leave it out                      |
| Volume and brightness | none                                      | any function, see [actions](./actions.md)            | leave it out                      |
| Idle                  | Dim, lock, suspend                        | `swayidle` or the like                               | `energy.idle_times = []`          |
| Suspend               | `systemctl suspend`                       | `energy.suspend_command`                             | `energy.suspend_command = False`  |
| Wallpaper             | The one coming with newm                  | `background.path`, or `awww`, `swaybg` and the like  | `background.path = False`         |

In Lua it is `false` and `{}`. A change takes effect with `newmctl update-config`, which also replaces the program.

`cmd` is a program newm keeps running, and whose window it shows as that part. `action` is a command, or a function getting the layout,
which is run every time and does everything on its own.

## Lock screen

Every program using `ext-session-lock` works, e.g. Quickshell (`WlSessionLock`), `swaylock` or `hyprlock`:

```python
panels = {'lock': {'action': "swaylock"}}
```

`newmctl lock`, `ensure_locked`, being idle and going to sleep run it. While locked only bindings of `XF86` keys work, like volume and
brightness. `newmctl unlock` can not lift such a lock. If the program crashes the session stays locked and the action is run again.
newm delays sleeping until the screen is locked, up to the limit of logind (5 seconds by default).

Without a lock screen, or if its program is not installed, newm refuses to lock, since nobody could unlock it.

The one of newm is still there if it is not configured. Started by hand it is used until newm ends:

```sh
newmctl start-panel lock && newmctl lock
newmctl start-panel bar waybar     # also: launcher, top_bar, bottom_bar
```

## Wallpaper

The one of newm needs no program running. It changes at any time, windows and everything else carry on while the picture is loaded:

```lua
background = { path = os.getenv("HOME") .. "/Pictures/wallpaper.jpg", anim = false, transition = "grow" }
```

```sh
newmctl eval 'newm.set({ background = { path = "/path/to/another.jpg" } })'
```

With `anim = false`, or with a `depth`, the picture is reduced to what the monitor is able to show. Otherwise it keeps its size, as only a part of it
is visible at once: Very large ones take a lot of video memory, and handing them over to the GPU may take a few frames.

`awww`, `swaybg` and everything else drawing on the background layer works as well. Turn off the one of newm, it would be painted below for nothing:

```lua
background = { path = false }
on_startup = function()
    newm.spawn("awww-daemon")
    newm.spawn("sleep .5; awww img ~/Pictures/wallpaper.jpg")
end
```

`background.depth` and `background.anim` are about the one of newm, others stay where they are.

## Quickshell

A desktop shell made with Quickshell can use:

- `PanelWindow` and `WlrLayershell` for bars, notifications, menus
- `WlSessionLock` for the lock screen
- `ToplevelManager` for windows
- `Quickshell.I3` for workspaces and outputs, `I3.dispatch(..)` for commands

With a shell of your own in `~/.config/quickshell`, Python:

```python
panels = {
    'lock': {'action': "~/.config/quickshell/lock.sh"},
    'launcher': {'action': "~/.config/quickshell/spotlight/spotlight.sh"},
}
energy = {'idle_times': []}

def on_startup():
    layout.spawn("quickshell -n -d")
    layout.spawn("swayidle -w")

def key_bindings(instance):
    global layout
    layout = instance
    return [
        ("L-Escape", layout.ensure_locked),
        ("L-space", layout.enter_launcher_overlay),
        ("XF86AudioRaiseVolume", lambda: layout.spawn("~/.config/quickshell/osd/vol up")),
    ]
```

And Lua:

```lua
panels = {
    lock = { action = "~/.config/quickshell/lock.sh" },
    launcher = { action = "~/.config/quickshell/spotlight/spotlight.sh" },
}
energy = { idle_times = {} }

on_startup = function()
    newm.spawn("quickshell -n -d")
    newm.spawn("swayidle -w")
end

key_bindings = {
    { "L-Escape", newm.ensure_locked },
    { "L-space", newm.enter_launcher_overlay },
    { "XF86AudioRaiseVolume", function() newm.spawn("~/.config/quickshell/osd/vol up") end },
}
```

A bar started by `panels.bar.cmd` instead is hidden in fullscreen, see `panels.bar.visible_fullscreen`.

## Programs made for sway

newm understands the protocol of sway and i3 and exports `SWAYSOCK`, `I3SOCK` and `SCROLLSOCK`, so `swaymsg`, `scrollmsg`, `Quickshell.I3`, waybar and scripts work as
far as there is something similar in newm:

- All queries (`get_tree`, `get_workspaces`, `get_outputs`, `get_inputs`, `get_seats`, ..) and the events `workspace`, `output`, `window`, `input`, `shutdown`
- `[con_id=.. app_id=.. title=.. pid=.. class=..] focus`, `kill`, `fullscreen`, or without criteria for the focused window
- `floating toggle|enable|disable` and `move container to output left|right|up|down|<name>` for the focused window
- `mark`, `unmark`, `[con_mark=..]`, `move scratchpad`, `scratchpad show`
- `output <name>|* power|dpms|scale|mode|.. `, `input * xkb_switch_layout next`, `exec`, `reload`, `exit`
- Everything `newmctl` knows

There is one workspace per output, the wall. Bindings, modes and the layouts of sway do not exist, such a command fails.
