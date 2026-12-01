# aglow

> Kitty's terminal protocols from the command line: file transfer, drag and drop, images, clipboard and script commands.
> Works in Afterglow, kitty and other supporting terminals, also over SSH.
> Commands: transfer, dnd, icat, clipboard, run, remote-prune.

- Show the version of aglow and its protocol:

`aglow --version`

- Show the available commands:

`aglow --help`

- Show the options of one command:

`aglow help {{command}}`

- Copy a file to the computer of the terminal:

`aglow transfer {{file}} {{/path/on/the/terminal/computer}}`

- Show an image in the terminal:

`aglow icat {{image.png}}`

- Copy standard input to the clipboard:

`{{command}} | aglow clipboard`

- Run a command of a script in the running Afterglow:

`aglow run {{script-id}} {{command}}`

- Offer files for dragging out of the terminal:

`aglow dnd {{file.png}} {{file.txt}}`

- Remove the sockets of ended ssh sessions:

`aglow remote-prune {{directory}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
