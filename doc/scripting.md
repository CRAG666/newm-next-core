# Scripting

The configuration is a program. It is told what happens, may do something later on, wait for other programs, and change every option and window at any time. Nothing of this costs anything unless it is used.

The examples are in Lua. In Python the same is `newm.on(..)` after `import newm`, with functions instead of waiting. All actions are in [actions](./actions.md).

## Events

```lua
newm.on("window_open", function(window)
    if window.app_id == "mpv" then newm.toggle_fullscreen(true) end
end)
```

| Event                                         | The function is given                                   |
|-----------------------------------------------|---------------------------------------------------------|
| `window_open`, `window_close`, `window_focus` | The window, as in `newm.views()`                        |
| `window_title`                                | The same, its title has changed                         |
| `window_urgent`                               | The same, it wants attention                            |
| `fullscreen`                                  | Whether there is a fullscreen window now                |
| `outputs`                                     | Nothing. A monitor has come or gone, or its size changed |
| `lid`                                         | Whether the lid of the laptop has been closed           |
| `lock`, `unlock`                              | Nothing                                                 |
| `idle`                                        | What `energy.idle_callback` gets, e.g. `"idle"`, `"active"`, `"sleep"`, `"wakeup"` |

There can be any number of functions for each of them.

The panel of a laptop is off as long as a certain monitor is there:

```lua
local desk = "Shenzhen KTC Technology Group H32S17 0x00000001"

local function find_outputs()
    local docked = false
    for _, output in ipairs(newm.outputs()) do
        docked = docked or output.description == desk
    end
    return { { name = desk, mode = "2560x1440@165Hz" }, { name = "eDP-1", enabled = not docked } }
end

outputs = find_outputs()
newm.on("outputs", function() newm.set { outputs = find_outputs() } end)
```

Setting what is set already changes nothing. With `{ name = "eDP-1", enabled = false }` alone it is off with any other monitor.

## Time

```lua
newm.every(1800, function() newm.spawn("notify-send 'Take a break'") end)

local timer = newm.after(5, function() newm.set { focus = { color = "#5cc8c0" } } end)
newm.cancel(timer)
```

`newm.cancel` ends what `on`, `after` and `every` have started. Loading the configuration again ends all of them.

## Waiting

In Lua every function called by newm may wait with `newm.sleep(seconds)`, and with `newm.exec(command)` for a program. Everything else goes on meanwhile, animations as well:

```lua
{ "L-w", function()
    local weather, status = newm.exec("curl -s 'wttr.in?format=3'")
    if status ~= 0 then return end
    newm.exec("notify-send '" .. weather:gsub("[\n']", "") .. "'")
end }
```

With a function as second argument `exec` does not wait, but calls it with the output and the exit status. This is how it works in Python. `io.popen` and `os.execute` wait as well, but nothing moves until they are done.

It is not possible while the file itself is being loaded, and pointless in functions whose result is used, like `view.rules`.

## Options

`newm.set` changes options right now, those not mentioned stay as they are:

```lua
-- Red around everything with root privileges
newm.on("window_focus", function(window)
    local root = window.title:find("^root@") or window.title:find("sudo")
    newm.set { focus = { color = root and "#ff5555" or "#5cc8c0" } }
end)

-- No decoration at all while on battery
newm.every(60, function()
    local file = io.open("/sys/class/power_supply/AC/online")
    if not file then return end
    local plugged = file:read("n") == 1
    file:close()
    if view.shadow.enabled ~= plugged then
        view.shadow.enabled = plugged
        newm.set { view = { shadow = { enabled = plugged } } }
    end
end)
```

Loading the configuration again brings back what is in the file.

## Marks and jumps

Which windows get a mark, and which ones `jump` offers, is up to a few lines:

```lua
local marks = { firefox = "b", nvim = "e", yazi = "f" }

newm.on("window_open", function(window)
    local name = marks[window.app_id]
    if name then newm.mark(name, window) end
end)

-- Only windows of the focused program
local function jump_program()
    local focused, windows = newm.find_focused_view(), {}
    for _, window in ipairs(newm.views()) do
        if focused and window.app_id == focused.app_id then table.insert(windows, window) end
    end
    newm.jump(windows)
end
```

## Layouts

`newm.views()` tells where windows are, `newm.arrange` moves them there. A layout is a function changing `i`, `j` (column and row), `w` and `h` (in tiles):

```lua
local layouts = {
    grid = function(windows)
        local columns = math.ceil(math.sqrt(#windows))
        for n, window in ipairs(windows) do
            window.i, window.j, window.w, window.h = (n - 1) % columns, (n - 1) // columns, 1, 1
        end
    end,
    -- A large one to the left, the others on top of each other
    main = function(windows)
        for n, window in ipairs(windows) do
            window.i, window.j, window.w, window.h = 1, n - 2, 1, 1
        end
        windows[1].i, windows[1].j, windows[1].h = 0, 0, math.max(1, #windows - 1)
    end,
}
local layout

local function arrange()
    local windows = {}
    for _, window in ipairs(newm.views(newm.get_active_workspace())) do
        if window.tiled then table.insert(windows, window) end
    end
    if layout and #windows > 0 then
        layouts[layout](windows)
        newm.arrange(windows)
    end
end

-- Super+y: grid, main, by hand
table.insert(key_bindings, { "L-y", function()
    layout = ({ grid = "main", none = "grid" })[layout or "none"]
    arrange()
end })
newm.on("window_open", arrange)
newm.on("window_close", arrange)
```

A window given to `newm.arrange` needs nothing but its `id`, whatever is missing stays the same. `tiled = false` lets it float, `i` and `j` are its position in tiles then, `w` and `h` its size in pixels. `workspace` moves it to another monitor.

## From outside

`newmctl eval` runs code in the configuration which is in use, for scripts or to try something:

```sh
newmctl eval 'newm.views()'
newmctl eval 'newm.set { view = { padding = 20 } }'
```

It knows the global variables of the file, not those which are `local`.

## In the editor

[newm-next-lua](https://github.com/CRAG666/newm-next-lua) comes with annotations for [lua-language-server](https://luals.github.io): it completes and explains all options and actions, and finds typos. The installer sets it up, otherwise put this into `.luarc.json` next to `config.lua`:

```json
{ "workspace.library": ["/usr/share/newm-lua/types"] }
```
