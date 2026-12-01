# afterglow-clipboard

> Read and write the system clipboard with any MIME type, also over SSH.
> With no files, afterglow is a filter: standard input goes to the clipboard, or `--get-clipboard` writes the clipboard to standard output.
> With files, the MIME type comes from the file name or from `--mime`.

- Copy standard input to the clipboard:

`{{command}} | afterglow clipboard`

- Write the clipboard to standard output:

`afterglow clipboard --get-clipboard`

- Write the clipboard to files:

`afterglow clipboard --get-clipboard {{notes.txt}} {{picture.png}}`

- Copy a file to the clipboard:

`afterglow clipboard {{picture.png}}`

- Give a file an explicit MIME type:

`afterglow clipboard --mime text/plain {{file}}`

- Read the first textual type from the clipboard:

`afterglow clipboard --get-clipboard --mime 'text/*' {{text.txt}}`

- List the types on the clipboard:

`afterglow clipboard --get-clipboard --mime . /dev/stdout`

- Treat two MIME types as the same data:

`afterglow clipboard --alias text/plain=text/x-rst {{file.rst}}`

- Use the primary selection instead of the clipboard:

`afterglow clipboard --use-primary --get-clipboard`

- Wait until a terminal using OSC 52 has the data:

`{{command}} | afterglow clipboard --wait-for-completion`

- Give a password for the terminal's permission prompt:

`afterglow clipboard --password text:{{secret}} --human-name {{my-tool}} {{file}}`

- Change how long to wait for the terminal's answer:

`afterglow clipboard --detection-timeout {{5}} {{file}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
