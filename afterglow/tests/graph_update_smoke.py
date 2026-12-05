#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Native acceptance of afterglow.graph_update, isolated from user terminals: a
script makes a render graph on a pane, then rewires it with a new spec whose
passes have other names and another order. The PNGs of afterglow ctl
screenshot show that the new program runs, that a target and a buffer with the
same shape kept their contents, that a buffer with a new layout started as
zeros (data.reset names it), and that a uniform kept the value that
shader_parameters gave it. An update that does not compile, or that moves the
graph to another chain, leaves the graph as it was. A graph that the GPU time
policy suspended (Scripts.graphGpuBudget at 1 ms) runs again after an update,
and its script hears running with the reason updated.

Requires the nested_desktop dependencies and dbus-run-session. Logs and
screenshots stay in the artifacts directory.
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
    artifacts = args.artifacts or Path(tempfile.mkdtemp(prefix="afterglow-graph-update-"))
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


# The right 60 % of the pane shows the graph, the rest the terminal. Before
# the update: green from the target "mark" times u_level, and blue when the
# buffer "gone" holds 5. After it: red when "gone" is zeros, green from "mark"
# (which only the old spec painted) times u_level, and blue when the buffer
# "count" kept the count of the old spec. Each channel is 0 or 1.
REWIRE = r"""
local MARK = { size = { 16, 16 }, format = "rgba8", feedback = true }
local TERMINAL = "if (uv.x < 0.4) return texture(in_text, uv);"
local BEFORE = {
    uniforms = { level = { type = "float", default = 0, min = 0, max = 1 } },
    buffers = { count = { bytes = 16, layout = "uint steps; uint unused[3];" },
                gone = { bytes = 16, layout = "uint x[4];" } },
    targets = { mark = MARK },
    passes = {
        { name = "tick", kind = "compute", invocations = { 1 }, local_size = { 1 }, writes = { "count", "gone" },
          code = "void pCompute(uvec3 id) { count.steps += 1000u; gone.x[0] = 5u; }" },
        { name = "paint", kind = "fragment", output = "mark",
          code = "vec4 pTerminal(vec2 uv) { return vec4(0.0, 1.0, 0.0, 1.0); }" },
        { name = "show", kind = "fragment", output = "out", reads = { "gone" },
          inputs = { mark = afterglow.graph_input.target("mark"), text = afterglow.graph_input.terminal() },
          code = "vec4 pTerminal(vec2 uv) { " .. TERMINAL .. [[
              return vec4(0.0, texture(in_mark, uv).g * u_level, gone.x[0] == 5u ? 1.0 : 0.0, 1.0); }]] },
    },
}
local AFTER = {
    uniforms = { aaa = { type = "float", default = 0, min = 0, max = 1 },
                 level = { type = "float", default = 0, min = 0, max = 1 } },
    buffers = { gone = { bytes = 16, layout = "uint y[4];" },
                count = { bytes = 16, layout = "uint steps; uint unused[3];" } },
    targets = { mark = MARK },
    passes = {
        { name = "keep", kind = "fragment", output = "mark",
          inputs = { last = afterglow.graph_input.previous("mark") },
          code = "vec4 pTerminal(vec2 uv) { return texture(in_last, uv); }" },
        { name = "counter", kind = "compute", invocations = { 1 }, local_size = { 1 }, writes = { "count" },
          code = "void pCompute(uvec3 id) { count.steps += 1u; }" },
        { name = "look", kind = "fragment", output = "out", reads = { "gone", "count" },
          inputs = { mark = afterglow.graph_input.target("mark"), text = afterglow.graph_input.terminal() },
          code = "vec4 pTerminal(vec2 uv) { " .. TERMINAL .. [[
              return vec4(gone.y[0] == 0u ? 1.0 : 0.0, texture(in_mark, uv).g * u_level,
                          count.steps >= 1000u ? 1.0 : 0.0, 1.0); }]] },
    },
}
-- A heavy compute pass that makes each frame take some milliseconds of GPU
-- time: past a budget of 1 ms, the policy suspends the graph.
local HEAVY = {
    buffers = { sink = { bytes = 16, layout = "float values[4];" } },
    passes = {
        { name = "burn", kind = "compute", invocations = { 4096, 4096 }, local_size = { 16, 16 }, writes = { "sink" },
          code = [[void pCompute(uvec3 id) {
              float x = float(id.x + id.y * 4096u) * 1e-7;
              for (int i = 0; i < 3000; ++i) x = fract(x * 1.0001 + 0.1234);
              if (x == 0.123456) sink.values[0] = x;
          }]] },
        { name = "show", kind = "fragment", output = "out", reads = { "sink" },
          inputs = { text = afterglow.graph_input.terminal() },
          code = "vec4 pTerminal(vec2 uv) { " .. TERMINAL .. " return vec4(1.0, 1.0, sink.values[0], 1.0); }" },
    },
}
local LIGHT = {
    buffers = { sink = { bytes = 16, layout = "float values[4];" } },
    passes = {
        { name = "show", kind = "fragment", output = "out", reads = { "sink" },
          inputs = { text = afterglow.graph_input.terminal() },
          code = "vec4 pTerminal(vec2 uv) { " .. TERMINAL .. " return vec4(1.0, 0.0, 1.0 + sink.values[0], 1.0); }" },
    },
}
local graph, instance, pane = nil, nil, nil
local heavy = nil
local commands = {}
for _, name in {"make", "level", "rewire", "broken", "move", "heavy"} do
    commands[name] = { summary = name, palette = name }
end
local function update(tag, id, spec)
    return afterglow.request(tag, afterglow.graph_update(id, spec))
end
return {
    metadata = { commands = commands },
    run_command = function(command, ev)
        pane = ev.pane
        -- A timer is no run: the graphs stay after the command.
        return afterglow.timer(command, 10)
    end,
    on_timer = function(ev)
        if ev.name == "make" then
            return afterglow.request("made", afterglow.graph(pane, BEFORE))
        elseif ev.name == "level" then
            return afterglow.request("level", afterglow.shader_parameters(pane, instance, { level = 1 }))
        elseif ev.name == "rewire" then
            return update("rewired", graph, AFTER)
        elseif ev.name == "broken" then
            local spec = table.clone(AFTER)
            spec.passes = table.clone(AFTER.passes)
            spec.passes[3] = table.clone(AFTER.passes[3])
            spec.passes[3].code = "vec4 pTerminal(vec2 uv) { return nothing; }"
            return update("broken", graph, spec)
        elseif ev.name == "move" then
            local spec = table.clone(AFTER)
            spec.chain = "background"
            return update("moved", graph, spec)
        elseif ev.name == "heavy" then
            return afterglow.request("heavy", afterglow.graph(pane, HEAVY))
        end
        return nil
    end,
    on_result = function(ev)
        local tag = ev.request_id
        if not ev.ok then return afterglow.log(`FAILED:{tag}:{ev.error.code}:{ev.error.message}`) end
        if tag == "made" then
            graph, instance = ev.data.graph, ev.data.instance
            return afterglow.log(`MADE:{graph}:{instance}`)
        elseif tag == "heavy" then
            heavy = ev.data.graph
            return afterglow.log(`HEAVY:{heavy}`)
        elseif tag == "level" then
            return afterglow.log("LEVEL")
        end
        local reset = ev.data.reset
        return afterglow.log(`UPDATED:{tag}:{table.concat(reset.targets, ",")}|{table.concat(reset.buffers, ",")}`)
    end,
    on_graph_state = function(ev)
        if ev.graph == heavy and ev.state == "suspended" and ev.reason == "gpu_time" then
            return { afterglow.log(`STATE:{ev.graph}:{ev.state}:{ev.reason}`), update("light", heavy, LIGHT) }
        end
        return afterglow.log(`STATE:{ev.graph}:{ev.state}:{ev.reason}`)
    end,
}
"""


