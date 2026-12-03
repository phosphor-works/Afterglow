// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/Snapshot.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <utility>

namespace AfterglowRender {

using namespace AfterglowVt;

namespace {

/// WCAG relative luminance.
double luminance(Rgb c)
{
    auto channel = [](std::uint8_t v) {
        const double s = v / 255.0;
        return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * channel(c.r) + 0.7152 * channel(c.g) + 0.0722 * channel(c.b);
}

double contrast(double a, double b)
{
    return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

/// @p fg moved towards white or black, whichever stands out more from
/// @p bg, just far enough to reach @p minimum.
Rgb withContrast(Rgb fg, Rgb bg, double minimum)
{
    const double lb = luminance(bg);
    if (contrast(luminance(fg), lb) >= minimum) {
        return fg;
    }
    const Rgb target = contrast(1.0, lb) >= contrast(0.0, lb) ? Rgb{255, 255, 255} : Rgb{0, 0, 0};
    auto mix = [&](double t) {
        auto ch = [t](std::uint8_t a, std::uint8_t b) {
            return std::uint8_t(std::lround(a + (b - a) * t));
        };
        return Rgb{ch(fg.r, target.r), ch(fg.g, target.g), ch(fg.b, target.b)};
    };
    double lo = 0.0;
    double hi = 1.0;
    for (int i = 0; i < 10; ++i) {
        const double mid = (lo + hi) / 2;
        (contrast(luminance(mix(mid)), lb) >= minimum ? hi : lo) = mid;
    }
    return mix(hi);
}

/// withContrast() for the pairs of one capture: most cells share a few.
class ContrastCache
{
public:
    explicit ContrastCache(double minimum)
        : m_minimum(minimum)
    {
    }
    Rgb operator()(Rgb fg, Rgb bg)
    {
        const std::uint64_t key = (std::uint64_t(fg.r) << 40) | (std::uint64_t(fg.g) << 32)
            | (std::uint64_t(fg.b) << 24) | (std::uint64_t(bg.r) << 16) | (std::uint64_t(bg.g) << 8) | bg.b;
        if (m_hasLast && key == m_lastKey)
            return m_last;
        auto [it, fresh] = m_results.try_emplace(key);
        if (fresh)
            it->second = withContrast(fg, bg, m_minimum);
        m_hasLast = true;
        m_lastKey = key;
        m_last = it->second;
        return m_last;
    }

private:
    double m_minimum;
    std::unordered_map<std::uint64_t, Rgb> m_results;
    bool m_hasLast = false;
    std::uint64_t m_lastKey = 0;
    Rgb m_last{};
};

/// @p frame in @p colors, as RGBA. A frame whose indices do not fill it
/// gives an empty RGBA frame, which the GPU upload refuses.
FramePtr colorFrame(const ImageFrame& frame, const std::array<std::uint32_t, 256>& colors)
{
    auto rgba = std::make_shared<ImageFrame>();
    rgba->width = frame.width;
    rgba->height = frame.height;
    const std::size_t pixels = std::size_t(frame.width) * frame.height;
    const bool alpha = frame.format == PixelFormat::IndexedAlpha;
    if (frame.indices.size() != pixels * bytesPerPixel(frame.format)) {
        return rgba;
    }
    rgba->rgba.resize(pixels * 4);
    for (std::size_t i = 0; i < pixels; ++i) {
        const std::uint32_t c = colors[frame.indices[alpha ? 2 * i : i]];
        std::uint8_t* out = &rgba->rgba[i * 4];
        out[0] = std::uint8_t(c);
        out[1] = std::uint8_t(c >> 8);
        out[2] = std::uint8_t(c >> 16);
        out[3] = alpha ? frame.indices[2 * i + 1] : 255;
    }
    return rgba;
}

} // namespace

std::uint64_t PaneSnapshot::Identity::next() noexcept
{
    static std::atomic<std::uint64_t> counter{0};
    return ++counter;
}

std::uint64_t PaneSnapshot::nextRowStamp() noexcept
{
    static std::atomic<std::uint64_t> counter{0};
    return ++counter;
}

void PaneSnapshot::capture(const Terminal& t, const Selection* selection, const SearchHighlight& search, int extra,
                           bool reorder)
{
    const Screen& scr = t.screen();
    const Modes& modes = t.modes();
    cols = scr.cols();
    rows = scr.rows();
    scrollbackLines = t.primaryScreen().historySize();
    // Extra rows come from below the viewport, so only exist while scrolled back.
    extraRows = std::clamp(extra, 0, int(scr.viewportOffset()));
    const int captureRows = rows + extraRows;
    cells.resize(std::size_t(cols) * std::size_t(captureRows));
    lineSizes.assign(std::size_t(captureRows), AfterglowVt::LineSize::Single);
    hasBlinkingText = false;
    graphemes.clear();
    links.clear();
    std::unordered_map<std::uint32_t, std::uint32_t> linkIndex; // style table link -> snapshot index

    Rgb defFg = t.defaultForeground();
    Rgb defBg = t.defaultBackground();
    if (modes.reverseVideo) {
        std::swap(defFg, defBg);
    }
    defaultFg = packRgba(defFg);
    defaultBg = packRgba(defBg);
    visualBellColorSet = t.visualBellColor() != nullptr;
    visualBellColor = visualBellColorSet ? packRgba(*t.visualBellColor()) : packRgba(255, 255, 255);
    hasTransparentBackgrounds = false;
    selectionForegroundColor = t.selectionForeground() ? packRgba(*t.selectionForeground()) : defaultBg;
    selectionBackgroundColor = t.selectionBackground() ? packRgba(*t.selectionBackground()) : defaultFg;
    logicalToVisual.clear();

    auto resolve = [&](Color c, Rgb fallback) -> Rgb {
        return c.isDefault() ? fallback : t.resolve(c, true);
    };
    const TerminalOptions& options = t.options();
    // A style's text and background colours, before selection and contrast.
    auto resolveColors = [&](const Style& style) {
        Rgb fg = resolve(style.fg, defFg);
        if (options.boldIsBright && style.has(Attr::Bold) && style.fg.kind() == Color::Kind::Palette
            && style.fg.index() < 8) {
            fg = t.paletteColor(style.fg.index() + 8);
        }
        Rgb bg = resolve(style.bg, defBg);
        if (style.has(Attr::Inverse)) {
            std::swap(fg, bg);
        }
        return std::pair{fg, bg};
    };

    const bool hasSelection = selection && selection->validFor(scr);
    const Selection::Range range = hasSelection ? selection->range(scr, options.wordBoundaries) : Selection::Range{};
    const bool adjustContrast = options.minimumContrast > 1.0;
    ContrastCache contrastFor(options.minimumContrast);

    const std::size_t top = scr.viewportTop();
    const int cw = t.cellWidth();
    const int ch = t.cellHeight();
    images = t.graphics().visible(scr, cw, ch, extraRows);
    // Matches overlapping the viewport, found once instead of per cell.
    std::vector<int> visibleMatches;
    if (search.matches) {
        const std::uint64_t first = scr.rowsDropped() + top;
        const std::uint64_t last = first + std::uint64_t(captureRows) - 1;
        for (int i = 0; i < int(search.matches->size()); ++i) {
            const SearchMatch& m = (*search.matches)[std::size_t(i)];
            if (m.end.row >= first && m.start.row <= last) {
                visibleMatches.push_back(i);
            }
        }
    }
    // Each row's highlight colour per column, painted once from the matches
    // on that row rather than searched per cell. Painted last to first, so
    // the first match that covers a cell wins.
    std::vector<std::uint32_t> rowHighlight(visibleMatches.empty() ? 0 : std::size_t(cols));
    // Unicode placeholders continue from the placeholder to their left: the
    // store's own decoder, so both read a run the same way.
    AfterglowVt::PlaceholderDecoder placeholders;
    // What a cell that is neither selected nor in a match takes from its
    // style alone. Neighboring cells mostly share a style: the next cell of
    // the same style copies it, instead of resolving its colors again.
    struct ByStyle
    {
        bool valid = false;
        std::uint32_t styleId = 0;
        std::uint32_t fg = 0, bg = 0, underlineColor = 0, link = 0;
        std::uint16_t attrs = 0;
        AfterglowVt::UnderlineStyle underline = AfterglowVt::UnderlineStyle::None;
        bool backgroundOverride = false, backgroundUsesWindowOpacity = false, blinks = false;
    } byStyle;
    // A row that is the same as at the last capture, under the same context,
    // keeps its cells: a frame for a key changes one row of the screen, and
    // converting every row of every frame took most of capture(). A
    // selection or a match paints by position, so then every row converts.
    RowContext context;
    context.screen = &scr;
    context.styles = scr.styles().epoch();
    context.cols = cols;
    context.rows = captureRows;
    context.fg = defaultFg;
    context.bg = defaultBg;
    context.boldIsBright = options.boldIsBright;
    context.minimumContrast = options.minimumContrast;
    for (int i = 0; i < 256; ++i)
        context.palette[std::size_t(i)] = packRgba(t.paletteColor(i));
    for (const auto& transparent : t.transparentColors()) {
        if (transparent)
            context.transparent.emplace_back(packRgba(transparent->color), transparent->opacity);
    }
    const bool keepRows = !hasSelection && visibleMatches.empty();
    const bool reuseRows = keepRows && context == m_rowContext && m_rowKeys.size() == std::size_t(captureRows);
    m_rowContext = std::move(context);
    m_rowKeys.resize(std::size_t(captureRows));
    m_rowFlags.resize(std::size_t(captureRows));
    // A row that keeps its cells keeps its stamp only when the stamps are of
    // the last capture: cells that changed since have no stamp to keep.
    const bool keepStamps =
        reuseRows && m_rowStampsVersion == version && m_rowStamps.size() == std::size_t(captureRows);
    m_rowStamps.resize(std::size_t(captureRows));
    constexpr std::uint8_t RowBlinks = 1, RowTransparent = 2;
    for (int y = 0; y < captureRows; ++y) {
        const Row& row = scr.absoluteRow(top + std::size_t(y));
        lineSizes[std::size_t(y)] = row.lineSize;
        const std::uint64_t rowId = scr.rowsDropped() + top + std::size_t(y);
        placeholders.reset();
        const std::uint64_t rowKey = Screen::contentHash(row);
        std::uint64_t& keptKey = m_rowKeys[std::size_t(y)];
        std::uint8_t& rowFlags = m_rowFlags[std::size_t(y)];
        if (reuseRows && rowKey != 0 && keptKey == rowKey) {
            hasBlinkingText |= (rowFlags & RowBlinks) != 0;
            hasTransparentBackgrounds |= (rowFlags & RowTransparent) != 0;
            if (!keepStamps)
                m_rowStamps[std::size_t(y)] = nextRowStamp();
            continue;
        }
        m_rowStamps[std::size_t(y)] = nextRowStamp();
        // Rows with what capture() keeps beside the cells (graphemes, links,
        // image slices, sized blocks) convert again each time.
        bool rowKept = keepRows && rowKey != 0;
        bool rowBlinks = false;
        bool rowTransparent = false;
        // A slice's pixel position is an int; rows beyond it show no image.
        const std::int64_t sliceY = std::int64_t(y) * ch;
        if (!rowHighlight.empty()) {
            std::fill(rowHighlight.begin(), rowHighlight.end(), 0u);
            for (auto it = visibleMatches.rbegin(); it != visibleMatches.rend(); ++it) {
                const SearchMatch& m = (*search.matches)[std::size_t(*it)];
                if (rowId < m.start.row || rowId > m.end.row)
                    continue;
                const int from = rowId == m.start.row ? std::max(0, m.start.col) : 0;
                const int to = rowId == m.end.row ? std::min(cols - 1, m.end.col) : cols - 1;
                const std::uint32_t color = *it == search.current ? search.currentColor : search.matchColor;
                for (int x = from; x <= to; ++x)
                    rowHighlight[std::size_t(x)] = color;
            }
        }
        // The stored cells read directly: Row::at() checks for text and for
        // the end of a shorter history row at each cell.
        const Cell* stored = row.hasText() ? nullptr : row.cells.data();
        const int storedCount = stored ? int(row.cells.size()) : 0;
        for (int x = 0; x < cols; ++x) {
            const Cell c = x < storedCount ? stored[x] : row.at(x);
            const bool selected = hasSelection && range.contains(rowId, x);
            SnapshotCell& out = cells[std::size_t(y) * std::size_t(cols) + std::size_t(x)];
            out.logicalColumn = x;
            out.bidiLevel = 0;
            // The selection stays visible inside a match.
            const std::uint32_t highlight = rowHighlight.empty() || selected ? 0 : rowHighlight[std::size_t(x)];
            const bool plain = !selected && highlight == 0;
            if (plain && byStyle.valid && byStyle.styleId == c.styleId()) {
                out.fg = byStyle.fg;
                out.bg = byStyle.bg;
                out.backgroundOverride = byStyle.backgroundOverride;
                out.backgroundUsesWindowOpacity = byStyle.backgroundUsesWindowOpacity;
                out.underlineColor = byStyle.underlineColor;
                out.attrs = byStyle.attrs;
                out.underline = byStyle.underline;
                out.link = byStyle.link;
                rowBlinks |= byStyle.blinks && !c.isEmpty();
            } else {
                const Style& st = scr.styles().get(c.styleId());
                auto [fg, bg] = resolveColors(st);
                const bool bgDefault = st.bg.isDefault() && !st.has(Attr::Inverse) && !selected;
                if (selected) {
                    // OSC 17/19 colors when set, else the cell inverted.
                    const Rgb* selFg = t.selectionForeground();
                    const Rgb* selBg = t.selectionBackground();
                    const Rgb invFg = bg;
                    const Rgb invBg = fg;
                    fg = selFg ? *selFg : invFg;
                    bg = selBg ? *selBg : invBg;
                }
                if (adjustContrast) {
                    fg = contrastFor(fg, bg);
                }
                rowBlinks |= st.has(Attr::Blink) && !c.isEmpty();
                std::uint8_t fgAlpha = 255;
                if (st.has(Attr::Faint)) {
                    fgAlpha = 128;
                }
                if (st.has(Attr::Invisible)) {
                    fgAlpha = 0;
                }

                out.fg = packRgba(fg, fgAlpha);
                out.bg = bgDefault ? 0 : packRgba(bg);
                out.backgroundOverride = false;
                out.backgroundUsesWindowOpacity = false;
                // A selection background stays opaque, even in a transparent color.
                for (const auto& transparent : t.transparentColors()) {
                    if (!selected && transparent && transparent->color == bg) {
                        out.backgroundOverride = true;
                        out.backgroundUsesWindowOpacity = transparent->opacity < 0;
                        out.bg = packRgba(bg, std::uint8_t(std::lround(std::max(0.0, transparent->opacity) * 255.0)));
                        rowTransparent = true;
                        break;
                    }
                }
                if (highlight != 0) {
                    // Matches read as dark text on the highlight color.
                    out.bg = highlight;
                    out.backgroundOverride = out.backgroundUsesWindowOpacity = false;
                    // Concealed and faint text keep their opacity.
                    out.fg = (search.textColor & 0x00FFFFFFu) | (std::uint32_t(fgAlpha) << 24);
                }
                // An SGR 58 color is concealed and faded with the text.
                out.underlineColor =
                    st.underlineColor.isDefault() ? out.fg : packRgba(resolve(st.underlineColor, fg), fgAlpha);
                out.attrs = st.attrs;
                out.underline = st.underline;
                out.link = 0;
                if (st.link != 0) {
                    auto [it, fresh] = linkIndex.try_emplace(st.link, 0);
                    if (fresh) {
                        links.emplace_back(scr.styles().linkUri(st.link));
                        it->second = std::uint32_t(links.size());
                    }
                    out.link = it->second;
                }
                if (plain)
                    byStyle = {true,
                               c.styleId(),
                               out.fg,
                               out.bg,
                               out.underlineColor,
                               out.link,
                               out.attrs,
                               out.underline,
                               out.backgroundOverride,
                               out.backgroundUsesWindowOpacity,
                               st.has(Attr::Blink)};
            }
            out.cp = c.isEmpty() ? 0 : c.codepoint();
            out.width = std::uint8_t(c.width());
            out.mcScale = 0;
            if (c.isMulticell()) {
                if (const MulticellParams* p = scr.multicellParams(row, x)) {
                    out.mcScale = p->scale;
                    out.mcWidth = p->width;
                    out.mcFraction = std::uint8_t((p->num << 4) | p->den);
                    out.mcAlign = std::uint8_t((p->valign << 2) | p->halign);
                    out.mcDx = std::uint8_t(c.multicellDx());
                    out.mcDy = std::uint8_t(c.multicellDy());
                }
            }
            out.grapheme = 0;
            // Every cell goes through the decoder, so any other cell ends a run.
            if (const auto placeholder = placeholders.next(scr, row, x, c.codepoint())) {
                // An image slice, not a glyph.
                const std::int64_t sliceX = std::int64_t(x) * cw;
                if (sliceX <= std::numeric_limits<int>::max() && sliceY <= std::numeric_limits<int>::max()) {
                    if (auto slice = t.graphics().placeholderSlice(placeholder->imageId, placeholder->placementId,
                                                                   placeholder->row, placeholder->col, int(sliceX),
                                                                   int(sliceY), cw, ch)) {
                        images.push_back(std::move(*slice));
                    }
                }
                out.cp = 0;
                rowKept = false;
                continue;
            }
            if (c.hasGrapheme()) {
                const std::u32string_view extra = scr.graphemeExtra(row, x);
                if (!extra.empty()) {
                    graphemes.emplace_back(extra);
                    out.grapheme = std::uint32_t(graphemes.size());
                }
            }
            rowKept = rowKept && out.link == 0 && out.mcScale == 0 && out.grapheme == 0;
        }
        hasBlinkingText |= rowBlinks;
        hasTransparentBackgrounds |= rowTransparent;
        keptKey = rowKept ? rowKey : 0;
        rowFlags = std::uint8_t((rowBlinks ? RowBlinks : 0) | (rowTransparent ? RowTransparent : 0));
    }

    cursorVisible = modes.cursorVisible && scr.viewportOffset() == 0;
    cursorX = scr.cursor.x;
    cursorY = scr.cursor.y;
    cursorShape = t.cursorShape();
    cursorBlink = modes.cursorBlink;
    cursorColor = t.cursorColor() ? packRgba(*t.cursorColor()) : defaultFg;
    cursorTextColor = t.cursorTextColor() ? packRgba(*t.cursorTextColor()) : defaultBg;
    extraCursors.clear();
    if (scr.viewportOffset() == 0)
        for (const auto& [point, shape] : t.extraCursors()) {
            const int x = point.second, y = point.first;
            if (x < 0 || x >= cols || y < 0 || y >= rows)
                continue;
            const auto resolved = shape == 29 ? cursorShape
                : shape == 1                  ? CursorShape::Block
                : shape == 2                  ? CursorShape::Bar
                                              : CursorShape::Underline;
            const auto& cell = scr.absoluteRow(top + std::size_t(y)).at(x);
            const auto [fg, bg] = resolveColors(scr.styles().get(cell.styleId()));
            const auto color = [&](const ExtraCursorColor& spec, std::uint32_t main, Rgb reverse) {
                switch (spec.mode) {
                case ExtraCursorColor::Mode::Main:
                    return main;
                case ExtraCursorColor::Mode::Reverse:
                    return packRgba(reverse);
                case ExtraCursorColor::Mode::Rgb:
                case ExtraCursorColor::Mode::Palette:
                    return packRgba(t.resolve(spec.color, true));
                }
                return main;
            };
            const auto fill = color(t.extraCursorColor(), cursorColor, fg);
            const auto text = t.extraCursorColor().mode == ExtraCursorColor::Mode::Reverse
                ? packRgba(bg)
                : color(t.extraCursorTextColor(), cursorTextColor, bg);
            extraCursors.push_back({x, y, resolved, fill, text});
        }
    // Placeholder slices join the placements in z order, as the renderer
    // draws them in array order.
    std::stable_sort(images.begin(), images.end(), [](const auto& a, const auto& b) {
        return a.z < b.z;
    });
    generation = t.textGeneration();
    ++version;
    m_rowStampsVersion = version;
    for (int i = 0; i < 256; ++i) {
        palette[std::size_t(i)] = packRgba(t.paletteColor(i));
    }
    colorIndexedImages();
    if (reorder)
        applyBidi(t);
}

void PaneSnapshot::colorIndexedImages()
{
    // The colours of the kitty indexed formats: 0-247 the 256-colour table,
    // then the default background (without the pane's opacity) and
    // foreground, the selection background and foreground, the cursor and
    // its text, the link hover colour and one reserved entry. Afterglow
    // shows a hovered link in its own text colour, so 254 is the default
    // foreground, as the reserved 255 is.
    const bool anyIndexed = std::any_of(images.begin(), images.end(), [](const VisiblePlacement& image) {
        return image.frame->indexed();
    });
    if (!anyIndexed) {
        coloredFrames.clear();
        return;
    }
    std::array<std::uint32_t, 256> colors = palette;
    colors[248] = defaultBg;
    colors[249] = defaultFg;
    colors[250] = selectionBackgroundColor;
    colors[251] = selectionForegroundColor;
    colors[252] = cursorColor;
    colors[253] = cursorTextColor;
    colors[254] = defaultFg;
    colors[255] = defaultFg;
    if (colors != indexColors) {
        coloredFrames.clear();
        indexColors = colors;
    }
    for (VisiblePlacement& image : images) {
        if (!image.frame->indexed())
            continue;
        ColoredFrame& entry = coloredFrames[image.frame.get()];
        // The address of a freed frame can come back for a new one.
        if (!entry.rgba || entry.source.lock() != image.frame) {
            entry.source = image.frame;
            entry.rgba = colorFrame(*image.frame, colors);
        }
        entry.seen = version;
        image.frame = entry.rgba;
    }
    // Frames that no placement shows any more give their colours back.
    std::erase_if(coloredFrames, [&](const auto& item) {
        return item.second.seen != version;
    });
}

} // namespace AfterglowRender
