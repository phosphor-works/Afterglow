// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/GridRenderer.h>

#include <AfterglowRender/FontSet.h>
#include <AfterglowRender/GlyphCache.h>
#include <AfterglowRender/GpuDevice.h>
#include <AfterglowRender/PostChain.h>
#include <AfterglowRender/Snapshot.h>

#include "PointerMap.h"
#include "Sprites.h"
#include <AfterglowRender/RenderFrame.h>

#include <AfterglowVt/Unicode.h>
#include <PhosphorShaders/BaseUniforms.h>

#include <fribidi.h>
#include <hb.h>

#include <QColor>
#include <QDateTime>
#include <QFile>
#include <QHash>
#include <QLoggingCategory>
#include <QScopeGuard>
#include <QSet>
#include <QWindow>
#include <rhi/qrhi.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>

#ifdef AFTERGLOW_QT_612_FRAME_RECOVERY
#include <QtWaylandClient/private/qwaylandwindow_p.h>
#endif

Q_DECLARE_LOGGING_CATEGORY(lcRender)

namespace AfterglowRender {

using AfterglowVt::Attr::Bold;
using AfterglowVt::Attr::Italic;
using AfterglowVt::Attr::Overline;
using AfterglowVt::Attr::Strikethrough;
constexpr std::uint16_t BlinkAttr = AfterglowVt::Attr::Blink;
using AfterglowVt::UnderlineStyle;

namespace {
#ifdef AFTERGLOW_QT_612_FRAME_RECOVERY
// Access the protected state with a pointer-to-member, without casting a
// platform window to an object of a derived type that it does not have.
class WaylandFrameState : public QtWaylandClient::QWaylandWindow
{
public:
    static bool active(QtWaylandClient::QWaylandWindow* window)
    {
        return (window->*(&WaylandFrameState::mInFrameRender)).load();
    }
};

void recoverFailedWaylandFrame(QWindow* window)
{
    if (qstrcmp(qVersion(), "6.12.0") != 0 || !window)
        return;
    auto* platform = dynamic_cast<QtWaylandClient::QWaylandWindow*>(window->handle());
    if (platform && WaylandFrameState::active(platform)) {
        platform->endFrame();
        qCWarning(lcRender, "Recovered Qt 6.12.0 Wayland surface lock after failed Vulkan beginFrame");
    }
}
#endif

StyleSlot slotFor(std::uint16_t attrs)
{
    const bool b = attrs & Bold;
    const bool i = attrs & Italic;
    return b ? (i ? StyleSlot::BoldItalic : StyleSlot::Bold) : (i ? StyleSlot::Italic : StyleSlot::Regular);
}

std::uint8_t alphaOf(std::uint32_t rgba)
{
    return std::uint8_t(rgba >> 24);
}

std::uint32_t withAlpha(std::uint32_t rgba, std::uint8_t a)
{
    return (rgba & 0x00FFFFFFu) | (std::uint32_t(a) << 24);
}

// Cell-relative cursor box. Shaders use the logical destination, while the
// grid may supply an animated position for ordinary cells.
QRectF cursorBox(const PaneSnapshot& s, const FontMetrics& m, std::optional<QPointF> animated = {})
{
    const bool inGrid = s.cursorX >= 0 && s.cursorX < s.cols && s.cursorY >= 0 && s.cursorY < s.rows;
    const auto position = animated.value_or(QPointF(s.cursorX * m.cellWidth, s.cursorY * m.cellHeight));
    const int span = inGrid && s.at(s.cursorX, s.cursorY).width == 2 ? 2 : 1;
    QRectF box(position, QSizeF(span * m.cellWidth, m.cellHeight));
    if (inGrid) {
        const auto& cell = s.at(s.cursorX, s.cursorY);
        if (s.lineSize(s.cursorY) != AfterglowVt::LineSize::Single) {
            box.setX(2 * s.cursorX * m.cellWidth);
            box.setWidth(span * m.cellWidth * 2);
        } else if (cell.mcScale != 0) {
            box = QRectF((s.cursorX - cell.mcDx) * m.cellWidth, (s.cursorY - cell.mcDy) * m.cellHeight,
                         cell.mcScale * cell.mcWidth * m.cellWidth, cell.mcScale * m.cellHeight);
        }
    }
    return box;
}

/// A built-in shader, read from the resources once: pipelines are made again
/// on every change of shader chains and of the post render pass.
QShader loadShader(const QString& path)
{
    static QHash<QString, QShader> loaded;
    if (auto it = loaded.constFind(path); it != loaded.cend())
        return *it;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        throw std::runtime_error("missing shader " + path.toStdString());
    }
    return *loaded.insert(path, QShader::fromSerialized(f.readAll()));
}

} // namespace

// --- FrameBuilder ----------------------------------------------------------

FrameBuilder::FrameBuilder()
    : m_hbBuffer(hb_buffer_create())
{
}

FrameBuilder::~FrameBuilder()
{
    hb_buffer_destroy(m_hbBuffer);
}

std::size_t FrameBuilder::ShapeKeyHash::operator()(const ShapeKey& k) const noexcept
{
    return k.hash;
}

