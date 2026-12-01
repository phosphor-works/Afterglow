# aglow-run

> Run a command of a script in a running Afterglow and print its output.
> Without arguments, list the script IDs. The command acts on `--pane N`, else on this shell's pane, else on the focused pane.
> Standard input is passed to the command only when it is not a terminal.

- List the commands of the scripts:

`aglow run`

- List the commands of one script:

`aglow run {{script-id}} --help`

- Run a command of a script:

`aglow run {{script-id}} {{command}} {{argument}}`

- Run a command on a specific pane:

`aglow run --pane {{2}} {{script-id}} {{command}}`

- Do not pass standard input to the command:

`aglow run --no-stdin {{script-id}} {{command}}`

- Print script IDs for shell completion:

`aglow run --complete`

- Print a script's commands as `COMMAND<TAB>SUMMARY` lines:

`aglow run --complete {{script-id}}`

- Print the commands of all scripts for completion:

`aglow run --complete --all`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
