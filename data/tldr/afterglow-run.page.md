# afterglow-run

> Run a command of a script in a running Afterglow and print its output.
> Without arguments, list the script IDs. The command acts on `--pane N`, else on this shell's pane, else on the focused pane.
> Standard input is passed to the command only when it is not a terminal.

- List the commands of the scripts:

`afterglow run`

- List the commands of one script:

`afterglow run {{script-id}} --help`

- Run a command of a script:

`afterglow run {{script-id}} {{command}} {{argument}}`

- Run a command on a specific pane:

`afterglow run --pane {{2}} {{script-id}} {{command}}`

- Do not pass standard input to the command:

`afterglow run --no-stdin {{script-id}} {{command}}`

- Print script IDs for shell completion:

`afterglow run --complete`

- Print a script's commands as `COMMAND<TAB>SUMMARY` lines:

`afterglow run --complete {{script-id}}`

- Print the commands of all scripts for completion:

`afterglow run --complete --all`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
