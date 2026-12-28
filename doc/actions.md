# Actions

What a configuration can do, mostly in key bindings. They have the same name everywhere:

| Where        |                                                              |
|--------------|--------------------------------------------------------------|
| Lua          | `newm.move(-1, 0)`                                           |
| Python       | `newm.move(-1, 0)`, or `layout.move(-1, 0)` with the `layout` given to `key_bindings` |
| `newmctl`    | `newmctl move -1 0`                                          |

Most are only possible while newm is running, so not while the configuration is being loaded. Use `on_startup` for that.
Windows are given by their id, or by what `views` and `find_focused_view` return.

## Focus

| Action                                   |                                                                               |
|------------------------------------------|-------------------------------------------------------------------------------|
| `move(di, dj)`                           | Next window in this direction, or next [block](./blocks.md) from afar         |
| `move_in_stack(delta)`                   | Next of the windows on top of each other                                      |
| `move_next_view(delta, only_workspace)`  | Next window, by default of this workspace only                                |
| `go_to_next_block(delta)`                | Next block                                                                    |
| `move_workspace(delta)`                  | Next workspace, i.e. output                                                   |
| `focus_view(window)`                     |                                                                               |

## The focused window

| Action                                   |                                                                               |
|------------------------------------------|-------------------------------------------------------------------------------|
| `move_focused_view(di, dj)`              | Move it, or its block from afar                                               |
| `resize_focused_view(di, dj)`            | Resize it, or merge its block with the next one from afar                     |
| `toggle_focused_view_floating()`         |                                                                               |
| `toggle_fullscreen(on)`                  | Without argument the opposite of what it is                                   |
| `change_focused_view_workspace(delta)`   | To the next output                                                            |
| `swallow_focused_view()`                 | Replace it by the terminal it has been started from                           |
| `close_focused_view()`                   |                                                                               |
| `group_focused_view()`                   | Into a block of its own                                                       |
| `dissolve_focused_block()`               |                                                                               |
| `merge_focused_block(di, dj)`            | With the next one in this direction                                           |
| `name_block(name)`, `color_block(color)` |                                                                               |

## View

| Action                                   |                                                                               |
|------------------------------------------|-------------------------------------------------------------------------------|
| `toggle_overview(only_workspace)`        | All windows                                                                   |
| `basic_scale(delta)`                     | Zoom out (1) or in (-1)                                                       |
| `basic_move(di, dj)`                     | Move around without changing the focus                                        |
| `enter_launcher_overlay()`               | Launcher                                                                      |
| `start_panel(name, cmd)`                 | Start `"lock"`, `"launcher"`, `"bar"`, `"top_bar"` or `"bottom_bar"` whatever is configured, by default that of newm. See [components](./components.md) |

## Events, time and programs

See [scripting](./scripting.md) for what to do with them. All but `exec` are possible while the configuration is being loaded.

| Action                                   |                                                                               |
|------------------------------------------|-------------------------------------------------------------------------------|
| `on(event, function)`                    | Call it whenever this happens, returns a number for `cancel`                  |
| `after(seconds, function)`, `every(seconds, function)` | Call it once, or again and again. Return a number for `cancel`  |
| `cancel(number)`                         |                                                                               |
| `exec(command, function)`                | Run it in a shell and call the function with its output and exit status. In Lua it waits for them without a function |
| `sleep(seconds)`                         | Only in Lua                                                                   |

## General

| Action                                   |                                                                               |
|------------------------------------------|-------------------------------------------------------------------------------|
| `spawn(command)`                         | Run it in a shell, without waiting                                            |
| `launch_app(command)`                    | The same, closing the launcher                                                |
| `ensure_locked(anim, dim)`               | Lock the screen, by default with an animation and without dimming             |
| `inhibit_idle(on)`                       | Neither dim, lock nor suspend, until `inhibit_idle(False)`. Also for `swayidle` and the like |
| `set(options)`                           | Change options until the configuration is loaded again, e.g. `newm.set { view = { padding = 0 } }` |
| `arrange(windows)`                       | Move and resize any number of windows at once, see [scripting](./scripting.md#layouts) |
| `update_config()`                        | Load the configuration again                                                  |
| `emit(name, argument)`                   | Tell the desktop shell, returns whether there is one                          |
| `open_virtual_output(name)`, `close_virtual_output(name)` |                                                              |
| `terminate()`                            |                                                                               |

## Information

| Action                                   |                                                                               |
|------------------------------------------|-------------------------------------------------------------------------------|
| `views(workspace)`                       | Windows, each with `id`, `title`, `app_id`, `pid`, `focused`, `tiled`, `workspace`, `block` (its number, the oldest one is 1), `i`, `j`, `w`, `h` (position and size in tiles, size in pixels if floating) |
| `tiles(workspace)`, `floats(workspace)`, `panels(workspace)` |                                                           |
| `find_focused_view()`                    |                                                                               |
| `workspaces()`                           | Each with `id`, `outputs`, `windows`, `active`, `i`, `j`, `size` (the part which is visible), `overview`, `fullscreen` |
| `outputs()`                              | Each with `name`, `description` (see [which output](./config.md#which-output)), `x`, `y`, `width`, `height`, `scale`, `workspace`. None while newm is starting, the event `outputs` follows |
| `get_active_workspace()`                 | Number of the one with the cursor                                             |
| `is_locked()`                            |                                                                               |

## Backlight, volume, on screen display

These need `brightnessctl` and `pactl`, dimming is animated on its own. Both are optional: any other program can be called with `spawn`.

A percentage is shown by `wob`, or by whatever you like: `display` may be a function getting a number from 0 to 1, in Python an object with a method `display` as well (e.g. of a class derived from `newm.helper.BarDisplay`). Without it nothing is shown.

|                                | Lua                                                         | Python (`from newm.helper import ..`)                       |
|--------------------------------|-------------------------------------------------------------|-------------------------------------------------------------|
| Shows a percentage             | `wob = newm.wob("wob")`                                     | `wob = WobRunner("wob")`                                    |
|                                | `wob.display(.5)`                                           | `wob.display(.5)`                                           |
| Backlight, all of it optional  | `light = newm.backlight { args = "", dim_factors = { .5, .33 }, anim_time = .3, display = wob }` | `light = BacklightManager(args="", dim_factors=(.5, .33), anim_time=.3, bar_display=wob)` |
| Brightness from 0 to 1         | `light.get()`, `light.set(.5)`                              | `light.get()`, `light.set(.5)`                              |
| Dim when idle                  | `energy = { idle_callback = light.callback }`               | `energy = {'idle_callback': light.callback}`                |
| Volume of a sink               | `newm.pactl_volume(0, 5, wob)`, `newm.pactl_mute(0, wob)`   | `sink = PaCtl(0, wob)`, `sink.volume_adj(5)`, `sink.mute()` |
| Something else than wob        | `display = function(value) newm.emit("osd", value) end`     | `bar_display=lambda value: layout.emit("osd", value)`       |
