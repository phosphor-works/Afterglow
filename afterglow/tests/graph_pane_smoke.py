#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Native acceptance of afterglow.graph, the render graphs of scripts, isolated
from user terminals: a script makes a graph with a compute, a mesh and a
fragment pass on one pane of two, and the PNGs of afterglow ctl screenshot
show it on that pane only, also under an overlay. The end of the command run,
graph_release, the close of the pane and the unload of the script each end
it, and the script hears the first three in on_graph_state.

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
import time
import zlib
from nested_desktop import HeadlessDesktop, Session, check, exit_on_sigterm, install_inspector, run_on_private_bus, wait_for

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
    artifacts = args.artifacts or Path(tempfile.mkdtemp(prefix="afterglow-graph-pane-"))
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


# The graph paints the right 60 % of its pane magenta only when all three passes
# ran: the compute pass writes red and blue into a buffer, the mesh pass draws
# green over its whole target, and the last pass multiplies the blue by that
# green. The rest of the pane shows the terminal, or the overlay over it.
GRAPHER = r"""
local SPEC = {
    uniforms = { red = { type = "float", default = 1, min = 0, max = 1, label = "Red" } },
    buffers = { paint = { bytes = 16, layout = "vec4 color;" } },
    targets = { scene = { scale = 0.5 } },
    passes = {
        { name = "fill", kind = "compute", invocations = { 1 }, local_size = { 1 }, writes = { "paint" },
          code = "void pCompute(uvec3 id) { paint.color = vec4(u_red, 0.0, 1.0, 1.0); }" },
        { name = "tri", kind = "mesh", vertex_count = 3, output = "scene",
          vertex = [[vec4 pMesh() {
              vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
              return vec4(p * 2.0 - 1.0, 0.5, 1.0);
          }]],
          code = "vec4 pTerminal(vec2 uv) { return vec4(0.0, 1.0, 0.0, 1.0); }" },
        { name = "show", kind = "fragment", output = "out", reads = { "paint" },
          inputs = { scene = afterglow.graph_input.target("scene"), text = afterglow.graph_input.terminal() },
          code = [[vec4 pTerminal(vec2 uv) {
              if (uv.x < 0.4) return texture(in_text, uv);
              float g = texture(in_scene, uv).g;
              return vec4(paint.color.r, 0.0, paint.color.b * g, 1.0);
          }]] },
    },
}
local keepPane = nil
local kept = nil
local commands = {}
for _, name in {"hold", "keep", "release", "cover", "caps"} do
    commands[name] = { summary = name, palette = name }
end
return {
    metadata = { commands = commands },
    run_command = function(command, ev)
        if command == "hold" then
            -- For this run alone: its end ends the graph.
            local made, err = afterglow.await(afterglow.graph(ev.pane, SPEC))
            if not made then return afterglow.log("GRAPH_FAILED:" .. err.code .. ":" .. err.message) end
            afterglow.await(afterglow.log(`HOLD:{made.graph}:{made.instance}`))
            afterglow.sleep(4000)
            return afterglow.log("HOLD_DONE")
        elseif command == "keep" then
            -- A timer is no run: the graph stays until a release, its pane or the unload.
            keepPane = ev.pane
            return afterglow.timer("keep", 10)
        elseif command == "release" then
            local done = afterglow.await(afterglow.graph_release(kept))
            local again = afterglow.await(afterglow.graph_release(kept))
            return afterglow.log("RELEASED:" .. tostring(done.released) .. ":" .. tostring(again.released))
        elseif command == "cover" then
            -- The overlay fills its screen with spaces in reverse video: light cells. Its
            -- output goes to its terminal, not to the result.
            return afterglow.overlay(ev.pane, { "sh", "-c",
                [[printf '\033[7m'; i=0; while [ $i -lt 60 ]; do printf '%200s\n' ''; i=$((i+1)); done; sleep 30]] },
                { capture = "none" })
        elseif command == "caps" then
            local caps = afterglow.await(afterglow.graph_caps(ev.pane))
            return afterglow.log(`CAPS:{caps.backend}:{caps.compute}:{caps.storage_budget}`)
        end
        return nil
    end,
    on_timer = function(ev)
        if ev.name ~= "keep" then return nil end
        return afterglow.request("kept", afterglow.graph(keepPane, SPEC))
    end,
    on_result = function(ev)
        if ev.request_id ~= "kept" then return nil end
        if not ev.ok then return afterglow.log("KEEP_FAILED:" .. ev.error.message) end
        kept = ev.data.graph
        return afterglow.log(`KEPT:{kept}`)
    end,
    on_graph_state = function(ev)
        return afterglow.log(`STATE:{ev.graph}:{ev.state}:{ev.reason}`)
    end,
}
"""


