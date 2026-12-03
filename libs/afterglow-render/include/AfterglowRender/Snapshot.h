// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/afterglowrender_export.h>

#include <AfterglowVt/Search.h>
#include <AfterglowVt/Selection.h>
#include <AfterglowVt/Terminal.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AfterglowRender {

/// RGBA8 in memory order (r, g, b, a), matching a UNormByte4 vertex attribute.
inline constexpr std::uint32_t packRgba(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a = 255)
{
    return std::uint32_t(r) | (std::uint32_t(g) << 8) | (std::uint32_t(b) << 16) | (std::uint32_t(a) << 24);
}

inline constexpr std::uint32_t packRgba(AfterglowVt::Rgb c, std::uint8_t a = 255)
{
    return packRgba(c.r, c.g, c.b, a);
}

struct SnapshotCell
{
    int logicalColumn = 0;
    std::uint8_t bidiLevel = 0;
    char32_t cp = 0;
    std::uint32_t fg = 0;
    std::uint32_t bg = 0; ///< zero: default background unless backgroundOverride is set
    bool backgroundOverride = false;
    bool backgroundUsesWindowOpacity = false;
    std::uint32_t underlineColor = 0;
    std::uint32_t grapheme = 0; ///< 1-based index into PaneSnapshot::graphemes, 0 for none
    std::uint32_t link = 0; ///< 1-based index into PaneSnapshot::links, 0 for none
    std::uint16_t attrs = 0;
    AfterglowVt::UnderlineStyle underline = AfterglowVt::UnderlineStyle::None;
    std::uint8_t width = 1; ///< 0 for the tail of a wide character
    // Multicell blocks (OSC 66): scale 0 when the cell is not in one.
    std::uint8_t mcScale = 0;
    std::uint8_t mcWidth = 0; ///< cells per scale step
    std::uint8_t mcFraction = 0; ///< numerator << 4 | denominator
    std::uint8_t mcAlign = 0; ///< vertical << 2 | horizontal
    std::uint8_t mcDx = 0; ///< offset from the block's top-left cell
    std::uint8_t mcDy = 0;
};

/// Search matches to highlight, with the current one drawn differently.
struct SearchHighlight
{
    const std::vector<AfterglowVt::SearchMatch>* matches = nullptr;
    int current = -1;
    std::uint32_t matchColor = 0;
    std::uint32_t currentColor = 0;
    std::uint32_t textColor = packRgba(0x10, 0x10, 0x10); ///< text inside a match
};

/// What the renderer needs from one terminal, copied under the terminal lock
/// so shaping and drawing run without holding it. Colours are resolved.
struct AFTERGLOWRENDER_EXPORT PaneSnapshot
{
    /// A number no other snapshot object has had, for renderer caches: an
    /// address can come back for a new pane. A copy or an assignment takes a
    /// new number too, because its content is not the original's any more.
    /// A move takes the number with the content, and the object it leaves
    /// takes a new one: caches stay with what they hold.
    class Identity
    {
    public:
        Identity()
            : m_value(next())
        {
        }
        Identity(const Identity&)
            : m_value(next())
        {
        }
        Identity(Identity&& other) noexcept
            : m_value(std::exchange(other.m_value, next()))
        {
        }
        Identity& operator=(const Identity&)
        {
            m_value = next();
            return *this;
        }
        Identity& operator=(Identity&& other) noexcept
        {
            if (this != &other)
                m_value = std::exchange(other.m_value, next());
            return *this;
        }
        std::uint64_t value() const noexcept
        {
            return m_value;
        }

    private:
        static std::uint64_t next() noexcept;
        std::uint64_t m_value;
    };
    Identity identity;

    int cols = 0;
    int rows = 0;
    /// Retained primary-screen history, even while an alternate screen is active.
    std::uint64_t scrollbackLines = 0;
    /// Rows captured below the viewport, drawn while scrolling by a fraction of a row.
    int extraRows = 0;
    std::vector<SnapshotCell> cells;
    std::vector<std::u32string> graphemes;
    std::vector<std::string> links; ///< OSC 8 URIs of the captured cells

    std::uint32_t defaultFg = 0;
    std::uint32_t defaultBg = 0;
    bool hasTransparentBackgrounds = false;
    std::uint32_t visualBellColor = 0; ///< OSC 21 visual_bell_color, else white
    bool visualBellColorSet = false; ///< a program set visualBellColor (OSC 21)
    std::uint32_t selectionForegroundColor = 0;
    std::uint32_t selectionBackgroundColor = 0;

    struct ExtraCursor
    {
        int x, y;
        AfterglowVt::CursorShape shape;
        std::uint32_t color = 0, textColor = 0;
    };
    std::vector<ExtraCursor> extraCursors;
    bool cursorVisible = false;
    int cursorX = 0;
    int cursorY = 0;
    AfterglowVt::CursorShape cursorShape = AfterglowVt::CursorShape::Block;
    bool cursorBlink = false;
    /// Some visible text has SGR 5: the window runs a blink timer.
    bool hasBlinkingText = false;
    std::uint32_t cursorColor = 0;
    /// Text under a block cursor once it has arrived.
    std::uint32_t cursorTextColor = 0;

    /// The terminal's textGeneration() at the capture: the text that the
    /// snapshot shows, which a frame of an animated image does not change.
    std::uint64_t generation = 0;
    /// Bumped by every capture, so renderers can reuse work for unchanged snapshots.
    std::uint64_t version = 0;

    /// The 256-colour palette, for shaders.
    std::array<std::uint32_t, 256> palette{};

