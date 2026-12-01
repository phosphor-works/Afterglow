# afterglow-transfer

> Transfer files over the TTY device, between this computer and the computer of the terminal.
> The `download` and `send` directions copy from here to the terminal's computer; `receive` and `upload` copy the other way.
> Relative paths start in the working directory here and in the home directory on the terminal's computer.

- Copy a file to the terminal's computer:

`afterglow transfer {{file}} {{/path/on/the/terminal/computer}}`

- Copy a file from the terminal's computer:

`afterglow transfer --direction=receive {{/path/on/the/terminal/computer}} {{local-file}}`

- Copy a directory with its contents:

`afterglow transfer {{directory}} {{/path/on/the/terminal/computer/}}`

- Copy several files into a directory on the other computer:

`afterglow transfer {{file1}} {{file2}} {{/directory/on/the/terminal/computer/}}`

- Copy files to the same paths on the other computer:

`afterglow transfer --mode=mirror {{file}} {{other-file}}`

- Show each destination and ask before any data moves:

`afterglow transfer --confirm-paths {{file}} {{destination}}`

- Send a password that skips the terminal's permission prompt:

`afterglow transfer --permissions-bypass ./{{password-file}} {{file}} {{destination}}`

- Read that password from standard input:

`{{command}} | afterglow transfer --permissions-bypass - {{file}} {{destination}}`

- Send only the changes to files that already exist:

`afterglow transfer --transmit-deltas {{file}} {{destination}}`

- Do not compress already compressed data:

`afterglow transfer --compress=never {{archive.zip}} {{destination}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
