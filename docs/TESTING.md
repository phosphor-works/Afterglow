<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Testing

This page tells developers how to run the tests of Afterglow and its developer tools, and what each test checks.
Run commands from the repository root.
See [build instructions](BUILD.md) for dependencies and configuration.

## Regression tests

Build the test targets:

```sh
cmake --build build -j4
```

Run the CTest suite:

```sh
ctest --test-dir build --output-on-failure -j4
```

Without a Wayland display or a Vulkan device, the renderer tests, `PopupLook.*` and `PointerMap.*` report Skipped.
On a computer with Vulkan, a device that a test cannot make fails the test, with the reason from the driver.
The tests that draw with Vulkan take turns (the CTest `RESOURCE_LOCK` `gpu`), and the other tests run beside them.
Each makes a Vulkan device of its own. Several devices at once can use all the device memory (`VK_ERROR_OUT_OF_DEVICE_MEMORY`) when other programs hold most of it.
Some renderer tests also skip without a font that they need, or without 4× multisampling.
The fonts are DejaVu Sans, DejaVu Sans Mono, a color emoji font, a Nerd Font and an Arabic font.
Check the skipped count in the CTest summary.
Use `ctest -R PATTERN` to select tests by name.

Each test runs with a HOME and XDG folders of its own in the build directory (`test-home/<test>` and `test-xdg/<test>`), and on a private session bus when `dbus-run-session` is installed.
The standard locations of Qt and its test mode then point there, not to your `~/.config` or `~/.qttest`.
Fontconfig then does not find the fonts in your home folder, so install the fonts of the tests for the whole system.
The configuration stops when a test has no such isolation (`cmake/AfterglowTestIsolation.cmake`).
See [compatibility](COMPATIBILITY.md) for protocol test names.

The tests of the pseudo-terminal library start with `PtyLib.`.
They check the spawn options that overlays use: standard input and output on pipes, apart from `/dev/tty`.
They also check the spawn options that mux sessions use: a child environment without the environment of the parent.
Other tests check the signals of a new child, a failed `fork()` and the parser of `/proc/PID/stat`.

```sh
ctest --test-dir build --output-on-failure -R '^PtyLib\.'
```

The tests that start with `Pty.` are a different suite in the application's tests. They check the same library: deferred start, the environment and spawn failures.
`FzfPicker.WithFzfThePickComesFromTheOverlay` reports Skipped when `fzf` is not installed.
`RemoteCommandsTest.OpenSshForwardsAsTheDesignExpectsAndAglowRunWorksThroughIt` reports Skipped when `sshd`, `ssh` or `ssh-keygen` is not installed.
When the tools are there and its own sshd cannot start, the test fails.

## Build options for tests and tools