    /// Kitty graphics placements in the viewport, in pixels from cell (0, 0).
    /// Their frames are RGBA: capture() gives indexed frames their colours.
    std::vector<AfterglowVt::VisiblePlacement> images;

    /// An indexed frame in indexColors. A frame keeps its RGBA frame, and so
    /// its texture, until the colours change or no placement shows it.
    struct ColoredFrame
    {
        std::weak_ptr<const AfterglowVt::ImageFrame> source;
        AfterglowVt::FramePtr rgba;
        std::uint64_t seen = 0; ///< the version of the last capture that showed it
    };
    std::unordered_map<const AfterglowVt::ImageFrame*, ColoredFrame> coloredFrames;
    /// The colours of the 256 indices that coloredFrames are in.
    std::array<std::uint32_t, 256> indexColors{};

    /// DEC line size per captured row.
    std::vector<AfterglowVt::LineSize> lineSizes;
    std::vector<int> logicalToVisual;

    int visualColumn(int logical, int row) const;
    int logicalColumn(int visual, int row) const;
    const SnapshotCell& logicalAt(int x, int y) const
    {
        return at(visualColumn(x, y), y);
    }
    void applyBidi(const AfterglowVt::Terminal& terminal);

    const SnapshotCell& at(int x, int y) const
    {
        return cells[std::size_t(y) * std::size_t(cols) + std::size_t(x)];
    }
    AfterglowVt::LineSize lineSize(int y) const
    {
        return std::size_t(y) < lineSizes.size() ? lineSizes[std::size_t(y)] : AfterglowVt::LineSize::Single;
    }

    /// Copies the visible screen of @p terminal.
    /// @param selection drawn when valid for the active screen: in the OSC 17
    ///        and 19 selection colours when set, otherwise with the cell's
    ///        colours swapped. A selected cell shows the selection, not a
    ///        search match.
    /// @param search matches drawn in their highlight colours.
    /// @param extraRows rows below the viewport to capture as well, for
    ///        scrolling by part of a row; clamped to the scrollback offset.
    /// @param reorder applies bidirectional reordering (applyBidi()).
    void capture(const AfterglowVt::Terminal& terminal, const AfterglowVt::Selection* selection = nullptr,
                 const SearchHighlight& search = {}, int extraRows = 0, bool reorder = true);

    /// The next capture() converts row @p y again: something other than
    /// capture() changed its cells (a preedit, a reordering). The row also
    /// takes a new rowStamp().
    void forgetRow(int y) noexcept
    {
        if (y >= 0 && std::size_t(y) < m_rowKeys.size())
            m_rowKeys[std::size_t(y)] = 0;
        if (y >= 0 && std::size_t(y) < m_rowStamps.size())
            m_rowStamps[std::size_t(y)] = nextRowStamp();
    }

    /// A number for the cells of captured row @p y (lineSize() included): the
    /// same number means the same cells, in this snapshot or another one, so
    /// renderers can keep what they made of a row. A row that a scroll moved
    /// keeps its number at its new place. 0 when the row has no
    /// number: it was not captured, or the cells changed after the capture
    /// without forgetRow() (a version that capture() did not set).
    std::uint64_t rowStamp(int y) const noexcept
    {
        return m_rowStampsVersion == version && y >= 0 && std::size_t(y) < m_rowStamps.size()
            ? m_rowStamps[std::size_t(y)]
            : 0;
    }

private:
    void colorIndexedImages();

    /// What the cells of every row depend on besides the row itself: a row
    /// with the same content under the same context converts to the same
    /// cells, which capture() then keeps from the last capture.
    struct RowContext
    {
        const void* screen = nullptr;
        std::uint64_t styles = 0; ///< StyleTable::epoch()
        int cols = 0, rows = 0;
        std::uint32_t fg = 0, bg = 0;
        bool boldIsBright = false;
        double minimumContrast = 1.0;
        std::array<std::uint32_t, 256> palette{};
        std::vector<std::pair<std::uint32_t, double>> transparent;
        bool operator==(const RowContext&) const = default;
    };
    RowContext m_rowContext;
    /// For each captured row: Screen::contentHash() of the row that it was
    /// converted from, or 0 when the next capture converts it again.
    std::vector<std::uint64_t> m_rowKeys;
    /// For each captured row: RowBlinks and RowTransparent.
    std::vector<std::uint8_t> m_rowFlags;
    /// For each captured row: its rowStamp(), valid while version is
    /// m_rowStampsVersion.
    std::vector<std::uint64_t> m_rowStamps;
    std::uint64_t m_rowStampsVersion = 0;
    static std::uint64_t nextRowStamp() noexcept;

    /// capture(): finds for each row (m_newKeys) the kept row of the last
    /// capture with the same content, at the same place or moved by a
    /// scroll, in m_rowSources (-1: none). Copies the cells of the moved rows
    /// to their new places, and the last capture's flags and stamps to
    /// m_oldFlags and m_oldStamps. Returns whether a row moved.
    bool moveKeptRows();
    /// Scratch of capture(), kept for its capacity.
    std::vector<std::uint64_t> m_newKeys;
    std::vector<int> m_rowSources;
    std::vector<std::pair<std::uint64_t, int>> m_keyIndex;
    std::vector<std::uint8_t> m_moveTargets;
    std::vector<SnapshotCell> m_savedRows;
    std::vector<int> m_savedSlots;
    std::vector<std::uint8_t> m_oldFlags;
    std::vector<std::uint64_t> m_oldStamps;
    /// The cells of the rich text row that capture() converts.
    std::vector<AfterglowVt::Cell> m_richCells;
};

} // namespace AfterglowRender
