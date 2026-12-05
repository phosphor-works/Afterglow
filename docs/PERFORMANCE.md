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
| Load | In the native benchmark, the median 1-minute load average of each case was between 0.5 and 5.2 |

## Data

All the Afterglow results on this page come from one build, except the shader packs table and the render graphs table.
The field `commit` of the native benchmark's environment record names it, and so does the field `afterglow_rows` of the two comparison records.
The shader packs table comes from a later run of the shader case, with its own environment record.
The other terminals in the comparison keep their earlier runs, on the same machine and in the same conditions.

| Data | Contents | Files |
| --- | --- | --- |
| Native benchmark | 576 case runs: three repeats of each case, on each path, at each size, with 15-second cases | [Summary and ranges](../data/benchmarks/native-2026-12-04.summary.json), [compressed raw samples](../data/benchmarks/native-2026-12-04.raw.json.gz) |
| Input latency of terminals | Three runs of 300 samples for each terminal | [Results](../data/benchmarks/latency-2026-12-02.json) |
| Throughput and memory of terminals | Three rounds of the output session and of DOOM-fire-zig or doomfire for each terminal | [Results](../data/benchmarks/compare-2026-12-02.json) |
| Shader case | Three repeats of each variant at each size, with 15-second cases, after a warm-up run | [Summary and ranges](../data/benchmarks/shader-2026-12-04.summary.json), [compressed raw samples](../data/benchmarks/shader-2026-12-04.raw.json.gz) |
| Headless VT benchmark | The output of each mode of `afterglow_vtbench`, and three more runs of the default mode and of `--state` | [Output](../data/benchmarks/vtbench-2026-12-04.txt) |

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
The Afterglow rows come from a later build, on the same machine and in the same conditions.
For these runs, the 1-minute load average was between 0.7 and 2.0.
The other terminals keep their runs.
The field `afterglow_rows` of the environment record names the commit.

