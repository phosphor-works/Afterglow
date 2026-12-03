<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

<!-- BEGIN shared: tools/sync writes this block from workspace/sync/claude-header.md. Change it there. -->
# Afterglow

This file has two parts. The rules that every phosphor-works repository follows come first, from the conventions of
the workspace repository, imported below. The sections after them belong to this repository only: what it is, its
layout, how to build and test it, and its own rules, code, skills and agents, and links to the other repositories.
A section here does not repeat a convention. When a section and the conventions disagree, change one of them so
that they agree.

The Claude Code tooling comes from the plugins that `.claude/settings.json` enables and `workspace/tools/setup`
installs. The `phosphor-works` plugin has the command guard, the shared skills (`phosphor-works:build`, `debug`,
`code-audit`, `record-lesson`, `new-repo`), the shared reviewers, and the lesson index, which adds the lessons that
fit each prompt.

@../workspace/claude/conventions.md
<!-- END shared -->

## Overview

Afterglow is a Linux terminal for Wayland: Qt 6, C++20, a Vulkan renderer through QRhi, tabs and splits, shader
packs that react to the terminal, shell integration and Luau scripts.

Afterglow is the terminal of the phosphor-works suite. Its application ID is `org.phosphor_works.Afterglow` (the
`.desktop` file and the AppStream metadata in `data/`). Its user files are in `~/.config/phosphor-works/afterglow/`:
`config.json`, `scripts/` and `projects/`.

`docs/README.md` indexes the user documents. `docs/SHADER-API.md`, `docs/SCRIPTING.md` and `docs/PACKAGES.md` are
contracts for pack and script authors: change them with the code. This file holds the rules that sessions get
wrong, and points to the skills that hold the procedures.

## Layout

| Folder | Contents |
| --- | --- |
| `afterglow/` | The application `afterglow`: `src/`, `qml/`, `tests/` |
| `libs/` | `afterglow-vt`, `afterglow-proto`, `afterglow-pty`, `afterglow-image` and `afterglow-render` |
| `mux/` | `aglow-mux`, the session daemon, and the protocol that `afterglow` shares with it |
| `tools/` | `aglow`, and the developer tools: `render/`, `bench/`, `conformance/`, `fuzz/`, `vtdiff/`, `sanitizers/` |
| `data/` | Shader packs, themes, shell integration, completions, terminfo, the `.desktop` file, AppStream metadata, and the bundled packages in `data/packages/`, which install outside the scripts directories |
| `examples/` | Example shader packs, scripts and packages |
| `cmake/` | `AfterglowDependencies.cmake`, which pins phosphor-libs and the compiled-in libraries |
| `docs/` | The user documents and the contracts for pack and script authors |

The main programs are `afterglow`, `aglow` and `aglow-mux`. Options in the root `CMakeLists.txt` add or remove
targets:

| Option | Default | Effect |
| --- | --- | --- |
| `AFTERGLOW_BUILD_AGLOW` | `ON` | Builds `aglow`. Without it, `afterglow` has no `run`, `transfer`, `dnd`, `icat` or `clipboard` command. |
| `AFTERGLOW_AGLOW_ONLY` | `OFF` | Builds only `aglow` and `aglow-mux` with their libraries, with no Qt. |
| `AFTERGLOW_BUILD_TOOLS` | `OFF` | Builds the benchmarks, `afterglow_renderpng` and the headless conformance host. |
| `AFTERGLOW_BUILD_FUZZERS` | `OFF` | Builds the libFuzzer targets. |
| `AFTERGLOW_BUILD_VTDIFF` | `OFF` | Builds `afterglow_vtdiff`, which compares the terminal core with libghostty-vt. |

## Build and test

```sh
cmake --workflow --preset dev            # configure into build/, build, test
ctest --test-dir build -R <name>         # one test
```

- The suite has about 2,000 unit and renderer tests. CI's jobs have no Wayland display, so the Vulkan tests and the
  native window suite run only locally (`docs/TESTING.md`).
- `python3 tools/headless_native.py` runs the native window tests in a headless nested KWin, about 15 minutes, under
  the memory cap. Run it in the background.
