// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowVt/Cell.h>
#include <AfterglowVt/Style.h>
#include <AfterglowVt/afterglowvt_export.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace AfterglowVt {

namespace detail {
struct PackJob;
class HistoryPacker;
} // namespace detail

/// Character sets for G0-G3. British replaces # with the pound sign; Latin-1
/// Supplemental is the 96-character upper half of ISO 8859-1, in GL.
enum class Charset : std::uint8_t {
    Ascii,
    DecSpecialGraphics,
    British,
    Latin1Supplemental
};

struct Cursor
{
    int x = 0;
    int y = 0;
    /// The cursor sits past the right margin; the next print wraps first.
    bool pendingWrap = false;
    /// The rendition of the next cells. SGR edits it in place
    /// (Screen::editPen()); Screen::penId() gives its interned id.
    Style pen;
    /// Interned id of @ref pen, unless @ref penStale. The cursor owns one
    /// reference to it. Read it through Screen::penId().
    std::uint32_t penRef = StyleTable::DefaultId;
    /// @ref pen changed after @ref penRef was interned. Its link did not:
    /// only Screen::setPen() changes the link, and it interns at once, so
    /// the style of penRef keeps the link alive.
    bool penStale = false;
};

struct SavedCursor
{
    int x = 0;
    int y = 0;
    bool pendingWrap = false;
    bool originMode = false;
    std::uint32_t penId = StyleTable::DefaultId; ///< owns a reference while saved
    Style pen;
    Charset charsets[4] = {};
    int gl = 0;
};

/// Inclusive scroll / margin rectangle in active-area coordinates.
struct Region
{
    int top = 0;
    int bottom = 0;
    int left = 0;
    int right = 0;
};

/// A grid of rows: scrollback history followed by the active area.
///
/// All cell mutation goes through Screen so that style reference counts,
/// grapheme side tables and wide-character integrity stay consistent.
class AFTERGLOWVT_EXPORT Screen
{
public:
    /// The largest grid: a size is clamped to at most MaxColumns columns
    /// and MaxCells cells.
    static constexpr int MaxColumns = 4096;
    static constexpr std::size_t MaxCells = 1048576;
    /// Extra codepoints that a cell's grapheme cluster keeps. The text of a
    /// sizing block (OSC 66) can be longer: up to this many for each column
    /// of the row where it was written. A resize that flattens the block
    /// keeps that text on one cell.
    static constexpr std::size_t MaxGraphemeExtra = 32;

    /// @param maxScrollback rows of history to keep; 0 disables history (alternate screen).
    Screen(int cols, int rows, std::size_t maxScrollback);
    ~Screen();

    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;

    int cols() const noexcept
    {
        return m_cols;
    }
    int rows() const noexcept
    {
        return m_rowCount;
    }

    /// The history rows, also those that a replica does not keep (absentRows()).
    std::size_t historySize() const noexcept
    {
        return m_absent + m_rows.size() - std::size_t(m_rowCount);
    }
    std::size_t totalRows() const noexcept
    {
        return m_absent + m_rows.size();
    }

    Row& row(int y) noexcept
    {
        return m_rows[storedHistory() + std::size_t(y)];
    }
    const Row& row(int y) const noexcept
    {
        return m_rows[storedHistory() + std::size_t(y)];
    }
    /// A hash of what @p row holds: its cells or its text, its size and its
    /// flags. Rows with the same hash hold the same cells with the same style
    /// ids. 0 for a row with graphemes or sized blocks, which a hash leaves
    /// out: no other row is the same as it. Never 0 for any other row.
    static std::uint64_t contentHash(const Row& row) noexcept;
    /// Row by absolute index: 0 is the oldest history row. An absent row
    /// (absentRows()) that no page holds reads as a blank row.
    const Row& absoluteRow(std::size_t index) const noexcept
    {
        return index < m_absent ? absentRow(index) : m_rows[index - m_absent];
    }

    // Absent rows (a replica of the mux only) ---------------------------------

    /// The rows of a page, which a replica fetches as one: those whose stable
    /// ids divided by PageRows are the same.
    static constexpr std::size_t PageRows = 256;
    /// The most pages that a screen holds. Past it, the page farthest from
    /// the viewport goes.
    static constexpr std::size_t MaxPages = 32;
    /// The oldest history rows of a replica that the replica does not keep:
    /// they count in the history, and read as blank rows until a page with
    /// them came (StateReader). A terminal that parses its own output has
    /// none.
    std::size_t absentRows() const noexcept
    {
        return m_absent;
    }
    /// The absent row at absolute @p index came in a page: it reads as the
    /// writer's row. True for every row that is not absent.
    bool rowPresent(std::size_t index) const noexcept;
    /// rowPresent() for each row from absolute @p first to @p last.
    bool rowsPresent(std::size_t first, std::size_t last) const noexcept;
    /// The rows above and below the viewport whose pages stay when a new
    /// page comes past MaxPages: three screens each way.
    std::size_t nearRows() const noexcept
    {
        return 3 * std::size_t(m_rowCount);
    }
    /// The absent rows leave the history, with their pages: for a replica
    /// whose writer is gone, which no page can come from any more.
    void forgetAbsentRows();

