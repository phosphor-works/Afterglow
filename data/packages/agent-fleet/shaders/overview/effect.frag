// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Agent Fleet Overview: full-window mission-control overview grid.
// Built on the same card architecture as flat_overview.glsl, with one critical
// enhancement for sidebars/docks using hide_in_overview: cards lay out centered
// and full-scale across the entire window regardless of paneArea insets, while
// still animating smoothly from each pane's real rect at overviewAmount() == 0.

#include <phosphor_spectrum.glsl>
#include <terminal_panes.glsl>
#include <rim.glsl>

struct FleetLayout {
    int tabs;
    int columns;
    int rows;
    vec2 cell;
    float scale;
    vec2 areaCenter;
    vec2 areaSize;
};

float sdRoundBox(vec2 p, vec2 b, float r)
{
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

FleetLayout fleetTabGrid(int n)
{
    vec2 res = iResolution;
    // Compute the bounding box of the pane area from card rects so that hidden
    // window docks (such as fleet_sidebar) do not skew card centering or shrink cards.
    vec2 bmin = vec2(1e9);
    vec2 bmax = vec2(-1e9);
    int firstTab = paneTab(0);
    for (int i = 0; i < n; ++i) {
        if (paneTab(i) == firstTab) {
            vec4 r = paneRect(i);
            bmin = min(bmin, r.xy);
            bmax = max(bmax, r.xy + r.zw);
        }
    }
    vec2 areaSize = max(bmax - bmin, vec2(1.0));
    vec2 areaCenter = (bmin + bmax) * 0.5;

    FleetLayout g;
    g.tabs = max(paneTab(n - 1) - firstTab + 1, 1);
    g.columns = 1;
    while (g.columns * g.columns < g.tabs) ++g.columns;
    g.rows = (g.tabs + g.columns - 1) / g.columns;
    // Reserve modest bottom breathing room so the key-mode badge never overlaps bottom cards.
    float badgePad = min(40.0, res.y * 0.06);
    vec2 usable = vec2(res.x * (1.0 - 2.0 * p_margin), max(1.0, res.y * (1.0 - 2.0 * p_margin) - badgePad));
    g.cell = usable / vec2(float(g.columns), float(g.rows));
    g.scale = min(g.cell.x / areaSize.x, g.cell.y / areaSize.y) * (g.tabs > 1 ? 1.0 - p_tabGap : 1.0);
    g.areaCenter = areaCenter;
    g.areaSize = areaSize;
    return g;
}

struct Highlight {
    int from;
    int to;
    float toAmount;
};

Highlight fleetHighlight(int n)
{
    Highlight h;
    h.to = -1;
    h.toAmount = 0.0;
    int target = highlightedPane();
    h.from = target >= 0 ? target : focusedPane();
    if (target < 0 || n < 2 || !overviewOpen()) return h;
    float position = mod(highlightPosition(), float(n));
    int origin = highlightOrigin();
    if (origin >= 0 && origin < n && origin != target) {
        float left = abs(position - float(target));
        left = min(left, float(n) - left);
        float whole = abs(float(origin - target));
        whole = max(min(whole, float(n) - whole), left);
        float arrived = clamp(1.0 - left / whole, 0.0, 1.0);
        if (arrived < 1.0) {
            h.from = origin;
            h.to = target;
            h.toAmount = arrived;
        }
        return h;
    }
    h.from = min(int(floor(position)), n - 1);
    h.toAmount = clamp(position - float(h.from), 0.0, 1.0);
    if (h.toAmount > 0.0) h.to = (h.from + 1) % n;
    return h;
}

float focusOf(int i, Highlight h)
{
    return i == h.from ? 1.0 - h.toAmount : i == h.to ? h.toAmount : 0.0;
}

vec4 cardRect(int i, FleetLayout g, float a, float focus)
{
    vec2 res = iResolution;
    vec4 r = paneRect(i);
    vec4 inWindow = vec4(r.x + float(paneTab(i) - currentTab()) * res.x, r.yzw);

    int tab = paneTab(i) - paneTab(0);
    int row = tab / g.columns;
    int inRow = row == g.rows - 1 ? g.tabs - row * g.columns : g.columns;
    vec2 slot = vec2(float(tab % g.columns) - float(inRow - 1) * 0.5, float(row) - float(g.rows - 1) * 0.5);
    float badgePad = min(40.0, res.y * 0.06);
    vec2 gridCenter = vec2(res.x * 0.5, res.y * 0.5 - badgePad * 0.5);
    vec2 center = gridCenter + slot * g.cell + (r.xy + r.zw * 0.5 - g.areaCenter) * g.scale;

    vec2 size = max(r.zw * g.scale - p_gap, vec2(1.0));
    size += min(size * p_lift, vec2(p_gap)) * focus;
    vec2 centerNow = mix(inWindow.xy + inWindow.zw * 0.5, center, a);
    vec2 sizeNow = max(mix(inWindow.zw, size, a), vec2(1.0));
    return vec4(centerNow - sizeNow * 0.5, sizeNow);
}

float digit(vec2 p, int value, float aa)
{
    const int Segments[10] = int[10](0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F);
    const vec4 Boxes[7] = vec4[7](
        vec4(0.5, 0.12, 0.30, 0.09), vec4(0.84, 0.5, 0.09, 0.30), vec4(0.84, 1.3, 0.09, 0.30),
        vec4(0.5, 1.68, 0.30, 0.09), vec4(0.16, 1.3, 0.09, 0.30), vec4(0.16, 0.5, 0.09, 0.30),
        vec4(0.5, 0.9, 0.30, 0.09));
    int bits = Segments[clamp(value, 0, 9)];
    float d = 1e9;
    for (int s = 0; s < 7; ++s) {
        if ((bits & (1 << s)) != 0) d = min(d, sdRoundBox(p - Boxes[s].xy, Boxes[s].zw, 0.06));
    }
    return clamp(0.5 - d / aa, 0.0, 1.0);
}

vec4 shadeCard(int i, vec4 rect, vec2 pixel, float sd, float focus, float shown)
{
    vec2 cardUv = (pixel - rect.xy) / rect.zw;
    float shrink = paneRect(i).z / rect.z;
    vec2 texel = 1.0 / rect.zw;
    vec4 color;
    if (shrink > 3.0 && uPaneTab[clamp(i, 0, 31)].y != 2) {
        color = vec4(0.0);
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x)
                color += paneTexel(i, cardUv + texel * ((vec2(float(x), float(y)) + 0.5) / 4.0 - 0.5));
        }
        color /= 16.0;
    } else if (shrink > 1.25) {
        vec2 spread = 0.25 * texel;
        color = 0.25 * (paneTexel(i, cardUv + spread * vec2(-1.0, -1.0)) + paneTexel(i, cardUv + spread * vec2(1.0, -1.0))
                      + paneTexel(i, cardUv + spread * vec2(-1.0, 1.0)) + paneTexel(i, cardUv + spread * vec2(1.0, 1.0)));
    } else {
        color = paneTexel(i, cardUv);
    }
    color.rgb *= mix(1.0, mix(p_otherBrightness, 1.0, focus), shown);

    if (p_numbers > 0.5 && i < 9) {
        // Place the number badge at the bottom-right corner so it never covers the pane's top status header.
        float size = clamp(rect.w * 0.085, 16.0, 28.0);
        vec2 chip = vec2(rect.x + rect.z - size * 0.85, rect.y + rect.w - size * 0.85);
        float disc = clamp(0.5 - sdRoundBox(pixel - chip, vec2(size * 0.5), size * 0.24), 0.0, 1.0) * shown;
        if (disc > 0.0) {
            float cell = size * 0.42;
            float glyph = digit((pixel - chip) / cell + vec2(0.5, 0.9), i + 1, 1.0 / cell);
            vec3 chipBg = focus > 0.5 ? vec3(0.08, 0.14, 0.22) : vec3(0.05, 0.06, 0.09);
            vec3 glyphFg = focus > 0.5 ? spectrum(0.0) : mix(uForegroundColor.rgb, vec3(1.0), 0.45);
            color = mix(color, vec4(chipBg, 1.0), disc * 0.85);
            color = mix(color, vec4(glyphFg, 1.0), glyph * disc);
        }
    }

    float inside = -sd;
    float line = 1.0 - smoothstep(0.5, 1.5, inside);
    color = mix(color, vec4(uForegroundColor.rgb, 1.0), line * p_outline * (1.0 - focus) * shown);
    vec3 tint = spectrum((pixel.x - rect.x) / max(rect.z, 1.0));
    color = coverWith(color, tint, (1.0 - smoothstep(p_rimWidth - 0.5, p_rimWidth + 0.5, inside)) * p_rim * focus * shown);
    return color;
}