| Option | Default | Function |
| --- | --- | --- |
| `BUILD_TESTING` | `ON` | Builds the unit and renderer tests. Requires GTest. |
| `AFTERGLOW_BUILD_TOOLS` | `OFF` | Builds the benchmarks, `afterglow_renderpng`, the headless conformance host and the [TUI fuzzer](#tui-fuzzing). Adds the regression tests of the host and the fuzzer, [`afterglow_kitten_icat`](#kitten-icat), `afterglow_renderpng_images`, `afterglow_renderpng_event_packs` and `aglow_icat_render` to CTest. |
| `AFTERGLOW_NATIVE_TESTS` | `OFF` | Adds the native window suite to CTest with the label `native`, and with `AFTERGLOW_BUILD_AGLOW` also `afterglow_transfer_kitty`. Requires Python 3 and the native test dependencies. |
| `AFTERGLOW_BUILD_FUZZERS` | `OFF` | Builds the libFuzzer targets for the terminal core, the protocol library, the image decoders that `aglow` and `aglow-mux` share, and the attach stream of `aglow-mux`. Requires clang for C and C++. Turns off `AFTERGLOW_BUILD_AGLOW`. |
| `AFTERGLOW_BUILD_AGLOW` | `ON` | Builds `aglow`. Requires the static C and C++ runtime libraries (see [BUILD.md](BUILD.md#required-software)). Adds the [aglow tests](#aglow-tests) to CTest. When it is `OFF`, the `aglow dnd` tests, the `RunBinaryTest.*` tests and the `sshd` test of `RemoteCommandsTest.*` report Skipped. So do the native tests `AglowRunInASessionPaneRunsTheCommandsOfItsWindow`, `AglowRunInASessionOfAnotherHostGetsOnlyRemoteCommands` and `AnSshSessionInASessionPaneRunsRemoteCommandsThroughTheDaemon`. |
| `AFTERGLOW_AGLOW_ONLY` | `OFF` | Builds only `aglow` and `aglow-mux`, with no Qt (see [BUILD.md](BUILD.md#build-aglow-and-aglow-mux-alone)). The tests are then only those of the libraries that they link, of `aglow` and of `mux/`. The configuration stops when `AFTERGLOW_BUILD_TOOLS`, `AFTERGLOW_BUILD_FUZZERS`, `AFTERGLOW_BUILD_VTDIFF` or `AFTERGLOW_NATIVE_TESTS` is on. |
| `AFTERGLOW_BUILD_MUX` | `ON` | Shows only with `AFTERGLOW_AGLOW_ONLY`. Builds `aglow-mux` and adds `afterglow_mux_tests` (`Mux.*`). Requires PCRE2 and the pinned phosphor-libs archive. When it is `OFF`, the build has no tests of `aglow-mux`, `afterglow-vt` or `afterglow-pty`. |
| `AFTERGLOW_BUILD_VTDIFF` | `OFF` | Builds `afterglow_vtdiff`, which compares the terminal core with libghostty-vt. Requires libghostty-vt 1.0 in `CMAKE_PREFIX_PATH`. See [Differences with libghostty-vt](#differences-with-libghostty-vt). |

With `AFTERGLOW_NATIVE_TESTS=ON`, run only the native suite:

```sh
ctest --test-dir build -L native --output-on-failure
```

## Sanitizer build

The `asan` preset builds Afterglow and its tests with AddressSanitizer and UndefinedBehaviorSanitizer in `build-asan`.
It compiles at `-O1`, as the sanitizer documentation recommends. At `-O0` the tests are too slow for their waits.
It turns off `-Wmaybe-uninitialized`, because GCC gives false warnings for instrumented code.
Run the sanitizer build before a pull request that changes a parser, a protocol or the memory of a pane.

1. Configure the build directory. When `build` uses a phosphor-libs checkout (see `CPM_phosphor-libs_SOURCE` in `build/CMakeCache.txt`), give the same one:

   ```sh
   cmake --preset asan -DCPM_phosphor-libs_SOURCE=/path/to/phosphor-libs
   ```

   Without the option, the build uses the pinned phosphor-libs commit.

2. Build it with two jobs. Each sanitizer compile needs more memory than a normal compile:

   ```sh
   systemd-run --user --scope -p MemoryMax=6G -p MemorySwapMax=0 cmake --build build-asan -j2
   ```

3. Run the suite for memory errors and undefined behavior:

   ```sh
   ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
       ctest --test-dir build-asan --output-on-failure -j4
   ```

4. Run the suite for leaks, without the tests that have the label `gpu`:

   ```sh
   ASAN_OPTIONS=detect_leaks=1 LSAN_OPTIONS=suppressions=$PWD/tools/sanitizers/lsan.supp \
       ctest --test-dir build-asan -LE gpu --output-on-failure -j4
   ```

5. Run the native window tests on the sanitizer build:

   ```sh
   ASAN_OPTIONS=detect_leaks=0 python3 tools/headless_native.py \
       --binary build-asan/afterglow/afterglow_native_tests --timeout 3600
   ```

`UBSAN_OPTIONS=halt_on_error=1` makes a test fail at the first finding. Without it, the test prints the finding and passes.
A finding in a child process that decodes an image ends only that process, as a corrupt image does.
`aglow-mux` writes a line about it on its standard error, and `aglow` reports that the decoder crashed.
A test that expects a refusal of the image can still pass. `Image.ImageDecode.*` runs the decoders on corrupt files in the test process, where a finding fails the test.

| Leaks that the leak run does not report | Reason |
| --- | --- |
| The tests with the label `gpu` | The Vulkan driver frees its last memory in code that it unloads before the check. The stacks have no names. |
| The Vulkan loader, libdbus and the default input devices of Qt | They keep their memory until the process ends. `tools/sanitizers/lsan.supp` lists them, with the reason for each. |

Keep the default unwinder for the leak run. The full unwinder (`fast_unwind_on_malloc=0`) makes the tests that measure time fail.

## Native test dependencies

The native window suite, the native benchmark, the shader scene tests, the desktop tests and the project and navigator tests use a headless KWin.
It is the virtual backend of KWin on a private session bus, with no window on your desktop.
Input goes through the emulated input of KWin, and screenshots come from the screenshot interface of KWin (`ScreenShot2`) on that bus.
They need this software:

- `kwin_wayland`.
- `dbus-run-session`.
- libei, libxkbcommon and `python-dbus`.
- `kitten`, for the `Kitty*` drag-and-drop tests and the `KittenClipboard*` tests of the native window suite. Without it, those tests skip.

A drag-and-drop test of the native window suite that uses a client runs two times. It runs one time with `kitten dnd` and one time with `aglow dnd`.
The Wayland file drop test (`NativeWaylandFileDrop`) and the selection drag test (`ASelectionDragsIntoAnotherPaneAndNotIntoItsOwn`) use no client.
Each runs one time.
The `Aglow*` tests use the `aglow` of the build. In a build without `aglow`, they skip.

The headless KWin gets keys and pointer input through its emulated input (EIS) on the private session bus.
The keys use the `us` layout.
The nested KWin desktop gets input as synthetic X events to its window. It does not use XTest.

## Native window tests

Build the native target:

```sh
cmake --build build --target afterglow_native_tests
```

Run the native window suite:

```sh
python3 afterglow/tests/native_window_acceptance.py --binary build/afterglow/afterglow_native_tests
```

The runner starts a headless KWin on a private session bus. It opens no window on your desktop.
It sends the keys and pointer drags of the tests that need real compositor input through the emulated input of that KWin.
It keeps your `HOME` and `XDG_RUNTIME_DIR`. For this reason, the tests set `Terminal.shell` to `/bin/sh`, which reads none of your startup files.
The test binary runs only in a runner. Without one, it stops with exit status 2.
See [native test dependencies](#native-test-dependencies) for the required software.
It uses the Basic control style and generic Qt platform theme.

| Option | Default | Function |
| --- | --- | --- |
| `--filter` | All tests | A GTest filter, for example `NativeWindow.AglowDragAndDropClient` |
| `--timeout` | 1800 | Seconds for the whole run. The runner stops the suite at the limit and fails. The whole suite takes about 15 minutes. |

See [desktop integration](DESKTOP.md#native-acceptance-coverage) for coverage and limits.

## Accessibility and downloads

Run the desktop suite:

```sh
python3 afterglow/tests/desktop_acceptance.py build/afterglow/afterglow
```

This suite also requires `python-dbus` and AT-SPI.
It uses temporary configuration, a private session bus and a separate accessibility registry.
The generic Qt platform theme keeps Save and Cancel inside the isolated desktop.
The suite checks public AT-SPI interfaces. It does not certify individual screen readers.

To test the upstream iTerm2 client, supply an inspected local copy:

```sh
python3 afterglow/tests/desktop_acceptance.py build/afterglow/afterglow --it2dl /path/to/it2dl
```

The repository does not include or automatically download that client.

## Developer tools and reference generation

Enable developer tools during configuration:

```sh
cmake -S . -B build -DAFTERGLOW_BUILD_TOOLS=ON
```

Build the tools before running their tests.
CTest runs the headless-tool regressions. To run them alone:

```sh
python3 tools/conformance/test_headless.py build/tools/conformance/afterglow_headless
python3 tools/conformance/test_tuifuzz.py build/tools/conformance/afterglow_tuifuzz
build/tools/conformance/afterglow_screen_checks_tests
```

`test_tuifuzz.py` reports Skipped when `bwrap` is not installed, or when `bwrap` cannot make its sandbox. A container without unprivileged user namespaces is one example.

`afterglow_renderpng_images` checks that `afterglow_renderpng` decodes iTerm2 images as a pane does, and moves animations on with `--frames`.
It needs a Wayland display and a Vulkan device. Without them, it reports Skipped.
To run it alone:

```sh
python3 tools/render/tests/renderpng_images.py build/tools/render/afterglow_renderpng
```

`afterglow_renderpng_event_packs` draws the bundled Phosphor and plain packs of the overview, the tab switch and the pane effects.
At the start and the end of each event, the picture must be the window with no pack, pixel for pixel.
In the middle of each event, the picture must differ.
It has the same requirements. To run it alone:

```sh
python3 tools/render/tests/renderpng_event_packs.py build/tools/render/afterglow_renderpng
```

### kitten icat

`tools/conformance/kitten_icat.py` runs `kitten icat` of Kitty against the terminal core.
CTest runs it as `afterglow_kitten_icat`, and reports Skipped when `kitten` is not installed.

```sh
python3 tools/conformance/kitten_icat.py build/tools/conformance/afterglow_headless build/tools/render/afterglow_renderpng
```

`kitten icat` runs in `afterglow_headless`, which answers its queries.
With `--graphics FILE`, `afterglow_headless` writes the images, the placements and the Unicode placeholder cells of the terminal to `FILE`.
It writes the file each time the program stops writing output, and at the end.
`afterglow_headless` decodes only the PNG files that tests make: 8 bits for each channel, RGB or RGBA, not interlaced.

The script checks each transfer mode, and that the terminal deletes each temporary file and shared memory object that `kitten` makes.
It also runs `kitten icat` in a private tmux server, when tmux 3.3 or later is installed.
The socket of that server is in the temporary directory of the test.
When that path is longer than the 107 bytes of a Unix socket path, the socket goes to a private directory under `/tmp`.
CTest checks this choice as `afterglow_kitten_icat_paths`, with no `kitten`.
With the second argument, it draws the output of `kitten icat` with `afterglow_renderpng`.
That part needs a Wayland display for Vulkan. Without one, the script skips it.

Regenerate the configuration reference after schema changes:

```sh
python3 tools/generate-reference.py build/afterglow/afterglow
```

CTest runs `tools/generate-reference.py --check` as `afterglow_configuration_reference`.
The test fails when `docs/CONFIGURATION.md` is not what the schema of the build generates.
It needs Python 3.

### Conformance with esctest

The esctest runner drives the terminal core through `afterglow_headless`.
It needs a checkout of [esctest2](https://github.com/ThomasDickey/esctest2) and a build with developer tools.

```sh
tools/conformance/esctest.sh build /path/to/esctest2
```

The run passes when every failure is in `tools/conformance/esctest-expected-failures.txt`.
The script exits with a nonzero status on an unexpected failure.
Extra arguments go to esctest. With a filter, the script reports only unexpected failures.

### Character widths with ucs-detect

[ucs-detect](https://github.com/jquast/ucs-detect) measures how many cells a terminal gives to wide characters, emoji sequences, variation selectors and the grapheme clusters of 85 languages.
It reads the cursor position after each one, and compares it with the width that wcwidth gives.
The ucs-detect project publishes the results of other terminals.

The script runs ucs-detect in `afterglow_headless` two times, with grapheme clustering (mode 2027) on and off.
ucs-detect turns the mode on by itself around its tables of characters.
As a result, the mode changes only the language results.

1. Make a Python virtual environment in a directory of your choice, and install ucs-detect and its dependencies into it:

   ```sh
   python3 -m venv /path/to/venv
   /path/to/venv/bin/pip install /path/to/ucs-detect
   ```

2. Run the script with a build that has developer tools:

   ```sh
   tools/conformance/ucs-detect.sh build /path/to/venv/bin/ucs-detect
   ```

| Result | Script |
| --- | --- |
| More errors than `tools/conformance/ucs-detect-expected.txt` gives | Prints "worse" and exits with status 1. |
| Fewer errors | Prints "better". Lower the number in the file. |
| A category or a language that the file does not name | Expects no error. |

A third argument keeps the JSON results of the two runs in that directory.
The expected numbers are for ucs-detect 2.3.9 with wcwidth 0.9.4 (Unicode 18.0.0).
Another version can test other characters: run the script, and examine each change before you change the file.
Afterglow joins characters into grapheme clusters as UAX #29 says, and gives a cluster the widths that glibc's `wcwidth` gives its characters, within two cells.
A difference that comes from this rule goes into the file with its reason.

### Fuzzing

The fuzz targets need clang for C and C++, and a separate build directory.
The targets compile these parts with the sanitizers:

- the terminal core and the protocol library, with zlib-ng and xxHash
- the image decoders that `aglow` and `aglow-mux` share, with libpng, libjpeg-turbo, libwebp and Little CMS
- the codecs of the attach stream of `aglow-mux`, and the JSON values of its calls

Build only the fuzz targets in a fuzz build directory.
The commands below turn off the tests and build the four targets by name.
A fuzz build does not build `aglow`.
`aglow` links zlib-ng, the image codecs and Little CMS, which the fuzz build instruments, and a static program cannot link the sanitizer runtimes.

| Target | Input |
| --- | --- |
| `afterglow_vtfuzz` | A byte stream to the terminal core, with control records between reads. One control record sends the rest of the input as a state frame to the reader of a replica terminal. A second replica (the mirror) gets a frame of a writer after each control record. About a quarter of these frames leave out the screens, as for a pane that you cannot see. About an eighth of the records mark the text, as a read does. When the writer says that the frames carried a mark, the mirror must have the rows of that mark. At the end, at the 1 MiB budget, the writer must catch up within 4,096 frames. The mirror must then show the text of the terminal, and the same images with the same frame counts. The writer must say that the frames carried the last mark. |
| `afterglow_protofuzz` | The protocol readers for remote input. The first byte selects the reader. |
| `afterglow_imagefuzz` | An image file to the image decoders of `aglow` and `aglow-mux` (`libs/afterglow-image`). These are its GIF, BMP, TIFF and netPBM readers, its APNG reader, libpng, libjpeg-turbo and libwebp, and the color conversion with Little CMS. It also stops at a result that breaks what `Decode.h` promises. |
| `afterglow_muxfuzz` | The readers of the attach stream of `aglow-mux`, and of the JSON values of its calls. The first byte selects the reader. The stream readers take host calls, events and input. The JSON readers take layouts, launches and pane sizes. A host call or a JSON value that reads must read the same after it is written again. A layout must stay a valid layout while its panes leave it. The state frames of panes are in `afterglow_vtfuzz`. |

Build the targets:

```sh
cmake -B build-fuzz -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DAFTERGLOW_BUILD_FUZZERS=ON -DBUILD_TESTING=OFF
cmake --build build-fuzz --target afterglow_vtfuzz afterglow_protofuzz afterglow_imagefuzz afterglow_muxfuzz
```

Run the terminal core target:

```sh
mkdir -p build-fuzz/corpus
./build-fuzz/tools/fuzz/afterglow_vtfuzz -max_total_time=300 -max_len=65536 -dict=tools/fuzz/vt.dict build-fuzz/corpus/
```

Run the protocol target with its own corpus:

```sh
mkdir -p build-fuzz/corpus-proto
./build-fuzz/tools/fuzz/afterglow_protofuzz -max_total_time=300 -max_len=65536 build-fuzz/corpus-proto/
```

Run the image target with its own corpus:

```sh
mkdir -p build-fuzz/corpus-image
cmake --build build-fuzz --target afterglow_imagefuzz_seeds
./build-fuzz/tools/fuzz/afterglow_imagefuzz_seeds build-fuzz/corpus-image
./build-fuzz/tools/fuzz/afterglow_imagefuzz -max_total_time=300 -max_len=65536 build-fuzz/corpus-image/
```

Run the attach stream target with its own corpus:

```sh
mkdir -p build-fuzz/corpus-mux
./build-fuzz/tools/fuzz/afterglow_muxfuzz -max_total_time=300 -max_len=65536 build-fuzz/corpus-mux/
```

A run passes when the fuzzer stops at the time limit without a crash report.

### Differences with libghostty-vt

`afterglow_vtdiff` sends the same bytes to the terminal core and to [libghostty-vt](https://ghostty.org), and compares the two screens.
It finds a screen that one of the two terminals gets wrong.
The fuzzers find only crashes, and esctest checks a fixed set of xterm cases.

The tool compares these items after each chunk of input:

| Item | Compared values |
| --- | --- |
| Cells | Text, width, colors, attributes and underline style |
| Cursor | Position, pending wrap and visibility |
| Screen | The active screen (main or alternate) |
| Scrollback | The last 200 rows |
| Replies | What each terminal writes back to the program, with `--replies` |

libghostty-vt is not a dependency of Afterglow, and the build downloads nothing.
Build libghostty-vt in a directory of its own:

1. Download `libghostty-vt-1.0.0.tar.gz`, `libghostty-vt-1.0.0-deps.tar.gz` and their `.minisig` files from `https://release.files.ghostty.org/libghostty-vt/1.0.0/`.
2. Check each archive with the public key of Ghostty:

   ```sh
   minisign -V -P RWQlAjJC23149WL2sEpT/l0QKy7hMIFhYdQOFy0Z7z7PbneUgvlsnYcV -m libghostty-vt-1.0.0.tar.gz
   ```

3. Extract both archives in the same directory.
4. Build and install libghostty-vt into a prefix of your choice. Use the Zig version that `build.zig.zon` gives:

   ```sh
   cd libghostty-vt-1.0.0
   zig build --prefix /path/to/libghostty --system ../libghostty-vt-1.0.0-deps -Doptimize=ReleaseFast
   ```

5. Configure Afterglow with the prefix, and build the tool:

   ```sh
   cmake -B build -DAFTERGLOW_BUILD_VTDIFF=ON -DCMAKE_PREFIX_PATH=/path/to/libghostty
   cmake --build build --target afterglow_vtdiff
   ```

Compare files of terminal output, or the files in a directory:

```sh
build/tools/vtdiff/afterglow_vtdiff --expected tools/vtdiff/expected-differences.txt --minimize capture.txt
```

Compare random inputs:

```sh
build/tools/vtdiff/afterglow_vtdiff --expected tools/vtdiff/expected-differences.txt --random 1 --count 400
```

| Option | Default | Function |
| --- | --- | --- |
| `--cols N`, `--rows N` | 80, 24 | The size of both terminals. |
| `--chunk N` | 4096 | The bytes that each terminal reads before a comparison. |
| `--replies` | Off | Also compares the replies. |
| `--expected FILE` | None | The file of expected differences. |
| `--minimize` | Off | Cuts each difference down to the shortest input that still differs in the same kind of way, and prints it. The kinds are the text of a cell, the look of a cell, the cursor, the active screen, the scrollback and the replies. |
| `--random SEED` | None | Makes random inputs from sequences that terminals parse, from seed `SEED`. |
| `--count N` | 1 | The number of random inputs. |
| `--length N` | 512 | The sequences in each random input. |

A line of `tools/vtdiff/expected-differences.txt` is an input name or a `/REGEX/`, then the reason.
A pattern matches the shortest input that `--minimize` prints, with bytes outside ASCII as `\xHH`.
A second `/REGEX/` after the first one also matches the difference of that input, as the run prints it, for example `cell 1,0: "" w1 / "" w1 bg3`. Write a `/` in a pattern as `\/`.
The run fails on a difference that is not expected, and on a named input that no longer differs.

Examine each new difference before you add it to the file:

1. Find what xterm and Kitty do for the input.
2. If Afterglow is wrong, fix Afterglow and add a regression test.
3. If libghostty-vt is wrong, or the terminals disagree with reason, add a pattern for the class of input. Write the reason and the terminal that Afterglow follows.
4. Do not change Afterglow only so that it agrees with libghostty-vt.

### TUI fuzzing

`afterglow_tuifuzz` runs a full-screen program in a pseudo-terminal against the terminal core, and sends it random input.
Real programs write the screens that users see.
The tool checks the screen after each step:

| Check | Fails when |
| --- | --- |
| Size | A screen has a size other than the terminal's. |
| Cursor | The cursor is outside its screen. |
| Rows | A row of the screen does not have one cell for each column, or a row of the scrollback has more. |
| Wide characters | A wide character has no tail cell, or a tail cell has no wide character. |
| Sized text (OSC 66) | A block of sized text lost a cell, or a cell of a block has no first cell. |

A step is one of these actions:

- Text.
- A key in the encoding that the program asked for, Kitty keyboard protocol included.
- Ctrl and a letter.
- Mouse reports while the program tracks the mouse.
- A paste.
- A focus change.
- A resize.
- A scroll of the scrollback.
- A selection and a search over it.

After the action, the tool reads the output of the program.
It stops when the program is quiet for 30 milliseconds, or after 400 milliseconds.
When the program exits, the tool starts it again in the same terminal.

The program runs in a [bubblewrap](https://github.com/containers/bubblewrap) sandbox, because random keys can make a program run shell commands, write files or stop processes.
The tool does not run without `bwrap`.

| Item | In the sandbox |
| --- | --- |
| Root file system | Read-only |
| `/home`, `/run`, `/tmp` | Empty and private. The sockets of your sessions are not there. |
| Home directory | `/tmp/home`, from `--home DIR`, or an empty directory that the run deletes |
| Processes, network, IPC | Namespaces of their own. A program sees and stops only the processes of the sandbox. |
| Environment | Cleared, then `HOME`, `PATH`, `TERM=xterm-256color`, `COLORTERM`, `LANG=C.UTF-8`, `SHELL=/bin/sh`, `XDG_RUNTIME_DIR` and `TMUX_TMPDIR` (both `/tmp/run`, a directory of the sandbox) and the `--env` values |

Fuzz the installed programs, 500 steps each:

```sh
tools/conformance/tuifuzz.sh build 500
```

The script runs vim, nvim, less, nano, tmux, btop and top, and skips a program that is not installed.
It gives each program a home with a sample text file, and uses the restricted mode of the program where it has one.
The arguments after the build directory are the steps, the seed and a directory for recordings.

Fuzz one program:

```sh
build/tools/conformance/afterglow_tuifuzz --seed 7 --steps 2000 --env LESSSECURE=1 -- less /etc/os-release
```

| Option | Default | Function |
| --- | --- | --- |
| `--cols N`, `--rows N` | 80, 24 | The size at the start. |
| `--seed N` | 1 | The seed of the input. The same seed sends the same input, but the timing of a program can change its output. |
| `--steps N` | 1000 | The number of steps. |
| `--seconds N` | None | Stops the run after this time. |
| `--home DIR` | A new empty directory | The home directory of the program. |
| `--env NAME=VALUE` | None | An environment variable for the program. |
| `--record DIR` | None | Writes the output of the program to `DIR/SEED-NNNN-COLSxROWS.vt`, a new file at each resize. |

A failure prints the program, the seed, the step, the last action and the screen, and the tool exits with status 1.
The tool exits with status 2 when the program does not start.
The run reports a program that crashes, and continues.

The recordings are input for the other tools:

1. Compare them with libghostty-vt. `afterglow_vtdiff` takes the size of each file from its name:

   ```sh
   build/tools/vtdiff/afterglow_vtdiff --expected tools/vtdiff/expected-differences.txt recordings/vim
   ```

2. Copy them into the corpus directory of `afterglow_vtfuzz`.

Run the fuzzer on the [sanitizer build](#sanitizer-build) before a pull request that changes the parser or the screen:

1. Turn on the tools in the sanitizer build, and build the fuzzer with two jobs:

   ```sh
   cmake -B build-asan -DAFTERGLOW_BUILD_TOOLS=ON
   systemd-run --user --scope -p MemoryMax=6G -p MemorySwapMax=0 cmake --build build-asan -j2 --target afterglow_tuifuzz
   ```

2. Run the programs:

   ```sh
   ASAN_OPTIONS=detect_leaks=1 LSAN_OPTIONS=suppressions=$PWD/tools/sanitizers/lsan.supp \
       UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 tools/conformance/tuifuzz.sh build-asan 2000
   ```

### Unicode tables

Regenerate the Unicode property tables after a Unicode version change:

```sh
python3 -I tools/gen_unicode_tables.py UCD_DIR libs/afterglow-vt/src/UnicodeTables.inc
```

`UCD_DIR` holds `EastAsianWidth.txt`, `DerivedCoreProperties.txt`, `GraphemeBreakProperty.txt`, `emoji-data.txt` and `DerivedGeneralCategory.txt` in one directory.
Run the CTest suite after the change.

## Shader scenes

Run the native parameter, pushed pack, pane graph, window graph, graph update, graph data, graph example and scene tests:

```sh
python3 afterglow/tests/shader_parameters_smoke.py build/afterglow/afterglow
python3 afterglow/tests/push_shader_smoke.py build/afterglow/afterglow
python3 afterglow/tests/graph_pane_smoke.py build/afterglow/afterglow
python3 afterglow/tests/graph_window_smoke.py build/afterglow/afterglow
python3 afterglow/tests/graph_update_smoke.py build/afterglow/afterglow
python3 afterglow/tests/graph_frame_smoke.py build/afterglow/afterglow
python3 afterglow/tests/graph_examples_smoke.py build/afterglow/afterglow
python3 afterglow/tests/scene_acceptance.py build/afterglow/afterglow
```

These tests need the [native test dependencies](#native-test-dependencies).
They also need the `aglow` of the build next to `afterglow`, because they read the state of a pane with `aglow run`.
Without it, they stop with an error.
The combined scene test also requires CAVA, PipeWire, pipewire-pulse, WirePlumber, pactl and paplay.
It starts an audio server of its own, with no devices, and plays its tone into a silent sink of that server.
No sound and no module reaches your own audio server.
Each test runs again on a private session bus. It copies the bundled shader packs, and the example packs and scripts that it uses, into its temporary configuration.
It prints the directory for its log, screenshots and results.

| Option | Default | Function |
| --- | --- | --- |
| `--artifacts DIR` | A new temporary directory | The directory for the log, the screenshots and the results |
| `--timeout` | 300 seconds, and 600 seconds for `scene_acceptance.py` | The time for the whole run. At the limit, the runner stops the test and exits with status 124. |

See [Phosphor performance](../examples/phosphor/README.md#performance) for benchmark commands and measurement limits.

## Projects and the project navigator

Run the project and pane transfer test:

```sh
python3 afterglow/tests/project_smoke.py build/afterglow/afterglow
```

Run the project navigator package tests:

```sh
python3 afterglow/tests/navigator_smoke.py build/afterglow/afterglow
python3 afterglow/tests/navigator_ui_smoke.py build/afterglow/afterglow
```

These tests need the [native test dependencies](#native-test-dependencies) and Bash.
`navigator_smoke.py` also needs the `aglow` of the build next to `afterglow`, because it runs the commands of the package with `aglow run`.
Without it, the test stops with an error.
`navigator_ui_smoke.py` also needs `git` and `fd`.
It keeps its screenshots and log in a new temporary directory, or in the directory that `--artifacts` gives.
`project_smoke.py`, `navigator_smoke.py` and `navigator_ui_smoke.py` take `--timeout`, the time for the whole run in seconds. The default is 300.
At the limit, the runner stops the test and exits with status 124.
See [projects](PROJECTS.md) and the [project navigator](../examples/packages/project-navigator/README.md) for what the tests cover.

## Native performance measurements

Configure and build the benchmark:

```sh
cmake -S . -B build -DAFTERGLOW_BUILD_TOOLS=ON
cmake --build build --target afterglow_native_bench -j4
```

Run the repeated workloads:

```sh
python3 tools/bench/native_benchmark.py build/afterglow/afterglow_native_bench ~/afterglow-native-performance
```

The runner needs the [native test dependencies](#native-test-dependencies).
Install Monaspace Neon Var to reproduce the recorded font conditions.
NVIDIA process memory sampling is optional.
The output directory must not contain earlier results.
Use persistent storage to keep results through a restart.
The runner starts itself again on a private session bus.
Each case uses a new application process and temporary configuration.
The configuration sets Monaspace Neon Var at 11 points and keeps the cursor, scroll and split animations on.
The wheel case also runs with the scroll animation off (`--wheel-scroll`).
It turns off the overview, pane effect and tab switch packs, but in the cases that measure them.
The windows use scale 1.

| Option | Default | Limits |
| --- | --- | --- |
| `--repeats` | 3 | 1 to 10 |
| `--duration` | 15 seconds for each timed case | 1 to 120 seconds |
| `--samples` | 100 input acknowledgments | 1 to 1000 |
| `--sizes` | `1920x1080 3840x2160` | 720×480 to 7680×4320. Give each size only once. |
| `--cases` | All workloads | See the [workloads](PERFORMANCE.md#workloads) |
| `--pane-effects` | `phosphor-panes plain-panes off` | The variants of the `panes` case: the pack of `Shaders.paneEffects`, or no pack |
| `--pane-counts` | `1 4 16 32 64` | The pane counts of the `panes` case. Each value is 1, 4, 16, 32 or 64 |
| `--wheel-scroll` | `eased immediate` | The variants of the `wheel` case: `Animation.scroll` on (`eased`) and off (`immediate`) |
| `--paths` | `local mux ssh detached` | The paths of a pane. See [paths](#benchmark-paths). |
| `--window-history` | The default of `Mux.windowHistory` | 0 to 1,000,000 rows. The history rows that the window keeps of a session pane on the `mux` and `ssh` paths. |

A value outside these limits stops the runner with an error before the measurement starts.
The test does not change your terminal configuration.
Close other heavy applications before measurement.
Do not build or run other tests during measurement.

Use `--cases` to select workloads and `--sizes` to select window sizes:

```sh
python3 tools/bench/native_benchmark.py build/afterglow/afterglow_native_bench ~/afterglow-input-performance \
    --cases input input-load --sizes 1920x1080 --repeats 3 --samples 100
```

See [performance measurements](PERFORMANCE.md) for metric definitions and limits.

### Benchmark paths

Each workload runs on the paths that `--paths` gives.

| Path | The pane | Cases |
| --- | --- | --- |
| `local` | A program on the window's own PTY | All except `attach` |
| `mux` | A session of a private `aglow-mux` daemon, which the window attaches to | All except `scripts` |
| `ssh` | The same session, through `aglow-mux proxy` over `ssh` to a private `sshd` on 127.0.0.1 | All except `scripts` |
| `detached` | The same session with no window: the daemon's terminal only | `idle` and `history` |

For each case on a session path, the runner starts its own `aglow-mux` with runtime and state directories under `/tmp`.
It creates the session with `afterglow mux new --detach`. Your own daemon and sessions are not used.
The `ssh` path needs `ssh`, `sshd` and `ssh-keygen`.
The runner starts `sshd` as your user on a free port of 127.0.0.1, with its own host key, client key and configuration.
The client runs with `-F` and no agent, so it reads no file in `~/.ssh`.

The pane program writes the history rows of a case itself, so that they take the path of the pane.
At each phase of a case, the runner records the CPU time and memory of each process of the path, by role.

| Role | Processes |
| --- | --- |
| `window` | The benchmark program and its `aglow-mux` helpers |
| `daemon` | The `aglow-mux` daemon of the case and its helpers |
| `transport` | `ssh`, `sshd`, the login shell and `aglow-mux proxy` |
| `workload` | The pane programs |

The runner also records the load average at each phase.
On the session paths, it records the start time of the daemon (`daemon_start_ms`) and of the session (`session_new_ms`).

On the `mux` and `ssh` paths, the benchmark also counts the frames of the pane's state between the phases.
The runner starts the daemon with `AGLOW_MUX_STATS` set to a file, and sends it `SIGUSR1` at each phase.
The daemon then writes its counts to that file.
Without `AGLOW_MUX_STATS`, `aglow-mux` counts nothing, and `SIGUSR1` keeps its default action.

| Field | Side | Meaning |
| --- | --- | --- |
| `daemon_frames` | Daemon | The frames that the window's channels took, their bytes, the frames that the panes made and the time to make them (`encode_ms`), and the writes that a full channel refused (`blocked`) |
| `mux_window` | Window | The frames that the window applied, their bytes, the reads of a pane's channel that found frames, and the time to apply them (`apply_ms`) |

Each field has the intervals `before_measure` (the history of a fill case) and `measure_done`.

Archive a completed run:

```sh
python3 tools/bench/summarize_native.py ~/afterglow-native-performance ~/afterglow-native-baseline
```

This command writes `.summary.json` and `.raw.json.gz` files.
It rejects incomplete runs, missing repeats and inconsistent sample counts.
The summary gives the median and range of each per-run statistic.
The compressed archive keeps all samples and environment metadata.

### Input latency in other terminals

`tools/bench/terminal_latency.py` measures the input latency of Afterglow and of other terminals in the same way.
It needs `kwin_wayland`, `libei`, the Python module `dbus` and the terminals that it measures.

```sh
python3 tools/bench/terminal_latency.py build-relwithdebinfo ~/afterglow-latency --samples 300 --repeats 3
```

Each terminal runs alone, full screen with its default settings, in a headless KWin on a private session bus.
KWin uses its virtual backend, with one output at 60 Hz. No window shows on your desktop.
The runner types each request through KWin's emulated input (EIS), as a keyboard does.
The pane program is the one of the `input` workload.
libwayland's `WAYLAND_DEBUG` log of the terminal gives the time of each commit of the terminal's window.
The program waits 50 ms after it read the Return key, and then writes its acknowledgment.
The frames that a terminal draws for the key itself thus come first. `key_commits_per_sample` counts them.
A sample ends at the first commit of the window after the program wrote its acknowledgment.
The next request starts 100 ms after the acknowledgment, plus a random part of one frame interval.

| Option | Default | Limits |
| --- | --- | --- |
| `--terminals` | All | `afterglow`, `afterglow-mux`, `kitty`, `foot`, `ghostty`, `alacritty`, `konsole`, `tmux-kitty`, `tmux-foot` |
| `--samples` | 300 | 1 to 1000 requests in each run |
| `--repeats` | 3 | 1 to 10 runs of each terminal |
| `--size` | `1920x1080` | The size of KWin's output |

`afterglow-mux` attaches to a session of a private `aglow-mux`, as the `mux` path of the native benchmark does.
`tmux-kitty` and `tmux-foot` run the program in a private tmux server, with no status line updates.

| Field | From | To |
| --- | --- | --- |
| `key_to_program` | The Return key | The pane program read it |
| `program_to_commit` | The acknowledgment written | The commit of the terminal's window |
| `key_to_commit` | The Return key | The commit of the terminal's window, without the 50 ms wait |

A commit is the moment that the terminal gives a new frame to the compositor. It is not the time on the display.
The log adds a write to stderr for each Wayland request of the terminal, the same for each terminal.
When a program answers a key at once, as a shell's echo does, a frame for the key itself can delay the frame of the answer.
The 50 ms wait removes that delay from the measurement. The `input` workload of the native benchmark has no wait.

### Throughput and memory in other terminals

`tools/bench/terminal_compare.py` measures the output throughput and the memory of Afterglow and of other terminals in the same way.
It needs the same programs as `terminal_latency.py`, and doomfire.
Build doomfire first. The script needs `git`, network access, `make` and a C compiler in `PATH`:

```sh
tools/bench/doomfire/build.sh ~/doomfire
python3 tools/bench/terminal_compare.py build-relwithdebinfo ~/afterglow-compare --doomfire ~/doomfire/doomfire
```

`build.sh` fetches [doomfire](https://github.com/phosphor-works/doomfire) at commit `e2d693e` and builds it with `make`.
doomfire is a C port of [DOOM-fire-zig](https://github.com/const-void/DOOM-fire-zig). It needs only the C library and the math library.
With `DOOMFIRE_SECONDS`, the program draws its fire for that many seconds, writes its frame count to `DOOMFIRE_RESULT`, and ends.
doomfire is GPL-3.0-or-later, by const-void and the Phosphor Works Team.

Each terminal runs as in `terminal_latency.py`, with its default settings but the font, the font size and the scrollback limit.
These three are the same in each terminal. Each round has two sessions of each terminal:

| Session | Pane program | Measurements |
| --- | --- | --- |
| Output | `pty_workload.py sequence`: rows that fill the scrollback, then 64 MiB each of ASCII lines, SGR-colored words and Unicode words | The throughput of each kind of output. The memory idle after the start, with the scrollback full, and after the output |
| DOOM-fire | doomfire | The frames that the program wrote in 15 seconds |

The throughput of an output is its bytes over a time.
The time starts at the first byte.
It ends at the first commit of the window after the terminal answered a cursor report request that follows the output.
The memory is the PSS of the terminal's processes, from `smaps_rollup`, and their VRAM and GTT, from the DRM `fdinfo`.
The processes are the process that the runner starts and its descendants, the tmux server of a tmux variant and the `aglow-mux` daemon of `afterglow-mux`.
The pane program is not one of them.

| Option | Default | Limits |
| --- | --- | --- |
| `--doomfire` | None. Required | The program that `build.sh` makes |
| `--terminals` | All | The terminals of `terminal_latency.py` |
| `--rounds` | 3 | 1 to 10 |
| `--size` | `1920x1080` | The size of KWin's output |
| `--font`, `--font-size` | `Monaspace Neon Var`, 11 | The font of each terminal, in points |
| `--scrollback` | 100000 | 1,000 to 100,000 lines. Alacritty keeps at most 100,000. Ghostty limits its scrollback in bytes, and keeps its default |
| `--mib` | 64 | 1 to 1,024 MiB of each kind of output |
| `--doomfire-seconds` | 15 | The time of each DOOM-fire session |

## Kitty desktop protocols

Run the file-transfer and drag-and-drop tests of the service and of its clients:

```sh
ctest --test-dir build --output-on-failure -R '^(Transfer|TransferQuestion|TransferUmask|Client|Dnd|DndSource|DragTrees|RemoteTreeLinks|Answers|AglowDrop|AglowDrag|AglowOverwrite)\.'
```

`TransferQuestion.*` checks the paths that the permission dialog shows.
`TransferUmask.*` checks the mode of a received file.
The mode comes from the umask that the GUI thread had when it made the transfer service.
A later change of the umask does not change the mode.

Run the tests of the protocol library, which has these formats and the other wire formats.
The names of these tests start with `Proto.`.

```sh
ctest --test-dir build --output-on-failure -R '^Proto\.'
```

Two test suites have the name `Client`:

| Tests | Binary | What they run |
| --- | --- | --- |
| `Client.*` | `afterglow_transfer_tests` | The transfer client of the protocol library, which `aglow transfer` uses, against the service. The tests send and receive a tree with links and a delta. |
| `Proto.Client.*` | `afterglow_proto_tests` | The parts of the transfer client, and whole sessions against a terminal that the test plays. |

The `Proto.Hostile.*` tests run the client against a hostile terminal that the test plays.
Its listings try to write through links, to replace files outside the destination, and to send more data than they announce.

`Proto.WideGamutColor.*` checks the color specs of the protocol library: OKLCH and CIE LAB, with the gamut mapping of CSS Color 4.
`Proto.SettingColor.*` checks the colors of settings, themes and control calls. A hex color reads as CSS and Kitty read it, and the rest as a color spec.

The `TransferLimits.*` tests fill the descriptor limit of file transfers, which is half of the soft `RLIMIT_NOFILE`.
CTest runs them as `afterglow_transfer_descriptor_limits`, with a soft limit of 64.
That entry fails when one of the tests skips or when no test runs, because then the limit did not apply.
In other runs, they report Skipped.

CTest runs the relay tests below as `afterglow_transfer_kitten_relay` and `afterglow_transfer_aglow_relay`.
`afterglow_transfer_kitten_relay` reports Skipped when `kitten` is not installed.
With `AFTERGLOW_NATIVE_TESTS=ON` and `AFTERGLOW_BUILD_AGLOW=ON`, CTest also runs the `--kitty` test as `afterglow_transfer_kitty`.

Run interoperability tests with the installed `kitten` client:

```sh
python3 afterglow/tests/kitty_transfer_interop.py --relay build/afterglow/tests/afterglow_transfer_tests
```

Kitty 0.49.2 has a receive-side empty-file defect.
For that version, add `--allow-client-empty-file-bug` to test the remaining transfers.
The service tests check empty-file completion separately.

The same script runs `aglow` in place of `kitten`, in a pseudo-terminal that it creates:

```sh
python3 afterglow/tests/kitty_transfer_interop.py --relay build/afterglow/tests/afterglow_transfer_tests --aglow build/afterglow/aglow
```

With `--kitty`, the script runs `aglow` against Kitty itself.
Each transfer is a Kitty window in a headless nested KWin on a private session bus.
Kitty and the client share a password, so Kitty shows no permission prompt.
The script gives Kitty, KWin and the bus a temporary home directory.
Without Kitty, `kwin_wayland`, `dbus-run-session` or `XDG_RUNTIME_DIR`, the script prints a message and exits with code 77.

```sh
python3 afterglow/tests/kitty_transfer_interop.py --kitty --aglow build/afterglow/aglow
```

`AglowDrop.ReadsARemoteTreeThroughTheTerminal` runs `aglow dnd` in a pseudo-terminal and drops a directory tree on it.
The service reports the drop as remote, so `aglow dnd` reads the tree through directory handles.
`AglowDrop.WithoutAMachineIdTheFilesAreReadThroughTheTerminal` hides `/etc/machine-id` from `aglow dnd` with `unshare`.
Without `unshare` and user namespaces, it skips.
`AglowDrop.ADirectoryThatHoldsTheDropDirectoryIsRefused` drops a directory that holds the drop directory, and checks that `aglow dnd` writes nothing.
`AglowDrag.ACanceledMoveKeepsTheFiles` plays the terminal for a remote drag, and checks that only a finished move deletes the files.
The `AglowOverwrite.*` tests answer the question of `--confirm-drop-overwrite`, and let it expire.

The native window suite uses `aglow dnd` and `kitten dnd` for text drags and remote directory drags.
See [native test dependencies](#native-test-dependencies).

## Control and script command tests

Run the tests of the control socket, `afterglow ctl`, the `commands` target and `aglow run`:

```sh
ctest --test-dir build --output-on-failure -R '^(ControlSocketTest|ControlEvents|AfterglowHelpTest|CtlBinaryTest|CtlOverlayTest|CtlScreenshotTest|CommandSocketTest|RunBinaryTest|AfterglowRunWithoutAglowTest|RemoteCommandsTest|MuxCommandsLine|Proto\.RunClient|Proto\.RunInput|Proto\.RunRemote|Proto\.Socket|Proto\.Remote|Proto\.Ipc)\.|RemoteSocket|aglow_run_pty|aglow_tmux_pty'
```

| Tests | Binary | What they run |
| --- | --- | --- |
| `ControlSocketTest.*` | `afterglow_control_tests` | The `control` target: calls and errors, `overlay` and its `overlayInput` parts, and the refusals of `screenshot`. The socket lookup, stale sockets and merged events. |
| `ControlEvents.AreTheSignalsOfTheControlTarget` | `afterglow_control_tests` | The events of a session of the mux daemon are the signals of the `control` target. As a result, `afterglow ctl watch` can subscribe to each of them. |
| `AfterglowHelpTest.HelpAndVersionNeedNoDesktop` | `afterglow_command_tests` | `afterglow --help` and `--version` print without a display |
| `CtlBinaryTest.*`, `CtlOverlayTest.*` and `CtlScreenshotTest.*` | `afterglow_command_tests` | `afterglow ctl` against a socket that the test makes: usage errors, `afterglow ctl overlay` with its options and standard input, and `afterglow ctl screenshot` with a `FILE`, `-`, a pipe, a FIFO that a program reads, a socket, a terminal and a directory that takes no new file |
| `CommandSocketTest.*` | `afterglow_command_tests` | The `commands` target of the socket: the list, runs, standard input, flow control, cancel and the limits |
| `MuxCommandsLine.*` | `afterglow_command_tests` | How a window passes the lines of a client of a mux session to its Afterglow. The cases are the pane IDs of runs, the target, and the lines that it refuses. |
| `RunBinaryTest.*` | `afterglow_command_tests` | `aglow run` against a socket that the test makes. They check the exit status, the output, standard input, the pane, signals and the socket lookup. |
| `AfterglowRunWithoutAglowTest.*` | `afterglow_command_tests` | `afterglow run` in a build without `aglow`. The test checks the error and exit status 127. |
| `Proto.RunClient.*` and `Proto.RunInput.*` | `afterglow_proto_tests` | The client of `aglow run` against a server that the test plays, and the parts of standard input that it sends |
| `Proto.RunRemote.*` | `afterglow_proto_tests` | How the client of `aglow run` uses the answer of the terminal to OSC 24569, and its messages when there is no socket |
| `Proto.Socket.*` | `afterglow_proto_tests` | The socket lookup of `afterglow ctl` and `aglow run`, and the sockets of the mux daemon: their order and the name of the state socket |
| `Proto.Remote.*` | `afterglow_proto_tests` | OSC 24569, the remote directory and `aglow remote-prune` |
| `RemoteCommandsTest.*` | `afterglow_remote_tests` | The sockets of remote commands, also those that a window gives the clients of a mux session. The probe of `afterglow ssh` with a fake `ssh`, and an acceptance test with `sshd`. |
| `Proto.Ipc.*` | `afterglow_proto_tests` | The phosphor-ipc client of the protocol library |
| `Extensions.*RemoteSocket*` | `afterglow_vt_tests` | The answer of the pane to OSC 24569: the path or the reason, and the order of the answer before DA1 |
| `aglow_run_pty` and `aglow_tmux_pty` | Python scripts | The OSC 24569 query of `aglow run` in a pseudo-terminal, also in a private tmux server. See [aglow tests](#aglow-tests) |

`NativeWindow.AnOverlaysProgramGetsTheRemoteSocketOfItsHost` in the [native window suite](#native-window-tests) checks the answer to OSC 24569 in an overlay.
`NativeWindow.ScreenshotsShowThePaneItsTabAndItsWindow` checks the images of `screenshot` and its refusals in a window.

`RunBinaryTest.AfterglowRunRunsAglowRun` runs `aglow run` through `afterglow run`.
In a build without `aglow`, the `RunBinaryTest.*` tests and `RemoteCommandsTest.OpenSshForwardsAsTheDesignExpectsAndAglowRunWorksThroughIt` report Skipped.
In a build with `aglow`, `AfterglowRunWithoutAglowTest.SaysThatTheBuildHasNoAglow` reports Skipped.
The tests give `aglow run` their own `XDG_RUNTIME_DIR` and socket. They never reach the Afterglow that runs them.

The acceptance test of remote commands starts two `sshd` as you, on free ports of 127.0.0.1.
It makes host and client keys, `sshd_config` and an ssh client configuration in a temporary directory.
Every `ssh` of the test takes that configuration with `-F`, with no agent and its own known hosts.
The "remote" side is this computer, with a `HOME` and `XDG_RUNTIME_DIR` of the test.
The test checks the OpenSSH behavior that remote commands depend on, then runs `aglow run` in an `afterglow ssh` session of a pane.
It stops the `sshd` and removes the directory at the end.
When the test binary dies first, the kernel stops the `sshd`.

`RemoteCommandsTest.ARunWhoseHandlerTurnsTheSettingOffEndsWithItsSocket` turns the setting off inside the call of a run.
A socket that went away inside its own call is a use of freed memory, which a normal build does not always show.
Run the test in the `asan` preset, which has the sanitizers, to see it every time.

## MCP server tests

The tests of `afterglow mcp` have two parts:

| Tests | Binary or script | What they run |
| --- | --- | --- |
| `McpTools.*` | `afterglow_mcp_tests` | The tool list, with no daemon. Each schema passes the checks of phosphor-mcp, and the list is the same each time. Each tool sets its four hints, a tool of a pane requires the pane, and the workflow tools take names within their limits. |
| `McpParts.*` | `afterglow_mcp_tests` | The helpers of the tools, with no daemon. They cut long output, find the end of a command at a prompt, and read exit codes, session names and project splits. |
| `DaemonLink.*` | `afterglow_mcp_tests` | The connection to the daemon, over a socket pair. Each call is one line, some errors end the connection, and its queue has a limit. |
| `McpToolsRun.*`, `McpToolsSend.*`, `McpToolsWait.*` and `McpToolsClose.*` | `afterglow_mcp_tests` | The tools `run`, `send`, `wait` and `close_pane` against a fake daemon. The fake daemon answers each call as the test tells it. |
| `McpToolsProject.*` | `afterglow_mcp_tests` | The tool `open_project` against a fake daemon: a split of a pane that ended, and an open that fails. |
| `McpToolsSession.*` | `afterglow_mcp_tests` | The server loses its link to a fake daemon. It ends the session that it made, then reports the loss. |
| `afterglow_mcp_session` | `afterglow/tests/mcp_session.py` | `afterglow mcp` as an MCP client drives it, against a daemon of its own. The cases cover runs and their exit codes, waits, output limits, refusals, sessions and `--adopt`, projects, screenshots and script commands. |
| `afterglow_mcp_session_window` | `afterglow/tests/mcp_session.py` | The case `script_command_through_a_window`. It opens a window of the session in a headless KWin, on a session bus of its own, and draws on the GPU. |

Run them:

```sh
ctest --test-dir build --output-on-failure -R '^((McpTools[A-Za-z]*|McpParts|DaemonLink)\.|afterglow_mcp_session)'
```

Run one case of the runner by its name:

```sh
python3 -I afterglow/tests/mcp_session.py build/afterglow/afterglow exit_codes
```

The runner gives each server a private `XDG_RUNTIME_DIR`, `XDG_STATE_HOME`, `XDG_CONFIG_HOME` and `HOME` under `/tmp`.
A server gets only the variables of an allow list.
As a result, no server reaches your mux daemon, your Afterglow, your session bus or your shell files.
The servers of a case share one daemon, which the first server of the case starts.
The daemon ends with the last session of the case, so each case starts with no session.

| Requirement | Without it |
| --- | --- |
| Bash | The run fails |
| Zsh | The `zsh_paste` case skips |
| Fish | The `fish_holds_an_incomplete_command` case skips |
| gdb | The `gdb_prompt` case skips |
| `kwin_wayland` and `dbus-run-session` | The `script_command_through_a_window` case skips |
| A Vulkan device | The `script_command_through_a_window` case skips |

The runner prints `PASS`, `SKIP` or `FAIL` for each case, with the reason of a skip or a failure.
Without a case name, the runner runs each case except `script_command_through_a_window`.

| Exit status | Meaning |
| --- | --- |
| 0 | Each case that ran passed, or some passed and the others skipped |
| 1 | A case failed |
| 2 | The command line has no arguments, or names a case that does not exist. The runner does not check the path of the binary. |
| 77 | Each case that ran skipped. CTest reports `afterglow_mcp_session_window` as Skipped. |

At the end, and after a failure, the runner ends each server, session, window and daemon that it started.

Do not register an `afterglow mcp` from `build/` with an MCP client.
It starts an `aglow-mux` from `build/`, and the next build breaks that daemon.

## Mux daemon tests

Run the tests of the [mux daemon](MUX.md), of `afterglow mux` and of the server side of its protocol:

```sh
ctest --test-dir build --output-on-failure -j4 -R '^((Proto\.(IpcServer|Socket|DecodeRecord|DecodeProcess)|Mux|MuxClient|MuxCommandTest|StateSync|Image)\.|PaneLaunch\.ASessionsPaneReadsTheSessionsEnvironment$|ConfigTest\.ReadsTheVariablesThatASessionUpdates$|ProjectStore\.(TheSessionOfAProjectIsTrueOrFalse|TheFirstPaneIsTheFirstLeafOfTheFirstTab|ThePanesComeInTheOrderOfTheLayout)$|ShellIntegration\.ReadsTheInheritedEnvironmentWhenGiven$|SplitTree\.PreorderGoesBothWays$)'
```

| Tests | Binary | What they run |
| --- | --- | --- |
| `Proto.IpcServer.*` | `afterglow_proto_tests` | The server side of the phosphor-ipc wire format that `aglow-mux` uses: requests, errors, the listener and long lines |
| `Proto.Socket.*` | `afterglow_proto_tests` | The socket lookup of `afterglow ctl` and `aglow run`, and the sockets of the mux daemon: their order and the name of the state socket |
| `Mux.MuxProtocol.*` | `afterglow_mux_tests` | The values of the calls of `aglow-mux`, and session names. The keys and fields that belong to the protocol version. The bytes of the attach stream, of each host call and of the relay frames that pass a client to a window. The frames and calls that its decoders refuse. |
| `Mux.MuxLayout.*` | `afterglow_mux_tests` | The tabs and splits of a session (`mux/protocol/MuxLayout.cpp`). A layout goes to text and back. The reader refuses what is not a layout, more than 256 panes and titles longer than 1,024 bytes. An error names its cause, and shows a key from the wire safely. The largest layout fits one frame of the attach stream. A tree of 256 panes needs no deep JSON. A closed pane gives its place to the other side of its split, and a tab without panes goes. The daemon's reconcile drops the panes that went, adds the new ones and moves the current tab as a close does. The daemon's own edits for `afterglow ctl --session`. A split puts the new pane on its side with the focus. A new tab goes after the tab of its pane and shows. A focus shows the tab of its pane. The panes keep their titles and commands. |
| `Mux.MuxDaemon.*` | `afterglow_mux_tests` | `aglow-mux` with a runtime directory and a state directory of its own. The cases are sessions, the environment of a pane, the answers to queries, the refused control calls, and when the daemon exits. The daemon sets the `AFTERGLOW_` variables over those of the client. A session that panes moved to has the terminal values of their first session. |
| `Mux.MuxAttach.*` | `afterglow_mux_tests` | A window of a session, played without Qt. The cases are listed below the table. |
| `Mux.MuxControl.*` | `afterglow_mux_tests` | The control target of the daemon for `afterglow ctl --session`. A call needs a selected session. Without a window, the daemon answers the calls on panes, text and layout with its own pane IDs, and refuses what only a window does. With a window, the window places the new panes and answers its calls. Overlays and screenshots go to the window with their client, and a screenshot needs read access. `watch` gets the events of a session, merged, and ends with the session or with `Control.enabled` off. The session follows the settings of its window. `afterglow ssh` in a session pane gets a socket of the daemon, unless remote commands are off. A move beside a pane of another session joins that session, with or without a window. |
| `Mux.MuxImageDecoder.*` | `afterglow_mux_tests` | The image decoder of `aglow-mux`. It decodes the pixels of a PNG with alpha, a JPEG, a WebP and a BMP. It decodes the first frame of a GIF and of a WebP animation. It refuses a format other than PNG for Kitty graphics and formats that it does not read. It refuses a cut PNG, Apple's CgBI PNG, a side of 10,001 pixels and more than 320 MiB of pixels. A side of 10,000 pixels decodes. A server that is missing does not start again for a minute, and neither do two in a row that end before they answer. A server that ended after it answered starts again, and so does a server killed before its first image. One that did not answer by its deadline starts again too. A decode ends at its deadline, and when its pane closes, also while it waits for another pane's decode. A pane that closes while its request waits leaves the same server to the other panes, and the process of its image ends. A decoding process has no new privileges, the filter of its system calls and limits on its memory, its CPU time and its core file. Four panes decode at once. The server runs only as the child of its daemon. |
| `Mux.MuxPane.*` | `afterglow_mux_tests` | A pane of `aglow-mux` while its program's image decodes. The daemon's calls return at once, and a resize that waited reaches the next frame, for which the pane wakes the daemon. A change of visibility waits for the decode. Input waits in the pane behind a resize and a clear, and reaches the program after them. The pane keeps no more input than half of the PTY's queue, with what the PTY still holds. A pane that closes ends its decode at once. The tests stop the decoder's server (SIGSTOP) to make a decode wait. They skip when the kernel does not list the children of a process. |
| `Mux.MuxStart.*` | `afterglow_mux_tests` | The start of the daemon through a systemd user manager, with a fake manager that runs no systemd program. A manager that does not answer starts no second daemon. A daemon that another command started answers. |
| `Mux.MuxProxy.*` and `Mux.MuxConnect.*` | `afterglow_mux_tests` | `aglow-mux proxy` against a fake daemon: what it holds for a daemon that does not read, the end of either side, and a client that stops reading. The proxy commands of a connection to another host: their error output, their sign-in wait, and the next candidate. |
| `Image.ImageDecode.*` | `afterglow_image_tests` | The image decoders of `libs/afterglow-image` in the test process. PNG of each kind: RGBA, RGB, gray and gray with alpha, 2 bits, 16 bits, a palette, transparency, interlace and a gAMA chunk. JPEG: color, gray, progressive, Adobe CMYK, warnings, a fatal error after a warning, 12 bits, the scan limit and a side past the limit. WebP: lossless, lossy, with alpha, and animated, with the frames before damage and the end of a long animation. GIF: the frames and delays of an animation, the transparent canvas, the blocks, the disposal of a frame and the cut files. APNG: each frame on its canvas, the disposal of frames, a frame that is not valid, and the default image. BMP of each depth and header, and with run-length encoding. TIFF of each kind, depth, sample order and alpha. netPBM of each kind. Color: an ICC profile and a cICP chunk convert to sRGB. The color chunks of a PNG apply by their order of precedence. The conversion keeps alpha in each frame. The format from the signature, the size from each header, and the files that they refuse. |
| `Proto.DecodeRecord.*` | `afterglow_proto_tests` | The records that a decoding process writes to `aglow` and `aglow-mux`. Frames and text come through in order. A wait for a record ends at its deadline, at its cancel and at a stop. |
| `Proto.DecodeProcess.*` | `afterglow_proto_tests` | The start of a decoding process. The process holds only its input, its output and `/dev/null`. Other processes of the user cannot trace it or read its memory. |
| `StateSync.*` | `afterglow_vt_tests` | The state codec of the mux (`afterglow.state.v1`). A replica terminal that gets only its frames must equal the terminal that parsed the output. The cases are listed below the table. |
| `MuxCommandTest.*` | `afterglow_mux_command_tests` | The commands of `afterglow mux`. The cases are listed below the table. |
| `MuxClient.*` | `afterglow_mux_client_tests` | The link of a window to a session (`MuxClient`), with panes and no window, against a daemon of its own. A window shows more panes than the 64 channels of a stream by default. Panes that exit or close free their channels. The jobs of many panes come in one call. A window that loses its session hears it of each pane, not as the exit of its program. A read of a pane that the window does not show gives its current text. A pane that the window binds while you cannot see it, then shows, gets the size of the window with the screens that come. The daemon holds no screens of a pane that you could see from the start, so a read of it asks the daemon for nothing. A pane that shows again asks for its screens and does not wait for them. Each pane hears of the answer to its own request. |
| `PaneLaunch.ASessionsPaneReadsTheSessionsEnvironment` | `afterglow_pane_tests` | A new pane of a session's window reads `TERMINFO_DIRS` from the environment of the session, not from the environment of Afterglow |
| `ShellIntegration.ReadsTheInheritedEnvironmentWhenGiven` | `afterglow_shell_tests` | Shell integration of a session pane reads `SHELL`, `ZDOTDIR` and `AFTERGLOW_SHELL_INTEGRATION` from the environment of the session |
| `SplitTree.PreorderGoesBothWays` | `afterglow_app_tests` | The split tree of a tab goes to the preorder list of a session layout and back |
| `ConfigTest.ReadsTheVariablesThatASessionUpdates` | `afterglow_config_tests` | The variables of `Mux.updateEnvironment`: the default names, or the names of the user without those that are not variable names or that Afterglow keeps |
| `ProjectStore.TheSessionOfAProjectIsTrueOrFalse` | `afterglow_app_tests` | The `session` key of a project is true or false, and false when it is not there |
| `ProjectStore.TheFirstPaneIsTheFirstLeafOfTheFirstTab` and `ProjectStore.ThePanesComeInTheOrderOfTheLayout` | `afterglow_app_tests` | The panes of a project in the order of its layout, in which a session starts them before its window shows them |

The `StateSync.*` tests cover these cases:

- Text, styles, links, wide and combined characters, and the long text of a sizing block, also after a resize flattens it
- Scrolling in small frames, a replica that starts late, a replica that keeps less history, and a view scrolled back into the history
- The alternate screen, a resize, cleared and dropped history, and 60 runs of random output
- A history row larger than a frame still goes, and a screen larger than a frame goes in several frames
- Rows that a frame left out go first in the next frame
- The link definitions of history rows count in the size of a frame
- A damaged frame and a link without a URI, which the reader refuses without a crash
- After a refused frame, the reader takes the first frame of a writer that starts over
- Each synchronized update, with its own count
- The marks and regions of shell integration (OSC 133): the last output, the text of each region, and whether the prompt takes clicks
- The same marks and regions after they scroll into the history
- Program status and the shell contexts, with one call to the replica's host for each frame that changes them
- Extra cursors and their colors
- Region scrolls: the replica's host hears of each, with the screen that scrolled. A new replica gets none.
- Two scrolls of one region in one direction, one right after the other, come as one
- Exactly 256 region scrolls in one frame all go.
- Past 256, the rows from the top of the highest region that scrolled to the bottom of the lowest leave their region. The history stays.
- A scroll within margins, an iTerm2 remote host, an exit code of two varint bytes, and a mark one past the last column
- While the history comes over many frames, each row of the replica has the writer's id
- A new layout of the writer, also at the same size, numbers the replica's rows anew. A change of height keeps them.
- Rows of many links: no frame passes its budget by more than the bytes of one row
- A writer for a replica with less history sends no older rows
- Images of both screens with their placements: a relative placement, a virtual placement, a Sixel, and a deleted image with its placements
- An image larger than a frame comes in parts and shows only once all of it came. An image of a lower id waits for it. An image deleted before all of it came lets the next one come.
- An animation runs on the replica's clock: output and a new frame keep its step. A command that stops it, jumps to a frame or plays it again reaches the replica. This is also true when the command changes no value of the writer's store.
- A deleted frame keeps the frame that shows, and a new image under an id starts its animation over
- An image that a program sends again faster than its pixels go still shows, and the replica keeps only the frames of the last version
- Many images, a command to each of them, and the frames that go when they go, all in state frames within the budget and one item more
- A transfer that ends drops the frame that the replica builds, also one that another image still holds
- A clear that replaces an image ends its transfer
- An image that a frame deletion completes shows at once, and the version with the deleted frame never replaces it, also after a new frame
- A version that shows gives its place to the store's image once that image is whole, and the replica keeps only the frames of that image
- A frame deletion that leaves an image whole while its transfer runs ends that transfer at once
- The frames that only a version that showed held go with its record, also when nothing else waits
- A reader takes a writer that starts over: the images of the old writer go
- Bad image sections, each to a reader of its own, which refuses them
- The random runs place, animate and delete images and sixels too, also images larger than a state frame, between state frames
- The prompt redraw after a resize (OSC 133 `redraw=1`)
- Shell mark, program status, shell context, extra cursor and region scroll sections with bad values, which the reader refuses
- A frame that fails after its status and contexts tells the replica's host nothing, and bad modes leave the modes and the screen
- The reader tells a frame of output from one of history that catches up
- When the screen scrolls, a frame carries only the new rows. The replica moves its rows up, and the rows that leave its screen become its history rows. A row that changed before it left the screen comes as a history row.
- A region with margins that scrolls up or down, and lines that are inserted and deleted in it: the replica copies the rows that it has, and nothing goes into the history
- The alternate screen scrolls its rows the same way, and the primary screen keeps its rows
- After a reflow on a resize, and after a window attaches again, the rows that scroll do not go again
- Moves of rows and copies of rows with bad values, which the reader refuses
- The rows of either screen that wait for a later frame count as rows that wait, and history and image pixels do not
- A reload of the window changes only the view options of the replica. These are word separators, bidirectional layout, bold as bright, minimum contrast, the width of ambiguous characters and the length of the history. The colors, the cursor and the images stay those of the writer.
- A held frame brings the title, the directory, the status and the marks. The screens, the history, the images and the region scrolls wait for the next update, which matches the terminal.
- A held frame frees the pixels of an image that the program deleted while they went
- A held frame changes the replica's text count (`contentGeneration`) when the writer's text changed, and a title alone does not. The rows still wait.
- A mark of the text is reached while the program writes more rows than the frames carry. The replica then has every row of the mark. A new mark waits for the rows that came since, and a reset forgets the mark.
- The random runs hold some frames, as for a pane that you cannot see, and mark the text, as a read does. When a mark is reached, the replica has its history rows and the rows that were visible at the mark. A resize in a run of held frames comes with the next update.

The `Mux.MuxAttach.*` tests cover these cases:

- The attach call and its keys, and the window's stream on the connection of the call. The connect wait, after which the session is free.
- The screen, the input, the size of the window, and the channel of a pane
- Reset and Clear, which change the terminal of the session
- A takeover, a detach, also one before the window connects, and a window that leaves
- The last output of a program that exits, before its exit, and a kill
- A window that reads slowly: fewer frames, and no lost output
- Input that a full PTY refuses: it waits and arrives whole, and a Kill goes past it
- A stream that comes together with the attach call, which the daemon refuses, and other calls that it refuses
- The calls of the pane's terminal to its host reach the window: a bell, an OSC 52 write and a file transfer, in their order
- With a window, the daemon writes no refusal of a file transfer or a drag and drop query to the program
- File transfer commands that fill the queue of a window that reads no events hold the program: none is lost, and they come in their order
- A frame that waits for a decode holds the calls of the pane behind it: a bell comes after the frame with its text
- A clipboard read waits for the window's answer, and the daemon gives none
- The answer to a query (DA1) comes after the drag and drop query before it
- A request larger than the window's `eventQueue` goes in parts when nothing else waits, and the requests after it follow it
- A request that does not fit the queue gets the answer of a session that no window shows, once
- A request that waits when the window detaches, in the queue of the session or of the pane, gets that answer once
- A request whose first part went goes whole when the session ends
- An `eventQueue` or a `history` out of range, and an unknown option of the attach call, are refused
- A window that keeps no history gets no history rows, and a window with the default gets them
- The window says whether you can see the pane, and mode 2033 reports each change
- When the window detaches, the program hears that you cannot see the pane. The next window, and a window that takes the session over, report whether you can see it.
- The `paneDirectory` call: the directory of the shell, a directory that was removed, then the program in the foreground, and the calls that the daemon refuses
- The frames carry the region scrolls since the frame before, and the first frame of a window carries none of a time when no window showed the pane
- A PNG (Kitty graphics `f=100`), an iTerm2 JPEG and an iTerm2 WebP from the session's shell reach the window with their pixels
- A JPEG sent with `f=100` does not reach the window
- An image that the program prints while no window shows the session reaches the next window
- The first event is the layout of the session, before its panes
- The layout that a window sends is the layout of the next window. The daemon keeps each pane of the session in it once.
- A layout that is not valid, and a message on the wrong channel, end the stream of the window. The session keeps running.
- A new pane has the environment of the session and the changes of its launch, at the size that the window asked for. The window gets it without output of its program.
- Closing a pane ends its program, and closing the last pane ends the session
- A pane that exits while a window shows the session leaves the other panes, and the last one ends the session
- A pane that exits while no window shows the session leaves the layout. A pane that starts then is a new tab of the next window.
- The next window gets no pane that closed or moved to a new session
- Panes that move to a new session run on there with their layout, and the daemon refuses bad calls to move them
- A request that waits when its pane moves to a new session gets the answer of a session that no window shows
- A session starts no more than 256 panes. A window whose stream takes fewer channels gets as many panes as it takes, and the others wait.
- While no window shows a session, its panes keep a bell, a flash and their newest notifications, and the next window gets them, marked missed. The session keeps no clipboard write.
- The next window gets, in their order, the calls that a closed window did not get. A close of an OSC 99 notification still takes the notification away
- A pane joins another session with its program running, and the daemon refuses bad calls to move it there. A session of 256 panes takes no more.
- A pane that left a window goes back into it only after that window let it go
- A pane whose program reads nothing does not stop the input of the other panes
- A window changes no pane of another session. Only the window that shows a session changes its panes: a call names that window by the serial of its attach answer.
- `newPane`, `paneJob` and `paneSession` refuse bad calls
- A pane that the window does not show gets no screens while it floods, but its title, its bell, its report and its exit. A refresh brings its current screen and history, and the window shows it again on Visible.
- What the window says about which panes you can see, and its reads of the text of a pane, go past input that waits for a full PTY. Each read gets its answer.
- A pane that links only when a channel is free starts as the window said: it gets no screens while you cannot see it
- A read of a pane whose program floods it gets its answer, with the screen of the time of the read or newer
- Each read gets its answer, also when more answers wait than the events channel and the queue of `Mux.eventQueue` take
- The layout that a window sends before it hears of a takeover is the layout of the window that took the session, while that window has no layout yet
- A detach right after the window closed the last pane ends the session
- A clear that waits behind input for a full PTY reaches the terminal when the window detaches

The `MuxCommandTest.*` tests cover these cases, with the daemon that `afterglow mux new` starts in a session of its own:

- `afterglow mux new`, `ls` and `kill`
- The usage errors of every command, and `detach` without a daemon
- The refusals of `attach` and `new` without a Wayland display, and of `new` with another `QT_QPA_PLATFORM`
- The start errors of the daemon, a socket that another daemon holds, and a daemon of another protocol version
- A start of the daemon while `afterglow mux` inherited `SIGCHLD` as ignored
- The largest and smallest values of the settings that a session takes
- `afterglow mux detach` of a named session, and in a session pane. A name goes before the pane, and a pane ID without `AFTERGLOW_SESSION` is no session pane.
- `afterglow mux detach` in a pane that moved to another session finds the session that holds the pane now
- `--ssh` through a fake ssh that runs `aglow-mux proxy` here: `ls`, `detach` and `kill` of the sessions of another host, and no daemon there
- A new session of another host has the environment of that host, with the variables of the terminal over it
- A host without `aglow-mux` gives a message that says so
- `aglow-mux proxy` carries one connection to the daemon, and starts it with `--start`
- `afterglow ctl --session` acts on a session that no window shows, with the pane IDs of the daemon. So does `afterglow ctl` in a pane of the session.
- `afterglow ctl --session NAME watch` prints the events of a session that no window shows
- A session that no window shows has the cell size of the font of the settings. It answers a query of the cell size (CSI 16 t) and places Sixel and iTerm2 images.

These tests in the [native window suite](#native-window-tests) show a session in a real window, with a daemon of the test:

| Test | Function |
| --- | --- |
| `NativeWindow.AMuxSessionShowsInAWindowAndEndsWithIt` | The screen, typed input, the size of the window, and the kill of `Mux.onClose` |
| `NativeWindow.AMuxSessionWhoseProgramExitsClosesItsPane` | The last output and the exit status of the program |
| `NativeWindow.AWindowThatLosesItsSessionLeavesItRunning` | A detach and a takeover close the window and kill nothing, also with `Mux.onClose` kill |
| `NativeWindow.AMuxSessionCanOutliveItsWindow` | `Mux.onClose` detach |
| `NativeWindow.AMuxSessionsBellsUserVarsAndClipboardWritesReachTheWindow` | A bell, a user variable and an OSC 52 write of the session's shell reach the window and its clipboard |
| `NativeWindow.AMuxSessionsImageShowsInTheWindow` | A PNG that the session's shell prints with Kitty graphics, which the daemon decodes, shows in a screenshot of the pane at its own size |
| `NativeWindow.AMuxSessionsAnimationRunsInTheWindow` | An animated image of a session's program runs on the window's clock without output, and stops on the frame that shows for the program's command. It does not move while its tab is hidden behind another tab, and runs again once that tab shows. |
| `NativeWindow.AMuxSessionsMarksStatusAndDirectoryReachTheWindow` | The last output in the pager, and the regions of shell integration. The status of a program, with the `Pane::statusChanged` signal. A shell context. A new tab starts in the directory that the daemon gets from the system, because the shell reports none. |
| `NativeWindow.ASessionPaneTellsItsProgramWhetherItCanBeSeen` | Mode 2033 reports at the attach, when another tab shows, and when the pane shows again |
| `NativeWindow.AnAttachShowsTheSessionsStateAndNotifiesNothingOld` | A window that attaches gets the history, the last output and the prompts of the session. It shows no notification for a status from before the attach. |
| `NativeWindow.ASelectionInASessionPaneFollowsTheScrollsOfItsProgram` | A selection moves with its text when the program deletes a line, and goes when a region scroll pushes it out. The extra cursors of the program show. |
| `NativeWindow.AMuxSessionsReadsAndCommandsReachTheWindowAndBack` | An OSC 52 read gets the clipboard after the prompt. The commands of shell integration come in order, with the time that the daemon measured. |
| `NativeWindow.AProtocolWaitOfASessionPaneReadsItsStream` | The answer wait of a drag reads the session's stream, and ends when the command comes |
| `NativeWindow.ALaunchOfASessionPassesItsEventQueue` | A launch of a session passes `Mux.eventQueue` of the configuration to the daemon, in bytes |
| `NativeWindow.AReadOfASessionThatOutlivesItsWindowGetsTheDenial` | A clipboard read that waits for its prompt gets the denial when the window closes and the session keeps running |
| `NativeWindow.MuxOnCloseAppliesLiveToAnOpenSessionsWindow` | A change of `Mux.onClose` to `detach` applies to an open window of a session |
| `NativeWindow.ALaunchOfASessionThatThisProcessShowsOpensNoOtherWindow` | A launch of a session that a window shows brings that window to the front with its tab and its focus. No other window opens. A launch of an unknown session fails with the reason. |
| `NativeWindow.ASessionsTabsAndSplitsComeBackWithTheNextWindow` | New tabs and splits run under the daemon. The next window shows the same tabs, splits, ratios, titles, focus, zoom and programs. |
| `NativeWindow.ClosingAPaneOfASessionsWindowEndsOnlyItsProgram` | Closing a pane or a tab asks about its programs, which the daemon names, and ends only those programs. The close of the window ends the session (`Mux.onClose` kill). |
| `NativeWindow.AnExitInASessionsWindowClosesOnlyThatPane` | A program that exits closes its pane, with its status. The window and the other pane stay. |
| `NativeWindow.ATabDetachedFromASessionsWindowBecomesANewSession` | A tab or a pane leaves the window by a drag, a key or the menu. It goes to a new session in a new window. Its programs run on. Moves into and out of the window are refused. |
| `NativeWindow.APaneOfASessionsWindowStartsInTheSessionsEnvironment` | A new pane starts in the environment of the session, at the size that the window shows it at |
| `NativeWindow.AQuitLeavesTheSessionsOfItsWindowsRunning` | A quit keeps the sessions running with `Mux.onClose` kill, and asks nothing about their programs. A quit that a window stops keeps `Mux.onClose`. |
| `NativeWindow.ASessionKeepsTheTabOrderAndTheMovedPanesOfItsWindow` | The window sends its layout after a change of the tab order and a move of a pane to its own tab. A detach by the daemon keeps them for the next window. |
| `NativeWindow.ALargeInputReachesTheProgramOfASessionWhole` | Input larger than a frame goes in parts, in order |
| `NativeWindow.AglowRunInASessionPaneRunsTheCommandsOfItsWindow` | `aglow run` in a session pane runs a command of the window's scripts on the window's pane. The command gets its arguments and input, and gives its exit status and 6 MiB of output, also under `setsid -w`. A detach while a command runs ends it with the reason. A session that no window shows refuses the command. The test makes the socket of the test process listen in a directory of its own, and closes it at the end. |
| `NativeWindow.AglowRunInASessionOfAnotherHostGetsOnlyRemoteCommands` | `aglow run` runs in a pane of a session of another host, through a fake ssh. It runs a command that a script marks remote, with the host as `ev.remote.host`. A command that is not marked remote fails with status 2. |
| `NativeWindow.AProjectOpensIntoASessionAndAgainIntoTheSameOne` | A project with `"session": true` opens into a session of the test's daemon with its tabs, splits and commands. The open answers after the daemon starts, and a second open meanwhile gets the same window. The window saves the project again with `"session": true`. After its window closed, the project shows the same session, whose new window saves the same commands and titles. `--no-session` opens it into a window. |
| `NativeWindow.ASplitFromAfterglowCtlDoesNotShowItsWindow` | A split from `afterglow ctl` or a script shows the tab of its pane and gives the new pane the focus. It does not show a hidden window. |
| `NativeWindow.AWindowShowsASessionOfAnotherHost` | A window shows a session of another host through a fake ssh. A new tab starts there through another proxy call. |
| `NativeWindow.ASessionFollowsTheSettingsOfItsWindow` | A change of `Colors.background` reaches the terminal of the daemon, which answers OSC 11 with it, and its frames bring it to the pane |
| `NativeWindow.ASessionTakesTheVariablesOfTheAfterglowThatShowsIt` | A pane that starts after the window attached has the value of a `Mux.updateEnvironment` variable from the Afterglow of the window |
| `NativeWindow.ASessionsWindowRunsOverlaysAndTakesScreenshotsForCtl` | `afterglow ctl --session overlay` and `screenshot` while a window shows the session. The window runs the overlay over the session pane with the input of the client, and takes the picture. The overlay of a client that goes closes. |
| `NativeWindow.ASessionOfAnotherHostRunsNoProgramHere` | The window of a session of another host refuses `overlay`, `overlayInput` and `newWindow` with a command. It refuses a script command that a script does not mark remote. |
| `NativeWindow.CtlForASessionReachesItsWindow` | `afterglow ctl --session` while a window shows the session. The window places the panes that the daemon starts, and answers what only a window can do, such as a title. |
| `NativeWindow.RemoteSocketsOpenOnlyForTheProcessesOfTheirPane` | The window tells the processes of a pane by their terminal session, and refuses `openRemoteSocket` from a process of no pane |
| `NativeWindow.AnSshSessionInASessionPaneRunsRemoteCommandsThroughTheDaemon` | `afterglow ssh` runs in a session pane, with a fake ssh whose forward is a link. The daemon keeps the socket and answers the query of `aglow run`. The remote command of `aglow run` runs in the window. At the end the daemon cancels the forward. |
| `NativeWindow.APaneJoinsTheSessionOfAnotherWindow` | A pane of one session window moves beside a pane of another session window, with the same program and its title. Its last pane moves as a new tab, and its first session ends. A local window takes no session pane and gives none. |
| `NativeWindow.APaneThatJoinsAnotherSessionComesStraightBack` | A pane moves to another session window and back at once. A move that comes too soon is refused, then the pane comes back, and both windows keep their sessions. |
| `NativeWindow.AWindowShowsTheNotificationsOfItsDetachedSession` | The window that attaches shows the notifications of a detached session, also for the pane that has the focus, within `Notifications.rateLimit`. |

Not every test starts a daemon. A test that starts one gives it an `XDG_RUNTIME_DIR`, an `XDG_STATE_HOME` and a `HOME` of the test.
The `Mux.*` tests, the `MuxClient.*` tests and the native tests above do this with `mux/tests/TestDaemon.h`.
The `MuxCommandTest.*` tests do it in their `SetUp`.
A native test that shows a session also gives the window the sockets of its daemon. A launch with `--mux-attach` uses the sockets of the environment, so a test of it must set these directories first.
As a result, a test daemon never reaches the mux daemon of the user, and never starts in a systemd user unit.
The tests get the name of the state socket from `AfterglowProto::muxStateSocketName`, which the daemon uses too (see [sockets](MUX.md#sockets)).
At its end, each `MuxCommandTest.*` test kills the processes that have its `XDG_RUNTIME_DIR`.
Some `MuxCommandTest.*` tests put an `afterglow` with a script as its daemon in `build/afterglow/muxcommand-PID-*`.
The test removes the directory at its end. When a timeout kills the test first, the next `MuxCommandTest.*` test removes it.
Some of the tests need `python3`. Without it, they report Skipped.
`Mux.MuxPane.*` and some `Mux.MuxImageDecoder.*` tests need a kernel that lists the children of a process (`/proc/PID/task/TID/children`). Without it, they report Skipped. On FreeBSD, they read the process table instead.

On FreeBSD, some tests report Skipped, each with its reason:

| Tests | Reason |
| --- | --- |
| A connection over the backlog of a socket waits (`Ipc`, `RunClient`) | FreeBSD refuses the connection at once |
| A pipe of a set size (`Client`, `RunClient`) | FreeBSD has no `F_SETPIPE_SZ` |
| The process facts in `/proc` (`Pty`, `IpcServer`) | FreeBSD has no `/proc` with these files |
| Output that waits in a paused pane when its program exits (`Pty`) | FreeBSD drops the output that the master did not read about a second after the last close of the terminal |
| The directory of another process (`Pty`, `MuxAttach`, `MuxControl`, `MuxPane`) | Only with `security.bsd.unprivileged_proc_debug=0`, which refuses it to the user |
| A hard link in the temporary directory (`Client`, `Hostile`) | Only with `security.bsd.hardlink_check_gid=1`, which refuses a link to a file of a group that the user is not in |
Some image tests write a script to the temporary directory and run it. When that directory does not run programs (`noexec`), they report Skipped.
`Mux.MuxDaemon.*` also skips its test of open files when the hard limit of open files is 256 or less.
The image tests fail on a kernel without seccomp filters, and on a processor that the filter does not know. The daemon does not decode images there (see [MUX.md](MUX.md)).
With `-j4`, the tests take about 15 seconds. `Mux.MuxDaemon.ADaemonThatNobodyReachesEnds` waits out the start wait of the daemon, which is 10 seconds.
Without `-j`, the tests take about 50 seconds.

## Shell completion tests

CTest runs `afterglow/tests/completion_test.py` as `afterglow_shell_completion`.
It checks the completions of `afterglow` and `aglow` in `data/completions` for Bash, Zsh and Fish.
The test uses stub programs in place of `afterglow` and `aglow`, so no real Afterglow runs.
It checks Bash without the `bash-completion` package.
When that package is installed, it also checks Bash with the package.
A shell that is not installed is left out. Without Bash, Zsh and Fish, the test reports Skipped.
It needs Python 3.

## aglow tests

A build with `AFTERGLOW_BUILD_AGLOW=ON` adds these tests to CTest:

| Test | Function | Requirement |
| --- | --- | --- |
| `aglow_version` | Checks the output of `aglow --version` | None |
| `afterglow_runs_aglow`, `afterglow_passes_aglow_arguments`, `afterglow_passes_aglow_status` | Run `aglow` through `afterglow icat` and `afterglow transfer`, and check its usage text and exit status | None |
| `afterglow_without_aglow` | Runs a copy of `afterglow` that has no `aglow` next to it, and checks the error and status 127 | None |
| `afterglow_aglow_not_executable` | Runs a copy of `afterglow` next to an `aglow` that it cannot execute, and checks the error and status 126 | None |
| `aglow_run_usage`, `afterglow_runs_aglow_run` | Check the usage of `aglow run`, and of `afterglow run`, which runs it | None |
| `aglow_no_command`, `aglow_unknown_command`, `aglow_help_unknown_command` | Run `aglow` with no command, an unknown command and `help` of an unknown command, and check the usage text and exit status 2 | None |
| `aglow_remote_prune_help`, `aglow_remote_prune_usage`, `aglow_remote_prune_missing` | Check `aglow remote-prune --help` (status 0), `aglow remote-prune` with no directory (status 2) and a directory that does not exist (status 1) | None |
| `Aglow.*` | The input parser and the command line of `aglow`, in `aglow_tests` | GTest |
| `afterglow_transfer_aglow_relay` | Runs `aglow transfer` in a pseudo-terminal against the file-transfer service, also with `--confirm-paths` answered with y and n | Python 3 |
| `afterglow_transfer_kitty` | Runs `aglow transfer` against Kitty | Python 3, `AFTERGLOW_NATIVE_TESTS`, Kitty and the native test dependencies |
| `aglow_static` | Checks that `readelf -d` lists no shared library for `aglow` | `readelf`, and a static `aglow` |
| `aglow_only_build` | Configures `aglow` alone (`AFTERGLOW_AGLOW_ONLY` without `AFTERGLOW_BUILD_MUX`), with `find_package(Qt6)` disabled and no Phosphor directory, and checks that the configuration reads neither. Then configures `aglow` and `aglow-mux` alone with `find_package(Qt6)` disabled and the PlasmaZones checkout of the build. Configures them once more with their tests, without building the tests. Builds them and installs them into the build directory. Checks that the installation holds only the two programs, the private libraries of `aglow-mux`, the completions of `aglow` and the license notices. Checks that the installed programs run. Uses the compilers, the build type and the flags of the build, also the flags of each build type. Has the label `slow` | A full build, and the source archives of `cmake/AfterglowDependencies.cmake` or a network connection |
| `aglow_clipboard_pty` | Plays a terminal for `aglow clipboard` in a pseudo-terminal | Python 3.9 or later |
| `aglow_run_pty` | Plays a terminal and a terminal socket for the OSC 24569 query of `aglow run`. Checks when `aglow run` does not ask, the modes of the terminal after signals and `Ctrl+C`, and what `aglow remote-prune` removes | Python 3.9 or later |
| `aglow_tmux_pty` | Runs `aglow icat` and `aglow run` in a private tmux server (`tmux -L`, its own configuration and socket directory) in a pseudo-terminal, with `allow-passthrough` on and off. Also gives `aglow icat` a `tmux` that never answers: `aglow icat` stops waiting after `--detection-timeout`, says so, and shows the image | Python 3.9 or later and tmux 3.3 or later. With no tmux, or a tmux older than 3.3, it reports Skipped |
| `aglow_clipboard_cases` | Checks the arguments that `aglow clipboard` refuses, a new output file, and the timeout of an OSC 52 read. Checks the PNG that it makes of another image on the clipboard. It takes the lossless image first, keeps its alpha, and takes the first frame of an animation. An image that does not decode gives a message and no file | Python 3.9 or later, and a kernel that shows a process that waits in `open()` |
| `aglow_icat_decode` | Sends crafted images to `aglow icat` and checks the pixels and keys that it sends, or its error. The images are PNG, APNG, JPEG, GIF, WebP, BMP, TIFF and netPBM files, also animations and damaged files. The cases include delays, `--loop 0`, a side of 10,001 pixels, ICC profiles and the orientation of JPEG, PNG, WebP and TIFF images. They also include `file` URIs, a FIFO and a closed output. A signal ends a decode that does not end, and its decoder process, which runs under the filter of its system calls | Python 3.9 or later, and a user that cannot read a directory of mode 0 |
| `aglow_icat_external` | Runs `aglow icat` with ImageMagick for the formats that it does not read, and with `curl` for URLs from a local HTTP server. Also uses a fake `magick` that cannot run. `aglow` and `magick` run with a private `HOME`, so that no ImageMagick configuration of the user reaches them | Python 3.9 or later. Without `magick` or `curl`, or when `magick` cannot write a format, it reports Skipped after the other cases |
| `aglow_icat_render` | Draws the output of `aglow icat` with `afterglow_renderpng` | Python 3.9 or later, `AFTERGLOW_BUILD_TOOLS`, a Wayland display and a Vulkan device |

Without `readelf`, the configuration prints a message and leaves out `aglow_static`.
`aglow_only_build` compiles zlib-ng, xxHash, the image codecs, `afterglow-vt`, `afterglow-pty`, phosphor-channel and `mux/` again, which takes some minutes.
Run the suite without it:

```sh
ctest --test-dir build --output-on-failure -LE slow
```

A [build of aglow and aglow-mux alone](BUILD.md#build-aglow-and-aglow-mux-alone) has the `Proto.*`, `Image.*`, `PtyLib.*` and `Mux.*` tests, and the terminal core tests of `afterglow_vt_tests`.
It also has these tests of the table:

- `aglow_version`, `aglow_run_usage`, `aglow_no_command`, `aglow_unknown_command` and `aglow_help_unknown_command`
- The three `aglow_remote_prune_*` tests, and `Aglow.*`
- `aglow_static`, `aglow_clipboard_pty`, `aglow_run_pty`, `aglow_tmux_pty`, `aglow_clipboard_cases`, `aglow_icat_decode` and `aglow_icat_external`

It has no test that runs `afterglow`.
With `AFTERGLOW_BUILD_MUX` off, it has no test of the terminal core, `PtyLib.*` or `Mux.*`.

The Python test scripts need Python 3.9 or later.
Without a Wayland display or a Vulkan device, `aglow_icat_render` reports Skipped.
`aglow_clipboard_cases` reports Skipped when the kernel does not show a process that waits in `open()`. It runs its other cases first.
`aglow_icat_decode` reports Skipped when its user can read a directory of mode 0, as root can. It runs its other cases first.
`aglow_icat_decode`, `aglow_icat_external` and `aglow_icat_render` run `aglow` without `TMUX`, so the tests do not change the settings of a tmux that runs them.
`aglow_icat_decode`, `aglow_icat_external` and `aglow_clipboard_cases` run `aglow` in a session of its own, with no controlling terminal, or in a pseudo-terminal that the test makes. As a result, `aglow` never reaches the terminal that runs the tests.
`aglow_icat_render` also runs `afterglow_renderpng` without `TMUX`.
It runs `afterglow_renderpng` with `QT_QPA_PLATFORMTHEME=generic`, so the theme plugin of the desktop does not load.
`aglow_run_pty` and `aglow_tmux_pty` run `aglow` without `TMUX`, `TMUX_PANE`, `AFTERGLOW_SOCKET`, `AFTERGLOW_PANE_ID` and `WAYLAND_DISPLAY`, with an `XDG_RUNTIME_DIR` of their own.
As a result, they do not reach a tmux or an Afterglow that runs them. `aglow_tmux_pty` starts its own tmux server with `tmux -L` and its own `TMUX_TMPDIR`.

`aglow_icat_render` checks a PNG image, a mirrored image, an image placed with `--place`, Unicode placeholders and each frame of an animated GIF.
It also gives `aglow icat` a PNG header of 12,000 × 12,000 pixels.
The test checks that `aglow icat` exits with status 1, names the size, and sends no graphics command.
