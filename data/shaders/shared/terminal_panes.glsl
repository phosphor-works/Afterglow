// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// The panes of the window, and the pane overview, for TERMINAL shaders.
// Every pass can read the block; it serves window shaders, which see the
// whole window but not where its panes are, the overview shader
// (Shaders.overview), which runs only while the overview shows, the tab
// transition and pane effects shaders, and the overlay transition shader.
//
// Panes are cards in tab order, and in layout order within a tab: the order
// of pane rotation and of the overview's arrow keys. While the overview is
// closed, the cards are the current tab's panes. While it shows, they are the
// panes of every tab. Rectangles are in window pixels, each in its
// own tab's layout.
//
// Read a card's pixels with paneTexel(): the current tab's panes come from the
// window shader's input, other tabs from images Afterglow renders while the
// overview shows. The highlighted pane's tab is at full resolution; the others
// are smaller. paneTexel() is for the passes whose input is the window:
// window, overview, tab transition and pane effects. In a layer, pane or
// overlay transition pass the input is one pane, and paneTexel() reads the
// wrong place.
//
// The overview opens with the pane_overview action. Afterglow eases its
// motion with Animation.overviewCurve, so shaders read positions, not ages.
// An overview pack that draws cards of its own layout defines
// pOverviewCard(p), the card under a window pixel: Afterglow picks one pixel
// with it to find the card under the mouse. See docs/SHADER-API.md.
//
// A tab switch runs the tab transition shader (Shaders.tabTransition) over
// the new tab while uTabTransition.w is 1. The tab being left keeps running:
// read it with previousTabTexel(). Animation.tabCurve eases the progress.
//
// An overlay fading in or out runs the overlay transition shader
// (Shaders.overlayTransition) over its pane, not over the window: see
// overlayTransitionActive().
//
// Splitting and closing panes run the pane effects shader (Shaders.paneEffects)
// while a pane opens or closes. paneOpening() says how far each card has opened and
// from which edge. A closed pane's last frame stays in uTabImage, at its old
// place, while it closes: read it with closingPaneTexel(). The progress of
// both is linear over Animation.paneEffectDuration; shaders ease it.
// A pane whose shell moves to another host, user or container (OSC 3008,
// such as afterglow ssh) changes context, linearly over
// Animation.contextDuration; the shader also runs on frames drawn while any
// pane is away from here, so it can mark those panes. Scripts play effects
// over a pane with afterglow.pulse(), read through panePulse().
//
// Each of these events has a seed beside its progress or age, a random value
// in [0, 1): overviewSeed(), highlightSeed(), tabTransitionSeed(),
// overlayTransitionSeed(), paneOpenSeed(), paneContextSeed(), panePulseSeed()
// and closingPaneSeed(). See SEEDS in terminal_uniforms.glsl.

#ifndef AFTERGLOW_TERMINAL_PANES_GLSL
#define AFTERGLOW_TERMINAL_PANES_GLSL

layout(std140, binding = 19) uniform TerminalPanes {
    ivec4 uPaneState;      // offset 0     .x cards, .y focused card (-1 for none), .z highlighted card
                           //              (-1 for none): while the overview closes, the card it closes onto,
                           //              .w 1 while the overview is open, 0 while closed or closing
    vec4 uOverview;        // offset 16    .x how far the overview is open: 0 the flat window, 1 open
                           //                 (a spring can overshoot), .y the highlight's position in cards:
                           //                 fractional while it moves, and counting on past the last card
                           //                 when it wraps around (take it modulo paneCount()), .z seconds since the overview
                           //                 opened or closed, .w seconds since the highlight moved
                           //                 (both 1e6 if never)
    ivec4 uTabState;       // offset 32    .x tabs with cards, .y the current tab's index, .z the card
                           //              that the highlight last left (-1 for none)
    vec4 uTabTransition;   // offset 48    .x progress: 0 the tab being left, 1 the new tab (a spring
                           //                 can overshoot), .y direction: 1 toward a tab on the
                           //                 right, -1 toward one on the left, .z seconds since it
                           //                 started, .w 1 while it runs
    vec4 uClosedRect;      // offset 64    the pane closing, in window px (x, y, w, h)
    vec4 uClosed;          // offset 80    .x how far it has closed: 0 just closed, 1 gone, .y 1 while it shows
    vec4 uPaneArea;        // offset 96    where each tab lays out its panes, in window px (x, y, w, h)
    vec4 uOverviewArea;    // offset 112   where the overview can draw its cards, in window px: the window
                           //              less the tab bar, the docks that stay over the overview and the
                           //              strip of the bottom badges
    vec4 uPaneSeeds;       // offset 128   seeds in [0, 1) of: .x the overview's open or close (with
                           //              uOverview.z), .y the highlight's move (with uOverview.w), .z the
                           //              tab switch, .w the closing pane; 0 when none
};                         // total 144 bytes