with tempfile.TemporaryDirectory(prefix="afterglow-graph-pane-") as temp:
    root = Path(temp)
    config = root / "phosphor-works/afterglow"
    read_state = install_inspector(config)
    source = Path(__file__).resolve().parents[2]
    shutil.copytree(source / "data/shaders", config / "shaders")
    grapher = config / "scripts/grapher.luau"
    grapher.write_text(GRAPHER)
    (root / ".bashrc").write_text("PS1='GRAPH> '\n")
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
        session.start("Pane graphs")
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

        def inspect(pane):
            """The script graphs that the pane lists in afterglow.shaders."""
            return [s for s in read_state(session.run, pane)["shaders"] if s.get("kind") == "graph"]

        def shot(pane, name, across=0.5):
            """The pixel of the pane as its window draws it, ACROSS its width and in the middle of its height."""
            path = artifacts / f"{name}.png"
            ctl("screenshot", "--pane", pane, path, timeout=40)
            data = path.read_bytes()
            width, height = int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")
            return png_pixel(path, int(width * across), height // 2)

        def magenta(rgb):
            return rgb[0] > 200 and rgb[1] < 80 and rgb[2] > 200

        def run(pane, command):
            ctl("action", "script:grapher." + command, "--pane", pane)

        def keep(pane, previous):
            run(pane, "keep")
            graph = session.wait(lambda: (k := logged("KEPT:")) != previous and k)
            check(logged("KEEP_FAILED:") is None, logged("KEEP_FAILED:"))
            return graph

        try:
            first = session.wait(lambda: json.loads(ctl("ls", "--json")))[0]["id"]
            session.wait(lambda: "GRAPH>" in ctl("get-text", "--pane", first, "--screen"))
            second = int(ctl("split", "--pane", first, "--right"))
            desktop.activate()
            session.wait(lambda: "GRAPH>" in ctl("get-text", "--pane", second, "--screen"))
            plain = shot(second, "plain")
            check(not magenta(plain), plain)
            run(first, "caps")
            caps = session.wait(lambda: logged("CAPS:"))
            check(caps.split(":")[1] == "true", "the device has no compute", caps)
            # A graph for the run of a command: on the first pane only, while the run lasts.
            run(first, "hold")
            held = session.wait(lambda: logged("HOLD:") or logged("GRAPH_FAILED:"))
            check(logged("GRAPH_FAILED:") is None, logged("GRAPH_FAILED:"))
            graph, instance = held.split(":", 1)
            listed = inspect(first)
            check(listed and listed[-1]["instance"] == instance and listed[-1]["kind"] == "graph"
                  and str(listed[-1]["graph"]) == graph, listed)
            session.wait(lambda: magenta(shot(first, "hold-first")))
            check(not magenta(shot(second, "hold-second")), "the graph shows on the other pane")
            check(not inspect(second), "the other pane lists the graph", inspect(second))
            check(settings_path.read_bytes() == configured, "the configuration file changed")
            desktop.screenshot(artifacts / "hold.png")
            # The run ends: the graph goes, and its script hears why.
            session.wait(lambda: logged("HOLD_DONE") is not None, timeout=15)
            session.wait(lambda: f"{graph}:ended:run_ended" in states())
            session.wait(lambda: not inspect(first))
            session.wait(lambda: not magenta(shot(first, "after-run")))
            # A graph of an event handler stays after its command, also under an overlay, until the release.
            kept = keep(first, None)
            session.wait(lambda: magenta(shot(first, "kept")))
            run(first, "cover")
            # The overlay shows through the left of the graph, which passes the terminal on.
            session.wait(lambda: min(shot(first, "covered-left", 0.2)) > 150)
            check(magenta(shot(first, "covered")), "the graph does not show over the overlay")
            desktop.screenshot(artifacts / "covered-window.png")
            run(first, "release")
            check(session.wait(lambda: logged("RELEASED:")) == "true:false", logged("RELEASED:"))
            session.wait(lambda: f"{kept}:ended:released" in states())
            session.wait(lambda: not magenta(shot(first, "released")))
            # The pane closes: its graph ends.
            closing = keep(second, kept)
            session.wait(lambda: magenta(shot(second, "before-close")))
            ctl("send-text", "--pane", second, "exit\n")
            session.wait(lambda: f"{closing}:ended:pane_closed" in states())
            # The unload of the script ends its graphs, with no event: its VM has gone.
            last = keep(first, closing)
            session.wait(lambda: magenta(shot(first, "kept-again")))
            ended = len(states())
            grapher.unlink()
            session.wait(lambda: not inspect(first))
            session.wait(lambda: not magenta(shot(first, "unloaded")))
            check(len(states()) == ended, "an unloaded script got on_graph_state", states()[ended:])
            check(f"{last}:ended" not in " ".join(states()), states())
            check(settings_path.read_bytes() == configured, "the configuration file changed")
            print("PASS: a graph with compute, mesh and fragment passes shows on its pane only, also under an "
                  "overlay, and ends with its run, a release, its pane and the unload of its script")
        except Exception:
            print((artifacts / "application.log").read_text(errors="replace")[-5000:], file=sys.stderr)
            raise
        finally:
            session.close()
