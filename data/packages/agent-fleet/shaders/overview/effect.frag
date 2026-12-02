// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Agent Fleet Overview: the pane overview of flat_overview.glsl, for the
// fleet. Each tab is a small picture of its panes, each pane in its real
// place, so the status header of each agent pane shows on its card. The
// number chip goes in the bottom corner, off that header. The chip of the
// highlighted card takes a blue tint and its number the first color of the
// gradient, which also colors the rim and the halo.

#include <phosphor_spectrum.glsl>

#define OVERVIEW_TINT(t) spectrum(t)
#define OVERVIEW_GLOW p_glow
#define OVERVIEW_REACH p_reach
#define OVERVIEW_NUMBER_BOTTOM
#define OVERVIEW_CHIP(focus) vec4(mix(vec3(0.05, 0.06, 0.09), vec3(0.08, 0.14, 0.22), focus), 0.85)
#define OVERVIEW_DIGIT(focus) mix(mix(uForegroundColor.rgb, vec3(1.0), 0.45), spectrum(0.0), focus)

#include <flat_overview.glsl>

vec4 pTerminal(vec2 uv) {
    return flatOverview(uv);
}
