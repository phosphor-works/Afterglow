// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Agent Fleet Rim: a pane shader that marks the state of the pane's agent
// with a line at the pane's edge and a halo inside it. The package sets the
// state on the signal channel that the channel parameter names:
//   0 idle (no line), 1 working, 2 blocked (needs input), 3 done, 4 error.
// Another value draws no line. The line is bright when the state changes and
// settles in settleSeconds. The pack reads only signalValue() and
// signalAge(), so Afterglow draws no frames for it after that.

#include <rim.glsl>

vec3 stateColor(int state) {
    if (p_followTheme > 0.5) {
        return state == 1 ? paletteColor(14) : state == 2 ? paletteColor(11) : state == 3 ? paletteColor(10) : paletteColor(9);
    }
    return state == 1 ? p_workingColor.rgb : state == 2 ? p_blockedColor.rgb : state == 3 ? p_doneColor.rgb : p_errorColor.rgb;
}

vec4 pTerminal(vec2 uv) {
    vec4 base = terminalTexel(uv);
    int channel = int(p_channel + 0.5);
    int state = int(floor(signalValue(channel) + 0.5));
    if (state < 1 || state > 4 || p_strength <= 0.001) return base;

    // A flash when the state changes, which settles to a level for the state:
    // the states that need the user stay brighter.
    float burst = exp(-max(signalAge(channel), 0.0) * 2.5);
    float settled = state == 4 ? 0.78 : state == 2 ? 0.72 : state == 3 ? 0.34 : 0.20;
    float intensity = (settled + burst * 0.65) * p_strength;
    float inside = rimDistance(terminalPixel(uv), vec4(vec2(0.0), iResolution));
    return drawRim(base, stateColor(state), inside, p_rimWidth, clamp(intensity, 0.0, 1.0), p_glowReach,
                   (0.20 + 0.32 * burst) * intensity * 0.42);
}
