-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copy into ~/.config/phosphor-works/afterglow/scripts. Needs compute (Shaders.compute).
-- Draws the system load as a glowing bar graph behind the text of a pane:
--   aglow run load-glow load-glow [on|off]
-- A render graph (docs/SCRIPTING.md, "Render graphs") with a storage buffer
-- that the script writes each second, a compute pass that smooths it, a
-- target with feedback that keeps the glow, and uniforms that the script sets.
local SAMPLES = 128

-- Compute: a 5-tap mean of the samples, eased toward each new value.
local SMOOTH = [[
#include "common"
void pCompute(uvec3 id)
{
    int i = int(id.x);
    float sum = 0.0;
    for (int k = -2; k <= 2; ++k)
        sum += raw.values[clamp(i + k, 0, SAMPLES - 1)];
    smoothed.values[i] = mix(smoothed.values[i], sum / 5.0, 0.2);
}
]]

-- Fragment: the bars, the newest on the right, over the last frame's glow.
local GLOW = [[
#include "common"
vec4 pTerminal(vec2 uv)
{
    int i = clamp(int(uv.x * float(SAMPLES)), 0, SAMPLES - 1);
    float level = smoothed.values[i] / max(u_peak, 1e-3);
    float bar = smoothstep(0.0, 0.02, level - (1.0 - uv.y));
    vec4 before = texture(in_before, uv) * exp(-iTimeDelta / u_decay);
    return max(before, vec4(u_color.rgb, 1.0) * bar);
}
]]

-- Fragment: the background of the pane, with the glow added in linear light.
local COMPOSE = [[
vec4 pTerminal(vec2 uv)
{
    vec4 ground = toLinearPremultiplied(texture(in_ground, uv));
    vec3 glow = texture(in_glow, uv).rgb * u_strength;
    return toSrgbPremultiplied(vec4(ground.rgb + glow * ground.a, ground.a));
}
]]

local SPEC = {
    chain = "background",
    includes = { common = `#define SAMPLES {SAMPLES}\n` },
    uniforms = {
        peak = { type = "float", default = 1, min = 0.01, max = 1024 },
        decay = { type = "float", default = 1.5, min = 0.05, max = 10, label = "Glow time" },
        strength = { type = "float", default = 0.25, min = 0, max = 1, label = "Glow strength" },
        color = { type = "color", default = "#22d3ee", label = "Glow color" },
    },
    buffers = {
        raw = { bytes = SAMPLES * 4, layout = "float values[];" },
        smoothed = { bytes = SAMPLES * 4, layout = "float values[];" },
    },
    targets = {
        glow = { scale = 0.5, feedback = true },
    },
    passes = {
        { name = "smooth", kind = "compute", code = SMOOTH, invocations = { SAMPLES, 1, 1 },
          reads = { "raw" }, writes = { "smoothed" } },
        { name = "glow", kind = "fragment", code = GLOW, output = "glow", reads = { "smoothed" },
          inputs = { before = afterglow.graph_input.previous("glow") } },
        { name = "compose", kind = "fragment", code = COMPOSE, output = "out",
          inputs = { ground = afterglow.graph_input.terminal(), glow = afterglow.graph_input.target("glow") } },
    },
    frame_rate = 1, -- on_graph_frame each second: a new sample
}

-- By graph ID: the pane and the samples, the oldest first.
local graphs: { [number]: { pane: number, history: buffer } } = {}

local function graphOf(pane: number): number?
    for graph, entry in graphs do
        if entry.pane == pane then
            return graph
        end
    end
    return nil
end

return {
    metadata = {
        name = "Load glow",
        commands = {
            ["load-glow"] = {
                summary = "Draw the system load behind the text of this pane",
                usage = "[on|off]",
                palette = "Toggle Load Glow",
            },
        },
    },
    run_command = function(command, ev)
        if command ~= "load-glow" or not ev.pane then
            return nil
        end
        local current = graphOf(ev.pane.id)
        local wanted = ev.args[1] or (if current then "off" else "on")
        if wanted == "off" then
            if current then
                graphs[current] = nil
                return afterglow.graph_release(current)
            end
            return nil
        end
        if current then
            return nil
        end
        local made, err = afterglow.await(afterglow.graph(ev.pane, SPEC, { lifetime = "script" }))
        if not made then
            return { afterglow.output_error(ev, `load-glow: {err.message}\n`), afterglow.exit(ev, 1) }
        end
        graphs[made.graph] = { pane = ev.pane.id, history = buffer.create(SAMPLES * 4) }
        return nil
    end,
    on_graph_frame = function(ev)
        local entry = graphs[ev.graph]
        if not entry then
            return nil
        end
        local file = afterglow.await(afterglow.read_file(`loadavg-{ev.graph}`, "/proc/loadavg", { max_bytes = 128 }))
        local load = if file then tonumber(string.match(file.text, "^(%S+)")) or 0 else 0
        local history = entry.history
        buffer.copy(history, 0, history, 4, (SAMPLES - 1) * 4) -- drop the oldest sample
        buffer.writef32(history, (SAMPLES - 1) * 4, load)
        local peak = 1
        for i = 0, SAMPLES - 1 do
            peak = math.max(peak, buffer.readf32(history, i * 4) * 1.25)
        end
        -- The whole history each time: a graph that was reset gets it all back.
        return afterglow.graph_frame(ev.graph, {
            uniforms = { peak = peak },
            writes = { { buffer = "raw", offset = 0, data = history } },
        })
    end,
    on_graph_state = function(ev)
        if ev.state == "ended" then
            graphs[ev.graph] = nil
        end
        return nil
    end,
}