    StyleTable& styles() noexcept
    {
        return m_styles;
    }
    const StyleTable& styles() const noexcept
    {
        return m_styles;
    }

    Cursor cursor;
    SavedCursor savedCursor;
    bool hasSavedCursor = false;

    /// Sets the pen and interns it at once.
    void setPen(const Style& style);
    /// The pen, for a change that keeps its link (SGR). Its id is interned
    /// again when something next needs it: a program that sends several SGR
    /// sequences before a character pays for one lookup, not one each.
    Style& editPen() noexcept
    {
        cursor.penStale = true;
        return cursor.pen;
    }
    /// The interned id of the pen, for the cells that it writes.
    std::uint32_t penId()
    {
        if (cursor.penStale) {
            internPen();
        }
        return cursor.penRef;
    }

    // Cell mutation --------------------------------------------------------

    /// Writes a cell, retaining @p styleId. A width-2 write also fills the tail
    /// at x + 1. Any wide character partially overwritten is cleared.
    void writeCell(Row& row, int x, char32_t cp, std::uint32_t styleId, int width);
    void appendGrapheme(Row& row, int x, char32_t cp);
    std::u32string_view graphemeExtra(const Row& row, int x) const;

    /// Blanks [x0, x1) with @p fillStyleId (background colour erase).
    void eraseCells(Row& row, int x0, int x1, std::uint32_t fillStyleId);
    void eraseRow(Row& row, std::uint32_t fillStyleId);

    // Multicell blocks (OSC 66 text sizing). Blocks live in visible rows;
    // rows scrolled into history keep what reached them.
    /// Writes a block anchored at visible (@p x, @p y); it must fit.
    void writeMulticell(int y, int x, char32_t cp, std::u32string_view extra, std::uint32_t styleId,
                        const MulticellParams& params);
    /// Erases the whole block holding visible cell (@p x, @p y); with
    /// @p spaces its cells become spaces instead of empty.
    void eraseMulticell(int y, int x, bool spaces = false);
    /// The parameters of the block a multicell cell belongs to.
    const MulticellParams* multicellParams(const Row& row, int x) const;

    /// Inserts @p n blank cells at @p x, shifting [x, right] to the right.
    void insertCells(Row& row, int x, int right, int n, std::uint32_t fillStyleId);
    /// Deletes @p n cells at @p x, shifting [x + n, right] to the left.
    void deleteCells(Row& row, int x, int right, int n, std::uint32_t fillStyleId);

    /// Scrolls the region's content up by @p n. With @p intoHistory, a region
    /// covering the whole screen sends the rows leaving the top into scrollback
    /// (only line feeds do this; SU and DL never do).
    /// Both return true when cells moved to other row ids (see RegionScroll),
    /// and false when the scroll kept every cell's row id: into the history,
    /// a whole screen without history, or nothing to move.
    bool scrollUp(const Region& region, int n, std::uint32_t fillStyleId, bool intoHistory = false);
    bool scrollDown(const Region& region, int n, std::uint32_t fillStyleId);

    void clearHistory();
    /// Changes the history limit, trimming the oldest rows if needed.
    void setMaxScrollback(std::size_t rows);

    // Packing of the history ------------------------------------------------

    /// A history row that is not plain text (Row::text) becomes rich text
    /// (Row::rich) on the packer thread (detail::HistoryPacker), not on the
    /// thread that parses. Until then it keeps its cells. The screen gives
    /// the packer its rows in batches and takes them back packed as it
    /// scrolls. The packer reads only those cells. The screen does not change
    /// or free them while the packer has them: every change to the history
    /// other than a new row or the loss of an older row waits for the
    /// packer first (settlePacking()).
    ///
    /// Takes the rows that the packer finished, and gives it the rows that
    /// wait. Does not wait. For the end of a pass of output: the last rows
    /// of the output do not wait for more output to fill a batch.
    void flushPacking();
    /// Packs every history row that waits, and returns when all are packed.
    void finishPacking();
    /// The history rows that wait for the packer or that it holds.
    std::size_t rowsToPack() const noexcept;
    /// The rows that wait before the screen gives them to the packer.
    static constexpr std::size_t PackBatchRows = 256;

