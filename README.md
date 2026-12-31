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

Needs meson (>= 1.3), ninja, a C compiler, python (generates the shaders), json-c, cairo, libpng, glib, gdk-pixbuf, pam, libsystemd and the [dependencies of wlroots](https://gitlab.freedesktop.org/wlroots/wlroots/-/blob/0.20.3/README.md#building), including EGL, GLESv2, libinput, libseat, hwdata, libdisplay-info and xwayland.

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

## Resource use

Measured on a ThinkPad P53 (i7-9750H, Quadro T2000 with NVIDIA's driver 620) with newm-next-lua: 1920x1080 at 60 Hz without a real screen, three windows with 88 % opacity, blur, shadows, rounded corners and a border with a gradient.

|                                                | CPU, of one core | GPU busy | Frames per second |
|------------------------------------------------|------------------|----------|-------------------|
| Nothing changes                                | 0.0 %            | 0.0 %    | 0                 |
| Small changes like typing, 30 per second       | 2-3 %            | 0.1 %    | 30                |
| Border which turns all the time (`loop`)       | 3 %              | 0.5 %    | 32                |
| Moving between windows without a break         | 6-7 %            | 2 %      | 55                |
| In and out of the overview without a break     | 12 %             | 17-28 %  | 49                |
| A program redraws its whole window every frame | 17-18 %          | 3 %      | 59                |

| Memory                                    |           |
|-------------------------------------------|-----------|
| Allocated by newm and its libraries       | 14 MB     |
| Not shared with other programs            | 27 MB     |
| RSS, mostly libraries and NVIDIA's driver | 96-144 MB |
| GPU memory                                | 70 MiB    |

| On battery                                                | CPU, of one core | Whole laptop | More than without it |
|-----------------------------------------------------------|------------------|--------------|----------------------|
| Without the newm being measured                           | -                | 14.4 W       | -                    |
| Nothing changes                                           | 0 %              | 14.7 W       | 0.4 W                |
| Border which turns all the time                           | 3 %              | 15.0 W       | 0.4 W                |
| Normal use: typing, another window every 5 s, overview    | 5 %              | 15.1 W       | 0.4 W                |

- The load is so low that the processor stays slow: newm ran at about 0.8 GHz of 4.5 GHz with the border, moving and in the overview. The 3 % of the border are 0.6 % of a core at full speed. The GPU was at 300-360 MHz of 2100 MHz, only with the border at 1575 MHz.
- With a real screen it is a bit more: 0.2 % of a core at rest, 5.5 % with the turning border.
- The memory which is not shared and the one of the GPU are measured at 1920x1280 with a wallpaper behind the wall (`depth`), the other two rows without one. A real session needs more: after 17 hours on a screen of 1920x1080 the release before this one held 49 MB which were not shared and 106-116 MiB of the GPU, where it had 31-34 MB and 80 MiB in this measurement. This release has not been measured in a session that long yet.
- On battery three rounds of 30 s each, in turns, with the desktop of the laptop running as well. The watts are the mean, the difference is the median of the rounds. They range from 0.1 to 0.4 W at rest, 0.2 to 1.1 W with the border and 0.3 to 1.3 W in use, the highest ones in the first round while the consumption was still going up. newm does nothing at rest, so differences of 0.4 W are within the error of the measurement. Showing the picture on a real screen is not included.
- The CPU time is the one of the newm process, the programs are not included. The GPU time is measured with timer queries around each frame.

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
