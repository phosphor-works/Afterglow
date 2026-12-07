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
  (`AFTERGLOW_PANE_ID` is set). `afterglow ctl`, `aglow run`, `afterglow run` and `afterglow ssh` reach the user's
  terminal through `AFTERGLOW_SOCKET` or the display socket, and `afterglow ssh` runs `ssh -O` on the user's shared ssh
  connections. Run them only against a test Afterglow with `AFTERGLOW_PANE_ID` and `AFTERGLOW_SESSION` cleared, or in a
  nested KWin (`afterglow:verify-live`, `nested_desktop.py`). Never run `pkill afterglow`.
- **Never touch the user's mux daemon or TTY.** `afterglow mux`, `aglow-mux`, `afterglow mcp`, `afterglow ctl --session`,
  and `aglow` subcommands that open `/dev/tty` or query tmux reach the user's sessions even inside a nested KWin. See
  `.claude/rules/mux-and-mcp.md` and `.claude/rules/aglow-tty.md` for the isolation checklist.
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

[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) holds the file-by-file source map for every library, application area,
daemon, test suite and tool. Subsystem isolation rules live in `.claude/rules/mux-and-mcp.md` and
`.claude/rules/aglow-tty.md`.