- `build/tools/render/afterglow_renderpng --shader PACK - out.png` previews a shader pack.
- `python3 tools/generate-reference.py build/afterglow/afterglow` regenerates the configuration reference.
- The `afterglow:build` skill has the details: the build directories, a local phosphor-libs, the generated files.
- CI calls the shared C++ CI with the `release` preset.

## Rules

- **Never touch the user's running Afterglow.** This session usually runs inside one of its panes
  (`AFTERGLOW_PANE_ID` is set). `afterglow ctl`, `aglow run` and `afterglow run` (also `run --complete`) use the
  pane's `AFTERGLOW_SOCKET`, else the socket of the user's Wayland display, so they act on the user's own terminal.
  `afterglow ssh` calls the pane's `AFTERGLOW_SOCKET` too, and runs `ssh -O` on the user's shared ssh connections.
  A private D-Bus does not change that, and neither does a pseudo-terminal. Run them only against an Afterglow of a
  test, with `AFTERGLOW_PANE_ID` and `AFTERGLOW_SESSION` cleared: the `XDG_RUNTIME_DIR` and `AFTERGLOW_SOCKET` of a
  test (`RunBinaryTest` in `CommandSocketTest.cpp`, `RemoteCommandsTest.cpp`), or a nested KWin with its own
  `WAYLAND_DISPLAY` (`nested_desktop.py`). With `AFTERGLOW_SESSION` set, `afterglow ctl` takes any
  `AFTERGLOW_SOCKET` as the mux daemon's. Test in a nested KWin with its own display (`afterglow:verify-live`). Never run
  `pkill afterglow`: it closes the user's windows too.
  `afterglow mux` (every command but `--help`), `afterglow ctl --session`, `aglow-mux`, `afterglow mcp` (every run
  but `--help`) and `afterglow --mux-attach NAME` (the hidden option that `afterglow mux new` and `attach` run) reach
  the user's mux daemon and its sessions. One exception: a session may use the MCP server of the Afterglow that the
  user runs, which the MCP client starts, on its own agent session. Never one from `build/`: it starts an `aglow-mux`
  from `build/`, and the next build breaks it. A session that tests a build of `afterglow mcp` gives it a private
  `XDG_RUNTIME_DIR` and `XDG_STATE_HOME` (`mux/tests/TestDaemon.h`, `afterglow/tests/mcp_session.py`), and a private
  `XDG_CONFIG_HOME` and `HOME`: `save_project` writes to the `projects` folder of the configuration.
  So does a project with `"session": true` (Switch Project, `afterglow ctl open-project`, the `open_project` effect),
  and `launch.newWindow` with a `session`: they reach the daemon from any Afterglow, a nested one too, unless
  `XDG_RUNTIME_DIR` and `XDG_STATE_HOME` are private. The daemon's sockets are in `$XDG_RUNTIME_DIR/aglow-mux` and
  `$XDG_STATE_HOME/aglow-mux`, and it starts in the user's systemd unit `aglow-mux.service`. A daemon of an older
  build, which the user may still run, has `afterglow-mux` in each of these names: the same rules hold for it. These
  sockets do not depend on the display, so a nested KWin does not isolate them.
  The `--ssh` option of `afterglow mux`, the hidden `--mux-host DESTINATION` and `launch.newWindow` with a
  `sessionHost` reach the daemon of another host, the user's own there, with the user's ssh keys, also under private
  XDG directories. They make or join Afterglow's own ssh master, `afterglow-ssh-%C` in `XDG_RUNTIME_DIR`, and
  `afterglow mux new --ssh` installs the terminfo entry on the host. Tests use a fake ssh.
  `afterglow mux new` without `--detach`, `afterglow mux attach` and `--mux-attach` also open a window in the
  Afterglow of the display, and a window of a session ends the session when it closes. Run them only with a private
  `XDG_RUNTIME_DIR` and `XDG_STATE_HOME` under `/tmp` (`mux/tests/TestDaemon.h`), and a nested KWin for a window, and
  kill the sessions that you made. Never stop, restart or mask the user's `aglow-mux.service` or
  `afterglow-mux.service`, and never remove the files in the user's `aglow-mux` and `afterglow-mux` directories:
  that ends the user's sessions, or leaves them without a socket.
  `aglow transfer`, `dnd`, `icat`, `clipboard` and `run`, and the `afterglow` commands of the same names, open
  `/dev/tty`, which is the user's pane. `aglow run` asks it for the socket of an ssh session (OSC 24569), and inside
  tmux it runs `tmux display-message` on the user's tmux. Inside tmux, `aglow icat` sets `allow-passthrough` on the
  user's tmux pane, and `--passthrough=tmux` does that also with `TMUX` unset. Run them only in a pseudo-terminal
  that a test makes (`clipboard_pty.py`, `run_pty.py`, `DragDropTest.cpp`). Only for `aglow icat`, a pipe as its
  output with the options of `icat_decode.py` also works. Unset `TMUX` and never give `--passthrough=tmux`, unless
  the test runs in the private tmux server of `tmux_pty.py`.
