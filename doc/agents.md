# Agents

A program can see and use the whole desktop: list the windows, take pictures of them, click, type, start programs and arrange everything. This is made for AI agents, and just as useful for scripts and tests.

## Setup

`newmctl mcp` is a server of the [Model Context Protocol](https://modelcontextprotocol.io) at its standard input and output. It is started by the agent, inside of the session:

| Agent                 |                                                                                   |
|-----------------------|-----------------------------------------------------------------------------------|
| Claude Code           | `claude mcp add --scope user newm -- newmctl mcp`                                 |
| pi (>= 1.11)          | `pi mcp add newm --exposure direct -- newmctl mcp`                                |
| opencode (>= 2.6)     | `opencode mcp add --global newm -- newmctl mcp`                                   |
| Most of the others    | `{"mcpServers": {"newm": {"command": "newmctl", "args": ["mcp"]}}}`               |

It is off until you turn it on, and off again after logging out:

```sh
newmctl mcp toggle                                # or on, off, status. Asks for your password to turn it on
```

The password is verified by newm itself, the same way as to unlock the screen, and newm keeps in mind whether it is on: No file or command turns it on without. For a key binding, run it in a terminal which can ask, e.g. `ghostty -e newmctl mcp toggle`. While it is off there are no tools at all: The agent does not see any, does not know that there is something to turn on, and they do not take a part of its context. Running agents (tested: Claude Code, pi and opencode) get them as soon as you turn it on, and lose them when you turn it off. This is about the MCP server only: The commands [below](#shell) do not depend on it, an agent which may run any command as your user can use them.

The model has to accept images to make use of the pictures. pi and opencode can also call the tools from scripts of the model: This is what pi does without `--exposure direct`, and opencode unless there is `"codemode": false` next to the `command` in its configuration.

It is for what can only be done by looking and clicking: programs without commands or an interface for scripts, sites you are logged in to, and checking what a program you are working on really looks like. Anything else is quicker and more reliable by commands.

| Tool                              |                                                                                  |
|-----------------------------------|----------------------------------------------------------------------------------|
| `windows`                         | What is open, where on the screen and in tiles, and in which block               |
| `overview`                        | Picture of the wall with all windows, and the list                               |
| `screenshot`                      | Of a screen or a window, or a part of it in full resolution                      |
| `open`                            | Open an application of the launcher by its name, possibly with a file or URL. Returns its window as soon as there is one |
| `wait`                            | Until the title of a window, or of a given one, contains a text, or until it has changed and is still again, e.g. a page is loaded |
| `click`, `hover`, `scroll`, `drag`| Coordinates are the pixels of the screenshot: of the screen, or of the window if there is one given. Clicks with keys held, e.g. `ctrl` |
| `type`, `key`                     | Any Unicode text, combinations like `ctrl+shift+t`. Without a window they go to what has the focus, and key bindings like `super+space` work |
| `clipboard`                       | The text which has been copied, and whether that was before the last action       |
| `arrange`                         | Move and resize any number of windows at once                                    |
| `window`                          | Focus, close, fullscreen. Tells if a window stays open because it asks something |
| `state`                           | Screens, workspaces, bars and launchers, key bindings, inputs, whether it is locked |
| `action`                          | Most of the [actions](./actions.md), for any window. None which run commands, e.g. `spawn` |
| `steps`                           | Several of these one after the other in a single call, until one fails            |

Lists and descriptions are told in [TOON](https://github.com/toon-format/spec), where a list of windows is a table: This is less for the agent to read than JSON. Only the envelope of the protocol, and what the agent sends, is JSON. The commands [below](#shell) print JSON as ever.

Models take much longer to think about the next call than the call itself takes. This opens a page, waits for it and reads it at once:

```json
{"steps": [
	{"tool": "key", "window": 1, "keys": ["ctrl+l"]},
	{"tool": "type", "window": 1, "text": "example.com\n"},
	{"tool": "wait", "window": 1, "change": true},
	{"tool": "key", "window": 1, "keys": ["ctrl+a", "ctrl+c"]},
	{"tool": "clipboard"}
]}
```

newm does not know when a page is loaded, only that nothing has moved for 0.4 s after the last action. It waits until `seconds` are over if something never stops, e.g. an advertisement.

Most of them work in two ways: Without a window like a person, i.e. on the picture of the screen and with the keyboard as it is, or with the id of one, wherever that is.

## Shell

```sh
newmctl open google-chrome-stable                 # prints the window
newmctl screenshot page.png app:google-chrome     # or without a window: the screen
newmctl window app:google-chrome key ctrl+l
newmctl window app:google-chrome type "example.org
"
pass show example | head -n1 | tr -d '\n' | newmctl window active type -   # not in the list of processes
newmctl wait "Example Domain" 10
newmctl window app:google-chrome click 300 200
newmctl window active click 300 200 left 1 ctrl   # with a key held
newmctl output eDP-1 click 960 540                # what is to be seen there
newmctl keyboard key super+space                  # as at the real one
newmctl keyboard focus                            # what has it
```

A window is an id, `active`, `app:<app_id>` or `title:<part of the title>`.

## Good to know

- Windows get the input directly. They may be covered or anywhere on the wall, and your pointer stays where it is. Clicking and typing focus the window though, so that you see what happens; there is a single keyboard focus, which you share with the agent.
- `type` and `key` find every character, whatever your keyboard layout is. A window gets the keys directly. Without a window key bindings work as at the keyboard, written as in your configuration, e.g. `L-space` or `L-y r`; `super+space` is the same.
- Input is answered by `Sent`: newm knows that it has arrived, but not whether the program could do what it was told to. It does tell if nothing has changed on the window or screen. `screenshot: true` returns a picture as well.
- What has the keyboard, e.g. a window or an open launcher, is told whenever it is something else than the last time. So models without vision can follow it, too.
- After a key binding this waits for up to half a second until something else has the keyboard, after other keys for an eighth. The enter key in a launcher waits for up to three seconds, until there is the window of what has been started.
- A picture is taken as soon as nothing has changed for a moment, or after 1.5 seconds if there is always something moving, e.g. a video.
- Bars, launchers and notifications are used like windows, with the id `state` has for them.
- Nothing works while the session is locked, except for a picture of the lock screen. An agent using the desktop counts as activity, so it does not get locked meanwhile.
- What you have copied can be read by the agent as well, also a password.
- There is no tool to run a command: Those are up to the shell of the agent, which asks you as you have set it up. **It can still do everything you can do with keyboard and mouse**, e.g. type into an open terminal, and use whatever you are logged in to. Web pages and messages may contain text trying to give it orders. Let the agent ask before it acts, or give it a session or browser profile of its own.
- Only programs of your user can connect. The socket is `$NEWMCTL_SOCKET`, or the only one in `$XDG_RUNTIME_DIR` if that is gone. A sandbox needs access to that socket.

## A desktop only for the agent

Without any screen, e.g. on a server:

```sh
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 start-newm &
newmctl instances                                 # its pid, for newmctl --instance <pid> mcp
```
