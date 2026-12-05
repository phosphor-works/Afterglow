#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Native acceptance of afterglow.graph_frame and on_graph_frame, isolated from
user terminals: a script makes a render graph with a frame rate and a buffer
with a readback, and sends it a uniform value and the bytes of a Luau buffer.
The PNGs of afterglow ctl screenshot show that the graph draws with them, and
on_graph_frame gets the bytes back in its readback with ran = true. While a
new tab hides the pane, on_graph_frame still comes, with ran = false, and a
write that the script sends then waits: the readback keeps the old bytes. When
the pane shows again, the write goes in, and the readback and the picture
change.

Requires the nested_desktop dependencies and dbus-run-session. Logs and
screenshots stay in the artifacts directory.
"""
import argparse
import json
import shutil
from pathlib import Path
import sys
import tempfile
import time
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
    artifacts = args.artifacts or Path(tempfile.mkdtemp(prefix="afterglow-graph-frame-"))
    artifacts.mkdir(parents=True, exist_ok=True)
    print(f"Artifacts: {artifacts}", flush=True)
    sys.exit(run_on_private_bus([sys.executable, __file__, binary, "--artifacts", artifacts.resolve(), "--private-bus"],
                                args.timeout))
if not args.artifacts:
    parser.error("--private-bus needs --artifacts")
exit_on_sigterm()
artifacts = args.artifacts


def png_pixel(path, x, y):
    """The RGB of pixel X, Y of an 8-bit RGB or RGBA PNG with no interlace, as afterglow ctl screenshot writes it."""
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
    previous = bytearray(stride)
    for row in range(y + 1):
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
        previous = line
    check(0 <= x < width and 0 <= y < height, f"{path}: pixel {x},{y} outside {width}x{height}")
    return tuple(previous[x * bpp:x * bpp + 3])


# The right 60 % of the pane shows the graph, the rest the terminal. Red is
# u_level. Green shows that the buffer "data" holds 7, blue that it holds 9.
DATA = r"""
local SPEC = {
    frame_rate = 10,
    uniforms = { level = { type = "float", default = 0, min = 0, max = 1 } },
    buffers = { data = { bytes = 16, layout = "uint v[4];", readback = 16 } },
    passes = {
        { name = "show", kind = "fragment", output = "out", reads = { "data" },
          inputs = { text = afterglow.graph_input.terminal() },
          code = [[vec4 pTerminal(vec2 uv) {
              if (uv.x < 0.4) return texture(in_text, uv);
              return vec4(u_level, data.v[0] == 7u ? 1.0 : 0.0, data.v[0] == 9u ? 1.0 : 0.0, 1.0);
          }]] },
    },
}
local graph, pane = nil, nil
local last = nil
local hidden = 0
local function word(value)
    local b = buffer.create(4)
    buffer.writeu32(b, 0, value)
    return b
end
local commands = {}
for _, name in {"make", "seven", "nine"} do
    commands[name] = { summary = name, palette = name }
