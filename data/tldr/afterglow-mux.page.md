# afterglow-mux

> Create, attach, detach, rename, list and end persistent sessions of the mux daemon.
> Each command except `server` also accepts `--ssh DESTINATION` for the daemon on another host.

- Run the daemon in the foreground:

`afterglow mux server`

- Create a session and show it in a window:

`afterglow mux new`

- Create a named session:

`afterglow mux new --name {{name}}`

- Create a session without opening a window:

`afterglow mux new --detach -- {{command}}`

- Create an agent session:

`afterglow mux new --agent`

- Show a session in a window:

`afterglow mux attach {{name}}`

- Show the session that a window showed last:

`afterglow mux attach --last`

- Attach but refuse to take over a window that already shows it:

`afterglow mux attach {{name}} --no-takeover`

- Close a session's window while the session keeps running:

`afterglow mux detach {{name}}`

- Give a session a new name:

`afterglow mux rename {{old_name}} {{new_name}}`

- List sessions with their state, tabs, panes, age and agent flag:

`afterglow mux ls`

- List sessions as JSON:

`afterglow mux ls --json`

- End a session and its programs:

`afterglow mux kill {{name}}`

- End a session without the confirmation question:

`afterglow mux kill {{name}} --force`

- End every session:

`afterglow mux kill --all`

- Work with sessions on another host:

`afterglow mux ls --ssh {{destination}}`

- Create a session on another host:

`afterglow mux new --ssh {{destination}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
