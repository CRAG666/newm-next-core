# newm-next-core

newm-next, a Wayland compositor which arranges windows on an endless wall, as two C libraries built on top of [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots) 0.20.3 (submodule). They are not tied to any programming language:

- `newm-core`: The compositor. Calls back through `struct wm` (see `include/wm/wm.h`), `tests/host.c` is the smallest user.
- `newm`: The window manager on top of it: layout, animations, gestures, keys, panels, lock, configuration. See `include/newm/newm.h`.

A frontend only turns a configuration file into a `struct newm_value` and calls `newm_main`. There are [newm-next-py](https://github.com/CRAG666/newm-next-py) and [newm-next-lua](https://github.com/CRAG666/newm-next-lua), use the `install.sh` of one of them to install newm. `tests/newm_host.c` is a frontend for JSON.

| | |
|---|---|
| ![Desktop with awww as wallpaper and widgets made with Quickshell](./doc/images/desktop.jpg) | ![Tiled windows](./doc/images/windows.jpg) |
| ![Overview of the wall with two blocks of windows](./doc/images/blocks.jpg) | ![Switching windows with a launcher made with Quickshell](./doc/images/window-switcher.jpg) |

## Build

Needs meson (>= 1.3), ninja, a C compiler, python (generates the shaders), json-c, cairo, libpng, gdk-pixbuf, pam, libsystemd and the [dependencies of wlroots](https://gitlab.freedesktop.org/wlroots/wlroots/-/blob/0.20.3/README.md#building), including EGL, GLESv2, libinput, libseat, hwdata, libdisplay-info and xwayland.

```
git submodule update --init
meson setup build
ninja -C build
meson test -C build
```

The tests run without a display.

## newmctl

Queries and controls a running newm, `newmctl --help` lists everything, `newmctl window --help` what there is to know about a single command:

```
newmctl outputs                                      # also: newmctl -t get_outputs
newmctl -j windows | jq '.[].title'
newmctl output eDP-1 mode 1920x1080@60 scale 1.5     # until the configuration is reloaded
newmctl window app:firefox focus
newmctl --batch 'output eDP-1 power off ; lock'
newmctl -m subscribe window workspace
```

Programs made for sway work as well (`swaymsg`, `Quickshell.I3`, waybar), see [components](./doc/components.md#programs-made-for-sway).

It prints text on a terminal and JSON otherwise. The protocol of the socket is described in `include/wm/wm_ipc.h`.

`newm-panel lock` and `newm-panel launcher` are the lock screen and the launcher for a terminal, used if there is no desktop shell.

## Documentation

- [Configuration](./doc/config.md), [actions](./doc/actions.md) and [scripting](./doc/scripting.md)
- [Blocks](./doc/blocks.md), [look and feel](./doc/look_and_feel.md), [tips and tricks](./doc/tips_and_tricks.md)
- [Components of your own](./doc/components.md): lock screen, launcher, bar, Quickshell
- [Agents](./doc/agents.md): let Claude Code and others see and use the desktop, or your scripts
- [Environment variables for Wayland](./doc/env_wayland.md), [systemd](./doc/systemd.md)

## Wayland protocols

| For                      | Protocols                                                                                                  |
|--------------------------|------------------------------------------------------------------------------------------------------------|
| Screen sharing, capture  | `ext-image-copy-capture`, `ext-image-capture-source` (outputs and windows), `wlr-screencopy`, `wlr-export-dmabuf` |
| Bars, launchers          | `wlr-layer-shell`, `wlr-foreign-toplevel-management`, `ext-foreign-toplevel-list`                          |
| Lock, idle               | `ext-session-lock`, `idle-inhibit`, `ext-idle-notify`                                                      |
| Outputs                  | `wlr-output-management`, `wlr-output-power-management`, `xdg-output`, `wlr-gamma-control`, `drm-lease`     |
| Input                    | `text-input-v3`, `input-method-v2`, `tablet-v2`, `keyboard-shortcuts-inhibit`, `pointer-constraints`, `relative-pointer`, `pointer-gestures`, `cursor-shape`, `virtual-keyboard`, `wlr-virtual-pointer` |
| Rendering                | `linux-dmabuf`, `viewporter`, `presentation-time`, `fractional-scale`, `single-pixel-buffer`, `alpha-modifier`, `content-type`, `tearing-control`, `ext-background-effect` (blur) |
| Windows                  | `xdg-activation`, `xdg-foreign` v1 and v2, `xdg-decoration`, `kde-server-decoration`                       |
| Clipboard                | `primary-selection`, `ext-data-control`, `wlr-data-control`                                                |
| Sandboxes                | `security-context`, which hides the privileged protocols from sandboxed clients                            |