// One card. The cards are a storage buffer, so a window can have any number
// of them. Read them through the functions below, not the buffer.
struct TerminalPaneCard {
    vec4 rect;             // offset 0     the card's pane in window px (x, y, w, h)
    vec4 source;           // offset 16    where its pixels are: a uv rectangle (x, y, w, h) in its source
    ivec4 tab;             // offset 32    .x its tab's index, .y source: 0 the input, 1 uTabImage,
                           //              2 uTabAtlas, .z its index within its tab
    vec4 life;             // offset 48    .x how far it has opened: 0 just split, 1 open, .y the edge it
                           //              opened from: 0 none, 1 left, 2 top, 3 right, 4 bottom,
                           //              .z how far its last context change has run: 0 just changed,
                           //              1 settled, .w its context: 0 here, 1 remote, 2 elevated,
                           //              3 a container
    vec4 pulse;            // offset 64    a script's afterglow.pulse: .x how far it has run: 0 just
                           //              started, 1 done, .y the effect: 0 none, 1 portal, 2 flash,
                           //              3 shake, 4-255 for packs to define, .z a palette index;
                           //              .w the pane's context before its last change (as life.w)
    vec4 seeds;            // offset 80    seeds in [0, 1) of: .x its opening, .y its last context change,
                           //              .z its pulse; 0 when none; .w 0
};                         // total 96 bytes

// At least one card long, and at least paneCount() cards long.
layout(std430, binding = 22) restrict readonly buffer TerminalPaneCards {
    TerminalPaneCard uPaneCards[];
};

// A window-sized image, laid out like the window. In the overview, the
// highlighted card's tab when it is not current. In a tab transition, the tab
// being left. While a pane closes, its last frame at its old place. In an
// overlay transition, the panes under the fading overlays, at their places.
// The overview, a tab switch and a closing pane take it first: while one of
// them has it, the overlay transition does not run.
layout(binding = 20) uniform sampler2D uTabImage;
layout(binding = 21) uniform sampler2D uTabAtlas; // the overview's other tabs, smaller

int paneCount() {
    return uPaneState.x;
}

// The buffer index of a card: an index outside the cards reads the nearest
// card. The buffer holds at least paneCount() cards, and at least one.
int paneSlot(int pane) {
    return clamp(pane, 0, max(uPaneState.x - 1, 0));
}

vec4 paneRect(int pane) {
    return uPaneCards[paneSlot(pane)].rect;
}

// Every tab lays its panes out in this rectangle, so a card's paneRect() is
// inside it. The window docks and the tab bar are outside it.
vec4 paneArea() {
    return uPaneArea;
}

// The part of the window where the overview can draw its cards: the tab
// bar, the window docks that stay over the overview and the bottom badges
// (the key-mode badge) are outside it. The docks that hide in the overview
// are inside it.
vec4 overviewArea() {
    return uOverviewArea;
}

int paneTab(int pane) {
    return uPaneCards[paneSlot(pane)].tab.x;
}

int currentTab() {
    return uTabState.y;
}

bool paneInCurrentTab(int pane) {
    return paneTab(pane) == currentTab();
}

// A card's pixels at uv, from (0, 0) at its top-left to (1, 1).
vec4 paneTexel(int pane, vec2 uv) {
    pane = paneSlot(pane);
    vec4 source = uPaneCards[pane].source;
    int kind = uPaneCards[pane].tab.y;
    // Stay half a texel inside the card: the sampler filters linearly, so a
    // sample on the card's edge would take in the neighbouring pane or tile.
    ivec2 size = kind == 1 ? textureSize(uTabImage, 0) : kind == 2 ? textureSize(uTabAtlas, 0) : textureSize(uTerminal, 0);
    vec2 inset = min(0.5 / max(vec2(size), vec2(1.0)), source.zw * 0.5);
    vec2 at = clamp(source.xy + clamp(uv, 0.0, 1.0) * source.zw, source.xy + inset, source.xy + source.zw - inset);
    if (kind == 1) return texture(uTabImage, at);
    if (kind == 2) return texture(uTabAtlas, at);
    return texture(uTerminal, at);
}

// -1 when no card is the focused pane.
int focusedPane() {
    return uPaneState.y;
}

// -1 when no card is highlighted. While the overview closes, the card it
// closes onto.
int highlightedPane() {
    return uPaneState.z;
}

bool overviewOpen() {
    return uPaneState.w != 0;
}

float overviewAmount() {
    return uOverview.x;
}

float highlightPosition() {
    return uOverview.y;
}

// The card that the highlight last left, or -1 when it has not moved since
// the overview opened. A pack whose highlight does not pass over the cards
// between two panes fades from this card to highlightedPane().
int highlightOrigin() {
    return uTabState.z;
}

