// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Agent Fleet Rim: pane-chain status shader driven by uSignal[0]:
//   0 = idle, 1 = working, 2 = blocked (needs input), 3 = done, 4 = error.
// Reads only signalValue(0) and signalAge(0) so Afterglow animates the
// transition burst for settleSeconds and then sleeps at zero GPU cost.

vec3 stateColor(int s)
{
    if (p_followTheme > 0.5) {
        if (s == 1) return paletteColor(14);
        if (s == 2) return paletteColor(11);
        if (s == 3) return paletteColor(10);
        if (s == 4) return paletteColor(9);
        return vec3(0.0);
    }
    if (s == 1) return p_workingColor.rgb;
    if (s == 2) return p_blockedColor.rgb;
    if (s == 3) return p_doneColor.rgb;
    if (s == 4) return p_errorColor.rgb;
    return vec3(0.0);
}

vec4 pTerminal(vec2 uv)
{
    vec4 base = terminalTexel(uv);
    int state = int(floor(signalValue(0) + 0.5));
    if (state <= 0 || p_strength <= 0.001) {
        return base;
    }

    vec2 px = terminalPixel(uv);
    float edge = min(min(px.x, iResolution.x - px.x), min(px.y, iResolution.y - px.y));

    float age = max(signalAge(0), 0.0);
    // Crisp flash on state transition, settling into a refined hairline indicator.
    float burst = exp(-age * 2.5);
    float settled = (state == 4) ? 0.78
                  : (state == 2) ? 0.72
                  : (state == 3) ? 0.34
                  : 0.20;
    float intensity = (settled + burst * 0.65) * p_strength;

    float lineMask = 1.0 - smoothstep(max(p_rimWidth - 0.6, 0.0), p_rimWidth + 0.6, edge);
    float glowMask = exp(-edge / max(p_glowReach, 1.0)) * (0.20 + 0.32 * burst);
    float amount = clamp((lineMask + glowMask) * intensity, 0.0, 1.0);

    vec3 tint = stateColor(state);
    // Premultiplied alpha: refined hairline bezel with soft inner ambient light.
    vec3 rgb = mix(base.rgb, tint * max(base.a, 0.88), lineMask * clamp(intensity, 0.0, 1.0));
    rgb += tint * glowMask * intensity * 0.42;
    float alpha = max(base.a, amount * 0.80);
    return vec4(rgb, alpha);
}
