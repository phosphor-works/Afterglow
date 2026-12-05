// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Shared helpers for TERMINAL shader packs. Pulls in the uniform contract
// (terminal_uniforms.glsl) and the colour helpers (terminal_color.glsl), and
// names the idioms packs would otherwise re-derive from raw uniforms. The host
// includes this file ahead of every pack stage (pTerminal(), pVertex(),
// pMesh(), the pointer map pPointerMap() and the overview card test
// pOverviewCard()), so a pack needs no includes of its own. Buffers, audio,
// the previous text frame, mesh scenes and the
// window's panes are opt-in modules: terminal_multipass.glsl,
// terminal_audio.glsl, terminal_history.glsl, terminal_scene.glsl and
// terminal_panes.glsl.

#ifndef AFTERGLOW_TERMINAL_LIB_GLSL
#define AFTERGLOW_TERMINAL_LIB_GLSL

#include <terminal_uniforms.glsl>
#include <terminal_color.glsl>

// A canvas coordinate in canvas pixels, and back.
vec2 terminalPixel(vec2 uv) {
    return uv * iResolution;
}

vec2 terminalUv(vec2 pixel) {
    return pixel / iResolution;
}

// The canvas's own content at `uv`.
vec4 terminalTexel(vec2 uv) {
    return texture(uTerminal, uv);
}

// The pane's grid, without the docks of the pane, in canvas uv: (left, top, right, bottom).
// The docks are in the layers too. The whole canvas outside a pane.
vec4 gridUvRect() {
    return vec4(uGridRect.xy - uTerminalRect.xy, uGridRect.xy + uGridRect.zw - uTerminalRect.xy)
        / uTerminalRect.zwzw;
}

// `uv` is in the pane's grid, and not in a dock of the pane.
bool insideGrid(vec2 uv) {
    vec4 grid = gridUvRect();
    return all(greaterThanEqual(uv, grid.xy)) && all(lessThan(uv, grid.zw));
}

bool cursorVisible() {
    return uCursorState.z != 0;
}

bool paneFocused() {
    return uCursorState.w != 0;
}

vec2 cursorCenter() {
    return uCursorRect.xy + uCursorRect.zw * 0.5;
}

vec2 previousCursorCenter() {
    return uPreviousCursorRect.xy + uPreviousCursorRect.zw * 0.5;
}

float cursorAge() {
    return uEventAges.x;
}

float focusAge() {
    return uEventAges.y;
}

// The seeds of the last cursor move and the last focus change, in [0, 1): 0
// when never. See SEEDS in terminal_uniforms.glsl.
float cursorSeed() {
    return uEventAges.z;
}

float focusSeed() {
    return uEventAges.w;
}

float signalValue(int channel) {
    return uSignal[clamp(channel, 0, 7)].x;
}

float signalAge(int channel) {
    return uSignal[clamp(channel, 0, 7)].y;
}

// The seed of the set that gave the channel its value, in [0, 1): 0 when never set.
float signalSeed(int channel) {
    return uSignal[clamp(channel, 0, 7)].z;
}

// TIME. These read the full clock (iTimeHi + iTime), so nothing jumps when
// iTime wraps every 1024 seconds.
//
// timeAngle(rate) is the angle `rate` radians per second have turned, for
// sin() and cos() of a rotation or a wave. It equals the full clock times
// `rate` up to whole turns, and keeps full precision however long the
// window runs. Use it only through a periodic function.
float timeAngle(float rate) {
    const float tau = 6.28318530718;
    float wraps = iTimeHi / 1024.0;
    return mod(wraps * mod(1024.0 * rate, tau), tau) + iTime * rate;
}

// timeCycle(period) is the full clock's position in a cycle of `period`
// seconds, 0 to 1: the continuous fract(time / period).
float timeCycle(float period) {
    float wraps = iTimeHi / 1024.0;
    return fract(fract(wraps * fract(1024.0 / period)) + iTime / period);
}

// timeSeconds() is the full clock, for a drift that never repeats, such as a
// noise offset. A float loses precision as the clock grows: its step is about
// 0.5 ms after two hours, 8 ms after a day and 62 ms after a week. A rotation,
// an orbit or a wave built on it moves in visible steps after a few days, so
// anything periodic uses timeAngle() or timeCycle().
float timeSeconds() {
    return iTimeHi + iTime;
}

vec3 paletteColor(int index) {
    return uPalette[clamp(index, 0, 255)].rgb;
}

// For a pack's vertex stage (metadata `vertexShader`): the undeformed canvas
// quad's clip position at `uv`. pVertex(uv) returns this to draw the canvas
// as is, and the host then places the canvas in its render target.
vec4 terminalQuadPosition(vec2 uv) {
    return vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}

#endif // AFTERGLOW_TERMINAL_LIB_GLSL