end
return {
    metadata = { commands = commands },
    run_command = function(command, ev)
        pane = pane or ev.pane
        -- A timer is no run: the graph stays after the command.
        return afterglow.timer(command, 10)
    end,
    on_timer = function(ev)
        if ev.name == "make" then
            return afterglow.request("made", afterglow.graph(pane, SPEC))
        elseif ev.name == "seven" then
            return { afterglow.graph_frame(graph, { uniforms = { level = 1 }, writes = { { buffer = "data", data = word(7) } } }),
                     afterglow.log("WROTE:7") }
        elseif ev.name == "nine" then
            return { afterglow.graph_frame(graph, { writes = { { buffer = "data", data = word(9) } } }),
                     afterglow.log("WROTE:9") }
        end
        return nil
    end,
    on_result = function(ev)
        if not ev.ok then return afterglow.log(`FAILED:{ev.request_id}:{ev.error.code}:{ev.error.message}`) end
        graph = ev.data.graph
        return afterglow.log(`MADE:{graph}`)
    end,
    on_graph_frame = function(ev)
        local data = ev.readback.data
        local value = if data then buffer.readu32(data, 0) else -1
        if not ev.ran then hidden += 1 end
        local now = `{ev.ran}:{value}:{if data then buffer.len(data) else 0}`
        if now == last then return nil end
        last = now
        return afterglow.log(`FRAME:{now}:{hidden}`)
    end,
}
"""


with tempfile.TemporaryDirectory(prefix="afterglow-graph-frame-") as temp:
    root = Path(temp)
    config = root / "phosphor-works/afterglow"
    read_state = install_inspector(config)
    source = Path(__file__).resolve().parents[2]
    shutil.copytree(source / "data/shaders", config / "shaders")
    (config / "scripts").mkdir(parents=True, exist_ok=True)
    (config / "scripts/data.luau").write_text(DATA)
    (root / ".bashrc").write_text("PS1='DATA> '\n")
    settings = {"Terminal": {"shell": "/bin/bash", "env": {"HOME": temp}, "confirmClose": False},
                "Control": {"allowReadText": True}, "QuickTerminal": {"shortcut": ""}, "Audio": {"enabled": False},
                "Animation": {"cursor": False, "scroll": False, "splits": False},
                "Window": {"initialColumns": 90, "initialRows": 28},
                "Shaders": {"tabTransition": "", "paneEffects": "", "overlayTransition": ""}}
    (config / "config.json").write_text(json.dumps(settings))
    with HeadlessDesktop(root) as desktop:
        env = dict(desktop.env, QT_FORCE_STDERR_LOGGING="1", QT_LOGGING_TO_CONSOLE="1",
                   QT_LOGGING_RULES="afterglow.scripts.info=true;afterglow.render.info=true")
        session = Session(binary, env, artifacts / "application.log")
        session.start("Graph data")
        ctl = session.ctl

        def log_text():
            session.log.flush()
            return (artifacts / "application.log").read_text(errors="replace")

        def logged(prefix):
            """The text after PREFIX on its last line in the log, or None."""
            lines = [line for line in log_text().splitlines() if prefix in line]
            return lines[-1].split(prefix, 1)[1].strip() if lines else None

        def frame():
            """ran:value:bytes of the last change that on_graph_frame logged, or None."""
            text = logged("FRAME:")
            return text.rsplit(":", 1)[0] if text else None

        def shot(pane, name):
            """The pixel of the pane at 3/4 of its width and in the middle of its height."""
            path = artifacts / f"{name}.png"
            ctl("screenshot", "--pane", pane, path, timeout=40)
            data = path.read_bytes()
            width, height = int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")
            return png_pixel(path, width * 3 // 4, height // 2)

        def near(rgb, want):
            return all(abs(a - b) <= 24 for a, b in zip(rgb, want))

        def run(pane, command):
            ctl("action", "script:data." + command, "--pane", pane)

        def failed():
            return logged("FAILED:")

        try:
            first = session.wait(lambda: json.loads(ctl("ls", "--json")))[0]["id"]
            session.wait(lambda: "DATA>" in ctl("get-text", "--pane", first, "--screen"))
            desktop.activate()
            run(first, "make")
            session.wait(lambda: logged("MADE:") or failed())
            check(failed() is None, failed())
            # Zeros at first: black, and the readback has the 16 bytes of zeros.
            session.wait(lambda: near(shot(first, "zeros"), (0, 0, 0)))
            session.wait(lambda: frame() == "true:0:16")

            # The uniform and the bytes of a Luau buffer: red and green, and 7 in the readback.
            run(first, "seven")
            session.wait(lambda: logged("WROTE:7") is not None)
            session.wait(lambda: near(shot(first, "seven"), (255, 255, 0)))
            session.wait(lambda: frame() == "true:7:16")

            # A new tab hides the pane: the calls go on with ran = false.
            tab = int(ctl("new-tab", "--pane", first))
            session.wait(lambda: "DATA>" in ctl("get-text", "--pane", tab, "--screen"))
            session.wait(lambda: frame() == "false:7:16")
            # A write while hidden waits: the readback keeps 7 for a second of calls.
            run(tab, "nine")
            session.wait(lambda: logged("WROTE:9") is not None)
            hidden_before = int(logged("FRAME:").rsplit(":", 1)[1])
            time.sleep(1.5)
            check(frame() == "false:7:16", "a write went in while the graph did not run", frame())
            check(failed() is None, failed())
            desktop.screenshot(artifacts / "hidden.png")

            # The pane shows again: the write goes in.
            ctl("focus", "--pane", first)
            session.wait(lambda: frame() == "true:9:16")
            hidden_calls = int(logged("FRAME:").rsplit(":", 1)[1])
            check(hidden_calls >= hidden_before + 10, "on_graph_frame stopped while the pane did not show",
                  hidden_before, hidden_calls)
            session.wait(lambda: near(shot(first, "nine"), (255, 0, 255)))
            desktop.screenshot(artifacts / "window.png")
            print("PASS: graph_frame sets a uniform and writes the bytes of a Luau buffer, on_graph_frame reads them "
                  "back, comes with ran = false while the pane does not show, and a write sent then waits for the "
                  "next step")
        except Exception:
            print((artifacts / "application.log").read_text(errors="replace")[-5000:], file=sys.stderr)
            raise
        finally:
            session.close()