- **A build is not a test.** Check a visible change with `afterglow_renderpng` or the native window tests, at the
  edge cases (one pane, two panes, progress 0 and 1, the wrap point of a loop). The commit message says what you ran.
  A green suite has missed a transparent shader, a flicker at a wrap seam and an animation that never stopped.
- **Find the mechanism.** A fix explains why the bug happens. Do not tune a delay, add a retry or special-case one
  input until the symptom goes away.
- **Make it configurable.** A value that a user could want to change (a duration, a curve, a color, a limit, a
  pack) is a setting with a default, not a constant in the code (`afterglow:add-setting`).
- **Unreleased: no migrations.** Rename a key or change a format directly. Write no compatibility code for old
  configs or old script APIs. `CHANGELOG.md` describes what the first release supports. It is not a log of changes
  and has no migration notes.
- **Licenses.** Beyond the conventions' split (`libs/**` LGPL, the rest GPL): new shader packs are
  `LGPL-2.1-or-later`, so other terminals can build on them. Feedback Glow, Depth Trails and Mesh Reactor are
  `GPL-3.0-or-later`: keep the header that a file has, and do not relicense it.
- **Documents.** Check each procedure against the implementation, the local links and heading anchors, and each
  configuration example for valid JSON. Keep recorded measurements with their test conditions. Regenerate the
  configuration reference after a change to the schema or a description.

### Environment

- The context is small. Read logs with `grep` and `tail`, never in full.
- `.mcp.json` starts `afterglow mcp` from `PATH`: the tools of the `afterglow` server act on an agent session of
  the user's mux daemon, with no window. Use Bash for builds, tests, `gdb -batch` and other commands that end
  within a call: in a measurement Bash took fewer tokens, and gdb in a pane took 9 times as long. Use a pane for a
  program that must run on across turns: a nested KWin, a server, gdb while you ask new questions over several
  turns, or a long run that `wait` watches for its first `FAILED`. Use `run` for shell commands in a pane: the
  guard checks its command, not what `send` types.
- A pane of the agent session runs in a systemd scope of its own (`aglow-mux-pane-*.scope`, Terminal.paneScopes),
  so systemd-oomd ends that pane, not the user's sessions. Builds and tests there keep the
  `systemd-run --user --scope` prefix: the cap protects the pane itself. Its `AFTERGLOW_SOCKET` and `AFTERGLOW_PANE_ID` are those of the agent
  session, so `afterglow ctl` and `aglow` there act on that session. `afterglow mux`, `afterglow mcp` and a
  window of `afterglow` reach the user's daemon and display from a pane too.

## Code

- Namespaces: `Afterglow` (the application), `AfterglowVt`, `AfterglowProto`, `AfterglowRender`, `AfterglowPty`,
  `AfterglowImage`, `AfterglowMux` (`mux/`: the daemon and the protocol that the application shares with it), and
  `Aglow` (`tools/aglow`, with `Aglow::Cli` and `Aglow::Mime`).
