#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run real TerminalWindow integration tests in a headless KWin on a private session bus, with no window on the
user's desktop. Keys and pointer drags reach KWin through its emulated input (EIS)."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

# Under python3 -I, the directory of the script is not on the path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from nested_desktop import HeadlessDesktop, wait_for  # noqa: E402

parser = argparse.ArgumentParser()
parser.add_argument("--binary", required=True)
parser.add_argument("--filter", help="gtest filter, for example 'NativeWindow.KittyDragAndDropClient'")
# Below the CTest TIMEOUT, so that the runner reports a stall before CTest kills it.
parser.add_argument("--timeout", type=int, default=1800, help="seconds for the whole run")
parser.add_argument("--private-bus", action="store_true", help=argparse.SUPPRESS)
args = parser.parse_args()
binary = os.path.abspath(args.binary)
if not args.private_bus:
    # The headless KWin and its emulated input must not join the user's session bus.
    command = [sys.executable, "-I", __file__, "--binary", binary, "--timeout", str(args.timeout), "--private-bus"]
    if args.filter:
        command += ["--filter", args.filter]
    sys.exit(subprocess.call(["dbus-run-session", "--", *command]))
deadline = time.monotonic() + args.timeout
# Run the clean-up below on SIGTERM too: the binary is in its own session.
signal.signal(signal.SIGTERM, lambda *_: sys.exit(128 + signal.SIGTERM))
with tempfile.TemporaryDirectory(prefix="afterglow-native-") as temporary:
    root = Path(temporary)
    with HeadlessDesktop(root) as desktop:
        marker = root / "drag-ready"
        # A test writes "+Keysym" and "-Keysym" tokens (a press and a release) here,
        # and the runner sends them to the nested KWin as one batch.
        key_marker = root / "keys"
        env = dict(desktop.env, AFTERGLOW_NATIVE_DND_READY=str(marker), AFTERGLOW_NATIVE_KEYS=str(key_marker),
                   AFTERGLOW_NATIVE_ISOLATED="1")
        command = ["dbus-run-session", "--", binary]
        if args.filter:
            command.append("--gtest_filter=" + args.filter)
        # Run in the temporary root: kitten leaves its .dnd-kitten-drop-* directories
        # in the working directory. A new session lets the runner stop the binary and
        # its private dbus-daemon together; dbus-run-session does not pass SIGTERM on.
        process = subprocess.Popen(command, env=env, cwd=root, start_new_session=True)
        try:
            while process.poll() is None:
                coordinates = []
                keys = []
                def ready():
                    if process.poll() is not None:
                        return True
                    try:
                        # The test renames the file into place: it is whole.
                        keys[:] = key_marker.read_text().split() or ["(empty)"]
                        return True
                    except FileNotFoundError:
                        pass
                    try:
                        coordinates[:] = map(int, marker.read_text().split())
                    except (FileNotFoundError, ValueError):
                        return False
                    return len(coordinates) in (4, 5)
                remaining = deadline - time.monotonic()
                try:
                    if remaining <= 0:
                        raise AssertionError
                    wait_for(ready, timeout=remaining)
                except AssertionError:
                    raise AssertionError(f"The native tests did not finish within {args.timeout} s") from None
                if keys:
                    if not all(len(key) > 1 and key[0] in "+-" for key in keys):
                        raise AssertionError(f"{key_marker}: {keys} is not a list of +Keysym and -Keysym")
                    # Gone before the keys go: the test waits for that, then for what they type.
                    key_marker.unlink()
                    desktop.keys([(key[1:], key[0] == "+") for key in keys])
                elif len(coordinates) in (4, 5):
                    marker.unlink(missing_ok=True)
                    Path(str(marker) + ".pressed").unlink(missing_ok=True)
                    hovered = Path(str(marker) + ".hovered")
                    hovered.unlink(missing_ok=True)
                    start_x, start_y, end_x, end_y = coordinates[:4]
                    # A fifth token 1: release only when the test says that
                    # the drop target accepts the drag, as a person waits for
                    # the cursor. A slow first frame must not race the release.
                    await_hover = len(coordinates) == 5 and coordinates[4] == 1
                    # KWin's emulated input gives real Wayland pointer serials, so
                    # that QDrag negotiates with the compositor as it does for a mouse.
                    desktop.pointer(6, start_x, start_y)
                    time.sleep(.1)
                    desktop.pointer(4, start_x, start_y)
                    try:
                        wait_for(lambda: Path(str(marker) + ".pressed").exists(), timeout=5)
                        for step in range(1, 11):
                            desktop.pointer(6, start_x + (end_x - start_x) * step // 10,
                                            start_y + (end_y - start_y) * step // 10, held=True)
                            time.sleep(.04)
                        if await_hover:
                            try:
                                wait_for(lambda: hovered.exists() or process.poll() is not None, timeout=5)
                            except AssertionError:
                                print(f"{marker}: the drop target did not accept the drag in 5 s; releasing",
                                      file=sys.stderr)
                    finally:
                        desktop.pointer(5, end_x, end_y, held=True)
            raise SystemExit(process.wait(timeout=30))
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
