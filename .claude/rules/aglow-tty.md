---
paths:
  - "tools/aglow/**"
  - "afterglow/src/shell/**"
  - "afterglow/src/desktop/**"
  - "libs/afterglow-proto/**"
  - "afterglow/tests/**"
---

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# aglow TTY and tmux isolation

`aglow transfer`, `dnd`, `icat`, `clipboard` and `run`, and the matching `afterglow` subcommands, open `/dev/tty`,
which is the user's own terminal pane.

- `aglow run` queries `/dev/tty` for an ssh session socket (OSC 24569). Inside tmux, it runs `tmux display-message` on
  the user's tmux server.
- Inside tmux, `aglow icat` sets `allow-passthrough` on the user's tmux pane. Passing `--passthrough=tmux` does this
  even when `TMUX` is unset.
- Run these commands only inside a pseudo-terminal that a test creates (`clipboard_pty.py`, `run_pty.py`,
  `DragDropTest.cpp`). For `aglow icat`, piping stdout with the flags of `icat_decode.py` is also safe.
- Always unset `TMUX` and never pass `--passthrough=tmux`, unless the test runs inside the private tmux server of
  `tmux_pty.py`.
