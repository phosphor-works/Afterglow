#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Native acceptance of the window graphs of scripts, isolated from user
terminals: a script makes a graph on the window chain of a window with two
panes, and the PNGs of afterglow ctl screenshot --window show it over the
whole window. It stays when the pane that made it closes, through a split,
a new tab, the overview and a resize of the window, and takes its uniforms
only with the window scope. A release from another pane ends it. A window
background graph draws one canvas under both panes, the window takes 4
window graphs at most, and a window that closes ends its graphs.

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
    artifacts = args.artifacts or Path(tempfile.mkdtemp(prefix="afterglow-graph-window-"))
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


# The window graph paints the right 40 % of the window: blue, with the red of
# its uniform. The window background paints the same part of the window green,
# under the text of each pane. A pass with a feedback target keeps both
# animated, so the window draws them in each frame.
WINDOWED = r"""
local function spec(show, extra)
    local s = {
        uniforms = { red = { type = "float", default = 1, min = 0, max = 1 } },
        targets = { count = { size = { 16, 16 }, feedback = true } },
        passes = {
            { name = "step", kind = "fragment", output = "count",
              inputs = { last = afterglow.graph_input.previous("count") },
              code = "vec4 pTerminal(vec2 uv) { return texture(in_last, uv) + vec4(1.0 / 256.0); }" },
            { name = "show", kind = "fragment", output = "out",
              inputs = { count = afterglow.graph_input.target("count"), text = afterglow.graph_input.terminal() },
              code = show },
        },
    }
    for k, v in extra do s[k] = v end
    return s
end
local BAND = [[vec4 pTerminal(vec2 uv) {
    return uv.x < 0.6 ? texture(in_text, uv) : vec4(u_red, 0.0, 1.0, 1.0) + texture(in_count, uv) * 0.0;
}]]
local GROUND = [[vec4 pTerminal(vec2 uv) {
    return uv.x < 0.6 ? texture(in_text, uv) : vec4(0.0, 1.0, 0.0, 1.0) + texture(in_count, uv) * 0.0;
}]]
local THROUGH = "vec4 pTerminal(vec2 uv) { return texture(in_text, uv) + texture(in_count, uv) * 0.0; }"
local made = nil
local commands = {}
for _, name in {"window", "dim", "overview", "close_overview", "release", "background", "fill"} do
    commands[name] = { summary = name, palette = name }
end
local function make(pane, s, tag)
    local data, err = afterglow.await(afterglow.graph(pane, s, { lifetime = "script" }))
    if not data then return afterglow.log(`{tag}_FAILED:{err.code}:{err.message}`), nil end
    return afterglow.log(`{tag}:{data.graph}:{data.instance}`), data
end
return {
    metadata = { commands = commands },
    run_command = function(command, ev)
        if command == "window" then
            local log, data = make(ev.pane, spec(BAND, { chain = "window" }), "WINDOW")
            if data then made = data end
            return log
        elseif command == "dim" then
            -- A window graph takes its uniforms only with the window scope.
            local _, paneErr = afterglow.await(afterglow.shader_parameters(ev.pane, made.instance, { red = 0 }, "pane"))
            local done, err = afterglow.await(afterglow.shader_parameters(ev.pane, made.instance, { red = 0 }, "window"))
            return afterglow.log(`DIM:{paneErr and paneErr.code or "ok"}:{done and "ok" or err.message}`)
        elseif command == "overview" then
            return afterglow.overview(ev.pane, "open")
        elseif command == "close_overview" then
            return afterglow.overview(ev.pane, "close")
        elseif command == "release" then
            local done = afterglow.await(afterglow.graph_release(made.graph))
            return afterglow.log("RELEASED:" .. tostring(done.released))
        elseif command == "background" then
            return make(ev.pane, spec(GROUND, { chain = "background", window_background = true }), "BACKGROUND")
        elseif command == "fill" then
            -- Window graphs until the window refuses one.
            local out = {}
            for i = 1, 4 do
                local data, err = afterglow.await(afterglow.graph(ev.pane, spec(THROUGH, { chain = "window" }),
                    { lifetime = "script" }))
                table.insert(out, if data then "ok" else err.code .. ":" .. err.message)
            end
            return afterglow.log("FILL:" .. table.concat(out, "|"))
        end
        return nil
    end,
    on_graph_state = function(ev)
        return afterglow.log(`STATE:{ev.graph}:{ev.state}:{ev.reason}`)
    end,
    on_overview_changed = function(ev)
        return afterglow.log(`OVERVIEW:{ev.open}`)
    end,
}
"""


