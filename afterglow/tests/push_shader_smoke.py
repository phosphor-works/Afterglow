#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Native acceptance of afterglow.push_shader, isolated from user terminals: a
script pushes a pack on one pane of two, and the PNGs of afterglow ctl
screenshot show it on that pane only. The other pane keeps its configured
instance and its script override, and the configuration file does not change.
The end of the command run, a release and the unload of the script each
remove the pack.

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
    artifacts = args.artifacts or Path(tempfile.mkdtemp(prefix="afterglow-push-shader-"))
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


with tempfile.TemporaryDirectory(prefix="afterglow-push-shader-") as temp:
    root = Path(temp)
    config = root / "phosphor-works/afterglow"
    read_state = install_inspector(config)
    source = Path(__file__).resolve().parents[2]
    shutil.copytree(source / "data/shaders", config / "shaders")
    # The pushed pack paints its pane: magenta with red = 1, blue with the default 0.
    tint = config / "shaders/push-tint"
    tint.mkdir()
    (tint / "metadata.json").write_text(json.dumps({
        "id": "push-tint", "name": "Push tint", "category": "Effect", "description": "Test pack",
        "fragmentShader": "effect.frag",
        "parameters": [{"id": "red", "name": "Red", "type": "float", "default": 0.0, "min": 0.0, "max": 1.0}]}))
    (tint / "effect.frag").write_text("vec4 pTerminal(vec2 uv)\n{\n    return vec4(p_red, 0.0, 1.0, 1.0);\n}\n")
    pusher = config / "scripts/pusher.luau"
    pusher.write_text('''
local held = nil
local keepPane = nil
local commands = {}
for _, name in {"hold", "keep", "release", "boost"} do
    commands[name] = { summary = name, palette = name }
end
return {
    metadata = { commands = commands },
    run_command = function(command, ev)
        if command == "hold" then
            -- Pushed for this run alone: its end releases the pack.
            local pushed, err = afterglow.await(afterglow.push_shader(ev.pane, "push-tint", { red = 1 }))
            if not pushed then return afterglow.log("PUSH_FAILED:" .. err.message) end
            afterglow.await(afterglow.log("HOLD:" .. pushed.instance))
            afterglow.sleep(4000)
            return afterglow.log("HOLD_DONE")
        elseif command == "keep" then
            -- A timer is no run: the push stays until a release or the unload.
            keepPane = ev.pane
            return afterglow.timer("keep", 10)
        elseif command == "release" then
            local done = afterglow.await(afterglow.release_shader(ev.pane, held))
            local again = afterglow.await(afterglow.release_shader(ev.pane, held))
            return afterglow.log("RELEASED:" .. tostring(done.released) .. ":" .. tostring(again.released))
        elseif command == "boost" then
            local active = afterglow.await(afterglow.shaders(ev.pane))
            local done = afterglow.await(afterglow.shader_parameters(ev.pane, active.shaders[1].instance,
                { strength = 1.2 }))
            return afterglow.log(done and "BOOSTED" or "BOOST_FAILED")
        end
        return nil
    end,
    on_timer = function(ev)
        if ev.name ~= "keep" then return nil end
        return afterglow.request("kept", afterglow.push_shader(keepPane, "push-tint"))
    end,
    on_result = function(ev)
        if ev.request_id ~= "kept" then return nil end
        if not ev.ok then return afterglow.log("KEEP_FAILED") end
        held = ev.data.instance
        return afterglow.log("KEPT:" .. held)
    end,
}
''')
    (root / ".bashrc").write_text("PS1='PUSH> '\n")
    settings = {"Terminal": {"shell": "/bin/bash", "env": {"HOME": temp}, "confirmClose": False},
                "Control": {"allowReadText": True}, "QuickTerminal": {"shortcut": ""}, "Audio": {"enabled": False},
                "Animation": {"cursor": False, "scroll": False, "splits": False},
                "Window": {"initialColumns": 90, "initialRows": 28},
                "Shaders": {"pane": ["bloom"], "params": {"bloom": {"strength": 0.1}},
                            "tabTransition": "", "paneEffects": "", "overlayTransition": ""}}
    settings_path = config / "config.json"
    settings_path.write_text(json.dumps(settings))
    configured = settings_path.read_bytes()
    with HeadlessDesktop(root) as desktop:
        env = dict(desktop.env, QT_FORCE_STDERR_LOGGING="1", QT_LOGGING_TO_CONSOLE="1",
                   QT_LOGGING_RULES="afterglow.scripts.info=true")
        session = Session(binary, env, artifacts / "application.log")
        session.start("Pushed shaders")
        ctl = session.ctl

        def log_text():
            session.log.flush()
            return (artifacts / "application.log").read_text(errors="replace")

        def logged(prefix):
            """The text after PREFIX on its last line in the log, or None."""
            lines = [line for line in log_text().splitlines() if prefix in line]
            return lines[-1].split(prefix, 1)[1].strip() if lines else None

        def inspect(pane):
            return read_state(session.run, pane)["shaders"]

        def shot(pane, name):
            """The middle pixel of the pane as its window draws it."""
            path = artifacts / f"{name}.png"
            ctl("screenshot", "--pane", pane, path, timeout=40)
            data = path.read_bytes()
            width, height = int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")
            return png_pixel(path, width // 2, height // 2)

        def tinted(rgb, red):
            return rgb[2] > 200 and rgb[1] < 80 and (rgb[0] > 200 if red else rgb[0] < 80)

        def run(pane, command):
            ctl("action", "script:pusher." + command, "--pane", pane)

        try:
            first = session.wait(lambda: json.loads(ctl("ls", "--json")))[0]["id"]
            session.wait(lambda: "PUSH>" in ctl("get-text", "--pane", first, "--screen"))
            second = int(ctl("split", "--pane", first, "--right"))
            desktop.activate()
            base = session.wait(lambda: (s := inspect(second)) and len(s) == 1 and s)[0]
            plain = shot(second, "plain")
            check(not tinted(plain, True) and not tinted(plain, False), plain)
            # The other pane's script override, which a configuration rebuild would clear.
            run(second, "boost")
            wait_for(lambda: logged("BOOSTED") is not None or logged("BOOST_FAILED") is not None)
            check(logged("BOOST_FAILED") is None, "the boost failed")
            # A push for the run of a command: on the first pane only, while the run lasts.
            run(first, "hold")
            instance = session.wait(lambda: logged("HOLD:"))
            check(logged("PUSH_FAILED:") is None, logged("PUSH_FAILED:"))
            held = inspect(first)
            check([s["instance"] for s in held][-1] == instance and held[-1]["layer"] == "text", held)
            check(tinted(shot(first, "hold-first"), True), "the pushed pack does not show")
            def kept_override():
                """The other pane: its configured instance alone, with its ID and the override."""
                other = inspect(second)
                return (len(other) == 1 and other[0]["instance"] == base["instance"]
                        and abs(other[0]["values"]["strength"] - 1.2) < 0.001)
            check(kept_override(), "the other pane changed", inspect(second))
            check(not tinted(shot(second, "hold-second"), True), "the push shows on the other pane")
            check(settings_path.read_bytes() == configured, "the configuration file changed")
            desktop.screenshot(artifacts / "hold.png")
            # The run ends: the pack goes, and the other pane keeps its instance and override.
            session.wait(lambda: logged("HOLD_DONE") is not None, timeout=15)
            session.wait(lambda: len(inspect(first)) == 1)
            session.wait(lambda: not tinted(shot(first, "after-run"), True))
            check(kept_override(), "the other pane changed", inspect(second))
            # A push of an event handler stays after its command, until the release.
            run(first, "keep")
            kept = session.wait(lambda: logged("KEPT:"))
            time.sleep(0.5)
            check(tinted(shot(first, "kept"), False), "the kept pack does not show with its default")
            check(inspect(first)[-1]["instance"] == kept, inspect(first))
            run(first, "release")
            check(session.wait(lambda: logged("RELEASED:")) == "true:false", logged("RELEASED:"))
            session.wait(lambda: not tinted(shot(first, "released"), False))
            # The unload of the script releases what it pushed.
            run(first, "keep")
            session.wait(lambda: logged("KEPT:") != kept)
            session.wait(lambda: tinted(shot(first, "kept-again"), False))
            pusher.unlink()
            session.wait(lambda: len(inspect(first)) == 1)
            session.wait(lambda: not tinted(shot(first, "unloaded"), False))
            # The unload also released the override that the script gave the other pane. Its instance stays.
            other = inspect(second)
            check(len(other) == 1 and other[0]["instance"] == base["instance"]
                  and abs(other[0]["values"]["strength"] - 0.1) < 0.001, "the other pane changed", other)
            check(settings_path.read_bytes() == configured, "the configuration file changed")
            print("PASS: a push shows on its pane only, ends with its run, a release and an unload, keeps the other "
                  "pane's instance and override, and leaves the configuration file as it was")
        except Exception:
            print((artifacts / "application.log").read_text(errors="replace")[-5000:], file=sys.stderr)
            raise
        finally:
            session.close()