    /// Resizes the grid. With @p reflow (the primary screen), soft-wrapped
    /// lines are rewrapped to the new width, and the cursor, the saved cursor
    /// and a scrolled-back viewport follow their characters. Without it rows
    /// are clipped or padded in place. A pending wrap survives a change of
    /// height only, or a rewrap that leaves the cursor after a full row.
    ///
    /// @p promptStart is the absolute row where the shell prompt under the
    /// cursor begins, when the shell redraws its prompt on resize. Rows from
    /// there to the cursor keep their cells (clipped to fit) and their row
    /// count, so the shell's relative cursor movement (computed at the old
    /// width) lands back on the prompt start when it repaints.
    ///
    /// @p trackedRows, if given, holds absolute row indices of things anchored
    /// to rows (image placements, OSC 133 marks, semantic region ends). They
    /// are rewritten to where those rows end up, or to TrackedRowGone if the
    /// row no longer exists.
    /// Optional matching columns preserve cell positions, including wide tails and end-exclusive boundaries.
    void resize(int cols, int rows, bool reflow, std::optional<std::size_t> promptStart = std::nullopt,
                std::vector<std::size_t>* trackedRows = nullptr, std::vector<int>* trackedColumns = nullptr);
    static constexpr std::size_t TrackedRowGone = std::size_t(-1);

    // Viewport -------------------------------------------------------------

    /// Rows scrolled back from the live bottom. 0 shows the active area.
    std::size_t viewportOffset() const noexcept
    {
        return m_viewportOffset;
    }
    void scrollViewport(long delta) noexcept;
    void resetViewport() noexcept
    {
        m_viewportOffset = 0;
    }
    /// kitty's unscroll: the last @p n rows of the history, at most a
    /// screen, come back to the top of the screen, and the screen's last
    /// rows go. Every row that stays keeps its stable id. Returns how many
    /// rows came back.
    int unscroll(int n);
    /// Absolute index of the first row shown in the viewport.
    std::size_t viewportTop() const noexcept
    {
        return historySize() - m_viewportOffset;
    }
    /// Cells stored for history rows, as cells or as text (trailing blanks
    /// are not).
    std::size_t historyCells() const noexcept;

    // Stable row ids ---------------------------------------------------------

    /// Rows dropped off the top of history so far. A row's stable id is
    /// rowsDropped() + its absolute index; it survives scrolling and history
    /// trimming (resize reflow starts a new numbering, see layoutEpoch()).
    std::uint64_t rowsDropped() const noexcept
    {
        return m_rowsDropped;
    }
    /// Changes whenever a resize changes the width (and reflow rebuilds the
    /// rows); stable ids from an older epoch no longer refer to the same
    /// content. A change of height keeps the epoch.
    std::uint64_t layoutEpoch() const noexcept
    {
        return m_layoutEpoch;
    }
    /// Grows each time history rows return to the screen (unscroll(), a
    /// taller screen without reflow): the first visible row's id goes back,
    /// and the ids after it name new rows from then on. Every id that
    /// stays names the same row.
    std::uint64_t historyRewinds() const noexcept
    {
        return m_historyRewinds;
    }
    /// Grows with each call that writes cells, erases them, moves rows,
    /// changes the history or the size: what the text of the screen reads
    /// may differ after it. A write of the same text counts too.
    std::uint64_t contentSerial() const noexcept
    {
        return m_contentSerial;
    }
    /// Absolute index for a stable id, or -1 if that row is gone.
    long long absoluteIndexOf(std::uint64_t stableId) const noexcept
    {
        if (stableId < m_rowsDropped || stableId - m_rowsDropped >= totalRows()) {
            return -1;
        }
        return static_cast<long long>(stableId - m_rowsDropped);
    }

private:
    void internPen();
    /// Clears @p left to @p right of a row that a scroll within the margins
    /// left: its blocks moved with the rows, and what is left of them here is
    /// a copy, or the remnant of a block that left whose other rows the copy
    /// overwrote. No erase of a block may follow either into the rows that
    /// hold a block now.
    void clearVacatedSpan(Row& row, int left, int right, std::uint32_t fillStyleId);
    // The mux reader installs rows and history rows in a replica (StateSync.h).
    friend class StateReader;

    /// The history rows that m_rows holds.
    std::size_t storedHistory() const noexcept
    {
        return m_rows.size() - std::size_t(m_rowCount);
    }
    /// absoluteRow() of an absent row: its page's row, else a blank row.
    const Row& absentRow(std::size_t index) const noexcept;
    /// Turns the oldest stored history rows into absent rows, down to
    /// @p stored stored rows, and releases them.
    void makeAbsent(std::size_t stored);
    /// Drops the @p n oldest history rows, absent ones first.
    void dropOldest(std::size_t n);
    /// Takes the rows of the page that starts at stable id @p first: those
    /// that are absent stay, and the others are released. The page farthest
    /// from the viewport goes past MaxPages.
    void addPage(std::uint64_t first, std::vector<Row> rows);
    /// Releases the pages, or those that hold no absent row any more.
    void dropPages(bool all);

