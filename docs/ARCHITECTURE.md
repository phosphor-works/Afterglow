<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Architecture and source map

This page lists the main source files of Afterglow by subsystem. Developers and code reviewers read it to locate the
implementation and tests for each library, application area, daemon and tool.

## Core libraries

| Area | Files |
| --- | --- |
| Terminal core | `libs/afterglow-vt/`: `Terminal.cpp` (parser and dispatch), `Screen.cpp` (grid, scrollback and reflow), `Input.cpp` (key and mouse encoding), `Graphics.cpp`, `Sixel.cpp`, `ITerm2.cpp`, `Notifications.cpp`, `ShellContext.cpp` (OSC 133 and host context), `StateSync.cpp` (`afterglow.state.v1` sync codec), `Unicode.cpp` and generated `UnicodeTables.inc`. |
| Protocol formats | `libs/afterglow-proto/` (no Qt): `Transfer.cpp` and `Delta.cpp` (OSC 5113), `DragDrop.cpp` (OSC 72), `Graphics.cpp` (APC G), `Clipboard.cpp` (OSC 5522 and OSC 52), `Color.*` (X11, OKLCH, CIE LAB), `Placeholder.h`, `TransferClient.cpp`, `TransferPath.cpp`, `FdDelta.cpp`, `Fd.h`, `DndTree.cpp`, `DndUri.cpp`, `Version.h`, `Json.cpp`, `Ipc.cpp`, `IpcServer.cpp`, `Lock.cpp`, `Run.cpp`, `Socket.cpp`, `Remote.cpp`, `RemoteOsc.h`, `Base64.h`, `Hex.h`, `Text.h`, `Sha256.cpp`, `Random.cpp`, `Zlib.cpp`. Pins zlib-ng and xxHash in `cmake/AfterglowDependencies.cmake`. |
| Image decoders | `libs/afterglow-image/` (no Qt; runs in a limited child process): `Decode.cpp` and `Decode.h`, `Png.cpp` (with APNG), `Jpeg.cpp` and `WebP.cpp` (via bundled libpng, libjpeg-turbo and libwebp), `Gif.cpp`, `Bmp.cpp`, `Tiff.cpp`, `Pnm.cpp`, `Color.cpp` (ICC and cICP through Little CMS), `notices/IJG.txt` (installs as `NOTICE.IJG`). Local panes decode through `aglow-mux --decode-images` (`afterglow/src/ProgramImages.cpp`). |
| PTY | `libs/afterglow-pty/src/Pty.cpp`: child spawn, PTY reader thread, bounded input queue and overlay pipes. |
| Renderer | `libs/afterglow-render/`: `GridRenderer.cpp` (panes, window composition, overview and tab transitions), `PostChain.cpp` (shader chains, buffers, budgets, pane and tab images), `ShaderProgram.*` (uniform mirrors of the GLSL contract), `GlyphCache.cpp`, `FontSet.cpp`, `Bidi.cpp`, `GpuDevice.cpp`. |

## Application and chrome

| Area | Files |
| --- | --- |
| Window | `afterglow/src/`: `TerminalWindow.cpp` (input routing, render loop, panes and tabs), `TerminalWindowLayout.cpp`, `TerminalWindowOverview.cpp` (overview, tab transitions and pane effects), `TerminalWindowProject.cpp`, `TerminalWindowScript.cpp`, `TerminalWindowControl.cpp` (`afterglow ctl` window calls), `TerminalWindowTransfer.cpp` (transfer prompts and pager), `TerminalWindowDock.cpp` (script docks), `DockArea.cpp`, `TerminalWindowOverlay.cpp` (pane overlays), `PaneOverlay.*`, `Pane.cpp`, `PaneLaunch.cpp`, `SplitTree.cpp`, `KeyMapping.cpp`, `XkbKeyboard.cpp`, `animation/`. |
| Chrome and QML | `afterglow/src/chrome/`, `afterglow/qml/` (tab bar, command palette, prompts and menus). |
| Configuration | `afterglow/src/config/`: `Settings.*` (schema, defaults and `SettingsStore` over PhosphorConfig), `Keybinds.*`, `KeyModes.*`, `Theme.*`, and themes in `data/themes/`. |
| Shader library | `afterglow/src/shaders/`: `ShaderLibrary.*` (pack registry including package packs), `ShaderControls.*`, installed packs in `data/shaders/`, shared contract headers in `data/shaders/shared/`, and example packs in `examples/shaders/`. |
| Scripting | `afterglow/src/scripting/`: `ScriptHost.*` (Luau VMs, events and effect validation), `ScriptControl.cpp`, `ScriptPackage.*`, `ScriptState.*`, `ScriptTasks.*`, `OverlaySpec.*`, prelude `afterglow.luau`, declarations `afterglow.d.luau`, examples in `examples/scripts/` and `examples/packages/`, and bundled Agent Fleet in `data/packages/agent-fleet/` (tests in `ScriptHostTest.cpp` and `AgentFleetHookTest.cpp`, documented in [AGENT-FLEET.md](AGENT-FLEET.md)). |
| Shell and desktop | `afterglow/src/shell/` (shell integration, `afterglow ssh`, `Aglow.cpp`), `data/shell-integration/`, `data/completions/` (Bash, Zsh and Fish completions), `afterglow/src/desktop/` (accessibility, drag and drop, file transfer), `afterglow/src/audio/`. |