const std::vector<FrameBuilder::ShapedGlyph>&
FrameBuilder::shape(FontSet& fonts, int face, int slot, const std::u32string& text, bool rtl, std::uint32_t script)
{
    if (m_shapeFont != fonts.identity()) {
        m_shapeCache.clear();
        m_shapeFont = fonts.identity();
    }
    m_lookup.face = face;
    m_lookup.slot = slot;
    m_lookup.rtl = rtl;
    m_lookup.script = script;
    m_lookup.text.assign(text); // reuses its capacity: no allocation on a hit
    // slot takes bits 0-1, rtl bit 2, the script from bit 3.
    m_lookup.hash = std::hash<std::u32string>{}(text) ^ (std::size_t(face) * 0x9E3779B97F4A7C15ull) ^ std::size_t(slot)
        ^ (std::size_t(rtl) << 2) ^ (std::size_t(script) << 3);
    if (const auto* hit = m_shapeCache.find(m_lookup)) {
        return *hit;
    }

    hb_buffer_clear_contents(m_hbBuffer);
    hb_buffer_add_utf32(m_hbBuffer, reinterpret_cast<const std::uint32_t*>(text.data()), int(text.size()), 0,
                        int(text.size()));
    hb_buffer_guess_segment_properties(m_hbBuffer);
    hb_buffer_set_direction(m_hbBuffer, rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    if (script)
        hb_buffer_set_script(m_hbBuffer, hb_script_t(script));
    hb_buffer_set_cluster_level(m_hbBuffer, HB_BUFFER_CLUSTER_LEVEL_MONOTONE_GRAPHEMES);
    const auto& features = fonts.features();
    hb_shape(fonts.face(face).hb, m_hbBuffer, features.data(), unsigned(features.size()));

    unsigned count = 0;
    const hb_glyph_info_t* info = hb_buffer_get_glyph_infos(m_hbBuffer, &count);
    const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(m_hbBuffer, &count);

    std::vector<ShapedGlyph> glyphs;
    glyphs.reserve(count);
    float pen = 0;
    float clusterPen = 0;
    std::uint32_t cluster = ~0u;
    for (unsigned i = 0; i < count; ++i) {
        if (info[i].cluster != cluster) {
            cluster = info[i].cluster;
            clusterPen = pen;
        }
        glyphs.push_back({info[i].codepoint, info[i].cluster, pen - clusterPen + float(pos[i].x_offset) / 64.0f,
                          float(pos[i].y_offset) / 64.0f, pen + float(pos[i].x_offset) / 64.0f});
        pen += float(pos[i].x_advance) / 64.0f;
    }
    // What an entry holds on the heap: the map node with its links, hash and
    // bucket, the text of its key and its glyphs, each block with the header
    // of the allocator.
    constexpr std::size_t EntryBytes = sizeof(ShapeKey) + sizeof(std::vector<ShapedGlyph>) + 96;
    const std::size_t bytes = EntryBytes + text.size() * sizeof(char32_t) + glyphs.capacity() * sizeof(ShapedGlyph);
    return m_shapeCache.insert(m_lookup, std::move(glyphs), bytes);
}

namespace {

bool directionControl(char32_t cp)
{
    return cp == 0x061c || cp == 0x200e || cp == 0x200f || (cp >= 0x202a && cp <= 0x202e)
        || (cp >= 0x2066 && cp <= 0x2069);
}
char32_t displayCodepoint(char32_t cp)
{
    return directionControl(cp) ? U'\u25c7' : cp;
}
std::uint32_t strongScript(char32_t cp)
{
    const auto script = hb_unicode_script(hb_unicode_funcs_get_default(), cp);
    return script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED || script == HB_SCRIPT_UNKNOWN ? 0 : script;
}

/// A symbol from a Private Use Area (Nerd Font icons), other than the
/// powerline and box shapes drawn as sprites.
bool isIcon(char32_t cp)
{
    const bool pua =
        (cp >= 0xE000 && cp <= 0xF8FF) || (cp >= 0xF0000 && cp <= 0xFFFFD) || (cp >= 0x100000 && cp <= 0x10FFFD);
    return pua && !Sprites::isSprite(cp);
}

} // namespace

void FrameBuilder::buildPane(const PaneSnapshot& s, const PaneParams& p, FontSet& fonts, GlyphCache& glyphs,
                             std::vector<Instance>& out, Ranges& ranges, Reuse* reuse)
{
    const FontMetrics& m = fonts.metrics();
    const int cw = m.cellWidth;
    const int ch = m.cellHeight;
    const float ox = float(p.contentOrigin.x());
    const float oy = float(p.contentOrigin.y()) - p.scrollShift;
    const int drawRows = s.rows + s.extraRows;
    const float dpr = float(fonts.devicePixelRatio());

    auto solid = [&out](float x, float y, float w, float h, std::uint32_t color) {
        out.push_back({x, y, w, h, 0, 0, 0, 0, color, std::uint32_t(InstanceKind::Solid)});
    };

    // With reuse: the instances from base on that are the same as the last
    // build's, at the same places. A part made again is compared with the
    // last build; a part copied from it is the same where it did not move.
    const std::size_t base = out.size();
    std::size_t same = 0;
    bool matching = reuse != nullptr;
    auto account = [&](std::size_t start, std::optional<std::uint32_t> copiedFrom) {
        if (!matching)
            return;
        const std::size_t at = start - base, count = out.size() - start;
        if (same != at) {
            matching = false;
            return;
        }
        if (copiedFrom && *copiedFrom == at) {
            same += count;
            return;
        }
        const std::vector<Instance>& previous = reuse->previous;
        std::size_t equal = 0;
        while (equal < count && at + equal < previous.size()
               && std::memcmp(&out[start + equal], &previous[at + equal], sizeof(Instance)) == 0)
            ++equal;
        same += equal;
        matching = equal == count;
    };

    solid(float(p.rect.x()), float(p.rect.y()), float(p.rect.width()), float(p.rect.height()),
          (s.defaultBg & 0x00FFFFFFu) | (std::uint32_t(p.backgroundAlpha) << 24));
    account(base, std::nullopt);

    // Blinking text (SGR 5) disappears in the off phase; its background stays.
    const bool hideBlinking = !p.textBlinkOn && s.hasBlinkingText;
    const bool cursorInGrid = s.cursorX >= 0 && s.cursorX < s.cols && s.cursorY >= 0 && s.cursorY < s.rows;
    const bool cursorBlink = p.cursorBlinkOverride < 0 ? s.cursorBlink : p.cursorBlinkOverride != 0;
    const bool drawExtraCursors = !p.focused || !cursorBlink || p.cursorBlinkOn;
    const bool drawCursor = s.cursorVisible && cursorInGrid && (!p.focused || !cursorBlink || p.cursorBlinkOn);
    const int cursorSpan = drawCursor && s.at(s.cursorX, s.cursorY).width == 2 ? 2 : 1;
    const bool blockCursor = drawCursor && p.focused && s.cursorShape == AfterglowVt::CursorShape::Block;
    // Where the cursor is drawn: its cell, or a point on its glide there.
    const QPointF cellPos(s.cursorX * cw, s.cursorY * ch);
    const QPointF cursorPos = p.cursorPosition.value_or(cellPos);
    // Text under a block cursor takes the background colour once it has arrived.
    const bool cursorSettled = (cursorPos - cellPos).manhattanLength() < 0.5;
    bool recolorUnderCursor = blockCursor && cursorSettled;
    // Cells under extra block cursors and their text colour, sorted by cell
    // index: a few entries, looked up by binary search.
    std::vector<std::pair<std::size_t, std::uint32_t>> extraBlocks;
    if (drawExtraCursors) {
        for (const auto& c : s.extraCursors)
            if (c.shape == AfterglowVt::CursorShape::Block && c.x >= 0 && c.x < s.cols && c.y >= 0 && c.y < s.rows) {
                const int width = std::max(1, int(s.at(c.x, c.y).width));
                for (int dx = 0; dx < width && c.x + dx < s.cols; ++dx)
                    extraBlocks.emplace_back(std::size_t(c.y) * s.cols + c.x + dx, c.textColor);
            }
        // The first cursor listed for a cell wins, as before.
        std::stable_sort(extraBlocks.begin(), extraBlocks.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });
    }
    auto extraBlock = [&](int x, int y) -> std::optional<std::uint32_t> {
        if (extraBlocks.empty() || y >= s.rows || x >= s.cols)
            return std::nullopt;
        const std::size_t index = std::size_t(y) * s.cols + x;
        const auto it =
            std::lower_bound(extraBlocks.begin(), extraBlocks.end(), index, [](const auto& entry, std::size_t i) {
                return entry.first < i;
            });
        return it != extraBlocks.end() && it->first == index ? std::optional(it->second) : std::nullopt;
    };
    const QRectF box = cursorBox(s, m, p.cursorPosition).translated(ox, oy);
    const float curX = float(box.x()), curY = float(box.y());
    const float curW = float(box.width()), curH = float(box.height());
    if (cursorInGrid
        && (s.lineSize(s.cursorY) != AfterglowVt::LineSize::Single || s.at(s.cursorX, s.cursorY).mcScale != 0)) {
        recolorUnderCursor = false;
    }
    // The colour of text and decorations in cell (x, y), which a settled block
    // cursor or an extra block cursor replaces.
    auto colorAt = [&](int x, int y, std::uint32_t color) {
        if (recolorUnderCursor && y == s.cursorY && x >= s.cursorX && x < s.cursorX + cursorSpan)
            return s.cursorTextColor;
        if (const auto extra = extraBlock(x, y))
            return *extra;
        return color;
    };
    auto hidden = [&](const SnapshotCell& cell) {
        return hideBlinking && (cell.attrs & BlinkAttr);
    };

    // Pushes a glyph quad clipped vertically to [top, bottom), its texture
    // coordinates cut to match (double-height halves).
    auto pushClipped = [&out](Instance inst, float top, float bottom) {
        if (inst.h <= 0 || inst.y >= bottom || inst.y + inst.h <= top) {
            return;
        }
        const float v0 = inst.v0;
        const float span = inst.v1 - inst.v0;
        const float y0 = inst.y;
        const float h0 = inst.h;
        if (inst.y < top) {
            inst.v0 = v0 + span * (top - y0) / h0;
            inst.h -= top - inst.y;
            inst.y = top;
        }
        if (inst.y + inst.h > bottom) {
            inst.v1 = v0 + span * (bottom - y0) / h0;
            inst.h = bottom - inst.y;
        }
        out.push_back(inst);
    };
    constexpr float NoClip = 1e9f;

    auto isColorText = [&s](const SnapshotCell& cell, int width) {
        bool color = width == 2 && AfterglowVt::Unicode::props(cell.cp).extendedPictographic;
        if (!color && cell.grapheme) {
            const std::u32string& extra = s.graphemes[cell.grapheme - 1];
            color = extra.find(AfterglowVt::Unicode::VariationSelector16) != std::u32string::npos;
        }
        return color;
    };
    // The face for a cell's text, chosen for what cellText() shapes.
    auto faceOf = [&](const SnapshotCell& cell, int width) {
        return fonts.faceFor(displayCodepoint(cell.cp), slotFor(cell.attrs), isColorText(cell, width));
    };
    // Shade characters keep their density whatever the text gamma.
    auto spriteKind = [](char32_t cp) {
        return std::uint32_t(cp >= 0x2591 && cp <= 0x2593 ? InstanceKind::LinearGlyph : InstanceKind::GrayGlyph);
    };
    auto cellText = [&s](const SnapshotCell& cell) {
        std::u32string text(1, displayCodepoint(cell.cp));
        if (cell.grapheme) {
            text += s.graphemes[cell.grapheme - 1];
        }
        return text;
    };
    // Draws text at @p scale16 sixteenths of the base size with its pen at
    // (@p x, @p baseline), squashed vertically by @p vstretch and clipped.
    auto drawScaled = [&](int face, StyleSlot slot, const std::u32string& text, float x, float baseline, int scale16,
                          float vstretch, std::uint32_t color, int cellSpan, float clipTop, float clipBottom) {
        if (alphaOf(color) == 0) {
            return;
        }
        const float f = float(scale16) / 16.0f;
        const auto& shaped = shape(fonts, face, int(slot), text);
        for (const ShapedGlyph& g : shaped) {
            const GlyphEntry* e = glyphs.glyph(fonts, face, g.glyphId, cellSpan, scale16, p.allowSubpixel);
            if (e->empty) {
                continue;
            }
            Instance inst{};
            inst.atlasPage = e->page;
            inst.u0 = float(e->u);
            inst.v0 = float(e->v);
            inst.u1 = float(e->u + e->width);
            inst.v1 = float(e->v + e->height);
            inst.w = float(e->width);
            inst.h = float(e->height) * vstretch;
            if (e->color) {
                inst.x = x + float(e->left);
                inst.y = baseline - float(e->top) * vstretch;
                inst.color = withAlpha(0xFFFFFFu, alphaOf(color));
                inst.kind = std::uint32_t(InstanceKind::ColorGlyph);
            } else {
                inst.x = std::round(x + (g.penX + float(m.glyphOffsetX)) * f + float(e->left));
                inst.y = std::round(baseline - (float(e->top) + g.yOffset * f) * vstretch);
                inst.color = color;
                inst.kind = std::uint32_t(e->subpixel ? InstanceKind::SubpixelGlyph : InstanceKind::GrayGlyph);
            }
            pushClipped(inst, clipTop, clipBottom);
        }
    };

    auto background = [&](const SnapshotCell& cell) {
        return cell.backgroundUsesWindowOpacity ? (cell.bg & 0x00ffffffu) | (std::uint32_t(p.backgroundAlpha) << 24)
                                                : cell.bg;
    };

    // The rows that did not change since the last build, and the cache of
    // this build's rows. A row keeps its instances while its cells
    // (rowStamp()) and what else it shows are the same: the pane's place and
    // fonts (the context), the blink phase of a row with blinking text, the
    // hovered link of a row with links, and the hover range of the hover
    // row. The cursor's row under a settled block cursor and rows with extra
    // block cursors take the cursors' text colour: they build each time. A
    // row that a scroll moved has the stamp of a row at another place: it
    // copies that row's instances, moved by whole rows. On a pane whose top
    // is not on a whole pixel, the moved positions could round differently,
    // so moved rows build again there.
    RowCache::Context context{ox, oy, s.cols, cw, ch, m.baseline, dpr, p.allowSubpixel, p.backgroundAlpha};
    const bool reusing = reuse && reuse->rows.context == context && reuse->rows.rows.size() == std::size_t(drawRows);
    const bool moveRows = reusing && oy == std::floor(oy);
    m_keepRows.assign(std::size_t(drawRows), -1);
    if (reuse) {
        RowCache& cache = reuse->rows;
        if (reusing)
            m_lastRows.assign(cache.rows.begin(), cache.rows.end());
        cache.context = context;
        cache.rows.resize(std::size_t(drawRows));
        // The last build's row with a stamp: at the same place, at the place
        // that the last moved row came from, or found in the stamps sorted.
        bool indexed = false;
        int shift = 0;
        auto lastRowOf = [&](int y, std::uint64_t stamp) {
            if (m_lastRows[std::size_t(y)].stamp == stamp)
                return y;
            if (!moveRows)
                return -1;
            if (const int guess = y + shift;
                shift != 0 && guess >= 0 && guess < drawRows && m_lastRows[std::size_t(guess)].stamp == stamp)
                return guess;
            if (!indexed) {
                m_stampIndex.clear();
                for (int i = 0; i < drawRows; ++i)
                    if (m_lastRows[std::size_t(i)].stamp != 0)
                        m_stampIndex.emplace_back(m_lastRows[std::size_t(i)].stamp, i);
                std::sort(m_stampIndex.begin(), m_stampIndex.end());
                indexed = true;
            }
            const auto it = std::lower_bound(m_stampIndex.begin(), m_stampIndex.end(), std::pair{stamp, 0});
            return it != m_stampIndex.end() && it->first == stamp ? it->second : -1;
        };
        for (int y = 0; y < drawRows; ++y) {
            RowCache::Row& row = cache.rows[std::size_t(y)];
            const std::uint64_t stamp = s.rowStamp(y);
            bool volatileRow = recolorUnderCursor && y == s.cursorY;
            if (!extraBlocks.empty() && y < s.rows) {
                const std::size_t first = std::size_t(y) * std::size_t(s.cols);
                const auto it = std::lower_bound(extraBlocks.begin(), extraBlocks.end(), first,
                                                 [](const auto& entry, std::size_t i) {
                                                     return entry.first < i;
                                                 });
                volatileRow = volatileRow || (it != extraBlocks.end() && it->first < first + std::size_t(s.cols));
            }
            const bool hoverRow = y == p.hoverRow;
            if (const int source = reusing && stamp != 0 && !volatileRow ? lastRowOf(y, stamp) : -1; source >= 0) {
                const RowCache::Row& last = m_lastRows[std::size_t(source)];
                if ((!last.blinks || last.hideBlinking == hideBlinking)
                    && (!last.links || last.hoveredLink == p.hoveredLink) && last.hoverRow == hoverRow
                    && (!hoverRow || (last.hoverStart == p.hoverColStart && last.hoverEnd == p.hoverColEnd))) {
                    m_keepRows[std::size_t(y)] = source;
                    if (source != y)
                        shift = source - y;
                    row = last;
                    continue;
                }
            }
            // Built again below: what it shows now.
            row.stamp = volatileRow ? 0 : stamp;
            row.blinks = row.links = false;
            for (int x = 0; x < s.cols; ++x) {
                const SnapshotCell& cell = s.at(x, y);
                row.blinks = row.blinks || (cell.attrs & BlinkAttr);
                row.links = row.links || cell.link != 0;
            }
            row.hideBlinking = hideBlinking;
            row.hoveredLink = p.hoveredLink;
            row.hoverRow = hoverRow;
            row.hoverStart = p.hoverColStart;
            row.hoverEnd = p.hoverColEnd;
        }
    }
    // One row of one layer (0 backgrounds, 1 text, 2 decorations): copied
    // from the last build when it did not change, else made by @p make.
    auto layerRow = [&](int y, int layer, const auto& make) {
        const std::size_t start = out.size();
        std::optional<std::uint32_t> copiedFrom;
        if (const int source = m_keepRows[std::size_t(y)]; source >= 0) {
            if (layer == 0)
                ++reuse->rowsKept;
            const RowCache::Row& last = m_lastRows[std::size_t(source)];
            const auto from = reuse->previous.begin() + std::ptrdiff_t(last.start[std::size_t(layer)]);
            out.insert(out.end(), from, from + std::ptrdiff_t(last.count[std::size_t(layer)]));
            if (source == y) {
                copiedFrom = last.start[std::size_t(layer)];
            } else {
                const float dy = float((y - source) * ch);
                for (std::size_t i = start; i < out.size(); ++i)
                    out[i].y += dy;
            }
        } else {
            if (reuse && layer == 0)
                ++reuse->rowsBuilt;
            make(y);
        }
        account(start, copiedFrom);
        if (reuse) {
            RowCache::Row& row = reuse->rows.rows[std::size_t(y)];
            row.start[std::size_t(layer)] = std::uint32_t(start - base);
            row.count[std::size_t(layer)] = std::uint32_t(out.size() - start);
        }
    };
    // Backgrounds, merged into horizontal runs.
    auto backgroundRow = [&](int y) {
        const float rowTop = oy + float(y * ch);
        if (s.lineSize(y) != AfterglowVt::LineSize::Single) {
            // Double-size line: the left half of the cells, twice as wide.
            for (int x = 0; x < s.cols / 2; ++x) {
                const std::uint32_t bg = background(s.at(x, y));
                if (alphaOf(bg) != 0 || s.at(x, y).backgroundOverride) {
                    solid(ox + float(2 * x * cw), rowTop, float(2 * cw), float(ch), bg);
                }
            }
            return;
        }
        int x = 0;
        while (x < s.cols) {
            const std::uint32_t bg = background(s.at(x, y));
            if (alphaOf(bg) == 0 && !s.at(x, y).backgroundOverride) {
                ++x;
                continue;
            }
            int end = x + 1;
            while (end < s.cols && background(s.at(end, y)) == bg
                   && s.at(end, y).backgroundOverride == s.at(x, y).backgroundOverride) {
                ++end;
            }
            solid(ox + float(x * cw), rowTop, float((end - x) * cw), float(ch), bg);
            x = end;
        }
    };
    for (int y = 0; y < drawRows; ++y)
        layerRow(y, 0, backgroundRow);
    ranges.textStart = out.size();

    // Text, after every background so overhangs are not covered.
    auto textRow = [&](int y) {
        const float baseline = oy + float(y * ch + m.baseline);
        const float rowTop = oy + float(y * ch);
        const AfterglowVt::LineSize lineSize = s.lineSize(y);
        if (lineSize != AfterglowVt::LineSize::Single) {
            // DECDWL/DECDHL: each cell twice as wide; double height shows
            // the top or bottom half of characters twice as tall.
            const bool tall = lineSize != AfterglowVt::LineSize::DoubleWidth;
            const float bandTop = lineSize == AfterglowVt::LineSize::DoubleBottom ? rowTop - float(ch) : rowTop;
            for (int x = 0; x < s.cols / 2; ++x) {
                const SnapshotCell& c = s.at(x, y);
                if (c.width == 0 || c.cp == 0 || alphaOf(c.fg) == 0 || hidden(c)) {
                    continue;
                }
                const float cx = ox + float(2 * x * cw);
                if (c.grapheme == 0 && Sprites::isSprite(c.cp)) {
                    const GlyphEntry* e = glyphs.sprite(fonts, c.cp, 2, tall ? 2 : 1);
                    if (!e->empty) {
                        pushClipped({cx, tall ? bandTop : rowTop, float(e->width), float(e->height), float(e->u),
                                     float(e->v), float(e->u + e->width), float(e->v + e->height), c.fg,
                                     spriteKind(c.cp), e->page},
                                    rowTop, rowTop + float(ch));
                    }
                    continue;
                }
                const StyleSlot slot = slotFor(c.attrs);
                const int face = faceOf(c, c.width);
                const float lineBaseline = tall ? bandTop + float(2 * m.baseline) : baseline;
                drawScaled(face, slot, cellText(c), cx, lineBaseline, 32, tall ? 1.0f : 0.5f, c.fg,
                           std::max<int>(1, c.width), rowTop, rowTop + float(ch));
            }
            return;
        }
        int x = 0;
        while (x < s.cols) {
            const SnapshotCell& c = s.at(x, y);
            if (c.width == 0 || c.cp == 0 || hidden(c)) {
                ++x;
                continue;
            }
            if (c.mcScale != 0) {
                // A multicell block draws once: from its top-left cell, or
                // from its first visible row when the top has scrolled off.
                if (c.mcDx == 0 && (c.mcDy == 0 || y == 0)) {
                    const int num = c.mcFraction >> 4;
                    const int den = c.mcFraction & 0xF;
                    const float frac = den > num && num > 0 ? float(num) / float(den) : 1.0f;
                    const float f = float(c.mcScale) * frac;
                    const float bx = ox + float(x * cw);
                    const float by = rowTop - float(c.mcDy * ch);
                    const float bw = float(c.mcScale * c.mcWidth * cw);
                    const float bh = float(c.mcScale * ch);
                    const float aw = bw * frac;
                    const float ah = bh * frac;
                    const int halign = c.mcAlign & 3;
                    const int valign = c.mcAlign >> 2;
                    const float ax = bx + (halign == 1 ? bw - aw : halign == 2 ? (bw - aw) / 2 : 0.0f);
                    const float ay = by + (valign == 1 ? bh - ah : valign == 2 ? (bh - ah) / 2 : 0.0f);
                    const StyleSlot slot = slotFor(c.attrs);
                    const int face = faceOf(c, c.mcWidth >= 2 ? 2 : 1);
                    const int scale16 = std::max(1, int(std::lround(f * 16.0f)));
                    if (c.grapheme == 0 && Sprites::isSprite(c.cp) && frac == 1.0f) {
                        const GlyphEntry* e = glyphs.sprite(fonts, c.cp, c.mcScale * c.mcWidth, c.mcScale);
                        if (!e->empty && alphaOf(c.fg) != 0) {
                            out.push_back({bx, by, float(e->width), float(e->height), float(e->u), float(e->v),
                                           float(e->u + e->width), float(e->v + e->height), c.fg, spriteKind(c.cp),
                                           e->page});
                        }
                    } else {
                        drawScaled(face, slot, cellText(c), ax, ay + float(m.baseline) * f, scale16, 1.0f, c.fg,
                                   c.mcWidth, -NoClip, NoClip);
                    }
                }
                ++x;
                continue;
            }
            if (c.grapheme == 0 && Sprites::isSprite(c.cp)) {
                if (alphaOf(c.fg) != 0) {
                    const GlyphEntry* e = glyphs.sprite(fonts, c.cp);
                    if (!e->empty) {
                        const float sx = ox + float(x * cw);
                        out.push_back({sx, baseline - float(e->top), float(e->width), float(e->height), float(e->u),
                                       float(e->v), float(e->u + e->width), float(e->v + e->height),
                                       colorAt(x, y, c.fg), spriteKind(c.cp), e->page});
                    }
                }
                ++x;
                continue;
            }

            const StyleSlot slot = slotFor(c.attrs);
            const int face = faceOf(c, c.width);
            const bool rtl = (c.bidiLevel & 1) != 0;
            // Cells that end a run (below) also end the search for the
            // run's script, so rows split by sprites stay linear.
            auto endsRun = [&](const SnapshotCell& n) {
                return n.cp == 0 || n.mcScale != 0 || hidden(n) || slotFor(n.attrs) != slot
                    || (n.grapheme == 0 && Sprites::isSprite(n.cp)) || n.bidiLevel != c.bidiLevel;
            };
            auto script = strongScript(c.cp);
            for (int probe = x + 1; !script && probe < s.cols; ++probe) {
                const auto& next = s.at(probe, y);
                if (next.width == 0)
                    continue;
                if (endsRun(next) || directionControl(next.cp))
                    break;
                script = strongScript(next.cp);
            }

            m_runText.clear();
            m_runColumns.clear();
            int end = x;
            m_columns.clear();
            while (end < s.cols) {
                const SnapshotCell& n = s.at(end, y);
                if (n.width == 0) {
                    ++end;
                    continue;
                }
                if (endsRun(n)
                    || (end != x
                        && (faceOf(n, n.width) != face || directionControl(c.cp) || directionControl(n.cp)
                            || (strongScript(n.cp) && script && strongScript(n.cp) != script)))) {
                    break;
                }
                m_columns.push_back(end);
                ++end;
            }
            if (rtl)
                std::reverse(m_columns.begin(), m_columns.end());
            for (int column : m_columns) {
                const auto& cell = s.at(column, y);
                m_runText.push_back(displayCodepoint(cell.cp));
                m_runColumns.push_back(column);
                if (cell.grapheme) {
                    for (char32_t cp : s.graphemes[cell.grapheme - 1]) {
                        m_runText.push_back(cp);
                        m_runColumns.push_back(column);
                    }
                }
            }

            const auto& shaped = shape(fonts, face, int(slot), m_runText, rtl, script);
            auto& clusters = m_clusters;
            clusters.clear();
            for (const auto& glyph : shaped)
                clusters.push_back(glyph.cluster);
            clusters.push_back(std::uint32_t(m_runText.size()));
            std::sort(clusters.begin(), clusters.end());
            clusters.erase(std::unique(clusters.begin(), clusters.end()), clusters.end());
            for (const ShapedGlyph& g : shaped) {
                const auto start = std::min<std::size_t>(g.cluster, m_runColumns.size() - 1);
                int col = m_runColumns[start];
                int clusterRight = col + std::max(1, int(s.at(col, y).width));
                if (rtl) {
                    const auto next = std::upper_bound(clusters.begin(), clusters.end(), g.cluster);
                    const auto stop = next == clusters.end() ? m_runColumns.size() : std::size_t(*next);
                    for (auto i = start; i < stop; ++i) {
                        const int at = m_runColumns[i];
                        col = std::min(col, at);
                        clusterRight = std::max(clusterRight, at + std::max(1, int(s.at(at, y).width)));
                    }
                }
                const SnapshotCell& cell = s.at(col, y);
                if (alphaOf(cell.fg) == 0) {
                    continue;
                }
                const std::uint32_t color = colorAt(col, y, cell.fg);
                // Icons (Nerd Font symbols) are fitted to the grid: two cells
                // when the next one is blank, as prompts expect, else one.
                // A wide emoji that VS15 made narrow shows a text glyph that
                // is often as wide as the emoji: it is fitted to its cell.
                const bool narrowed = cell.grapheme != 0 && cell.width == 1
                    && AfterglowVt::Unicode::props(cell.cp).narrowsWithVs15
                    && s.graphemes[cell.grapheme - 1].find(AfterglowVt::Unicode::VariationSelector15)
                        != std::u32string::npos;
                const bool icon = (cell.grapheme == 0 && isIcon(cell.cp)) || narrowed;
                int span = rtl ? clusterRight - col : std::max<int>(1, cell.width);
                if (icon && !narrowed && span == 1 && col + 1 < s.cols) {
                    const SnapshotCell& next = s.at(col + 1, y);
                    if ((next.cp == 0 || next.cp == U' ') && next.width == 1 && next.mcScale == 0) {
                        span = 2;
                    }
                }
                const GlyphEntry* e = icon ? glyphs.icon(fonts, face, g.glyphId, span, p.allowSubpixel)
                                           : glyphs.glyph(fonts, face, g.glyphId, span, 16, p.allowSubpixel);
                if (e->empty) {
                    continue;
                }
                const float cellX = ox + float(col * cw);
                if (icon && !e->color) {
                    out.push_back({std::round(cellX + float(e->left)), std::round(baseline - float(e->top)),
                                   float(e->width), float(e->height), float(e->u), float(e->v), float(e->u + e->width),
                                   float(e->v + e->height), color,
                                   std::uint32_t(e->subpixel ? InstanceKind::SubpixelGlyph : InstanceKind::GrayGlyph),
                                   e->page});
                } else if (e->color) {
                    out.push_back({cellX + float(e->left), baseline - float(e->top), float(e->width), float(e->height),
                                   float(e->u), float(e->v), float(e->u + e->width), float(e->v + e->height),
                                   withAlpha(0xFFFFFFu, alphaOf(color)), std::uint32_t(InstanceKind::ColorGlyph),
                                   e->page});
                } else {
                    const float gx = std::round(cellX + float(m.glyphOffsetX) + g.xOffset + float(e->left));
                    const float gy = std::round(baseline - float(e->top) - g.yOffset);
                    out.push_back({gx, gy, float(e->width), float(e->height), float(e->u), float(e->v),
                                   float(e->u + e->width), float(e->v + e->height), color,
                                   std::uint32_t(e->subpixel ? InstanceKind::SubpixelGlyph : InstanceKind::GrayGlyph),
                                   e->page});
                }
            }
            x = end;
        }
    };
    for (int y = 0; y < drawRows; ++y)
        layerRow(y, 1, textRow);

    // Decorations, in the colour the cell's text is drawn in (a block cursor
    // recolours both), and hidden with blinking text in its off phase.
    auto decorationRow = [&](int y) {
        const float rowTop = oy + float(y * ch);
        const AfterglowVt::LineSize lineSize = s.lineSize(y);
        if (lineSize == AfterglowVt::LineSize::DoubleTop) {
            return; // decorations belong to the bottom half
        }
        // Double-width lines double horizontally; the bottom half of a
        // double-height line also doubles vertically, measured from the top
        // of the character, one row up.
        const int xs = lineSize == AfterglowVt::LineSize::Single ? 1 : 2;
        const int ys = lineSize == AfterglowVt::LineSize::DoubleBottom ? 2 : 1;
        const float lineTop = ys == 2 ? rowTop - float(ch) : rowTop;
        const float lineBottom = rowTop + float(ch);
        const float th = float(m.underlineThickness * ys);
        const float uy = lineTop + float(m.underlinePosition * ys);
        const int cols = lineSize == AfterglowVt::LineSize::Single ? s.cols : s.cols / 2;
        const float cellW = float(xs * cw);
        auto underlineOf = [&](int x) {
            const SnapshotCell& c = s.at(x, y);
            return c.mcScale != 0 || hidden(c) ? UnderlineStyle::None : c.underline;
        };
        int x = 0;
        while (x < cols) {
            const UnderlineStyle ul = underlineOf(x);
            if (ul == UnderlineStyle::None) {
                ++x;
                continue;
            }
            const std::uint32_t color = colorAt(x, y, s.at(x, y).underlineColor);
            int end = x + 1;
            while (end < cols && underlineOf(end) == ul && colorAt(end, y, s.at(end, y).underlineColor) == color) {
                ++end;
            }
            const float rx = ox + float(x) * cellW;
            const float rw = float(end - x) * cellW;
            switch (ul) {
            case UnderlineStyle::Single:
                solid(rx, std::round(uy - th / 2), rw, th, color);
                break;
            case UnderlineStyle::Double: {
                const float top = std::min(std::round(uy - th), lineBottom - 3 * th);
                solid(rx, top, rw, th, color);
                solid(rx, top + 2 * th, rw, th, color);
                break;
            }
            case UnderlineStyle::Curly: {
                const float h = std::max(3 * th, std::round(float(ch * ys) * 0.15f));
                const float top = std::min(std::round(uy - h / 2), lineBottom - h);
                out.push_back({rx, top, rw, h, th, cellW, 0, 0, color, std::uint32_t(InstanceKind::Undercurl)});
                break;
            }
            case UnderlineStyle::Dotted:
                out.push_back({rx, std::round(uy - th / 2), rw, th, std::max(1.0f, th), 0, 0, 0, color,
                               std::uint32_t(InstanceKind::Dotted)});
                break;
            case UnderlineStyle::Dashed:
                out.push_back({rx, std::round(uy - th / 2), rw, th, std::max(2.0f, cellW / 2), 0, 0, 0, color,
                               std::uint32_t(InstanceKind::Dashed)});
                break;
            case UnderlineStyle::None:
                break;
            }
            x = end;
        }
        for (int cx = 0; cx < cols; ++cx) {
            const SnapshotCell& c = s.at(cx, y);
            if (c.mcScale != 0 || hidden(c)) {
                continue;
            }
            const bool hovered = (p.hoveredLink != 0 && c.link == p.hoveredLink)
                || (y == p.hoverRow && c.logicalColumn >= p.hoverColStart && c.logicalColumn <= p.hoverColEnd);
            const bool hoverLine = hovered && c.underline == UnderlineStyle::None;
            const bool strikethrough = (c.attrs & Strikethrough) && alphaOf(c.fg) != 0;
            const bool overline = (c.attrs & Overline) && alphaOf(c.fg) != 0;
            // Most cells draw none of these, and colorAt() looks up the
            // cursors. Only a cell that draws one asks for its color.
            if (!hoverLine && !strikethrough && !overline) {
                continue;
            }
            const float left = ox + float(cx) * cellW;
            const std::uint32_t fg = colorAt(cx, y, c.fg);
            if (hoverLine) {
                solid(left, std::round(uy - th / 2), cellW, th, fg);
            }
            if (strikethrough) {
                solid(left, std::round(lineTop + float(m.strikethroughPosition * ys) - th / 2), cellW, th, fg);
            }
            if (overline) {
                solid(left, lineTop, cellW, th, fg);
            }
        }
    };
    for (int y = 0; y < drawRows; ++y)
        layerRow(y, 2, decorationRow);

    ranges.cursorStart = out.size();
    ranges.cursorBelowText = blockCursor;
    auto extraCursor = [&](const PaneSnapshot::ExtraCursor& c) {
        if (c.x < 0 || c.x >= s.cols || c.y < 0 || c.y >= s.rows)
            return;
        const float xs = s.lineSize(c.y) == AfterglowVt::LineSize::Single ? 1.f : 2.f;
        const float x = ox + c.x * cw * xs, y = oy + c.y * ch;
        const float w = std::max(1, int(s.at(c.x, c.y).width)) * cw * xs;
        const float thickness = std::max(1.f, std::round(dpr));
        if (c.shape == AfterglowVt::CursorShape::Block)
            solid(x, y, w, ch, c.color);
        else if (c.shape == AfterglowVt::CursorShape::Bar)
            solid(x, y, std::max(thickness, std::round(cw * .12f)), ch, c.color);
        else {
            const float h = std::max(thickness, std::round(ch * .08f));
            solid(x, y + ch - h, w, h, c.color);
        }
    };
    if (drawExtraCursors)
        for (const auto& c : s.extraCursors)
            if ((c.shape == AfterglowVt::CursorShape::Block) == blockCursor)
                extraCursor(c);
    if (blockCursor) {
        solid(curX, curY, curW, curH, s.cursorColor);
    }
    if (drawCursor && !blockCursor) {
        const float x0 = curX;
        const float y0 = curY;
        const float w = curW;
        const float hh = curH;
        const float t = std::max(1.0f, std::round(dpr));
        if (!p.focused) {
            solid(x0, y0, w, t, s.cursorColor);
            solid(x0, y0 + hh - t, w, t, s.cursorColor);
            solid(x0, y0, t, hh, s.cursorColor);
            solid(x0 + w - t, y0, t, hh, s.cursorColor);
        } else if (s.cursorShape == AfterglowVt::CursorShape::Bar) {
            solid(x0, y0, std::max(t, std::round(float(cw) * 0.12f)), hh, s.cursorColor);
        } else {
            const float h = std::max(t, std::round(float(ch) * 0.08f));
            solid(x0, y0 + hh - h, w, h, s.cursorColor);
        }
    }
    ranges.cursorOtherStart = out.size();
    if (drawExtraCursors)
        for (const auto& c : s.extraCursors)
            if ((c.shape == AfterglowVt::CursorShape::Block) != blockCursor)
                extraCursor(c);
    if (reuse) {
        account(ranges.cursorStart, std::nullopt);
        reuse->firstChanged = same;
    }
}