- `libs/afterglow-vt`, `libs/afterglow-proto`, `libs/afterglow-pty`, `libs/afterglow-image` and `mux/` use no Qt.
  Keep them plain C++20.
- Libraries that the build compiles in (zlib-ng, xxHash, libpng, libjpeg-turbo, libwebp, Little CMS) come from
  archives that `cmake/AfterglowDependencies.cmake` pins by URL and SHA-256, and link statically. `aglow` is one
  static program. Do not link a system copy instead.
- `QT_NO_KEYWORDS` is on everywhere. `QT_NO_CAST_FROM_ASCII` is on for every target that uses Qt.
- Threads: the terminal callbacks (`ITerminalHost`) run on the PTY reader thread while `Pane::m_mutex` is held.
  They reach the GUI thread only through queued calls. A new callback follows the same contract. The image decode
  callbacks are the exception: they let the lock go while the decoder runs (`Pane::decodeOutsideLock`).
- Logging uses categories named `afterglow.<area>`.
- Match the surrounding code: its comment density, naming and idiom. A comment says why, not what.

## Skills and agents

Afterglow's own skills and agents come from the `afterglow` plugin. The shared ones come from `phosphor-works`.

- `phosphor-works:build`, then `afterglow:build` for Afterglow's extras: build directories, the Phosphor checkout,
  warnings, the test suite, generated files.
- `afterglow:verify-live`: native window tests in a headless nested KWin, and the expected skips there.
- `phosphor-works:debug`, then `afterglow:debug` for Afterglow's cautions (never the user's terminal or mux, gdb in
  an agent pane): a crash or a hang in a test or a program.
- `afterglow:shader-pack`: pack layout, contract changes and their C++ mirrors, previews with `afterglow_renderpng`.
- `afterglow:add-setting`: the files that a new setting touches, and the reference regeneration.
- `afterglow:script-api`: a new script effect, event or helper, from the prelude to the docs.
- `phosphor-works:code-audit`: the audit and fix loop, with the reviewers below.
- `phosphor-works:lessons`: searches the lesson index.

The reviewers report findings for one area each. They never build or edit. Afterglow's own: `afterglow:vt-reviewer`,
`afterglow:platform-reviewer`, `afterglow:render-reviewer` and `afterglow:window-reviewer`. The shared ones read
Afterglow's notes for their domain (`afterglow:review-notes`): `phosphor-works:shader-reviewer`,
`phosphor-works:luau-reviewer`, `phosphor-works:config-reviewer`, `phosphor-works:build-reviewer` and
`phosphor-works:cpp-qt-reviewer`. `phosphor-works:crash-triage` takes a core or a hang to its mechanism.

## Other repositories

The Phosphor libraries are not in this repository. They are built from the phosphor-libs commit that
`cmake/AfterglowDependencies.cmake` pins, added with CPM as a subproject and embedded in Afterglow
(`PHOSPHOR_EMBED_APP`): they install only in Afterglow's own directories, `lib/phosphor-works/afterglow` and
`share/licenses/afterglow`.

- A change to a library is a pull request in phosphor-libs, then a pin move here: `cmake/AfterglowDependencies.cmake`
  and `nix/package.nix`. Build against a local checkout with `-DCPM_phosphor-libs_SOURCE=<dir>`.
- The Nix package builds the pinned phosphor-libs as a derivation of its own (`nix/phosphor-libs.nix`) and links it
  with `-DPHOSPHOR_LIBS_INSTALLED=ON`: no private copy, and the layer-shell plugin comes from Qt's plugin path. Every
  other build embeds the tree. `AFTERGLOW_PHOSPHOR_PACKAGES` in `cmake/AfterglowDependencies.cmake` lists the
  packages that the Nix build finds, so a new Phosphor library that Afterglow links goes there too.
- `${PHOSPHOR_LIBS_CMAKE_DIR}` holds the shared test helpers (`PhosphorTestIsolation`, `PhosphorTestPch`).

## Where things are