bool tabTransitionActive() {
    return uTabTransition.w != 0.0;
}

float tabTransitionProgress() {
    return uTabTransition.x;
}

float tabTransitionDirection() {
    return uTabTransition.y;
}

// The seed of the tab switch, in [0, 1). Each switch draws a new one.
float tabTransitionSeed() {
    return uPaneSeeds.z;
}

// The seed of the overview's open or close, in [0, 1). A close that starts
// while the overview still opens, or an open while it still closes, goes on
// from where the overview is and keeps the seed.
float overviewSeed() {
    return uPaneSeeds.x;
}

// The seed of the highlight's move, in [0, 1). A move while the highlight
// still moves keeps the seed.
float highlightSeed() {
    return uPaneSeeds.y;
}

// The tab being left, at a window uv.
vec4 previousTabTexel(vec2 uv) {
    return texture(uTabImage, uv);
}

// An overlay transition (Shaders.overlayTransition) runs over each pane that
// an overlay fades into or out of, after the pane shaders and before the
// window shaders. The pass's input is the pane with the overlay. The pane
// under it, with its own layer and pane shaders, is in uTabImage at its
// place in the window. True in every pass of that pack, its buffer passes
// too, and false in every other pass.
bool overlayTransitionActive() {
    return uOverlayTransition.w != 0.0;
}

// 0 the pane under the overlay, 1 the overlay.
float overlayTransitionProgress() {
    return uOverlayTransition.x;
}

// The seed of the fade, in [0, 1). A fade out that starts while the fade in
// still runs goes on from where it is and keeps the seed.
float overlayTransitionSeed() {
    return uOverlayTransition.y;
}

// The pane under the overlay, at this pass's canvas uv.
vec4 overlayHostTexel(vec2 uv) {
    // Stay half a pixel inside the pane, as paneTexel() does: the sampler
    // filters linearly, so a sample on the pane's edge or past it would take
    // in a divider or the next pane. A pixel centre inside the pane is a texel
    // centre of the image, so it reads exactly that texel.
    vec2 inset = min(vec2(0.5), uTerminalRect.zw * 0.5);
    vec2 at = clamp(uTerminalRect.xy + uv * uTerminalRect.zw, uTerminalRect.xy + inset,
                    uTerminalRect.xy + uTerminalRect.zw - inset);
    return texture(uTabImage, at / uWindowSize);
}

float paneOpening(int pane) {
    return uPaneCards[paneSlot(pane)].life.x;
}

int paneOpenEdge(int pane) {
    return int(uPaneCards[paneSlot(pane)].life.y + 0.5);
}

// 0 here, 1 remote, 2 elevated, 3 a container.
int paneContext(int pane) {
    return int(uPaneCards[paneSlot(pane)].life.w + 0.5);
}

// How far the pane's last context change has run: 0 just changed, 1 settled.
float paneContextChange(int pane) {
    return uPaneCards[paneSlot(pane)].life.z;
}

// The context before the last change, to blend from while it runs: a pane
// that comes back here still shows where it was.
int panePreviousContext(int pane) {
    return int(uPaneCards[paneSlot(pane)].pulse.w + 0.5);
}

// A script's pulse: how far it has run (1 when done or none).
float panePulse(int pane) {
    vec4 p = uPaneCards[paneSlot(pane)].pulse;
    return p.y > 0.5 ? p.x : 1.0;
}

int panePulseEffect(int pane) {
    return int(uPaneCards[paneSlot(pane)].pulse.y + 0.5);
}

vec3 panePulseColor(int pane) {
    return uPalette[clamp(int(uPaneCards[paneSlot(pane)].pulse.z + 0.5), 0, 255)].rgb;
}

// The seeds of the card's opening, its last context change and its pulse, in
// [0, 1). Each split, change and pulse draws a new one; 0 when none.
float paneOpenSeed(int pane) {
    return uPaneCards[paneSlot(pane)].seeds.x;
}

float paneContextSeed(int pane) {
    return uPaneCards[paneSlot(pane)].seeds.y;
}

float panePulseSeed(int pane) {
    return uPaneCards[paneSlot(pane)].seeds.z;
}

bool closingPaneActive() {
    return uClosed.y != 0.0;
}

float closingPaneProgress() {
    return uClosed.x;
}

// The seed of the close, in [0, 1).
float closingPaneSeed() {
    return uPaneSeeds.w;
}

vec4 closingPaneRect() {
    return uClosedRect;
}

// The closed pane's last frame, at a window uv inside closingPaneRect().
vec4 closingPaneTexel(vec2 uv) {
    return texture(uTabImage, uv);
}

#endif // AFTERGLOW_TERMINAL_PANES_GLSL
