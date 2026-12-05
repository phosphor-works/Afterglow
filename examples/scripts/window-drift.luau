-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copy into ~/.config/phosphor-works/afterglow/scripts. Needs compute (Shaders.compute).
-- Motes drift across the whole window and leave fading trails:
--   aglow run window-drift window-drift [under|over|off]
-- "under" (the default) is a window background graph: one simulation for the
-- window, drawn under the text of each visible pane, which goes on through a
-- split. "over" is a graph on the window chain, over the text and the gaps.
-- The motes live in a storage buffer that only the GPU writes. A compute pass
-- moves them and counts them into a grid that clears each frame, with atomics.
local MOTES = 2048
local GRID_W, GRID_H = 256, 144

local COMMON = `#define MOTES {MOTES}u\n#define GRID_W {GRID_W}u\n#define GRID_H {GRID_H}u\n`

-- Compute: move each mote in a slow flow field, then count it into its cell.
local MOVE = [[
#include "common"
float hash(uint n)
{
    n = (n << 13u) ^ n;
    n = n * (n * n * 15731u + 789221u) + 1376312589u;
    return float(n & 0x7fffffffu) / float(0x7fffffff);
}

void pCompute(uvec3 id)
{
    uint i = id.x;
    vec4 mote = motes.items[i]; // xy: the place in the window, w: the speed. Zeros at the start
    if (mote.w == 0.0)
        mote = vec4(hash(2u * i + 1u), hash(2u * i + 2u), 0.0, 0.5 + hash(3u * i + 5u));
    float t = iTime * 0.1;
    vec2 p = mote.xy;
    vec2 flow = vec2(sin(p.y * 6.0 + t * 3.0) + 0.5 * sin(p.y * 13.0 - t * 2.0),
                     cos(p.x * 5.0 - t * 2.0) + 0.5 * cos(p.x * 11.0 + t * 1.7));
    p = fract(p + flow * (u_speed * 0.06 * mote.w * min(iTimeDelta, 0.1)));
    motes.items[i] = vec4(p, 0.0, mote.w);
    uvec2 cell = min(uvec2(p * vec2(GRID_W, GRID_H)), uvec2(GRID_W - 1u, GRID_H - 1u));
    atomicAdd(light.cells[cell.y * GRID_W + cell.x], 1u);
}
]]

-- Fragment, on the window canvas: the motes of this frame over the fading trails.
local TRAIL = [[
#include "common"
vec4 pTerminal(vec2 uv)
{
    uvec2 cell = min(uvec2(uv * vec2(GRID_W, GRID_H)), uvec2(GRID_W - 1u, GRID_H - 1u));
    float count = float(light.cells[cell.y * GRID_W + cell.x]);
    vec4 before = texture(in_before, uv) * exp(-iTimeDelta / u_fade);
    return max(before, vec4(u_color.rgb, 1.0) * min(count, 3.0) / 3.0);
}
]]

-- Fragment: the trails added to the input in linear light. Under the text, the
-- input is the background of the pane that this pass draws. Over it, the window.
local SHOW = [[
vec4 pTerminal(vec2 uv)
{
    vec4 base = toLinearPremultiplied(texture(in_base, uv));
    vec3 glow = texture(in_trail, uv).rgb * u_strength;
    return toSrgbPremultiplied(vec4(base.rgb + glow * max(base.a, 0.0), base.a));
}
]]

local function specFor(mode: string)
    return {
        chain = if mode == "over" then "window" else "background",
        window_background = mode ~= "over",
        includes = { common = COMMON },
        uniforms = {
            speed = { type = "float", default = 1, min = 0, max = 5, label = "Speed" },
            fade = { type = "float", default = 2, min = 0.1, max = 10, label = "Trail time" },
            strength = { type = "float", default = if mode == "over" then 0.35 else 0.6, min = 0, max = 1,
                         label = "Strength" },
            color = { type = "color", default = "#f59e0b", label = "Color" },
        },
        buffers = {
            motes = { bytes = MOTES * 16, layout = "vec4 items[];" },
            light = { bytes = GRID_W * GRID_H * 4, layout = "uint cells[];", clear = "frame" },
        },
        targets = {
            trail = { scale = 0.5, feedback = true },
        },
        passes = {
            { name = "move", kind = "compute", code = MOVE, invocations = { MOTES, 1, 1 },
              writes = { "motes", "light" } },
            { name = "trail", kind = "fragment", code = TRAIL, output = "trail", reads = { "light" },
              inputs = { before = afterglow.graph_input.previous("trail") } },
            { name = "show", kind = "fragment", code = SHOW, output = "out",
              inputs = { base = afterglow.graph_input.terminal(), trail = afterglow.graph_input.target("trail") } },
        },
    }
end

-- By window ID: the graph of that window. A window graph belongs to the
-- window, so it stays when the pane that made it closes.
local graphs: { [number]: number } = {}

return {
    metadata = {
        name = "Window drift",
        commands = {
            ["window-drift"] = {
                summary = "Motes that drift across the whole window, under or over the text",
                usage = "[under|over|off]",
                palette = "Toggle Window Drift",
            },
        },
    },
    run_command = function(command, ev)
        if command ~= "window-drift" or not ev.pane then
            return nil
        end
        local window = ev.pane.window
        local current = graphs[window]
        local mode = ev.args[1] or (if current then "off" else "under")
        if mode ~= "under" and mode ~= "over" and mode ~= "off" then
            return { afterglow.output_error(ev, "usage: window-drift [under|over|off]\n"), afterglow.exit(ev, 2) }
        end
        if current then
            -- The chain of a graph does not change: release it, then make the new one.
            graphs[window] = nil
            afterglow.await(afterglow.graph_release(current))
        end
        if mode == "off" then
            return nil
        end
        local made, err = afterglow.await(afterglow.graph(ev.pane, specFor(mode), { lifetime = "script" }))
        if not made then
            return { afterglow.output_error(ev, `window-drift: {err.message}\n`), afterglow.exit(ev, 1) }
        end
        graphs[window] = made.graph
        return nil
    end,
    on_graph_state = function(ev)
        if ev.state == "ended" then
            for window, graph in graphs do
                if graph == ev.graph then
                    graphs[window] = nil
                end
            end
        end
        return nil
    end,
}
