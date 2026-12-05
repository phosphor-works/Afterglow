# afterglow-ctl

> Control a running Afterglow from the shell without opening a window.
> Syntax: `afterglow ctl [--socket PATH | --session NAME] [--pane N] COMMAND`.
> The `--pane` option takes precedence over `AFTERGLOW_PANE_ID` and the focused pane; text after `--` is used by commands that take a command line.

- List panes with their window, tab, shell, title and directory:

`afterglow ctl ls`

- List panes as JSON:

`afterglow ctl ls --json`

- Act on a specific pane:

`afterglow ctl --pane {{2}} {{command}}`

- Act on the instance of a socket:

`afterglow ctl --socket {{/path/to/socket}} {{command}}`

- Act on a mux session:

`afterglow ctl --session {{name}} {{command}}`

- Watch control events as JSON lines:

`afterglow ctl watch`

- Include text changes in the event stream:

`afterglow ctl watch --text-changes`

- Show script and package diagnostics:

`afterglow ctl scripts`

- Let scripts make render graphs again after a lost GPU device:

`afterglow ctl scripts --clear-strikes`

- List saved projects:

`afterglow ctl projects`

- Run a command at the pane's empty shell prompt and print its output:

`afterglow ctl run -- {{command}} {{argument}}`

- Wait for a command to finish:

`afterglow ctl wait --until finished`

- Wait for matching text:

`afterglow ctl wait --until text --pattern {{regex}}`

- Wait for output to be quiet for a while:

`afterglow ctl wait --until quiet --quiet-ms {{1000}}`

- Type text into the pane:

`afterglow ctl send-text {{text}}`

- Type text with escape sequences such as `\n`:

`afterglow ctl send-text '{{first line}}\n{{second line}}'`

- Type text read from standard input:

`{{command}} | afterglow ctl send-text --stdin`

- Paste text as a window paste:

`afterglow ctl paste {{text}}`

- Send a key by name:

`afterglow ctl send-key {{ctrl+c}}`

- Send a key and wait for matching text:

`afterglow ctl send-key {{Return}} --wait-text {{regex}}`

- Print the text on the screen:

`afterglow ctl get-text --screen`

- Print scrollback with escape sequences:

`afterglow ctl get-text --scrollback --ansi`

- Print the current selection:

`afterglow ctl get-text --selection`

- Save the pane as a PNG:

`afterglow ctl screenshot {{out.png}}`

- Write a window screenshot to standard output:

`afterglow ctl screenshot --window - > {{out.png}}`

- Split the pane to the right:

`afterglow ctl split --right`

- Split downward and run a command in the new pane:

`afterglow ctl split --down -- {{command}}`

- Open a tab in a directory:

`afterglow ctl new-tab --cwd {{directory}}`

- Open a window with a command:

`afterglow ctl new-window -- {{command}}`

- Move the pane beside another pane:

`afterglow ctl move-pane {{target}} {{right}}`

- Move the pane's tab into a new window:

`afterglow ctl detach-tab`

- Move the pane's tab to the first place in its window:

`afterglow ctl move-tab {{0}}`

- Focus the pane, or a neighbor:

`afterglow ctl focus --direction {{left}}`

- Close the pane:

`afterglow ctl close`

- Set the pane title:

`afterglow ctl set-title {{title}}`

- Set the tab title:

`afterglow ctl set-tab-title {{title}}`

- Set the window title:

`afterglow ctl set-window-title {{title}}`

- Move a pane edge by a number of cells:

`afterglow ctl resize --direction {{right}} --cells {{5}}`

- Scroll to the top of the scrollback:

`afterglow ctl scroll --top`

- Scroll back a number of pages:

`afterglow ctl scroll --pages {{-2}}`

- Print the pane colors as JSON:

`afterglow ctl colors --json`

- Apply a theme to the pane:

`afterglow ctl set-colors {{theme}}`

- Restore the configured colors:

`afterglow ctl set-colors --reset`

- Change the font size relative to the current size:

`afterglow ctl set-font-size +{{2}}`

- Set the window opacity:

`afterglow ctl set-opacity {{0.9}}`

- Set an OSC 1337 user variable:

`afterglow ctl set-user-var {{NAME=value}}`

- Signal the foreground program:

`afterglow ctl signal-program {{INT}}`

- Make the window fullscreen:

`afterglow ctl window --fullscreen`

- Set the window size in cells:

`afterglow ctl window --size {{120x40}}`

- Set a shader signal on a channel from 0 to 7:

`afterglow ctl signal {{0}} {{1.0}}`

- Send a desktop notification from the pane:

`afterglow ctl notify {{title}} {{body}}`

- Open a directory, optionally with a saved layout:

`afterglow ctl open-directory {{path}} --layout {{name}}`

- Save the window layout as a project:

`afterglow ctl save-project {{name}}`

- Open a saved project:

`afterglow ctl open-project {{name}}`

- Run a keybind action or a script command:

`afterglow ctl action {{split_right}}`

- Run a program over the pane and print its result:

`afterglow ctl overlay -- {{command}}`

- Size and position an overlay:

`afterglow ctl overlay -w {{60%}} -h {{20%}} --position {{bottom}} -- {{command}}`

- List the socket targets of the connection:

`afterglow ctl list`

- Print a target's JSON Schema:

`afterglow ctl schema {{target}}`

- Call a function of a socket target:

`afterglow ctl call {{target.function}} --arg {{name=value}}`

- Subscribe to a signal as JSON lines:

`afterglow ctl subscribe {{target.signal}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
