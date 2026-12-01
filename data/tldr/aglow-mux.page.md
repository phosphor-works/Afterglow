# aglow-mux

> Run the daemon that serves the sessions of `afterglow mux`, in the foreground.
> The daemon listens on `$XDG_RUNTIME_DIR/aglow-mux/socket` and on `$XDG_STATE_HOME/aglow-mux/ID.sock`.
> It ends when no session is left, and after 10 seconds when no session starts.

- Run the daemon in the foreground:

`aglow-mux`

- Show the version and protocol:

`aglow-mux --version`

- Show the usage:

`aglow-mux --help`

- Carry one connection to the local daemon on standard input and output:

`aglow-mux proxy`

- Start the daemon first if none is running:

`aglow-mux proxy --start`

- Write frame statistics as JSON on SIGUSR1:

`AGLOW_MUX_STATS={{/tmp/mux-stats.json}} aglow-mux`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