    /// Turns blocks into plain text at their top-left cell (before reflow).
    void flattenMulticells();
    void releaseRow(Row& row) noexcept;
    /// Drops a history row's trailing blank cells and returns the memory. A
    /// row whose cells fit in one byte each keeps them as text (Row::text).
    static void compact(Row& row);
    /// For the top row of the screen, which scrolls into history: drops its
    /// trailing blank cells, keeps plain text as text (Row::text), and gives
    /// any other row to the packer once it is a history row
    /// (packRetiredRows()). Returns the old full-width buffer when the row
    /// shrank, for the new bottom row.
    std::vector<Cell> retireTopRow();
    /// After rows went into the history (retireTopRow()): takes the rows
    /// that the packer finished, and gives it a full batch.
    void packRetiredRows();
    /// Gives a row its full width again (leaving history).
    void expand(Row& row);
    void clearCell(Row& row, int x, std::uint32_t fillStyleId);
    void breakWideAt(Row& row, int x, std::uint32_t fillStyleId);
    void moveCells(Row& dst, int dstX, Row& src, int srcX, int n);
    void copyRowSpan(Row& dst, const Row& src, int left, int right);
    int visibleIndexOf(const Row& row) const noexcept;
    /// Erases the block at @p x of @p row, wherever the row is.
    void eraseMulticellAt(Row& row, int x);
    /// Erases only @p row's part of the block at @p x.
    void eraseMulticellInRow(Row& row, int x);
    /// Before ICH (@p shift > 0) or DCH (< 0) shifts columns x..right of
    /// @p row: erases the blocks that cannot move whole, and returns the left
    /// columns of those that move.
    std::vector<std::uint16_t> settleMulticellsForShift(Row& row, int x, int right, int shift);
    /// After the shift: moves the map entries of @p moved by @p shift columns.
    static void shiftMulticellKeys(Row& row, const std::vector<std::uint16_t>& moved, int shift);
    /// Erases blocks in rows top..bottom that also reach outside the region,
    /// or that have rows on both sides of row @p split.
    void eraseMulticellsCrossing(int top, int bottom, int left, int right, int split);
    void trimHistory();
    /// compact() for the history row at @p index of m_rows, which gives a
    /// row that is not plain text to the packer.
    void compactLater(std::size_t index);
    /// Takes the packed rows of a finished job.
    void adoptPacked();
    /// Gives the packer the rows that wait, when it holds none of this
    /// screen's.
    void submitPacking();
    /// Waits for the packer to give back this screen's rows, before a change
    /// to them. With @p cancel, the packer stops early and the rows that it
    /// did not pack wait again.
    void settlePacking(bool cancel);
    /// settlePacking() when the packer holds a row older than stable id
    /// @p id, which a drop of the rows before it would free.
    void settlePackingBelow(std::uint64_t id)
    {
        if (m_packBusy && m_packFirst < id)
            settlePacking(true);
    }
    void truncateRow(Row& row, int cols);
    void resizeNoReflow(int cols, int rows, std::vector<std::size_t>* tracked, std::vector<int>* trackedColumns);
    void resizeReflow(int cols, int rows, std::optional<std::size_t> promptStart, std::vector<std::size_t>* tracked,
                      std::vector<int>* trackedColumns);

    std::deque<Row> m_rows;
    /// The oldest history rows that m_rows does not hold (absentRows()).
    std::size_t m_absent = 0;
    struct Page
    {
        std::uint64_t first = 0; ///< the stable id of rows[0]
        std::vector<Row> rows;
    };
    std::vector<Page> m_pages;
    int m_cols;
    int m_rowCount;
    std::size_t m_maxScrollback;
    std::size_t m_viewportOffset = 0;
    std::uint64_t m_rowsDropped = 0;
    std::uint64_t m_layoutEpoch = 0;
    std::uint64_t m_historyRewinds = 0;
    std::uint64_t m_contentSerial = 0;
    StyleTable m_styles;
    /// The stable ids of the history rows that wait for the packer.
    std::vector<std::uint64_t> m_packPending;
    /// The job of this screen, which the packer holds while m_packBusy, and
    /// the oldest stable id in it.
    std::shared_ptr<detail::PackJob> m_packJob;
    bool m_packBusy = false;
    std::uint64_t m_packFirst = 0;
    std::shared_ptr<detail::HistoryPacker> m_packer;
    /// Full-width cell buffers of packed rows, for the next bottom rows.
    std::vector<std::vector<Cell>> m_spareCells;
    static constexpr std::size_t MaxSpareCells = 2 * PackBatchRows;
};

} // namespace AfterglowVt