with tempfile.TemporaryDirectory(prefix="afterglow-graph-window-") as temp:
    root = Path(temp)
    config = root / "phosphor-works/afterglow"
    read_state = install_inspector(config)
    source = Path(__file__).resolve().parents[2]
    shutil.copytree(source / "data/shaders", config / "shaders")
    (config / "scripts").mkdir(parents=True, exist_ok=True)
    (config / "scripts/windowed.luau").write_text(WINDOWED)
    (root / ".bashrc").write_text("PS1='WIN> '\n")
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
        session.start("Window graphs")
        ctl = session.ctl

        def log_text():
            session.log.flush()
            return (artifacts / "application.log").read_text(errors="replace")

        def logged(prefix):
            """The text after PREFIX on its last line in the log, or None."""
            lines = [line for line in log_text().splitlines() if prefix in line]
            return lines[-1].split(prefix, 1)[1].strip() if lines else None

        def states():
            """Each STATE: line of the log, as graph:state:reason."""
            return [line.split("STATE:", 1)[1].strip() for line in log_text().splitlines() if "STATE:" in line]

        def graphs(pane):
            """The script graphs that the pane lists in afterglow.shaders."""
            return [s for s in read_state(session.run, pane)["shaders"] if s.get("kind") == "graph"]

        def shot(pane, name, across):
            """The pixel of the window of PANE, ACROSS its width and in the middle of its height."""
            path = artifacts / f"{name}.png"
            ctl("screenshot", "--window", "--pane", pane, path, timeout=40)
            data = path.read_bytes()
            width, height = int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")
            return png_pixel(path, int(width * across), height // 2)

        def band(rgb):
            """The color of the window graph: blue, with red or with no red."""
            return rgb[1] < 80 and rgb[2] > 200

        def green(rgb):
            return rgb[0] < 80 and rgb[1] > 200 and rgb[2] < 80

        def run(pane, command):
            ctl("action", "script:windowed." + command, "--pane", pane)

        def made(prefix, previous=None):
            value = session.wait(lambda: (v := logged(prefix + ":")) != previous and v
                                 or logged(prefix + "_FAILED:"))
            check(logged(prefix + "_FAILED:") is None, logged(prefix + "_FAILED:"))
            return value.split(":", 1)

        try:
            first = session.wait(lambda: json.loads(ctl("ls", "--json")))[0]["id"]
            session.wait(lambda: "WIN>" in ctl("get-text", "--pane", first, "--screen"))
            second = int(ctl("split", "--pane", first, "--right"))
            desktop.activate()
            session.wait(lambda: "WIN>" in ctl("get-text", "--pane", second, "--screen"))
            check(not band(shot(first, "plain", 0.8)), "the window shows the band before the graph")

            # A window graph: over the whole window, after the window chain, listed by every pane.
            run(first, "window")
            graph, instance = made("WINDOW")
            session.wait(lambda: band(shot(first, "window", 0.8)))
            check(not band(shot(first, "window-left", 0.2)), "the band covers the left of the window")
            for pane in (first, second):
                listed = graphs(pane)
                check(listed and str(listed[-1]["graph"]) == graph and listed[-1]["instance"] == instance
                      and listed[-1]["layer"] == "window", pane, listed)
            run(first, "dim")
            dim = session.wait(lambda: logged("DIM:"))
            check(dim.split(":")[0] != "ok" and dim.split(":")[1] == "ok", dim)
            session.wait(lambda: shot(first, "dimmed", 0.8)[0] < 80)
            desktop.screenshot(artifacts / "window.png")

            # The pane that made it closes: the graph stays with the window.
            ctl("send-text", "--pane", first, "exit\n")
            session.wait(lambda: [p["id"] for p in json.loads(ctl("ls", "--json"))] == [second])
            check(band(shot(second, "after-close", 0.8)), "the window graph went with its pane")
            # A split, a new tab and the overview: it keeps running over the window.
            third = int(ctl("split", "--pane", second, "--right"))
            session.wait(lambda: "WIN>" in ctl("get-text", "--pane", third, "--screen"))
            check(band(shot(third, "split", 0.8)) and not band(shot(third, "split-left", 0.2)),
                  "the window graph does not cover the window after a split")
            tab = int(ctl("new-tab", "--pane", second))
            session.wait(lambda: "WIN>" in ctl("get-text", "--pane", tab, "--screen"))
            check(band(shot(tab, "new-tab", 0.8)), "the window graph does not show over the new tab")
            ctl("focus", "--pane", second)
            run(second, "overview")
            session.wait(lambda: logged("OVERVIEW:") == "true")
            desktop.screenshot(artifacts / "overview.png")
            run(second, "close_overview")
            session.wait(lambda: logged("OVERVIEW:") == "false")
            session.wait(lambda: band(shot(second, "after-overview", 0.8)))
            # A resize makes its canvas targets again: it goes on over the larger window.
            before = shot(second, "before-resize", 0.8)
            ctl("action", "toggle_fullscreen", "--pane", second)
            session.wait(lambda: band(shot(second, "fullscreen", 0.8)))
            desktop.screenshot(artifacts / "fullscreen.png")
            ctl("action", "toggle_fullscreen", "--pane", second)
            session.wait(lambda: band(shot(second, "restored", 0.8)))
            check(band(before), before)
            check(not [s for s in states() if s.startswith(graph + ":")], "the window graph changed state", states())

            # A release from a pane that did not make it ends it.
            run(third, "release")
            check(session.wait(lambda: logged("RELEASED:")) == "true", logged("RELEASED:"))
            session.wait(lambda: f"{graph}:ended:released" in states())
            session.wait(lambda: not band(shot(second, "released", 0.8)))

            # A window background: one canvas in window coordinates, under the text of both panes.
            run(second, "background")
            ground, _ = made("BACKGROUND")
            session.wait(lambda: green(shot(third, "background", 0.8)))
            check(not green(shot(second, "background-left", 0.2)), "the window background covers the left")
            # The right of the left pane is not green: the canvas is the window, not each pane.
            check(not green(shot(second, "background-left-pane", 0.45)), "the window background draws in pane coordinates")
            desktop.screenshot(artifacts / "background.png")
            # 4 window graphs at most: the background and 3 more.
            run(second, "fill")
            fill = session.wait(lambda: logged("FILL:"))
            check(fill.split("|")[:3] == ["ok", "ok", "ok"]
                  and fill.split("|")[3] == "operation_failed:A window runs at most 4 render graphs", fill)

            # A window of its own: it closes, and its graph ends with it.
            # A pane of no mux session keeps its ID when it moves.
            ctl("move-pane", "0", "new-window", "--pane", tab)
            alone = tab
            session.wait(lambda: "WIN>" in ctl("get-text", "--pane", alone, "--screen"))
            run(alone, "window")
            own, _ = made("WINDOW", f"{graph}:{instance}")
            session.wait(lambda: band(shot(alone, "own-window", 0.8)))
            ctl("send-text", "--pane", alone, "exit\n")
            session.wait(lambda: f"{own}:ended:window_closed" in states())
            check(f"{ground}:ended" not in " ".join(states()), "the other window's graph ended", states())
            check(settings_path.read_bytes() == configured, "the configuration file changed")
            print("PASS: a window graph shows over the whole window, stays through the close of its pane, a split, "
                  "a new tab, the overview and a resize, takes its uniforms with the window scope, and ends with a "
                  "release or its window. A window background draws one canvas under both panes, and a window "
                  "takes 4 window graphs")
        except Exception:
            print((artifacts / "application.log").read_text(errors="replace")[-5000:], file=sys.stderr)
            raise
        finally:
            session.close()