// --- WindowRenderer --------------------------------------------------------

namespace {

QRhiGraphicsPipeline::TargetBlend premultipliedBlend()
{
    QRhiGraphicsPipeline::TargetBlend blend;
    blend.enable = true;
    blend.srcColor = QRhiGraphicsPipeline::One;
    blend.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
    blend.srcAlpha = QRhiGraphicsPipeline::One;
    blend.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
    return blend;
}

QRhiVertexInputLayout instanceLayout()
{
    QRhiVertexInputLayout layout;
    layout.setBindings({{sizeof(Instance), QRhiVertexInputBinding::PerInstance}});
    layout.setAttributes({
        {0, 0, QRhiVertexInputAttribute::Float4, offsetof(Instance, x)},
        {0, 1, QRhiVertexInputAttribute::Float4, offsetof(Instance, u0)},
        {0, 2, QRhiVertexInputAttribute::UNormByte4, offsetof(Instance, color)},
        {0, 3, QRhiVertexInputAttribute::UInt, offsetof(Instance, kind)},
    });
    return layout;
}

QColor toColor(std::uint32_t rgba)
{
    return QColor::fromRgb(int(rgba & 0xFF), int((rgba >> 8) & 0xFF), int((rgba >> 16) & 0xFF), int(rgba >> 24));
}

/// The clear colour premultiplied, as everything is drawn premultiplied.
QColor premultipliedClear(std::uint32_t rgba)
{
    const int a = int(rgba >> 24);
    return QColor::fromRgb(int(rgba & 0xFF) * a / 255, int((rgba >> 8) & 0xFF) * a / 255,
                           int((rgba >> 16) & 0xFF) * a / 255, a);
}

} // namespace

WindowRenderer::WindowRenderer(GpuDevice& device, QWindow* window)
    : m_device(device)
    , m_window(window)
{
    m_clock.start();
}

WindowRenderer::~WindowRenderer()
{
    // Before the frames of this window are released: a map's readback in
    // flight finishes, or is left to Qt, while the device can still end it.
    m_pointerMaps.reset();
    releaseSwapChain();
}

bool WindowRenderer::hasPointerMaps() const
{
    if (!m_post)
        return false;
    const ShaderChains& chains = m_post->chains();
    auto mapped = [](const ShaderProgramPtr& p) {
        return p && p->hasPointerMap();
    };
    return std::any_of(chains.pane.begin(), chains.pane.end(), mapped)
        || std::any_of(chains.window.begin(), chains.window.end(), mapped);
}

QPointF WindowRenderer::windowContentPoint(const QPointF& windowPixel)
{
    if (!m_pointerMaps)
        return windowPixel;
    // A readback of an offscreen frame (renderToImage) completes when the
    // frame ends, with no later frame to take it.
    m_pointerMaps->collect();
    return m_pointerMaps->unwarp(std::nullopt, windowPixel);
}

QPointF WindowRenderer::paneContentPoint(const QPointF& windowPixel, std::uint32_t pane)
{
    if (!m_pointerMaps || pane == 0)
        return windowPixel;
    m_pointerMaps->collect();
    return m_pointerMaps->unwarp(pane, windowPixel);
}

std::uint64_t WindowRenderer::pointerMapSerial() const
{
    return m_pointerMaps ? m_pointerMaps->serial() : 0;
}

bool WindowRenderer::hasOverviewCardMap() const
{
    return m_post && m_post->hasOverviewCard();
}

bool WindowRenderer::overviewAnimated() const
{
    return m_post && m_post->overviewAnimated();
}

bool WindowRenderer::overviewCardPickPending() const
{
    return m_post && m_post->overviewCardPickPending();
}

std::uint64_t WindowRenderer::requestOverviewCard(const QPointF& windowPixel)
{
    return m_post ? m_post->requestOverviewCard(windowPixel) : 0;
}

std::optional<WindowRenderer::OverviewCardPick> WindowRenderer::takeOverviewCard()
{
    if (!m_post)
        return std::nullopt;
    const std::optional<PostChain::OverviewCardPick> pick = m_post->takeOverviewCard();
    if (!pick)
        return std::nullopt;
    return OverviewCardPick{pick->serial, pick->point, pick->card};
}

FontResources& WindowRenderer::fonts()
{
    return m_device.fontResources(m_window ? m_window->devicePixelRatio() : m_devicePixelRatio, m_fontPoints);
}

QSize WindowRenderer::pixelSize() const
{
    return m_hasSwapChain ? m_swapChain->currentPixelSize() : QSize();
}

QImage WindowRenderer::readbackImage(QRhiReadbackResult& readback, bool yUp, bool opaque)
{
    QImage::Format format = QImage::Format_Invalid;
    int bytesPerPixel = 4;
    switch (readback.format) {
    case QRhiTexture::RGBA8:
        format = QImage::Format_RGBA8888_Premultiplied;
        break;
    case QRhiTexture::BGRA8:
        // The bytes B, G, R, A are one ARGB word on a little-endian host only.
        format = Q_BYTE_ORDER == Q_LITTLE_ENDIAN ? QImage::Format_ARGB32_Premultiplied
                                                 : QImage::Format_RGBA8888_Premultiplied;
        break;
    case QRhiTexture::RGB10A2: // VK_FORMAT_A2B10G10R10_UNORM_PACK32
        format = QImage::Format_A2BGR30_Premultiplied;
        break;
    case QRhiTexture::RGBA16F:
        format = QImage::Format_RGBA16FPx4_Premultiplied;
        bytesPerPixel = 8;
        break;
    case QRhiTexture::RGBA32F:
        format = QImage::Format_RGBA32FPx4_Premultiplied;
        bytesPerPixel = 16;
        break;
    default:
        break;
    }
    const QSize size = readback.pixelSize;
    const qsizetype stride = qsizetype(size.width()) * bytesPerPixel;
    if (format == QImage::Format_Invalid || size.isEmpty() || readback.data.size() < stride * size.height()) {
        return {};
    }
    // The image owns the bytes: a 4K frame is not copied once more.
    auto bytes = std::make_unique<QByteArray>(std::move(readback.data));
    auto* pixels = reinterpret_cast<uchar*>(bytes->data());
    QImage image(
        pixels, size.width(), size.height(), stride, format,
        [](void* info) {
            const std::unique_ptr<QByteArray> owned(static_cast<QByteArray*>(info));
        },
        bytes.release());
    if (bytesPerPixel != 4 || format == QImage::Format_A2BGR30_Premultiplied) {
        image = std::move(image).convertToFormat(QImage::Format_ARGB32_Premultiplied);
    } else if (readback.format == QRhiTexture::BGRA8 && format == QImage::Format_RGBA8888_Premultiplied) {
        image = std::move(image).rgbSwapped();
    }
    if (yUp) {
        image = std::move(image).flipped(Qt::Vertical);
    }
    if (opaque) {
        // A surface without alpha shows the stored colours and ignores alpha.
        const bool word = image.format() == QImage::Format_ARGB32_Premultiplied;
        for (int y = 0; y < image.height(); ++y) {
            uchar* line = image.scanLine(y);
            for (int x = 0; x < image.width(); ++x) {
                if (word) {
                    reinterpret_cast<quint32*>(line)[x] |= 0xff000000u;
                } else {
                    line[x * 4 + 3] = 0xff;
                }
            }
        }
        image.reinterpretAsFormat(word ? QImage::Format_RGB32 : QImage::Format_RGBX8888);
    }
    return image;
}

std::uint64_t WindowRenderer::captureNextFrame(CaptureDone done)
{
    m_captures.push_back({++m_lastCapture, std::move(done)});
    return m_lastCapture;
}

void WindowRenderer::cancelCapture(std::uint64_t ticket)
{
    std::erase_if(m_captures, [ticket](const Capture& capture) {
        return capture.ticket == ticket;
    });
}

bool WindowRenderer::ensureSwapChain()
{
    QRhi* rhi = m_device.rhi(m_window);
    if (!m_swapChain) {
        m_swapChain.reset(rhi->newSwapChain());
        m_swapChain->setWindow(m_window);
        // A transfer source, so captureNextFrame() can read the backbuffer.
        // On every swapchain: to set it at the first capture would need a new
        // swapchain, which frees the textures of the chains and the state of
        // their persistent buffers. Qt leaves it out on a surface that cannot
        // be read back; a capture then fails (render() logs it).
        QRhiSwapChain::Flags flags = QRhiSwapChain::UsedAsTransferSource;
        if (m_translucent) {
            flags |= QRhiSwapChain::SurfaceHasPreMulAlpha;
        }
        m_swapChain->setFlags(flags);
        m_renderPass.reset(m_swapChain->newCompatibleRenderPassDescriptor());
        m_swapChain->setRenderPassDescriptor(m_renderPass.get());
    }
    const QSize surface = m_swapChain->surfacePixelSize();
    if (surface.isEmpty()) {
        return false;
    }
    if (!m_hasSwapChain || m_swapChain->currentPixelSize() != surface) {
        m_hasSwapChain = m_swapChain->createOrResize();
    }
    return m_hasSwapChain;
}

void WindowRenderer::releaseSwapChain()
{
    // GPU resources only: the shader chains stay, and their textures and
    // pipelines are made again on the next frame.
    if (m_post) {
        m_post->release();
    }
    m_postPipelines = {};
    m_postPipelinePass.reset();
    m_swapPipelines = {};
    releaseDockFade();
    m_imageBindings.clear();
    m_pageBindings.clear();
    m_uniforms.reset();
    m_instances.reset();
    if (m_swapChain) {
        m_swapChain->destroy();
    }
    m_swapChain.reset();
    m_renderPass.reset();
    m_hasSwapChain = false;
    m_boundTextureGeneration = 0;
}

void WindowRenderer::setTranslucent(bool translucent)
{
    if (translucent == m_translucent) {
        return;
    }
    m_translucent = translucent;
    // The flag only takes effect on a new swapchain.
    if (m_swapChain) {
        releaseSwapChain();
    }
}

void WindowRenderer::setShaderChains(ShaderChains chains)
{
    // Chains may opt into a different offscreen format. Do not rely on the
    // descriptor address changing: an allocator can reuse the same address.
    m_postPipelines = {};
    m_postPipelinePass.reset();
    if (!chains.readsScrollback()) {
        m_scrollbackInitialized = false;
        m_scrollbackSettling = false;
    }
    // Maps of the old chains, and pipelines made for their programs.
    if (m_pointerMaps)
        m_pointerMaps->clear();
    // The panes' own chains stay: their scripts release them. So do the
    // targets of graphs, which only their end frees.
    if (chains.empty() && !(m_post && (m_post->hasPaneChains() || m_post->hasWindowGraphs() || m_post->hasGraphs()))) {
        m_post.reset();
        m_postWasActive = false;
        return;
    }
    if (!m_post) {
        m_post = std::make_unique<PostChain>(m_device);
    }
    m_post->setChains(std::move(chains));
}

void WindowRenderer::setPaneChains(std::uint32_t pane, PaneShaderChains chains)
{
    if (!m_post) {
        if (chains.empty())
            return;
        m_post = std::make_unique<PostChain>(m_device);
    }
    // A pack that asks for another offscreen format (HDR) makes new render
    // passes in prepare(): the grid's pipelines follow their generation.
    m_post->setPaneChains(pane, std::move(chains));
    releaseUnusedPost();
}

void WindowRenderer::setWindowGraphs(WindowGraphs graphs)
{
    if (!m_post) {
        if (graphs.empty())
            return;
        m_post = std::make_unique<PostChain>(m_device);
    }
    m_post->setWindowGraphs(std::move(graphs));
    releaseUnusedPost();
}

void WindowRenderer::endGraph(std::uint64_t graph)
{
    m_graphTime.forget(graph);
    std::erase_if(m_graphTimeChanges, [graph](const GraphTimePolicy::Change& change) {
        return change.graph == graph;
    });
    if (!m_post)
        return;
    m_post->endGraph(graph);
    releaseUnusedPost();
}

std::vector<std::uint64_t> WindowRenderer::takeGraphResets()
{
    return m_post ? m_post->takeGraphResets() : std::vector<std::uint64_t>{};
}

void WindowRenderer::writeGraphBuffers(std::uint64_t graph, std::vector<GraphBufferWrite> writes, std::uint64_t serial)
{
    if (m_post)
        m_post->writeGraphBuffers(graph, std::move(writes), serial);
}

std::vector<PostChain::GraphWriteBatch> WindowRenderer::graphWritesWaiting(std::uint64_t graph) const
{
    return m_post ? m_post->graphWritesWaiting(graph) : std::vector<PostChain::GraphWriteBatch>{};
}

bool WindowRenderer::dropGraphWrites(std::uint64_t graph, std::uint64_t serial)
{
    return m_post && m_post->dropGraphWrites(graph, serial);
}

std::optional<PostChain::GraphFrame> WindowRenderer::takeGraphFrame(std::uint64_t graph)
{
    return m_post ? m_post->takeGraphFrame(graph) : std::nullopt;
}

std::map<QString, QByteArray> WindowRenderer::graphReadbacks(std::uint64_t graph)
{
    return m_post ? m_post->graphReadbacks(graph) : std::map<QString, QByteArray>{};
}

std::vector<PostChain::GraphMemoryChange> WindowRenderer::takeGraphMemoryChanges()
{
    return m_post ? m_post->takeGraphMemoryChanges() : std::vector<PostChain::GraphMemoryChange>{};
}

std::vector<GraphTimePolicy::Change> WindowRenderer::takeGraphTimeChanges()
{
    return std::exchange(m_graphTimeChanges, {});
}

void WindowRenderer::resumeGraph(std::uint64_t graph)
{
    m_graphTime.resume(graph);
    if (m_post)
        m_post->setStoppedGraphs(m_graphTime.stoppedGraphs());
}

std::vector<std::uint64_t> WindowRenderer::takeDeviceLostGraphs()
{
    return std::exchange(m_deviceLostGraphs, {});
}

