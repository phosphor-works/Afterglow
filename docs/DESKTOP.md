<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Desktop integration

This page tells users how Afterglow works with the desktop. It covers accessibility, input methods, file and text drops, downloads and uploads, notifications, the `aglow` client, Kitty file transfer and Kitty drag and drop.

## Accessible terminal text

Each visible pane in the current tab is a terminal text object under its window in Qt accessibility and Linux AT-SPI.
Screen readers can query viewport text, UTF-16 cursor and selection offsets, character geometry and text changes.
The text keeps grapheme clusters and soft wraps.
AT-SPI selection changes update the terminal selection.
Tab changes, splits and zoom update the exposed pane list. Scrolling updates the text view.
Afterglow does not expose background tabs or panes that zoom hides.
While the pane overview is open, Afterglow exposes every pane of the current tab, also a pane that zoom hides.
The geometry of each pane is then its place in the split layout, not its card.
Qt Quick controls expose tab activation and the history scrollbar.

### Pane actions

Each pane object has an action interface.
Its actions are the command palette actions that act on that pane or start from it.

| Action | Effect |
| --- | --- |
| `Show Menu` | Opens the pane's context menu at its cursor. This is the first action. |
| A palette action | Runs the action in that pane, as its keybinding does. |
| `Set Focus` | Asks for the keyboard focus for the pane and its window. The compositor can refuse the window activation. This is the last action. |

| Group | Pane actions |
| --- | --- |
| Text | Copy, Copy as HTML, Paste, Select All, Find…, Keyboard Copy Mode, Select Text or File Reference, Open a URL on Screen, Copy a URL on Screen, Insert Unicode Character |
| Terminal | Clear Screen and Scrollback, Clear Scrollback, Save Scrollback…, Reset Terminal, Change Pane Title…, Notify When the Next Command Finishes, Monitor for Activity, Monitor for Silence, Read-Only, View Last Command Output in Pager, View First Command Output on Screen in Pager, View Last Visited Command Output in Pager |
| Scroll | Scroll Page Up, Scroll Page Down, Scroll to Top, Scroll to Bottom, Jump to Previous Prompt, Jump to Next Prompt |
| Layout | Split Right, Split Down, Split Left, Split Up, Resize Pane Left, Resize Pane Right, Resize Pane Up, Resize Pane Down, Swap Pane Left, Swap Pane Right, Swap Pane Above, Swap Pane Below, Focus Pane Left, Focus Pane Right, Focus Pane Above, Focus Pane Below, Close Pane, Close Other Panes, Zoom Pane |
| Move and open | Move Pane to New Tab, Move Pane to New Window, New Tab, New Window |