bool cardAt(int i, FleetLayout g, float a, float focus, float shown, vec2 pixel, float reach, out vec4 rect, out float sd)
{
    rect = cardRect(i, g, a, focus);
    vec2 halfSize = rect.zw * 0.5;
    vec2 local = pixel - rect.xy - halfSize;
    if (any(greaterThan(abs(local), halfSize + reach))) return false;
    sd = sdRoundBox(local, halfSize, min(p_corner * shown, min(halfSize.x, halfSize.y)));
    return true;
}

vec4 pTerminal(vec2 uv)
{
    float a = overviewAmount();
    int n = min(paneCount(), 32);
    if (n == 0 || a <= 0.0005) return terminalTexel(uv);
    float shown = clamp(a, 0.0, 1.0);
    vec2 pixel = terminalPixel(uv);
    FleetLayout g = fleetTabGrid(n);

    vec4 baseBg = vec4(uBackgroundColor.rgb, 1.0) * uBackgroundColor.a;
    vec4 deep = vec4(uBackgroundColor.rgb * (1.0 - p_backdropDim), 1.0) * uBackgroundColor.a;
    vec4 color = mix(baseBg, deep, shown);

    float otherCloseFade = overviewOpen() ? 1.0 : smoothstep(0.15, 0.90, shown);

    Highlight h = fleetHighlight(n);
    vec3 halo = vec3(0.0);
    for (int i = 0; i < n; ++i) {
        vec4 rect;
        float sd;
        if (i == h.from || i == h.to) {
            float focus = focusOf(i, h);
            if (!cardAt(i, g, a, focus, shown, pixel, p_reach * 6.0, rect, sd)) continue;
            vec3 tint = spectrum((pixel.x - rect.x) / max(rect.z, 1.0));
            halo += tint * exp(-max(sd, 0.0) / max(p_reach, 1.0)) * p_glow * focus * shown;
            continue;
        }
        float cardAlpha = paneTab(i) == currentTab() ? 1.0 : otherCloseFade;
        if (cardAlpha <= 0.001) continue;
        if (!cardAt(i, g, a, 0.0, shown, pixel, 1.0, rect, sd)) continue;
        float coverage = clamp(0.5 - sd, 0.0, 1.0) * cardAlpha;
        if (coverage > 0.0) color = mix(color, shadeCard(i, rect, pixel, sd, 0.0, shown), coverage);
    }
    color = addLight(color, halo * max(color.a, 0.5));
    for (int k = 0; k < 2; ++k) {
        int i = k == 0 ? h.from : h.to;
        if (i < 0 || i >= n) continue;
        float focus = focusOf(i, h);
        vec4 rect;
        float sd;
        if (!cardAt(i, g, a, focus, shown, pixel, 1.0, rect, sd)) continue;
        float coverage = clamp(0.5 - sd, 0.0, 1.0);
        if (coverage > 0.0) color = mix(color, shadeCard(i, rect, pixel, sd, focus, shown), coverage);
    }
    return color;
}