WindowRenderer::GraphFrame WindowRenderer::takeGraphFrame()
{
    GraphFrame frame;
    frame.recorded = true;
    frame.at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (m_post)
        frame.graphs = m_post->takeGraphsRan();
    return frame;
}

void WindowRenderer::beginGraphFrame(std::array<GraphFrame, 3>& frames, int slot, double gpuSeconds)
{
    // The GPU time of the frame that this slot held before, which the begin
    // of the frame waited for. The GPU time policy of graphs counts it with
    // the graphs that ran in that frame.
    if (m_gpuTimingEnabled)
        m_completedGpuSeconds = gpuSeconds;
    GraphFrame& completed = frames[std::size_t(slot) % frames.size()];
    if (completed.recorded)
        countGraphFrame(completed, gpuSeconds);
    completed = {};
    if (m_post)
        m_post->setStoppedGraphs(m_graphTime.stoppedGraphs());
}

void WindowRenderer::countGraphFrame(const GraphFrame& frame, double gpuSeconds)
{
    const std::vector<std::uint64_t> window = m_post ? m_post->scriptGraphs() : std::vector<std::uint64_t>{};
    const std::vector<GraphTimePolicy::Change> changes =
        m_graphTime.add({frame.at, gpuSeconds, frame.graphs}, window, m_device.graphTimeLimits());
    for (const GraphTimePolicy::Change& change : changes) {
        if (change.ended) {
            qCInfo(lcRender) << "Graph" << change.graph << "was suspended for GPU time" << GraphTimePolicy::StrikeCount
                             << "times in" << GraphTimePolicy::StrikeSeconds << "s: it ends";
            // Its program can stay in a chain until its owner ends it: the
            // policy keeps it stopped, with no state.
            if (m_post)
                m_post->endGraph(change.graph);
        } else {
            qCInfo(lcRender) << "Graph" << change.graph
                             << "is suspended for GPU time: the newest frame of its window took" << gpuSeconds * 1000
                             << "ms";
        }
        m_graphTimeChanges.push_back(change);
    }
}

void WindowRenderer::releaseUnusedPost()
{
    if (m_post->chains().empty() && !m_post->hasPaneChains() && !m_post->hasWindowGraphs() && !m_post->hasGraphs()) {
        m_post.reset();
        m_postWasActive = false;
    }
}

bool WindowRenderer::animating() const
{
    // A pointer map is read back when a later frame begins: frames come
    // until it has arrived, and stop then. The overview card pick is the
    // same, but only while the overview shows: a pick left over from a
    // closing deck is never needed.
    return (m_post
            && (m_post->animated() || m_scrollbackSettling || (overviewShowing() && m_post->overviewCardPickPending())))
        || overviewShowing() || transitionShowing() || (paneEffectsShowing() && m_effects.moving)
        || (m_pointerMaps && m_pointerMaps->pending());
}

bool WindowRenderer::overviewShowing() const
{
    return m_overview.open || std::abs(m_overview.amount) > 1e-3f;
}

void WindowRenderer::ensureBindings(FontResources& res)
{
    if (!m_pageBindings.empty() && m_boundTextureGeneration == res.textureGeneration)
        return;
    const auto count = std::max(res.grayTextures.size(), res.colorTextures.size());
    m_pageBindings.clear();
    const auto stages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    for (std::size_t i = 0; i < count; ++i) {
        auto binding = std::unique_ptr<QRhiShaderResourceBindings>(m_device.rhi()->newShaderResourceBindings());
        binding->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(0, stages, m_uniforms.get()),
            QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage,
                                                      res.grayTextures[i < res.grayTextures.size() ? i : 0].get(),
                                                      m_device.atlasSampler()),
            QRhiShaderResourceBinding::sampledTexture(2, QRhiShaderResourceBinding::FragmentStage,
                                                      res.colorTextures[i < res.colorTextures.size() ? i : 0].get(),
                                                      m_device.atlasSampler()),
        });
        if (!binding->create())
            throw std::runtime_error("glyph atlas binding allocation failed");
        m_pageBindings.push_back(std::move(binding));
    }
    m_boundTextureGeneration = res.textureGeneration;
}

void WindowRenderer::initResources(FontResources& res)
{
    QRhi* rhi = m_device.rhi();
    m_uniforms.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 16));
    if (!m_uniforms->create())
        throw std::runtime_error("grid uniform buffer allocation failed");
    m_instances.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::VertexBuffer, sizeof(Instance) * 8192));
    m_frameUploaded = m_lastFrameHeld = false; // the new buffer holds no frame
    if (!m_instances->create())
        throw std::runtime_error("grid instance buffer allocation failed");
    ensureBindings(res);
}

QRhiShaderResourceBindings* WindowRenderer::gridLayout()
{
    if (!m_gridLayout) {
        const auto stages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
        m_gridLayout.reset(m_device.rhi()->newShaderResourceBindings());
        m_gridLayout->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(0, stages, nullptr),
            QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
            QRhiShaderResourceBinding::sampledTexture(2, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
        });
        if (!m_gridLayout->create())
            throw std::runtime_error("grid layout binding allocation failed");
    }
    return m_gridLayout.get();
}

QRhiShaderResourceBindings* WindowRenderer::imageLayout()
{
    if (!m_imageLayout) {
        m_imageLayout.reset(m_device.rhi()->newShaderResourceBindings());
        m_imageLayout->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(
                0, QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage, nullptr),
            QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
        });
        if (!m_imageLayout->create())
            throw std::runtime_error("image layout binding allocation failed");
    }
    return m_imageLayout.get();
}

std::unique_ptr<QRhiGraphicsPipeline> WindowRenderer::makeGridPipeline(QRhiRenderPassDescriptor* pass, GridBlend blend)
{
    std::unique_ptr<QRhiGraphicsPipeline> p(m_device.rhi()->newGraphicsPipeline());
    auto targetBlend = blend == GridBlend::None ? QRhiGraphicsPipeline::TargetBlend{} : premultipliedBlend();
    if (blend == GridBlend::Subpixel) {
        // The fragment emits per-channel coverage (including text opacity).
        // out.rgb = foreground * coverage + background * (1 - coverage).
        // Keep the opaque destination alpha. Equal-colour runs share a draw.
        targetBlend.srcColor = QRhiGraphicsPipeline::ConstantColor;
        targetBlend.dstColor = QRhiGraphicsPipeline::OneMinusSrcColor;
        targetBlend.colorWrite = QRhiGraphicsPipeline::R | QRhiGraphicsPipeline::G | QRhiGraphicsPipeline::B;
    }
    p->setTargetBlends({targetBlend});
    p->setTopology(QRhiGraphicsPipeline::TriangleStrip);
    auto flags = QRhiGraphicsPipeline::Flags(QRhiGraphicsPipeline::UsesScissor);
    if (blend == GridBlend::Subpixel) {
        flags |= QRhiGraphicsPipeline::UsesBlendConstants;
    }
    p->setFlags(flags);
    p->setShaderStages({
        {QRhiShaderStage::Vertex, loadShader(QStringLiteral(":/afterglow/shaders/grid.vert.qsb"))},
        {QRhiShaderStage::Fragment, loadShader(QStringLiteral(":/afterglow/shaders/grid.frag.qsb"))},
    });
    p->setVertexInputLayout(instanceLayout());
    p->setShaderResourceBindings(gridLayout());
    p->setRenderPassDescriptor(pass);
    if (!p->create()) {
        throw std::runtime_error("failed to create the grid pipeline");
    }
    return p;
}

std::unique_ptr<QRhiGraphicsPipeline> WindowRenderer::makeImagePipeline(QRhiRenderPassDescriptor* pass, bool crossfade)
{
    std::unique_ptr<QRhiGraphicsPipeline> p(m_device.rhi()->newGraphicsPipeline());
    QRhiGraphicsPipeline::TargetBlend blend = premultipliedBlend();
    auto flags = QRhiGraphicsPipeline::Flags(QRhiGraphicsPipeline::UsesScissor);
    if (crossfade) {
        // out = texel * a + under * (1 - a): at a = 1 the texel replaces
        // what is under it, also where it is translucent.
        blend.dstColor = QRhiGraphicsPipeline::OneMinusConstantAlpha;
        blend.dstAlpha = QRhiGraphicsPipeline::OneMinusConstantAlpha;
        flags |= QRhiGraphicsPipeline::UsesBlendConstants;
    }
    p->setTargetBlends({blend});
    p->setTopology(QRhiGraphicsPipeline::TriangleStrip);
    p->setFlags(flags);
    p->setShaderStages({
        {QRhiShaderStage::Vertex, loadShader(QStringLiteral(":/afterglow/shaders/grid.vert.qsb"))},
        {QRhiShaderStage::Fragment, loadShader(QStringLiteral(":/afterglow/shaders/image.frag.qsb"))},
    });
    p->setVertexInputLayout(instanceLayout());
    p->setShaderResourceBindings(imageLayout());
    p->setRenderPassDescriptor(pass);
    if (!p->create()) {
        throw std::runtime_error("failed to create the image pipeline");
    }
    return p;
}

QRhiShaderResourceBindings* WindowRenderer::imageBindings(QRhiTexture* texture, std::uint64_t serial)
{
    ImageBinding& b = m_imageBindings[serial];
    if (!b.srb) {
        b.srb.reset(m_device.rhi()->newShaderResourceBindings());
        b.srb->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(
                0, QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage, m_uniforms.get()),
            QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, texture,
                                                      m_device.imageSampler()),
        });
        if (!b.srb->create())
            throw std::runtime_error("image binding allocation failed");
    }
    b.lastUsed = m_frameCounter;
    return b.srb.get();
}

QRhiTextureRenderTarget* WindowRenderer::dockFadeTarget(const QSize& size)
{
    if (m_dockFadeTexture && m_dockFadeTexture->pixelSize() == size)
        return m_dockFadeTarget.get();
    releaseDockFade();
    QRhi* rhi = m_device.rhi();
    m_dockFadeTexture.reset(rhi->newTexture(QRhiTexture::RGBA8, size, 1, QRhiTexture::RenderTarget));
    if (!m_dockFadeTexture->create())
        throw std::runtime_error("dock fade texture allocation failed");
    m_dockFadeTarget.reset(rhi->newTextureRenderTarget({m_dockFadeTexture.get()}));
    m_dockFadePass.reset(m_dockFadeTarget->newCompatibleRenderPassDescriptor());
    m_dockFadeTarget->setRenderPassDescriptor(m_dockFadePass.get());
    if (!m_dockFadeTarget->create())
        throw std::runtime_error("dock fade target allocation failed");
    ++m_dockFadeGeneration;
    return m_dockFadeTarget.get();
}

void WindowRenderer::releaseDockFade()
{
    m_dockFadePipelines = {};
    m_dockFadeTarget.reset();
    m_dockFadePass.reset();
    m_dockFadeTexture.reset();
}

namespace {

const char* frameOpName(QRhi::FrameOpResult result)
{
    switch (result) {
    case QRhi::FrameOpSuccess:
        return "success";
    case QRhi::FrameOpError:
        return "error";
    case QRhi::FrameOpSwapChainOutOfDate:
        return "swapchain out of date";
    case QRhi::FrameOpDeviceLost:
        return "device lost";
    }
    return "unknown";
}

/// What a pane's docks leave of @p area. They are stacked from its edges
/// inward, each spanning a whole side of what the docks before it left, so
/// what is left is one rectangle. A dock in any order is found: each step
/// peels one that spans a side of what is left, and shrinks it.
QRect dockedContent(QRect area, const std::vector<WindowRenderer::Pane::Dock>& docks)
{
    for (bool peeled = !docks.empty(); peeled;) {
        peeled = false;
        for (const WindowRenderer::Pane::Dock& dock : docks) {
            const QRect r = dock.rect.intersected(area);
            if (r.isEmpty())
                continue;
            const bool across = r.left() == area.left() && r.right() == area.right();
            const bool along = r.top() == area.top() && r.bottom() == area.bottom();
            if (across && r.top() == area.top())
                area.setTop(r.bottom() + 1);
            else if (across && r.bottom() == area.bottom())
                area.setBottom(r.top() - 1);
            else if (along && r.left() == area.left())
                area.setLeft(r.right() + 1);
            else if (along && r.right() == area.right())
                area.setRight(r.left() - 1);
            else
                continue;
            peeled = true;
        }
    }
    return area;
}

/// Draws each pane's overlay as it shows now. Where the overlay transition
/// runs (@p hosts given), a pane whose overlay fades draws the overlay, and
/// the pane as it shows without the overlay goes into @p hosts, for the
/// transition to blend from; @p progress gets the fade at the pane's index,
/// -1 elsewhere. Without the transition, an overlay switches at once: it
/// shows from halfway through its fade. A full-pane overlay's grid takes the
/// pane's place. A popup stays in Pane::overlay, to be drawn over the pane:
/// a resolved pane has no other overlay.
void resolveOverlays(std::vector<WindowRenderer::Pane>& panes, std::vector<WindowRenderer::Pane>* hosts = nullptr,
                     std::vector<float>* progress = nullptr)
{
    if (progress)
        progress->assign(panes.size(), -1.0f);
    for (std::size_t i = 0; i < panes.size(); ++i) {
        WindowRenderer::Pane& pane = panes[i];
        if (!pane.overlay)
            continue;
        WindowRenderer::Pane::Overlay overlay = *std::exchange(pane.overlay, std::nullopt);
        if (!overlay.snapshot)
            continue;
        const float fade = std::isfinite(overlay.progress) ? std::clamp(overlay.progress, 0.0f, 1.0f) : 1.0f;
        const bool blends = hosts && fade > 0.0f && fade < 1.0f;
        if (blends) {
            hosts->push_back(pane);
            if (progress)
                (*progress)[i] = fade;
        }
        if (!blends && fade < 0.5f)
            continue;
        if (overlay.popup) {
            overlay.progress = 1.0f;
            pane.overlay = std::move(overlay);
        } else {
            // The overlay's grid in the pane's place: the pane's rectangle,
            // focus, opacity, chain inputs and effects stay.
            pane.snapshot = overlay.snapshot;
            pane.params.cursorPosition = overlay.cursorPosition;
            pane.params.scrollShift = overlay.scrollShift;
            pane.params.hoveredLink = overlay.hoveredLink;
            pane.params.hoverRow = overlay.hoverRow;
            pane.params.hoverColStart = overlay.hoverColStart;
            pane.params.hoverColEnd = overlay.hoverColEnd;
        }
    }
}

/// A popup over @p pane, once its overlays are resolved.
const WindowRenderer::Pane::Overlay* popupOver(const WindowRenderer::Pane& pane)
{
    return pane.overlay && pane.overlay->popup && pane.overlay->snapshot ? &*pane.overlay : nullptr;
}

/// The params of @p popup's grid over @p pane: the pane's, in the popup's
/// rectangle and with the popup's own grid state.
FrameBuilder::PaneParams popupParams(const WindowRenderer::Pane& pane, const WindowRenderer::Pane::Overlay& popup)
{
    FrameBuilder::PaneParams params = pane.params;
    params.rect = popup.popup->rect;
    params.contentOrigin = popup.popup->rect.topLeft();
    params.cursorPosition = popup.cursorPosition;
    params.scrollShift = popup.scrollShift;
    params.hoveredLink = popup.hoveredLink;
    params.hoverRow = popup.hoverRow;
    params.hoverColStart = popup.hoverColStart;
    params.hoverColEnd = popup.hoverColEnd;
    return params;
}

/// Calls @p fn with the parts of @p area outside @p hole: @p area itself
/// when they do not meet, else up to four bands around the hole.
template<typename Fn>
void forEachAround(const QRect& area, const QRect& hole, Fn&& fn)
{
    const QRect h = hole.intersected(area);
    if (h.isEmpty()) {
        if (!area.isEmpty())
            fn(area);
        return;
    }
    const QRect parts[] = {
        QRect(QPoint(area.left(), area.top()), QPoint(area.right(), h.top() - 1)),
        QRect(QPoint(area.left(), h.bottom() + 1), QPoint(area.right(), area.bottom())),
        QRect(QPoint(area.left(), h.top()), QPoint(h.left() - 1, h.bottom())),
        QRect(QPoint(h.right() + 1, h.top()), QPoint(area.right(), h.bottom())),
    };
    for (const QRect& part : parts) {
        if (!part.isEmpty())
            fn(part);
    }
}

} // namespace