New Tab and New Window start in the directory of the pane, when the `Window.workingDirectory` setting allows it.
In the window of a mux session, Move Pane to New Window moves the pane to a new session in a new window (see [MUX.md](MUX.md#move-panes-and-tabs)).
New Window opens a window outside the session.

The other palette actions act the same from every pane.
They switch, move, detach and close tabs, close the window, change the font and switch to fullscreen.
They also equalize and rotate splits, and open the overview, shaders, projects, the configuration and the palette.
End Script Key Mode is not a pane action.
Use the command palette or the tab bar for these actions.
Script commands are not pane actions.
Run them from the command palette, the context menu or a key binding.

The name of a pane action is its title in the command palette, for example `Split Right`.
A screen reader says this name.
The key bindings of a pane action are the keys that the palette shows for it.
An action runs in the pane whose object you use, also when another pane has the focus.
Afterglow first shows the window and the tab of the pane, and gives the pane the focus.
Confirmations, such as the close confirmation, show as they do for a key.
When an action has nothing to do, its key goes on to the program, but the accessible action does nothing.
For example, Scroll Page Up does nothing in a full-screen program, and Zoom Pane does nothing in a tab with one pane.

Pane actions do nothing while a prompt, a menu, the palette, the search field or a keyboard mode has the keys.
Keyboard modes are the overview, copy mode, URL hints, Unicode input and a script's key mode.
Then keys cannot run an action, and an action from outside would replace the answer that the prompt waits for.

### Docked areas

Each [docked area](SCRIPTING.md#docked-areas) that shows is an object under its window.
This includes the areas of the panes that show in the current tab, while the pane overview is closed.
The geometry of a pane object does not include the areas of that pane.
An area with items is a toolbar. An area without items is read-only static text.
Its name is the text of the area, one line for each row.
Each run with an `item` that takes cells is a button in the area.
Adjacent runs on one row with the same `item` are one button.

| Button property | Value |
| --- | --- |
| Name | The text of the button cells, without leading and trailing spaces. When that text is empty, the `item`. |
| State | Not focusable. The keyboard stays with the panes. |
| Geometry | The cells of the button |
| Action | `Press` sends `on_dock_click` with `button` set to `left`, as a left click does. |

`Press` does nothing when a prompt, a menu or another part of the window controls covers the button, as for a click.
Each press counts toward the handler call limit of the script.
A mouse click does not count.

New text for the same items renames the buttons.
When items come, go or change their order, the area gets new buttons.
An area with `tab_bar` hides the tab bar.
Its script can show the tabs as buttons in the area, as the tab line package does.
When the area has no tab buttons, use the tab keybindings.

### Terminal text

The accessible document contains the viewport. Scroll to read older content.
Afterglow reports a cursor outside the viewport as absent.
Terminal output is read-only.
Accessibility cannot rewrite output or move the shell's editing cursor through a document offset.
A rectangular selection reports the range that contains it.
The behavior depends on the AT-SPI service and the screen reader of the desktop.
The acceptance test checks public AT-SPI interfaces. It does not certify every screen reader.

When output scrolls the viewport, the text-change events remove the lines that left the top and insert only the new text.
A screen reader that speaks inserted text then reads the new output, not the whole viewport.

AT-SPI uses a separate D-Bus bus, the accessibility bus.
While accessibility is active, any client on that bus can read the viewport text, as with other toolkits.
Any client on it can also run the pane actions, for example Paste, Close Pane and New Window, and press docked-area buttons.
The access settings of the control socket (`Control.enabled`, `Control.allowReadText`) and of scripts do not apply to these clients.

## Input methods and directionality

Preedit text keeps grapheme clusters.
Committed text uses the normal terminal input path.
Focused control editors get their own composition events.
They report their own surrounding text and cursor geometry.

Input methods can query the live cursor row, surrounding text, UTF-16 cursor offset and cursor rectangle.
These queries work while you scroll the viewport into the history.
The context is read-only. Afterglow rejects requests to replace surrounding text.
In a terminal that an application controls, Delete or Backspace cannot safely represent arbitrary replacement ranges.

Afterglow does not request a Latin language preference.
Predictive text and automatic capitalization stay off.
The context contains only displayed cells. Afterglow does not make up password contents.

`Terminal.bidi` turns on optional bidirectional layout on eligible main screens.
Selection, pointer targeting and accessible geometry follow visual cell order.
See [bidirectional text](BIDI.md) for choices and limits.

## Drop files and text into a pane

Drag local files or directories from a file manager onto a pane.
A drop that holds a `file` URL is a file drop.
Afterglow focuses that pane and inserts absolute paths quoted for Bash, Zsh and Fish.
Paths use the normal bracketed-paste encoder. Afterglow does not append Enter.
Afterglow rejects drops while the overview, the command palette, the search bar, a menu, a prompt or a dialog is open.
It also rejects drops on a pane that stays open after its program ended or could not start.
When the program does not accept drops, Afterglow rejects a drag that offers only a move, because a paste copies.

| Item | Limit | At the limit |
| --- | --- | --- |
| Local paths per drop | 256 | Afterglow rejects the entire drop and inserts nothing. |
| Quoted UTF-8 text per drop, including separators | 1 MiB | Afterglow rejects the entire drop and inserts nothing. |

These items also reject the entire drop:

- URLs of other schemes in a file drop, and `file` URLs with a host other than `localhost`.
- Relative paths.
- Names with control characters (C0, DEL or C1) or format characters such as bidirectional overrides.

Afterglow escapes quotes and backslashes in a name outside the single quotes, so Bash, Zsh and Fish read the same path.
A local path dropped into SSH stays a local path. The drop does not upload a file.
Use `aglow transfer`, `scp` or another transfer tool for uploads.

Afterglow focuses the pane and pastes text that you drop on it, from another application or
[from another pane](INPUT.md#drag-selected-text-out-of-a-pane).
The text has the [limit and the question of a paste](INPUT.md#paste).
The program gets the text with no paste event (OSC 5522), because the text is not on the clipboard.
A file drop that Afterglow rejects pastes nothing.
A drop of other URLs, such as a link from a browser, pastes its text, as in Kitty.
When the program in the pane accepts drops ([Kitty drag and drop](#kitty-drag-and-drop)), the program gets the text.
A selection that you drop on its own pane does nothing. A program's drag that you drop on its own pane does not paste.

## Receive a file from a terminal application

A program sends a file with OSC 1337 `File` or `MultipartFile`, as iTerm2's `it2dl` does.
Downloads use `inline=0`, which is also the default.

Afterglow asks before the data of the file comes, as iTerm2 does.
The question shows the name of the file. When the program declares a `size` above 0, the question also shows the size.
The program waits until you answer.

| Choice | Result |
| --- | --- |
| **Save to *folder*** | Afterglow saves the file in `Terminal.downloadDirectory`, the download folder of the desktop by default. A name that is taken gets a number, for example `name (1).txt`. When the names up to `name (999).txt` are all taken, Afterglow refuses the download and shows a notice. |
| **Save As…** | You choose a file in a Save dialog. |
| **Refuse** | The program goes on, and its data goes nowhere. |

The question starts on **Refuse**, so a Return that you type for the shell refuses.
`Terminal.downloads` sets the policy:

| Value | Policy |
| --- | --- |
| `ask` | Ask for each download. This is the default. |
| `allow` | Save in `Terminal.downloadDirectory` with no question. |
| `deny` | Refuse each download. |

`Terminal.downloadDirectory` is an absolute path, `~`, or a path that starts with `~/`.
Afterglow reports another value as a problem of the configuration, and uses the download folder of the desktop.

The data goes into `name.part` next to the file while it comes. When `name.part` is taken, the data goes into `name.N.part`.
When the whole file came, the part file becomes `name`.
A refused, cut or invalid download leaves no file.
A notification tells you where the file is, or why Afterglow did not save it.
The interface works over SSH transports that pass OSC sequences through.

From a source checkout, run the example client:

```sh
python3 examples/compatibility/download.py /path/to/report.txt
```

A download has no size limit. Its data goes to the file as it comes, not into memory.
Up to 8 MiB of data can wait for the disk. When more waits, Afterglow reads no more output of the pane until it has written half of it.
More data than the declared `size`, or less, or invalid base64, stops the download, and the file goes.
A download without a declared `size`, or with a `size` of 0, has no size check.

In a mux session, the window that shows the session asks, and the data streams to it. While the window takes the data slowly, the program waits.
Without a window, the session refuses the download (see [what the daemon answers](MUX.md#what-the-daemon-answers)).
When the pane leaves the window before the whole file came, the download stops.
A notification then tells you that Afterglow did not save the file.

The suggested name uses only the basename, without control or format characters and without dots at its start.
The Save dialog asks before it replaces a file.
When you close the source pane, Afterglow refuses the download and removes its `.part` file.
The protocol has no success acknowledgment.
Afterglow does not open or execute received files automatically.

## Send files to a terminal application

A program asks for files with OSC 1337 `RequestUpload=format=tgz`, as iTerm2's `it2ul` does.
Afterglow asks you first, then the program gets the files that you choose.

| Choice | Result |
| --- | --- |
| **Choose Files…** | You choose one or more files. |
| **Choose a Folder…** | You choose a folder with all that it holds. |
| **Refuse** | The program gets Ctrl+C, as from iTerm2. |

The question starts on **Refuse**, so a Return that you type for the shell refuses.
When you close the file dialog without a choice, the program also gets Ctrl+C.
`Terminal.uploads` sets the policy. `ask` is the default. `deny` refuses each request with no question.

Only a choice of yours sends Ctrl+C, because Ctrl+C is a signal to the job in the foreground.
A request that Afterglow refuses without a question gets no answer, and the program waits until you stop it.
These requests get no answer:

- Each request while `Terminal.uploads` is `deny`.
- A request for a format other than `tgz`.
- A second request while the question of the first is open.

The program gets the files as iTerm2 sends them:

| Part | Content |
| --- | --- |
| First line | `ok` |
| Then | A tar archive compressed with gzip, in base64 lines of 76 characters. A carriage return ends each line but the last. A line feed ends the last line. |
| Last | An empty line |

Each path in the archive starts with `./`, below the deepest folder that holds all the chosen files.
A folder chosen alone is in the archive with its name.
Afterglow follows a link that you choose. The archive holds the file or the folder that the link points to.
A link in a chosen folder stays a link.
Afterglow leaves out a device, a socket or a named pipe in a chosen folder.
When you choose one of them directly, Afterglow refuses the files with a notification, and the program gets Ctrl+C.

The answer goes to the program as typed input, in one piece.
Typed input holds 32 MiB, so `Terminal.uploadLimit` sets the largest archive after compression.
The default is 16 MiB, and the maximum is 23 MiB.
The question shows the limit. The limit of the question applies, also when the setting changes before you choose the files.
Afterglow refuses files that make a larger archive, with a notification, and the program gets Ctrl+C.
When the typed input of the pane has no room for the answer, the program gets Ctrl+C, and a notification tells you why.
When the command that asked ends before the files go, nothing goes to the shell.
The question and its file dialog close when the program of the pane exits, or when shell integration reports the end of the command.
Otherwise, a notification tells you that the files did not go.
Use [`aglow transfer`](#the-aglow-client) for larger files. It resumes, and it sends only the changed parts of a file.

In a mux session, the window that shows the session asks.
Without a window, the request gets no answer, and the program waits until you stop it.
When the window goes before you answer, the next window that shows the session asks again, while the job that asked still holds the terminal.

## Hide notifications of programs

`Notifications.filters` is a list of rules, as `filter_notification` in Kitty.
Afterglow does not show a notification of a program that a rule matches.
An empty list, the default, shows every notification.

```json
{"Notifications": {"filters": ["app:\"[ng]?vim\" and not body:\"(?i)update\""]}}
```

A rule has terms of the form `field:pattern`.

| Field | Text that the pattern matches |
| --- | --- |
| `title` | The title of the notification |
| `body` | The body of the notification |
| `app` | The application name of an OSC 99 notification |
| `type` | Each type of an OSC 99 notification |

The pattern is a regular expression. It can match any part of the field.
A pattern without quotes ends at a space, or at a parenthesis that it does not open.
Put a pattern with spaces in double quotes.
In quotes, a backslash makes the next quote or backslash a plain character.

| Word | Function |
| --- | --- |
| `and` | Matches when the terms on both sides match. Terms side by side also join with `and`. |
| `or` | Matches when one of the terms on its sides matches |
| `not` | Matches when the next term does not match |
| `(` and `)` | Group terms |
| `all` | Matches every notification |

The words and the field names can be in any case.
OSC 9 and OSC 777 notifications, and program status notifications (OSC 7501), have no app and no type.
A notification that a rule matches does not count against `Notifications.rateLimit`.
When a rule matches an OSC 99 notification that replaces one on screen, the one on screen closes.
In a mux session, the rules of the window apply when the window shows the notification.

| Item | Limit | At the limit |
| --- | --- | --- |
| Groups in groups | 32 levels of parentheses | Afterglow ignores the rule, and reports it as a problem of the configuration. The other rules apply. |

Afterglow also ignores a rule that does not parse, and reports it in the same way.

## Restore the windows after a logout

With `Window.restoreAfterLogout` on, Afterglow saves its windows when you log out, restart or shut down.
The next start opens them again, when it has no command (`-e`), no directory (`-d`) and no session to show.

| Part | What comes back |
| --- | --- |
| A window | Its size, and whether it was maximized or full screen. The compositor places it. |
| A tab or a split | The layout, the sizes, the focus and the titles |
| A pane | Its screen and up to `Window.restoreScrollback` rows of history, with their styles and links. Then a line "Restored from DATE", and the shell in the last directory of the pane. |
| A pane of a mux session | The window shows the session again, with what the daemon kept. When the session ended, the window shows a shell and a note. |

What does not come back:

- A program other than the shell, because to run it again can do what it did again. A pane that ran `vim` or `ssh` gets a shell under its text.
- The quick terminal, which is a toggle, and a window of a session of another host.
- The font size of a pane, a zoomed pane and the shader pack of a pane.

| Setting | Function |
| --- | --- |
| `Window.restoreAfterLogout` | Off by default. On, Afterglow saves at the end of the desktop session and restores at the next start. |
| `Window.restoreScrollback` | The rows of history of each pane, 10,000 by default. 0 saves no text: the panes get only a shell. |

Afterglow hears the end of the session through the session monitor of the Inhibit portal.
At "query end", it holds the logout until it saved the windows, then lets it go on.
When you cancel the logout, it deletes what it saved.
Without the portal, Afterglow saves when it gets `SIGTERM` or `SIGHUP`. It does not save at a normal quit.

The windows are in `~/.local/state/phosphor-works/afterglow/restore`, in a folder for each display and configuration file.
The folders have mode 0700, and the files mode 0600, as the text of a pane can be private.
The next start deletes them after it restored the windows.

### Limits

- A start with a command, a directory or a session opens what it asks for, and keeps the saved windows for the next plain start.
- A second Afterglow with the same display and configuration saves and restores nothing.
- A saved window that does not read, or one of another version of Afterglow, restores nothing, and Afterglow deletes it with a warning in the log.

## Systemd scopes of the panes

Each pane runs its program in a systemd scope of its own, also a pane of a mux session.
When a program fills the memory, systemd-oomd then ends that pane, not every window or every session.

| Pane | Scope | Slice |
| --- | --- | --- |
| A pane of a window | `afterglow-pane-PID-N.scope`, where `PID` is the process of Afterglow | The slice of Afterglow |
| A pane of a mux session | `aglow-mux-pane-PID-N.scope`, where `PID` is the process of the daemon | The slice of `aglow-mux.service` |

The program waits before it starts until its scope holds it, so the programs that it starts at once are in the scope too.
`systemctl --user status` shows the scope of each pane.

| Setting | Function |
| --- | --- |
| `Terminal.paneScopes` | On by default. Off, the programs of the panes stay in the unit of Afterglow or of the daemon. |
| `Terminal.paneMemoryMax` | The most memory of one pane in MiB, with no swap. Past it, the kernel ends the program of that pane that uses the most memory. The other programs of the pane, such as its shell, usually go on. The kernel can end them too before the memory of the first one is free. 0, the default, sets no limit. |

A change of the settings applies to the panes that start after it.
A mux session follows the settings of the window that showed it last.

### Limits

- A scope needs a systemd user manager and a build with libsystemd (see [BUILD.md](BUILD.md)).
  Without them, the panes start without scopes. Afterglow then logs one warning in the category `afterglow.pty`, and the daemon writes one line on its standard error.
- When the user manager does not put the program in its scope within 2 seconds, the program starts without one.
- A pane of a session of another host gets a scope from the user manager of that host.
- The program of an overlay stays in the unit of Afterglow.

## The aglow client

`aglow` is a client of four Kitty protocols. These are file transfer, drag and drop, graphics and the clipboard.
This page describes each of them.
`aglow run` also runs the commands of scripts in the Afterglow on the same computer (see [script commands](CONTROL.md#script-commands)).
On a remote host, `aglow run` runs the commands that a script marks `remote`, through `afterglow ssh` (see [remote commands](CONTROL.md#remote-commands)).
It does the same in a pane of a mux session of another host (see [MUX.md](MUX.md#script-commands-in-a-session-pane)).
`aglow` is one static binary with no shared libraries.
It runs on a Linux computer of its architecture whose kernel is as new as the static C library of the build host needs.
On x86-64, the processor must also have the instruction level that the build needs.
When `readelf` is installed, the build prints both requirements, for example "needs Linux 6.1.0 or later".
When the compiler or linker flags contain `-fsanitize`, `aglow` links dynamically. See [build and install](BUILD.md#install).
Afterglow installs it next to `afterglow`. To use the protocols over SSH, install `aglow` on the remote host (see [remote hosts](#remote-hosts)).
The `kitten` client of Kitty also works with Afterglow.
`aglow transfer`, `aglow dnd`, `aglow icat` and `aglow clipboard` take the options of the `kitten` command of the same name.
The differences are in [aglow interoperability](COMPATIBILITY.md#aglow-interoperability).

| Command | Function |
| --- | --- |
| `aglow transfer` | Copies files and directories to and from the computer that runs Afterglow |
| `aglow dnd` | Drags files and data out of a pane, and receives drops |
| `aglow icat` | Shows images in the pane |
| `aglow clipboard` | Reads and writes the clipboard. With OSC 5522, it can use any MIME type. With OSC 52, it uses plain text only. |
| `aglow run` | Runs a command of a script in the Afterglow on the same computer. On a remote host, it runs the command in the Afterglow that `afterglow ssh` came from. It can also run it in the Afterglow that shows the mux session of the pane. |
| `aglow remote-prune DIR` | Removes the sockets of ended ssh sessions from `DIR`. The probe of `afterglow ssh` runs it on the remote host (see [remote commands](CONTROL.md#remote-commands)). You do not need to run it yourself, and the command list and the completions do not show it. |

`afterglow run`, `afterglow transfer`, `afterglow dnd`, `afterglow icat` and `afterglow clipboard` run the `aglow` next to `afterglow`.
When they cannot run it, they exit with one of these statuses, as a shell does:

| Status | Cause |
| --- | --- |
| 127 | There is no `aglow` next to `afterglow`, or the build has no `aglow` (`AFTERGLOW_BUILD_AGLOW=OFF`). `afterglow` also exits with 127 when it cannot read its own executable path from `/proc/self/exe`. |
| 126 | There is an `aglow` next to `afterglow`, but it cannot run. For example, it is not executable. |

`aglow --version` shows its version and the version of its protocol.
Run `aglow COMMAND --help` for the options of a command.
`aglow` with no command, or with a command that it does not know, exits with status 2.

| Example | Result |
| --- | --- |
| `aglow icat ./picture.png` | Shows an image. An animated GIF, WebP or APNG plays. |
| `aglow clipboard ./picture.png` | Copies a file to the clipboard as an image. |
| `aglow clipboard --get-clipboard --mime image/png ./copy.png` | Writes the image on the clipboard to another file. |

### Remote hosts

Afterglow does not copy `aglow` to a remote host.
Copy the static `aglow` of your build to a remote host whose kernel and processor it supports.
You can also install `aglow` on the remote host from a package.
You can also build it there with `AFTERGLOW_AGLOW_ONLY` (see [build aglow and aglow-mux alone](BUILD.md#build-aglow-and-aglow-mux-alone)).
That build needs no Qt.
With `AFTERGLOW_BUILD_MUX` on, the default, it also builds `aglow-mux`.
Then it needs PCRE2, and phosphor-channel from the pinned phosphor-libs archive, which the configuration downloads.
With `-DAFTERGLOW_BUILD_MUX=OFF`, it builds `aglow` alone and needs no Phosphor library.
For file transfer, drag and drop, images and the clipboard, the remote host needs `aglow` or `kitten`, because these are Kitty protocols.
For script commands, the remote host needs `aglow`, because `kitten` has no counterpart of `aglow run`.
`aglow run` there runs the script commands that are marked `remote` when `Terminal.sshRemoteCommands` is on.
See [remote commands](CONTROL.md#remote-commands).

### aglow icat

`aglow icat` shows PNG, APNG, JPEG, GIF, WebP, BMP, TIFF and netPBM (PBM, PGM, PPM and PAM) images.
It decodes PNG, JPEG and WebP with libpng, libjpeg-turbo and libwebp, which the build includes. It decodes GIF, BMP, TIFF and netPBM with readers of its own.
Of a TIFF or netPBM file with more than one image, it shows the first image.
It does not show these images:

| Format | Images that it does not show |
| --- | --- |
| BMP | Without ImageMagick, or with `--engine builtin`, a BMP with JPEG or PNG data in it. Without ImageMagick, or with `--engine builtin`, a BMP with run-length encoding that does not fit its depth. RLE8 shows only at 8 bits, and RLE4 only at 4 bits. See [other formats and URLs](#other-formats-and-urls). A BMP with a depth other than 1, 4, 8, 16, 24 or 32 bits. A BMP with color masks (BITFIELDS) at a depth other than 16 or 32 bits, or with another compression. |
| JPEG | A JPEG with a sample size other than 8 bits. A progressive JPEG with more than 1,000 scans. |
| PNG | Apple's CgBI PNG. |
| TIFF: compression | A compression other than none, LZW, Deflate (8 and 32946) and PackBits, for example JPEG. The LZW of before TIFF 6. |
| TIFF: samples | Samples in planes of their own. Samples that are not unsigned integers of one size, such as signed or floating-point samples. More than 8 samples in a pixel. |
| TIFF: color | A photometric interpretation other than white is zero, black is zero, RGB, palette and CMYK. A gray depth other than 1, 2, 4, 8 or 16 bits. A palette depth other than 1, 2, 4 or 8 bits. A palette image with more than one sample in a pixel, such as a palette image with alpha. An RGB or CMYK depth other than 8 or 16 bits. A color map that does not have 3 × 2^bits entries. |
| TIFF: predictor | A predictor other than none and horizontal (2). The horizontal predictor shows only at 8 and 16 bits. |
| TIFF: layout | Strips or tiles with a side of more than 10,000 pixels. Strips or tiles with more pixels than the larger of two bounds. The first bound is 4 times the pixels of the image, and one megapixel more. The second bound is the pixels of the image with one more strip or tile across and down. That strip or tile counts at most 512 pixels a side. Thus this rule refuses no tiles of up to 512 pixels a side. A BigTIFF. |
| netPBM | A PAM with a tuple type other than `BLACKANDWHITE`, `GRAYSCALE`, `RGB` and their `_ALPHA` forms. A PAM with a depth that is not the depth of its type. A maximum sample value (`MAXVAL`) of 0 or more than 65535. |

It sends a PNG image that needs no change as it is.
It decodes the other images to pixels.
It also decodes a PNG image that it must scale, mirror, turn or draw on a color (`--background`).
It also decodes a PNG image that is damaged, so that it can report the error.
It turns a JPEG, PNG or WebP image as its EXIF orientation tells, and a TIFF as its Orientation tag tells.
It applies the gamma of a PNG (the gAMA chunk), as Kitty does.
It converts an image with an ICC color profile or a cICP color space to sRGB.
It converts only an RGB profile of a color image, of at most 4 MiB. It leaves the colors of an image with another profile as they are.
A cICP chunk comes before the other color chunks of a PNG, as the third edition of the PNG specification tells.
Thus a PNG with the cICP of sRGB shows with no gamma from its gAMA chunk.
A child process decodes each image, with limits on its memory, its CPU time and the system calls that it can make.
A corrupt image stops only that process, and `aglow icat` reports an error.
`aglow` knows the system calls of x86-64, little-endian AArch64, RISC-V 64 and little-endian POWER64 processors.
On these processors, a kernel without seccomp filters cannot limit the system calls of the child process.
Then the child process decodes nothing. `aglow icat` sends only a PNG image that needs no change, and reports an error for the other images.
On other processors, the child process decodes with the limits on its memory and its CPU time only.

An animation plays with the times of its frames, as Kitty plays it.
A GIF whose frames all have no time plays at 100 ms a frame.
A frame that has no time shows together with the next frame.
A GIF that is damaged after its first frame plays the frames before the damage, and `aglow icat` shows a warning.
A WebP keeps the frames before the damage only when the damage is in the image data of a later frame.
A WebP file that is cut short shows nothing.
An APNG plays the frames before a damaged frame, or before a frame whose chunks are out of order, and `aglow icat` shows a warning.
An APNG whose first image is not a frame plays its frames without that image, as browsers play it.
An APNG whose first frame is not valid shows its default image, and `aglow icat` shows a warning.
With `--loop 0`, `aglow icat` decodes the first frame only.

#### Other formats and URLs

`aglow icat` shows AVIF, HEIC, JPEG XL, QOI, SVG, TGA, ICO and CUR images with ImageMagick.
It also shows two kinds of BMP images with ImageMagick.
These are a BMP with JPEG or PNG data, and a BMP with run-length encoding that does not fit its depth.
It needs the `magick` program of ImageMagick 7 on `PATH`.
`--engine builtin` turns this off.
`--engine auto` and `--engine magick` do the same in `aglow`. The formats that `aglow` reads itself never go to ImageMagick.

`aglow icat` keeps ImageMagick away from the file name and from other files:

1. It reads the file itself, and finds the format from the first bytes. A TGA has no such bytes, so `aglow icat` takes a file with the `.tga` extension, or with the TGA footer.
2. It gives `magick` the data on standard input, with the name of the format.
3. It gives `magick` a policy that lets it read only that format and write only PNG. The policy also stops all delegate programs, such as Inkscape and Ghostscript, and sets limits on memory, disk, time and image size.
4. `magick` runs in a child process with limits on its memory and CPU time.
5. `aglow icat` shows the first frame of the PNG that `magick` gives, and checks it as any other image.

Thus an SVG image does not show the files that it names.

`aglow icat` downloads an image from an `http`, `https` or `ftp` URL with `curl`, when `curl` is installed:

- `curl` does not read `.curlrc`.
- It follows redirects only to `http`, `https` and `ftp` URLs.
- It stops a file over the size limit of an image file, and a download that takes more than 5 minutes.
- The URL comes after `--`, so that `curl` never reads it as an option.

A `file` URL names a file of this computer, and `aglow icat` reads it without `curl`.

For a directory, `aglow icat` shows the image files in it and in its subdirectories, in name order.
It finds them by the file name extension.
It finds the files of the formats of ImageMagick only when `magick` is on `PATH` and `--engine builtin` is not given.
It shows only regular files. A named pipe or a device file is not an image file.
It leaves out a subdirectory that it cannot read, with a message.
`aglow icat` then shows the other images, and exits with status 1.

When the terminal can read local files and standard output is the terminal, `aglow icat` sends an image through shared memory or a temporary file.
Otherwise, it sends the image through the terminal connection, and it compresses pixels with zlib.
Before it exits, `aglow icat` removes the temporary files and shared memory objects that the terminal did not read.
When standard output closes, `aglow icat` stops and shows no more images.

Inside tmux, `aglow icat` works in a different way:

- It sends images through the terminal connection, and it uses Unicode placeholders.
- It runs `tmux set -p allow-passthrough on` on its tmux pane, so that its escape codes pass through tmux.
- `--detect-support` exits with status 1, because tmux answers in place of the terminal.

`--passthrough=tmux` does the same when `TMUX` is not set, and `--passthrough=none` turns it off.

| Item | Limit | At the limit |
| --- | --- | --- |
| Size of an image file | 640 MiB | `aglow icat` does not read the file, and reports that it is too large. |
| Side of an image | 10,000 pixels | `aglow icat` refuses the image before it decodes it. `--scale-up` never makes a larger side. |
| Decoded pixels of one frame (width × height × 4 bytes) | 320 MiB | `aglow icat` refuses the image before it decodes it. |
| Decoded pixels of all frames of an animation | 320 MiB | `aglow icat` shows the first frame only, with a warning. |
| Pixels of all frames at the size that they show (width × height × 4 bytes) | 320 MiB | `aglow icat` shows the first frame only, with a warning. |
| Frames of an animation | 1,024 | `aglow icat` shows the first frame only, with a warning. |
| Memory of the child process that decodes | The memory of `aglow`, and 8 times the decoded frame and 64 MiB more | The decode fails, and `aglow icat` reports that the image needs more memory. |
| `magick`: address space, CPU time, time | 4 GiB, 60 seconds, 90 seconds | `aglow icat` stops `magick` and reports an error. |
| `magick`: memory, memory map, disk, threads (in its policy) | 512 MiB, 1 GiB, 1 GiB, 2 | ImageMagick stops and reports an error. |
| Download time | 5 minutes, and 30 seconds to connect | `curl` stops, and `aglow icat` reports an error. |
| CPU time of the child process that decodes | 5 seconds, plus 1 second for each 16 MiB of the frames that it can decode | The decode stops, and `aglow icat` reports that it takes too long. |
| Scans of a progressive JPEG | 1,000 | `aglow icat` refuses the image. |
| Side in cells with Unicode placeholders (`--unicode-placeholder`, and always inside tmux) | 297 cells | `aglow icat` refuses the image and exits with status 1. |
| Wait for the terminal's answer (`--detection-timeout`) | 10 seconds, from 0 to 3,600 | `aglow icat` reports that the terminal did not answer, and exits with status 1. |
| Wait for `tmux set -p allow-passthrough on` inside tmux | `--detection-timeout` | `aglow icat` stops `tmux`, reports that it could not turn on passthrough, and goes on. |

Ctrl+C stops `aglow icat` between two parts of the output, and while a child process decodes an image.
SIGTERM and SIGHUP also stop it at these points.
For each of these, `aglow icat` exits with status 130.

### aglow clipboard

`aglow clipboard` uses the Kitty clipboard protocol (OSC 5522).
In a terminal without it, `aglow clipboard` uses OSC 52, which carries plain text only.
A read waits as long as the permission prompt of the terminal stays open. Press Ctrl+C to stop it.
`aglow clipboard` writes an output file as a shell redirection does.
It truncates an existing file, and the file keeps its owner, mode and links.

When you read a PNG (`image/png`) and the clipboard holds none, `aglow clipboard` makes one from another image on the clipboard.
It takes TIFF, BMP, APNG, GIF, netPBM, WebP and JPEG, in this order, so that a lossless image comes first.
It decodes the image in a child process with limits, as `aglow icat` does, and writes the first frame.
For example, `aglow clipboard --get-clipboard picture.png` writes a PNG of a JPEG that a browser copied.

| Item | Limit | At the limit |
| --- | --- | --- |
| MIME types in one read or one write | 64 | `aglow clipboard` refuses the request with a message. |
| Aliases in one write | 64 | `aglow clipboard` refuses the request with a message. |
| Data of one write | 128 MiB | `aglow clipboard` refuses the input file with a message. |

## Kitty file transfer

Afterglow accepts the [Kitty file-transfer protocol](https://sw.kovidgoyal.net/kitty/file-transfer-protocol/) on OSC 5113.
A terminal program can send or receive files through its terminal connection, including an SSH connection.

Afterglow asks for permission before a transfer accesses files.
The dialog names the program and its tab or split, and lists the paths.
For a receive request, it lists the requested source paths. For a send request, it lists the destination paths that the program chose.
The dialog lists at most 100 paths. The question shows the first 10 of them and the number of the others. Its details show all of them.
**Yes** approves only the paths that the dialog lists. The dialog does not change while it is open.
The dialog shows some characters of a path as `\uXXXX`, or as `\UXXXXXXXX` above U+FFFF.
These are control characters, line separators, invisible format characters (such as a zero-width space) and backslashes.
When a link above a path leads elsewhere, a second line under the path shows where it resolves to.
When the path of your home directory goes through a link, your home directory and the paths under it get no such line.
A requested directory ends with a slash. The program can read all the files in it.

| Request | What the dialog lists | What happens to the other paths |
| --- | --- | --- |
| Receive | The first 100 requested paths | The other requests get `EPERM`. |
| Send | The destinations of the files that wait, up to 100 | A file that came later, or that the dialog did not list, gets a dialog of its own. When you answer the dialog in the cooldown that follows a denial, the files that it did not list get `EPERM`. This includes the files that came while it was open. |

A send session starts at once, because the program names its destinations only after the start.
The dialog opens when Afterglow has handled every command that had reached the window when Afterglow held the first destination.
A command that the program wrote at about the same time can come after the dialog opens, also from the same write.
A program that names many files can get more than one dialog, if some of its files come after that.
A file waits, with its data, until you approve its destination. Afterglow writes nothing before that. The approved files of the session continue in the meantime.
A finish waits until no file waits.
If you deny the first dialog of a session, the session ends with `EPERM`.
If you deny a later dialog, its files get `EPERM`. The files that you approved before continue.
The files that came while the dialog was open get one more dialog, in the cooldown that follows the denial.
That dialog lists the first 100 files that wait. These can include files that came after the denial and before the dialog opened.
It is the last dialog for these files. When you answer it with **Yes** or **No**, the files that it does not list get `EPERM`.
The files that come while it is open also get `EPERM` when you answer it. The dialog tells you this, also when it lists all the files that wait.
If you deny that dialog, the cooldown of 10 seconds starts again.
Except for that last dialog, no dialog opens in a cooldown. If the dialog of a file would open in a cooldown, the file gets `EPERM`.
If you approved no file of its session before, the session ends with `EPERM`.
A file that came in a cooldown can still get a dialog after the cooldown.
For example, this occurs when the dialog of another session was open until then.
Afterglow writes an approved file only where the dialog showed:

- A directory that existed when the dialog opened must still be at the path where links led it then.
- A directory that did not exist must be a directory that the transfer makes, not a link. A link that a program made after the dialog opened leads nothing elsewhere.
- Afterglow writes the temporary file, replaces the destination and makes links through the checked directory.
- A receive reads the requested files at the path that the dialog showed.

If one of these checks fails, the file gets an error status (`EPERM`, `ELOOP` or `ENOTDIR`).
Each pane shows one permission dialog at a time. A new session gets `EBUSY` while a dialog is open.
A session that started before the dialog opened waits for its own dialog until the open one closes.
After you deny a dialog, new sessions in that pane get `EPERM` for 10 seconds.
The same occurs after a program ends its session while its dialog is open.
A file of a session that you approved before also gets `EPERM` in that time, if that one more dialog does not list it.

Run these commands on the computer where the terminal program runs:

| Command | Result |
| --- | --- |
| `aglow transfer ./report.txt /absolute/destination/report.txt` | Sends a file to the computer that runs Afterglow. |
| `aglow transfer --direction=receive /absolute/source/report.txt ./report.txt` | Receives a file from the computer that runs Afterglow. |
| `aglow transfer --transmit-deltas ./report.txt /absolute/destination/report.txt` | Updates an existing destination with a delta transfer. |

With one source, a destination that ends with a slash is a directory, and the source goes into it.
Without the slash, `aglow transfer` copies the source to the destination path itself.

The protocol supports directories, regular files, symbolic links, hard links, permissions and modification times.
Afterglow keeps the read, write and execute bits of a mode. It drops the set-user-ID, set-group-ID and sticky bits.
Kitty keeps them.
The protocol also supports zlib compression, delta transfers, progress reports and cancellation.
Afterglow writes each incoming regular file to a temporary file in its destination directory.
It opens the temporary file at the first data of the file, so a program can name all of its files at the start.
After validation, Afterglow replaces the destination and reports success.
A file without a mode gets the mode of a new file under the umask of Afterglow.
That umask is the one that Afterglow had when the pane started its first transfer.
Cancellation removes incomplete temporary files. Completed files stay in place.
A directory that existed before the transfer keeps its mode and its modification time.
When Afterglow sends a directory, it leaves out devices, sockets and pipes, and entries that it cannot read.
Afterglow writes a failure after the program finished the session to the `afterglow.desktop` log.

Set `Terminal.fileTransferPassword` only when a shared secret must replace the permission dialog.
Give the same secret to `aglow transfer --permissions-bypass`.
With an empty setting, Afterglow always asks for permission.
A session that gives a password gets no dialog. A wrong password, or a password when the setting is empty, gets `EPERM`.
After a wrong password, no pane of Afterglow checks a password for 10 seconds, and the `afterglow.desktop` log has a warning.
Other users can see a password on the command line in the list of processes.
Give the option one of these values instead:

| Value | Source of the password |
| --- | --- |
| A path that starts with `.`, `/` or `~` | The file |
| `-` | Standard input, without echo on a terminal |
| A number below 256 | That file descriptor |

| Resource | Limit | At the limit |
| --- | --- | --- |
| Sessions per pane | 8 | The new session gets `EBUSY`. |
| Files per session | 16,384 | The file gets `EINVAL`. A receive listing gets `EFBIG`. |
| Open files of regular and delta transfers per pane | 128 | The file gets `EBUSY` until another file completes. An upload holds two from its first data: its temporary file and its directory. A delta upload holds these and its old file from its start. |
| Open files of the transfers of all panes | Half of the `RLIMIT_NOFILE` soft limit of Afterglow | The file gets `EBUSY`. A delta upload holds four: its temporary file, its directory, its old file and the stream of its signature. |
| Outgoing file streams per pane | 128 | The file gets `EBUSY`. |
| Decoded data per packet | 4,096 bytes | The file fails with an error status. |
| Command size | 16,384 bytes | Afterglow cancels every transfer in the pane with `ENOMEM`. |
| Commands of file transfer and drag and drop that wait in the window for a pane | 8 MiB | Afterglow stops reading the output of the program, so the program waits. In a session pane, the window stops reading the events of the session, and the daemon holds the program. Afterglow reads again when half of the commands went. |
| Input queue, output queue | 16 MiB each | Afterglow cancels every transfer in the pane with `ENOMEM`. The hold of the commands keeps the input queue below its limit, also when the disk is slow. |
| Path length, name length | 4,096 bytes, 255 bytes | Afterglow refuses the request. |
| Receive listing depth | 128 directory levels | The deeper entry gets `EFBIG`. |
| Receive listing size | 8 MiB encoded, less when other output is queued | The session gets `EFBIG`. |
| Requested paths, and the commands of send files, waiting for permission per pane | 16 MiB | A receive session gets `ENOMEM`. A send file gets `ENOMEM`, and data for a waiting file ends its session with `ENOMEM`. |
| Delta buffers per pane | 64 MiB | The file gets `ENOMEM`. The signature of a delta that waits to be sent counts until it is sent. |
| One delta signature or one literal block of a delta | 16 MiB | The file fails with an error status. |
| Block size of a delta signature from the program | 1 MiB, as in Kitty | The file gets `EINVAL`. |
| Bytes that a delta upload or a compressed upload writes when the program gives no file size | `Terminal.fileTransferDeltaLimit`, 64 GiB | The file gets `EFBIG`. |

A limit never gives more filesystem access.
File I/O, compression and delta calculation run outside the GUI thread.
Afterglow makes the delta data for a receive transfer in small steps while it sends the data.
It writes no temporary copy of the delta.
Uploads and other messages in the pane continue during a large delta.
Afterglow sends its files one at a time, so the other files wait until the delta is complete.

Kitty 0.49.2 can leave out empty files when it receives a transfer.
Afterglow sends the required end-of-data packet, including for empty files.
To receive empty files from Afterglow, use `aglow transfer`.

`--transmit-deltas` tells the terminal about the destination when `aglow transfer` receives.
The terminal learns which destination files exist, their sizes and the hashes of their blocks.
When a program sends a delta upload, Afterglow tells it the hashes of the blocks of the file that the upload replaces.
Afterglow makes no delta against a file of 4,096 bytes or less, and replaces such a file whole.
`aglow transfer` names all of its other files at the start. It names at most 32 delta uploads that are not finished, and names the next delta upload when one finishes.
A delta upload that it names later can get a dialog of its own.

`aglow transfer` does not trust the file list that a terminal sends when it receives files:

- Each top entry must be the path that you asked for, in normal mode and with `--mode=mirror`.
- With `--mode=mirror`, an absolute path stays the same path here. `~`, `~/PATH` and a relative path go under the local home directory.
- The path of each child is the path of its parent and its own name, 4,096 bytes or fewer.
- A regular file in the list must have a size. A file that gets more data than that size fails with `EFBIG`, and a file that gets less fails with `EIO`.
- It refuses data after the end of a compressed file.
- It refuses a list in which two entries have the same path, or a path is not absolute.
- It refuses mirror sources that overlap, and sources with the same name that go into one directory.
- It follows no symbolic link when it writes, also none that was there before.
- A directory that existed before keeps its mode and its modification time.
- A received mode keeps only its read, write and execute bits, less the local umask. The set-user-ID, set-group-ID and sticky bits go.
- A new directory has mode 0700 until the transfer ends.
- With `--confirm-paths`, it creates nothing before you answer.
- A transfer that ends early leaves no temporary file.

## Kitty drag and drop

Afterglow supports the [Kitty drag-and-drop protocol](https://sw.kovidgoyal.net/kitty/dnd-protocol/) on OSC 72.
Programs can accept desktop drops or supply data for a desktop drag.
The protocol supports MIME selection, copy and move actions, chunked data, thumbnails, remote files and directory handles.

Run a client, then drag data between its terminal pane and another program:

| Command | Result |
| --- | --- |
| `aglow dnd ./report.txt ./images/` | Offers files, and accepts dropped files in the current directory. |
| `aglow dnd --drag text/plain:./source.txt --drop text/plain:./destination.txt` | Offers text, and saves dropped text. |

`aglow dnd` refuses an empty argument.
`aglow dnd --drop MIME:PATH` writes the dropped data to a temporary file next to `PATH`.
It replaces `PATH` only when the drop succeeds, so a failed drop leaves the file as it was.
The new file keeps the mode and the group of the file that it replaces.
`aglow dnd` writes in place, as a shell redirection does, in these cases:

- `PATH` is a device, a FIFO or a link.
- The file has more than one name.
- The file has another owner.
- The file is in a directory that `aglow dnd` cannot write.
- The file has a group that `aglow dnd` cannot give to a new file, because the user is not a member of the group.

With `--confirm-drop-overwrite`, `aglow dnd` asks before a drop replaces existing files.
Press Enter to replace them, or Esc to cancel the drop. Pasted text is no answer.
The question waits for `--confirm-drop-timeout` seconds, 20 by default, from 1 to 25.
The time starts at the last message of the drop, so the time that `aglow dnd` takes to copy the files counts too.
Then `aglow dnd` cancels the drop with a message.
Afterglow cancels a drop after 30 seconds without a message, so the limit is below that.

| Exit | Status of `aglow dnd` |
| --- | --- |
| Esc or Ctrl+C | 0 |
| A signal N, such as SIGTERM | 128 + N |
| An error, or the terminal closed | 1 |

A program must turn on the protocol before it receives drag events.
A source offer needs a physical left-button drag gesture.
The offer comes before the [drag of selected text](INPUT.md#drag-selected-text-out-of-a-pane) when the press is inside the selection.
When a drag ends, Afterglow tells the source the action that the drop took (the `o` key of `t=e:x=4`).

| `o` value | Action of the drop |
| --- | --- |
| 0 | None. The drag was canceled, or the target refused it. |
| 1 | Copy |
| 2 | Move |

Afterglow reports a move to another application as a copy, both in `o` and in the action of `t=e:x=2`.
The source then keeps its files.
The reason is that KWin reports a drop that the other application refused in the same way as a drop that it took.
Afterglow reports a move to a pane of Afterglow as a move.

Kitty does not send the `o` key. Clients that follow Kitty ignore it.
`aglow dnd` deletes the files of a remote move only when the drop ended as a move.
It keeps a file that changed after `aglow dnd` sent its data, and shows a message.

When `aglow dnd` receives files from another computer, it reads them through the terminal.

| Item | Limit | At the limit |
| --- | --- | --- |
| Directories that `aglow dnd` keeps open in one drop from another computer | 192 | A directory past the limit comes without its entries. `aglow dnd` reports that some dropped entries could not be read. The drop is a copy, not a move. When the source allows only a move, `aglow dnd` reports no action, and the source keeps its files. The files that arrived stay in the drop directory. |

Afterglow rejects file reads before a drop.
It also rejects file reads for a drag that starts in any Afterglow window.
A read of a file in the temporary directory of a remote drag is the exception.
Afterglow sends a desktop MIME type name to the program only when the name obeys these rules:

- It contains a `/`.
- It has 255 bytes or fewer.
- It contains only printable ASCII characters. A space is not allowed.

Programs without protocol support get local file drops as quoted paths and text drops as a paste.

The desktop gets the program's answer to a drag only when the pointer enters the pane or moves.
When a drag shows new MIME types to the program, Afterglow waits for the answer.
The `Terminal.dragAnswerWait` setting gives the longest wait in milliseconds. The default is 100.
The window does not draw while it waits.
If the answer comes later, the drop target accepts the drag after the next pointer motion.

A drag source is local only when its machine id matches this computer.
Afterglow copies the files of every other source, including a source without a machine id, into a temporary directory.
The drop target receives paths in that directory, not the paths that the program named.
A remote source can also name `http`, `https`, `ftp` and `mailto` URLs. Other schemes reject the drag with `EPERM`.
Afterglow removes other file-list types, such as `application/x-kde4-urilist`, from a remote drag.
Drop targets often copy files after the drag ends.
After a drop, the directory remains for `Terminal.dragTreeLifetime` minutes. The default is 10.
A later drag and closing the pane do not remove it.
Afterglow removes the directory at once when the drag is canceled or fails.
Relative symbolic links must stay inside that directory.
Afterglow rejects absolute links and links that escape the temporary directory.
Afterglow accepts a `..` component only after a real directory, not after a link.
A dropped directory that a program reads through the protocol leaves out names that are not UTF-8.

| Resource | Limit |
| --- | --- |
| MIME types per offer | 256 |
| Data per MIME type | 64 MiB |
| Cached MIME data per drag | 256 MiB |
| Queued read data per drop | 256 MiB |
| Remote source data per drag | 1 GiB |
| Remote source entries | 16,384 |
| URIs in a remote drag | 1,024 |
| Remote path length | 4,096 characters |
| Remote symbolic link target | 4,096 bytes |
| Entries in one dropped directory listing | 16,384 |
| Directory entries listed per drop | 65,536 |
| Open directory handles of one drop, until the program closes them | 256 |
| Queued read requests | 64 |
| Thumbnail count | 16 |
| Decoded thumbnail data per drag | 64 MiB |
| Thumbnail dimensions | 4,096 × 4,096 pixels |
| Payload per packet | 4,096 bytes |
| Command size | 8,192 bytes |
| Chunked control message, such as a MIME list | 128 KiB |
| Machine id | 128 bytes |

An error in one read of a drop fails only that read. The program can read the other entries.
These errors fail one read:

| Error | Cause |
| --- | --- |
| `ENOENT` | The file or the entry does not exist. |
| `EPERM` | Afterglow cannot open the file, or the read is not allowed. |
| `EIO` | A read of the file or of its directory failed. |
| `EINVAL` | The request names no MIME type, entry or directory handle of the drop. Or the file is not a regular file, a directory or a link. |
| `EUNKNOWN` | The URI is not a local file. |
| `EMFILE` | 64 read requests are already queued. |
| `ENOMEM` | The data of a MIME type is larger than 64 MiB, or a directory exceeds a listing limit or the limit of open directory handles. |

These errors end the drop:

- Queued read data of more than 256 MiB (`ENOMEM`).
- A packet or a chunked message over its limit (`EFBIG`), and a machine id longer than 128 bytes.
- Lost packets, and a reset of the protocol.
- No message from the program for 30 seconds.

A packet or a chunked message over its limit gets `EFBIG`. Afterglow drops the remaining chunks of that message.
A command over 8,192 bytes also ends the protocol. The program must turn it on again.
An oversized packet or command gets no reply when the program accepts no drops, offers no drags and sends no chunked message.
Thus Afterglow writes no errors to a program that prints a binary file.
When the preparation of a remote source stops, it expires after 120 seconds.

## Native acceptance coverage

[Native window tests](TESTING.md#native-window-tests) gives the commands that build and run the suite.
The runner sends pointer events to the nested compositor's X11 backend.
The compositor produces Wayland pointer events and negotiates a real Qt `QDrag`.
The test filename contains Unicode and an apostrophe.
The test checks the quoted path that the PTY receives.

The suite also checks these behaviors:

- Composition, commit and focused-editor input-method queries.
- Accessible controls and the focused chrome editor.
- Accessible pane actions, the pane menu and docked-area buttons.
- Bidirectional pointer selection.
- Pane launch failures, launch options and close identity.
- Paste confirmation ownership and keyboard acceptance.
- Button key releases.
- Notifications and script text permissions.
- Notifications of programs: an OSC 99 notification that replaces another, the icon cache of the application, and `Notifications.filters`.
- A pane that learns that the pointer left it (the leave report of Kitty with the SGR pixel format).
- An OSC 5522 clipboard password that you allow always. It then allows the later requests of the same kind only. An **Always allow** for a write allows no reads, and one for a read allows no writes.
- Downloads: the question before the data comes, and the file in the download folder.
- Uploads: the archive that a program gets for the files that you choose, or Ctrl+C when you refuse.
- Command outputs that open in the pager, and the output that a Ctrl+Shift+right-click (`Mouse.commandOutputModifier`) picks.
- `afterglow ctl` moves the focus between panes, resizes, scrolls and types keys.
- `afterglow ctl` launches a program with the text of a pane, with user variables and without the focus.
- `afterglow ctl` sets colors, the font, the opacity, user variables and the window, and sends signals.
- Kitty drag and drop with `aglow dnd`: a text drag between two panes, and a remote directory drag. The same tests run with `kitten dnd` when it is installed.
- Selected text that drags into another pane and not back into its own pane, with real compositor input.
- Overlays: standard input that a control client sends in parts, and the OSC 24569 answer to the program of an overlay.
- Screenshots: the images of a pane, its tab and its window, and the refusals `not_shown` and `denied`.
- Pane and tab ends. The panes of the last tab close before their window.
  Afterglow announces the end of a pane alone in its tab once. A window can be deleted while it shows.
- Terminal events that reach the GUI thread in their order, with a bound on the events that wait.
- Focus and keys: the palette closes when the focus moves, and a held key that closes a pane does not repeat into the next pane.
- A split whose shell does not start keeps the zoom, and the pointer row of a view that is scrolled by part of a row.
- Finger scrolls and their coast, the events that stop the coast, and one-finger touchscreen gestures. These tests send Qt wheel and touch events through Qt's input processing in the form that QtWayland gives them. They do not send compositor input.

Composition tests use Qt events through the window, renderer and PTY.
They do not certify external IBus or Fcitx engines.
The separate `desktop_acceptance.py` suite checks AT-SPI and native file-save dialogs.
