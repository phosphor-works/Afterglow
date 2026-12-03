<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Native terminal performance

This page gives the performance of Afterglow, its test conditions and a comparison with other terminals.
It is for developers who change the terminal core, the renderer or the session daemon.
The native benchmark measures the application in a headless KWin desktop.
The headless VT benchmark measures the terminal core without a window.
See [testing](TESTING.md#native-performance-measurements) for the commands of the native benchmark.

## Test conditions

All measurements on this page come from one machine.
Afterglow renders with Vulkan, and it runs on Linux only.

| Condition | Value |
| --- | --- |
| CPU | AMD Ryzen 9 9950X3D, 16 cores. The runs used the 8 cores of the second CCD (CPUs 8 to 15 and 24 to 31) |
| GPU | AMD Radeon RX 9070 XT, Mesa 26.3.1 (RADV) |
| Memory | 30 GiB |
| System | CachyOS, Linux 7.3.7, Qt 6.12.1, KWin 6.8.3 |
| Desktop | A headless KWin with the virtual backend, one 60 Hz output of the window size, and a private session bus |
| Build type | `RelWithDebInfo` |
| Viewport | Windows of exactly 1920×1080 and 3840×2160 pixels, scale 1 |
| Font | Monaspace Neon Var, 11 points |
| Appearance | Basic controls, generic platform theme, opaque background, no audio. The shader, panes and overview cases set their own packs |
| Power | Normal power management, no locked clocks |
| Load | The 1-minute load average was between 1.1 and 3.3 |

## Data

The measurements come from one run of each benchmark.

| Data | Contents | Files |
| --- | --- | --- |
| Native benchmark | 540 case runs: three repeats of each case, on each path, at each size, with 15-second cases | [Summary and ranges](../data/benchmarks/native-2026-12-02.summary.json), [compressed raw samples](../data/benchmarks/native-2026-12-02.raw.json.gz) |
| Input latency of terminals | Three runs of 300 samples for each terminal | [Results](../data/benchmarks/latency-2026-12-02.json) |
| Throughput and memory of terminals | Three rounds of the output session and of DOOM-fire-zig for each terminal | [Results](../data/benchmarks/compare-2026-12-02.json) |
| Headless VT benchmark | The output of each mode of `afterglow_vtbench` | [Output](../data/benchmarks/vtbench-2026-12-02.txt) |

The first run of the scripts case timed calls that ScriptHost had dropped.
The data set has a second run of that case, which a fixed benchmark made after the main run.
The field `scripts_case` of the environment record names its commit.

The tables show medians of per-run statistics.
Percentiles are not pooled across runs.
Maximum columns show the largest sample.
CPU rates use the actual elapsed time. 100% is one full CPU core.

## Comparison with other terminals

Two tools compare Afterglow with other terminals in the same way: `tools/bench/terminal_latency.py` and `tools/bench/terminal_compare.py`.
Each terminal runs alone and full screen in a headless KWin at 1920×1080.
The session pane of Afterglow runs in a private `aglow-mux` daemon, as tmux runs the pane program of kitty and foot.
The terminals are the same versions in each table.

| Terminal | Version |
| --- | --- |
| Afterglow | The build of this data set |
| kitty | 0.51.1 |
| foot | 1.28.0 |
| Ghostty | 1.4.0 |
| Alacritty | 0.17.0 |
| Konsole | 26.08.3 |
| tmux | 3.8, in kitty and in foot |

### Input latency

`terminal_latency.py` uses the default settings of each terminal.
The runner types the Return key through KWin's emulated input, as a keyboard does.
The pane program writes an acknowledgment 50 ms after it reads the key.
A sample is the time from the key to the first commit of the terminal's window after the acknowledgment, without the 50 ms.
Each terminal had three runs of 300 samples. The 1-minute load average was between 0.9 and 3.8.
The Afterglow rows come from a later build of the same day, on the same machine and in the same conditions.
For these runs, the 1-minute load average was between 0.5 and 1.5.
The other terminals keep their runs.
The field `afterglow_rows` of the environment record names the commit.

| Terminal | p50 (ms) | p95 (ms) | p99 (ms) | Maximum (ms) | Key to program p50 (ms) | Program to commit p50 (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| kitty | 0.48 | 0.75 | 0.83 | 1.01 | 0.19 | 0.25 |
| tmux in kitty | 0.57 | 0.87 | 1.00 | 3.45 | 0.22 | 0.30 |
| Alacritty | 0.66 | 0.94 | 1.02 | 1.51 | 0.29 | 0.34 |
| Afterglow | 0.79 | 1.04 | 1.12 | 2.50 | 0.33 | 0.41 |
| foot | 0.81 | 0.96 | 1.07 | 6.30 | 0.13 | 0.67 |
| Afterglow, session pane | 0.85 | 1.15 | 1.24 | 2.74 | 0.36 | 0.49 |
| tmux in foot | 0.89 | 1.07 | 1.21 | 7.63 | 0.15 | 0.74 |
| Ghostty | 1.59 | 2.17 | 2.33 | 8.99 | 0.91 | 0.69 |
| Konsole | 10.79 | 11.08 | 11.17 | 12.55 | 0.43 | 10.34 |

The key to program column is the time until the pane program read the key.
The program to commit column starts when the program wrote its acknowledgment.
A commit is not the time that the display shows the frame.

### Throughput

`terminal_compare.py` gives each terminal Monaspace Neon Var at 11 points and a scrollback limit of 100,000 lines. Its other settings are the defaults.
It ran three rounds. In each round, the terminals ran in turn. The 1-minute load average was between 1.3 and 5.9.
The Afterglow rows come from a later build, on 2026-12-03, on the same machine and in the same conditions.
For these runs, the 1-minute load average was between 1.8 and 3.8.
The other terminals keep their runs.
The field `afterglow_rows` of the environment record names the commit.
Afterglow's grid in these runs is 182×56, not the 212×59 of the first runs, with the same font file and the same settings.

[DOOM-fire-zig](https://github.com/const-void/DOOM-fire-zig) draws a full-screen fire with 256-color SGR sequences and the `▀` character.
Each frame is one write of 159 to 169 KiB to the terminal.
The program counts the frames that it writes in 15 seconds.
As a result, the frame rate shows how fast a terminal reads and parses output. It does not show the frames that the terminal shows on the display.
The program is commit `eb0631b` with the port of `tools/bench/doomfire`, built with Zig 0.17.1 in `ReleaseFast` mode.
Later runs use [doomfire](https://github.com/phosphor-works/doomfire), a C port of this program that `tools/bench/doomfire/build.sh` builds. It writes the same frame bytes.
The cells per second column compares the terminals best, because the font and the window give each terminal a different grid.

| Terminal | Grid | Frames per second (three rounds) | Median | Cells per second |
| --- | --- | --- | ---: | ---: |
| Afterglow | 182×56 | 1,871, 1,876, 1,874 | 1,874 | 19.1 M |
| Alacritty | 213×58 | 1,422, 1,558, 1,570 | 1,558 | 19.2 M |
| foot | 213×60 | 1,527, 1,527, 1,529 | 1,527 | 19.5 M |
| Ghostty | 212×56 | 1,193, 1,195, 1,247 | 1,195 | 14.2 M |
| kitty | 213×56 | 1,049, 1,051, 1,051 | 1,051 | 12.5 M |
| Afterglow, session pane | 182×56 | 1,013, 986, 1,007 | 1,007 | 10.3 M |
| Konsole | 210×60 | 621, 621, 626 | 621 | 7.8 M |
| tmux in kitty | 213×55 | 121, 121, 122 | 121 | 1.4 M |
| tmux in foot | 213×59 | 112, 114, 114 | 114 | 1.4 M |

The output session writes 64 MiB of each kind of output, with the same bytes in each terminal.
The time of an output starts at its first byte.
It ends at the first commit of the window after the terminal answered a cursor report request that follows the output.
The table gives the median of the three rounds.

| Terminal | ASCII lines (MB/s) | SGR-colored words (MB/s) | Unicode words (MB/s) |
| --- | ---: | ---: | ---: |
| Ghostty | 613 | 132 | 217 |
| foot | 264 | 382 | 151 |
| Afterglow | 234 | 232 | 109 |
| kitty | 166 | 217 | 143 |
| Alacritty | 140 | 198 | 126 |
| Afterglow, session pane | 131 | 106 | 59 |
| tmux in kitty | 74 | 40 | 9 |
| tmux in foot | 70 | 40 | 8 |
| Konsole | 7 | 19 | 10 |

ASCII lines have 20 to 119 random printable characters.
SGR-colored words have six letters, each in a 256-color SGR color.
Unicode words are Japanese, Chinese and Korean words, emoji, a ZWJ family sequence and accented Latin words.
The three rounds of each terminal are within 9% of their median.

### Memory

The output session also samples the memory of each terminal at three moments.
Idle is 3 seconds after the start.
Scrollback full is after 102,160 rows of 73 characters, which fill the scrollback of 100,000 lines and the screen.
After the output is after the 64 MiB of each kind of output.
The PSS is the sum of the PSS of the terminal's processes, from `smaps_rollup`.
PSS divides each shared page between the processes that map it.
As a result, the PSS of a terminal also changes with the other programs that use the same libraries.
The processes are those that the terminal runs, the tmux server of the tmux variants, and the `aglow-mux` daemon of the session pane. The pane program is not one of them.
The GPU memory is the resident VRAM and GTT of the DRM clients of these processes, from their `fdinfo`.

| Terminal | Idle PSS (MiB) | Scrollback full PSS (MiB) | After the output PSS (MiB) | VRAM (MiB) | GTT (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| tmux in foot | 30.4 | 86.1 | 119.3 | Not reported | Not reported |
| Ghostty | 110.2 | 112.5 | 120.9 | 112.1 | 16.0 |
| Afterglow | 96.4 | 115.4 | 182.7 | 100.8 | 2.0 |
| Afterglow, session pane | 98.4 | 120.2 | 194.9 | 100.8 | 2.0 |
| Konsole | 68.8 | 187.1 | 203.0 | Not reported | Not reported |
| tmux in kitty | 133.0 | 188.6 | 227.7 | 53.4 | 16.0 |
| foot | 25.3 | 281.7 | 358.1 | Not reported | Not reported |
| Alacritty | 59.5 | 551.1 | 574.6 | 43.4 | 16.3 |
| kitty | 129.0 | 784.6 | 790.3 | 53.4 | 16.0 |

The table is in the order of the scrollback full column. The VRAM and GTT columns are after the output.
foot and Konsole draw with the CPU into shared memory. Their processes have no DRM client, so the driver reports no GPU memory for them.
Ghostty limits its scrollback in bytes, not lines, and keeps its default limit of 10,000,000 bytes.
Its PSS grows by less than 3 MiB with the scrollback full, so its scrollback does not hold the 100,000 lines of the other terminals.
The window of a session pane keeps the newest 5,000 rows (`Mux.windowHistory`). The daemon keeps all 100,000.

## Local pane

These workloads run a program on the window's own PTY.

| Workload | 1080p CPU (%) | 4K CPU (%) | 1080p frame p95 (ms) | 4K frame p95 (ms) | 1080p GPU p95 (ms) | 4K GPU p95 (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Idle | 0.00 | 0.07 | — | — | — | — |
| Idle with blink | 0.21 | 0.21 | 0.86 | 1.45 | 0.054 | 0.169 |
| Scroll, 100,000 rows | 4.53 | 8.60 | 1.05 | 1.84 | 0.065 | 0.226 |
| Scroll, 1,000,000 rows | 4.95 | 8.04 | 1.17 | 1.75 | 0.065 | 0.184 |
| Wheel, eased, 1,000,000 rows | 5.99 | 8.18 | 1.22 | 1.68 | 0.053 | 0.225 |
| Wheel, immediate, 1,000,000 rows | 5.72 | 8.11 | 1.17 | 1.71 | 0.053 | 0.226 |
| Resize, 100,000 rows | 9.31 | 9.89 | 16.97 | 16.99 | 0.060 | 0.218 |
| Input | 1.00 | 1.21 | 0.73 | 1.33 | 0.047 | 0.153 |
| Input with output | 8.24 | 13.51 | 0.87 | 1.54 | 0.052 | 0.166 |

An idle window draws no frames.
The resize case changes the size 20 times a second. Each resize frame takes about one display interval of 16.7 ms.
Without shader packs, the window uses about 101 MiB of video memory at 1080p, and 171 to 235 MiB at 4K.

## Session panes

These workloads run the program in a session of a private `aglow-mux` daemon.
On the session path, the window attaches to the daemon's socket.
On the ssh path, the window reaches the daemon through `aglow-mux proxy` over a private `sshd` on the same computer.
The transport column is the CPU of `ssh`, `sshd` and the proxy.
The table gives the CPU of each process at 1080p.

| Workload | Session: window (%) | Session: daemon (%) | ssh: window (%) | ssh: daemon (%) | ssh: transport (%) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Idle with blink | 0.21 | 0.00 | 0.14 | 0.00 | 0.00 |
| Scroll, 100,000 rows | 6.43 | 1.71 | 7.26 | 2.29 | 4.03 |
| Scroll, 1,000,000 rows | 6.66 | 1.86 | 7.20 | 2.00 | 4.61 |
| Wheel, eased, 1,000,000 rows | 4.71 | 0.00 | 4.47 | 0.07 | 0.00 |
| Wheel, immediate, 1,000,000 rows | 4.51 | 0.00 | 4.40 | 0.00 | 0.00 |
| Resize, 100,000 rows | 6.22 | 4.82 | 6.67 | 4.84 | 4.45 |
| Input | 0.78 | 0.11 | 0.77 | 0.11 | 0.11 |
| Input with output | 3.76 | 5.99 | 4.57 | 7.82 | 3.55 |
| Image | 8.44 | 50.40 | 10.01 | 43.71 | 47.30 |
| Transfer, random bytes | 100.75 | 101.44 | 85.96 | 98.69 | 106.43 |
| Transfer, log rows | 34.90 | 10.92 | 33.38 | 10.93 | 12.74 |

A wheel scroll moves the view of the window's own copy of the history.
The daemon does no work for it, unless the view reaches rows that the window does not keep (`Mux.windowHistory`).
The frame service p95 of the session paths is within 0.3 ms of the local pane in every workload.

## Input response

The time starts at the Return key. The terminal column ends when the window's terminal has the acknowledgment of the pane program.
The frame column ends when a submitted frame shows it.

| Path | Workload | 1080p key to terminal p50 / p95 (ms) | 1080p key to frame p50 / p95 (ms) | 4K key to frame p50 / p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| Local | Input | 0.11 / 0.19 | 0.67 / 0.91 | 1.02 / 1.41 |
| Local | Input with output | 0.03 / 0.29 | 8.69 / 16.43 | 9.46 / 16.60 |
| Session | Input | 0.13 / 0.20 | 0.60 / 0.82 | 1.23 / 1.67 |
| Session | Input with output | 0.08 / 0.39 | 8.72 / 16.06 | 9.44 / 16.67 |
| ssh | Input | 0.28 / 0.44 | 0.75 / 1.06 | 1.24 / 1.77 |
| ssh | Input with output | 0.18 / 0.53 | 8.94 / 16.65 | 9.24 / 16.68 |

In the input with output workload, the pane program writes 4 MiB/s on each path.
The window then draws one frame in each display interval of 16.7 ms.
The acknowledgment waits for the next of these frames, on average half an interval.

## History memory

The history case keeps 0, 100,000 or 1,000,000 rows of 75 characters, and then measures the idle processes.
The table gives the PSS at 1080p in MiB.

| History rows | Local: window | Session: window | Session: daemon | ssh: daemon | Detached: daemon |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0 | 77.6 | 81.9 | 3.2 | 2.9 | 3.2 |
| 100,000 | 98.2 | 89.1 | 29.6 | 17.0 | 17.1 |
| 1,000,000 | 227.5 | 94.8 | 149.7 | 143.5 | 142.6 |

The window of a session keeps the newest 5,000 history rows (`Mux.windowHistory`), and the daemon keeps all of them.
A detached session has no window.

## Shader packs

The shader case runs the scroll case over 1,000 history rows with the packs of one variant.

| Variant | 1080p GPU p50 / p95 (ms) | 4K GPU p50 / p95 (ms) | 1080p CPU (%) | 1080p window PSS (MiB) | 1080p window start (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| No packs | 0.053 / 0.065 | 0.183 / 0.226 | 5.20 | 83.8 | 20.2 |
| `bloom` | 0.261 / 0.319 | 0.990 / 0.994 | 5.19 | 85.9 | 21.5 |
| `cursor-trail` | 0.128 / 0.158 | 0.449 / 0.555 | 5.35 | 84.5 | 22.1 |
| `phosphor-depths` | 0.631 / 0.645 | 2.416 / 2.468 | 5.02 | 84.8 | 23.4 |
| `crt-curve` | 0.087 / 0.087 | 0.306 / 0.378 | 5.21 | 85.1 | 18.5 |
| `feedback-glow` | 0.149 / 0.182 | 0.525 / 0.644 | 5.20 | 85.8 | 20.1 |
| `depth-trails` | 0.228 / 0.279 | 0.784 / 0.966 | 4.96 | 85.8 | 22.2 |
| `orrery` | 0.235 / 0.287 | 0.784 / 0.796 | 5.16 | 87.0 | 22.0 |
| `mesh-reactor` | 0.653 / 0.791 | 2.186 / 2.200 | 5.21 | 86.1 | 24.2 |
| Phosphor scene | 7.356 / 7.611 | 13.337 / 13.612 | 5.32 | 87.5 | 21.2 |

The window start includes the compile of the packs. The runner keeps one shader cache for the cases of a size, so a pack compiles once.

## Pane effects and the overview

The panes case draws 1, 4, 16 or 32 panes in one tab. Each pane program writes 60 rows a second.
Each pane program first reports a shell on another host. As a result, `Shaders.paneEffects` marks every pane, and its pass runs in each frame.
The variant with no pane effects draws the same panes without the pass.
The table gives the GPU time of the whole frame, p50 / p95 in ms.
The panes case ran again on 2026-12-03 with a later build, on the same machine and in the same conditions.
In that build, the pass looks only at the pane under each pixel.
The field `later_cases` of the environment record names the commit.

| Panes | Size | No pane effects | `plain-panes` | `phosphor-panes` | Frame p95, `phosphor-panes` (ms) |
| ---: | --- | ---: | ---: | ---: | ---: |
| 1 | 1080p | 0.065 / 0.065 | 0.116 / 0.117 | 0.121 / 0.122 | 1.06 |
| 4 | 1080p | 0.094 / 0.095 | 0.148 / 0.149 | 0.153 / 0.154 | 1.38 |
| 16 | 1080p | 0.099 / 0.100 | 0.179 / 0.181 | 0.185 / 0.186 | 1.31 |
| 32 | 1080p | 0.101 / 0.101 | 0.227 / 0.228 | 0.232 / 0.233 | 1.23 |
| 1 | 4K | 0.223 / 0.227 | 0.406 / 0.414 | 0.425 / 0.433 | 1.65 |
| 4 | 4K | 0.331 / 0.332 | 0.525 / 0.526 | 0.544 / 0.546 | 2.33 |
| 16 | 4K | 0.311 / 0.389 | 0.547 / 0.548 | 0.563 / 0.564 | 2.84 |
| 32 | 4K | 0.314 / 0.394 | 0.680 / 0.682 | 0.696 / 0.697 | 2.77 |

The overview case puts 4 or 16 panes in 4 tabs. It opens the overview, moves the highlight, and closes it, again and again.
The GPU column has only the frames that the overview was open for.

| Panes | Size | Pack | Overview GPU p50 / p95 (ms) | Overview frame p95 (ms) | CPU (%) |
| ---: | --- | --- | ---: | ---: | ---: |
| 4 | 1080p | `plain-overview` | 0.422 / 0.436 | 2.48 | 11.86 |
| 4 | 1080p | `phosphor-overview` | 0.481 / 0.502 | 2.42 | 11.57 |
| 4 | 1080p | `pane-deck` | 0.637 / 0.650 | 2.37 | 11.73 |
| 16 | 1080p | `plain-overview` | 0.739 / 0.818 | 2.90 | 15.84 |
| 16 | 1080p | `phosphor-overview` | 0.794 / 0.876 | 2.87 | 15.82 |
| 16 | 1080p | `pane-deck` | 0.934 / 1.015 | 2.87 | 16.10 |
| 4 | 4K | `plain-overview` | 1.510 / 1.546 | 4.96 | 27.00 |
| 4 | 4K | `phosphor-overview` | 1.739 / 1.797 | 4.93 | 26.91 |
| 4 | 4K | `pane-deck` | 2.338 / 2.375 | 4.87 | 26.93 |
| 16 | 4K | `plain-overview` | 2.712 / 3.015 | 6.58 | 37.98 |
| 16 | 4K | `phosphor-overview` | 2.929 / 3.239 | 6.57 | 38.05 |
| 16 | 4K | `pane-deck` | 3.448 / 3.774 | 6.77 | 38.54 |

## Start and sessions

The table gives medians at 1080p.

| Measurement | Local | Session | ssh |
| --- | ---: | ---: | ---: |
| Window start (ms) | 25.88 | 7.96 | 9.16 |
| Start to first frame (ms) | 87.50 | 65.66 | 207.71 |
| Daemon start (ms) | — | 20.35 | 20.34 |
| Session start (ms) | — | 63.55 | 31.49 |
| Attach call p50 (ms) | — | 0.27 | 99.66 |
| Attach to screen p50, 0 rows (ms) | — | 0.45 | 99.86 |
| Attach to screen p50, 100,000 rows (ms) | — | 5.08 | 106.79 |
| Attach to screen p50, 1,000,000 rows (ms) | — | 4.82 | 101.57 |

These values come from the idle case, the first case of each repeat.
The idle case ran again on 2026-12-03 with a later build, after a change that scans the folders of shader packs once at the start.
The attach rows come from the first run.
In each run of both data sets, the session start takes 31.5 or 63.6 ms. A median of three runs can be either value.
In the panes cases of the later run, the local window starts in 15 to 30 ms.
Its first frame comes 71 to 101 ms after its process starts.
The first case of each size starts with empty caches and takes longer: up to 230 ms to its first frame.
Each attach on the ssh path makes a new ssh connection. The connection takes most of its time.
The attach to screen time does not grow with the history, because the window gets only the rows that it keeps.

## Images and file transfers

The image case sends a 1920×1080 PNG of 4.3 MB with the Kitty graphics protocol, again and again.
The transfer case sends a file of 64 MiB with `aglow transfer`.
The table gives medians at 1080p.

| Path | Image round trip (ms) | Transfer, random bytes (MiB/s) | Transfer, log rows (MiB/s) |
| --- | ---: | ---: | ---: |
| Local | 31.4 | 313 | 521 |
| Session | 33.8 | 307 | 513 |
| ssh | 36.3 | 294 | 511 |

The image round trip is mostly the decode of the PNG in a decoding process.

## Script callbacks

The scripts case loads the Phosphor scene's script through ScriptHost.
It calls the command-finished callback 60 times a second for 15 seconds, with 1, 8 or 32 synthetic panes in the state of the script.

| Synthetic panes | 1080p callback p50 / p95 (µs) | 4K callback p50 / p95 (µs) | Maximum (µs) |
| ---: | ---: | ---: | ---: |
| 1 | 19.45 / 34.88 | 20.26 / 35.65 | 73.04 |
| 8 | 25.47 / 42.43 | 26.19 / 42.28 | 74.13 |
| 32 | 37.42 / 60.11 | 27.84 / 51.54 | 106.14 |

The load of the script takes 1.5 to 1.9 ms.
The window size does not change the callback, so the two columns show the spread between runs.

## Output throughput

Run `afterglow_vtbench` without arguments from the build's `tools/bench` directory.
Each case feeds 64 MiB of generated output to a 200×60 terminal, in 64 KiB chunks.
The scrollback cases keep 10,000 lines.
The measurement used a `RelWithDebInfo` build on the machine of the [test conditions](#test-conditions). The values are the best of three runs.

| Case name | Output | Throughput (MB/s) |
| --- | --- | ---: |
| `ascii` | Lines of 20 to 119 random printable ASCII characters | 302 |
| `ascii, no scrollback` | The same lines, with no scrollback | 426 |
| `sgr colours` | Words of six letters, each in a 256-color SGR color | 308 |
| `unicode` | Japanese, Chinese and Korean words, emoji, a ZWJ family sequence and accented Latin words | 134 |

## Reflow of long wrapped lines

This measurement uses the headless VT benchmark.
It measures the `Terminal::resize` call only. It does not measure rendering or frame time.
Build with `-DAFTERGLOW_BUILD_TOOLS=ON`.
Run `afterglow_vtbench --reflow [RUNS] [CASE]` from the build's `tools/bench` directory.
`RUNS` is an integer from 1 to 1000, and the default is 5. Other values print the usage.
`CASE` is a case-sensitive part of a case name, such as `long rich`.

Each run fills a 200×50 terminal until it holds 100,000 history rows.
The scrollback limit is 100,000 rows.
The run then resizes to 180×45, 160×50, 140×45, 160×50, 180×45 and 200×50 four times.
These are not the native benchmark's steps. Each resize changes the size by 20 columns and 5 rows.
The benchmark times each resize in process CPU time. Other load changes CPU time less than elapsed time.
A run gives the median and 95th percentile of its 24 resizes.

| Case | Case name | History lines |
| --- | --- | --- |
| Short ASCII | `short ascii 20-120` | 20 to 120 ASCII characters. Each line fits on one row at every tested width |
| Long ASCII | `long ascii 300-3000` | 300 to 3,000 ASCII characters |
| Long rich | `long rich 300-3000` | 300 to 3,000 cells with about 4% wide characters, 3% combining marks, color and bold changes and 1% hyperlinks |
| Mixed rich | `mixed rich 50% long` | Half short ASCII lines and half long rich lines |

The generated text is the same in each run.
The long cases fill 100,000 rows at 200 columns.
Narrower widths need more rows, so the scrollback limit removes the oldest lines.
After the first pass, the long cases hold about 71,000 rows at 200 columns.

| Condition | Value |
| --- | --- |
| Machine | The machine and the 8 cores of the [test conditions](#test-conditions) |
| Build type | `RelWithDebInfo` |
| Runs | Five. The tables show the medians of the five runs |

| Case | Median (ms) | p95 (ms) |
| --- | ---: | ---: |
| Short ASCII | 1.16 | 1.19 |
| Long ASCII | 23.26 | 28.67 |
| Long rich | 96.10 | 107.99 |
| Mixed rich | 90.02 | 100.89 |

| Case | Process peak RSS, one run (MiB) |
| --- | ---: |
| Long ASCII | 53 |
| Long rich | 283 |

Absolute values change with load.
Reflow rewraps one logical line at a time, directly from the old rows into the new rows.
It does not copy a line into a temporary buffer first.
A line that fits on one row gets no temporary line record.
It copies runs of narrow cells in one operation.
Grapheme entries move between rows without new allocations.
Reflow frees the old rows of a line when the line is complete. This lowers peak memory.
Reflow compacts again only the rows that can store blank cells after their content.

Reflow rebuilds every row of a wrapped line. Each new row needs one allocation.
Cost increases with the number of history cells.
Grapheme clusters add cost, because reflow visits each stored cluster.
Long rich history at this size takes about 100 ms of CPU for each resize.
This is longer than five frame intervals at 60 Hz.
No native benchmark data set uses long wrapped lines, so these results do not give frame service times.

## Worst-case terminal input

Run `afterglow_vtbench --stress [CASE]` from the build's `tools/bench` directory.
`CASE` is a case-sensitive part of a case name, such as `cursors`.
Each case feeds its setup before the clock starts.
Then it feeds one input many times, in 64 KiB chunks, as the PTY reader does.
The time is process CPU time, the best of three runs.
After each run, the case checks the state that its input must leave, for example a cursor in every cell.
A case that fails this check prints an error and the command exits with status 1.

| Case name | Terminal | Setup | Repeated input |
| --- | --- | --- | --- |
| `region lf, no regions` | 80×24 | Margins over rows 1 to 23, cursor on row 23 | One 51-byte line that ends with a line feed at the bottom margin |
| `region lf, 1024 regions` | 80×24 | 400 shell commands with OSC 133 marks, which keep 1,024 regions in the history, then the same margins | The same line |
| `cursors 80x24, one group repeated` | 80×24 | None | One extra-cursor sequence with 4,095 full-screen groups |
| `cursors 80x24, distinct rects` | 80×24 | None | One extra-cursor sequence with 812 different overlapping rectangles |

An 80×24 screen has 1,920 cells, fewer than the limit of 4,096 extra cursors.
As a result, no sequence stops at the limit.

The measurement used a `RelWithDebInfo` build on the machine of the [test conditions](#test-conditions).

| Case name | Unit | Time per unit (µs) | Throughput (MB/s) |
| --- | --- | ---: | ---: |
| `region lf, no regions` | Line feed | 0.20 | 249.4 |
| `region lf, 1024 regions` | Line feed | 0.21 | 247.2 |
| `cursors 80x24, one group repeated` | Sequence | 78.5 | 104.4 |
| `cursors 80x24, distinct rects` | Sequence | 661 | 15.6 |

The terminal keeps an upper bound on the rows of the retained OSC 133 regions.
When every region is above the scroll region, a scroll of that region does not examine them.
An extra-cursor sequence visits each cell of each different rectangle once.
It also compares each existing cursor with each rectangle.
As a result, the cost increases with the number of rectangles multiplied by their area.

## Frames of the mux codec

Run `afterglow_vtbench --state` from the build's `tools/bench` directory.
Each case times the frames that `StateWriter` makes for a window of a session, as the `aglow-mux` daemon makes them.
The terminal has 212×59 cells, the cells of a 1920×1080 window of the native benchmark, and keeps 10,000 lines.
Before the clock starts, a case fills the screen with colored text and sends it all.
Then each frame feeds the output of the case and makes the frame.
The time is the process CPU time of the frames only, the best of three runs.

| Case name | Frames | Output of each frame |
| --- | ---: | --- |
| `one row of a full screen` | 20,000 | The first row written again, as the reply of the `input` workload |
| `same rows scroll` | 20,000 | Eight equal rows that scroll a region, as the `input-load` workload writes |
| `new rows scroll` | 5,000 | Eight rows of new colored words that scroll the screen |
| `ascii flood, 4 KiB reads` | 2,000 | The next 4 KiB of lines of 20 to 119 random ASCII characters, one read of the daemon's PTY while a program writes fast |
| `sgr flood, 4 KiB reads` | 2,000 | The next 4 KiB of words of six letters, each in a 256-color SGR color |
| `unicode flood, 4 KiB reads` | 2,000 | The next 4 KiB of Japanese, Chinese and Korean words, emoji and accented Latin words |

| Case name | CPU time of a frame (µs) | Bytes of a frame |
| --- | ---: | ---: |
| `one row of a full screen` | 18.40 | 21 |
| `same rows scroll` | 15.26 | 5 |
| `new rows scroll` | 24.49 | 1,970 |
| `ascii flood, 4 KiB reads` | 29.21 | 4,235 |
| `sgr flood, 4 KiB reads` | 30.66 | 3,968 |
| `unicode flood, 4 KiB reads` | 41.97 | 7,141 |

These values come from a later build, on 2026-12-03, with the same machine and conditions.
A row of text, in the default style with characters below U+0100, takes one byte for each cell.
Other cells take a varint for the character and a varint for the width, the flags and the style.
A screen row leaves out its blank cells at the end.
The daemon makes a frame after each pass of its PTY reader, at most 16 reads, not after each read.

## Workloads

These are the workloads of the native benchmark.

| Case | `--cases` value | Work |
| --- | --- | --- |
| Idle | `idle` | 75-character viewport rows, no output, static cursor |
| Idle with blink | `idle-blink` | 75-character viewport rows, no output, blinking cursor |
| Scroll | `scroll` | Repeated scrollbar traversal through 100,000 and 1,000,000 history rows, with a request every 16 ms |
| Wheel | `wheel` | Sends wheel events from the middle of 100,000 and 1,000,000 history rows, one every 16 ms. Each second in turn, an event is 1 notch up (3 rows), 10 notches up, 1 notch down and 10 notches down. It runs with `Animation.scroll` on (`eased`) and off (`immediate`), and records the rows that the view moved in each second and the rows that it trailed the events by |
| Attach | `attach` | A session with 0, 100,000 or 1,000,000 history rows that a new window takes over again and again, with 100 ms between two attaches. Session paths only. The panes of the case draw nothing |
| Resize | `resize` | Width changes in 16-pixel steps across a 160-pixel range, and height changes in 8-pixel steps across 80 pixels, with a request every 50 ms |
| History | `history` | Retain exactly 0, 100,000 or 1,000,000 rows, then measure idle memory |
| Input | `input` | Send ASCII key events through Qt and the PTY and wait for a visible acknowledgment |
| Input with output | `input-load` | Repeat the input case while the child targets 4 MiB/s of colored output |
| Scripts | `scripts` | Run the Phosphor scene's command-finished callback 60 times a second for the duration of the case, with 1, 8 or 32 pane snapshots |
| Shader | `shader` | The scroll case over 1,000 history rows, with the packs of one variant (`--shaders`): none, `bloom`, `cursor-trail`, `phosphor-depths`, the example packs `crt-curve`, `feedback-glow`, `depth-trails`, `orrery` and `mesh-reactor`, or the scene of the Phosphor example. Local path only |
| Panes | `panes` | 1, 4, 16 or 32 panes in one tab, in a grid. Each pane program reports a shell on another host, then writes 60 rows a second, in 60 parts. One pack of `Shaders.paneEffects` (`--pane-effects`): `phosphor-panes`, `plain-panes`, or none (`off`). Local path only |
| Overview | `overview` | 4 or 16 panes of the panes case in 4 tabs. Every 200 ms in turn: the overview opens, the highlight moves to the next card 6 times, and the overview closes. One overview pack (`--overview-packs`): `phosphor-overview`, `plain-overview` or the example `pane-deck`. Local path only |
| Image | `image` | The pane program sends a 1920×1080 PNG of 4.3 MB (noise over a gradient) with the Kitty graphics protocol, again and again as one image, each time when the answer to the last one came |
| Transfer | `transfer` | The pane program sends a file of 64 MiB with `aglow transfer --permissions-bypass` (`Terminal.fileTransferPassword`), again and again. The file (`--transfer-data`) has random bytes, which do not compress, or the rows of a log |

Resize uses 100,000 history rows and enables normal text reflow.
Before measurement, the pane program writes the history rows through the path of the pane.
Each history line has 75 ASCII characters and a carriage return/newline pair.
The input cases use a real PTY child.
They send one acknowledgment request at a time.
The next request starts 80 ms after the frame that showed the last acknowledgment, plus a random part of one frame interval.
A fixed period that is a multiple of the frame interval puts each request at the same phase of the display's frames.
The result then depends on the phase that the run started at.
The child hides the cursor and reserves the first screen row for acknowledgments.
Its partial scrolling region does not add output to scrollback.
The recorded output rate covers the interval between the first and last requests.

The input cases divide each sample into parts. Each time starts at the Return key of the request.

| Field | End of the time |
| --- | --- |
| `input_key_to_program` | The child read the Return key |
| `input_program` | The child wrote the acknowledgment. This field starts when the child read the key |
| `input_program_to_content` | The window's terminal has the acknowledgment (the pane's `contentChanged`). This field starts when the child wrote the acknowledgment |
| `input_key_to_content` | The window's terminal has the acknowledgment |
| `input_content_to_submitted` | A submitted frame has the acknowledgment. This field starts when the window's terminal had it |
| `input_to_submitted_snapshot` | A submitted frame has the acknowledgment |
| `input_content_since_frame` | The time from the start of the last submitted frame to the moment that the window's terminal had the acknowledgment |

The child logs its times in `CLOCK_MONOTONIC`, the clock of the benchmark.
On the local path, a frame that started before the pane's notification can already show the acknowledgment.
The reason is that the renderer reads the terminal that the PTY reader thread fed.
Such a sample has no content time. `input_shown_before_notice` counts these samples.

The script case loads the Phosphor scene's callback through ScriptHost.
All pane snapshots belong to the same tab and have no active command.
The harness discards returned effects to isolate callback execution.
It does not measure effect application, real pane creation or a complete plugin workload.

## Metrics

| Metric | Meaning |
| --- | --- |
| CPU percent | Application process CPU time divided by elapsed time. 100% means one full CPU core |
| System CPU percent | The part of the CPU percent of a role that ran in the kernel: the system calls (reads and writes of sockets and PTYs, with their copies) and page faults |
| Context switches | Each second, how often the threads of a role waited (voluntary), as for a socket with nothing to read, and how often the scheduler took the CPU from them (nonvoluntary) |
| Frame service | Elapsed time inside a Qt update or expose event that submits a terminal frame |
| Frame interval | Time between the starts of consecutive submitted frame events |
| GPU elapsed | Asynchronous terminal command-buffer elapsed time reported by Qt |
| RSS | Resident process memory, including shared pages |
| PSS | Resident memory with shared pages divided between their users |
| Peak RSS | Largest resident allocation since process startup |
| Input response | Synthetic Qt dispatch of the Return key until a submitted terminal snapshot contains the child acknowledgment |
| Callback duration | ScriptHost's measured callback invocation time. ScriptHost runs at most 64 callbacks of a script in a second, so the case calls 60 a second |
| Attach | The time of the attach call of a window to the daemon |
| Attach to screen | The time from the start of the attach until the window's terminal has the screen and the history rows that it keeps (`Mux.windowHistory`) |
| Daemon start | The time from the start of `aglow-mux` until its socket exists, in steps of 20 ms |
| Session start | The time of `afterglow mux new --detach` with the program of the case |
| Window start | The time of the call that makes the window, with its renderer and the shader packs that it compiles. The runner's cache folder is shared by the cases of one size |
| Start to window | The time from the start of the window process (the runner starts its private bus first) to the call that makes the window |
| Start to first frame | The time from the start of the window process to its first submitted frame |
| Script load | The time that ScriptHost takes to load the Phosphor scene's script (scripts case) |
| Image round trip | The time from the first byte of an image to the terminal's answer, as the pane program measures it: parse, decode and store |
| Transfer rate | MiB a second of one transfer, as the pane program measures it, from the start of `aglow transfer` to its end |
| Overview frame service | Frame service of the frames that the overview case drew while the overview was open |
| Overview GPU | GPU elapsed of the frames that the overview case drew after the overview was open for three frames. A GPU sample is that of an earlier frame |
| GPU allocation | The largest sample of the window's GPU memory: `nvidia-smi`, or VRAM in the DRM fdinfo of the process (AMD, Intel), twice a second |
| Frames with absent rows | Frames of a session pane whose view showed history rows that the window did not have yet, blank until their page came (`Mux.windowHistory`) |

Frame service includes scheduling waits inside the event handler.
It is not GPU-only execution time or physical display latency.
Qt GPU timestamps can lag several frames, repeat, or return zero when unavailable.
Do not sum these samples to calculate GPU utilization.
See [Qt command-buffer timing](https://doc.qt.io/qt-6/qrhicommandbuffer.html#lastCompletedGpuTime).
The terminal GPU metric excludes separate Qt Quick chrome commands.

An empty timing distribution has a count of zero and no percentile fields.
This can mean that Afterglow submitted no frames, or that the timing source was not available.
NVIDIA process utilization fields remain null when the driver does not supply them.
GPU allocation samples describe the application process, not the complete desktop.
CPU measurements of a process exclude the pane program and the headless KWin.
Application CPU time includes the bookkeeping of the benchmark.

## Limits

The workloads use no audio and scale 1. Only the shader, panes and overview cases use shader packs or more than one pane.
The scripts case changes only its synthetic state snapshot size.
The tests do not measure physical keyboard latency, presentation latency, mixed-scale monitors or thermal stability.
The scroll case traverses the scrollbar position. The wheel case sends its events at a fixed interval, through the window's wheel path. Neither case reproduces the timing of real wheel or touchpad events.
The history case uses short ASCII rows. Images, styles and complex text change memory requirements.
The input case does not represent every full-screen application or output pattern.
The headless KWin shares the GPU and normal power management.
Its additional presentation stage can affect frame pacing.
These timings do not establish latency with a direct connection to the host compositor.
The headless VT benchmark gives process CPU time. Its absolute values change with load.
The comparison with other terminals has these limits:

- The latency comparison uses the default settings of each terminal, so the fonts and the grids differ.
- The throughput comparison writes `WAYLAND_DEBUG` logs of each terminal. The log adds a write for each Wayland request, the same for each terminal.
- In the tmux variants and the session pane, tmux or `aglow-mux` answers the cursor report request. The window can draw the last rows in later frames than the one that the output time ends at.
- DOOM-fire-zig counts the frames that it writes. A terminal can show fewer frames than it reads.
- Ghostty limits its scrollback in bytes. The comparison does not set its limit to 100,000 lines, and its memory with the scrollback full holds fewer lines than the other terminals hold.
- foot and Konsole have no GPU memory of their own. The memory of the compositor, which holds their buffers, is not measured.
- The memory of each terminal counts the processes that it runs. The memory of the headless KWin is not counted.