const PaneSnapshot& WindowRenderer::popupFrame(const Pane::Overlay& overlay, int cols, int rows)
{
    const Pane::Overlay::Popup& popup = *overlay.popup;
    PopupFrame& frame = m_popupFrames[overlay.snapshot->identity.value()];
    frame.seenFrame = m_frameCounter + 1;
    const std::uint32_t background = overlay.snapshot->defaultBg;
    if (frame.snapshot && frame.cols == cols && frame.rows == rows && frame.title == popup.title
        && frame.roundedCorners == popup.roundedCorners && frame.bidi == popup.bidi
        && frame.borderColor == popup.borderColor && frame.titleColor == popup.titleColor
        && frame.background == background)
        return *frame.snapshot;
    if (!frame.snapshot)
        frame.snapshot = std::make_unique<PaneSnapshot>();
    frame.cols = cols;
    frame.rows = rows;
    frame.title = popup.title;
    frame.roundedCorners = popup.roundedCorners;
    frame.bidi = popup.bidi;
    frame.borderColor = popup.borderColor;
    frame.titleColor = popup.titleColor;
    frame.background = background;

    PaneSnapshot& s = *frame.snapshot;
    s.cols = std::max(2, cols);
    s.rows = std::max(2, rows);
    s.cells.assign(std::size_t(s.cols) * std::size_t(s.rows), SnapshotCell{});
    s.graphemes.clear();
    s.links.clear();
    s.lineSizes.clear();
    s.logicalToVisual.clear();
    s.images.clear();
    s.extraCursors.clear();
    s.cursorVisible = false;
    s.defaultBg = background;
    s.defaultFg = popup.borderColor | 0xff000000u;
    for (int y = 0; y < s.rows; ++y) {
        for (int x = 0; x < s.cols; ++x)
            s.cells[std::size_t(y) * std::size_t(s.cols) + std::size_t(x)].logicalColumn = x;
    }
    auto put = [&s](int x, int y, char32_t cp, std::uint32_t color) {
        SnapshotCell& cell = s.cells[std::size_t(y) * std::size_t(s.cols) + std::size_t(x)];
        cell.cp = cp;
        cell.fg = color | 0xff000000u;
        cell.underlineColor = cell.fg;
        return &cell;
    };
    // Corners as box-drawing sprites: the line meets itself exactly at any
    // cell size.
    const int right = s.cols - 1, bottom = s.rows - 1;
    for (int x = 1; x < right; ++x) {
        put(x, 0, U'\u2500', popup.borderColor);
        put(x, bottom, U'\u2500', popup.borderColor);
    }
    for (int y = 1; y < bottom; ++y) {
        put(0, y, U'\u2502', popup.borderColor);
        put(right, y, U'\u2502', popup.borderColor);
    }
    const bool round = popup.roundedCorners;
    put(0, 0, round ? U'\u256D' : U'\u250C', popup.borderColor);
    put(right, 0, round ? U'\u256E' : U'\u2510', popup.borderColor);
    put(0, bottom, round ? U'\u2570' : U'\u2514', popup.borderColor);
    put(right, bottom, round ? U'\u256F' : U'\u2518', popup.borderColor);

    // The title in the top edge, "─ title ─", cut with an ellipsis where it
    // does not fit: a grapheme cluster to a cell or two.
    int room = s.cols - 6;
    if (room >= 1 && !popup.title.empty()) {
        struct Cluster
        {
            std::u32string text;
            int width = 1;
        };
        std::vector<Cluster> clusters;
        AfterglowVt::Unicode::GraphemeSegmenter segmenter;
        for (const char32_t cp : QString::fromStdString(popup.title).toStdU32String()) {
            if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0))
                continue;
            const AfterglowVt::Unicode::Props props = AfterglowVt::Unicode::props(cp);
            if (segmenter.breaksBefore(props) || clusters.empty()) {
                // A zero-width character with nothing to join (a format
                // character, a lone mark) would take a blank cell.
                if (props.width == 0)
                    continue;
                clusters.push_back({std::u32string(1, cp), std::clamp(int(props.width), 1, 2)});
            } else {
                clusters.back().text += cp;
                if (cp == AfterglowVt::Unicode::VariationSelector16
                    && AfterglowVt::Unicode::props(clusters.back().text.front()).widensWithVs16)
                    clusters.back().width = 2;
            }
        }
        int width = 0;
        for (const Cluster& c : clusters)
            width += c.width;
        if (clusters.empty())
            room = 0;
        else if (width > room) {
            // Keep what fits beside the ellipsis.
            int kept = 0;
            std::size_t count = 0;
            while (count < clusters.size() && kept + clusters[count].width <= room - 1)
                kept += clusters[count++].width;
            clusters.resize(count);
            clusters.push_back({std::u32string(1, U'\u2026'), 1});
        }
        if (popup.bidi != AfterglowVt::BidiMode::Off && clusters.size() > 1) {
            // Each cluster in its visual place, by its first character, as
            // PaneSnapshot::applyBidi places a pane's.
            const auto count = FriBidiStrIndex(clusters.size());
            std::vector<FriBidiChar> characters;
            for (const Cluster& c : clusters)
                characters.push_back(FriBidiChar(c.text.front()));
            std::vector<FriBidiCharType> types(clusters.size());
            std::vector<FriBidiBracketType> brackets(clusters.size());
            std::vector<FriBidiLevel> levels(clusters.size());
            std::vector<FriBidiStrIndex> map(clusters.size());
            std::iota(map.begin(), map.end(), FriBidiStrIndex(0));
            fribidi_get_bidi_types(characters.data(), count, types.data());
            fribidi_get_bracket_types(characters.data(), count, types.data(), brackets.data());
            FriBidiParType direction = popup.bidi == AfterglowVt::BidiMode::LeftToRight ? FRIBIDI_PAR_LTR
                : popup.bidi == AfterglowVt::BidiMode::RightToLeft                      ? FRIBIDI_PAR_RTL
                                                                                        : FRIBIDI_PAR_ON;
            if (fribidi_get_par_embedding_levels_ex(types.data(), brackets.data(), count, &direction, levels.data())
                && fribidi_reorder_line(0, types.data(), count, 0, direction, levels.data(), nullptr, map.data())) {
                std::vector<Cluster> visual;
                visual.reserve(clusters.size());
                for (const FriBidiStrIndex logical : map)
                    visual.push_back(std::move(clusters[std::size_t(logical)]));
                clusters = std::move(visual);
            }
        }
        int x = 3;
        if (room > 0)
            put(2, 0, U' ', popup.borderColor);
        for (const Cluster& c : clusters) {
            SnapshotCell* cell = put(x, 0, c.text.front(), popup.titleColor);
            cell->width = std::uint8_t(c.width);
            if (c.text.size() > 1) {
                s.graphemes.emplace_back(c.text.substr(1));
                cell->grapheme = std::uint32_t(s.graphemes.size());
            }
            if (c.width == 2)
                put(x + 1, 0, 0, popup.titleColor)->width = 0;
            x += c.width;
        }
        if (room > 0)
            put(x, 0, U' ', popup.borderColor);
    }
    ++s.version;
    return s;
}

// The overview's cards, the tab a switch leaves and a closing pane take the
// tab image, which an overlay transition would need too: their overlays
// switch at once.
void WindowRenderer::setOverview(Overview overview)
{
    for (OverviewTab& tab : overview.otherTabs)
        resolveOverlays(tab.panes);
    m_overview = std::move(overview);
}

void WindowRenderer::setTabTransition(TabTransition transition)
{
    resolveOverlays(transition.from.panes);
    m_transition = std::move(transition);
}

float WindowRenderer::drawEventSeed() const
{
    return m_seedOverride ? PhosphorShaders::clampLegSeed(*m_seedOverride) : PhosphorShaders::drawLegSeed();
}

void WindowRenderer::setPaneEffects(PaneEffects effects)
{
    if (effects.closing) {
        std::vector<Pane> closing{std::move(*effects.closing)};
        resolveOverlays(closing);
        effects.closing = std::move(closing.front());
    }
    m_effects = std::move(effects);
}

WindowRenderer::FrameResult WindowRenderer::render(const std::vector<Pane>& panes,
                                                   const std::vector<std::pair<QRect, std::uint32_t>>& overlays,
                                                   std::uint32_t clearColor, QRhiTexture* overlayTexture,
                                                   std::uint64_t overlaySerial)
{
    // Taken first: a frame that fails before it draws forgets them too, so
    // no pointer to a dock outlives the call.
    const std::vector<Pane> docks = std::exchange(m_docks, {});
    m_completedGpuSeconds = 0;
    if (!m_hasSwapChain) {
        return FrameResult::Failed;
    }
    FrameResult result = FrameResult::Failed;
    int frameSlot = -1;
    bool deviceLost = false;
    // A failure that repeats every frame (a lost device) is logged once, until
    // a frame presents again.
    auto failed = [this, &deviceLost](const char* call, QRhi::FrameOpResult r) {
        if (r == QRhi::FrameOpDeviceLost)
            deviceLost = true;
        if (!std::exchange(m_frameFailureLogged, true))
            qCWarning(lcRender, "Vulkan %s failed: %s", call, frameOpName(r));
    };
    QRhi* rhi = m_device.rhi();
    Target target;
    target.size = m_swapChain->currentPixelSize();
    target.begin = [this, rhi, &target, &result, &failed, &frameSlot]() -> QRhiCommandBuffer* {
        auto begin = [this, rhi] {
            const auto r = rhi->beginFrame(m_swapChain.get());
#ifdef AFTERGLOW_QT_612_FRAME_RECOVERY
            if (r != QRhi::FrameOpSuccess && !rhi->isRecordingFrame())
                recoverFailedWaylandFrame(m_window);
#endif
            return r;
        };
        QRhi::FrameOpResult r = begin();
        if (r == QRhi::FrameOpSwapChainOutOfDate) {
            // Recreate even if the pixel size has not changed: the surface
            // can become out of date during window mapping or transfer.
            m_hasSwapChain = false;
            if (!ensureSwapChain()) {
                // No surface yet: the host's next frame waits for one.
                result = FrameResult::Retry;
                return nullptr;
            }
            r = begin();
        }
        if (r == QRhi::FrameOpSwapChainOutOfDate) {
            // Out of date twice is a resize in progress.
            result = FrameResult::Retry;
            return nullptr;
        }
        if (r != QRhi::FrameOpSuccess) {
            // A lost device or an error: nothing in Afterglow recovers either,
            // so the next frame fails the same way.
            failed("beginFrame", r);
            return nullptr;
        }
        target.size = m_swapChain->currentPixelSize();
        auto* cb = m_swapChain->currentFrameCommandBuffer();
        frameSlot = rhi->currentFrameSlot();
        beginGraphFrame(m_graphFrames, frameSlot, cb->lastCompletedGpuTime());
        return cb;
    };
    target.renderTarget = [this] {
        return m_swapChain->currentFrameRenderTarget();
    };
    target.renderPass = m_renderPass.get();
    target.pipelines = &m_swapPipelines;
    target.end = [this, rhi, &result, &failed] {
        const auto r = rhi->endFrame(m_swapChain.get());
        if (r == QRhi::FrameOpSuccess) {
            ++m_submittedFrames;
            m_frameFailureLogged = false;
            result = FrameResult::Presented;
        } else if (r == QRhi::FrameOpSwapChainOutOfDate) {
            m_hasSwapChain = false;
            result = FrameResult::Retry;
        } else {
            failed("endFrame", r);
        }
    };
    // A capture reads the backbuffer after the last pass, and waits for it
    // once the frame ends: a screenshot is wanted at once, not frames later.
    std::vector<Capture> captures = std::exchange(m_captures, {});
    // Qt holds a pointer to the result from the last pass until the readback
    // completes: in finish(), or in a later beginFrame of any window when
    // endFrame fails. So finish() runs whenever the readback was queued,
    // whatever the frame gave, and the result is on the heap: after a finish()
    // that fails (a lost device), Qt can still write it, and it is not freed.
    auto readback = captures.empty() ? nullptr : std::make_unique<QRhiReadbackResult>();
    bool queued = false;
    const auto keep = qScopeGuard([&readback, &queued] {
        if (queued)
            static_cast<void>(readback.release());
    });
    if (readback) {
        target.finalUpdates = [rhi, pending = readback.get(), &queued] {
            QRhiResourceUpdateBatch* u = rhi->nextResourceUpdateBatch();
            u->readBackTexture(QRhiReadbackDescription(), pending);
            queued = true;
            return u;
        };
    }
    renderTo(target, panes, docks, overlays, clearColor, overlayTexture, overlaySerial);
    GraphFrame recorded = takeGraphFrame();
    if (deviceLost && !std::exchange(m_deviceLost, true)) {
        // The frames in flight and this one possibly hung the GPU: their
        // scripts get a strike (GraphStrikes), which their owner writes.
        std::set<std::uint64_t> graphs(recorded.graphs.begin(), recorded.graphs.end());
        for (const GraphFrame& frame : m_graphFrames)
            graphs.insert(frame.graphs.begin(), frame.graphs.end());
        m_deviceLostGraphs.assign(graphs.begin(), graphs.end());
        if (!m_deviceLostGraphs.empty())
            qCWarning(lcRender) << "The GPU device was lost while" << m_deviceLostGraphs.size()
                                << "script graphs ran in the frames in flight";
        m_graphFrames = {};
    } else if (frameSlot >= 0) {
        m_graphFrames[std::size_t(frameSlot) % m_graphFrames.size()] = std::move(recorded);
    }
    if (captures.empty()) {
        return result;
    }
    QImage image;
    if (queued && rhi->finish() == QRhi::FrameOpSuccess) {
        if (result == FrameResult::Presented) {
            const bool read = !readback->data.isEmpty();
            const auto format = readback->format;
            if (read)
                image = readbackImage(*readback, rhi->isYUpInFramebuffer(), !m_translucent);
            if (image.isNull() && !std::exchange(m_readbackFailureLogged, true)) {
                if (read)
                    qCWarning(lcRender, "A screenshot cannot use the swapchain format %d", int(format));
                else
                    qCWarning(lcRender, "A screenshot cannot read the swapchain back on this GPU driver");
            }
        }
        readback.reset();
    }
    if (result == FrameResult::Retry) {
        // The frame is drawn again (a resize, a surface that went out of
        // date): that frame serves these captures, before later ones.
        m_captures.insert(m_captures.begin(), std::make_move_iterator(captures.begin()),
                          std::make_move_iterator(captures.end()));
    } else {
        for (const auto& capture : captures)
            capture.done(image);
    }
    return result;
}