| Area | Files |
| --- | --- |
| Terminal core | `libs/afterglow-vt/`: `Terminal.cpp` (parser and dispatch), `Screen.cpp` (grid, scrollback, reflow), `Input.cpp` (key and mouse encoding), `Graphics.cpp`, `Sixel.cpp`, `ITerm2.cpp` (images), `Notifications.cpp`, `ShellContext.cpp` (OSC 133 and host context), `Unicode.cpp` with the generated `UnicodeTables.inc` |
| Protocol formats | `libs/afterglow-proto/` (no Qt; the terminal side of each format, and the client side that tests and clients of the library use): `Transfer.cpp` and `Delta.cpp` (OSC 5113 file transfer), `DragDrop.cpp` (OSC 72), `Graphics.cpp` (APC G keys and replies), `Clipboard.cpp` (OSC 5522 and OSC 52), `Color.h` and `Color.cpp` (X11 color names and color specs, and OKLCH and CIE LAB with the gamut mapping of CSS Color 4), `Placeholder.h` (Unicode placeholders), `TransferClient.cpp`, `TransferPath.cpp`, `FdDelta.cpp` and `Fd.h` (the transfer client of `aglow transfer`), `DndTree.cpp` and `DndUri.cpp` (the drag-and-drop trees and URI lists of `aglow dnd`), `Version.h`, `Json.cpp` (JSON for the phosphor-ipc client and server), `Ipc.cpp` (the wire client), `IpcServer.cpp` (the wire server of `aglow-mux`), `Lock.cpp` (the lock file that decides who owns a socket path, for `aglow-mux` and the Afterglow socket), `Run.cpp` (`aglow run`), `Socket.cpp` (the socket lookup of clients, and the sockets of the mux daemon), `Remote.cpp` (`aglow remote-prune` and the query of `aglow run`) and `RemoteOsc.h` (the OSC 24569 answer that the parser needs), for remote commands, `Base64.h`, `Hex.h`, `Text.h`, `Sha256.cpp`, `Random.cpp`, `Zlib.cpp`; zlib-ng and xxHash from the archives that `cmake/AfterglowDependencies.cmake` pins |
| Image decoders | `libs/afterglow-image/` (no Qt; for `aglow` and `aglow-mux`, which call it only in a child process with limits): `Decode.cpp` (the format from the signature, the size from the header, the contract in `Decode.h`), `Png.cpp` (with APNG), `Jpeg.cpp` and `WebP.cpp` (with animations) through libpng, libjpeg-turbo and libwebp, which it builds in, and its own `Gif.cpp` (animations), `Bmp.cpp`, `Tiff.cpp` and `Pnm.cpp` readers; `Color.cpp` (ICC and cICP to sRGB through Little CMS); `notices/IJG.txt` (the IJG acknowledgment, installed as `NOTICE.IJG`); tests in `libs/afterglow-image/tests/` (`Image.*`); local panes decode through `aglow-mux --decode-images` (`afterglow/src/ProgramImages.cpp`) |
| PTY | `libs/afterglow-pty/src/Pty.cpp`: spawn, the reader thread, bounded input queue, the pipes of overlays; tests in `libs/afterglow-pty/tests/` (`PtyLib.*`) |
| Renderer | `libs/afterglow-render/`: `GridRenderer.cpp` (panes, window composition, the overview and other tabs), `PostChain.cpp` (shader chains, buffers, budgets, the pane and tab images), `ShaderProgram.*` (the uniform mirrors of the GLSL contract), `GlyphCache.cpp`, `FontSet.cpp`, `Bidi.cpp`, `GpuDevice.cpp` |
| Window | `afterglow/src/TerminalWindow.cpp` (input routing, render loop, panes and tabs), `TerminalWindowLayout.cpp`, `TerminalWindowOverview.cpp` (overview, tab transitions, pane effects), `TerminalWindowProject.cpp`, `TerminalWindowScript.cpp`, `TerminalWindowControl.cpp` (the calls of `afterglow ctl`: neighbors, window state, captures), `TerminalWindowTransfer.cpp` (the download and upload questions, the pager), `TerminalWindowDock.cpp` (script docks: layout and hits), `DockArea.cpp` (one dock's text and snapshot), `TerminalWindowOverlay.cpp` (overlays over panes: open, fade, end), `PaneOverlay.*` (an overlay's program and terminal), `Pane.cpp`, `SplitTree.cpp`, `KeyMapping.cpp`, `XkbKeyboard.cpp`, `animation/` |
| Chrome and QML | `afterglow/src/chrome/`, `afterglow/qml/` (tab bar, palette, prompts, menus) |
| Configuration | `afterglow/src/config/`: `Settings.*` (schema, defaults, `SettingsStore` over PhosphorConfig), `Keybinds.*`, `KeyModes.*`, `Theme.*`; `data/themes/` |
| Shader library | `afterglow/src/shaders/`: `ShaderLibrary.*` (the pack registry, with package packs), `ShaderControls.*`; the Phosphor and neutral packs that install in `data/shaders/`, the contract in `data/shaders/shared/`, the example packs in `examples/shaders/` |
| Scripting | `afterglow/src/scripting/`: `ScriptHost.*` (Luau VMs, events, effect validation), `ScriptControl.cpp` (effects applied to windows), `ScriptPackage.*`, `ScriptState.*`, `ScriptTasks.*`, `OverlaySpec.*` (the options of an overlay, for scripts and control), the prelude `afterglow.luau` and the declarations `afterglow.d.luau`; examples in `examples/scripts/` and `examples/packages/`; the bundled Agent Fleet package in `data/packages/agent-fleet/` (its Luau modules, shader packs, agent hooks and skill), with its tests in `afterglow/tests/ScriptHostTest.cpp` (`AgentFleet*`) and `AgentFleetHookTest.cpp`, and the user document `docs/AGENT-FLEET.md` |
| Control | `afterglow/src/control/`: `Control.cpp`, `ControlSocket.cpp` (the `control` target of the phosphor-ipc socket), `CommandSocket.cpp` (the `commands` target: script commands for `aglow run`, and the `remote` target), `RemoteSockets.cpp` (the sockets that `afterglow ssh` forwards for remote commands), `ControlProject.cpp` (projects and directories), `ControlMux.cpp` (the mux sessions of scripts, and the watch of their list through `DaemonLink` of `afterglow/src/mcp/`, with its tests in `afterglow/tests/ScriptMuxTest.cpp`), `SessionControl.cpp` (the calls of `afterglow ctl --session` that the daemon passes to the window of the session), `OverlayInputs.cpp` (the standard input of overlays that comes before the overlay call), `IpcClient.cpp`, `Ctl.cpp` (`afterglow ctl`), `CtlRuns.cpp` (`afterglow ctl run`, `wait` and `--wait-text`, through `PaneRuns`, with their runner `afterglow/tests/ctl_run.py`); the socket and the launch handoff in `afterglow/src/app/InstanceSocket.cpp` and `main.cpp` |
| MCP server | `afterglow/src/mcp/`: `Mcp.cpp` (`afterglow mcp`: the command line, the agent session, its binding, the server), `McpTools.cpp` (the tools and their handlers), `McpWorkflows.cpp` (`open_project`, `save_project` and `run_script_command`), `McpToolParts.h` (the schema pieces and handler helpers that the tool files share), `DaemonLink.cpp` (the connection to the daemon that never waits: a write queue and socket notifiers); the protocol is `phosphor-mcp` in phosphor-libs; `afterglow/src/control/PaneRuns.cpp` (`run`, `wait` and `send` over the control calls of a pane, with their waits: the core that a front end gives its own wording); `afterglow/src/control/SessionLaunch.cpp` (the launch of a new pane of a session, for `afterglow ctl --session` and `afterglow mcp`); tests in `afterglow/tests/McpToolsTest.cpp` and `afterglow/tests/mcp_session.py`; the user document `docs/MCP.md` |
| Mux | `mux/`: `aglow-mux` (no Qt) with `Daemon.cpp` (the daemon socket and the lifetimes), `DaemonControl.cpp` (the control target of a session, for `afterglow ctl --session`), `DaemonWatch.cpp` (the events of a session for `afterglow ctl watch`), `DaemonJoin.cpp` (a pane that joins another session of the daemon, with its program running), `DaemonCommands.cpp` (the relay of `aglow run` in a session pane to the window), `DaemonRemote.cpp` (the sockets of `afterglow ssh` in session panes, relayed to the window), `Proxy.cpp` (`aglow-mux proxy`, which carries a connection for the `--ssh` option of `afterglow mux`), `Session.cpp` (a session's panes and their layout), `MuxPane.cpp` (a PTY and its terminal, the host calls that wait for the window, and the answers while no window shows the session), `ImageDecoder.cpp` (the client of the image decoder, `mux/include/ImageDecoder.h`, that the daemon and the window use) and `ImageServer.cpp` (the server `aglow-mux --decode-images`, which forks a process with limits for each PNG or iTerm2 image, through `libs/afterglow-image`); `Attach.cpp` (the daemon's side of a window that shows a session: its connection, its stream, the frames of its panes and its input); `mux/protocol/MuxStream.*` (the events and the input on that stream), `MuxLayout.*` (the tabs and splits of a session, which the daemon keeps and the window sends), `MuxHost.*` (the calls of a pane's terminal to its host that the window answers: bells, notifications, the clipboard, transfers, drag and drop, downloads, pointer shapes, user variables, shell integration commands and reports), `MuxCodec.h` (the varints of both codecs), `MuxConnect.*` (how a client reaches the daemon: its sockets, or `aglow-mux proxy` over ssh), `MuxStart.*` (the start of the daemon, Qt-free, for `afterglow mux new`, the proxy, and the sessions of projects that the window starts in `MuxSessions.cpp`); `afterglow/src/mux/`: `MuxClient.cpp` (a window's link to a session, for its session panes in `Pane`), `MuxSessions.cpp` (the start and lookup of sessions for `afterglow mux` and projects), `MuxRoute.cpp` (the ssh route to the daemon of another host, with `Mux.remoteCommand`), `MuxCommands.cpp` (the command clients that the daemon passes to the window); `libs/afterglow-vt/src/StateSync.cpp` (the codec `afterglow.state.v1`: a writer that sends what changed in a terminal, and a reader that applies it to a replica terminal in a window); `mux/protocol/MuxProtocol.*` (the calls and their values, linked by the application too); `IpcServer.cpp` in `libs/afterglow-proto` (the server side of the phosphor-ipc wire format); `afterglow/src/control/Mux.cpp` (`afterglow mux`); `afterglow/src/PaneLaunch.cpp` (the program and environment of a new pane, for windows and sessions); tests in `mux/tests/` (`Mux.*`, with `TestDaemon.h`, which the native tests, `afterglow/tests/MuxClientTest.cpp` and `afterglow/tests/ScriptMuxTest.cpp` use too); the user document `docs/MUX.md` |
| Shell and desktop | `afterglow/src/shell/` (shell integration, `afterglow ssh`, and `Aglow.cpp`, which runs `aglow` for `afterglow run`, `transfer`, `dnd`, `icat` and `clipboard`), `data/shell-integration/`, `data/completions/` (the Bash, Zsh and Fish completions of `afterglow` and `aglow`), `afterglow/src/desktop/` (accessibility, drag and drop, file transfer), `afterglow/src/audio/` |
| Tests | `libs/*/tests/`, `afterglow/tests/` (GTest, and the Python acceptance runners), `mux/tests/` (`afterglow_mux_tests`), `tools/aglow/tests/` (`aglow_tests` and the Python tests of `aglow`), `tools/conformance/`, `tools/fuzz/` |
| Tools | `tools/render/` (`afterglow_renderpng`), `tools/bench/`, `tools/generate-reference.py`, `tools/gen_unicode_tables.py`, `tools/vtdiff/`, `tools/sanitizers/`; `tools/aglow/` (`aglow`, the static client of the Kitty protocols and of script commands: no Qt, no Phosphor, only `libs/afterglow-proto` and `libs/afterglow-image`, with the inline `AfterglowPty/CloseFrom.h`) |
