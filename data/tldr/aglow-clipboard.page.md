# aglow-clipboard

> Read and write the system clipboard with any MIME type, also over SSH.
> With no files, aglow is a filter: standard input goes to the clipboard, or `--get-clipboard` writes the clipboard to standard output.
> With files, the MIME type comes from the file name or from `--mime`.

- Copy standard input to the clipboard:

`{{command}} | aglow clipboard`

- Write the clipboard to standard output:

`aglow clipboard --get-clipboard`

- Write the clipboard to files:

`aglow clipboard --get-clipboard {{notes.txt}} {{picture.png}}`

- Copy a file to the clipboard:

`aglow clipboard {{picture.png}}`

- Give a file an explicit MIME type:

`aglow clipboard --mime text/plain {{file}}`

- Read the first textual type from the clipboard:

`aglow clipboard --get-clipboard --mime 'text/*' {{text.txt}}`

- List the types on the clipboard:

`aglow clipboard --get-clipboard --mime . /dev/stdout`

- Treat two MIME types as the same data:

`aglow clipboard --alias text/plain=text/x-rst {{file.rst}}`

- Use the primary selection instead of the clipboard:

`aglow clipboard --use-primary --get-clipboard`

- Wait until a terminal using OSC 52 has the data:

`{{command}} | aglow clipboard --wait-for-completion`

- Give a password for the terminal's permission prompt:

`aglow clipboard --password text:{{secret}} --human-name {{my-tool}} {{file}}`

- Change how long to wait for the terminal's answer:

`aglow clipboard --detection-timeout {{5}} {{file}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