QImage WindowRenderer::renderToImage(const QSize& size, const std::vector<Pane>& panes,
                                     const std::vector<std::pair<QRect, std::uint32_t>>& overlays,
                                     std::uint32_t clearColor)
{
    const std::vector<Pane> docks = std::exchange(m_docks, {}); // as render() takes them
    QRhi* rhi = m_device.rhi(m_window);
    if (!m_offscreenTexture || m_offscreenTexture->pixelSize() != size) {
        m_offscreenPipelines = {};
        m_offscreenTarget.reset();
        // Pipelines made for the old descriptor must not match a new one at
        // the same address.
        if (m_post && m_offscreenPass)
            m_post->forgetPass(m_offscreenPass.get());
        m_offscreenPass.reset();
        m_offscreenTexture.reset(rhi->newTexture(QRhiTexture::RGBA8, size, 1,
                                                 QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        if (!m_offscreenTexture->create())
            throw std::runtime_error("offscreen texture allocation failed");
        m_offscreenTarget.reset(rhi->newTextureRenderTarget({m_offscreenTexture.get()}));
        m_offscreenPass.reset(m_offscreenTarget->newCompatibleRenderPassDescriptor());
        m_offscreenTarget->setRenderPassDescriptor(m_offscreenPass.get());
        if (!m_offscreenTarget->create())
            throw std::runtime_error("offscreen target allocation failed");
    }
    QRhiReadbackResult readback;
    QRhiCommandBuffer* cb = nullptr;
    int frameSlot = -1;
    Target target;
    target.size = size;
    target.begin = [this, rhi, &cb, &frameSlot]() -> QRhiCommandBuffer* {
        if (rhi->beginOffscreenFrame(&cb) != QRhi::FrameOpSuccess)
            return nullptr;
        // As for the swapchain: the time is that of the offscreen frame
        // that this slot held before.
        frameSlot = rhi->currentFrameSlot();
        beginGraphFrame(m_offscreenGraphFrames, frameSlot, cb->lastCompletedGpuTime());
        return cb;
    };
    target.renderTarget = [this] {
        return m_offscreenTarget.get();
    };
    target.renderPass = m_offscreenPass.get();
    target.pipelines = &m_offscreenPipelines;
    target.finalUpdates = [this, rhi, &readback] {
        QRhiResourceUpdateBatch* u = rhi->nextResourceUpdateBatch();
        u->readBackTexture(QRhiReadbackDescription(m_offscreenTexture.get()), &readback);
        return u;
    };
    // An offscreen frame completes, readbacks included, when it ends.
    target.end = [rhi] {
        rhi->endOffscreenFrame();
    };
    renderTo(target, panes, docks, overlays, clearColor, nullptr, 0);
    GraphFrame recorded = takeGraphFrame();
    if (frameSlot >= 0)
        m_offscreenGraphFrames[std::size_t(frameSlot) % m_offscreenGraphFrames.size()] = std::move(recorded);
    return readbackImage(readback, false, false);
}

void WindowRenderer::renderTo(const Target& target, const std::vector<Pane>& givenPanes, const std::vector<Pane>& docks,
                              const std::vector<std::pair<QRect, std::uint32_t>>& overlays, std::uint32_t clearColor,
                              QRhiTexture* overlayTexture, std::uint64_t overlaySerial)
{
    // Overlays are resolved first: every pass below sees one grid per pane,
    // and a popup over it as Pane::overlay.
    // An overlay that fades runs the overlay transition, which blends from
    // the pane under it in the tab image: not while the overview, a tab
    // switch or a closing pane has that image.
    const bool tabImageTaken = (overviewShowing() && !m_overview.otherTabs.empty())
        || (transitionShowing() && !m_transition.from.panes.empty())
        || (paneEffectsShowing() && m_effects.closing.has_value());
    const bool overlayTransitions = m_post && m_post->hasOverlayTransition() && !tabImageTaken;
    std::vector<Pane> resolvedPanes;
    std::vector<Pane> overlayHosts; ///< the panes under fading overlays, as they show without them
    std::vector<float> overlayFades; ///< by pane: how far its overlay has faded in, or -1
    // A popup that shows whole is drawn as it is given: only the others
    // change the panes, which then go into a copy.
    const bool overlaid = std::any_of(givenPanes.begin(), givenPanes.end(), [](const Pane& pane) {
        return pane.overlay && !(pane.overlay->popup && pane.overlay->snapshot && pane.overlay->progress >= 1.0f);
    });
    if (overlaid) {
        resolvedPanes = givenPanes;
        resolveOverlays(resolvedPanes, overlayTransitions ? &overlayHosts : nullptr, &overlayFades);
    } else {
        overlayFades.assign(givenPanes.size(), -1.0f);
    }
    const std::vector<Pane>& panes = overlaid ? resolvedPanes : givenPanes;

    QRhi* rhi = m_device.rhi();
    QRhiCommandBuffer* cb = target.begin();
    if (!cb) {
        return;
    }
    RenderFrame frame(cb, target.end);
    // Readbacks of pointer maps complete when a frame begins: take them in
    // every frame, also one whose chains have no map any more, so that the
    // maps stop asking for frames (animating()).
    if (m_pointerMaps)
        m_pointerMaps->collect();
    FontResources& res = fonts();
    if (m_fontEpoch != m_device.fontEpoch()) {
        m_builder.clearShapeCache();
        m_fontEpoch = m_device.fontEpoch();
    }
    m_builder.startFrame();

    // Panes outside the current tab are built too, after the visible ones:
    // overview cards of other tabs, the tab a switch leaves, or a closing
    // pane. Each is drawn in turn into PostChain::tabImageTarget().
    const bool transition = m_post && transitionShowing() && !m_transition.from.panes.empty();
    const bool ghost = m_post && paneEffectsShowing() && m_effects.closing.has_value();
    const bool otherTabs = (m_post && overviewShowing() && !m_overview.otherTabs.empty()) || transition || ghost;
    std::vector<Pane> combined;
    struct TabSlice
    {
        int tab;
        std::size_t begin, end;
        bool sharp; ///< holds the highlighted pane: kept at full resolution
        int tile = -1;
        bool card = true; ///< an overview card, a tab being left is not
        int focusedPane = -1; ///< index relative to begin of the tab's active pane, or -1
        const std::vector<std::pair<QRect, std::uint32_t>>* overlays = nullptr;
        std::vector<ShaderRegionState> regions{};
        ShaderRegionState window{};
    };
    std::vector<TabSlice> slices;
    if (transition || ghost) {
        // The tab being left, or a closed pane's last frame: full resolution, not a card.
        combined = panes;
        TabSlice slice{transition ? m_transition.from.index : m_overview.currentTab, combined.size(), 0, true};
        slice.card = false;
        slice.focusedPane = transition ? m_transition.from.focusedPane : 0;
        if (transition)
            combined.insert(combined.end(), m_transition.from.panes.begin(), m_transition.from.panes.end());
        else
            combined.push_back(*m_effects.closing);
        slice.end = combined.size();
        if (transition)
            slice.overlays = &m_transition.from.overlays;
        slices.push_back(slice);
    } else if (otherTabs) {
        combined = panes;
        for (const OverviewTab& tab : m_overview.otherTabs) {
            TabSlice slice{tab.index, combined.size(), 0, false};
            slice.focusedPane = tab.focusedPane;
            slice.overlays = &tab.overlays;
            for (const Pane& pane : tab.panes) {
                combined.push_back(pane);
                slice.sharp |= pane.params.highlighted;
            }
            slice.end = combined.size();
            if (slice.end > slice.begin)
                slices.push_back(slice);
        }
    }
    // The panes under fading overlays go after the others: drawn first, with
    // the layer and pane chains, into the tab image. There are none while
    // other tabs have that image (overlayTransitions).
    std::size_t hostBegin = 0;
    if (!overlayHosts.empty()) {
        if (!otherTabs)
            combined = panes;
        hostBegin = combined.size();
        combined.insert(combined.end(), overlayHosts.begin(), overlayHosts.end());
    }
    const std::vector<Pane>& drawn = otherTabs || !overlayHosts.empty() ? combined : panes;
    const std::size_t visibleCount = panes.size();

    std::size_t glyphBound = 0;
    auto countGlyphs = [&glyphBound](const PaneSnapshot& snapshot) {
        glyphBound += snapshot.cells.size();
        for (const auto& extra : snapshot.graphemes)
            glyphBound += extra.size();
    };
    for (const auto& pane : drawn) {
        countGlyphs(*pane.snapshot);
        for (const auto& dock : pane.docks)
            countGlyphs(*dock.snapshot);
        if (const Pane::Overlay* popup = popupOver(pane)) {
            countGlyphs(*popup->snapshot);
            // Its border: the edges, and the title in the top one.
            glyphBound +=
                2 * std::size_t(popup->snapshot->cols + popup->snapshot->rows) + 8 + popup->popup->title.size();
        }
    }
    // A window dock's own docks are not drawn (setDocks).
    for (const auto& dock : docks)
        countGlyphs(*dock.snapshot);
    res.glyphs.beginFrame(glyphBound, rhi->resourceLimit(QRhi::TextureSizeMax));
    // Which chains run this frame, before anything reads active(): the panes
    // below choose subpixel text by it, and prepare() sizes for it.
    if (m_post) {
        m_post->setOverviewShowing(overviewShowing());
        m_post->setTransitionShowing(transitionShowing());
        // Pane effects also run, first, under the overview and a tab switch.
        m_post->setPaneEffectsShowing(m_effects.active);
        m_post->setOverlayTransitionShowing(!overlayHosts.empty());
    }
    const bool post = m_post && m_post->active();
    if (m_post && !post && m_postWasActive) {
        // The last event ended: free what only the chains used (window-sized
        // textures, buffers, copies). Pipelines stay for the next one.
        m_post->releaseIdle();
    }
    m_postWasActive = post;
    if (!post || !m_post->readsScrollback()) {
        // Nothing eases the count while no chain reads it.
        m_scrollbackSettling = false;
        m_scrollbackInitialized = false;
    }
    // A pane's instances, from its cache when nothing it shows has changed.
    // Subpixel text needs an opaque target that no chain resamples.
    // A pane under a fading popup shows in the frame twice, once with the
    // popup and once without it (with another focus while the popup runs):
    // the second gets a cache of its own, or both rebuild each frame. The
    // pane under a full-pane overlay shows once, and keeps its cache.
    auto appendPane = [&](const Pane& pane, bool subpixelTarget, bool overlayHost = false) -> DrawRange {
        const auto first = std::uint32_t(m_frame.size());
        FrameBuilder::PaneParams pp = pane.params;
        // A popup that runs over the pane has its keyboard: the pane's cursor
        // shows unfocused.
        if (const Pane::Overlay* popup = popupOver(pane); popup && popup->running)
            pp.focused = false;
        pp.allowSubpixel = pp.allowSubpixel && subpixelTarget && pp.backgroundAlpha == 255
            && !pane.snapshot->hasTransparentBackgrounds;
        // Blink phases that cannot change what is drawn do not rebuild the pane.
        const bool cursorBlinks = pp.cursorBlinkOverride < 0 ? pane.snapshot->cursorBlink : pp.cursorBlinkOverride != 0;
        if (!pp.focused || !cursorBlinks)
            pp.cursorBlinkOn = true;
        if (!pane.snapshot->hasBlinkingText)
            pp.textBlinkOn = true;
        const std::uint64_t identity = pane.snapshot->identity.value();
        const auto seen = m_paneCache.find(identity);
        const bool twice = overlayHost && seen != m_paneCache.end() && seen->second.seenFrame == m_frameCounter + 1;
        PaneCache& cache = (twice ? m_hostPaneCache : m_paneCache)[identity];
        const bool reusable = cache.snapshotVersion == pane.snapshot->version && cache.fontEpoch == m_fontEpoch
            && cache.glyphEpoch == res.glyphs.epoch() && cache.fontIdentity == res.fonts->identity()
            && cache.rect == pp.rect && cache.origin == pp.contentOrigin && cache.focused == pp.focused
            && cache.blinkOn == pp.cursorBlinkOn && cache.textBlinkOn == pp.textBlinkOn
            && cache.cursorBlinkOverride == pp.cursorBlinkOverride && cache.cursorPosition == pp.cursorPosition
            && cache.scrollShift == pp.scrollShift && cache.backgroundAlpha == pp.backgroundAlpha
            && cache.allowSubpixel == pp.allowSubpixel && cache.hoveredLink == pp.hoveredLink
            && cache.hoverRow == pp.hoverRow && cache.hoverColStart == pp.hoverColStart
            && cache.hoverColEnd == pp.hoverColEnd;
        // Of the pane's instances, how many lead the same as at its last build.
        std::size_t paneSame = cache.instances.size();
        if (!reusable) {
            // Rows name their glyphs: new fonts or a new glyph cache build
            // every row again.
            if (cache.fontEpoch != m_fontEpoch || cache.glyphEpoch != res.glyphs.epoch()
                || cache.fontIdentity != res.fonts->identity())
                cache.rows = {};
            m_scratch.clear();
            FrameBuilder::Ranges ranges;
            FrameBuilder::Reuse reuse{cache.rows, cache.instances};
            try {
                m_builder.buildPane(*pane.snapshot, pp, *res.fonts, res.glyphs, m_scratch, ranges, &reuse);
            } catch (...) {
                // The rows may describe the build that failed.
                cache.rows = {};
                cache.snapshotVersion = 0;
                throw;
            }
            paneSame = reuse.firstChanged;
            m_stats.rowsKept += reuse.rowsKept;
            m_stats.rowsBuilt += reuse.rowsBuilt;
            cache.instances.swap(m_scratch);
            cache.ranges = ranges;
            cache.snapshotVersion = pane.snapshot->version;
            cache.fontEpoch = m_fontEpoch;
            cache.glyphEpoch = res.glyphs.epoch();
            cache.fontIdentity = res.fonts->identity();
            cache.rect = pp.rect;
            cache.origin = pp.contentOrigin;
            cache.focused = pp.focused;
            cache.blinkOn = pp.cursorBlinkOn;
            cache.cursorBlinkOverride = pp.cursorBlinkOverride;
            cache.textBlinkOn = pp.textBlinkOn;
            cache.cursorPosition = pp.cursorPosition;
            cache.scrollShift = pp.scrollShift;
            cache.backgroundAlpha = pp.backgroundAlpha;
            cache.allowSubpixel = pp.allowSubpixel;
            cache.hoveredLink = pp.hoveredLink;
            cache.hoverRow = pp.hoverRow;
            cache.hoverColStart = pp.hoverColStart;
            cache.hoverColEnd = pp.hoverColEnd;
        }
        cache.seenFrame = m_frameCounter + 1;
        // Drawn at the same place in the last frame: the instance buffer
        // holds the leading instances that did not change.
        if (cache.drawnFrame == m_frameCounter && cache.drawnAt == first)
            m_sameRanges.push_back({first, std::uint32_t(paneSame), std::uint32_t(cache.instances.size())});
        cache.drawnFrame = m_frameCounter + 1;
        cache.drawnAt = first;
        m_frame.insert(m_frame.end(), cache.instances.begin(), cache.instances.end());
        return {first,
                first + std::uint32_t(cache.ranges.textStart),
                first + std::uint32_t(cache.ranges.cursorStart),
                first + std::uint32_t(cache.ranges.cursorOtherStart),
                std::uint32_t(m_frame.size()),
                cache.ranges.cursorBelowText,
                pp.rect,
                pp.rect,
                {}};
    };
    // The last frame's instances, which the instance buffer holds when that
    // frame uploaded them.
    m_lastFrame.swap(m_frame);
    m_lastFrameHeld = std::exchange(m_frameUploaded, false);
    m_stats = {};
    m_frame.clear();
    m_sameRanges.clear();
    m_ranges.clear();
    for (std::size_t index = 0; index < drawn.size(); ++index) {
        const Pane& pane = drawn[index];
        DrawRange range = appendPane(pane, !m_translucent && !post, !overlayHosts.empty() && index >= hostBegin);
        if (!pane.docks.empty()) {
            range.content = dockedContent(range.scissor, pane.docks);
            // A pane's docks: each its own small pane, in the pane's opacity
            // and text blink phase, inside its scissor.
            Pane dockPane;
            dockPane.params.backgroundAlpha = pane.params.backgroundAlpha;
            dockPane.params.textBlinkOn = pane.params.textBlinkOn;
            for (const Pane::Dock& dock : pane.docks) {
                dockPane.snapshot = dock.snapshot;
                dockPane.params.rect = dock.rect;
                dockPane.params.contentOrigin = dock.rect.topLeft();
                DrawRange inner = appendPane(dockPane, !m_translucent && !post);
                inner.scissor = inner.content = inner.scissor.intersected(range.scissor);
                range.docks.push_back(std::move(inner));
            }
        }
        if (const Pane::Overlay* popup = popupOver(pane)) {
            // After the pane and its docks: the border, then the popup's
            // grid, each its own small pane inside the pane's scissor.
            const FontMetrics& m = res.fonts->metrics();
            const QRect inside = popup->popup->rect;
            QRect whole = inside;
            if (popup->popup->border && m.cellWidth > 0 && m.cellHeight > 0) {
                whole = whole.adjusted(-m.cellWidth, -m.cellHeight, m.cellWidth, m.cellHeight);
                Pane border;
                border.snapshot =
                    &popupFrame(*popup, inside.width() / m.cellWidth + 2, inside.height() / m.cellHeight + 2);
                border.params.rect = whole;
                border.params.contentOrigin = whole.topLeft();
                border.params.backgroundAlpha = pane.params.backgroundAlpha;
                DrawRange inner = appendPane(border, !m_translucent && !post);
                inner.scissor = inner.content = inner.scissor.intersected(range.scissor);
                range.docks.push_back(std::move(inner));
            }
            Pane grid;
            grid.snapshot = popup->snapshot;
            grid.params = popupParams(pane, *popup);
            DrawRange inner = appendPane(grid, !m_translucent && !post);
            inner.scissor = inner.content = inner.scissor.intersected(range.scissor);
            range.docks.push_back(std::move(inner));
            range.popup = whole.intersected(range.scissor);
            range.popupDocks = popup->popup->border && m.cellWidth > 0 && m.cellHeight > 0 ? 2 : 1;
            range.popupRuns = popup->running;
            if (post && m_post->layered()) {
                const QRect pane = range.scissor;
                range.popupClear = std::uint32_t(m_frame.size());
                m_frame.push_back({float(pane.x()), float(pane.y()), float(pane.width()), float(pane.height()), 0, 0, 0,
                                   0, 0, std::uint32_t(InstanceKind::Solid)});
            }
            const float dim = std::isfinite(popup->popup->dim) ? std::clamp(popup->popup->dim, 0.0f, 1.0f) : 0.0f;
            if (dim > 0) {
                // Black over the rest of the pane: drawn around the popup.
                range.dim = std::uint32_t(m_frame.size());
                const QRect r = range.scissor;
                m_frame.push_back({float(r.x()), float(r.y()), float(r.width()), float(r.height()), 0, 0, 0, 0,
                                   packRgba(0, 0, 0, std::uint8_t(std::lround(dim * 255))),
                                   std::uint32_t(InstanceKind::Solid)});
            }
        }
        m_ranges.push_back(std::move(range));
    }
    // Docks go straight into the window, after every chain. One that fades
    // goes into a transparent texture first, where text has no subpixels.
    // One that does not show at all is not drawn.
    std::vector<float>& dockOpacity = m_dockOpacity;
    dockOpacity.clear();
    bool docksFade = false;
    bool docksDimmed = false;
    m_dockRanges.clear();
    for (const Pane& dock : docks) {
        const float opacity = std::isfinite(dock.opacity) ? std::clamp(dock.opacity, 0.0f, 1.0f) : 1.0f;
        dockOpacity.push_back(opacity);
        docksFade |= opacity > 0.0f && opacity < 1.0f;
        docksDimmed |= opacity < 1.0f;
        m_dockRanges.push_back(opacity > 0.0f ? appendPane(dock, !m_translucent && opacity >= 1.0f) : DrawRange{});
    }
    for (const auto& instance : m_frame) {
        if (instance.kind == std::uint32_t(InstanceKind::GrayGlyph)
            || instance.kind == std::uint32_t(InstanceKind::LinearGlyph))
            res.glyphs.touchPage(false, instance.atlasPage);
        if (instance.kind == std::uint32_t(InstanceKind::ColorGlyph)
            || instance.kind == std::uint32_t(InstanceKind::SubpixelGlyph))
            res.glyphs.touchPage(true, instance.atlasPage);
    }
    // Image quads go after all grid instances; each is drawn with its own texture.
    auto appendImages = [&](const PaneSnapshot& snapshot, QPoint origin, float scrollShift, DrawRange& range) {
        for (const AfterglowVt::VisiblePlacement& img : snapshot.images) {
            const float fw = float(img.frame->width);
            const float fh = float(img.frame->height);
            const auto index = std::uint32_t(m_frame.size());
            m_frame.push_back({float(origin.x() + img.x), float(origin.y() + img.y) - scrollShift, float(img.width),
                               float(img.height), float(img.srcX) / fw, float(img.srcY) / fh,
                               float(img.srcX + img.srcW) / fw, float(img.srcY + img.srcH) / fh,
                               packRgba(255, 255, 255), std::uint32_t(InstanceKind::Solid)});
            const auto layer = img.z < INT32_MIN / 2 ? ImageDraw::Layer::UnderCells
                : img.z < 0                          ? ImageDraw::Layer::BelowText
                                                     : ImageDraw::Layer::AboveText;
            range.images.push_back({index, img.frame, layer});
        }
    };
    for (std::size_t i = 0; i < m_ranges.size(); ++i) {
        const Pane& pane = drawn[i];
        appendImages(*pane.snapshot, pane.params.contentOrigin, pane.params.scrollShift, m_ranges[i]);
        for (std::size_t d = 0; d < pane.docks.size(); ++d)
            appendImages(*pane.docks[d].snapshot, pane.docks[d].rect.topLeft(), 0, m_ranges[i].docks[d]);
        // A popup's grid is the last of them.
        if (const Pane::Overlay* popup = popupOver(pane))
            appendImages(*popup->snapshot, popup->popup->rect.topLeft(), popup->scrollShift, m_ranges[i].docks.back());
    }
    for (std::size_t i = 0; i < m_dockRanges.size(); ++i) {
        if (dockOpacity[i] > 0.0f)
            appendImages(*docks[i].snapshot, docks[i].params.contentOrigin, docks[i].params.scrollShift,
                         m_dockRanges[i]);
    }
    // Other tabs' overlays (dividers, dimming) go with their panes.
    for (const TabSlice& slice : slices) {
        if (!slice.overlays || slice.overlays->empty() || slice.begin == slice.end)
            continue;
        DrawRange& last = m_ranges[slice.end - 1];
        last.overlayFirst = std::uint32_t(m_frame.size());
        for (const auto& [rect, color] : *slice.overlays) {
            m_frame.push_back({float(rect.x()), float(rect.y()), float(rect.width()), float(rect.height()), 0, 0, 0, 0,
                               color, std::uint32_t(InstanceKind::Solid)});
        }
        last.overlayEnd = std::uint32_t(m_frame.size());
    }
    const auto overlayFirst = std::uint32_t(m_frame.size());
    const QSize framePx = target.size;
    for (const auto& [rect, color] : overlays) {
        m_frame.push_back({float(rect.x()), float(rect.y()), float(rect.width()), float(rect.height()), 0, 0, 0, 0,
                           color, std::uint32_t(InstanceKind::Solid)});
    }
    const auto overlayEnd = std::uint32_t(m_frame.size());
    // The chrome quad goes last; it is drawn with the image pipeline.
    std::uint32_t chromeInstance = 0;
    if (overlayTexture) {
        chromeInstance = std::uint32_t(m_frame.size());
        m_frame.push_back(
            {0, 0, float(framePx.width()), float(framePx.height()), 0, 0, 1, 1, packRgba(255, 255, 255), 1u});
    }
    // A dock that fades: its part of the dock texture, premultiplied (kind 1
    // of image.frag), mixed with what is under it by its opacity. A dock
    // replaces what is under it (its fill), so a mix, not a blend over it,
    // ends where the dock that shows whole begins.
    std::vector<std::optional<std::uint32_t>>& dockFadeQuads = m_dockFadeQuads;
    dockFadeQuads.assign(docks.size(), std::nullopt);
    for (std::size_t i = 0; i < docks.size(); ++i) {
        const QRect r = docks[i].params.rect.intersected(QRect(QPoint(0, 0), framePx));
        if (dockOpacity[i] >= 1.0f || dockOpacity[i] <= 0.0f || r.isEmpty())
            continue;
        const float w = float(framePx.width()), h = float(framePx.height());
        dockFadeQuads[i] = std::uint32_t(m_frame.size());
        m_frame.push_back({float(r.x()), float(r.y()), float(r.width()), float(r.height()), float(r.x()) / w,
                           float(r.y()) / h, float(r.x() + r.width()) / w, float(r.y() + r.height()) / h,
                           packRgba(255, 255, 255, std::uint8_t(std::lround(dockOpacity[i] * 255))), 1u});
    }

    // Staged with the frame: if it fails before the first pass, these uploads
    // (already taken from the atlases and the image cache) still happen.
    QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
    m_device.prepareAtlases(res, updates);
    if (post && m_post->audioReactive()) {
        m_device.prepareAudio(updates);
    }
    // Image textures upload in this frame's batch, before the pass begins.
    ++m_frameCounter;
    m_pendingImages.clear();
    // A range, then its pane's docks, which have no docks of their own.
    auto forEachDrawn = [](const DrawRange& range, const auto& fn) {
        fn(range);
        for (const DrawRange& dock : range.docks)
            fn(dock);
    };
    auto uploadImages = [&](const DrawRange& range) {
        for (const ImageDraw& draw : range.images) {
            if (!m_pendingImages.count(draw.frame.get())) {
                std::uint64_t serial = 0;
                QRhiTexture* tex = m_device.imageTexture(draw.frame, updates, serial);
                m_pendingImages.emplace(draw.frame.get(), std::make_pair(tex, serial));
            }
        }
    };
    for (const DrawRange& range : m_ranges)
        forEachDrawn(range, uploadImages);
    for (const DrawRange& range : m_dockRanges)
        uploadImages(range);
    if (!m_uniforms) {
        initResources(res);
    }

    ensureBindings(res);

    const QSize px = target.size;
    const std::span<const DrawRange> visible(m_ranges.data(), visibleCount);
    // Shrunk tabs share the atlas in a grid of equal tiles.
    int tiles = 0;
    for (TabSlice& slice : slices) {
        if (!slice.sharp)
            slice.tile = tiles++;
    }
    const int atlasColumns = std::max(1, int(std::ceil(std::sqrt(double(tiles)))));
    const int atlasRows = std::max(1, (tiles + atlasColumns - 1) / atlasColumns);
    auto atlasTile = [&](int tile) {
        const int w = px.width() / atlasColumns, h = px.height() / atlasRows;
        return QRect((tile % atlasColumns) * w, (tile / atlasColumns) * h, w, h);
    };
    // The Frame block of grid.vert and grid.frag. Gamma is read from the
    // device: changing it alone does not rebuild the fonts.
    const float gamma = m_device.fontSpec().gamma;
    const float uniforms[4] = {
        float(px.width()),
        float(px.height()),
        std::isfinite(gamma) ? std::clamp(gamma, 0.5f, 3.0f) : 1.0f,
        0.0f,
    };
    updates->updateDynamicBuffer(m_uniforms.get(), 0, sizeof uniforms, uniforms);

    const auto bytes = quint32(m_frame.size() * sizeof(Instance));
    // Of this frame's instances, the leading ones that the buffer holds from
    // the last frame: a key that the shell echoes changes a few at the end.
    std::size_t same = 0;
    if (m_lastFrameHeld && bytes <= m_instances->size()) {
        const std::size_t limit = std::min(m_frame.size(), m_lastFrame.size());
        auto known = m_sameRanges.cbegin();
        while (same < limit) {
            if (known != m_sameRanges.cend() && known->first == same) {
                // A pane that its builder compared: past its same instances, it differs.
                same = std::min<std::size_t>(limit, same + known->same);
                if (known->same < known->count)
                    break;
                ++known;
                continue;
            }
            if (std::memcmp(&m_frame[same], &m_lastFrame[same], sizeof(Instance)) != 0)
                break;
            ++same;
        }
    }
    if (bytes > m_instances->size()) {
        m_instances.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::VertexBuffer, bytes + bytes / 2));
        if (!m_instances->create())
            throw std::runtime_error("grid instance buffer allocation failed");
    }
    if (bytes > same * sizeof(Instance)) {
        updates->updateDynamicBuffer(m_instances.get(), quint32(same * sizeof(Instance)),
                                     bytes - quint32(same * sizeof(Instance)), m_frame.data() + same);
    }
    m_frameUploaded = true;
    m_stats.instances = m_frame.size();
    m_stats.instancesUploaded = m_frame.size() - std::min(same, m_frame.size());

    // With shaders, the grid goes to an offscreen texture first.
    QRhiRenderTarget* gridTarget = target.renderTarget();
    QRhiRenderPassDescriptor* gridPass = target.renderPass;
    PipelineSet* gridPipelines = target.pipelines;
    if (post) {
        gridTarget = m_post->prepare(px);
        gridPass = m_post->renderPass();
        if (m_postPipelinePass != m_post->renderPassGeneration()) {
            m_postPipelines = {};
            m_postPipelinePass = m_post->renderPassGeneration();
        }
        gridPipelines = &m_postPipelines;
    }
    // Grid and fill are made together, for the pass they draw in. The
    // subpixel and image pipelines are made when a draw first needs them.
    auto ensureGridPipelines = [this](PipelineSet& set, QRhiRenderPassDescriptor* pass) {
        if (!set.grid) {
            set.grid = makeGridPipeline(pass, GridBlend::Premultiplied);
            set.fill = makeGridPipeline(pass, GridBlend::None);
        }
    };
    ensureGridPipelines(*gridPipelines, gridPass);

    const QColor clear = premultipliedClear(clearColor);
    const QRhiCommandBuffer::VertexInput input(m_instances.get(), 0);
    auto scissor = [&px](const QRect& rc) {
        return scissorFor(rc, px);
    };
    auto bindGrid = [&] {
        cb->setGraphicsPipeline(gridPipelines->grid.get());
        cb->setViewport({0, 0, float(px.width()), float(px.height())});
        cb->setShaderResources(m_pageBindings.front().get());
        cb->setVertexInput(0, 1, &input);
    };
    auto drawImages = [&](const DrawRange& range, ImageDraw::Layer layer) {
        bool bound = false;
        for (const ImageDraw& draw : range.images) {
            if (draw.layer != layer) {
                continue;
            }
            const auto it = m_pendingImages.find(draw.frame.get());
            if (it == m_pendingImages.end() || !it->second.first) {
                continue; // a frame the GPU cannot hold is not drawn
            }
            QRhiShaderResourceBindings* srb = imageBindings(it->second.first, it->second.second);
            if (!gridPipelines->image) {
                gridPipelines->image = makeImagePipeline(gridPass);
            }
            cb->setGraphicsPipeline(gridPipelines->image.get());
            cb->setViewport({0, 0, float(px.width()), float(px.height())});
            cb->setScissor(scissor(range.content));
            cb->setShaderResources(srb);
            cb->setVertexInput(0, 1, &input);
            cb->draw(4, 1, 0, draw.instance);
            bound = true;
        }
        if (bound) {
            bindGrid();
        }
        return bound;
    };
    auto drawChrome = [&] {
        if (!overlayTexture) {
            return;
        }
        // High bit keeps chrome serials apart from image texture serials.
        QRhiShaderResourceBindings* srb = imageBindings(overlayTexture, overlaySerial | (1ull << 63));
        if (!target.pipelines->image) {
            target.pipelines->image = makeImagePipeline(target.renderPass);
        }
        cb->setGraphicsPipeline(target.pipelines->image.get());
        cb->setViewport({0, 0, float(px.width()), float(px.height())});
        cb->setScissor(scissor(QRect(QPoint(0, 0), px)));
        cb->setShaderResources(srb);
        cb->setVertexInput(0, 1, &input);
        cb->draw(4, 1, 0, chromeInstance);
    };

    // Shader inputs: per pane, and the focused pane's view for the window.
    ShaderFrameTime time;
    std::vector<ShaderRegionState> regions;
    std::vector<ShaderRegionState> hostRegions; ///< the panes under fading overlays
    std::vector<ShaderRegionState> overlayRegions; ///< the fading overlays, with their progress
    ShaderRegionState windowState;
    TerminalPaneUniforms paneBlock;
    struct Card
    {
        int tab;
        int indexInTab;
        QRect rect;
        int source; ///< 0 the input, 1 the tab target, 2 the atlas
        QRectF uv;
        bool focused;
        bool highlighted;
        bool highlightOrigin;
        float openProgress = 1.0f;
        int openEdge = 0;
        int context = 0;
        int previousContext = 0;
        float contextProgress = 1.0f;
        float pulseProgress = 1.0f;
        int pulseEffect = 0;
        int pulseColor = 0;
        float openSeed = 0;
        float contextSeed = 0;
        float pulseSeed = 0;
    };
    std::vector<Card> cards;
    auto toUv = [&px](const QRect& r) {
        return QRectF(double(r.x()) / px.width(), double(r.y()) / px.height(), double(r.width()) / px.width(),
                      double(r.height()) / px.height());
    };
    if (post) {
        const double now = m_clockOverride.value_or(double(m_clock.nsecsElapsed()) / 1e9);
        // The first frame after frames without shaders (between events, or
        // while hidden) has no meaningful delta, and the cursor and focus
        // history is stale: start both again.
        const bool resumed = m_lastPostFrame + 1 != m_frameCounter;
        m_lastPostFrame = m_frameCounter;
        if (resumed)
            m_cursorTracks.clear();
        double delta = m_shaderFrame > 0 && !resumed ? now - m_lastFrameTime : 0.0;
        // The wall clock can stall (a hidden window, a slow frame); preview
        // clocks step exactly as asked.
        if (!m_clockOverride)
            delta = std::clamp(delta, 0.0, 0.1);
        time = ShaderFrameTime{now, float(delta), m_shaderFrame};
        if (m_shaderFrame < INT_MAX)
            ++m_shaderFrame;
        if (m_dateOverride) {
            time.date = *m_dateOverride;
        } else {
            const QDateTime date = QDateTime::currentDateTime(); // once per frame, for every pass
            time.date = {float(date.date().year()), float(date.date().month()), float(date.date().day()),
                         float(date.time().msecsSinceStartOfDay()) / 1000.0f};
        }
        m_lastFrameTime = now;
        const FontMetrics& m = res.fonts->metrics();
        double combinedLines = 0;
        if (m_post->readsScrollback()) {
            if (m_scrollbackLinesOverride) {
                combinedLines = double(*m_scrollbackLinesOverride);
            } else {
                // The panes' own: an overlay's terminal has a scrollback of its own.
                for (const Pane& pane : givenPanes) {
                    combinedLines += double(pane.snapshot->scrollbackLines);
                }
            }
            if (!m_scrollbackInitialized || time.delta < 0) {
                m_easedScrollbackLines = combinedLines;
                m_scrollbackInitialized = true;
            } else {
                // A burst of logs or a history clear eases over 1.25 seconds.
                // Limit the step after a hidden window returns, avoiding a jump.
                const double blend = -std::expm1(-std::clamp(double(time.delta), 0.0, 0.1) / 1.25);
                m_easedScrollbackLines += (combinedLines - m_easedScrollbackLines) * blend;
            }
            m_scrollbackSettling = std::abs(combinedLines - m_easedScrollbackLines) > 0.5;
            if (!m_scrollbackSettling)
                m_easedScrollbackLines = combinedLines;
        }
        windowState.rect = QRect(QPoint(0, 0), px);
        // A pane's inputs, and its cursor's history: empty off the target.
        // @p scrollback: the pane's own snapshot, also under an overlay.
        std::optional<float> frameFocusSeed; ///< drawn by the first focus change of this frame
        auto regionOf = [&](const Pane& pane, const PaneSnapshot& scrollback) {
            const PaneSnapshot& snap = *pane.snapshot;
            ShaderRegionState st;
            st.rect = pane.params.rect.intersected(QRect(QPoint(), px));
            // Spring animations can overshoot the surface during resize.
            // Shader inputs must only copy pixels that exist in the target.
            if (st.rect.isEmpty())
                return st;
            // The docks are in the layers too: packs that read the grid alone mask by it.
            st.grid = dockedContent(pane.params.rect, pane.docks).intersected(st.rect);
            st.snapshot = &snap;
            if (const Pane::Overlay* popup = popupOver(pane))
                st.popup = popup->popup->rect;
            st.scrollback = {float(scrollback.scrollbackLines), float(combinedLines), float(m_easedScrollbackLines)};
            st.cellSize = QSizeF(m.cellWidth, m.cellHeight);
            st.backgroundOpacity = float(pane.params.backgroundAlpha) / 255.0f;
            st.mouse = m_mouse;
            // The cursor is a popup's while one has the pane's keyboard.
            const Pane::Overlay* over = popupOver(pane);
            const Pane::Overlay* popup = over && over->running ? over : nullptr;
            const PaneSnapshot& typed = popup ? *popup->snapshot : snap;
            const QPoint typedOrigin = popup ? popup->popup->rect.topLeft() : pane.params.contentOrigin;
            const float typedShift = popup ? popup->scrollShift : pane.params.scrollShift;
            // Tracked before the scroll shift, so smooth scrolling is not a cursor move.
            const QRectF cursor = cursorBox(typed, m).translated(typedOrigin);
            const QPointF shift(0, -double(typedShift));
            const int style = !pane.params.focused                         ? 1
                : typed.cursorShape == AfterglowVt::CursorShape::Bar       ? 2
                : typed.cursorShape == AfterglowVt::CursorShape::Underline ? 3
                                                                           : 0;
            CursorTrack& track = m_cursorTracks[typed.identity.value()];
            const QColor color = toColor(typed.cursorColor);
            if (track.seenFrame == 0) {
                track.cursor = track.previous = cursor;
                track.color = track.previousColor = color;
                track.style = track.previousStyle = style;
                track.focused = pane.params.focused;
            }
            // Only a move sets the previous rectangle and the age: a shape or
            // colour change right after a jump keeps "where it was before it
            // last moved". Colour and shape keep their own previous values.
            if (cursor != track.cursor) {
                track.previous = track.cursor;
                track.cursor = cursor;
                track.changeTime = now;
                track.changeSeed = drawEventSeed();
            }
            if (color != track.color) {
                track.previousColor = track.color;
                track.color = color;
            }
            if (style != track.style) {
                track.previousStyle = track.style;
                track.style = style;
            }
            if (pane.params.focused != track.focused) {
                track.focused = pane.params.focused;
                track.focusTime = now;
                // The pane that takes the focus and the pane that gives it
                // up in this frame see one change: one seed.
                if (!frameFocusSeed)
                    frameFocusSeed = drawEventSeed();
                track.focusSeed = *frameFocusSeed;
            }
            track.seenFrame = m_frameCounter;
            // Where the cursor is drawn: the same shift as the text.
            st.cursor = track.cursor.translated(shift);
            st.previousCursor = track.previous.translated(shift);
            st.cursorColor = track.color;
            st.previousCursorColor = track.previousColor;
            st.cursorStyle = track.style;
            st.previousCursorStyle = track.previousStyle;
            st.cursorVisible = typed.cursorVisible;
            st.cursorChangeTime = track.changeTime;
            st.cursorChangeSeed = track.changeSeed;
            st.focused = track.focused;
            st.focusChangeTime = track.focusTime;
            st.focusChangeSeed = track.focusSeed;
            const auto wall = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < st.signals.size(); ++i) {
                const FrameBuilder::PaneParams::Signal& sig = pane.params.signals[i];
                const double age = sig.at ? std::chrono::duration<double>(wall - *sig.at).count() : 1e6;
                st.signals[i] = {sig.value, now - age, sig.at ? sig.seed : 0.0f};
            }
            st.shaderParameters = pane.params.shaderParameters;
            st.pane = pane.params.id;
            return st;
        };
        // The pointer maps of what this frame draws: each pane at its
        // rectangle with its values, and the window with the window chain's.
        PointerMaps* maps = nullptr;
        if (hasPointerMaps()) {
            if (!m_pointerMaps)
                m_pointerMaps = std::make_unique<PointerMaps>(m_device);
            maps = m_pointerMaps.get();
        }
        // The hosts are in the order of their panes, and have their rectangles.
        auto nextHost = overlayHosts.cbegin();
        for (std::size_t index = 0; index < panes.size(); ++index) {
            const Pane& pane = panes[index];
            const ShaderRegionState st = regionOf(pane, *givenPanes[index].snapshot);
            // The pane as it shows without its fading overlay.
            std::optional<ShaderRegionState> under;
            if (overlayFades[index] >= 0) {
                under = regionOf(*nextHost++, *givenPanes[index].snapshot);
                under->overlayHost = true;
            }
            if (st.rect.isEmpty())
                continue;
            cards.push_back({m_overview.currentTab, int(regions.size()), st.rect, 0, toUv(st.rect), pane.params.focused,
                             pane.params.highlighted, pane.params.highlightOrigin, pane.params.openProgress,
                             pane.params.openEdge, pane.params.context, pane.params.previousContext,
                             pane.params.contextProgress, pane.params.pulseProgress, pane.params.pulseEffect,
                             pane.params.pulseColor, pane.params.openSeed, pane.params.contextSeed,
                             pane.params.pulseSeed});
            regions.push_back(st);
            if (maps && pane.params.id != 0)
                maps->show(pane.params.id, st.rect, m_post->chains().pane, st.shaderParameters);
            if (under) {
                hostRegions.push_back(*under);
                ShaderRegionState fading = st;
                fading.overlayTransition = overlayFades[index];
                // resolveOverlays took the overlay out of the pane: its seed is in the given pane.
                const auto& given = givenPanes[index].overlay;
                fading.overlayTransitionSeed = given ? given->seed : 0.0f;
                overlayRegions.push_back(std::move(fading));
            }
            if (pane.params.focused || windowState.snapshot == nullptr) {
                // The window chain sees what shows most: the pane until its
                // overlay is halfway in, as without the transition.
                const QRect whole = windowState.rect;
                windowState = under && overlayFades[index] < 0.5f ? *under : st;
                windowState.overlayHost = false;
                windowState.rect = whole;
                windowState.grid = QRect();
            }
        }
        if (maps) {
            maps->show(std::nullopt, windowState.rect, m_post->chains().window, windowState.shaderParameters);
            maps->endRegions();
        }
        // Build shader regions for offscreen tab slices before pruning cursor
        // tracks, so a leaving tab's cursor and focus transitions continue smoothly.
        for (TabSlice& slice : slices) {
            slice.window.rect = QRect(QPoint(0, 0), px);
            slice.window.offscreenTab = true;
            int chosenPriority = 0;
            for (std::size_t i = slice.begin; i < slice.end; ++i) {
                const Pane& pane = drawn[i];
                ShaderRegionState st = regionOf(pane, *pane.snapshot);
                st.offscreenTab = true;
                if (st.rect.isEmpty())
                    continue;
                const int localIndex = int(i - slice.begin);
                const int priority = pane.params.focused ? 4
                    : pane.params.highlighted            ? 3
                    : localIndex == slice.focusedPane    ? 2
                                                         : 1;
                if (priority > chosenPriority) {
                    const QRect whole = slice.window.rect;
                    slice.window = st;
                    slice.window.rect = whole;
                    slice.window.grid = QRect();
                    chosenPriority = priority;
                }
                slice.regions.push_back(std::move(st));
            }
        }
        std::erase_if(m_cursorTracks, [this](const auto& kv) {
            return kv.second.seenFrame != m_frameCounter;
        });
        for (const TabSlice& slice : slices) {
            if (!slice.card)
                continue;
            int indexInTab = 0;
            for (std::size_t i = slice.begin; i < slice.end; ++i) {
                const QRect r = drawn[i].params.rect.intersected(QRect(QPoint(), px));
                if (r.isEmpty())
                    continue;
                QRectF uv = toUv(r);
                if (!slice.sharp) {
                    // The tab is shrunk into its tile: the same place, scaled.
                    const QRectF tile = toUv(atlasTile(slice.tile));
                    uv = QRectF(tile.x() + uv.x() * tile.width(), tile.y() + uv.y() * tile.height(),
                                uv.width() * tile.width(), uv.height() * tile.height());
                }
                const auto& params = drawn[i].params;
                cards.push_back({slice.tab, indexInTab++, r, slice.sharp ? 1 : 2, uv, false, params.highlighted,
                                 params.highlightOrigin, params.openProgress, params.openEdge, params.context,
                                 params.previousContext, params.contextProgress, params.pulseProgress,
                                 params.pulseEffect, params.pulseColor, params.openSeed, params.contextSeed,
                                 params.pulseSeed});
            }
        }
        // Cards in tab order, then layout order within each tab.
        std::stable_sort(cards.begin(), cards.end(), [](const Card& a, const Card& b) {
            return a.tab < b.tab;
        });
        QSet<int> tabs;
        m_paneCards.resize(cards.size());
        for (std::size_t i = 0; i < cards.size(); ++i) {
            const Card& card = cards[i];
            const int index = int(i);
            const QRect& r = card.rect;
            TerminalPaneCard& to = m_paneCards[i];
            to = TerminalPaneCard{
                {float(r.x()), float(r.y()), float(r.width()), float(r.height())},
                {float(card.uv.x()), float(card.uv.y()), float(card.uv.width()), float(card.uv.height())},
                {card.tab, card.source, card.indexInTab, 0},
                {card.openProgress, float(card.openEdge), card.contextProgress, float(card.context)},
                {card.pulseProgress, float(card.pulseEffect), float(card.pulseColor), float(card.previousContext)},
                {PhosphorShaders::clampLegSeed(card.openSeed), PhosphorShaders::clampLegSeed(card.contextSeed),
                 PhosphorShaders::clampLegSeed(card.pulseSeed), 0.0f}};
            paneBlock.uPaneState[0] = index + 1;
            if (card.focused)
                paneBlock.uPaneState[1] = index;
            if (card.highlighted)
                paneBlock.uPaneState[2] = index;
            if (card.highlightOrigin)
                paneBlock.uTabState[2] = index;
            tabs.insert(card.tab);
        }
        paneBlock.uTabState[0] = int(tabs.size());
        paneBlock.uTabState[1] = m_overview.currentTab;
        if (paneEffectsShowing() && m_effects.closing) {
            const QRect r = m_effects.closing->params.rect;
            paneBlock.uClosedRect[0] = float(r.x());
            paneBlock.uClosedRect[1] = float(r.y());
            paneBlock.uClosedRect[2] = float(r.width());
            paneBlock.uClosedRect[3] = float(r.height());
            paneBlock.uClosed[0] = m_effects.closingProgress;
            paneBlock.uClosed[1] = 1.0f;
            paneBlock.uPaneSeeds[3] = PhosphorShaders::clampLegSeed(m_effects.closingSeed);
        }
        if (transitionShowing()) {
            paneBlock.uTabTransition[0] = m_transition.progress;
            paneBlock.uTabTransition[1] = m_transition.direction;
            paneBlock.uTabTransition[2] = m_transition.startedAt
                ? std::chrono::duration<float>(std::chrono::steady_clock::now() - *m_transition.startedAt).count()
                : 1e6f;
            paneBlock.uTabTransition[3] = 1.0f;
            paneBlock.uPaneSeeds[2] = PhosphorShaders::clampLegSeed(m_transition.seed);
        }
        const auto wall = std::chrono::steady_clock::now();
        auto age = [&](const auto& at) {
            return at ? std::chrono::duration<float>(wall - *at).count() : 1e6f;
        };
        paneBlock.uPaneState[3] = m_overview.open ? 1 : 0;
        paneBlock.uOverview[0] = m_overview.amount;
        paneBlock.uOverview[1] = m_overview.position;
        paneBlock.uOverview[2] = age(m_overview.changedAt);
        paneBlock.uOverview[3] = age(m_overview.movedAt);
        paneBlock.uPaneSeeds[0] = m_overview.changedAt ? PhosphorShaders::clampLegSeed(m_overview.changeSeed) : 0.0f;
        paneBlock.uPaneSeeds[1] = m_overview.movedAt ? PhosphorShaders::clampLegSeed(m_overview.moveSeed) : 0.0f;
        const auto setArea = [&px](float (&to)[4], const QRect& given) {
            const QRect r = given.isEmpty() ? QRect(QPoint(), px) : given;
            to[0] = float(r.x());
            to[1] = float(r.y());
            to[2] = float(r.width());
            to[3] = float(r.height());
        };
        setArea(paneBlock.uPaneArea, m_overview.paneArea);
        setArea(paneBlock.uOverviewArea, m_overview.cardArea);
        m_post->uploadPanes(updates, paneBlock, m_paneCards);
    }

    // Leaves the content scissor set, for the rest of the range.
    auto drawBackgrounds = [&](const DrawRange& range) {
        // The pane's default background comes first and replaces what is
        // under it: blended over the translucent clear colour, its alpha
        // would compound (0.9 over 0.9 is 0.99).
        cb->setScissor(scissor(range.scissor));
        cb->setGraphicsPipeline(gridPipelines->fill.get());
        cb->draw(4, 1, 0, range.first);
        cb->setScissor(scissor(range.content));
        // Kitty images below INT32_MIN/2 go between the pane fill and the
        // cell backgrounds, which cover them where a cell has its own colour.
        if (drawImages(range, ImageDraw::Layer::UnderCells))
            cb->setGraphicsPipeline(gridPipelines->fill.get());
        // Cell backgrounds replace the pane fill too, including transparent
        // colors. Blending them over that fill would lose their opacity.
        if (range.textStart > range.first + 1)
            cb->draw(4, range.textStart - range.first - 1, 0, range.first + 1);
    };
    auto drawSpan = [&](std::uint32_t from, std::uint32_t to) {
        // Preserve glyph order (including overlaps and combining marks),
        // batching ordinary instances and equal-colour subpixel glyphs.
        while (from < to) {
            const Instance& first = m_frame[from];
            const bool lcd = first.kind == std::uint32_t(InstanceKind::SubpixelGlyph);
            std::uint32_t end = from + 1;
            while (end < to && (m_frame[end].kind == std::uint32_t(InstanceKind::SubpixelGlyph)) == lcd
                   && m_frame[end].atlasPage == first.atlasPage && (!lcd || m_frame[end].color == first.color)) {
                ++end;
            }
            if (lcd) {
                if (!gridPipelines->subpixel) {
                    gridPipelines->subpixel = makeGridPipeline(gridPass, GridBlend::Subpixel);
                }
                cb->setGraphicsPipeline(gridPipelines->subpixel.get());
                cb->setBlendConstants(toColor(first.color));
            } else {
                cb->setGraphicsPipeline(gridPipelines->grid.get());
            }
            cb->setShaderResources(m_pageBindings.at(first.atlasPage).get());
            cb->draw(4, end - from, 0, from);
            from = end;
        }
        cb->setGraphicsPipeline(gridPipelines->grid.get());
    };
    auto drawOverlays = [&] {
        if (overlayEnd > overlayFirst) {
            cb->setScissor(scissor(QRect(QPoint(0, 0), px)));
            cb->draw(4, overlayEnd - overlayFirst, 0, overlayFirst);
        }
    };
    // The order the layer composite also gives: backgrounds, images below the
    // text, a block cursor, text, other cursors, images above the text.
    auto drawContent = [&](const DrawRange& range) {
        if (range.scissor.isEmpty())
            return;
        drawBackgrounds(range);
        drawImages(range, ImageDraw::Layer::BelowText);
        if (range.cursorBelowText)
            drawSpan(range.cursorStart, range.cursorOtherStart);
        else
            drawSpan(range.cursorOtherStart, range.end);
        drawSpan(range.textStart, range.cursorStart);
        if (!range.cursorBelowText)
            drawSpan(range.cursorStart, range.cursorOtherStart);
        else
            drawSpan(range.cursorOtherStart, range.end);
        drawImages(range, ImageDraw::Layer::AboveText);
    };
    // The black layer around a popup, over what is under it. The grid
    // pipeline is bound.
    auto drawDim = [&](const DrawRange& range) {
        if (!range.dim)
            return;
        forEachAround(range.scissor, range.popup, [&](const QRect& part) {
            cb->setScissor(scissor(part));
            cb->draw(4, 1, 0, *range.dim);
        });
    };
    auto drawRange = [&](const DrawRange& range) {
        forEachDrawn(range, drawContent);
        drawDim(range);
        if (range.overlayEnd > range.overlayFirst) {
            cb->setScissor(scissor(QRect(QPoint(0, 0), px)));
            cb->draw(4, range.overlayEnd - range.overlayFirst, 0, range.overlayFirst);
        }
    };

    // The first pass takes the frame's uploads.
    QRhiResourceUpdateBatch* firstUpdates = updates;
    // Each layer into its own texture: the layer chains then run on them and
    // the composite puts them together in the grid target, over @p ranges
    // and their @p states.
    auto drawLayered = [&](std::span<const DrawRange> ranges, const std::vector<ShaderRegionState>& states,
                           PostChain::CompositeMode mode) {
        const struct
        {
            PostChain::Layer layer;
            std::function<void(const DrawRange&)> draw;
        } layers[] = {
            {PostChain::Layer::Background,
             [&](const DrawRange& range) {
                 drawBackgrounds(range);
                 drawImages(range, ImageDraw::Layer::BelowText);
             }},
            {PostChain::Layer::Text,
             [&](const DrawRange& range) {
                 drawSpan(range.textStart, range.cursorStart);
                 drawImages(range, ImageDraw::Layer::AboveText);
             }},
            {PostChain::Layer::Cursor,
             [&](const DrawRange& range) {
                 drawSpan(range.cursorStart, range.cursorOtherStart);
             }},
            {PostChain::Layer::OtherCursor,
             [&](const DrawRange& range) {
                 drawSpan(range.cursorOtherStart, range.end);
             }},
        };
        for (const auto& [layer, draw] : layers) {
            frame.beginPass(m_post->layerTarget(layer), Qt::transparent, {1.0f, 0},
                            std::exchange(firstUpdates, nullptr));
            bindGrid();
            // Each layer is a target of its own, where a dock's background
            // covers nothing of the pane's text and cursors: those keep to
            // the content rectangle, out of the pane's docks. Backgrounds
            // drawn later replace what is under them in their own layer. In
            // the others, what the pane drew under a popup is cleared before
            // the popup's border and grid draw there.
            auto drawOne = [&](const DrawRange& r) {
                if (r.scissor.isEmpty())
                    return;
                cb->setScissor(scissor(r.content));
                draw(r);
            };
            for (const DrawRange& range : ranges) {
                const std::size_t own = range.docks.size() - range.popupDocks;
                drawOne(range);
                for (std::size_t d = 0; d < own; ++d)
                    drawOne(range.docks[d]);
                if (layer != PostChain::Layer::Background && range.popupClear && !range.popup.isEmpty()) {
                    cb->setGraphicsPipeline(gridPipelines->fill.get());
                    cb->setShaderResources(m_pageBindings.front().get());
                    cb->setScissor(scissor(range.popup));
                    cb->draw(4, 1, 0, *range.popupClear);
                }
                for (std::size_t d = own; d < range.docks.size(); ++d)
                    drawOne(range.docks[d]);
            }
            frame.endPass();
        }
        // By pane, not by dock: the window hides a dock's cursor (?25l), and
        // the pane's own cursors keep out of its docks. A popup that runs,
        // the last of them, has the pane's keyboard: the pane's cursor shows
        // unfocused then, a box that is the same under the text or over it.
        std::vector<bool> cursorBelowText;
        bool otherCursors = false;
        for (const DrawRange& range : ranges) {
            if (!range.scissor.intersected(QRect(QPoint(), px)).isEmpty())
                cursorBelowText.push_back(range.popupRuns && !range.docks.empty() ? range.docks.back().cursorBelowText
                                                                                  : range.cursorBelowText);
            forEachDrawn(range, [&](const DrawRange& r) {
                otherCursors |= r.cursorOtherStart < r.end;
            });
        }
        m_post->composite(frame, states, cursorBelowText, time, clear, otherCursors, mode);
        bindGrid();
        for (const DrawRange& range : ranges)
            drawDim(range);
        if (mode == PostChain::CompositeMode::OffscreenTab) {
            for (const DrawRange& range : ranges) {
                if (range.overlayEnd > range.overlayFirst) {
                    cb->setScissor(scissor(QRect(QPoint(0, 0), px)));
                    cb->draw(4, range.overlayEnd - range.overlayFirst, 0, range.overlayFirst);
                }
            }
        } else {
            drawOverlays();
        }
        frame.endPass();
    };
    // The docks that fade, each whole, in the first pass: the window pass
    // mixes each in as one layer, so what a dock draws over its own
    // background does not show that background through.
    if (docksFade) {
        QRhiTextureRenderTarget* fadeTarget = dockFadeTarget(px);
        QRhiRenderPassDescriptor* const savedPass = gridPass;
        PipelineSet* const savedPipelines = gridPipelines;
        gridPass = m_dockFadePass.get();
        gridPipelines = &m_dockFadePipelines;
        ensureGridPipelines(*gridPipelines, gridPass);
        frame.beginPass(fadeTarget, Qt::transparent, {1.0f, 0}, std::exchange(firstUpdates, nullptr));
        bindGrid();
        for (std::size_t i = 0; i < m_dockRanges.size(); ++i) {
            if (dockFadeQuads[i])
                drawRange(m_dockRanges[i]);
        }
        frame.endPass();
        gridPass = savedPass;
        gridPipelines = savedPipelines;
    } else if (m_dockFadeTexture && !docksDimmed) {
        releaseDockFade();
    }
    // The panes under fading overlays first, through the layer and pane
    // chains, into the tab image: the overlay transition blends from them.
    const std::span<const DrawRange> hostRanges(m_ranges.data() + hostBegin,
                                                overlayHosts.empty() ? 0 : m_ranges.size() - hostBegin);
    if (post && !hostRanges.empty()) {
        if (m_post->layered()) {
            drawLayered(hostRanges, hostRegions, PostChain::CompositeMode::OverlayHosts);
        } else {
            frame.beginPass(gridTarget, clear, {1.0f, 0}, std::exchange(firstUpdates, nullptr));
            bindGrid();
            for (const DrawRange& range : hostRanges)
                drawRange(range);
            drawOverlays();
            frame.endPass();
        }
        m_post->captureOverlayHosts(frame, hostRegions, time);
    }
    // Panes outside the current tab (overview cards of other tabs, the tab a
    // switch leaves, a closing pane) draw before the current tab so they can
    // reuse the grid and layer targets through the layer, pane and window
    // chains. Each slice lands in the tab image in turn, then a card's tab is
    // shrunk into its atlas tile. The highlighted pane's tab, or the full-size
    // image, goes last and stays.
    if (post && !slices.empty()) {
        std::stable_partition(slices.begin(), slices.end(), [](const TabSlice& slice) {
            return !slice.sharp;
        });
        const bool shadeSlices = m_post->hasSliceShaders();
        const bool layeredSlices = m_post->sliceLayered();
        QRhiTextureRenderTarget* tabTarget = shadeSlices ? nullptr : m_post->tabImageTarget();
        for (const TabSlice& slice : slices) {
            const std::span<const DrawRange> sliceRanges(m_ranges.data() + slice.begin, slice.end - slice.begin);
            if (!shadeSlices) {
                frame.beginPass(tabTarget, clear, {1.0f, 0}, std::exchange(firstUpdates, nullptr));
                bindGrid();
                for (const DrawRange& range : sliceRanges)
                    drawRange(range);
                frame.endPass();
            } else {
                if (layeredSlices) {
                    drawLayered(sliceRanges, slice.regions, PostChain::CompositeMode::OffscreenTab);
                } else {
                    frame.beginPass(gridTarget, clear, {1.0f, 0}, std::exchange(firstUpdates, nullptr));
                    bindGrid();
                    for (const DrawRange& range : sliceRanges)
                        drawRange(range);
                    frame.endPass();
                }
                m_post->captureTabSlice(frame, slice.regions, slice.window, time, clear);
            }
            if (slice.tile >= 0)
                m_post->shrinkTabToAtlas(frame, atlasTile(slice.tile));
        }
    }
    if (post && m_post->layered()) {
        drawLayered(visible, regions, PostChain::CompositeMode::CurrentTab);
    } else {
        // One pass, in drawRange()'s order.
        frame.beginPass(gridTarget, clear, {1.0f, 0}, std::exchange(firstUpdates, nullptr));
        bindGrid();
        for (const DrawRange& range : visible)
            drawRange(range);
        drawOverlays();
        if (post) {
            frame.endPass();
        }
    }
    if (post) {
        m_post->setOverlayTransitions(std::move(overlayRegions));
        m_post->record(frame, regions, windowState, time, target.renderTarget(), target.renderPass, clear);
    }
    if (!m_dockRanges.empty()) {
        // The last pass draws into the window itself: under shaders its
        // pipelines are not the grid texture's.
        gridPass = target.renderPass;
        gridPipelines = target.pipelines;
        ensureGridPipelines(*gridPipelines, gridPass);
        bindGrid();
        for (std::size_t i = 0; i < m_dockRanges.size(); ++i) {
            if (dockOpacity[i] >= 1.0f)
                drawRange(m_dockRanges[i]);
        }
        if (docksFade) {
            QRhiShaderResourceBindings* srb =
                imageBindings(m_dockFadeTexture.get(), (1ull << 62) | m_dockFadeGeneration);
            if (!target.pipelines->crossfade)
                target.pipelines->crossfade = makeImagePipeline(target.renderPass, true);
            cb->setGraphicsPipeline(target.pipelines->crossfade.get());
            cb->setViewport({0, 0, float(px.width()), float(px.height())});
            cb->setShaderResources(srb);
            cb->setVertexInput(0, 1, &input);
            for (std::size_t i = 0; i < dockFadeQuads.size(); ++i) {
                if (!dockFadeQuads[i])
                    continue;
                // The alpha that the quad carries, as its byte gives it.
                const float shown = float(m_frame[*dockFadeQuads[i]].color >> 24) / 255.0f;
                cb->setBlendConstants(QColor::fromRgbF(0, 0, 0, shown));
                cb->setScissor(scissor(docks[i].params.rect));
                cb->draw(4, 1, 0, *dockFadeQuads[i]);
            }
        }
    }
    drawChrome();
    frame.endPass(target.finalUpdates ? target.finalUpdates() : nullptr);
    if (post) {
        m_post->finishFrame(cb);
        // After the frame's passes, at the point that the host asked for: the
        // pane block that this frame uploaded is the one it reads.
        m_post->recordOverviewCardPick(frame, windowState, time);
    }
    // After the frame's passes: grids that this frame asked for.
    if (m_pointerMaps)
        m_pointerMaps->record(frame);
    frame.finish();

    // Panes not drawn this frame (closed, or in another tab) drop their cache.
    std::erase_if(m_paneCache, [this](const auto& kv) {
        return kv.second.seenFrame != m_frameCounter;
    });
    std::erase_if(m_hostPaneCache, [this](const auto& kv) {
        return kv.second.seenFrame != m_frameCounter;
    });
    std::erase_if(m_popupFrames, [this](const auto& kv) {
        return kv.second.seenFrame != m_frameCounter;
    });
    // Bindings of textures not drawn for a while (deleted or scrolled away).
    std::erase_if(m_imageBindings, [this](const auto& kv) {
        return kv.second.lastUsed + 120 < m_frameCounter;
    });
    m_device.pruneUnused();
}

} // namespace AfterglowRender