## Control, MCP and mux

| Area | Files |
| --- | --- |
| Control | `afterglow/src/control/`: `Control.cpp`, `ControlSocket.cpp` (`control` target), `CommandSocket.cpp` (`commands` and `remote` targets), `RemoteSockets.cpp` (`afterglow ssh` forwarded sockets), `ControlProject.cpp`, `ControlMux.cpp` (script mux sessions via `DaemonLink`, tested in `ScriptMuxTest.cpp`), `SessionControl.cpp` (`afterglow ctl --session`), `OverlayInputs.cpp`, `IpcClient.cpp`, `Ctl.cpp`, `CtlRuns.cpp` (`afterglow ctl run` and `wait` via `PaneRuns`, tested by `ctl_run.py`), `Mux.cpp` (`afterglow mux`), `PaneRuns.cpp`, `SessionLaunch.cpp`, and launch handoff in `afterglow/src/app/InstanceSocket.cpp` and `main.cpp`. |
| MCP server | `afterglow/src/mcp/`: `Mcp.cpp` (`afterglow mcp` CLI, agent session and server), `McpTools.cpp`, `McpWorkflows.cpp` (`open_project`, `save_project`, `run_script_command`), `McpToolParts.h`, `DaemonLink.cpp` (non-blocking daemon write queue and socket notifiers). Uses `phosphor-mcp` in phosphor-libs. Tested in `McpToolsTest.cpp` and `mcp_session.py`, documented in [MCP.md](MCP.md). |
| Mux daemon | `mux/` (no Qt): `Daemon.cpp`, `DaemonControl.cpp`, `DaemonWatch.cpp`, `DaemonJoin.cpp`, `DaemonCommands.cpp`, `DaemonRemote.cpp`, `Proxy.cpp` (`aglow-mux proxy` over ssh), `Session.cpp`, `MuxPane.cpp`, `ImageDecoder.cpp` and `mux/include/ImageDecoder.h`, `ImageServer.cpp` (`aglow-mux --decode-images`), `Attach.cpp`, `mux/protocol/` (`MuxStream.*`, `MuxLayout.*`, `MuxHost.*`, `MuxCodec.h`, `MuxConnect.*`, `MuxStart.*`, `MuxProtocol.*`). Window client in `afterglow/src/mux/`: `MuxClient.cpp`, `MuxSessions.cpp`, `MuxRoute.cpp`, `MuxCommands.cpp`. Documented in [MUX.md](MUX.md). |

## Tests and tools

| Area | Files |
| --- | --- |
| Tests | `libs/afterglow-image/tests/` (`Image.*`), `libs/afterglow-pty/tests/` (`PtyLib.*`), `libs/*/tests/`, `afterglow/tests/` (GTest, Python acceptance runners, `MuxClientTest.cpp`, `ScriptMuxTest.cpp`), `mux/tests/` (`afterglow_mux_tests` and `TestDaemon.h`), `tools/aglow/tests/` (`aglow_tests` and Python tests), `tools/conformance/`, `tools/fuzz/`. |
| Tools | `tools/render/` (`afterglow_renderpng`), `tools/bench/`, `tools/generate-reference.py`, `tools/gen_unicode_tables.py`, `tools/vtdiff/`, `tools/sanitizers/`, and `tools/aglow/` (static client with no Qt and no Phosphor, linking only `libs/afterglow-proto`, `libs/afterglow-image` and inline `AfterglowPty/CloseFrom.h`). |

## See also

- [Build instructions](BUILD.md)
- [Testing](TESTING.md)
- [Command line and control socket](CONTROL.md)
- [The MCP server](MCP.md)
- [The mux daemon](MUX.md)
