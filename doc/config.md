# Configuration

The keys are the same in every language, `focus.gradient.angle` is

```lua
focus = { gradient = { angle = 45 } } -- config.lua, None and False are nil and false
```

```python
focus = {'gradient': {'angle': 45}}  # config.py
```

Whatever is missing has its default value. `newmctl config` shows what is in use, `newmctl update-config` loads the file again.
If that fails the one before stays, and the error is shown. Options can be changed by the configuration itself at any time, see
[scripting](./scripting.md).

### Config: Basic

`outputs` is a list, everything about keyboard, pointer and programs is in `wm`.

| Configuration key                    | Default value | Description                                                                                             |
| ------------------------------------ | ------------- | --------------------------------------------------------------------------------------------------------|
| `outputs`                            |               | List of dictionaries: Output configuration (see next lines)                                             |
| `output.name`                        | `""`          | String: Which one, see [Which output](#which-output)                                                    |
| `output.enabled`                     | `True`        | Bool: Turned off with `False`, unless there is no other one                                             |
| `output.mode`                        |               | String: e.g. `"2560x1440@165Hz"`, the closest rate there is. Instead of the next three                  |
| `output.scale`                       |               | Number: HiDPI scale of output, by default according to the size of its pixels. Sharpest if width and height divided by it are whole numbers, e.g. `1.25`, `1.5` or `2` with 3840x2160 |
| `output.width`                       | `0`           | Integer: Output width (or zero to use preferred)                                                        |
| `output.height`                      | `0`           | Integer: Output height (or zero to use preferred)                                                       |
| `output.mHz`                         | `0`           | Integer: Output refresh rate in milli Hertz (or zero to use preferred)                                  |
| `output.pos_x`                       | `None`        | Integer: Output position x in layout (or None to be placed automatically)                               |
| `output.pos_y`                       | `None`        | Integer: Output position y in layout (or None to be placed automatically)                               |
| `output.anim`                        | `True`        | Bool: Enable or disable most animations on this output (useful for virtual outputs)                     |
| `output.transform`                   | `0`           | Integer: Rotation of the screen (see Config: Transform below this section)                              |
| `output.adaptive_sync`               | `False`       | Bool: Variable refresh rate (FreeSync, G-Sync), if the output is able to                                |
| `output.icc`                         |               | String: Path of a color profile (`.icc`) of this output, needs `wm.renderer_mode` `newm`                |
| `output.supersample`                 | `1`           | Number: Clients draw larger by this factor (up to 4) and are scaled down. `2` is smoother at scale 1, for four times the pixels |
| `output.low_latency`                 | `False`       | Bool: Wait before drawing until shortly before the next refresh. Not with `adaptive_sync`               |
| `output.background.path`             |               | String: Optionally specify wallpaper for this output (overrides `background.path`)                      |
| `output.background.anim`             | `True`        | Bool: Optionally disable movements of the background (overrides `output.anim` and `background.anim`)    |
| `wm`                               |               | Dictionary: see possible keys below                   |
| `wm.enable_xwayland`               | `True`        | Boolean: X11 programs, `Xwayland` is started with the first and ends after the last one                 |
| `wm.xkb_model`                     |               | String: Keyboard model (`xkb`)                                                                          |
| `wm.xkb_layout`                    |               | String: Keyboard layout (`xkb`)                                                                         |
| `wm.xkb_variant`                   |               | String: Keyboard variant (`xkb`)                                                                        |
| `wm.xkb_options`                   |               | String: Keyboard options (`xkb`)                                                                        |
| `wm.repeat_rate`                   | `25`          | Integer: Repetitions per second of a key held down, `0` for none                                        |
| `wm.repeat_delay`                  | `600`         | Integer: Milliseconds until they start                                                                  |
| `wm.xcursor_theme`                 |               | String: `XCursor` theme (if not set, read from; if set, exported to `XCURSOR_THEME`)                    |
| `wm.xcursor_size`                  | `24`          | Integer: `XCursor` size (if not set, read from; if set, exported to `XCURSOR_SIZE`)                     |
| `wm.tap_to_click`                  | `True`        | Boolean: On touchpads use tap for click enter                                                           |
| `wm.natural_scroll`                  | `True`        | Boolean: On touchpads and mice use natural scrolling                                                    |
| `wm.touchpad`                        |               | Dictionary: Settings just for touchpads, see [Mouse and touchpad](#mouse-and-touchpad)                  |
| `wm.mouse`                           |               | Dictionary: The same for everything else moving the pointer                                             |
| `wm.hide_cursor_while_typing`        | `False`       | Boolean: Hide the cursor when a key is pressed until it is moved                                        |
| `wm.focus_follows_mouse`           | `True`        | Boolean: `Focus` window upon mouse enter                                                                |
| `wm.constrain_popups_to_toplevel` | `False`       | Boolean: Try to keep popups contrained within their window                                              |
| `wm.encourage_csd`                 | `True`        | Boolean: Encourage clients to show client-side-decorations (see `wlr_server_decoration_manager`)        |
| `wm.debug`                         | `False`       | Boolean: Loglevel debug plus output debug information to stdout on every F1 press                       |
| `wm.texture_shaders`               | `basic`       | String: Shaders to use for texture rendering (see `src/wm/shaders/texture`)                             |
| `wm.renderer_mode`                 | `newm`        | String: Renderer mode, `newm` (the one of newm, needed for blur), `wlr` (the one of wlroots) |

### Which output

`name` is one of

- the connector, `"eDP-1"`,
- manufacturer, model and serial number, `"Shenzhen KTC Technology Group H32S17 0x00000001"`: the same monitor wherever it is plugged in. These are the names of sway, `Unknown` stands for what is missing,
- `"*"`, all of them.

The last one of the list which matches counts. `newmctl eval 'newm.outputs()'` (in Lua) or `newmctl outputs` tells the names.

```lua
outputs = {
    { name = "*", scale = 1 },
    { name = "eDP-1", pos_x = 0, pos_y = 0 },
    { name = "Shenzhen KTC Technology Group H32S17 0x00000001", mode = "2560x1440@165Hz", pos_x = 1920, pos_y = 0, adaptive_sync = true },
}
```

```python
outputs = [
    {'name': "Shenzhen KTC Technology Group H32S17 0x00000001", 'mode': "2560x1440@165Hz", 'adaptive_sync': True},
]
```

### Mouse and touchpad

`wm.mouse` and `wm.touchpad` may have `accel_profile` (`"flat"` or `"adaptive"`), `accel_speed` (from `-1` to `1`), `natural_scroll`, `tap_to_click`, `middle_emulation` (both buttons are the middle one) and `disable_while_typing`. What is missing is up to the device, or `wm.natural_scroll` and `wm.tap_to_click`.

```lua
wm = {
    mouse = { accel_profile = "flat", accel_speed = 0 },
    touchpad = { accel_profile = "flat", accel_speed = 0.5, natural_scroll = false },
}
```

### Config: Transform

0 is normal, and 1, 2, 3 is by 90, 180 and 270 degrees. 4 to 7 are the same, but flipped. In Python there are names for them as well:

```python
from newm import TRANSFORM_90, TRANSFORM_FLIPPED_180
```

### Config: General appearance

Some basic appearence and animation related configuration:

| Configuration key               | Default value | Description                                                                                                                                                                        |
| ------------------------------- | ------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `background.path`               |               | String: Path to background image, `False` for none. By default the one coming with newm                                                                                                                   |
| `background.time_scale`         | `0.15`        | Number: Time scale of background movement                                                                                                                                          |
| `background.anim`               | `True`        | Bool: Prevent (`False`) background movement                                                                                                                                        |
| `background.depth`              | `0`           | Number: About `1` to have the wallpaper far away behind the wall, moving along just a little (`0` to disable). `background.anim` does not matter then |
| `background.transition`         | `"fade"`      | String: How a new wallpaper appears, `"fade"` or `"grow"` (a circle out of the center) |
| `background.transition_time`    | `1`           | Number: Duration of it in seconds, `0` for none |
| `blend_time`                    | `1.0`         | Number: Time in seconds to blend in and out (at startup and shutdown)                                                                                                              |
| `anim_time`                     | `.3`          | Number: Timescale of all animations in seconds                                                                                                                                     |
| `anim_curve`                    | `'snappy'`    | Progress of animations: `'snappy'` (picks up speed, then settles after going a tiny bit too far), `'jelly'` (softer, use it with an `anim_time` of about `.5` and `anim_squash`), `'ease-out'`, `'ease-in-out'`, `'linear'`, `'spring'` (goes further and comes back), four numbers as in the `cubic-bezier` of CSS (e.g. `(.2, .9, .3, 1.)`), or a function from 0..1 to 0..1 |
| `anim_squash`                   | `0`           | Number: Squash moving windows by at most this part of their size, e.g. `.06` |
| `camera.enabled`                | `True`        | Bool: Pull back the camera when moving further than one screen |
| `camera.strength`               | `.35`         | Number: How far to pull back, for each additional screen on the way |
| `camera.min_scale`              | `.45`         | Number: Windows do not get any smaller than this meanwhile |
| `camera.slowdown`               | `.25`         | Number: How much more time to take for longer ways |
| `blocks.far`                    | `3`           | Number: Showing at least this many tiles per row, blocks are focused and moved instead of windows, see [Blocks](./blocks.md) |
| `blocks.colors` | 6 colors | List: Colors of new blocks, one after the other. `newmctl color-block '#ff8800'` changes a single one |
| `blocks.width` | `3` | Number: Width of the frame (pixels), `0` for none |
| `blocks.radius` | `16` | Number: Radius of its corners |
| `blocks.fill` | `.75` | Number: Opacity of the area behind the windows in the overview, `0` for none |
| `blocks.tint` | `.45` | Number: How colorful this area is, `0` is black, `1` the color of the frame |
| `blocks.window_scale` | `.82` | Number: Size of the windows within a block seen from afar, leaves some space around them |
| `blocks.gap` | `8` | Number: Space between blocks (pixels) |
| `blocks.inactive` | `.7` | Number: Opacity of blocks other than the focused one |
| `blocks.nearby` | `0` | Number: Opacity of the frames from nearby, by default they are only visible from afar |
| `blocks.label` | `'center'` | String: Position of the name, `'left'`, `'center'` or `'right'` |
| `blocks.font`, `blocks.font_size` | `'Inter'`, `17` | Font of the name |
| `scratchpad.w`, `scratchpad.h` | `.6`, `.7` | Number: Size of windows moved into the [scratchpad](./actions.md#scratchpad), as part of the screen. Floating ones keep theirs |
| `scratchpad.minimize` | `False` | Bool: Windows minimizing themselves go there, otherwise this is ignored |
| `jump.keys` | `'asdfghjkl'` | String: Keys for the labels of [jump](./actions.md#jump), at least two |
| `jump.color` | `'#19CEEBF0'` | Color of the labels, `'#00000000'` for nothing but the text |
| `jump.text_color` | | Color of the text. By default dark or white, whichever is readable on `jump.color` - white with a dark outline if that is transparent |
| `jump.font`, `jump.font_size` | `'Inter'`, `28` | Font of the labels |
| `jump.radius` | | Number: Radius of their corners (pixels), `0` for none. By default they are as round as possible |
| `corner_radius`                 | `18`          | Number: Radius of blacked out corners of display (0 to disable)                                                                                                                    |
| `view.corner_radius`            | `12`          | Number: Corner radius of views (0 to disable)                                                                                                                                      |
| `view.shadow.enabled`           | `True`        | Bool: Shadows below windows (for a single window: `rules` returning `{ 'shadow': False }`) |
| `view.shadow.size`              | `14`          | Number: Extent of the shadow (pixels) |
| `view.shadow.offset`            | `(0, 4)`      | Tuple: Position of the shadow relative to the window (pixels) |
| `view.shadow.color`             | `'#00000090'` | Color of the shadow, `#RRGGBBAA` |
| `view.padding`                  | `6`           | Number: Padding around windows in normal mode (pixels)                                                                                                                             |
| `view.fullscreen_padding`       | `0`           | Number: Padding around windows when they are in fullscreen (pixels)                                                                                                                |
| `interpolation.size_adjustment` | `.5`          | Number: When window size adjustments of windows (slow) happen during gestures and animations, let them take place at the middle (`.5`) or closer to start / end (`.1` / `.9` e.g.) |
| `wm.resize_blend_time`        | `0.15`        | Number: Seconds to blend from the old into the new contents of a window when its size is adjusted during an animation (`0` to switch at once) |
| `wm.blur.radius`              | `5`           | Integer: Blur behind what clients ask for themselves by `ext-background-effect-v1`, e.g. Quickshell's `BackgroundEffect.blurRegion`. `0` for none |
| `wm.blur.passes`              | `3`           | Integer: Each of them doubles its reach, up to `4` |

A very basic server-side decoration implementation is available (unicolor rounded corners border around a view). This will be displayed on views requesting SSDs and floating views.

| Configuration key               | Default value | Description                            |
| ------------------------------- | ------------- | -------------------------------------- |
|`view.ssd.enabled`               |`True`         | Enable SSD drawing                     |
|`view.ssd.color`                 |`'#BEBEBEFF'`  | Color of the border                    |
|`view.ssd.width`                 |`2`            | Width in pixels                        |

Also a border highlight can be displayed around focused windows:

| Configuration key               | Default value | Description                                              |
| ------------------------------- | ------------- | -------------------------------------------------------- |
|`focus.enabled`                  |`True`         | Enable the fous highlight                                |
|`focus.color`                    |`'#19CEEB55'`  | Color of the focus highlight                             |
|`focus.gradient.primary`         |`''`           | Primary color of the gradient for the focus highlight    |
|`focus.gradient.secondary`       |`''`           | Secondary color of the gradient for the focus hightlight | 
|`focus.gradient.angle`           |`0`            | Angle (in deg) that will be applied to the gradient      |
|`focus.gradient.turn`            |`180`          | The gradient turns by this angle (in deg) when the focus changes, `0` to disable |
|`focus.gradient.turn_time`       |`0.8`          | Seconds it takes to do so |
|`focus.gradient.loop`            |`False`        | The gradient turns all the time (it pauses while the screen is off or locked) |
|`focus.gradient.loop_time`       |`6`            | Seconds for a whole turn, below 0 the other way round |
|`focus.reactive`                 |`False`        | The border lights up where the cursor gets close to it, with or without a gradient |
|`focus.reactive_distance`        |`200`          | Pixels from which on it does |
|`focus.reactive_strength`        |`1`            | `0.5` is subtle, `2` a lot |
|`focus.distance`                 |`4`            | Distance to the window                                   |
|`focus.width`                    |`2`            | Width of the border                                      |
|`focus.animate_on_change`        |`False`        | Show an animation when focus changes                     |
|`focus.anim_time`                |`0.3`          | Timescale of this animation                              |

See [living borders](./look_and_feel.md#living-borders) for how `loop` and `reactive` look.

Gradient will be applied only if at least one color (`focus.gradient.primary` or `focus.gradient.secondary`) is applied. If not, the value of `focus.color` will be used.

### Config: Behaviour, keys and gestures

The most important configuration options with regard to behaviour are `mod` and `key_bindings`; see below for them and some more detailed ones.

| Configuration key        | Default value         | Description                                                                                                                                                                                                                                                                                                                               |
| ------------------------ | --------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `key_bindings` | | List of `(keys, function)`, possibly followed by the arguments, e.g. `("L-h", newm.move, -1, 0)`, or a function getting the layout and returning it. See the [actions](./actions.md) and the default configuration |
| `view.send_fullscreen`   | `True`                | Let clients know when they are set to fullscreen (which leads to them adjusting, e.g. YouTube fullscreen)                                                                                                                                                                                                                                 |
| `view.accept_fullscreen` | `True`                | Set a view to fullscreen, if it requests so, setting this to `False` will leave a view in its tile while the view thinks it is in fullscreen mode, which might be desirable                                                                                                                                                               |
| `view.floating_min_size` | `True`                | Try to open floating views in their minimal size instead of their preferred one. This doesn't always work as not all view report minimal size                                                                                                                                                                                             |
| `view.border_ws_switch`  | `10.`                 | Amount of pixels a view, which is currently being moved, has to reach into a new output to be switched over to this new output                                                                                                                                                                                                            |
| `view.rules`             | `lambda view: None`   | Function: Set rules based on a view (e.g. based on `view.app_id`): Return a dict with all rules set (see below for possible rules).                                                                                                                                                                                                       |
| `lock_on_wakeup`         | `True`                | Lock screen after wake up is detected and before going to sleep                                                                                                                                                                                                                                                 |
| `greeter_user`           | `'greeter'`           | Relevant if newm is run as login display manager, username used for `greetd`                                                                                                                                                                                                                                                              |
| `on_startup`             | `lambda: None`        | Function called when the compositor has started, to run something use `spawn`, see [actions](./actions.md)                                                                                                                                                                                                                                     |
| `on_reconfigure`         | `lambda: None`        | Function called when the compositor has reloaded the config                                                                                                                                                                                                                                                                               |
| `synchronous_update` | | Function called about 30 times per second. Costs battery, nothing coming with newm needs it |
| `enable_unlock_command`  | `True`                | Boolean: Enable `newmctl unlock` to unlock the compositor from second tty if lock screen breaks.                                                                                                                                                                                                                                         |
| `energy.idle_callback`   | `lambda event: None`  | Callback called with events `"lock", "idle", "idle-lock", "idle-presuspend", "idle-suspend", "active", "sleep", "wakeup"` to e.g. adjust backlight. Called once for each change           |
| `energy.idle_times`      | `[120, 300, 600]`     | Times to dim, lock and suspend, empty list disables energy management.                                                                                                                                                                                                                                                                    |
| `energy.suspend_command` | `"systemctl suspend"` | Command called to suspend after `idle_times[2]` has passed, `False` for none.                                                                                                                                                                                                                                                                              |

The following rules can be used in `view.rules`:
- `opacity` (e.g. `lambda view: {'opacity': 0.8 }`): Set transparency of view.
- `blur` (e.g. `lambda view: { 'blur': { 'radius': 5, 'passes': 2 }}`): Apply background Kawase blur with radius and passes. It is kept as long as nothing behind the window changes, so what the window itself draws stays cheap. That takes one byte of video memory for each pixel of the window. It takes precedence over what the client asks for, see `wm.blur`.
- `shadow` (e.g. `lambda view: { 'shadow': False }`): No shadow for this window.
- `float`, `float_size` (oprional) and `float_pos` (optional), e.g. `lambda view: { 'float': True, 'float_size': (300, 300), 'float_pos': (0.5, 0.5)}`: Always open certain views floating, possibly supplying size and position. The size is in pixels, or up to `1` a part of the output: `(0.6, 0.6)`.

Gesture bindings can be configured, where the first entry in the tuple describes a modifier (e.g. "L", the gesture will only be detected if Logo is held down meanwhile). The examples below are exhaustive for 1-5 finger gestures which can be used:

| Configuration key                      | Default value                          | Description                                                                       |
| -------------------------------------- | -------------------------------------- | --------------------------------------------------------------------------------- |
|`gesture_bindings.launcher`             |`(None, "swipe-5")`                     | Binding which slides in the launcher panel                                        |
|`gesture_bindings.move_resize`          |`("L", "move-1", "swipe-2")`            | Bindings for moving (second in tuple) and resizing (third in tuple) a view        |
|`gesture_bindings.swipe`                |`(None, "swipe-3")`                     | Binding to swipe between tiles                                                    |
|`gesture_bindings.swipe_to_zoom`        |`(None, "swipe-4")`                     | Binding to zoom in and out                                                        |

Gesture sensitivity and the like are configured by a lot of numeric parameters; these are structured by the different gesture kinds (swipe to move, swipe to zoom, move, resize)
as well as some general ones (`gestures` and `grid`). The best way is to experiment with these and hot-reload the configuration (by default `M-C`). 

| Configuration key              | Default value |
| ------------------------------ | ------------- |
| `gestures.lp_freq`             | `60.`         |
| `gestures.lp_inertia`          | `.8`          |
| `gestures.two_finger_min_dist` | `.1`          |
| `gestures.validate_threshold`  | `.02`         |
| `grid.min_dist`                | `.05`         |
| `grid.throw_ps`                | `[1, 5, 15]`  |
| `grid.time_scale`              | `.3`          |
| `resize.grid_m`                | `3`           |
| `resize.grid_ovr`              | `0.1`         |
| `resize.hyst`                  | `0.2`         |
| `swipe.gesture_factor`         | `4`           |
| `swipe.grid_m`                 | `1`           |
| `swipe.grid_ovr`               | `0.2`         |
| `swipe.lock_dist`              | `0.01`        |
| `swipe_zoom.gesture_factor`    | `4`           |
| `swipe_zoom.grid_m`            | `1`           |
| `swipe_zoom.grid_ovr`          | `0.2`         |
| `swipe_zoom.hyst`              | `0.2`         |
| `move.grid_m`                  | `3`           |
| `move.grid_ovr`                | `0.2`         |
| `move_resize.gesture_factor`   | `2`           |

Configurable actions on keybindings can be any function calls on `layout`. See [actions](./actions.md).

### Config: Gesture providers

Gestures can stem from various sources, most importantly from wlroots and libinput (referred to as *c gestures*), from evdev directly (`gestures.pyevdev`, a historical name), or from any DBus source (see e.g. [newm-hand-gestures](https://github.com/jbuchermn/newm-hand-gestures) for an implementation based on a webcam and you moving your hands in front of the laptop).

The reason for having both is that libinput handles gestures very poorly - e.g. it's not possible to detect the end (finger lifted from touchpad) of gestures. But these are less secure as your user needs access to the device and newm can't rely on seat management.

The following keys configure the providers:

| Configuration key                       | Default value                          | Description                                                                       |
| --------------------------------------- | -------------------------------------- | --------------------------------------------------------------------------------- |
| `gestures.c.enabled`                    |`True`                                  | Enable c gestures                                                                 |
| `gestures.c.scale_px`                   |`800.`                                  | Scaling of c gestures (just experiment with it)                                   |
| `gestures.dbus.enabled`                 |`True`                                  | Allow DBus gestures                                                               |
| `gestures.pyevdev.enabled`              |`False`                                 | Read the touchpad directly (very much encouraged!)                                 |
| `gestures.pyevdev.two_finger_min_dist`  |`.1`                                    | Experiment with this                                                              |
| `gestures.pyevdev.validate_threshold`   |`.02`                                   | Experiment with this                                                              |


### Config: Panels

Panels mean UI elements, or clients with some special behaviour:

- `launcher`: Application launcher, which can be slid in using a gesture
- `lock`: Lock screen
- `top_bar`, `bottom_bar`, `bar`: Bars

These are in general separate apps and can be developed independently of newm; they are started (and restarted, if necessary) by newm and talk to it using a local socket or D-Bus. For the bars, there is a newm-included simple implementation
which can be configured using `panels.top_bar.native` (`panels.bottom_bar.native`). It is, however, not nearly as powerful, as e.g. `waybar`.

By default `newm-panel` is used for the first two, which runs in a terminal. Any other program can take their place, see [components](./components.md).

| Configuration key                       | Default value                            | Description                                                                                     |
| --------------------------------------- | ---------------------------------------- | ----------------------------------------------------------------------------------------------- |
| `panels.launcher.cmd`                   |`"alacritty -e newm-panel launcher"`| Command to start launcher panel, `False` for none. See [components](./components.md)             |
| `panels.lock.cmd`                       |`"alacritty -e newm-panel lock"`    | Command to start lock panel, `False` for none                                                   |
| `panels.lock.action`                    |`None`                                    | Command or function (getting the layout) which locks instead, e.g. `"swaylock"`. See [components](./components.md) |
| `panels.bar.cmd`                        |`None`                                    | Command to start top and bottom bars (e.g. `waybar`)                                            |
| `panels.top_bar.cmd`                    |`None`                                    | Command to start top bar (if not started by `bar` command or native bar in use)                 |
| `panels.bottom_bar.cmd`                 |`None`                                    | Command to start bottom bar (if not started by `bar` command or native bar in use)              |
| `panels.launcher.cwd`                   |`None`                                    | Working directory for corresponding command                                                     |
| `panels.launcher.action`                |`None`                                    | Command or function (getting the layout) used instead of the launcher panel                     |
| `panels.lock.cwd`                       |`None`                                    | Working directory for corresponding command                                                     |
| `panels.top_bar.cwd`                    |`None`                                    | Working directory for corresponding command                                                     |
| `panels.bottom_bar.cwd`                 |`None`                                    | Working directory for corresponding command                                                     |
| `panels.bar.cwd`                        |`None`                                    | Working directory for corresponding command                                                     |
| `panels.bar.namespace`                  |`None`                                    | If set, only layer surfaces with this namespace are the bar, others of the same process are not |
| `panels.launcher.corner_radius`         |`0`                                       | Launcher panel: corner radius (pixel)                                                           |
| `panels.launcher.gesture_factor`        |`200`                                     | Higher number means less movement with 5 fingers is necessary to open launcher panel            |
| `panels.launcher.h`                     |`0.8`                                     | Launcher panel: height (`1.0` is full height)                                                   |
| `panels.launcher.w`                     |`0.8`                                     | Launcher panel: width (`1.0` is full width)                                                     |
| `panels.lock.corner_radius`             |`50`                                      | Lock panel: corner radius (pixel)                                                               |
| `panels.lock.h`                         |`0.6`                                     | Lock panel: height (`1.0` is full height)                                                       |
| `panels.lock.w`                         |`0.7`                                     | Lock panel: width (`1.0` is full width)                                                         |
| `panels.bar.visible_fullscreen`         |`False`                                   | Should the bars be visible in fullscreen mode?                                                  |
| `panels.bar.visible_normal`             |`True`                                    | Should the bars be visible in normal mode (or only if the overview is shown)?                   |
| `panels.top_bar.visible_fullscreen`     |`False`                                   | Analogous to `panels.bar.visible_fullscreen`                                                    |
| `panels.top_bar.visible_normal`         |`True`                                    | Analogous to `panels.bar.visible_normal`                                                        |
| `panels.bottom_bar.visible_fullscreen`  |`False`                                   | Analogous to `panels.bar.visible_fullscreen`                                                    |
| `panels.bottom_bar.visible_normal`      |`True`                                    | Analogous to `panels.bar.visible_normal`                                                        |
| `panels.top_bar.native.enabled`         |`False`                                   | Enable native top bar                                                                           |
| `panels.top_bar.native.font`            |`'Source Code Pro for Powerline'`         | Font for native top bar                                                                         |
| `panels.top_bar.native.font_size`       |`12`                                      | Font size for native top bar                                                                    |
| `panels.top_bar.native.height`          |`20`                                      | Height of native top bar                                                                        |
| `panels.top_bar.native.texts`           |`lambda: ["1", "2", "3"]`                 | Function called each time top bar is rendered producing the text to render                      |
| `panels.bottom_bar.native.enabled`      |`False`                                   | Enable native bottom bar                                                                        |
| `panels.bottom_bar.native.font`         |`'Source Code Pro for Powerline'`         | Font for native bottom bar                                                                      |
| `panels.bottom_bar.native.font_size`    |`12`                                      | Font size for native bottom bar                                                                 |
| `panels.bottom_bar.native.height`       |`20`                                      | Height of native bottom bar                                                                     |
| `panels.bottom_bar.native.texts`        |`lambda: ["4", "5", "6"]`                 | Function called each time bottom bar is rendered producing the text to render                   |

What `newm-panel launcher` offers:

| Configuration key    | Default value | Description                                                     |
| -------------------- | ------------- | --------------------------------------------------------------- |
| `launcher.entries`   |               | Dictionary: Name to command, found by typing a part of the name |
| `launcher.shortcuts` |               | List of `(name, command)`, started by the keys 1, 2, ..         |

In Python they may be in a file of their own as well, `launcher.py` next to `config.py` with `entries` and `shortcuts`.