with tempfile.TemporaryDirectory(prefix="afterglow-graph-update-") as temp:
    root = Path(temp)
    config = root / "phosphor-works/afterglow"
    read_state = install_inspector(config)
    source = Path(__file__).resolve().parents[2]
    shutil.copytree(source / "data/shaders", config / "shaders")
    (config / "scripts").mkdir(parents=True, exist_ok=True)
    (config / "scripts/rewire.luau").write_text(REWIRE)
    (root / ".bashrc").write_text("PS1='REWIRE> '\n")
    settings = {"Terminal": {"shell": "/bin/bash", "env": {"HOME": temp}, "confirmClose": False},
                "Control": {"allowReadText": True}, "QuickTerminal": {"shortcut": ""}, "Audio": {"enabled": False},
                "Animation": {"cursor": False, "scroll": False, "splits": False},
                "Window": {"initialColumns": 90, "initialRows": 28},
                "Scripts": {"graphGpuBudget": 1},
                "Shaders": {"tabTransition": "", "paneEffects": "", "overlayTransition": ""}}
    settings_path = config / "config.json"
    settings_path.write_text(json.dumps(settings))
    with HeadlessDesktop(root) as desktop:
        env = dict(desktop.env, QT_FORCE_STDERR_LOGGING="1", QT_LOGGING_TO_CONSOLE="1",
                   QT_LOGGING_RULES="afterglow.scripts.info=true;afterglow.render.info=true")
        session = Session(binary, env, artifacts / "application.log")
        session.start("Graph updates")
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
            ctl("action", "script:rewire." + command, "--pane", pane)

        def failed(tag):
            return logged(f"FAILED:{tag}:")

        try:
            first = session.wait(lambda: json.loads(ctl("ls", "--json")))[0]["id"]
            session.wait(lambda: "REWIRE>" in ctl("get-text", "--pane", first, "--screen"))
            desktop.activate()
            run(first, "make")
            made = session.wait(lambda: logged("MADE:") or failed("made"))
            check(failed("made") is None, failed("made"))
            graph, instance = made.split(":", 1)
            # The first spec: no green at the default level of 0, and blue from "gone".
            session.wait(lambda: near(shot(first, "before"), (0, 0, 255)))
            run(first, "level")
            session.wait(lambda: logged("LEVEL") is not None or failed("level"))
            check(failed("level") is None, failed("level"))
            session.wait(lambda: near(shot(first, "level"), (0, 255, 255)))
            listed = graphs(first)
            check(len(listed) == 1 and listed[0]["instance"] == instance, listed)

            # The rewire: the new program runs with the same ID and instance.
            run(first, "rewire")
            reset = session.wait(lambda: logged("UPDATED:rewired:") or failed("rewired"))
            check(failed("rewired") is None, failed("rewired"))
            check(reset == "|gone", "data.reset", reset)
            # Red: "gone" is zeros. Green: "mark" kept the green of the old
            # spec, at the level that shader_parameters set. Blue: "count"
            # kept the count of the old spec.
            session.wait(lambda: near(shot(first, "rewired"), (255, 255, 255)))
            listed = graphs(first)
            check(len(listed) == 1 and listed[0]["instance"] == instance and str(listed[0]["graph"]) == graph, listed)
            check([p["id"] for p in listed[0]["parameters"]] == ["aaa", "level"], listed[0]["parameters"])
            check(abs(listed[0]["values"]["level"] - 1) < 0.01, listed[0]["values"])
            check(not states(), "an update gave on_graph_state", states())

            # An update that does not compile, or that moves the graph, leaves it as it was.
            run(first, "broken")
            broken = session.wait(lambda: failed("broken"))
            check(broken.startswith("invalid_effect:") and "nothing" in broken, broken)
            run(first, "move")
            moved = session.wait(lambda: failed("moved"))
            check(moved.startswith("invalid_effect:"), moved)
            check(near(shot(first, "unchanged"), (255, 255, 255)), "a failed update changed the graph")
            check(graphs(first)[0]["instance"] == instance, graphs(first))

            # The GPU time policy suspends a heavy graph, and an update starts it again.
            run(first, "heavy")
            heavy = session.wait(lambda: logged("HEAVY:") or failed("heavy"))
            check(failed("heavy") is None, failed("heavy"))
            session.wait(lambda: f"{heavy}:suspended:gpu_time" in states(), timeout=30)
            session.wait(lambda: logged("UPDATED:light:") is not None or failed("light"))
            check(failed("light") is None, failed("light"))
            session.wait(lambda: f"{heavy}:running:updated" in states())
            # The light spec runs after the rewired graph, which the policy
            # suspended with it and which shows its input: magenta.
            session.wait(lambda: near(shot(first, "light"), (255, 0, 255)))
            check(states().count(f"{heavy}:suspended:gpu_time") == 1, states())
            check(f"{heavy}:ended:gpu_time" not in states(), states())
            check(f"{graph}:running:updated" not in states(), "an update of one graph started another", states())
            desktop.screenshot(artifacts / "window.png")
            print("PASS: a graph_update rewires a graph with the same ID and instance, keeps the target, the buffer "
                  "and the uniform of the same shape, names the buffer that starts as zeros, leaves the graph as "
                  "it was when it fails, and starts a graph that was suspended for GPU time again")
        except Exception:
            print((artifacts / "application.log").read_text(errors="replace")[-5000:], file=sys.stderr)
            raise
        finally:
            session.close()
