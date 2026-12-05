<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# External control

This page tells script and tool authors how to control a running Afterglow with `afterglow ctl`, `aglow run` and the control socket.
Other programs can control Afterglow with the command line or the control socket.
They can list panes, send text, create panes, set titles, show notifications and run actions.
They can also run a program over a pane (an [overlay](#overlays)), save a [screenshot](#screenshots) and run the commands of scripts.
The `watch` command writes each event as a JSON line, such as `{"args":[3,"vim"],"event":"titleChanged"}`.
It writes `textChanged` only with `--text-changes`, because a watch in a pane that it watches would feed itself.
[`afterglow mcp`](MCP.md) gives an agent such as Claude Code MCP tools that drive the panes of a mux session of its own.

## The control socket

This command lists the commands of `afterglow ctl`:

```sh
afterglow ctl --help
```

Each Afterglow process listens on a Unix socket that only your user can open.
It uses the [phosphor-ipc](#protocol) protocol, with one JSON object on each line.
The socket has three targets:

| Target | Use |
| --- | --- |
| `control` | The calls and events of external control, while `Control.enabled` is on |
| `commands` | The [commands of scripts](#script-commands), while `Control.enabled` and `Scripts.enabled` are on |
| `launch` | A later launch of Afterglow hands its window to the main process |

Afterglow uses D-Bus only as a client of desktop services, such as notifications, taskbar progress and global shortcuts.
It owns no D-Bus name.

## Which process and pane

Every pane of a window sets `AFTERGLOW_PANE_ID` to its pane ID and `AFTERGLOW_SOCKET` to the socket of its Afterglow process.
In a pane, `afterglow ctl` and `aglow run` send their requests to that process.
Outside Afterglow, `afterglow ctl` and `aglow run` use the socket of the main process on the current Wayland display.

A pane of a [mux session](MUX.md) sets `AFTERGLOW_SOCKET` to the socket of the mux daemon.
Its `AFTERGLOW_SESSION` names the session where the pane started.
There, `afterglow ctl` acts on the session through the daemon.
`afterglow ctl --session NAME` does so from any terminal of this computer (see [control of a session](MUX.md#control-of-a-session)).
It reaches only the daemon of this computer, not the daemon of another host.
The daemon passes a client of the `commands` target, such as `aglow run`, to the window that shows the session.
See [script commands in a session pane](MUX.md#script-commands-in-a-session-pane).
Without such a window, the request fails with `CALL_FAILED`.

| Process | Socket |
| --- | --- |
| The main process: the first to take the display's socket | `$XDG_RUNTIME_DIR/afterglow-DISPLAY.sock` |
| A process started with `-o`, `--config` or `--class`, another build, or a launch that cannot reach the main process | `$XDG_RUNTIME_DIR/afterglow-DISPLAY-PID.sock` |

`DISPLAY` is the value of `WAYLAND_DISPLAY`, or `wayland-0` when it is not set.
A `WAYLAND_DISPLAY` in `$XDG_RUNTIME_DIR` loses that directory first, so both spellings name one socket.
In another absolute `WAYLAND_DISPLAY`, Afterglow removes the first `/`.
Each byte other than a letter, a digit, `-`, `_` and `.` becomes `_`.
`PID` is the process ID.
The socket path has a limit of 107 bytes (see [limits](#limits)).

Outside its panes, `afterglow ctl` and `aglow run` do not find a separate process.
A client reaches it with its socket path, for example `afterglow ctl --socket PATH ls` or `AFTERGLOW_SOCKET=PATH afterglow ctl ls`.
`--socket PATH` names a process, not a pane: the command acts on `--pane N`, else on the focused pane of that process.
It comes before the command, and not with `--session`.
`aglow run` refuses a socket on which a process of another user listens.
`afterglow ctl` does not do this check.

`afterglow ctl` and `aglow run` use the pane ID in `AFTERGLOW_PANE_ID` whenever `AFTERGLOW_SOCKET` is set.
They do not check that the pane belongs to the process of that socket.
In a pane, `AFTERGLOW_PANE_ID` names a pane of the process that runs the pane.
When you set `AFTERGLOW_SOCKET` to another Afterglow in a pane, clear `AFTERGLOW_PANE_ID` or give `--pane`.
If you do not, the command acts on the pane that has the same ID in the other process.
In a session pane, also clear `AFTERGLOW_SESSION`.
While it is set, `afterglow ctl` takes `AFTERGLOW_SOCKET` for the socket of the mux daemon, and the command fails.

```sh
AFTERGLOW_SOCKET=PATH AFTERGLOW_PANE_ID= AFTERGLOW_SESSION= afterglow ctl action new_tab
```

Without `XDG_RUNTIME_DIR`, Afterglow listens on no socket.
Afterglow does not use a relative `XDG_RUNTIME_DIR`.
Each launch then starts its own process, and `afterglow ctl` and `aglow run` stop with an error.
An Afterglow without a socket removes `AFTERGLOW_SOCKET` from its panes.
In such a pane, `afterglow ctl` and `aglow run` stop with an error, because the pane ID means nothing to another process.

A process holds a lock on `PATH.lock` while it listens on the socket `PATH`.
The system releases the lock when the process ends, also after a crash or `SIGKILL`.
At start, Afterglow removes the `afterglow-*.sock` sockets in `$XDG_RUNTIME_DIR` that have no lock and refuse a connection.

On `SIGTERM`, `SIGINT` or `SIGHUP`, Afterglow closes its windows and its socket, as after the last window.
Then it ends with that termination signal, so that the program that started it sees the cause.
A second termination signal ends it at once.
A termination signal that Afterglow got as ignored, for example `SIGHUP` under `nohup`, stays ignored.

`afterglow ctl` selects the target pane in this order:

1. The pane that `--pane N` gives. `N` is a pane ID from 1.
2. The pane in `AFTERGLOW_PANE_ID`, when `AFTERGLOW_SOCKET` is set.
3. The focused pane of the active window.
4. The focused pane of the window that was active last.

With `--session NAME`, `afterglow ctl` does not do step 2.
In place of steps 3 and 4, it acts on the pane that has the focus in the tab that shows in that session.

For `action script:ID.COMMAND`, `afterglow ctl` does steps 1 and 2.
When they give no pane, Afterglow does steps 3 and 4.
When no pane has the focus, the command runs with no pane, as with `aglow run`.

`ls`, `watch`, `scripts`, `open-directory`, `projects`, `open-project` and `new-window` act on no pane.
They stop with a usage error when you give `--pane`.

A terminal multiplexer such as tmux keeps the environment of the pane that started its server.
Inside tmux, `AFTERGLOW_PANE_ID` can then name a different pane, or a pane that is closed.
Use `--pane` inside a multiplexer, or let tmux update the variables when a client attaches.
To do this, add these lines to `~/.tmux.conf`. They are tmux commands, not shell commands:

```text
set -ga update-environment AFTERGLOW_PANE_ID
set -ga update-environment AFTERGLOW_SOCKET
set -ga update-environment AFTERGLOW_SESSION
```

tmux then gives the new values to the panes that start after the attach.
The tmux panes that exist already keep the old values. Use `--pane` in them.

## Access settings

Set `Control.allowReadText=true` to allow external terminal text queries and screenshots.
Set `Control.enabled=false` to remove the `control` and `commands` targets.
Set `Control.allowAdopt=true` to let `afterglow mcp --adopt` make an [agent session](MUX.md#agent-sessions) of a session that you started.
These settings are separate from [script text permissions](SCRIPTING.md#text-and-semantic-regions).

| Item | With `Control.allowReadText=false` |
| --- | --- |
| `getText` | Fails with an error. |
| `stdin_text` in the options of `split` and `newTab` | Fails with an error. |
| `screenshot` | Fails with the code `denied`, also for a pane that does not exist. Only a pane ID that is not a whole number from 0 to 4294967295, or an unknown scope, fails first, with `CALL_FAILED`. A picture shows the text of the pane, and more. See [screenshots](#screenshots). |
| `runAction` with `copy`, `paste`, `select_all`, `show_last_output`, `show_first_output_on_screen` or `show_last_visited_output` | Fails with an error. These actions move pane text to the clipboard, into another pane or into a pager. |
| The `command` field of `listPanes` | Empty. |
| The values in the `user_vars` field of `listPanes` | Empty. The names are sent. |
| The `cmdline` of the `foreground` field of `listPanes` | Empty. The `pid` and the `cwd` are sent. |
| The command in `commandStarted` and `commandFinished` | Empty. |
| The value in `userVarChanged` | Empty, also for a value that waited while the setting changed. |
| The result of an `overlay` call | Has no `stdout`, also when the setting changed while the program ran. `exit_code` and `truncated` are sent. `afterglow ctl overlay` writes nothing to standard output. |
| Titles in `listPanes` and `titleChanged` | Sent. A shell can put the running command in the title. |
| The `cwd`, `context`, `status` and `status_text` fields of `listPanes`, the text of `statusChanged` and the context of `contextChanged` | Sent. Programs set them with escape sequences, as they set titles. |
| `read_text`, `read_region` and `semantic_regions` in a script command that `aglow run` or a `SCRIPT.COMMAND` call started | Fail with an error. The output of the command would take the text to the client. They also need `Scripts.allowReadText`. |
| `mark`, `shellRegions`, and the `shell`, `input` and `last_exit` fields of `listPanes` | Sent. They tell where the shell's prompts and outputs are and what the shell does, not the text. `input` tells whether the command line has typed text. |
| `shellChanged` and `textChanged` | Sent. They tell when the shell changes its state and when cells change, not the text. |

These settings do not apply to accessibility clients.
See [terminal text](DESKTOP.md#terminal-text).
A pane of an [agent session](MUX.md#agent-sessions) always has read access, whatever `Control.allowReadText` says.
This includes the calls that the daemon passes to the window that shows the session.

`Control.enabled=false` removes the `control` and `commands` targets, and ends their event subscriptions.
Each subscriber then gets an `error` line with the subscription's `id` and the code `NO_SUCH_TARGET`.
The `run` calls that wait fail.
The overlays that control clients opened close, and their `overlay` calls fail with the code `cancelled`.
The sockets of the ssh sessions for [remote commands](#remote-commands) close, and their runs fail.
The socket stays open with the `launch` target, because later launches of Afterglow use it.
Any program of the same user can call `launch.newWindow`, and that window can run a command or show a mux session.
With `sessionHost`, the call also runs ssh to that destination, with your keys and your SSH configuration.

## Protocol

A client writes one request on each line and reads one reply on each line.
Each line is one JSON object in UTF-8, and ends with a line feed (`\n`).
Give each request an `id` that is not 0 and that no other request on the connection uses.
The reply has the same `id`.

```json
{"type": "call", "id": 1, "target": "control", "fn": "split", "args": [3, "right", []]}
{"type": "reply", "id": 1, "result": 4}
{"type": "call", "id": 2, "target": "control", "fn": "focus", "args": [99]}
{"type": "error", "id": 2, "code": "CALL_FAILED", "message": "no pane 99"}
```

| Request `type` | Fields | Reply |
| --- | --- | --- |
| `call` | `target`, `fn`, `args` | `result`: the call's result, `null` for a call with no result |
| `subscribe` | `target`, `signal`: an event name | `result`: `null`. Then an `event` line for each event, with `subscriptionId` (the request's `id`) and `args`. |
| `unsubscribe` | `subscriptionId` | `result`: `null` |
| `list` | None | `result`: the target names |
| `schema` | `target` | `result`: the calls and events of the target |

A request that fails gets a line with `"type": "error"`, a `code` and a `message` in place of the reply.
An error for a line that does not parse has no `id`.

A call can answer after other calls on the connection, when its target answers later.
`run` of the `commands` target answers when the run ends.
`overlay` of the `control` target answers when its program exits.
`screenshot` of the `control` target answers when the PNG of the frame is ready.
Use the `id` to find the reply of each request.

An event goes to a subscriber with `subscriptionId`.
An event for one connection only has `target` and `signal` in place of `subscriptionId`.
`afterglow ctl watch` prints only the events of its subscriptions.
The output of a script command comes in this form:

```json
{"type": "event", "target": "commands", "signal": "stdout", "args": ["5f0c...", "hello\n"]}
```

Everything that the socket writes to a connection arrives in the order that the socket wrote it.
The events of a run arrive before the reply of the run.

| Code | Cause |
| --- | --- |
| `CALL_FAILED` | The call ran and failed, for example for a pane that does not exist. The message tells why. |
| `CALL_ABANDONED` | The target could not answer a call that it answers later. |
| `NO_SUCH_COMMAND` | `run` names a script or a command that does not exist. |
| `INPUT_TOO_LARGE` | `input` takes the standard input of a run over `Scripts.commandStdinLimit`. |
| `NO_SUCH_TARGET` | The target is not there: `control` while `Control.enabled` is off, or `commands` while `Control.enabled` or `Scripts.enabled` is off. Also ends a subscription, with the subscription's `id`. |
| `NO_SUCH_FN` | No call has that name. |
| `NO_SUCH_SIGNAL` | No event has that name. |
| `NO_SUCH_SUBSCRIPTION` | `unsubscribe` names no subscription of this connection. |
| `INVALID_ARG` | The number or the type of the arguments is wrong. |
| `INVOCATION_FAILED` | The call could not run. |
| `MALFORMED_REQUEST` | The line is not a valid request, or a limit is reached. |
| `TRY_AGAIN` | The pane cannot answer now. Send the call again later. See the table below. |
| `STALE_MARK` | `getText` with the scope `since` got a mark from before the pane changed its width or cleared its screen. Take a new mark. See [text since a mark](#text-since-a-mark). |
| `NO_ROOM` | `split` of a pane that has no room for another pane. |
| `no_pane`, `busy`, `spawn_failed`, `cancelled` | An `overlay` call failed. See [overlays](#overlays). |
| `denied`, `busy`, `no_pane`, `not_shown`, `failed`, `cancelled` | A `screenshot` call failed. See [screenshots](#screenshots). |
| `session_pane` | A `setColors` call names a pane of a mux session. The daemon of the session has its colors. |

| `TRY_AGAIN` from | Calls | Cause |
| --- | --- | --- |
| A window, for a pane of a mux session | `getText`, `mark`, `shellRegions`, `paste`, `sendKeys` | The pane has no frame from its daemon yet. |
| A window, for a pane of a mux session | `getText` with the scope `scrollback`, `last-output`, `first-output-on-screen`, `last-visited-output` or `since` | The rows of the text still come from the daemon. |
| The daemon | `getText`, `mark`, `shellRegions`, `sendKeys`, `paste`, `getColors`, `setColors` | The pane decodes an image. |
| The daemon | The calls that it passes to the window | The window did not take the calls before this one yet (`Mux.eventQueue`). |

In a session pane, `AFTERGLOW_SOCKET` is the socket of the [mux daemon](MUX.md#control-of-a-session).
A client of that socket first selects the session with a call of the `mux` target.
`selectSession` takes the protocol version and the session name. `selectPane` takes the protocol version and a pane ID of the daemon.
The daemon answers only calls and subscriptions. It answers with the codes above, and also with these:

| Code | Cause |
| --- | --- |
| `NO_SUCH_SESSION` | No session has the name, or the selected session ended. Also ends a subscription when its session ends. |
| `NO_SUCH_PANE` | No session has the pane that `selectPane` names. |
| `VERSION_MISMATCH` | The client speaks another protocol version than the daemon. |
| `TOO_MANY_PANES` | `split` or `newTab` in a session that has 256 panes, the most that a session can have. |
| `SPAWN_FAILED` | The daemon cannot start the program of the new pane of `split` or `newTab`. |
| `NOT_ATTACHED` | No window shows the session, and only a window can do the call. Also for a script command from a session pane, through `aglow run` or an `afterglow ssh` session. Also for `run_script_command` of the [MCP server](MCP.md). |
| `NOT_AT_PROMPT` | `paste` with the option `prompt`, and the shell of the pane is not at a prompt with an empty command line. Nothing went to the pane. |
| `LAST_PANE` | `close` with the option `endSession` false, when no other pane of the session runs a program. Nothing closed. |

Outside a session pane, the [generic commands](#generic-commands) of `afterglow ctl` and any other phosphor-ipc client also use the socket, for example `afterglow ctl list`.

### Session calls

The mux daemon takes options for some calls that a window does not take.
They come as the last argument, an object.
A window takes the options of `paste` too, for its own panes.

| Call | Option | Function |
| --- | --- | --- |
| `paste` | `prompt` | With `true`, the text goes only when the shell of the pane is at a primary prompt with an empty command line. Else the call fails with `NOT_AT_PROMPT`, and nothing goes. The check and the write are one step. |
| `paste` | `enter` | With `true`, the Enter key goes after the text, in the same write. It also goes after an empty text. |
| `close` | `endSession` | With `false`, a pane does not close when no other pane of the session runs a program: the call fails with `LAST_PANE`. With the option, the answer is an object with `sessionEnded`, which is true when the close ended the session. |

Each option is a boolean. Another key fails the call with `INVALID_ARG`.

## Launches

`afterglow` started again hands its window to the main process when that process runs the same executable.
All windows then share one GPU device.
The handoff uses the `launch` target of the display's socket.

1. The new process tries to take `afterglow-DISPLAY.sock`. Only one process can hold a path, so the first one becomes the main process.
2. When another process holds it, the new process reads that process's ID from the connection.
3. When that process runs the same executable file, the new process sends `launch.newWindow` and exits.
4. When it runs another file, such as another build, the new process starts on its own with `afterglow-DISPLAY-PID.sock`.

A launch while the main process starts waits until it is ready, for 120 seconds at most.
After that time, the launch starts on its own.
A launch also starts on its own when it cannot connect to the main process for 5 seconds.
It does the same when the executable of the main process cannot be read.
A launch whose command does not fit in a request of 1 MiB also starts on its own.
A main process that refuses the launch with another error stops it with that error.
A main process that quits stops answering, and a launch in that time takes the free path.
A process started with `-o`, `--config` or `--class` always starts on its own, as the table in [which process and pane](#which-process-and-pane) shows.

A window that a launch hands over runs with the environment of the main process, not of the launch.
Start Afterglow with `-o`, `--config` or `--class` when a window needs the environment of the launch.

| Call | Arguments | Result |
| --- | --- | --- |
| `newWindow` | working directory, command, options | None. Fails with `CALL_FAILED` when the program cannot start, or when the session cannot show. |
| `toggleQuickTerminal` | None | None. Fails with `CALL_FAILED` when the quick terminal's shell cannot start. |

| Option | Type | Function |
| --- | --- | --- |
| `directoryGiven` | boolean | Start in the working directory, whatever `Window.workingDirectory` says |
| `title` | string | The title of the window |
| `hold` | boolean | Keep the pane open after its program exits |
| `activationToken` | string | The launcher's `XDG_ACTIVATION_TOKEN`, which lets the window take the focus |
| `session` | string | Show this [mux session](MUX.md#windows-of-a-session) in place of a program. When a window of this process shows it already, that window comes to the front, and the call succeeds. |
| `takeover` | boolean | With `session`: take the session from a window of another process that shows it. The default is true. With false, the call fails when such a window shows the session. |
| `sessionHost` | string | With `session`: the session runs on this ssh destination. The window reaches the daemon of that host through ssh (see [sessions on another host](MUX.md#sessions-on-another-host)). Empty for a session of this computer. |

When `directoryGiven` is false or missing, the `Window.workingDirectory` setting can replace the working directory.
An empty command runs the shell.

## Control calls

A pane argument is a pane ID, which is a whole number from 0 to 4294967295.
Another number fails with `CALL_FAILED`.

| Call | Arguments | Result |
| --- | --- | --- |
| `listPanes` | None | A [pane object](#pane-object) for each pane |
| `focusedPane` | None | The pane that step 3 or 4 of the target order selects |
| `sendText` | pane, text | None |
| `paste` | pane, text | None. Sends the text as a paste in the window does. With bracketed paste on (mode 2004), the program gets it between the paste marks. A tab stays. Each line end goes as a carriage return, the Enter key. Every other control character is left out, also DEL and an escape, so the text cannot end the paste early. Unlike a paste in the window, there is no question for text with a line end. A program that asked for [paste events](INPUT.md#paste) gets none. An empty text sends nothing, not even the paste marks. While the daemon's pane decodes an image, it fails with `TRY_AGAIN`. A third argument holds the options `prompt` and `enter` of a [session paste](#session-calls), in a window too. A window refuses `prompt` for a pane of a mux session, because only the daemon can check that prompt and write in one step. Paste through the session with `afterglow ctl --session`. |
| `getText` | pane, scope, options (optional) | An object: `text`, and `truncated`, which is true when the limit of 1 MiB cut the text. Scopes are `screen`, `scrollback`, `selection`, `last-output`, `first-output-on-screen`, `last-visited-output` and `since`. `first-output-on-screen` and `last-visited-output` are the outputs of the [command output actions](INPUT.md#command-output), and empty when there is none. `since` is the text from a mark of the `mark` call to the cursor, and its answer also has `trimmed` (see [text since a mark](#text-since-a-mark)). A cut text of `last-output` and `since` keeps its end, where the result of a command is. A cut text of the other scopes keeps its start, unless the option `keep_end` is true. For a pane of a mux session, it can fail with `TRY_AGAIN` (see [protocol](#protocol)). See [text options](#text-options). |
| `mark` | pane | An object: `row` and `col`, the cursor's place, and `epoch`, the layout of the rows. Give it to `getText` with the scope `since`. |
| `shellRegions` | pane, after (optional) | A list of the shell's regions (shell integration) whose ID is larger than `after`, oldest first. An `after` that is not a whole number from 0 fails with `INVALID_ARG`: `shellRegions takes (pane[, after])`. See [shell regions](#shell-regions). |
| `split` | pane, direction, command, options (optional) | The new pane. Directions are `left`, `right`, `up` and `down`. A pane that has no room for another pane fails with `NO_ROOM`. See [launch options](#launch-options). |
| `newTab` | pane, working directory, command, options (optional) | The new tab's pane. See [launch options](#launch-options). |
| `newWindow` | working directory, command, options (optional) | The new window's pane. See [launch options](#launch-options). |
| `focus` | pane | None |
| `close` | pane | None. The pane closes without a question, also when a program runs in it. The daemon also takes the option of a [session close](#session-calls). |
| `setTitle` | pane, title | None. An empty title gives the title back to the programs. |
| `renameSession` | pane, name | None. Gives the mux session of the pane's window the name, after the rule of `afterglow mux new --name`. The answer comes when the daemon renamed the session. A name that another session has fails with `a session named 'NAME' exists`. A pane outside a session fails with `this window shows no mux session`. The daemon also takes it while no window shows the session. See [MUX.md](MUX.md#rename-a-session). |
| `setTabTitle` | pane, title | None. Sets the title of the pane's tab. An empty title gives the title back to the focused pane of the tab. |
| `getColors` | pane | An object of the pane's colors as `#rrggbb`: `foreground`, `background`, `cursor`, `selection_foreground`, `selection_background`, and `color0` to `color255`. `null` for a color that follows another: the cursor that has the text's color, and a selection that inverts the cells. |
| `setColors` | pane, colors, reset | None. Sets colors by the names of `getColors`, as the pane's program does with OSC 4, 10, 11, 12, 17 and 19. A color is a string as a [theme](APPEARANCE.md) writes it, such as `#ff0000`, `red`, `rgb:ff/00/00` or `oklch(0.6 0.2 30)`. With `reset` true, the configured colors come back first. A program that asked for color reports (mode 2031) hears of the change. A bad name or color fails the call, and no color changes. A pane of a mux session fails with the code `session_pane`, because its daemon has its colors (`afterglow ctl --session NAME set-colors`). |
| `setFontSize` | pane, size, all (optional) | None. The font size in points from 4 to 96, or `+N` or `-N` points more or fewer, as `font_bigger` and `font_smaller` change it. It changes the font of the pane's window, and `font_reset` gives the window the size of all windows again. With `all` true, it changes every window, as `font_bigger_all` and `font_smaller_all` do: a size in points goes to every window, and `+N` or `-N` changes the size of each window. A window that opens later takes the new size. `font_reset_all` gives back `Font.size`. |
| `setOpacity` | pane, opacity | None. The background opacity of the pane's window, from 0 to 1, until `Window.backgroundOpacity` changes. 0 makes the background clear, where `Window.backgroundOpacity` takes 0.05 at least. |
| `setUserVar` | pane, name, value | None. Sets a user variable of the pane, as its program does with OSC 1337 `SetUserVar`. Scripts and `userVarChanged` hear of it. A name has 1 to 128 bytes and no `=`. A pane has at most 256 names. A new name past them fails with `pane N has 256 user variables: it takes no new name`. A pane of a mux session fails. Use `afterglow ctl --session` for it. |
| `signalProgram` | pane, signal | None. Sends a signal to the foreground process group of the pane, as Ctrl+C sends `INT`. The signal is a name such as `INT`, `SIGTERM` or `hup`, or a number. At the prompt, the shell is the foreground process group, and it gets the signal. Fails with `pane N has no program to signal` when the program of the pane ended. Fails when the program runs as another user and the kernel refuses the signal. A pane of a mux session fails. Use `afterglow ctl --session` for it. |
| `setWindowState` | pane, state, cols, rows | None. The state of the pane's window: `fullscreen`, `maximized`, `normal`, or empty to keep it. Then, with cols and rows above 0, the size of the window. The window gets room for one pane of that many cells, at least 4 columns and 2 rows. The padding, the tab bar and the script docks of the pane and the window come in addition. 0 and 0 mean no size. The call fails when only one of cols and rows is 0. It also fails for a size with `fullscreen` or `maximized`, or with an empty state while the window is full screen or maximized. The call fails for the quick terminal, which has its own size and place. From full screen or maximized, `normal` with a size sets the size when the compositor made the window normal. |
| `focusNeighbor` | pane, direction | The pane to the `left`, `right`, `up` or `down` of the pane in its tab, which gets the focus. At the edge of the tab it fails with `no pane to the left of the pane`, and the focus stays. |
| `resizePane` | pane, direction, cells | None. Moves a split edge of the pane toward the direction by 1 to 10000 cells, as tmux's `resize-pane` does. The resize actions move it by `Window.resizeStepCells` cells (2 by default). That is the edge on that side of the pane, else the edge on the other side. Thus `left` on the leftmost pane makes it narrower. When an edge moves, the tab of the pane shows and a zoom ends. Fails with `the pane has no edge that can move left` when the pane has no split edge across that direction, or when the edge is at its limit. |
| `sendKeys` | pane, keys | None. Types the keys of a list of [key names](#key-names), as the pane's program reads typed keys. A name that names no key fails the call, and no key goes. An empty list fails with `sendKeys needs a key`. |
| `scroll` | pane, unit, amount | None. The unit is `lines` or `pages`, with an amount that scrolls down when it is positive and up when it is negative. `prompt` jumps to the prompt that many prompts below, or above with a negative amount. `top` and `bottom` go to the ends, with any amount. Fails while the pane shows a full-screen program, and for `prompt` when there is no prompt in that direction. |
| `signal` | pane, channel, value | None. Channels are 0 to 7. |
| `notify` | pane, title, body | None |
| `runAction` | pane, action | None. Actions are keybind action names, or `script:ID.COMMAND`, which starts a [script command](#script-commands) with no arguments and returns before it ends. A keybind action runs in the pane's tab and shows it first. `close_tab`, `close_other_tabs`, `rename_tab`, `move_tab_left`, `move_tab_right` and `detach_tab` do not show it. `close_tab`, `close_other_tabs` and `close_other_panes` ask first when a program runs in a pane that they close and `Terminal.confirmClose` is on. With `Mux.onClose` at `detach`, closing the last tab of a mux session asks nothing about the programs of the session. They keep running. The same is true for an [agent session](MUX.md#agent-sessions), whatever `Mux.onClose` says. The call returns before the answer. A keybind action fails while its window shows a prompt or a script dialog, so that it cannot change the answer. For `script:ID.COMMAND`, a pane of 0 is the focused pane. When no pane has the focus, the command runs with no pane. |
| `movePane` | pane, target, placement | An object: the pane after the move. See [projects](PROJECTS.md). The placement is `left`, `right`, `up` or `down` beside the target, `new-tab`, or `new-window` with target 0. `new-tab` goes to the window of the target, or to the pane's own window with target 0. A pane of a mux session that moves to a new window goes to a new session. A pane of a mux session that moves into the window of another session of the same daemon joins that session. The object then has its new pane ID (see [MUX.md](MUX.md#move-panes-and-tabs)). |
| `moveTab` | pane, index | None. Moves the pane's tab to the index in its window, as `afterglow.move_tab` does. An index that is not a whole number of 0 or more fails with `a tab index is a whole number of 0 or more`. |
| `detachTab` | pane | An object: the pane in its new window. For a tab of a mux session, it has the new pane ID in the new session. |
| `openDirectory` | directory, layout | An object: the window and its pane |
| `projects` | None | The saved project names |
| `saveProject` | pane, name, overwrite | An object: the name and the window. When a pane has a command that a project cannot keep, the object also has `warnings`: those commands, which the project saves as the shell. |
| `openProject` | name, new instance, mode | An object: the window and its panes. The mode is `session`, `window`, or empty for what the project says. Into a session, the object also has `session`, its name, and the answer comes when the window of the session opens. |
| `scriptDiagnostics` | None | Script and package diagnostics |
| `clearGraphStrikes` | None | The IDs of the scripts that had a render graph strike. Removes every strike, so that those scripts can make render graphs again. `afterglow ctl scripts --clear-strikes` calls it. |
| `overlay` | pane, argv, options | An object: `exit_code`, `stdout` and `truncated`. See [overlays](#overlays). |
| `screenshot` | pane, scope | An object: `png` (the PNG image in base64), `width` and `height` in device pixels. See [screenshots](#screenshots). |
| `overlayInput` | input name, text, end | `true`. Standard input for an `overlay` of the connection, in parts. See [overlays](#overlays). |
| `remoteCommandsEnabled` | None | `true` when `afterglow ssh` can forward a socket for [remote commands](#remote-commands) |
| `openRemoteSocket` | pane, process, host, directory, protocol, ssh options, destination, overlay | An object: `token`, `socket` and `path`, or `token` and `error`. See [remote commands](#remote-commands). |
| `remoteSocketForwarded` | token | None. `ssh -O forward` added the forward. Fails when the socket has closed. See [remote commands](#remote-commands). |
| `remoteSocketFailed` | token, reason | None. The reason is `forward`. |

A command is an array of strings. An empty array runs the shell.
A working directory must be absolute, `~`, or start with `~/`, and the directory must exist.
This rule also applies to the `cwd` option of `overlay`.
For `newTab` and `newWindow`, an empty working directory uses the `Window.workingDirectory` setting.
`afterglow ctl` changes a relative directory into an absolute one before it sends it.
When the current directory no longer exists, `afterglow ctl` refuses a relative directory and exits with status 1.

## Commands of afterglow ctl

`afterglow ctl --help` lists all commands. These commands make the calls of the pane, the window and its colors:

| Command | Call | Function |
| --- | --- | --- |
| `focus --direction DIR` | `focusNeighbor` | Focuses the pane to the `left`, `right`, `up` or `down`, and prints its ID. At the edge of the tab, it exits with status 1. |
| `resize --direction DIR [--cells N]` | `resizePane` | Moves an edge of the pane by N cells, from 1 to 10000. The default is 2. `afterglow ctl` reads no settings, so `Window.resizeStepCells` does not change this default. |
| `send-key KEY...` | `sendKeys` | Types the keys of the [key names](#key-names). |
| `scroll LINES`, `scroll --pages N`, `scroll --prompt N`, `scroll --top`, `scroll --bottom` | `scroll` | Scrolls down, or up with a negative count. Give one of these forms. |
| `set-tab-title TITLE...` | `setTabTitle` | Sets the title of the pane's tab. `""` gives the title back to the focused pane of the tab. |
| `move-tab INDEX` | `moveTab` | Moves the pane's tab to INDEX in its window, where 0 is the first tab. The tab that shows stays on screen. An index past the last tab fails with `index INDEX is not a tab: the window has COUNT`. |
| `set-window-title TITLE...` | `setWindowTitle` | Sets the title of the pane's window, as Change Window Title (`rename_window`) does. The title of the focused pane does not replace it. `""` gives the title back to the focused pane. The title loses control characters and keeps its first 256 UTF-16 units. |
| `colors [--json]` | `getColors` | Prints one `name #rrggbb` line for each color, as `kitten @ get-colors` does. With `--json`, it prints the object of the call. |
| `set-colors [--all] [--reset] [THEME] [NAME=COLOR...]` | `setColors` | Sets the colors of a theme, then the `NAME=COLOR` words. `--reset` first gives back the configured colors. |
| `set-font-size [--all] [+\|-]N` | `setFontSize` | Sets the font size of the pane's window in points, or N points more or fewer. With `--all`, it sets the size of every window. |
| `set-opacity N` | `setOpacity` | Sets the background opacity of the window, from 0 to 1. |
| `set-user-var NAME=VALUE...` | `setUserVar` | Sets user variables of the pane. |
| `signal-program SIGNAL` | `signalProgram` | Sends a signal, such as `INT`, `TERM` or `9`, to the foreground process group of the pane. |
| `rename-session NAME` | `renameSession` | Gives the mux session of the pane the name NAME (see [MUX.md](MUX.md#rename-a-session)). A pane outside a session fails. |
| `window [--fullscreen\|--maximized\|--normal] [--size COLSxROWS]` | `setWindowState` | Changes the state of the window, and sizes it for one pane of COLS × ROWS cells. Give a state, a size or both. |

The `THEME` of `set-colors` is a theme name or a theme file.
A word with no `=` is a theme. A word with a `/` before its `=` is a theme file too, so give a file with `=` in its name as `./NAME`.
`set-colors` takes one theme at most.

`set-colors --all` sets the colors of every pane of every window, and takes no `--pane`.
It leaves the panes of mux sessions, because their daemons have their colors.
It then writes on standard error how many panes kept their colors.
`afterglow ctl --session NAME set-colors --all` sets the colors of the panes of a session.

`afterglow ctl ls` prints one line for each pane, with the columns `PANE`, `WIN`, `TAB`, `SHELL`, `TITLE` and `DIRECTORY`.
A `*` after the pane ID marks the focused pane. `TAB` is the position of the tab from 0.
`SHELL` is the [shell state](#shell-states). `TITLE` takes 30 cells. Afterglow cuts a longer title and pads a shorter one.
`afterglow ctl ls --json` prints the [pane objects](#pane-object) of `listPanes`.

### Generic commands

`afterglow ctl` also has the generic commands of the suite's clients, as Lambent's `lambentctl` and the compositor's
`phosphorctl` have them. They come from phosphor-ipc's `PhosphorIpcCli`. They reach any target of the socket, with no
pane:

| Command | What it does |
| --- | --- |
| `call TARGET.FN [--arg NAME=VALUE...] [--timeout SECONDS]` | Calls `FN` of `TARGET` and prints what it returns. It waits 2 seconds for the answer, and without a limit with `--timeout 0`. Events of the call go to standard error. |
| `list` | Prints the targets of the socket, one on each line. |
| `schema TARGET` | Prints the JSON Schema of `TARGET`. |
| `subscribe TARGET.SIGNAL` | Prints the events of `SIGNAL` as JSON lines until it is interrupted. |

They use the socket that the other commands use, or `--socket PATH`, before or after the command.
They take no `--session` and no `--pane`.
In a pane of a mux session, `$AFTERGLOW_SOCKET` is the socket of the mux daemon, which does not take these requests.
There, give `--socket` with the socket of an Afterglow.

Their exit status is that of the other commands: 1 for an error, such as no socket or an error of the target, and 2
for a usage error. The suite's clients, such as `lambentctl`, have the same codes.

### Run a command and wait

`afterglow ctl run` and `afterglow ctl wait` do one step each, for a script or an agent with a shell tool.
They do what the `run` and `wait` tools of the [MCP server](MCP.md) do, with the same code.
They work on a pane of a window, and with `--session NAME` or in a session pane on a pane of a mux session.
A window shows a pane of a mux session with a copy of its terminal, so it cannot check that prompt.
For such a pane, `afterglow ctl` sends the run or the wait to the mux daemon of this computer.
It uses the `session` and `session_pane` fields of `listPanes`, with no option.
For a pane of a session of another host (`afterglow mux new --ssh`), the window refuses the run and says why.
They need [shell integration](INPUT.md) in the pane, and `Control.allowReadText` for the output.

| Command | Function |
| --- | --- |
| `run [--timeout MS] [--tail N] [--json] COMMAND...` | Pastes `COMMAND` at the empty prompt of the pane's shell, presses Enter, and waits for the next prompt. It prints the output as the pane shows it: the command line, what the command wrote and the next prompt. It exits with the status of the command. The words join with spaces. Words after `--` are the command, also words that look like options. |
| `wait --until finished [--timeout MS] [--tail N] [--json]` | Waits until the command that runs in the pane ends, and exits with its status. At a prompt, it answers at once with the last command. |
| `wait --until text --pattern REGEX ...` | Waits until new text matches `REGEX`, a regular expression (PCRE) in which `^` and `$` match at line ends. |
| `wait --until quiet --quiet-ms MS ...` | Waits until no new text comes for `MS` milliseconds. |
| `wait --until closed ...` | Waits until the pane closes. |
| `send-text`, `paste` or `send-key` with `--wait-text REGEX [--timeout MS] [--tail N] [--json]` | Sends the input, then waits until new text matches `REGEX`. The wait reads from where the input went, so the prompt that the input answers does not match. It prints all the text since the input. |

`run` refuses a pane where a command runs, where someone typed at the prompt, or where the shell waits for the rest of a command.
The window or the daemon checks the prompt and writes the command in one step, so that the command never reaches a program that runs.
`--timeout` is in milliseconds, and the default is `Mcp.waitTimeout`.
`--tail` keeps the last N lines of the output, and the default is `Mcp.tailLines`.
`--json` prints all the fields of the result as one JSON object. These are the fields of the MCP tools, such as `exit_codes` and `notes`.
Without `--json`, the notes go to standard error.

| Exit status | Cause |
| --- | --- |
| The status of the command | `run`, and `wait --until finished`, when the command ended. A command that ran nothing, such as a comment, gives 0. |
| 0 | `wait` matched, was quiet or saw the pane close. |
| 124 | The timeout came first. The command goes on, and `afterglow ctl wait --until finished` waits for it. |
| 125 | The run or the wait failed, for example a pane that is not at its prompt. Standard error says why. |
| 2 | A usage error, for example `--pattern` without `--until text`, or a regular expression that is not valid. |

For example, an agent runs a build and then waits for a debugger:

```sh
afterglow ctl run --timeout 600000 --tail 40 -- cmake --build build
afterglow ctl send-text 'gdb -q ./test\n' --wait-text '^\(gdb\) $'
afterglow ctl send-text 'run\n' --wait-text '^\(gdb\) $' --timeout 60000
```

## Text options

The options of `getText` are an object, as `kitten @ get-text` has them.
`afterglow ctl get-text` sends them with `--ansi`, `--cursor` and `--wrap-markers`.

| Option | Type | Function |
| --- | --- | --- |
| `ansi` | boolean | Each change of color or attribute as an SGR sequence, and each link as OSC 8. Each line ends with a reset. Blanks at the end of a line stay when they show a background or a link. |
| `cursor` | boolean | At the end, the cursor's place on the screen (CUP), its shape (DECSCUSR) and whether it shows (DECTCEM). Only for the `screen`, `scrollback` and `last-output` scopes. |
| `wrap_markers` | boolean | A carriage return where a row wraps into the next one. |
| `keep_end` | boolean | A text that the limit cuts keeps its end, not its start. `last-output` and `since` keep their end also without it. |
| `mark` | object | The answer of the `mark` call. Only for the scope `since`, which needs it. |

Another key fails the call. A value of the wrong type also fails it. `mark` is an object, and the other options are booleans.
The selection is plain text. Thus `ansi`, `cursor`, `wrap_markers` or `keep_end` with the `selection` scope fails the call.
`cursor` with `first-output-on-screen`, `last-visited-output` or `since` also fails the call.

### Text since a mark

A client that runs a command reads its output with a mark:

1. Call `mark` before the command. The answer is the cursor's place.
2. Send the command.
3. Call `getText` with the scope `since` and the option `mark`.

The text goes from the mark to the cursor, and keeps its end when it is cut.
A mark has the keys `row`, `col` and `epoch`. Each is a whole number from 0 to 9007199254740992, and `col` goes to 2147483647.
A mark without one of the keys, or with another value, fails the call.

| Case | Text |
| --- | --- |
| Since the mark, the pane changed its width (a reflow), or a program scrolled rows back down (`CSI + T`). Also when a program erased the whole primary screen (`CSI 2 J`, or `CSI J` with the cursor at the top left) or reset the terminal (RIS). | None. The call fails with the code `STALE_MARK`: `the mark is from before the pane changed its width or cleared its screen: take a new mark`. |
| The mark's row left the scrollback | The text from the oldest row that is kept. `trimmed` is true. |
| The alternate screen shows (a full-screen program) | The text of the screen. It has no history. |
| The cursor is above the mark (a program moved it up) | The text of the screen |

### Shell regions

With shell integration, the shell marks its prompt, the command line and the output of each command (OSC 133).
Afterglow keeps the newest 1024 of these regions for each pane.
`shellRegions` gives an object for each region:

| Field | Content |
| --- | --- |
| `id` | The region ID. It grows with each new region, and a reset (RIS) does not start it again. |
| `kind` | `prompt`, `input` or `output` |
| `open` | True for the newest region, while it goes on |
| `exit_code` | The exit code that the shell gave at the end of an output region, else `null` |
| `start_trimmed` | True when the start of the region left the scrollback |
| `available` | False when all of the region left the scrollback |

Bash runs a paste of many lines one command at a time, and gives an output region for each command.
A command over several lines, such as a `for` loop or a string with a line end, is one command.
The `commandStarted` events of the commands after the first have an empty command.
Zsh and Fish run the whole paste as one command, with one output region.

## Launch options

The options of `split`, `newTab` and `newWindow` are an object, as `kitten @ launch` has them.
`afterglow ctl split`, `new-tab` and `new-window` send them with their options.

| Option | Type | `afterglow ctl` | Function |
| --- | --- | --- | --- |
| `env` | object | `--env NAME=VALUE`, `--env NAME` | Variables for the program. A string sets a variable, and `false` removes it. |
| `vars` | object of strings | `--var NAME=VALUE` | User variables of the pane, as if its program set them with OSC 1337 `SetUserVar`. A name has 1 to 128 bytes and no `=`. More than 256 names fail the call. |
| `hold` | boolean | `--hold` | The pane stays open after its program exits, as with `afterglow --hold`. |
| `focus` | boolean | `--no-focus` | With `false`, the focus stays on the pane that had it. A new tab then opens behind the current tab. Not for `newWindow`. |
| `stdin_text` | string | `--stdin-text SCOPE` | The text of the call's pane in a scope of `getText` goes to the program's standard input, which then closes. The program's output still goes to the pane. It needs `Control.allowReadText`, and a command, because the shell would run the text as commands. Not for `newWindow`. |
| `stdin_ansi` | boolean | `--stdin-ansi` | The text of `stdin_text` with its styles, as the `ansi` option of `getText`. |
| `size` | number | none | The new pane's share of the room, above 0 and below 1. Only for `split`. `newTab` and `newWindow` fail with it. |

The daemon of a [mux session](MUX.md#control-of-a-session) runs the programs of its panes.
Thus a new pane of a session takes fewer options:

| Path | Options |
| --- | --- |
| `afterglow ctl --session NAME`, or `afterglow ctl` in a pane of a session | `env` only. `afterglow ctl` refuses the other options with a usage error. |
| A `split` or `newTab` call to a window that shows a session | `env`, `focus` and `size`. The call fails with `hold`, `stdin_text` or `vars`. |

`afterglow ctl overlay --stdin-text SCOPE` reads the text with `getText` first, and sends it as the overlay's standard input.
When the limit of 1 MiB cut the text, it writes a note on stderr, and the program gets the part that was kept.

## Overlays

An overlay runs a program over a pane until the program exits, and returns its result.
The program shows in the place of the pane, or over a part of it as a popup, with the input focus.
[SCRIPTING.md](SCRIPTING.md#overlays) describes overlays and the options.

```sh
selected=$(git branch --format='%(refname:short)' | afterglow ctl overlay -w 80% -h 60% -- fzf) && git switch "$selected"
```

`afterglow ctl overlay [--capture stdout|file|none] [--cwd DIR] [--title TEXT] [-n|--no-stdin] [-w|--width N[%]] [-h|--height N[%]] [--position POS] [--border|--no-border] -- CMD...`
opens the overlay over the [target pane](#which-process-and-pane).
It waits until the program exits, with no time limit.
Then it writes the result's `stdout` to its standard output, and exits with the program's exit status.
`afterglow ctl` cuts a result over 1 MiB, and writes a message to standard error.

| Option | Behavior |
| --- | --- |
| `--capture MODE` | `stdout` (the default), `file` or `none`, as the `capture` option |
| `--cwd DIR` | The program's directory. The default is the directory of `afterglow ctl`. The directory must exist. When the directory of `afterglow ctl` was removed, `afterglow ctl` exits with status 1. Then give an absolute `--cwd`, `~` or one that starts with `~/`. |
| `--title TEXT` | The pane's title while the overlay runs. It must not have a control character, a line break or a bidirectional control. |
| `-n`, `--no-stdin` | Standard input does not go to the program. |
| `-w`, `--width N` | A popup N cells wide, or `N%` of the pane's columns. The border is part of the width. N has no leading zero. |
| `-h`, `--height N` | A popup N cells tall, or `N%` of the pane's rows. The border is part of the height. N has no leading zero. |
| `--position POS` | Where the popup is: `center` (the default), `top`, `bottom`, `left`, `right`, `top-left`, `top-right`, `bottom-left` or `bottom-right`. It has no effect without `-w` or `-h`. |
| `--border`, `--no-border` | A border around the program, or none. A popup has a border by default, and a full-pane overlay has none. |

A width, a height or `--border` makes the overlay a popup. The pane stays visible around a popup.
`--border` alone makes a popup that fills the pane, with the program inside the border.
[SCRIPTING.md](SCRIPTING.md#popups) gives the limits and the layout.
`afterglow ctl` checks the options and the command before it reads standard input or connects.
A value that breaks a rule of [SCRIPTING.md](SCRIPTING.md#overlays) is a usage error, with exit status 2.
Afterglow checks that the `--cwd` directory exists. When it does not, `afterglow ctl` exits with status 1.

Without `-n`, standard input goes to the program when it is not a terminal.
The input can be up to 4 MiB of UTF-8, the limit of an overlay.
`afterglow ctl` sends it in parts with `overlayInput`, before the `overlay` call.
`afterglow ctl` reads standard input before it connects. It refuses input that is not UTF-8 text.
When standard input is a terminal, the program reads the pane.

When `afterglow ctl` stops before the program exits, for example by a signal, its connection closes.
The overlay then closes, and its program gets `SIGHUP`.
When `afterglow ctl` runs in the target pane, the overlay takes the keyboard of that pane.
Ctrl+C then goes to the program of the overlay, not to `afterglow ctl`.
The `cancel_overlay` action closes the overlay of the focused pane.
`afterglow ctl overlay` then exits with status 1.

While an overlay runs, `sendText`, `paste`, `sendKeys` and `getText` act on the pane under it, not on the program of the overlay.
Thus `afterglow ctl send-text` types into the pane under the overlay.
A `screenshot` shows the overlay, as the window shows it.

The `overlay` call takes the pane (0 for the focused pane), the argv list and an object of options.

| Option | Type |
| --- | --- |
| `stdin`, `capture`, `cwd`, `title` | string |
| `env` | object |
| `width`, `height` | a JSON integer of cells, or a string such as `"80%"` |
| `position` | string |
| `border` | boolean |

In place of `stdin`, the option `input` names standard input that came before the call in `overlayInput` calls.
Give the parts in order, and `true` as the end with the last part.
The name is 1 to 64 letters, digits, `_` and `-`, and belongs to the connection.
The `overlay` call takes the input, also when it fails, for example for a pane ID that is not a whole number. An input that has not ended fails the call.
Afterglow drops the inputs of a connection when it closes, and all the inputs when `Control.enabled` goes off.

The `overlay` call answers when the program exits. Thus the reply comes later, and other calls on the connection get their replies in the meantime.
An argv list or an option that breaks a rule fails the call with `CALL_FAILED`, and no program starts.
An empty `cwd` starts the program in the home directory.
Other failures have their own error codes:

| Code | Cause |
| --- | --- |
| `no_pane` | The pane does not exist, or the pane is 0 and no pane has the focus. |
| `busy` | The pane has an overlay already. Or, in its window, a script dialog, a prompt, a confirmation, the command palette or a context menu is open. Or a script's key mode holds the keyboard. |
| `spawn_failed` | The program cannot start. |
| `cancelled` | The overlay closed before the program exited. For example, its pane closed, its client went away, or `Control.enabled` went off. |

## Screenshots

`afterglow ctl screenshot [--tab|--window] FILE` saves a PNG image of the [target pane](#which-process-and-pane), its tab or its window, as the window shows it.
The image includes the shader packs, and an overlay or a popup over the pane.
It also includes the chrome over its area, for example the scrollbar, a prompt, the palette or a menu.
Only `--window` includes the tab bar.
A translucent background stays translucent in the image. What is behind the window is not in the image.

| Scope | Option | The image |
| --- | --- | --- |
| `pane` | None | The pane with its padding and its docked areas. The title of the pane shows when `Window.paneTitles` is on and the tab has two or more panes. |
| `tab` | `--tab` | The panes of the pane's tab: the window without the tab bar and without the docked areas of the window |
| `window` | `--window` | The whole window. It shows the tab that the window shows, which can be another tab than the tab of the pane. |

Give `-` as `FILE` to write the image to standard output.
`afterglow ctl` refuses a terminal, as `-` or as a `FILE` such as `/dev/tty`, and exits with status 2.
It also refuses a socket as `FILE`, such as `/dev/stdout` when standard output is a socket, and exits with status 2.
`afterglow ctl` writes a new file beside `FILE`, then puts it in the place of `FILE`.
Thus it writes all of the image or nothing, and when the write fails, an existing `FILE` stays as it was.
In a directory where `afterglow ctl` cannot make a new file, it writes over an existing `FILE`.
It writes directly to a pipe or a device, such as `/dev/fd/3`, too.
In these two cases, a failed write can leave part of the image.

Afterglow draws a frame for the screenshot and reads it back. The size is in device pixels.
During a tab switch, the `pane` and `tab` scopes wait for the end of the switch.
While a pane moves to its place, for example after a split, the `pane` scope waits until it is there.
Afterglow must draw the frame of a screenshot in 2 seconds. Each frame of such a wait starts these 2 seconds again.
A wait has no limit of its own. `afterglow ctl` stops after 30 seconds.
The `screenshot` call takes the pane (0 for the focused pane) and the scope, which is `pane`, `tab` or `window`.
Another scope fails the call with `CALL_FAILED`.
The reply is `{"png": BASE64, "width": W, "height": H}`.

The `screenshot` call needs `Control.allowReadText`.
A screenshot shows more than `getText` reads, for example the program of an overlay, the text of a paste confirmation and the dialogs of scripts.

| Code | Cause |
| --- | --- |
| `denied` | `Control.allowReadText` is off. Afterglow checks it again when the reply goes out. |
| `busy` | 4 screenshots are in progress, from all clients, those of mux sessions too. |
| `no_pane` | No pane has the ID, or no pane has the focus for a pane of 0. |
| `not_shown` | The window is not on the screen, is minimized, or closed before the frame. For the `pane` and `tab` scopes also: the pane is in a tab in the background, the pane closed, or the overview shows or closes. For the `pane` scope also: another pane of the tab is zoomed. |
| `failed` | Afterglow drew no frame in 2 seconds, for example when the compositor sends no frames to the window. It also fails when Afterglow cannot read the frame or write the PNG. Some GPU drivers cannot read a window back. Afterglow then logs a warning. |
| `cancelled` | `Control.enabled` is off when the image is ready. |

The reply of a screenshot of a large window can be larger than 16 MiB.
The socket closes a connection when more than 16 MiB of output waits and an event comes.
Thus take screenshots on a connection without subscriptions.

## Pane object

| Field | Content |
| --- | --- |
| `id` | The pane ID |
| `window` | The window ID |
| `tab` | The tab's position in its window, from 0 |
| `tab_id` | The tab ID. It does not change when the tab moves. A tab of a mux session that moves to a new window gets a new ID. For a mux session (`afterglow ctl --session`), `tab_id` is the place of the tab from 1 (see [MUX.md](MUX.md#control-of-a-session)). |
| `title` | The pane title |
| `cwd` | The pane's working directory. Empty when it is unknown or removed. |
| `command` | The running command (shell integration), empty at the prompt |
| `cols` | Columns |
| `rows` | Rows |
| `focused` | True for the focused pane of the active window |
| `context` | Where the shell runs when it is not local as you, such as `root` or `deploy@prod-1`. Empty otherwise. |
| `status` | The state of the newest program status record of the pane (OSC 7501), as `statusChanged` gives it: `idle`, `working`, `done`, `blocked` or `error`. `idle` without a record. |
| `status_text` | The text of that record: its message, else its title. Empty without a record. |
| `shell` | What the shell does, from its marks (shell integration). See [shell states](#shell-states). |
| `input` | True when the command line at the prompt has text that the user typed before the cursor. False when the shell does not mark its command line (OSC 133 B). |
| `last_exit` | The exit code of the last command of the shell, or `null` when it is not known |
| `user_vars` | An object: the user variables that the program set with OSC 1337 `SetUserVar`, at most 256 |
| `foreground` | The leader of the foreground process group of the pane: an object with `pid`, `cmdline` (a list of the arguments) and `cwd`. At the prompt it is the shell. `null` when it is not known, for example after the program exited. In a window, a pane of a mux session has `null`. With `afterglow ctl --session`, the daemon gives it. |
| `neighbors` | An object with `left`, `right`, `up` and `down`. Each is the pane beside the pane on that side in its tab, as `focusNeighbor` finds it. Each is 0 at the edge. |
| `session` | Only for a pane of a mux session in a window: the name of the session |
| `session_host` | Only for a pane of a mux session in a window: the ssh destination of the session's daemon. Empty for a session of this computer. |
| `session_pane` | Only for a pane of a mux session in a window: the daemon's ID of the pane, which `afterglow ctl --session` takes |

`user_vars`, `foreground` and `neighbors` are only in the objects of `listPanes`.
The daemon of a mux session gives the same fields for its panes, without `session`, `session_host` and `session_pane` (see [MUX.md](MUX.md#control-of-a-session)).

### Shell states

| State | Meaning |
| --- | --- |
| `none` | The shell marked no prompt since the terminal started or reset, or the program exited. The pane has no shell integration, or runs another program. |
| `prompt` | The shell shows its prompt, and waits for a command |
| `continuation` | The shell shows its secondary prompt (`PS2`), because the command is not complete, for example after an open quote. Ctrl+C gives the primary prompt again. |
| `running` | A command runs, or the shell has not shown its next prompt yet |

The shell integration of Afterglow marks the secondary prompt in bash and zsh, unless the prompt has marks of its own.
Fish edits an incomplete command in place, and has no secondary prompt.
A command that takes the place of the shell, such as `exec bash --norc`, stays `running`.
A shell without integration sends no marks, so no prompt comes to end the command.
A redraw of the same prompt, such as after a resize, is no new prompt.
An OSC 133 `N` mark always starts a new prompt, because it also ends the command before it.
A shell that sends no `A` mark can start its prompt with a `P` mark.
A `P` mark starts a new prompt when no command runs and no prompt shows, such as after the output of a command.

## Events

| Event | Arguments |
| --- | --- |
| `paneCreated` | pane |
| `paneMoved` | pane. Sent when the pane moves to another split, tab or window. Also sent for each pane of a tab that moves in its window, and of each tab that the move puts at another index. Not sent for a swap or a rotation of the panes in a tab. A pane of a mux session that moves to a new window sends `paneClosed`, then `paneCreated` with its new ID. |
| `paneClosed` | pane |
| `titleChanged` | pane, title |
| `bell` | pane |
| `commandStarted` | pane, command |
| `commandFinished` | pane, command, exit code, duration in milliseconds |
| `statusChanged` | pane, state, text. Sent when the state or the text changes. |
| `focusChanged` | pane |
| `userVarChanged` | pane, name, value |
| `contextChanged` | pane, context, such as `root` or `deploy@prod-1`. Sent when the context changes. |
| `shellChanged` | pane, state (see [shell states](#shell-states)). Sent when the state changes, and when the shell shows a new prompt. A short command can start and end between two reads of the pane's output. The state is then `prompt` before and after, and the new prompt is the only event. |
| `textChanged` | pane. Sent when a program writes cells of the pane, or the cursor moves, the view scrolls or the text reflows. Cells written again with the same text count too. Titles, bells, colors, replies and shell marks alone do not count. It carries no text, and needs no read access. A client that waits for text reads it with `getText` when the event comes. A window also sends it for a pane of a mux session that no tab shows, when the text changes in the daemon. `afterglow ctl watch` prints it only with `--text-changes`. |

The states of `statusChanged` are `idle`, `working`, `done`, `blocked` and `error`.
When a program clears its last status, or the terminal resets, the state is `idle` and the text is empty.
An empty context means that Afterglow knows of no remote, elevated or container context for the pane.

`Control.eventInterval` sets the shortest time in milliseconds between two events of one kind for one pane.
The default is 100, and the range is 0 to 10000.
Afterglow merges these events: `titleChanged`, `statusChanged`, `contextChanged`, `userVarChanged` (for each name), `textChanged` and `bell`.
An event that comes before the interval ends waits, and a newer event of the same kind replaces it.
Bells that wait become one `bell` event.
The client gets the event that waits when the interval ends.
Before any other event of the pane, such as `commandFinished` or `paneClosed`, the client gets the events of the pane that wait.
Afterglow never merges the other events.
Set `Control.eventInterval=0` to send every event.

## Script commands

`aglow run` runs a command of a script and passes its output through.
It exits with the command's exit status.
`afterglow run` is the same command. It runs the `aglow` next to `afterglow`.
When it cannot run that `aglow`, it exits with status 127 or 126, as [the aglow client](DESKTOP.md#the-aglow-client) tells.
See [commands](SCRIPTING.md#commands) for the script side.

### aglow run

| Command | Result |
| --- | --- |
| `aglow run` | Lists the commands |
| `aglow run --help` | Shows the usage |
| `aglow run ID --help` | Lists the commands of one script |
| `aglow run [-n] [--pane N] [--] ID COMMAND [ARGS...]` | Runs a command |
| `aglow run --complete [ID]` | Prints the names for shell completion |
| `aglow run --complete --all` | Prints all the commands for shell completion |

| Option | Effect |
| --- | --- |
| `-n`, `--no-stdin` | Does not pass standard input to the command. |
| `--pane N` | The pane that the command acts on. `N` is a pane ID from 1. |
| `--` | Ends the options. The next word is the script ID. |

The words after `COMMAND` go to the command, options too.
The command acts on the pane of `--pane N`, else on the pane in `AFTERGLOW_PANE_ID`, else on the focused pane.
When no pane has the focus, the command runs with no pane.
`aglow run` finds its Afterglow and uses `AFTERGLOW_PANE_ID` as `afterglow ctl` does (see [which process and pane](#which-process-and-pane)).
In two cases, `aglow run` first asks the terminal for the socket of an ssh session.
The cases are when `AFTERGLOW_SOCKET` is not set, and when it names no socket of yours on this computer.
It asks only when standard output is its terminal and it runs in the foreground of that terminal.
It waits at most 2 seconds for the answer.
See [remote commands](#remote-commands).

`aglow run` reads standard input only for a command with `stdin`, and only when standard input is not a terminal.
Thus a command that you type at a prompt does not wait for input.
When standard input is not a terminal and does not end, for example under `ssh host cmd`, use `-n`.
`aglow run` refuses standard input that is not UTF-8 text, and exits with status 2.

Before it reads standard input, `aglow run` checks that the script and the command exist.
It sends standard input before the run.
Afterglow checks the pane and the directory only after the input ends.
Thus a run with a wrong `--pane` reads all its standard input before it fails.
`aglow run` waits for the answers to its standard input and for the run without a time limit.
The reason is that a slow ssh link can take a long time to carry them.
`Ctrl+C` ends the wait, and so does a connection that closes.
Over ssh, a link that stops with no close ends the wait only when ssh finds the link dead.
ssh finds it at its keepalives (`ServerAliveInterval` in `ssh_config`), or after the TCP keepalive time of the system.
For a run that no person watches, set a time limit with `timeout(1)`, for example `timeout 60 aglow run tools build`.

| Exit status | Cause |
| --- | --- |
| 0 to 255 | The exit status of the command. |
| 1 | An error, for example no Afterglow, commands that are off or a pane that does not exist. Also no list of commands in 10 seconds, for the query to the terminal, the connection and the list together. A failed handler, a run over a limit and a working directory that is not UTF-8 also give status 1. |
| 2 | A usage error, or a script or command that does not exist. Arguments that do not fit in one request of 1 MiB also give status 2. So do more than 256 arguments, an argument over 4096 UTF-16 units or not in UTF-8, and a working directory over 4096 UTF-16 units. Standard input that is not UTF-8 text or is over `Scripts.commandStdinLimit` also gives status 2. |
| 124 | The run took longer than `Scripts.commandTimeout`. |
| 126 | Only `afterglow run`. The `aglow` next to `afterglow` cannot run. |
| 127 | Only `afterglow run`. There is no `aglow` next to `afterglow`, the build has no `aglow`, or `afterglow` cannot find its own executable. |
| 130 | `SIGINT`. `aglow run` cancels the run, then ends by the signal. A shell reports 130. |
| 141 | Standard output closed (`SIGPIPE`). `aglow run` cancels the run, then ends by the signal. A shell reports 141. |
| 143 | `SIGTERM`. `aglow run` cancels the run, then ends by the signal. A shell reports 143. |

A command can also exit with 1, 2, 124, 130, 141 or 143.
The exit status alone does not tell the cause.
Because `aglow run` ends by the signal, a shell loop of runs stops at `Ctrl+C`.
A `SIGINT` or `SIGTERM` that `aglow run` got as ignored stays ignored.
For example, a shell script runs `aglow run ID COMMAND &` as a background job, and the job gets `SIGINT` as ignored.
Then `Ctrl+C` does not cancel that run.
When `aglow run` got `SIGPIPE` as ignored, a closed standard output ends it with exit status 141, not by the signal.

### Shell completion

`aglow run --complete` prints the script IDs that have commands, one on each line.
`aglow run --complete ID` prints `COMMAND<TAB>SUMMARY` lines for the commands of the script `ID`.
`aglow run --complete --all` prints `ID<TAB>COMMAND<TAB>SUMMARY` lines for the commands of all scripts, from one connection.
The lines come in the order of the list of commands.
The output leaves out a script or command whose name has a character other than a letter, a digit, `_` and `-`.
A summary shows `?` in place of each control character, such as a C0, C1 or bidirectional control.
`aglow run --complete` waits at most 1 second for Afterglow, for the query to the terminal, the connection and the list together.
It prints no error message.
A shell's completion reads the output through a pipe, so `aglow run --complete` does not ask the terminal there.
On a remote host, set `AFTERGLOW_SOCKET` to the socket of the ssh session to complete the remote commands.

| Exit status | Cause |
| --- | --- |
| 0 | `aglow run --complete` printed the names. When it finds no command, it prints nothing. |
| 1 | No Afterglow, no answer in 1 second, or commands off. |
| 2 | More than one word after `--complete`. |

The shell completions for Bash, Zsh and Fish use `aglow run --complete`, for `aglow run` and for `afterglow run`.
The completions of `afterglow ctl action` get the `script:ID.COMMAND` actions from `aglow run --complete --all`.
The completion of `afterglow` uses the `aglow` that `afterglow run` runs.
`aglow` starts faster than `afterglow`, because it does not load Qt.
The completion of `afterglow` uses the completion of `aglow` for `run`, `transfer`, `dnd`, `icat` and `clipboard`.
In a build without `aglow`, the completions offer no script commands. For these five commands, they complete file names.
The Fish completions need Fish 4 or later.
[Install](BUILD.md#install) gives the paths of the completion files, and the Zsh directory for Debian and Ubuntu.

### The commands target

| Call | Arguments | Result |
| --- | --- | --- |
| `list` | None | The commands: objects with `script`, `command`, `summary`, `usage`, `palette`, `stdin` and `remote`. |
| `input` | run, text, end | `true`. Send the standard input before `run`, in parts. Input over `Scripts.commandStdinLimit` fails with `INPUT_TOO_LARGE`. |
| `run` | run, script, command, arguments, directory, pane | `{"exit": STATUS}` when the run ends and its output has gone. A pane of 0 is the focused pane. The directory is absolute, or empty for the pane's directory. |
| `ack` | run, bytes | None. The client wrote these bytes of the run's event lines. Afterglow accepts no more than the run sent. See [flow control](#flow-control). |
| `cancel` | run | None. See [cancel](#cancel). |
| `SCRIPT.COMMAND` | arguments | `{"exit": STATUS}` when the run ends. Runs the command with the arguments and no standard input. |

| Event | Arguments |
| --- | --- |
| `stdout` | run, text |
| `stderr` | run, text |

The events go only to the connection that called `run`. They have no `subscriptionId`.
A subscription to them gets nothing.

Each command has a `SCRIPT.COMMAND` call, for example `projects.list`, so that the schema lists the commands.
Such a run acts on the focused pane, or on no pane when no pane has the focus.
Its run ID is Afterglow's, and the source of the run is `control`.
Its output has no flow control.

The client makes up the run ID, for example 16 random bytes in hexadecimal.
A run ID is 1 to 64 letters, digits, `_` and `-`. It belongs to one connection.
A `run` with an ID that a running run of the connection uses fails.

The standard input is complete before the handler starts, because the handler gets it as one string.
Afterglow keeps the input of a run ID until `run` starts the run, `cancel` drops it, or the connection closes.
A `run` that fails before the run starts keeps the input. Examples are a pane that does not exist and a directory that is not absolute.
A `run` whose input has not ended also fails and keeps the input, because the command would take a part for all of it.
The client can then send `run` again with the same run ID, or call `cancel`.
A `run` that cannot start the command drops the input, for example for a command that does not exist or a script at its `Scripts.commandRunLimit`.
Afterglow does not cut the input, because a command could not tell that it got only a part.
An `input` that takes the input of a run over `Scripts.commandStdinLimit` fails with `INPUT_TOO_LARGE`.
Afterglow then drops all the input of that run.
Input of exactly the limit is accepted.
A limit of 0 refuses any input that is not empty.
A command without `stdin` gets no input, also when the client sent some.

Afterglow keeps the input as UTF-8.
All the input that waits for `run`, of all connections together, has a limit of 64 MiB.
The connections of the sockets of the ssh sessions count toward the same limit.
Thus a remote host can fill it, and an `input` from this computer then fails until that input goes.
An `input` over that limit fails, and the input that waits stays.

When a connection closes, Afterglow cancels its runs and drops its input.
`Control.enabled=false` or `Scripts.enabled=false` removes the target, and the `run` calls that wait fail.

### Remote commands

A command that a script marks `remote` can also run from a remote host.
Run `aglow run` there, in a session of `afterglow ssh`, or in a pane of a [mux session](MUX.md#script-commands-in-a-session-pane) of that host.
The run acts on the pane of the ssh session, and its `ev.source` is `remote`.
The handler still gets all the panes in `ev.terminal`, and its effects can act on any pane, as for a local run.
`Terminal.sshRemoteCommands` is off by default.
With it on, every process of the remote user, and the remote root user, can run the commands that are marked `remote`.

Remote commands need all of these:

- `Terminal.sshRemoteCommands`, `Control.enabled` and `Scripts.enabled`. `Terminal.sshIntegration` does not count, because you can also run `afterglow ssh` yourself.
- `AFTERGLOW_SOCKET` and `AFTERGLOW_PANE_ID` in the environment of `afterglow ssh`, as a pane of Afterglow sets them. `afterglow ssh` calls that socket for the pane.
- `afterglow ssh` runs in that pane, or below a program of that pane. Afterglow finds the pane of a process from the processes, not from `AFTERGLOW_PANE_ID`. It refuses a process of another terminal with `` only `afterglow ssh` in pane N opens a remote socket for it ``. A terminal that a program of the pane started, such as `konsole &`, counts as the pane.
- A terminal on the remote host. Thus the ssh command line has no remote command, or it has `-t`.
- A shared ssh connection. `afterglow ssh` makes one in `XDG_RUNTIME_DIR`, or uses the `ControlPath` of your SSH configuration. `XDG_RUNTIME_DIR` must be an absolute path of letters, digits, `/`, `.`, `_` and `-`, which ssh reads as a path and nothing more. Afterglow does not check that only you can enter it. Keep it private, as systemd makes it.
- No `ControlPath none` and no `ControlMaster no`, on the command line or in your SSH configuration. Afterglow keeps that choice and forwards no socket for the session.
- With your own `ControlPath` and a `ControlMaster` other than `auto` or `autoask`, a master that runs already.
- With `-M` on the command line, your own `ControlPath` and a master that runs already on it. `-M` sets `ControlMaster yes`, and ssh with `-M` does not join a master. The forward goes on the master that runs, and the session authenticates on its own. A master that `afterglow ssh` made would hold the forward with no session, and end after its `ControlPersist`.
- No tmux around `afterglow ssh` on this computer. In tmux, `AFTERGLOW_PANE_ID` can name another pane.
- In a pane of a mux session, the mux daemon keeps the socket. See [remote commands of an ssh session in a session pane](MUX.md#remote-commands-of-an-ssh-session-in-a-session-pane).
- `aglow` on the remote host, with the protocol of this Afterglow. `aglow --version` shows the protocol.
- `aglow` on the `PATH` that the login shell of the remote user gets without a terminal. The probe below runs there.
- `AllowStreamLocalForwarding` on the ssh server. Its default is `yes`.

When one of these is missing, `afterglow ssh` forwards no socket and prints nothing, with two exceptions.
With `-v`, `afterglow ssh` prints why it forwards no socket. Without `AFTERGLOW_SOCKET` or `AFTERGLOW_PANE_ID`, it prints nothing, also with `-v`.
When the remote `aglow` has another protocol, `afterglow ssh` prints one line on standard error.
It prints that line once for each host and version, and records them in `$XDG_STATE_HOME/phosphor-works/afterglow/ssh-remote`, by default under `~/.local/state`.
The file holds only hashes, at most 512. To see the line again, delete the file.

Before the session starts, `afterglow ssh` runs one probe over the shared connection:

1. The probe reports that it runs on the remote host.
2. The probe runs `aglow --version`.
3. When `aglow` is there, the probe makes the remote directory with mode 0700.
4. The probe runs `aglow remote-prune` in that directory.

The probe runs in the login shell of the ssh server, so `aglow` must be on the `PATH` that the shell gets without a terminal.
A probe that ran is not a failure of ssh, whatever the exit status of `aglow remote-prune`.

`aglow remote-prune DIR` removes the sockets in `DIR` whose names end with `.sock`, that belong to you and that no process holds.
The ssh server leaves the socket of a session that ended, and the next probe removes it.
On Linux, a socket that `/proc/net/unix` lists stays, also one that the ssh server has bound and does not listen on yet.
Elsewhere, and for a socket that the list does not name, only a refused connection tells that the socket is dead.
Files that are not sockets, have another name or belong to another user stay.

| Remote directory | When |
| --- | --- |
| `$XDG_RUNTIME_DIR/afterglow` | `XDG_RUNTIME_DIR` is an absolute path on the remote host |
| `~/.local/state/afterglow/run/HOST` | Else, when `HOME` is an absolute path. `HOST` is the output of `uname -n`. Many hosts can share a home on NFS, and a socket is live only on its own host |
| None | Else. Afterglow forwards no socket |

The socket on the remote host is `DIRECTORY/TOKEN.sock`. The token is 16 hexadecimal characters.
When this path is longer than 103 bytes, Afterglow adds no forward.
On the BSDs and macOS, a socket path holds 104 bytes with the NUL at its end.
Afterglow listens on `$XDG_RUNTIME_DIR/afterglow-remote-TOKEN.sock`, with mode 0600, and holds the lock file `afterglow-remote-TOKEN.sock.lock`.
`afterglow ssh` then runs `ssh -F none -S CONTROLPATH -O forward -R REMOTE:LOCAL` on the shared connection.
`CONTROLPATH` is the expanded `ControlPath`. Without your configuration and your command line, the command adds and cancels no other forward.
The session itself never gets `-R`.
The pane gives the path to `aglow run` only after the forward is there.
A remote directory with `:` or `\`, or a local runtime directory with one, gets no socket, because ssh splits `-R` at `:`.

The local socket closes when the `afterglow ssh` process ends, when its pane closes or when a setting turns remote commands off.
Its runs end. Each client gets the reply to its run, an error that gives the reason, and then the connection closes.
Afterglow gives each connection 5 seconds to take what waits for it. A client that does not read loses what does not fit in its socket, and the connection closes.
Afterglow then runs `ssh -O cancel` with the same options and the same `-R` value.
When the forward comes after the socket closed, `afterglow ssh` cancels it itself.
When the shared connection has already gone, there is nothing to cancel.
A pane has at most 16 sessions, and Afterglow at most 256.
The socket of a session takes connections from every process of the remote user, at most 64 at the same time.
Each `aglow run` uses one connection. Afterglow closes a connection over the limit before it reads a request, and logs a warning.
`aglow run` then fails with a message that starts with `lost Afterglow`.

The socket has one target, `remote`.
It has the calls `list`, `input`, `run`, `ack` and `cancel` of [the commands target](#the-commands-target), and the same events.
`list` and `run` know only the commands that are marked `remote`. A `run` of another command fails with `NO_SUCH_COMMAND`.
A `run` acts on the pane of the ssh session. A pane of 0 is that pane, and another pane fails.
The directory of a `run` is a directory on the remote host. The handler gets it as text.
The socket has no `control` target and no `SCRIPT.COMMAND` calls.

`aglow run` asks the terminal for the socket with [OSC 24569](COMPATIBILITY.md#remote-commands-osc-24569).
It asks only when standard output is its terminal and its process group is in the foreground of that terminal.
When its output goes into a pipeline, such as `aglow run ID COMMAND | less`, another program can read the terminal and take the answer.
A background job would stop when it changes the modes of the terminal.
In these cases, and without a terminal, `aglow run` asks nothing.
A program that writes into `aglow run` through a pipe and reads the terminal can still take the answer.
When it then finds no Afterglow, its message tells how to reach one.
Set `AFTERGLOW_SOCKET` to the socket of the ssh session, `DIRECTORY/TOKEN.sock`.
`aglow run` uses a socket with such a name as the socket of an ssh session, with the target `remote`.

While `aglow run` waits for the answer, the terminal does not echo and does not edit lines.
The wait ends at the answer to the guard query, or after 2 seconds.
Inside tmux, `aglow run` first asks tmux for `allow-passthrough`, in the first half of the wait. When tmux answers later, `aglow run` does not ask the terminal.
`aglow run` reads all the input up to the answer. Keys that you type before the answer are lost, also keys that you typed before `aglow run` started.
Without the answer, `aglow run` also discards the input and output of the terminal that wait. Thus a late answer does not go to the shell.
`Ctrl+C`, `Ctrl+Z`, `Ctrl+\` and other signals act after `aglow run` restores the modes of the terminal.
`Ctrl+C` ends the wait at the answer to the guard query. Then `aglow run` ends by `SIGINT`.

When the terminal gives a path of a socket of yours on this computer, `aglow run` uses that socket.
Else it uses the socket of an Afterglow on this computer, when there is one.
When there is none, `aglow run` exits with status 1.
Its message on standard error starts with `aglow run: `, or `afterglow run: ` for `afterglow run`. One of these texts follows.
`PATH` is the path that the terminal gave.

| Text in the message | Cause |
| --- | --- |
| `the terminal names no socket of an ssh session` | A requirement above is missing, or the pane runs no ssh session. The text comes after the reason why there is no Afterglow on this computer |
| `the socket of the commands has no forward` | The server has `AllowStreamLocalForwarding no`. Or Afterglow did not confirm the forward in 2 seconds, and `afterglow ssh` canceled it. `afterglow ssh -v` tells which |
| `this aglow speaks another protocol than the Afterglow of this ssh session` | The `aglow` on the remote host and Afterglow have different protocols |
| `the path of the socket on this host would be over 103 bytes` | The remote directory is too long |
| `the socket of this ssh session, PATH, is on another host` | `aglow run` runs on a host after a second ssh hop |
| `cannot use the socket of this ssh session, PATH` | The path is not a socket, or the socket belongs to another user |
| `inside tmux, aglow cannot ask the terminal for the socket of an ssh session` | `aglow run` runs in tmux, and `allow-passthrough` is off. Run `tmux set -g allow-passthrough on`. The text comes after the reason why there is no Afterglow on this computer |

When `aglow run` has a socket of an ssh session and cannot use it, it also exits with status 1:

| Text in the message | Cause |
| --- | --- |
| `the socket PATH has no target for remote commands` | The path is a socket, but not one that `afterglow ssh` forwarded |
| `the socket of this ssh session does not answer` | The forward is there, but the shared ssh connection behind it has gone |

On the socket of an ssh session, `aglow run` with no arguments lists only the commands that are marked `remote`.

`afterglow ssh` uses these calls of the `control` target:

| Call | Use |
| --- | --- |
| `remoteCommandsEnabled` | Before the probe: whether the settings allow remote commands |
| `openRemoteSocket` | After the probe. The table below gives the arguments. The result has `token`, `socket` and `path`. With another protocol or a path over 103 bytes, it has `token` and `error` (`version` or `length`), and no socket. |
| `remoteSocketForwarded` | `ssh -O forward` added the forward. The pane answers with the path. The call fails when the socket has closed, and `afterglow ssh` then cancels the forward |
| `remoteSocketFailed` | `ssh -O forward` failed, or `afterglow ssh` canceled the forward because `remoteSocketForwarded` got no answer in 2 seconds. Afterglow closes the socket, and the pane answers `error=forward` |

These are the arguments of `openRemoteSocket`, in their order:

| Argument | Value | The call fails when |
| --- | --- | --- |
| pane | The pane of the ssh session | The pane does not exist, or it has 16 sessions |
| process | The process ID of `afterglow ssh`. The socket closes when this process ends | It is not a whole number from 1, or the process does not run |
| host | The host name for `ev.remote.host` | It is empty, has more than 255 UTF-16 units or has a control character |
| directory | The remote directory | It is not an absolute path, or it has `:`, `\` or a control character |
| protocol | The protocol of the remote `aglow` | It is not a whole number, or it is larger than 10^9 or smaller than -10^9. Another protocol gives the `error` `version` |
| ssh options | The options for `ssh -O cancel`: `-F none -S CONTROLPATH` | There are more than 256 |
| destination | The ssh destination | It is empty, or it starts with `-` |
| overlay | `true` when `afterglow ssh` runs in the pane's overlay (`AFTERGLOW_OVERLAY` is `1`). The overlay's terminal then answers OSC 24569 for the session, and the pane keeps the answer of its own session | Never |

The call also fails when Afterglow has 256 sessions, when `XDG_RUNTIME_DIR` is not set, or when the local socket path would be over 107 bytes.
`afterglow ssh` then forwards no socket.

### Cancel

| The run | What `cancel` does |
| --- | --- |
| Runs | Drops the output that waits, and ends the run. The `run` reply has exit status 130. |
| Has ended, and its output waits | Drops that output. The `run` reply has the exit status of the run. |
| Has not started | Drops its standard input. |
| Is not a run of the connection | Fails with `CALL_FAILED`. |

### Flow control

The socket closes a connection that has more than 16 MiB of output waiting for it.
To keep a slow client connected, Afterglow sends the output of a `run` only a window ahead of what the client acknowledges.
The client does these steps:

1. The client reads an event line of a run.
2. The client writes the text to its output.
3. The client adds the size of the line in bytes, with its line feed, to the count of that run.
4. When the counts of all the runs of the connection are 256 KiB or more together, do steps 5 and 6.
5. For each run with a count, the client calls `ack` with the run and its count.
6. The client sets the count of each run to 0.

Afterglow sends output while the bytes that the client did not acknowledge are less than 4 MiB.
This window is for all the runs of a connection together.
One line more can go past 4 MiB, because Afterglow sends a line while less than 4 MiB waits.
The rest waits in Afterglow, and the script's wait for `afterglow.output` waits with it.
The output that waits counts toward `Scripts.commandOutputLimit`.
The reply of `run` comes after all the output of the run.

The client acknowledges the total of its runs, not each run alone.
Many runs of less than 256 KiB each can fill the window, and an `ack` for each run alone would never come.
Afterglow takes no more bytes in an `ack` than the run sent.

At the end of a run, its bytes no longer count toward the window, also when the client did not read them yet.
Thus the window keeps a slow client below 16 MiB for one run at a time.
A slow client with many runs on one connection can still go past 16 MiB, and the socket then closes it.
An `ack` for a run that has ended fails, and the client can ignore that error.

All the output that waits for clients, of all runs together, has a limit of 256 MiB in memory.
The runs of the sockets of the ssh sessions count toward the same limit.
Thus a slow remote client can fill it for the local runs too.
A run whose output would go past it ends with exit status 1, and its standard error tells why.

A call of a `SCRIPT.COMMAND` entry gets its output without flow control. Its client does not send `ack`.

## Text escapes

`afterglow ctl send-text` changes these escapes, unless you give `--raw` or `--stdin`:

| Escape | Character |
| --- | --- |
| `\n` | Line feed |
| `\r` | Carriage return |
| `\t` | Tab |
| `\e` | Escape |
| `\\` | Backslash |
| `\xHH` | The code point U+00HH, sent as UTF-8. It needs two hexadecimal digits. |

`afterglow ctl` removes a backslash before another character, and the character stays.
A `\x` without two hexadecimal digits stays as you typed it.
A backslash at the end of the text stays.

To send text that starts with `--`, put it after `--`, for example `afterglow ctl send-text -- --stdin`.

## Words after `--`

Only `send-text`, `paste`, `set-title`, `set-tab-title`, `notify`, `split`, `new-tab`, `new-window` and `overlay` read words after `--`.
The other commands stop with a usage error when you give such words.

The word after an option that takes a value, such as `--pane`, `--cwd` or `--title`, is that value.
It is that value also when it starts with `-`, but not when it is `--`.
Give a `FILE` or a `PATH` that starts with `--` as `./--FILE` or `./--PATH`.

## Key names

`afterglow ctl send-key` and the `sendKeys` call take the key names of the [bindings](INPUT.md) and of Kitty's `send-key`, such as `ctrl+c`, `Ctrl+Shift+T`, `alt+x`, `Return`, `F5` and `page_up`.
A name is modifiers and a key, joined with `+`.
Names ignore case, `_` and `-`.

| Part | Names |
| --- | --- |
| Modifiers | `ctrl` or `control`, `shift`, `alt`, `opt` or `option`, `super`, `meta`, `cmd` or `command`. `meta` and `cmd` are the Super key, as in the bindings. |
| Keys | `enter` or `return`, `tab`, `backspace`, `escape` or `esc`, `up`, `down`, `left`, `right`, `home`, `end`, `insert` or `ins`, `delete` or `del`, `page_up` or `pgup`, `page_down`, `pgdn` or `pgdown`, `f1` to `f35`, `space`, `plus`, `minus` |
| Keypad keys | `kp_0` to `kp_9`, `kp_decimal`, `kp_divide`, `kp_multiply`, `kp_subtract`, `kp_add`, `kp_enter`, `kp_equal`, `kp_separator`, `kp_left`, `kp_right`, `kp_up`, `kp_down`, `kp_page_up`, `kp_page_down`, `kp_home`, `kp_end`, `kp_insert`, `kp_delete`, `kp_begin`. A keypad key with a character, such as `kp_1` or `kp_add`, types that character, as with Num Lock on. |
| Other keys | `caps_lock`, `scroll_lock`, `num_lock`, `print_screen` or `print`, `pause`, `menu` |
| Modifier keys | `left_shift`, `left_control`, `left_alt`, `left_super`, `left_hyper`, `left_meta`, `right_shift`, `right_control`, `right_alt`, `right_super`, `right_hyper`, `right_meta`, `iso_level3_shift`, `iso_level5_shift`. They send the key codes of the Kitty keyboard protocol. `left_ctrl` is not a key name. |
| Media and volume keys | `media_play`, `media_pause`, `media_play_pause`, `media_reverse`, `media_stop`, `media_fast_forward`, `media_rewind`, `media_track_next`, `media_track_previous`, `media_record`, `lower_volume`, `raise_volume`, `mute_volume` |
| A character | One character, such as `a`, `1`, `é` or `/`. A letter ignores case, so `ctrl+C` is Ctrl with the C key. To type a capital letter, give `shift+a`. `+` and `-` can also come last after a `+`, as in `ctrl++`. `++` alone is not a key name. Give `+` or `plus`. |

The keys go as typed keys of the US layout. For example, `shift+1` types `!`.
Afterglow encodes each key for the program's keyboard mode, as for a key that you type.
A program that turned on the Kitty keyboard protocol gets that encoding, and a release when it asks for releases.

## Exit status of afterglow ctl

| Exit status | Cause |
| --- | --- |
| 0 | The command succeeded. `afterglow ctl --help` also exits with status 0. |
| 1 | An error, for example no Afterglow, a call that failed or no reply in time. |
| 2 | A usage error, for example an unknown command, a missing argument or an option that the command does not take. An option given two times is a usage error too. So is an `overlay` option or command that breaks a rule. `afterglow ctl` with no command also gives status 2. So does refused text for `send-text` and `paste`: over 32 MiB, or standard input that is not UTF-8 text. So does a `paste` text that does not fit in one request of 1 MiB. So does standard input for `overlay` over 4 MiB or not UTF-8 text. So does `screenshot` when its `FILE`, or `-`, is a terminal, or when `FILE` is a socket. `afterglow ctl` finds these errors before it connects. |
| 0 to 255, 124 and 125 from `run` and `wait` | See [run a command and wait](#run-a-command-and-wait). |
| 0 to 255 from `overlay` | `afterglow ctl overlay` exits with the exit status of its program. Thus a status of 1 or 2 can come from the program. A failed or canceled overlay gives 1. So does an exit status outside 0 to 255. |

`afterglow ctl focus --direction` exits with status 1 at the edge of the tab.
A navigation plugin of an editor can then pass the move on, as it does at the edge of a Kitty or tmux window.

`afterglow ctl watch` prints events until the connection or a subscription ends.
Then it exits with status 1.

## Limits

| Item | Limit | At the limit |
| --- | --- | --- |
| Socket path | 107 bytes | Afterglow cannot listen on a longer path. It logs a warning and runs with no socket, as without `XDG_RUNTIME_DIR`. `afterglow ctl` and `aglow run` stop with exit status 1. |
| Socket path of an ssh session on the remote host, `DIRECTORY/TOKEN.sock` | 103 bytes | Afterglow forwards no socket for the session. The pane answers `error=length`. |
| Socket path of an ssh session on this computer | 107 bytes. The name `/afterglow-remote-TOKEN.sock` adds 39 bytes, so `XDG_RUNTIME_DIR` can have at most 68 | `openRemoteSocket` fails, and `afterglow ssh` forwards no socket. |
| Sessions of remote commands | 16 for each pane, 256 in Afterglow | `openRemoteSocket` fails, and `afterglow ssh` forwards no socket. |
| Connections to the socket of one ssh session | 64 at the same time | Afterglow closes the new connection before it reads a request, and logs a warning once until a connection closes. `aglow run` fails with exit status 1. |
| Request line | 1 MiB | The socket closes the connection. `afterglow ctl send-text` sends long text in parts. |
| `getText` text | 1 MiB of UTF-8, with the escape sequences of `ansi` and `cursor` | The text is cut, and `truncated` is true. `last-output` and `since` keep the end of the text, from the start of a row. The other scopes keep its start, up to the last whole character or escape sequence that fits. `afterglow ctl get-text` writes the text, and a note on stderr. |
| Shell regions | 1024 for each pane | The oldest region goes when a new one begins. |
| `afterglow ctl send-text` text | 32 MiB of UTF-8 | `afterglow ctl` exits with status 2 and sends nothing. It checks the text before it connects. |
| `paste` text | The request line of 1 MiB, with the JSON escaping of the text | The socket closes the connection, as for any longer request. `afterglow ctl paste` exits with status 2 and sends nothing. It checks the text before it connects. It does not send a paste in parts, because each part would get its own paste marks. `afterglow ctl paste --stdin` reads at most 1 MiB less 4 KiB. |
| Text that a program has not read | 32 MiB for each pane | `sendText` fails. Parts that `afterglow ctl send-text` sent before stay typed. |
| Lines that do not parse, one after the other | 16 | The socket closes the connection at the next one. |
| Waiting output to one client | 16 MiB | The socket closes the connection to a client that does not read its events. |
| Subscriptions on one connection | 256 | The subscription fails with `MALFORMED_REQUEST`. A second subscription to the same event also fails. |
| `afterglow ctl` reply time | 10 seconds, 30 seconds for `screenshot` and `open-project` | `afterglow ctl` stops with an error. A slow Afterglow can still do what it was asked. `afterglow ctl overlay` waits for the program without a limit. |
| Time to draw the frame of a screenshot | 2 seconds | The `screenshot` call fails with the code `failed`. |
| Screenshots in progress | 4, for all clients | The `screenshot` call fails with the code `busy`. |
| `afterglow ctl overlay` standard input | 4 MiB | `afterglow ctl` exits with status 2 and opens nothing. It checks the input before it connects. |
| One part of `overlayInput` from `afterglow ctl` | 512 KiB, written as a JSON string | `afterglow ctl` cuts the input there. JSON writes most C0 control characters, such as U+0001, as 6 bytes, and a part with them holds fewer bytes of input. |
| Inputs of `overlayInput` that wait for `overlay` | 4 for each connection, 64 MiB for all connections, and as much again for the clients of [mux sessions](MUX.md#control-of-a-session) | The `overlayInput` call fails. At the limit of 64 MiB, the parts that came before stay and wait. They go when `overlay` takes them, the connection closes or `Control.enabled` goes off. An input over 4 MiB fails, and Afterglow drops it. |
| `afterglow ctl overlay --title` | 512 UTF-16 units | `afterglow ctl` exits with status 2 before it connects. |
| `stdin` of the `overlay` call | The request line of 1 MiB | The socket closes the connection. |
| `stdout` of an overlay's result | 1 MiB of UTF-8 | The text is cut, and `truncated` is true. |
| `aglow run` time to get the list of commands | 10 seconds | `aglow run` stops with exit status 1. The query to the terminal, the connection and `list` share this time. `aglow run` waits for the replies of `input` and for the end of a run without a limit. It does not wait for the reply of `cancel` or `ack`. |
| `input` part that `aglow run` sends | 512 KiB of JSON string | `aglow run` sends longer input in parts. |
| Runs whose input waits for `run`, on one connection | 16 | `input` fails. |
| Input that waits for `run`, in all connections | 64 MiB of UTF-8 | `input` fails. |
| Standard input of one run | `Scripts.commandStdinLimit` | `input` fails with `INPUT_TOO_LARGE`. `aglow run` exits with status 2. |
| Output of the runs of one connection that the client did not acknowledge | 4 MiB of event lines, and one line more | The rest of the output waits in Afterglow. The output of a run that ended does not count. See [flow control](#flow-control). |
| Output that waits for clients, in all runs | 256 MiB in memory | The run whose output would go past it ends with exit status 1. |
| Arguments of `aglow run` | One request of 1 MiB | `aglow run` exits with status 2 before it connects. |
| Arguments of one run | 256 | `aglow run` exits with status 2 before it connects. A `run` call with more fails with `CALL_FAILED`. |
| One argument of a run | 4096 UTF-16 units | `aglow run` exits with status 2 before it connects. A `run` call with a longer argument fails with `CALL_FAILED`. |
| The directory of a run | 4096 UTF-16 units | `aglow run` exits with status 2 before it connects. A `run` call with a longer directory fails with `CALL_FAILED`. |
| `run` calls that wait, on one connection | 256 | `run` fails with `CALL_FAILED`. |
| `setTitle` title | 256 UTF-16 units | The title is cut. |
| `setTabTitle` title | 256 UTF-16 units | The title is cut. |
| The cells of `setWindowState` | 10000 columns and 10000 rows | The call fails. `afterglow ctl window` exits with status 2 before it connects. A size under 4 columns or 2 rows gets room for 4 columns and 2 rows. |
| The text of `stdin_text` | 1 MiB of UTF-8, with the escape sequences of `stdin_ansi` | The text is cut as `getText` cuts it for its scope. |
| User variables of a pane | 256 names | `setUserVar` with a new name fails. A launch with more `vars` fails. A new name from the program (OSC 1337 `SetUserVar`) is ignored, and Afterglow logs a warning. |
| Keys of one `sendKeys` call | 4096 | The call fails, and no key goes. `afterglow ctl send-key` exits with status 2 before it connects. |
| Cells of one `resizePane` call | 10000 | The call fails. `afterglow ctl resize` exits with status 2 before it connects. |
| The amount of a `scroll` call | 1000000000 up or down | The call fails. `afterglow ctl scroll` exits with status 2 before it connects. |
| The `cmdline` of `foreground` in `listPanes` | 4096 bytes of the process's arguments | The last argument that goes past the limit is cut, and the arguments after it are left out. |
| `notify` title | 256 UTF-16 units | The title is cut. |
| `notify` body | 2048 UTF-16 units | The body is cut. |
| Wait for the screen and the history of a pane of a mux session, before `getText`, a screenshot or a script read of its text. Only for a pane that you cannot see, or that shows again before its screen came. | 5 seconds | `getText` with the scope `scrollback`, `last-output` or `since` fails with `TRY_AGAIN`. Other reads get the text that the window has, which can be older. The window does not draw or take input while it waits. |

`screenshot` has no size limit.
A reply with a long scrollback can take more than the 10 seconds of `afterglow ctl`.
A screenshot of a large window also takes time, because Afterglow waits for a frame and encodes the PNG.
For a pane of a mux session that you cannot see, `getText` and `screenshot` first get the current screen and history from the daemon.
They do this also for a pane that shows again before its screen came.
The script effects `read_text`, `read_region` and `semantic_regions` do this too (see [session panes](MUX.md#session-panes)).

Text that `afterglow ctl send-text` sends in parts arrives as separate inputs.
Keys and other clients can type between two parts.

`afterglow ctl send-text --stdin` types standard input as it is.
It refuses standard input that is not UTF-8 text. It then exits with status 2 and sends nothing.

`afterglow ctl paste` takes its text as `send-text` does, with the same escapes, `--raw` and `--stdin`.
It sends the text in one `paste` call.

## See also

- [Pane movement and project commands](PROJECTS.md)
- [Shader signals and parameters](SHADERS.md)
- [Luau scripting](SCRIPTING.md)
- [All configuration keys](CONFIGURATION.md)

`afterglow --help` lists the launch options of the application.
`afterglow --config-reference` prints the runtime configuration schema.
Use the option alone.
This command does not open a window or read the user configuration.