| Terminal | p50 (ms) | p95 (ms) | p99 (ms) | Maximum (ms) | Key to program p50 (ms) | Program to commit p50 (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| kitty | 0.48 | 0.75 | 0.83 | 1.01 | 0.19 | 0.25 |
| tmux in kitty | 0.57 | 0.87 | 1.00 | 3.45 | 0.22 | 0.30 |
| Alacritty | 0.66 | 0.94 | 1.02 | 1.51 | 0.29 | 0.34 |
| Afterglow | 0.72 | 0.96 | 1.03 | 2.12 | 0.32 | 0.39 |
| Afterglow, session pane | 0.81 | 1.04 | 1.11 | 2.69 | 0.35 | 0.47 |
| foot | 0.81 | 0.96 | 1.07 | 6.30 | 0.13 | 0.67 |
| tmux in foot | 0.89 | 1.07 | 1.21 | 7.63 | 0.15 | 0.74 |
| Ghostty | 1.59 | 2.17 | 2.33 | 8.99 | 0.91 | 0.69 |
| Konsole | 10.79 | 11.08 | 11.17 | 12.55 | 0.43 | 10.34 |

The key to program column is the time until the pane program read the key.
The program to commit column starts when the program wrote its acknowledgment.
A commit is not the time that the display shows the frame.

### Throughput

`terminal_compare.py` gives each terminal Monaspace Neon Var at 11 points and a scrollback limit of 100,000 lines. Its other settings are the defaults.
It ran three rounds. In each round, the terminals ran in turn. The 1-minute load average was between 1.3 and 5.9.
The Afterglow rows come from a later build, on the same machine and in the same conditions.
For these runs, the 1-minute load average was between 1.8 and 3.2.
The other terminals keep their runs.
The field `afterglow_rows` of the environment record names the commit.
Afterglow's grid in these runs is 182×56, not the 212×59 of the first runs, with the same font file and the same settings.

[DOOM-fire-zig](https://github.com/const-void/DOOM-fire-zig) draws a full-screen fire with 256-color SGR sequences and the `▀` character.
Each frame is one write of 159 to 169 KiB to the terminal.
The program counts the frames that it writes in 15 seconds.
As a result, the frame rate shows how fast a terminal reads and parses output. It does not show the frames that the terminal shows on the display.
The other terminals ran commit `eb0631b` of the program with the port of `tools/bench/doomfire`, built with Zig 0.17.1 in `ReleaseFast` mode.
The Afterglow rows use [doomfire](https://github.com/phosphor-works/doomfire), a C port of this program that `tools/bench/doomfire/build.sh` builds. It writes the same frame bytes.
The cells per second column compares the terminals best, because the font and the window give each terminal a different grid.

| Terminal | Grid | Frames per second (three rounds) | Median | Cells per second |
| --- | --- | --- | ---: | ---: |
| Afterglow | 182×56 | 2,464, 2,482, 2,473 | 2,473 | 25.2 M |
| Afterglow, session pane | 182×56 | 2,475, 2,469, 2,466 | 2,469 | 25.2 M |
| Alacritty | 213×58 | 1,422, 1,558, 1,570 | 1,558 | 19.2 M |
| foot | 213×60 | 1,527, 1,527, 1,529 | 1,527 | 19.5 M |
| Ghostty | 212×56 | 1,193, 1,195, 1,247 | 1,195 | 14.2 M |
| kitty | 213×56 | 1,049, 1,051, 1,051 | 1,051 | 12.5 M |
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
| Afterglow | 305 | 278 | 117 |
| Afterglow, session pane | 275 | 206 | 94 |
| foot | 264 | 382 | 151 |
| kitty | 166 | 217 | 143 |
| Alacritty | 140 | 198 | 126 |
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
| Afterglow | 100.9 | 119.9 | 153.5 | 100.8 | 2.0 |
| Afterglow, session pane | 104.0 | 127.9 | 168.0 | 101.0 | 2.0 |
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
Afterglow keeps the colored and Unicode rows of its history as UTF-8 text with style runs, not as cells of 8 bytes. A thread of its own packs them, not the thread that reads the output.

## Local pane

These workloads run a program on the window's own PTY.

| Workload | 1080p CPU (%) | 4K CPU (%) | 1080p frame p95 (ms) | 4K frame p95 (ms) | 1080p GPU p95 (ms) | 4K GPU p95 (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Idle | 0.00 | 0.00 | — | — | — | — |
| Idle with blink | 0.07 | 0.07 | 0.34 | 0.35 | 0.062 | 0.169 |
| Scroll, 100,000 rows | 1.42 | 1.93 | 0.29 | 0.40 | 0.053 | 0.220 |
| Scroll, 1,000,000 rows | 1.44 | 1.86 | 0.30 | 0.40 | 0.065 | 0.220 |
| Wheel, eased, 1,000,000 rows | 3.61 | 6.36 | 0.79 | 1.34 | 0.065 | 0.225 |
| Wheel, immediate, 1,000,000 rows | 1.64 | 1.97 | 0.30 | 0.40 | 0.065 | 0.225 |
| Resize, 100,000 rows | 5.73 | 8.31 | 16.92 | 16.98 | 0.063 | 0.218 |
| Input | 0.44 | 0.56 | 0.34 | 0.34 | 0.054 | 0.154 |
| Input with output | 5.84 | 8.27 | 0.23 | 0.31 | 0.052 | 0.163 |
| Input with a flood | 130.68 | 131.61 | 0.76 | 2.83 | 0.081 | 0.305 |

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
| Idle with blink | 0.07 | 0.00 | 0.14 | 0.00 | 0.00 |
| Scroll, 100,000 rows | 1.93 | 0.28 | 2.10 | 0.42 | 1.81 |
| Scroll, 1,000,000 rows | 1.85 | 0.34 | 1.97 | 0.39 | 1.38 |
| Wheel, eased, 1,000,000 rows | 3.44 | 0.00 | 3.24 | 0.00 | 0.00 |
| Wheel, immediate, 1,000,000 rows | 1.51 | 0.00 | 1.52 | 0.00 | 0.00 |
| Resize, 100,000 rows | 3.81 | 3.26 | 3.88 | 3.19 | 1.87 |
| Input | 0.55 | 0.00 | 0.55 | 0.11 | 0.11 |
| Input with output | 1.33 | 4.70 | 1.43 | 4.69 | 1.53 |
| Input with a flood | 7.92 | 100.32 | 7.82 | 100.56 | 4.31 |
| Image | 7.88 | 32.53 | 9.28 | 30.81 | 49.79 |
| Transfer, random bytes | 101.79 | 97.91 | 86.45 | 94.58 | 107.52 |
| Transfer, log rows | 35.21 | 10.76 | 32.73 | 10.44 | 12.86 |

A wheel scroll moves the view of the window's own copy of the history.
The daemon does no work for it, unless the view reaches rows that the window does not keep (`Mux.windowHistory`).
The frame service p95 of the session paths is within 0.4 ms of the local pane in every workload.

## Input response

The time starts at the Return key. The terminal column ends when the window's terminal has the acknowledgment of the pane program.
The frame column ends when a submitted frame shows it.

| Path | Workload | 1080p key to terminal p50 / p95 (ms) | 1080p key to frame p50 / p95 (ms) | 4K key to frame p50 / p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| Local | Input | 0.06 / 0.09 | 0.36 / 0.44 | 0.37 / 0.43 |
| Local | Input with output | 0.03 / 0.17 | 8.47 / 15.15 | 8.22 / 15.14 |
| Local | Input with a flood | 0.37 / 0.61 | 8.65 / 16.04 | 11.51 / 19.55 |
| Session | Input | 0.11 / 0.16 | 0.42 / 0.51 | 0.50 / 0.61 |
| Session | Input with output | 0.07 / 0.27 | 8.00 / 15.25 | 8.63 / 15.40 |
| Session | Input with a flood | 1.04 / 1.98 | 9.90 / 17.80 | 14.01 / 35.74 |
| ssh | Input | 0.25 / 0.35 | 0.55 / 0.64 | 0.63 / 0.80 |
| ssh | Input with output | 0.14 / 0.31 | 8.23 / 15.16 | 8.43 / 15.12 |
| ssh | Input with a flood | 1.26 / 2.05 | 9.81 / 17.96 | 16.78 / 37.94 |

In the input with output workload, the pane program writes 4 MiB/s on each path.
The window then draws one frame in each display interval of 16.7 ms.
The acknowledgment waits for the next of these frames, on average half an interval.
In the input with a flood workload, the pane program writes as fast as the terminal reads, about 310 to 335 MiB/s at 1080p.
The acknowledgment then waits behind the output that the PTY holds, and on the session paths, the output that the daemon holds.
On the session paths, the input of the window lets the daemon send frames of the pane past its frame credit (see [frames of the mux codec](#frames-of-the-mux-codec)).
As a result, the echo of a key does not wait for the next frame that the window draws.

## History memory

The history case keeps 0, 100,000 or 1,000,000 rows of 75 characters, and then measures the idle processes.
The table gives the PSS at 1080p in MiB.

| History rows | Local: window | Session: window | Session: daemon | ssh: daemon | Detached: daemon |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0 | 80.6 | 79.6 | 3.3 | 2.9 | 3.5 |
| 100,000 | 95.9 | 85.8 | 17.5 | 17.4 | 17.6 |
| 1,000,000 | 222.1 | 86.7 | 143.2 | 142.7 | 143.2 |

The window of a session keeps the newest 5,000 history rows (`Mux.windowHistory`), and the daemon keeps all of them.
A detached session has no window.

## Shader packs

The shader case runs the scroll case over 1,000 history rows with the packs of one variant.
The GPU of the test machine has no locked clocks, and the GPU time of a pass changes with the clock state of the GPU.
A warm-up run at 4K came first. In the runs of the table, the shader clock was 1.0 to 1.3 GHz, and the memory clock was 456 to 1,258 MHz.
The Phosphor scene at 4K is the exception: the GPU raised its shader clock to about 3.0 GHz.
In one repeat of the Phosphor scene at 4K, the shader clock stayed at about 1.5 GHz, and the GPU time was 25.7 ms.
The 1-minute load average of each variant was between 1.1 and 6.5.

| Variant | 1080p GPU p50 / p95 (ms) | 4K GPU p50 / p95 (ms) | 1080p CPU (%) | 1080p window PSS (MiB) | 1080p window start (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| No packs | 0.054 / 0.055 | 0.187 / 0.225 | 1.86 | 84.7 | 21.5 |
| `bloom` | 0.267 / 0.318 | 1.012 / 1.014 | 2.09 | 85.9 | 23.5 |
| `cursor-trail` | 0.131 / 0.157 | 0.460 / 0.554 | 2.22 | 85.7 | 23.1 |
| `phosphor-depths` | 0.647 / 0.774 | 2.491 / 2.543 | 2.29 | 85.3 | 29.8 |
| `crt-curve` | 0.089 / 0.107 | 0.314 / 0.377 | 2.22 | 86.3 | 26.8 |
| `feedback-glow` | 0.153 / 0.183 | 0.537 / 0.644 | 2.09 | 85.5 | 30.3 |
| `depth-trails` | 0.232 / 0.278 | 0.804 / 0.966 | 2.42 | 86.0 | 26.1 |
| `orrery` | 0.240 / 0.287 | 0.802 / 0.962 | 2.50 | 86.7 | 28.1 |
| `mesh-reactor` | 0.664 / 0.790 | 2.247 / 2.261 | 2.50 | 85.6 | 23.9 |
| Phosphor scene | 7.670 / 7.787 | 13.230 / 13.539 | 2.56 | 86.2 | 28.3 |

The window start includes the compile of the packs. The runner keeps one shader cache for the cases of a size, so a pack compiles once.

## Render graphs of scripts

The shader case also measures the render graph of an example script, with no packs (`--shaders load-glow window-drift`).
A key binding runs the command of the script before the measurement, so the graph compiles before it.
[load-glow](../examples/scripts/load-glow.luau) is a pane graph on the background chain: a compute pass of 128 invocations, a fragment pass into a half-size target with feedback, and the pass that writes `out`.
It reads its samples from a storage buffer that the script writes one time each second.
[window-drift](../examples/scripts/window-drift.luau) is a window background: a compute pass of 2,048 invocations with atomics into a grid that clears each frame, a fragment pass into a half-size target with feedback on the window canvas, and the pass that writes `out`.
Both graphs have a target with feedback, so the window draws in each frame.
`feedback-glow`, a pack with the same kind of target, and the case with no packs are in the same run.

These runs differ from the [test conditions](#test-conditions): a `Debug` build, and a 1-minute load average from 13 to 25, because other builds ran on the machine.
The GPU times come from the GPU's own timestamps, so the build type does not change them. The CPU column is not comparable with the other tables.
Three repeats of each variant at each size, with 15-second cases.

| Variant | 1080p GPU p50 / p95 (ms) | 4K GPU p50 / p95 (ms) | 1080p CPU (%) | 4K CPU (%) |
| --- | ---: | ---: | ---: | ---: |
| No packs | 0.051 / 0.065 | 0.174 / 0.175 | 4.04 | 5.69 |
| `feedback-glow` | 0.143 / 0.145 | 0.500 / 0.503 | 4.96 | 7.24 |
| `load-glow` | 0.195 / 0.201 | 0.668 / 0.672 | 5.14 | 7.62 |
| `window-drift` | 0.200 / 0.254 | 0.677 / 0.681 | 4.85 | 7.60 |

`load-glow` has one pass more than `feedback-glow`, a compute pass. It costs 0.05 ms more at 1080p and 0.17 ms more at 4K.
These runs do not time each pass, so the table does not tell how the cost divides between the passes.
The p50 of each variant changed by at most 0.002 ms between the three repeats.

## Pane effects and the overview

The panes case draws 1, 4, 16, 32 or 64 panes in one tab. Each pane program writes 60 rows a second.
Each pane program first reports a shell on another host. As a result, `Shaders.paneEffects` marks every pane, and its pass runs in each frame.
The variant with no pane effects draws the same panes without the pass.
The table gives the GPU time of the whole frame, p50 / p95 in ms.
The pass looks only at the pane under each pixel.
The cards of the panes are a storage buffer, so a window can have any number of panes.

| Panes | Size | No pane effects | `plain-panes` | `phosphor-panes` | Frame p95, `phosphor-panes` (ms) |
| ---: | --- | ---: | ---: | ---: | ---: |
| 1 | 1080p | 0.065 / 0.065 | 0.117 / 0.118 | 0.121 / 0.122 | 0.57 |
| 4 | 1080p | 0.094 / 0.094 | 0.147 / 0.148 | 0.153 / 0.153 | 0.72 |
| 16 | 1080p | 0.099 / 0.099 | 0.175 / 0.176 | 0.181 / 0.181 | 0.81 |
| 32 | 1080p | 0.100 / 0.101 | 0.218 / 0.218 | 0.223 / 0.224 | 0.77 |
| 64 | 1080p | 0.120 / 0.122 | 0.322 / 0.324 | 0.327 / 0.330 | 0.76 |
| 1 | 4K | 0.221 / 0.222 | 0.411 / 0.413 | 0.426 / 0.427 | 0.75 |
| 4 | 4K | 0.323 / 0.324 | 0.515 / 0.516 | 0.534 / 0.536 | 1.00 |
| 16 | 4K | 0.380 / 0.382 | 0.660 / 0.673 | 0.681 / 0.694 | 1.48 |
| 32 | 4K | 0.385 / 0.386 | 0.822 / 0.824 | 0.842 / 0.845 | 1.45 |
| 64 | 4K | 0.385 / 0.386 | 1.134 / 1.136 | 1.153 / 1.156 | 1.45 |

The overview case puts 4 or 16 panes in 4 tabs. It opens the overview, moves the highlight, and closes it, again and again.
The GPU column has only the frames that the overview was open for.

| Panes | Size | Pack | Overview GPU p50 / p95 (ms) | Overview frame p95 (ms) | CPU (%) |
| ---: | --- | --- | ---: | ---: | ---: |
| 4 | 1080p | `plain-overview` | 0.526 / 0.559 | 0.79 | 4.37 |
| 4 | 1080p | `phosphor-overview` | 0.589 / 0.628 | 0.80 | 4.25 |
| 4 | 1080p | `pane-deck` | 0.772 / 0.786 | 0.82 | 4.31 |
| 16 | 1080p | `plain-overview` | 0.955 / 1.112 | 1.14 | 6.42 |
| 16 | 1080p | `phosphor-overview` | 1.019 / 1.165 | 1.14 | 6.55 |
| 16 | 1080p | `pane-deck` | 1.164 / 1.268 | 1.11 | 6.41 |
| 4 | 4K | `plain-overview` | 1.575 / 1.963 | 1.34 | 6.97 |
| 4 | 4K | `phosphor-overview` | 1.771 / 2.196 | 1.33 | 6.82 |
| 4 | 4K | `pane-deck` | 2.365 / 2.402 | 1.33 | 6.88 |
| 16 | 4K | `plain-overview` | 2.899 / 3.331 | 1.97 | 11.90 |
| 16 | 4K | `phosphor-overview` | 3.051 / 3.491 | 1.96 | 11.82 |
| 16 | 4K | `pane-deck` | 3.510 / 3.834 | 1.96 | 11.70 |

## Start and sessions

The table gives medians at 1080p.

| Measurement | Local | Session | ssh |
| --- | ---: | ---: | ---: |
| Window start (ms) | 20.57 | 7.38 | 7.77 |
| Start to first frame (ms) | 81.50 | 58.86 | 151.65 |
| Daemon start (ms) | — | 20.31 | 20.30 |
| Session start (ms) | — | 31.49 | 31.53 |
| Attach call p50 (ms) | — | 0.27 | 98.70 |
| Attach to screen p50, 0 rows (ms) | — | 0.41 | 98.82 |
| Attach to screen p50, 100,000 rows (ms) | — | 0.92 | 101.15 |
| Attach to screen p50, 1,000,000 rows (ms) | — | 0.91 | 100.20 |

These values come from the idle case, the first case of each repeat. The attach rows come from the attach case.
In most runs, the session start takes 31.5 or 63.6 ms, and in a few runs up to 165 ms. A median of three runs can be either of the first two values.
The first case of each size in an invocation of the runner starts with empty caches and takes longer. Its first frame can take up to 380 ms.
Each attach on the ssh path makes a new ssh connection. The connection takes most of its time.
The attach to screen time does not grow with the history, because the window gets only the rows that it keeps.

## Images and file transfers

The image case sends a 1920×1080 PNG of 4.3 MB with the Kitty graphics protocol, again and again.
The transfer case sends a file of 64 MiB with `aglow transfer`.
The table gives medians at 1080p.

| Path | Image round trip (ms) | Transfer, random bytes (MiB/s) | Transfer, log rows (MiB/s) |
| --- | ---: | ---: | ---: |
| Local | 29.9 | 310 | 514 |
| Session | 31.6 | 307 | 510 |
| ssh | 34.7 | 294 | 508 |

The image round trip is mostly the decode of the PNG in a decoding process.
When the window takes the transfer commands more slowly than the program writes them, Afterglow stops reading the output of the program until the window takes them.
In a session pane the daemon does this at `Mux.eventQueue`, and in a pane that runs its program in the window the pane does it at 8 MiB of commands.
When a disk that is slower than the program holds back the commands in the window, a session pane stops reading the events of its session at 8 MiB of commands, and the daemon then holds the program.
The build of this data set did not hold the program yet. It dropped the commands that did not fit, and the transfer stopped with the error `ENOMEM`.
As a result, 3 of 21 transfers of random bytes on the session paths stopped.
The runner made each of these transfers again, and the table gives only the transfers that completed.
The field `transfer_failures` of the environment record lists the transfers that failed.
With the hold, 84 transfers of random bytes on the session paths, at both sizes, completed with no failure.

## Script callbacks

The scripts case loads the Phosphor scene's script through ScriptHost.
It calls the command-finished callback 60 times a second for 15 seconds, with 1, 8 or 32 synthetic panes in the state of the script.

| Synthetic panes | 1080p callback p50 / p95 (µs) | 4K callback p50 / p95 (µs) | Maximum (µs) |
| ---: | ---: | ---: | ---: |
| 1 | 21.11 / 32.58 | 19.67 / 34.07 | 69.60 |
| 8 | 25.86 / 42.83 | 26.83 / 41.21 | 83.38 |
| 32 | 33.96 / 60.85 | 40.38 / 60.71 | 107.96 |

The load of the script takes 1.7 to 1.9 ms.
The window size does not change the callback, so the two columns show the spread between runs.

## Output throughput

Run `afterglow_vtbench` without arguments from the build's `tools/bench` directory.
Each case feeds 64 MiB of generated output to a 200×60 terminal, in 64 KiB chunks.
The scrollback cases keep 10,000 lines.
The measurement used a `RelWithDebInfo` build on the machine of the [test conditions](#test-conditions).
Each run of the command gives the best of three passes of each case.
The table gives the median of four runs. Each run is within 5% of the median.

| Case name | Output | Throughput (MB/s) |
| --- | --- | ---: |
| `ascii` | Lines of 20 to 119 random printable ASCII characters | 433 |
| `ascii, no scrollback` | The same lines, with no scrollback | 511 |
| `sgr colours` | Words of six letters, each in a 256-color SGR color | 354 |
| `unicode` | Japanese, Chinese and Korean words, emoji, a ZWJ family sequence and accented Latin words | 129 |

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
| Short ASCII | 1.28 | 1.36 |
| Long ASCII | 25.36 | 30.40 |
| Long rich | 95.01 | 103.40 |
| Mixed rich | 89.51 | 99.55 |

| Case | Process peak RSS, one run (MiB) |
| --- | ---: |
| Long ASCII | 54 |
| Long rich | 281 |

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
| `region lf, no regions` | Line feed | 0.21 | 243.5 |
| `region lf, 1024 regions` | Line feed | 0.22 | 237.6 |
| `cursors 80x24, one group repeated` | Sequence | 78.4 | 104.6 |
| `cursors 80x24, distinct rects` | Sequence | 707 | 14.6 |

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
The time is the process CPU time of the frames only.
Each run of the command gives the best of three passes, and the table gives the median of four runs.
The process CPU time also counts the thread that packs colored and Unicode history rows into compact text while a frame is made.
In the Unicode flood case, this thread takes about 8 µs of each frame. The thread that makes the frames takes about 43 µs.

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
| `one row of a full screen` | 19.38 | 21 |
| `same rows scroll` | 16.35 | 5 |
| `new rows scroll` | 25.09 | 1,970 |
| `ascii flood, 4 KiB reads` | 33.52 | 4,235 |
| `sgr flood, 4 KiB reads` | 31.30 | 3,968 |
| `unicode flood, 4 KiB reads` | 51.16 | 7,141 |

A row of text, in the default style with characters below U+0100, takes one byte for each cell.
Other cells take a varint for the character and a varint for the width, the flags and the style.
A screen row leaves out its blank cells at the end.
The daemon makes a frame after a pass of its PTY reader, which is at most 16 reads, not after each read.
It makes the frame only while the window has frame credit for the pane.
The credit is 8 frames that the window did not draw yet. After the window's input to the pane, the credit is 64 frames more.
Without credit, the output waits in the daemon's terminal, and the next frame has all of it.
As a result, the daemon makes about as many frames of a pane as the window draws.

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
| Input with a flood | `input-flood` | Repeat the input case while the child writes full screens of fire below the first row, as fast as the terminal reads them. Each cell has a 256-color background, as in doomfire |
| Scripts | `scripts` | Run the Phosphor scene's command-finished callback 60 times a second for the duration of the case, with 1, 8 or 32 pane snapshots |
| Shader | `shader` | The scroll case over 1,000 history rows, with the packs of one variant (`--shaders`): none, `bloom`, `cursor-trail`, `phosphor-depths`, the example packs `crt-curve`, `feedback-glow`, `depth-trails`, `orrery` and `mesh-reactor`, the scene of the Phosphor example, or the render graph of an example script (`load-glow`, `window-drift`), which a key binding makes before the measurement. Local path only |
| Panes | `panes` | 1, 4, 16, 32 or 64 panes in one tab, in a grid (`--pane-counts`). Each pane program reports a shell on another host, then writes 60 rows a second, in 60 parts. One pack of `Shaders.paneEffects` (`--pane-effects`): `phosphor-panes`, `plain-panes`, or none (`off`). Local path only |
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
- DOOM-fire-zig and doomfire count the frames that they write. A terminal can show fewer frames than it reads.
- Ghostty limits its scrollback in bytes. The comparison does not set its limit to 100,000 lines, and its memory with the scrollback full holds fewer lines than the other terminals hold.
- foot and Konsole have no GPU memory of their own. The memory of the compositor, which holds their buffers, is not measured.
- The memory of each terminal counts the processes that it runs. The memory of the headless KWin is not counted.
