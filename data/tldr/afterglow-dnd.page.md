# afterglow-dnd

> Drag files and data out of the terminal, and drop files and data into it, even over SSH.
> Files on the command line are offered as `text/uri-list`; data on standard input is offered as `text/plain`.
> Press Ctrl+C to quit, which cancels a drag in progress.

- Offer files for dragging:

`afterglow dnd {{file.png}} {{file.txt}}`

- Offer a file as a specific MIME type:

`afterglow dnd --drag image/jpeg:{{picture.jpg}}`

- Offer standard input as text:

`{{command}} | afterglow dnd --drag text/plain:-`

- Write dropped text to a file:

`afterglow dnd --drop text/plain:{{dropped.txt}}`

- Refuse a type that is dropped:

`afterglow dnd --drop text/uri-list:`

- Put dropped files in a directory instead of the working directory:

`afterglow dnd --drop-dest {{directory}}`

- Accept drops anywhere in the window as copies:

`afterglow dnd --drop-anywhere=copy`

- Accept drops anywhere as moves:

`afterglow dnd --drop-anywhere=move`

- Ask before a drop replaces existing files:

`afterglow dnd --confirm-drop-overwrite`

- Change how long that question waits:

`afterglow dnd --confirm-drop-timeout {{10}}`

- Always copy the data of dropped local files:

`afterglow dnd --copy-mode=independent`

- Show an image under the pointer while dragging:

`afterglow dnd --drag-thumbnail {{image.png}} --drag-thumbnail-size {{256}}`

- Exit after the first completed drop:

`afterglow dnd --exit-on=drop-finish`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
