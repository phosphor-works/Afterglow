#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Native acceptance of the render graph example scripts, isolated from user
terminals: examples/scripts/load-glow.luau draws the system load behind the
text of one pane of two, and examples/scripts/window-drift.luau draws its
motes under the text of both panes, then over the whole window, and goes when
it is turned off. The PNGs of afterglow ctl screenshot --window show each step.

Requires the nested_desktop dependencies, dbus-run-session, and the aglow of
the build next to afterglow. Logs and screenshots stay in the artifacts
directory.
"""
import argparse
import json
import shutil
from pathlib import Path
import sys
import tempfile
import zlib
from nested_desktop import HeadlessDesktop, Session, check, exit_on_sigterm, install_inspector, run_on_private_bus

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("binary", type=Path)
parser.add_argument("--artifacts", type=Path,
                    help="Directory for the log and screenshots (default: a new temporary directory)")
parser.add_argument("--timeout", type=float, default=300, help="Seconds for the whole run (default: 300)")
parser.add_argument("--private-bus", action="store_true", help=argparse.SUPPRESS)
args = parser.parse_args()
binary = str(args.binary.resolve())
if not args.private_bus:
    # The top-level process: --timeout bounds the run under the private bus.
    artifacts = args.artifacts or Path(tempfile.mkdtemp(prefix="afterglow-graph-examples-"))
    artifacts.mkdir(parents=True, exist_ok=True)
    print(f"Artifacts: {artifacts}", flush=True)
    sys.exit(run_on_private_bus([sys.executable, __file__, binary, "--artifacts", artifacts.resolve(), "--private-bus"],
                                args.timeout))
if not args.artifacts:
    parser.error("--private-bus needs --artifacts")
exit_on_sigterm()
artifacts = args.artifacts


def png_rows(path):
    """The width and the RGB rows of an 8-bit RGB or RGBA PNG with no interlace, as afterglow ctl screenshot writes
    it."""
    data = Path(path).read_bytes()
    check(data[:8] == b"\x89PNG\r\n\x1a\n", f"{path} is no PNG")
    pos, idat, header = 8, b"", None
    while pos < len(data):
        length = int.from_bytes(data[pos:pos + 4], "big")
        kind, body = data[pos + 4:pos + 8], data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            header = body
        elif kind == b"IDAT":
            idat += body
        pos += 12 + length
    width, height = int.from_bytes(header[0:4], "big"), int.from_bytes(header[4:8], "big")
    depth, color, interlace = header[8], header[9], header[12]
    check(depth == 8 and color in (2, 6) and interlace == 0, f"{path}: unsupported PNG", header)
    bpp = 4 if color == 6 else 3
    stride = width * bpp
    raw = zlib.decompress(idat)
    previous, rows = bytearray(stride), []
    for row in range(height):
        kind, line = raw[row * (stride + 1)], bytearray(raw[row * (stride + 1) + 1:(row + 1) * (stride + 1)])
        for i in range(stride):
            left = line[i - bpp] if i >= bpp else 0
            up, corner = previous[i], previous[i - bpp] if i >= bpp else 0
            if kind == 1:
                line[i] = (line[i] + left) & 0xFF
            elif kind == 2:
                line[i] = (line[i] + up) & 0xFF
            elif kind == 3:
                line[i] = (line[i] + (left + up) // 2) & 0xFF
            elif kind == 4:
                estimate = left + up - corner
                pa, pb, pc = abs(estimate - left), abs(estimate - up), abs(estimate - corner)
                line[i] = (line[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 0xFF
        rows.append([tuple(line[x * bpp:x * bpp + 3]) for x in range(width)])
        previous = line
    return width, rows


def changed(before, after, box=(0.0, 0.0, 1.0, 1.0), step=4):
    """The share of the pixels in BOX (fractions of the window: left, top, right, bottom) that differ by more than
    24 in a channel between two images of one size."""
    (width, a), (_, b) = before, after
    height = len(a)
    xs = range(int(box[0] * width), int(box[2] * width), step)
    ys = range(int(box[1] * height), int(box[3] * height), step)
    differ = sum(1 for y in ys for x in xs if max(abs(p - q) for p, q in zip(a[y][x], b[y][x])) > 24)
    return differ / max(1, len(xs) * len(ys))


with tempfile.TemporaryDirectory(prefix="afterglow-graph-examples-") as temp:
    root = Path(temp)
    config = root / "phosphor-works/afterglow"
    read_state = install_inspector(config)
    source = Path(__file__).resolve().parents[2]
    shutil.copytree(source / "data/shaders", config / "shaders")
    for name in ("load-glow.luau", "window-drift.luau"):
        shutil.copy(source / "examples/scripts" / name, config / "scripts" / name)
    (root / ".bashrc").write_text("PS1='EX> '\n")
    settings = {"Terminal": {"shell": "/bin/bash", "env": {"HOME": temp}, "confirmClose": False},
                "Control": {"allowReadText": True}, "QuickTerminal": {"shortcut": ""}, "Audio": {"enabled": False},
                "Animation": {"cursor": False, "scroll": False, "splits": False},
                "Window": {"initialColumns": 90, "initialRows": 28},
                "Shaders": {"tabTransition": "", "paneEffects": "", "overlayTransition": ""}}
    settings_path = config / "config.json"
    settings_path.write_text(json.dumps(settings))
    configured = settings_path.read_bytes()
    with HeadlessDesktop(root) as desktop:
        env = dict(desktop.env, QT_FORCE_STDERR_LOGGING="1", QT_LOGGING_TO_CONSOLE="1",
                   QT_LOGGING_RULES="afterglow.scripts.info=true")
        session = Session(binary, env, artifacts / "application.log")
        session.start("Graph examples")
        ctl = session.ctl

        def graphs(pane):
            """The script graphs that the pane lists in afterglow.shaders."""
            return [s for s in read_state(session.run, pane)["shaders"] if s.get("kind") == "graph"]

        def shot(pane, name):
            path = artifacts / f"{name}.png"
            ctl("screenshot", "--window", "--pane", pane, path, timeout=40)
            return png_rows(path)

        def run(pane, script, *words):
            session.run("--pane", pane, script, script, *words)

        try:
            first = session.wait(lambda: json.loads(ctl("ls", "--json")))[0]["id"]
            session.wait(lambda: "EX>" in ctl("get-text", "--pane", first, "--screen"))
            second = int(ctl("split", "--pane", first, "--right"))
            desktop.activate()
            session.wait(lambda: "EX>" in ctl("get-text", "--pane", second, "--screen"))
            plain = shot(first, "plain")

            # load-glow: a background graph of the first pane. The samples come in from the right, one each second.
            run(first, "load-glow", "on")
            session.wait(lambda: [g["layer"] for g in graphs(first)] == ["background"], timeout=60)
            check(graphs(second) == [], "load-glow shows on the other pane", graphs(second))
            glow = session.wait(lambda: (s := shot(first, "load-glow"))
                                and changed(plain, s, (0.4, 0.5, 0.5, 1.0)) > 0.02 and s, timeout=30)
            check(changed(plain, glow, (0.5, 0.0, 1.0, 1.0)) < 0.01, "load-glow draws over the other pane")
            desktop.screenshot(artifacts / "desktop-load-glow.png")
            run(first, "load-glow", "off")
            session.wait(lambda: graphs(first) == [])

            # window-drift under the text: one window background, listed by both panes, drawn in both.
            run(first, "window-drift")
            session.wait(lambda: [g["layer"] for g in graphs(second)] == ["background"], timeout=60)
            session.wait(lambda: (s := shot(first, "window-drift-under"))
                         and changed(plain, s, (0.0, 0.0, 0.5, 1.0)) > 0.01
                         and changed(plain, s, (0.5, 0.0, 1.0, 1.0)) > 0.01, timeout=30)
            desktop.screenshot(artifacts / "desktop-window-drift-under.png")
            # The pane that made it closes: the graph stays with the window.
            ctl("send-text", "--pane", first, "exit\n")
            session.wait(lambda: [p["id"] for p in json.loads(ctl("ls", "--json"))] == [second])
            check([g["layer"] for g in graphs(second)] == ["background"], "window-drift went with its pane")
            run(second, "window-drift", "off")
            session.wait(lambda: graphs(second) == [])
            alone_plain = shot(second, "one-pane")

            # Over the text: a graph on the window chain takes its place.
            run(second, "window-drift", "over")
            session.wait(lambda: [g["layer"] for g in graphs(second)] == ["window"], timeout=60)
            over = shot(second, "window-drift-over")
            check(changed(alone_plain, over) > 0.01, "window-drift over the window draws nothing")
            desktop.screenshot(artifacts / "desktop-window-drift-over.png")
            run(second, "window-drift", "off")
            session.wait(lambda: graphs(second) == [])
            check(settings_path.read_bytes() == configured, "the configuration file changed")
            for script_id in ("load-glow", "window-drift"):
                entry = session.script(script_id)
                check(entry and entry.get("handler_errors", 0) == 0, script_id, entry)
            print("PASS: load-glow draws behind the text of its pane only, and window-drift draws under the text of "
                  "both panes, stays when the pane that made it closes, draws over the window, and goes when it is off")
        except Exception:
            print((artifacts / "application.log").read_text(errors="replace")[-5000:], file=sys.stderr)
            raise
        finally:
            session.close()
