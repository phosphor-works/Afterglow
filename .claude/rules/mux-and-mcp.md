---
paths:
  - "mux/**"
  - "afterglow/src/mux/**"
  - "afterglow/src/mcp/**"
  - "afterglow/src/control/**"
  - "afterglow/tests/**"
---

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Mux, MCP and SSH daemon isolation

The user runs `aglow-mux` on this desktop to hold their terminal sessions. Its sockets live in
`$XDG_RUNTIME_DIR/aglow-mux` and `$XDG_STATE_HOME/aglow-mux`, which do not depend on `WAYLAND_DISPLAY`. A nested KWin
does not isolate them. Older builds use `afterglow-mux` in every socket and unit name, and the same rules apply.

- Isolate every mux or MCP command with private `XDG_RUNTIME_DIR` and `XDG_STATE_HOME` directories under `/tmp`
  (`mux/tests/TestDaemon.h`, `afterglow/tests/mcp_session.py`), and kill every session that you start.
- Commands that reach the user's mux daemon without private XDG directories include `afterglow mux` (every subcommand
  except `--help`), `afterglow ctl --session`, `aglow-mux`, `afterglow mcp` (every run except `--help`),
  `afterglow --mux-attach NAME`, any project with `"session": true` (`Switch Project`, `afterglow ctl open-project`,
  the `open_project` effect), and `launch.newWindow` with a `session`.
- When testing `afterglow mcp`, also set private `XDG_CONFIG_HOME` and `HOME` under `/tmp` because `save_project`
  writes to the configuration's `projects` folder.
- You may use the MCP server of the user's installed `afterglow` on its agent session. Never register or launch
  `afterglow mcp` from `build/`: it starts an `aglow-mux` from `build/` that the next build breaks.
- `afterglow mux new --ssh`, the hidden `--mux-host DESTINATION`, and `launch.newWindow` with `sessionHost` reach the
  user's daemon on another host with the user's ssh keys, even under private XDG directories. They create or join
  `afterglow-ssh-%C` in `XDG_RUNTIME_DIR`, and `afterglow mux new --ssh` installs terminfo on the remote host. Always
  use a fake ssh binary in tests.
- `afterglow mux new` without `--detach`, `afterglow mux attach`, and `--mux-attach` also open a window on the display,
  and closing that window ends the session. Run them only with private XDG directories and a nested KWin.
- Never stop, restart or mask `aglow-mux.service` or `afterglow-mux.service`, and never remove files inside the user's
  `aglow-mux` or `afterglow-mux` socket directories.
- Clear `AFTERGLOW_PANE_ID` and `AFTERGLOW_SESSION` when running `afterglow ctl` against a test socket. With
  `AFTERGLOW_SESSION` set, `afterglow ctl` treats `AFTERGLOW_SOCKET` as a mux daemon socket.
