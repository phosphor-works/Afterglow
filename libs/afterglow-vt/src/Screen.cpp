// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowVt/Screen.h>

#include "HistoryPacker.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include <xxhash.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace AfterglowVt {

namespace {
constexpr bool isBlank(const Cell& c)
{
    return c.isEmpty() && c.styleId() == StyleTable::DefaultId && !c.hasGrapheme() && c.width() == 1;
}

bool rowIsBlank(const Row& row)
{
    // A rich row has a cell that is not blank: else it would be plain text.
    if (row.rich)
        return false;
    if (row.hasText())
        return std::all_of(row.text.get(), row.text.get() + row.textSize, [](std::uint8_t b) {
            return b == 0;
        });
    return std::all_of(row.cells.begin(), row.cells.end(), isBlank);
}

bool hasOnlyDefaultStyle(const Row& row)
{
    return std::all_of(row.cells.begin(), row.cells.end(), [](const Cell& c) {
        return c.styleId() == StyleTable::DefaultId;
    });
}

// Whether the @p count cells at @p cells, which are to be @p row's, fit in
// one byte each (Row::text): a character below U+0100 or none, the default
// style, width 1 and no other mark. The row must have no graphemes and no
// sized blocks.
bool fitsText(const Row& row, const Cell* cells, std::size_t count)
{
    if ((row.graphemes() && !row.graphemes()->empty()) || (row.multicell() && !row.multicell()->empty()))
        return false;
    constexpr std::uint32_t Plain = Cell().rawPacked();
    return std::all_of(cells, cells + count, [](const Cell& c) {
        return c.rawPacked() == Plain && c.rawCodepoint() < 0x100;
    });
}

// Gives @p row the @p count cells at @p cells as its text. Its cells, if it
// has any, stay for the caller to take.
void setText(Row& row, const Cell* cells, std::size_t count)
{
    row.text.reset();
    row.rich = false;
    if (count > 0) {
        row.text = RichText::allocate(count);
        for (std::size_t x = 0; x < count; ++x)
            row.text[x] = std::uint8_t(cells[x].rawCodepoint());
    }
    row.textSize = std::uint16_t(count);
    row.dropGraphemes();
    row.dropMulticell();
    row.plain = true;
}

// Keeps the first @p keep cells of @p row as text and returns its cells.
std::vector<Cell> toText(Row& row, std::size_t keep)
{
    setText(row, row.cells.data(), keep);
    return std::exchange(row.cells, {});
}

// Keeps the first @p keep cells of @p row as rich text and returns its
// cells, or keeps them as cells and returns none when they hold a sized
// block. The row keeps its graphemes, and the cells their styles.
std::vector<Cell> toRichText(Row& row, std::size_t keep)
{
    RichText::Encoded encoded = RichText::encode(row.cells.data(), keep);
    if (!encoded.data)
        return {};
    row.text = std::move(encoded.data);
    row.textSize = std::uint16_t(keep);
    row.rich = true;
    row.plain = encoded.plain;
    return std::exchange(row.cells, {});
}

// A blank cell that a compact row does not store. A spacer head is kept:
// reflow must not read its column as a blank cell of the line.
constexpr bool isDroppableBlank(const Cell& c)
{
    return isBlank(c) && !c.isSpacerHead();
}

// The cells of @p row before its droppable blanks. Most of a row past its
// text is Cell{}, which is droppable: four cells at a time are compared
// with it as a whole (SSE2, which x86-64 always has), and the cells test
// field by field only near the text.
std::size_t keptCells(const Row& row)
{
    const Cell* const cells = row.cells.data();
    std::size_t keep = row.cells.size();
    static_assert(isDroppableBlank(Cell{}));
    static_assert(sizeof(Cell) == 8);
    constexpr Cell blank{};
#if defined(__SSE2__)
    const __m128i pair = _mm_set_epi32(int(blank.rawPacked()), int(blank.rawCodepoint()), int(blank.rawPacked()),
                                       int(blank.rawCodepoint()));
    while (keep >= 4) {
        const auto* const c = reinterpret_cast<const __m128i*>(cells + keep - 4);
        const __m128i same =
            _mm_and_si128(_mm_cmpeq_epi32(_mm_loadu_si128(c), pair), _mm_cmpeq_epi32(_mm_loadu_si128(c + 1), pair));
        if (_mm_movemask_epi8(same) != 0xFFFF)
            break;
        keep -= 4;
    }
#endif
    while (keep > 0 && isDroppableBlank(cells[keep - 1])) {
        --keep;
    }
    return keep;
}
} // namespace

Screen::Screen(int cols, int rows, std::size_t maxScrollback)
    : m_cols(std::clamp(cols, 2, MaxColumns))
    , m_rowCount(std::clamp(rows, 1, int(MaxCells) / m_cols))
    , m_maxScrollback(maxScrollback)
{
    for (int y = 0; y < m_rowCount; ++y) {
        m_rows.emplace_back(m_cols);
    }
}

Screen::~Screen()
{
    // The packer may still read the cells of a job: it stops after its row.
    if (m_packBusy && !m_packJob->claim()) {
        m_packJob->cancelled.store(true, std::memory_order_relaxed);
        m_packJob->wait();
    }
}

void Screen::setPen(const Style& style)
{
    const std::uint32_t id = m_styles.acquire(style);
    m_styles.release(cursor.penRef);
    cursor.pen = style;
    cursor.penRef = id;
    cursor.penStale = false;
}

void Screen::internPen()
{
    const std::uint32_t id = m_styles.acquire(cursor.pen);
    m_styles.release(cursor.penRef);
    cursor.penRef = id;
    cursor.penStale = false;
}

// --- cell primitives -------------------------------------------------------

void Screen::clearCell(Row& row, int x, std::uint32_t fillStyleId)
{
    Cell& c = row.cells[std::size_t(x)];
    if (c.hasGrapheme() && row.graphemes()) {
        row.graphemes()->erase(std::uint16_t(x));
    }
    m_styles.release(c.styleId());
    c = Cell{};
    c.setStyleId(fillStyleId);
    m_styles.retain(fillStyleId);
}

void Screen::breakWideAt(Row& row, int x, std::uint32_t fillStyleId)
{
    if (x < 0 || x >= m_cols) {
        return;
    }
    const Cell& c = row.cells[std::size_t(x)];
    if (c.isTail() && x > 0) {
        clearCell(row, x - 1, fillStyleId);
        clearCell(row, x, fillStyleId);
    } else if (c.width() == 2 && x + 1 < m_cols) {
        clearCell(row, x + 1, fillStyleId);
        clearCell(row, x, fillStyleId);
    }
}

void Screen::writeCell(Row& row, int x, char32_t cp, std::uint32_t styleId, int width)
{
    ++m_contentSerial;
    if (row.cells[std::size_t(x)].isMulticell()) {
        eraseMulticellAt(row, x);
    }
    if (width == 2 && x + 1 < m_cols && row.cells[std::size_t(x + 1)].isMulticell()) {
        eraseMulticellAt(row, x + 1);
    }
    breakWideAt(row, x, StyleTable::DefaultId);
    if (width == 2) {
        breakWideAt(row, x + 1, StyleTable::DefaultId);
    }

    Cell& c = row.cells[std::size_t(x)];
    if (c.hasGrapheme() && row.graphemes()) {
        row.graphemes()->erase(std::uint16_t(x));
    }
    m_styles.release(c.styleId());
    c = Cell{};
    c.setCodepoint(cp);
    c.setStyleId(styleId);
    c.setWidth(width);
    m_styles.retain(styleId);

    if (width == 2 && x + 1 < m_cols) {
        clearCell(row, x + 1, styleId);
        Cell& tail = row.cells[std::size_t(x + 1)];
        tail.setWidth(0);
    }
}

void Screen::appendGrapheme(Row& row, int x, char32_t cp)
{
    ++m_contentSerial;
    if (!row.graphemes()) {
        row.makeGraphemes();
    }
    std::u32string& extra = (*row.graphemes())[std::uint16_t(x)];
    if (extra.size() < MaxGraphemeExtra) {
        extra.push_back(cp);
    }
    row.cells[std::size_t(x)].setHasGrapheme(true);
}

std::u32string_view Screen::graphemeExtra(const Row& row, int x) const
{
    // The map first: few rows have one, and Row::at() decodes a rich row.
    if (!row.graphemes() || row.graphemes()->empty() || !row.at(x).hasGrapheme()) {
        return {};
    }
    auto it = row.graphemes()->find(std::uint16_t(x));
    return it == row.graphemes()->end() ? std::u32string_view{} : std::u32string_view(it->second);
}

void Screen::eraseCells(Row& row, int x0, int x1, std::uint32_t fillStyleId)
{
    ++m_contentSerial;
    x0 = std::clamp(x0, 0, m_cols);
    x1 = std::clamp(x1, 0, m_cols);
    if (x0 >= x1) {
        return;
    }
    if (row.multicell()) {
        // Any block the erase touches goes whole.
        for (int x = x0; x < x1; ++x) {
            if (row.cells[std::size_t(x)].isMulticell()) {
                eraseMulticellAt(row, x);
            }
        }
    }
    breakWideAt(row, x0, fillStyleId);
    if (x1 < m_cols && row.cells[std::size_t(x1)].isTail()) {
        clearCell(row, x1, fillStyleId);
    }
    // Bulk: release what was there, then take the fill style once for the run.
    Cell blank;
    blank.setStyleId(fillStyleId);
    for (int x = x0; x < x1; ++x) {
        Cell& c = row.cells[std::size_t(x)];
        if (c.styleId() != StyleTable::DefaultId) {
            m_styles.release(c.styleId());
        }
        c = blank;
    }
    m_styles.retain(fillStyleId, std::uint32_t(x1 - x0));
    if (row.graphemes()) {
        if (x0 == 0 && x1 == m_cols) {
            row.dropGraphemes();
        } else {
            for (int x = x0; x < x1; ++x) {
                row.graphemes()->erase(std::uint16_t(x));
            }
        }
    }
}

void Screen::eraseRow(Row& row, std::uint32_t fillStyleId)
{
    eraseCells(row, 0, m_cols, fillStyleId);
    row.dropGraphemes();
    row.dropMulticell();
    row.wrapped = false;
    row.promptStart = false;
    row.lineSize = LineSize::Single;
}

int Screen::visibleIndexOf(const Row& r) const noexcept
{
    for (int y = 0; y < m_rowCount; ++y) {
        if (&row(y) == &r) {
            return y;
        }
    }
    return -1;
}

const MulticellParams* Screen::multicellParams(const Row& r, int x) const
{
    const Cell& c = r.at(x);
    if (!c.isMulticell() || !r.multicell()) {
        return nullptr;
    }
    const auto it = r.multicell()->find(std::uint16_t(x - c.multicellDx()));
    return it == r.multicell()->end() ? nullptr : &it->second;
}

void Screen::writeMulticell(int y, int x, char32_t cp, std::u32string_view extra, std::uint32_t styleId,
                            const MulticellParams& params)
{
    ++m_contentSerial;
    const int cols = params.columns();
    for (int dy = 0; dy < params.scale; ++dy) {
        Row& r = row(y + dy);
        for (int dx = 0; dx < cols; ++dx) {
            writeCell(r, x + dx, cp, styleId, 1); // erases blocks in the way
        }
    }
    // A block's text (kitty's w=N renders a whole string in N cells) may use
    // what is left of its rows' grapheme budget: as much as every cell of a
    // row could hold one by one. Each row keeps a copy, so the tightest row
    // sets the length, and scrollback stays bounded by rows x cols.
    std::size_t keep = extra.size();
    for (int dy = 0; dy < params.scale && keep > MaxGraphemeExtra; ++dy) {
        const Row& r = row(y + dy);
        std::size_t used = 0;
        if (r.graphemes()) {
            for (const auto& [col, text] : *r.graphemes()) {
                used += text.size();
            }
        }
        const std::size_t budget = std::size_t(m_cols) * MaxGraphemeExtra;
        keep = std::min(keep, std::max(MaxGraphemeExtra, budget > used ? budget - used : 0));
    }
    for (int dy = 0; dy < params.scale; ++dy) {
        Row& r = row(y + dy);
        for (int dx = 0; dx < cols; ++dx) {
            r.cells[std::size_t(x + dx)].setMulticell(dx, dy);
        }
        // Every row of the block knows its text and parameters, so the part
        // still on screen draws when the top has scrolled away.
        if (!r.multicell()) {
            r.makeMulticell();
        }
        (*r.multicell())[std::uint16_t(x)] = params;
        if (!extra.empty()) {
            if (!r.graphemes())
                r.makeGraphemes();
            (*r.graphemes())[std::uint16_t(x)] = std::u32string(extra.substr(0, keep));
            r.cells[std::size_t(x)].setHasGrapheme(true);
        }
    }
}

void Screen::eraseMulticell(int y, int x, bool spaces)
{
    ++m_contentSerial;
    Row& start = row(y);
    const Cell c = start.cells[std::size_t(x)];
    if (!c.isMulticell()) {
        return;
    }
    const int left = x - c.multicellDx();
    const int top = y - c.multicellDy();
    int rows = 0;
    int cols = 0;
    if (const MulticellParams* p = multicellParams(start, x)) {
        rows = p->scale;
        cols = p->columns();
    } else {
        // The parameters are lost: measure the block by its cells, down from
        // its top row and right from its left column.
        int yy = std::max(top, 0);
        for (; yy < m_rowCount; ++yy) {
            const Cell& below = row(yy).at(left);
            if (!below.isMulticell() || below.multicellDx() != 0 || below.multicellDy() != yy - top) {
                break;
            }
        }
        rows = yy - top;
        while (left + cols < m_cols) {
            const Cell& next = start.at(left + cols);
            if (!next.isMulticell() || next.multicellDx() != cols || next.multicellDy() != c.multicellDy()) {
                break;
            }
            ++cols;
        }
        rows = std::max(rows, c.multicellDy() + 1);
    }
    for (int dy = 0; dy < rows; ++dy) {
        const int yy = top + dy;
        if (yy < 0 || yy >= m_rowCount) {
            continue;
        }
        Row& r = row(yy);
        for (int dx = 0; dx < cols && left + dx < m_cols; ++dx) {
            Cell& cell = r.cells[std::size_t(left + dx)];
            if (cell.isMulticell() && cell.multicellDx() == dx && cell.multicellDy() == dy) {
                clearCell(r, left + dx, StyleTable::DefaultId);
                if (spaces) {
                    r.cells[std::size_t(left + dx)].setCodepoint(U' ');
                }
            }
        }
        if (r.multicell()) {
            r.multicell()->erase(std::uint16_t(left));
        }
    }
}

void Screen::eraseMulticellAt(Row& r, int x)
{
    if (const int y = visibleIndexOf(r); y >= 0) {
        eraseMulticell(y, x);
        return;
    }
    eraseMulticellInRow(r, x);
}

void Screen::eraseMulticellInRow(Row& r, int x)
{
    // Only this row's part of the block: the rest is elsewhere, or gone.
    const Cell c = r.cells[std::size_t(x)];
    const int left = x - c.multicellDx();
    const MulticellParams* p = multicellParams(r, x);
    const int cols = p ? p->columns() : c.multicellDx() + 1;
    for (int dx = 0; dx < cols && left + dx < int(r.cells.size()); ++dx) {
        if (r.cells[std::size_t(left + dx)].isMulticell()) {
            clearCell(r, left + dx, StyleTable::DefaultId);
        }
    }
    if (r.multicell()) {
        r.multicell()->erase(std::uint16_t(left));
    }
}

void Screen::eraseMulticellsCrossing(int top, int bottom, int left, int right, int split)
{
    std::vector<std::pair<int, int>> doomed;
    for (int y = std::max(top, 0); y <= std::min(bottom, m_rowCount - 1); ++y) {
        const Row& r = row(y);
        if (!r.multicell()) {
            continue;
        }
        for (const auto& [col, params] : *r.multicell()) {
            const Cell& c = r.at(col);
            const int blockTop = y - c.multicellDy();
            const int blockBottom = blockTop + params.scale - 1;
            const int blockRight = col + params.columns() - 1;
            const bool inside = blockTop >= top && blockBottom <= bottom && col >= left && blockRight <= right;
            const bool touches = blockRight >= left && col <= right;
            const bool cut = blockTop < split && blockBottom >= split;
            if (touches && (!inside || cut)) {
                doomed.emplace_back(y, col);
            }
        }
    }
    for (const auto& [y, x] : doomed) {
        eraseMulticell(y, x);
    }
}

void Screen::flattenMulticells()
{
    for (Row& r : m_rows) {
        if (!r.multicell()) {
            continue;
        }
        for (std::size_t x = 0; x < r.cells.size(); ++x) {
            Cell& c = r.cells[x];
            if (!c.isMulticell()) {
                continue;
            }
            if (c.multicellDx() == 0 && c.multicellDy() == 0) {
                c.setCodepoint(c.codepoint()); // the text stays, as one plain cell
            } else {
                clearCell(r, int(x), StyleTable::DefaultId);
            }
        }
        r.dropMulticell();
    }
}

namespace {
void moveGrapheme(Row& row, int from, int to)
{
    if (!row.graphemes()) {
        return;
    }
    row.graphemes()->erase(std::uint16_t(to));
    auto node = row.graphemes()->extract(std::uint16_t(from));
    if (!node.empty()) {
        node.key() = std::uint16_t(to);
        row.graphemes()->insert(std::move(node));
    }
}
} // namespace

std::vector<std::uint16_t> Screen::settleMulticellsForShift(Row& row, int x, int right, int shift)
{
    std::vector<std::uint16_t> moved;
    if (!row.multicell()) {
        return moved;
    }
    // kitty's text sizing spec: a block of more than one row that reaches
    // x..right goes, and so does a one-row block that the shift splits: one
    // that x cuts, one past the right margin, one that the shift pushes out
    // (ICH) or that the deleted cells take a part of (DCH). The rest moves whole.
    std::vector<int> doomed;
    for (const auto& [left, params] : *row.multicell()) {
        const int end = left + params.columns() - 1;
        if (end < x || left > right)
            continue;
        const int to = left + shift;
        if (params.scale > 1 || left < x || end > right || to < x || to + params.columns() - 1 > right) {
            doomed.push_back(left);
        } else {
            moved.push_back(left);
        }
    }
    for (const int left : doomed) {
        if (row.cells[std::size_t(left)].isMulticell())
            eraseMulticellAt(row, left);
    }
    return moved;
}

void Screen::shiftMulticellKeys(Row& row, const std::vector<std::uint16_t>& moved, int shift)
{
    if (moved.empty() || !row.multicell()) {
        return;
    }
    // Take them all out first: a block can move onto another's old column.
    std::vector<std::pair<std::uint16_t, MulticellParams>> entries;
    entries.reserve(moved.size());
    for (const std::uint16_t left : moved) {
        if (auto node = row.multicell()->extract(left))
            entries.emplace_back(std::uint16_t(left + shift), node.mapped());
    }
    for (const auto& [left, params] : entries) {
        (*row.multicell())[left] = params;
    }
}

void Screen::insertCells(Row& row, int x, int right, int n, std::uint32_t fillStyleId)
{
    ++m_contentSerial;
    right = std::min(right, m_cols - 1);
    if (x > right || n <= 0) {
        return;
    }
    n = std::min(n, right - x + 1);
    const std::vector<std::uint16_t> moved = settleMulticellsForShift(row, x, right, n);
    // A glyph that starts at x moves whole; only one that x cuts in half breaks.
    if (row.cells[std::size_t(x)].isTail()) {
        breakWideAt(row, x, fillStyleId);
    }
    breakWideAt(row, right, fillStyleId);

    for (int i = right - n + 1; i <= right; ++i) {
        clearCell(row, i, StyleTable::DefaultId);
    }
    for (int i = right; i >= x + n; --i) {
        m_styles.release(row.cells[std::size_t(i)].styleId());
        row.cells[std::size_t(i)] = row.cells[std::size_t(i - n)];
        m_styles.retain(row.cells[std::size_t(i)].styleId());
        moveGrapheme(row, i - n, i);
    }
    for (int i = x; i < x + n; ++i) {
        Cell& c = row.cells[std::size_t(i)];
        m_styles.release(c.styleId());
        c = Cell{};
        c.setStyleId(fillStyleId);
        m_styles.retain(fillStyleId);
    }
    // A head shifted onto the margin lost its tail.
    if (row.cells[std::size_t(right)].width() == 2) {
        clearCell(row, right, fillStyleId);
    }
    shiftMulticellKeys(row, moved, n);
}

void Screen::deleteCells(Row& row, int x, int right, int n, std::uint32_t fillStyleId)
{
    ++m_contentSerial;
    right = std::min(right, m_cols - 1);
    if (x > right || n <= 0) {
        return;
    }
    n = std::min(n, right - x + 1);
    const std::vector<std::uint16_t> moved = settleMulticellsForShift(row, x, right, -n);
    breakWideAt(row, x, fillStyleId);
    // The first cell kept moves to x: a glyph starting there moves whole, and
    // only a tail (its head deleted) is left without a partner.
    if (x + n <= right && row.cells[std::size_t(x + n)].isTail()) {
        breakWideAt(row, x + n, fillStyleId);
    }
    // Past the margin only a tail matters: its head inside is about to move.
    if (right + 1 < m_cols && row.cells[std::size_t(right + 1)].isTail()) {
        breakWideAt(row, right + 1, fillStyleId);
    }

    for (int i = x; i < x + n; ++i) {
        clearCell(row, i, StyleTable::DefaultId);
    }
    for (int i = x; i + n <= right; ++i) {
        m_styles.release(row.cells[std::size_t(i)].styleId());
        row.cells[std::size_t(i)] = row.cells[std::size_t(i + n)];
        // A spacer head belongs in the last column only; moved, it is a blank.
        row.cells[std::size_t(i)].setSpacerHead(false);
        m_styles.retain(row.cells[std::size_t(i)].styleId());
        moveGrapheme(row, i + n, i);
    }
    for (int i = right - n + 1; i <= right; ++i) {
        Cell& c = row.cells[std::size_t(i)];
        if (c.hasGrapheme() && row.graphemes()) {
            row.graphemes()->erase(std::uint16_t(i));
        }
        m_styles.release(c.styleId());
        c = Cell{};
        c.setStyleId(fillStyleId);
        m_styles.retain(fillStyleId);
    }
    shiftMulticellKeys(row, moved, -n);
}

void Screen::copyRowSpan(Row& dst, const Row& src, int left, int right)
{
    breakWideAt(dst, left, StyleTable::DefaultId);
    breakWideAt(dst, right, StyleTable::DefaultId);
    for (int x = left; x <= right; ++x) {
        Cell& d = dst.cells[std::size_t(x)];
        if (d.hasGrapheme() && dst.graphemes()) {
            dst.graphemes()->erase(std::uint16_t(x));
        }
        m_styles.release(d.styleId());
        d = src.cells[std::size_t(x)];
        // A spacer head marks this row's own wrap; the copy keeps no such mark.
        d.setSpacerHead(false);
        m_styles.retain(d.styleId());
        if (d.hasGrapheme()) {
            const std::u32string_view extra = graphemeExtra(src, x);
            if (!dst.graphemes()) {
                dst.makeGraphemes();
            }
            (*dst.graphemes())[std::uint16_t(x)] = std::u32string(extra);
        }
    }
    if (dst.multicell()) {
        std::erase_if(*dst.multicell(), [left, right](const auto& kv) {
            return kv.first >= left && kv.first <= right;
        });
    }
    if (src.multicell()) {
        for (const auto& [col, params] : *src.multicell()) {
            if (col >= left && col <= right) {
                if (!dst.multicell()) {
                    dst.makeMulticell();
                }
                (*dst.multicell())[col] = params;
            }
        }
    }
    if (dst.cells[std::size_t(left)].isTail()) {
        clearCell(dst, left, StyleTable::DefaultId);
    }
    if (dst.cells[std::size_t(right)].width() == 2 && right + 1 <= m_cols - 1
        && !dst.cells[std::size_t(right + 1)].isTail()) {
        clearCell(dst, right, StyleTable::DefaultId);
    }
}

std::uint64_t Screen::contentHash(const Row& row) noexcept
{
    if ((row.graphemes() && !row.graphemes()->empty()) || (row.multicell() && !row.multicell()->empty()))
        return 0;
    static_assert(std::has_unique_object_representations_v<Cell>, "the hash reads the bytes of each cell");
    const std::uint64_t seed = (row.wrapped ? 1u : 0u) | (row.promptStart ? 2u : 0u)
        | (std::uint64_t(row.lineSize) << 2) | (row.hasText() ? 16u : 0u) | (row.rich ? 32u : 0u)
        | (std::uint64_t(row.size()) << 8);
    const std::uint64_t h = row.hasText()
        ? XXH3_64bits_withSeed(row.text.get(), row.rich ? RichText::size(row.text.get()) : row.textSize, seed)
        : XXH3_64bits_withSeed(row.cells.data(), row.cells.size() * sizeof(Cell), seed);
    return h | 1;
}

void Screen::compact(Row& row)
{
    if (row.hasText()) {
        row.plain = row.plain || !row.rich;
        return;
    }
    std::size_t keep = keptCells(row);
    if (fitsText(row, row.cells.data(), keep)) {
        toText(row, keep);
        return;
    }
    if (!toRichText(row, keep).empty() || keep == 0)
        return;
    if (keep < row.cells.size()) {
        row.cells.resize(keep);
        row.cells.shrink_to_fit();
    }
    row.plain = hasOnlyDefaultStyle(row);
}

void Screen::compactLater(std::size_t index)
{
    Row& row = m_rows[index];
    if (row.hasText()) {
        row.plain = row.plain || !row.rich;
        return;
    }
    std::size_t keep = keptCells(row);
    if (fitsText(row, row.cells.data(), keep)) {
        toText(row, keep);
        return;
    }
    if (keep < row.cells.size()) {
        row.cells.resize(keep);
        row.cells.shrink_to_fit();
    }
    row.plain = hasOnlyDefaultStyle(row);
    if (keep > 0 && !(row.multicell() && !row.multicell()->empty()))
        m_packPending.push_back(m_rowsDropped + m_absent + index);
}

std::vector<Cell> Screen::retireTopRow()
{
    Row& row = m_rows[storedHistory()];
    if (row.hasText()) {
        row.plain = row.plain || !row.rich;
        return {};
    }
    std::size_t keep = keptCells(row);
    // The full-width buffer goes back to the caller, for the new bottom row.
    if (fitsText(row, row.cells.data(), keep))
        return toText(row, keep);
    // The blanks after keep have the default style: only the kept cells count.
    bool plain = true;
    for (std::size_t x = 0; x < keep; ++x) {
        plain &= row.cells[x].styleId() == StyleTable::DefaultId;
    }
    row.plain = plain;
    // The packer makes rich text of the kept cells, not this thread. Until
    // then the row keeps its full-width buffer, which then serves a new
    // bottom row (m_spareCells): no copy and no allocation for each row. A
    // row of sized blocks keeps its cells, as rich text cannot hold them.
    if (keep > 0 && !(row.multicell() && !row.multicell()->empty())) {
        row.cells.resize(keep);
        m_packPending.push_back(m_rowsDropped + m_absent + storedHistory());
        std::vector<Cell> spare;
        if (!m_spareCells.empty()) {
            spare = std::move(m_spareCells.back());
            m_spareCells.pop_back();
        }
        return spare;
    }
    std::vector<Cell> spare;
    if (keep < row.cells.size()) {
        std::vector<Cell> kept(row.cells.begin(), row.cells.begin() + std::ptrdiff_t(keep));
        spare = std::exchange(row.cells, std::move(kept));
    }
    return spare;
}

void Screen::packRetiredRows()
{
    if (m_packBusy && m_packJob->done())
        adoptPacked();
    if (m_packPending.size() >= PackBatchRows)
        submitPacking();
}

void Screen::adoptPacked()
{
    m_packBusy = false;
    detail::PackJob* const job = m_packJob.get();
    const std::uint64_t base = m_rowsDropped + m_absent;
    // All texts of the job in one block: no allocation for each row here,
    // and no free for each row when the history drops it.
    RichText::TextBlock block(job->packed, job->offsets.empty() ? 0 : job->offsets[job->packed]);
    for (std::size_t i = 0; i < job->packed; ++i) {
        const std::uint64_t id = job->ids[i];
        if (id < base || id - base >= storedHistory())
            continue;
        Row& row = m_rows[std::size_t(id - base)];
        const std::size_t bytes = job->offsets[i + 1] - job->offsets[i];
        // The row has the cells that the packer read, unless a change that
        // waited for the job (settlePacking()) gave its place another row.
        if (bytes == 0 || row.hasText() || row.cells.data() != job->cells[i] || row.cells.size() != job->counts[i])
            continue;
        row.text = block.add(job->bytes.data() + job->offsets[i], bytes);
        row.textSize = job->counts[i];
        row.rich = true;
        row.plain = job->plain[i];
        // The buffer serves a new bottom row, or goes. A new vector frees it:
        // "= {}" would keep it.
        if (row.cells.capacity() == std::size_t(m_cols) && m_spareCells.size() < MaxSpareCells)
            m_spareCells.push_back(std::exchange(row.cells, std::vector<Cell>()));
        else
            row.cells = std::vector<Cell>();
    }
    // A cancelled job: the rows that it did not pack wait again.
    if (job->packed < job->ids.size())
        m_packPending.insert(m_packPending.begin(), job->ids.begin() + std::ptrdiff_t(job->packed), job->ids.end());
}

void Screen::submitPacking()
{
    if (m_packBusy || m_packPending.empty())
        return;
    // Rows that came back to the screen and went into the history again
    // wait twice.
    if (std::adjacent_find(m_packPending.begin(), m_packPending.end(), std::greater_equal<>()) != m_packPending.end()) {
        std::sort(m_packPending.begin(), m_packPending.end());
        m_packPending.erase(std::unique(m_packPending.begin(), m_packPending.end()), m_packPending.end());
    }
    // One job for each screen, which keeps its memory: neither thread
    // allocates for a batch. A batch that each thread allocated and the
    // other freed slowed the parse by about a tenth: both worked on the heap
    // of the thread that parses.
    if (!m_packJob)
        m_packJob = std::make_shared<detail::PackJob>();
    detail::PackJob* const job = m_packJob.get();
    job->ids.clear();
    job->cells.clear();
    job->counts.clear();
    job->bytes.clear();
    job->offsets.clear();
    job->plain.clear();
    job->packed = 0;
    job->cancelled.store(false, std::memory_order_relaxed);
    const std::uint64_t base = m_rowsDropped + m_absent;
    for (const std::uint64_t id : m_packPending) {
        // Only rows that are still history rows of cells: the others left
        // the history, came back to the screen, or have text already.
        if (id < base || id - base >= storedHistory())
            continue;
        const Row& row = m_rows[std::size_t(id - base)];
        if (row.hasText() || row.cells.empty() || (row.multicell() && !row.multicell()->empty()))
            continue;
        job->ids.push_back(id);
        job->cells.push_back(row.cells.data());
        job->counts.push_back(std::uint16_t(row.cells.size()));
    }
    m_packPending.clear();
    if (job->ids.empty())
        return;
    m_packFirst = job->ids.front();
    m_packBusy = true;
    // Its rows first: the packer takes only a queued job.
    job->state.store(detail::PackJob::Queued, std::memory_order_release);
    if (!m_packer)
        m_packer = detail::HistoryPacker::shared();
    m_packer->submit(m_packJob);
}

void Screen::settlePacking(bool cancel)
{
    if (!m_packBusy)
        return;
    if (m_packJob->claim()) {
        // The packer did not start it: this thread packs the rows, or none.
        if (cancel) {
            m_packJob->packed = 0;
            m_packJob->state.store(detail::PackJob::Done, std::memory_order_release);
        } else {
            m_packJob->run();
        }
    } else {
        if (cancel)
            m_packJob->cancelled.store(true, std::memory_order_relaxed);
        m_packJob->wait();
    }
    adoptPacked();
}

void Screen::flushPacking()
{
    if (m_packBusy && m_packJob->done())
        adoptPacked();
    submitPacking();
    // Nothing more to pack: the spare buffers of an output that ended go.
    if (!m_packBusy && m_packPending.empty())
        m_spareCells = std::vector<std::vector<Cell>>();
}

void Screen::finishPacking()
{
    settlePacking(false);
    submitPacking();
    settlePacking(false);
}

std::size_t Screen::rowsToPack() const noexcept
{
    return m_packPending.size() + (m_packBusy ? m_packJob->ids.size() : 0);
}

void Screen::expand(Row& row)
{
    row.plain = false; // a screen row takes any style
    if (row.hasText()) {
        std::vector<Cell> cells;
        cells.reserve(std::size_t(m_cols)); // exactly; growth would overallocate
        row.copyCells(cells);
        row.text.reset();
        row.textSize = 0;
        row.rich = false;
        row.cells = std::move(cells);
    }
    if (row.cells.size() < std::size_t(m_cols)) {
        row.cells.reserve(std::size_t(m_cols)); // exactly; growth would overallocate
        row.cells.resize(std::size_t(m_cols));
    }
}

std::size_t Screen::historyCells() const noexcept
{
    std::size_t n = 0;
    for (std::size_t i = 0; i < storedHistory(); ++i) {
        n += std::size_t(m_rows[i].size());
    }
    return n;
}

bool Screen::rowPresent(std::size_t index) const noexcept
{
    if (index >= m_absent)
        return true;
    const std::uint64_t id = m_rowsDropped + index;
    return std::any_of(m_pages.begin(), m_pages.end(), [id](const Page& page) {
        return id >= page.first && id - page.first < page.rows.size();
    });
}

const Row& Screen::absentRow(std::size_t index) const noexcept
{
    static const Row blank = [] {
        Row row;
        row.plain = true;
        return row;
    }();
    const std::uint64_t id = m_rowsDropped + index;
    for (const Page& page : m_pages) {
        if (id >= page.first && id - page.first < page.rows.size())
            return page.rows[std::size_t(id - page.first)];
    }
    return blank;
}

void Screen::makeAbsent(std::size_t stored)
{
    if (storedHistory() > stored)
        settlePackingBelow(m_rowsDropped + m_absent + (storedHistory() - stored));
    while (storedHistory() > stored) {
        releaseRow(m_rows.front());
        m_rows.pop_front();
        ++m_absent;
    }
}

void Screen::dropOldest(std::size_t n)
{
    if (n == 0)
        return;
    // The absent rows go first, then the oldest stored ones.
    settlePackingBelow(m_rowsDropped + n);
    const std::size_t absent = std::min(n, m_absent);
    m_absent -= absent;
    m_rowsDropped += absent;
    for (std::size_t i = absent; i < n && storedHistory() > 0; ++i) {
        releaseRow(m_rows.front());
        m_rows.pop_front();
        ++m_rowsDropped;
    }
    dropPages(false);
}

void Screen::addPage(std::uint64_t first, std::vector<Row> rows)
{
    // Only the rows that are absent: the others the screen holds, or are gone.
    const std::uint64_t absentEnd = m_rowsDropped + m_absent;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const std::uint64_t id = first + i;
        if (id < m_rowsDropped || id >= absentEnd) {
            releaseRow(rows[i]);
            rows[i] = Row();
        }
    }
    // A page that it overlaps is older: it goes.
    const std::uint64_t end = first + rows.size();
    std::erase_if(m_pages, [&](Page& page) {
        const bool overlaps = page.first < end && first < page.first + page.rows.size();
        if (overlaps) {
            for (Row& row : page.rows)
                releaseRow(row);
        }
        return overlaps;
    });
    m_pages.push_back(Page{first, std::move(rows)});
    if (m_pages.size() > MaxPages) {
        // The pages near the view stay: those that it shows or is about to
        // show (Screen::NearRows). Of the others, the page that came first
        // goes: a reader that streams pages through the screen, such as a
        // search, keeps the pages that it has not read yet. Only when every
        // page is near does the farthest go.
        const std::uint64_t top = m_rowsDropped + viewportTop();
        const std::uint64_t near = nearRows() + std::uint64_t(m_rowCount);
        const auto distance = [top](const Page& page) {
            const std::uint64_t last = page.first + page.rows.size();
            return page.first > top ? page.first - top : last < top ? top - last : 0;
        };
        auto gone = std::find_if(m_pages.begin(), m_pages.end(), [&](const Page& page) {
            return distance(page) > near;
        });
        if (gone == m_pages.end()) {
            gone = std::max_element(m_pages.begin(), m_pages.end(), [&](const Page& a, const Page& b) {
                return distance(a) < distance(b);
            });
        }
        for (Row& row : gone->rows)
            releaseRow(row);
        m_pages.erase(gone);
    }
    dropPages(false);
}

bool Screen::rowsPresent(std::size_t first, std::size_t last) const noexcept
{
    if (first >= m_absent || first > last)
        return true;
    last = std::min(last, m_absent - 1);
    // More rows than the pages can hold: some are blank.
    if (last - first >= MaxPages * PageRows)
        return false;
    for (std::size_t index = first; index <= last; ++index) {
        if (!rowPresent(index))
            return false;
    }
    return true;
}

void Screen::forgetAbsentRows()
{
    if (m_absent == 0)
        return;
    dropOldest(m_absent);
    m_viewportOffset = std::min(m_viewportOffset, historySize());
    ++m_contentSerial;
}

void Screen::dropPages(bool all)
{
    const std::uint64_t absentEnd = m_rowsDropped + m_absent;
    std::erase_if(m_pages, [&](Page& page) {
        const bool gone = all || page.first + page.rows.size() <= m_rowsDropped || page.first >= absentEnd;
        if (gone) {
            for (Row& row : page.rows)
                releaseRow(row);
        }
        return gone;
    });
}

void Screen::releaseRow(Row& row) noexcept
{
    if (row.plain) {
        return;
    }
    if (row.rich) {
        RichText::forEachStyleRun(row.text.get(), [this](std::uint32_t id, std::uint32_t cells) {
            m_styles.release(id, cells);
        });
        return;
    }
    for (const Cell& c : row.cells) {
        m_styles.release(c.styleId());
    }
}

// --- scrolling -------------------------------------------------------------

bool Screen::scrollUp(const Region& r, int n, std::uint32_t fillStyleId, bool intoHistory)
{
    ++m_contentSerial;
    const int height = r.bottom - r.top + 1;
    n = std::clamp(n, 0, height);
    if (n == 0) {
        return false;
    }
    const bool fullWidth = r.left == 0 && r.right == m_cols - 1;

    if (intoHistory && fullWidth && r.top == 0 && r.bottom == m_rowCount - 1 && m_maxScrollback > 0) {
        for (int k = 0; k < n; ++k) {
            // The top row of the screen is history now. It keeps only its
            // text, and the full-width buffer it gives up, if any, serves
            // the new bottom row: one allocation for each line, not two.
            std::vector<Cell> spare = retireTopRow();
            if (historySize() >= m_maxScrollback)
                dropOldest(1);
            Row& fresh = m_rows.emplace_back();
            if (spare.capacity() == std::size_t(m_cols)) {
                spare.assign(std::size_t(m_cols), Cell{});
                fresh.cells = std::move(spare);
            } else {
                fresh.cells.assign(std::size_t(m_cols), Cell{});
            }
            if (fillStyleId != StyleTable::DefaultId) {
                for (Cell& c : fresh.cells) {
                    c.setStyleId(fillStyleId);
                    m_styles.retain(fillStyleId);
                }
            }
        }
        if (m_viewportOffset > 0) {
            m_viewportOffset += std::size_t(n);
        }
        trimHistory();
        packRetiredRows();
        return false;
    }

    if (fullWidth && r.top == 0 && r.bottom == m_rowCount - 1 && historySize() == 0) {
        // The whole screen with no history (the alternate screen): the top
        // rows leave and come back cleared at the bottom, rather than every
        // row moving up one. Nothing can cross the screen's own edges, and
        // the row ids stay with their content, so images scroll with it.
        for (int k = 0; k < n; ++k) {
            // Blocks leave with the row like rows that go into history: the
            // part below stays. Erased here, at the top, the row cannot reach
            // into the rows it lands next to at the bottom.
            Row& leaving = m_rows.front();
            if (leaving.multicell()) {
                for (int x = 0; x < m_cols; ++x) {
                    if (leaving.cells[std::size_t(x)].isMulticell()) {
                        eraseMulticellInRow(leaving, x);
                    }
                }
            }
            m_rows.push_back(std::move(m_rows.front()));
            m_rows.pop_front();
            ++m_rowsDropped;
            eraseRow(m_rows.back(), fillStyleId);
        }
        return false;
    }

    // Blocks the region boundary cuts cannot move with it, and neither can
    // those the scroll splits between the rows leaving and the rows staying:
    // a part left behind would point outside the region.
    eraseMulticellsCrossing(r.top, r.bottom, r.left, r.right, r.top + n);
    if (fullWidth) {
        auto first = m_rows.begin() + std::ptrdiff_t(storedHistory()) + r.top;
        std::rotate(first, first + n, first + height);
        for (int y = r.bottom - n + 1; y <= r.bottom; ++y) {
            eraseRow(row(y), fillStyleId);
        }
        return true;
    }

    for (int y = r.top; y + n <= r.bottom; ++y) {
        copyRowSpan(row(y), row(y + n), r.left, r.right);
    }
    for (int y = r.bottom - n + 1; y <= r.bottom; ++y) {
        clearVacatedSpan(row(y), r.left, r.right, fillStyleId);
    }
    return true;
}

int Screen::unscroll(int n)
{
    // Only rows that the screen holds come back: never an absent one.
    const int k = int(std::min<std::size_t>(std::size_t(std::clamp(n, 0, m_rowCount)), storedHistory()));
    if (k == 0) {
        return 0;
    }
    // The rows that come back take cells of their own again.
    settlePacking(true);
    ++m_contentSerial;
    for (int i = 0; i < k; ++i) {
        releaseRow(m_rows.back());
        m_rows.pop_back();
    }
    for (int y = 0; y < k; ++y) {
        expand(row(y)); // history rows return to the screen
    }
    // A block across the cut lost its lower rows: it now reaches past the
    // last row of the screen, and goes. Erased after the history rows came
    // back, it takes its top rows that were in the history too. A block
    // whose top is still in the history keeps those rows there, as a scroll
    // into the history leaves it.
    eraseMulticellsCrossing(std::numeric_limits<int>::min(), m_rowCount - 1, 0, m_cols - 1, m_rowCount);
    ++m_historyRewinds;
    // A view scrolled back stays on its rows, as kitty's does.
    m_viewportOffset = m_viewportOffset > std::size_t(k) ? m_viewportOffset - std::size_t(k) : 0;
    return k;
}

bool Screen::scrollDown(const Region& r, int n, std::uint32_t fillStyleId)
{
    ++m_contentSerial;
    const int height = r.bottom - r.top + 1;
    n = std::clamp(n, 0, height);
    if (n == 0) {
        return false;
    }
    const bool fullWidth = r.left == 0 && r.right == m_cols - 1;

    eraseMulticellsCrossing(r.top, r.bottom, r.left, r.right, r.bottom - n + 1);
    if (fullWidth) {
        auto first = m_rows.begin() + std::ptrdiff_t(storedHistory()) + r.top;
        std::rotate(first, first + (height - n), first + height);
        for (int y = r.top; y < r.top + n; ++y) {
            eraseRow(row(y), fillStyleId);
        }
        return true;
    }

    for (int y = r.bottom; y - n >= r.top; --y) {
        copyRowSpan(row(y), row(y - n), r.left, r.right);
    }
    for (int y = r.top; y < r.top + n; ++y) {
        clearVacatedSpan(row(y), r.left, r.right, fillStyleId);
    }
    return true;
}

void Screen::clearVacatedSpan(Row& row, int left, int right, std::uint32_t fillStyleId)
{
    // eraseMulticellsCrossing() took the blocks that a margin cut: every
    // block cell left in the span is a copy of one that moved, or the
    // remnant of a block that left, whose other rows the copy overwrote.
    // Erased as a block, it would take the parameters of the block from the
    // rows that hold one now.
    if (row.multicell()) {
        std::erase_if(*row.multicell(), [left, right](const auto& kv) {
            return kv.first >= left && kv.first <= right;
        });
        for (int x = left; x <= right; ++x) {
            Cell& c = row.cells[std::size_t(x)];
            if (!c.isMulticell())
                continue;
            if (c.hasGrapheme() && row.graphemes())
                row.graphemes()->erase(std::uint16_t(x));
            m_styles.release(c.styleId());
            c = Cell{};
        }
    }
    eraseCells(row, left, right + 1, fillStyleId);
}

void Screen::trimHistory()
{
    if (historySize() > m_maxScrollback)
        ++m_contentSerial; // the text of the whole history loses its first rows
    if (historySize() > m_maxScrollback)
        dropOldest(historySize() - m_maxScrollback);
    m_viewportOffset = std::min(m_viewportOffset, historySize());
}

void Screen::clearHistory()
{
    settlePacking(true);
    m_packPending.clear();
    if (historySize() > 0)
        ++m_contentSerial;
    m_rowsDropped += m_absent;
    m_absent = 0;
    dropPages(true);
    while (historySize() > 0) {
        releaseRow(m_rows.front());
        m_rows.pop_front();
        ++m_rowsDropped;
    }
    m_viewportOffset = 0;
}

void Screen::setMaxScrollback(std::size_t rows)
{
    m_maxScrollback = rows;
    trimHistory();
}

void Screen::scrollViewport(long delta) noexcept
{
    const long next = long(m_viewportOffset) + delta;
    m_viewportOffset = std::size_t(std::clamp(next, 0L, long(historySize())));
}

// --- resize ----------------------------------------------------------------

void Screen::resize(int cols, int rows, bool reflow, std::optional<std::size_t> promptStart,
                    std::vector<std::size_t>* trackedRows, std::vector<int>* trackedColumns)
{
    cols = std::clamp(cols, 2, MaxColumns);
    rows = std::clamp(rows, 1, int(MaxCells) / cols);
    if (trackedColumns && (!trackedRows || trackedColumns->size() != trackedRows->size()))
        trackedColumns = nullptr;
    if (cols == m_cols && rows == m_rowCount) {
        return;
    }
    // Every row can move or change. The rows that the packer did not pack
    // wait again: the reflow below gives them to it.
    settlePacking(true);
    m_spareCells = std::vector<std::vector<Cell>>(); // of the old width
    ++m_contentSerial;
    if (m_absent > 0) {
        // A replica resizes after it cleared its history, unless its session
        // went: it then has no writer to fetch absent rows from, and keeps
        // the rows that it holds. Things on an absent row go with it.
        const std::size_t absent = m_absent;
        dropOldest(absent);
        m_viewportOffset = std::min(m_viewportOffset, historySize());
        if (trackedRows) {
            for (std::size_t& t : *trackedRows)
                t = (t == TrackedRowGone || t < absent) ? TrackedRowGone : t - absent;
        }
    }
    if (cols != m_cols) {
        // Only a width change can move content between rows. A height change
        // keeps every stable id on its row, so selections and searches stay.
        ++m_layoutEpoch;
    }
    if (reflow && cols != m_cols) {
        // Reflow moves cells between rows: a row is plain again only where
        // it is compacted afterwards.
        for (Row& row : m_rows) {
            row.plain = false;
        }
        // The saved cursor and the top of a scrolled-back viewport follow
        // their cells like the caller's positions; they go last in the list.
        std::vector<std::size_t> rowsTracked = trackedRows ? *trackedRows : std::vector<std::size_t>{};
        std::vector<int> columnsTracked = trackedColumns ? *trackedColumns : std::vector<int>(rowsTracked.size(), 0);
        const std::size_t own = rowsTracked.size();
        rowsTracked.push_back(hasSavedCursor ? historySize() + std::size_t(std::clamp(savedCursor.y, 0, m_rowCount - 1))
                                             : TrackedRowGone);
        // A pending wrap sits after the last character, not on it.
        columnsTracked.push_back(std::clamp(savedCursor.x, 0, m_cols - 1) + (savedCursor.pendingWrap ? 1 : 0));
        rowsTracked.push_back(m_viewportOffset > 0 ? viewportTop() : TrackedRowGone);
        columnsTracked.push_back(0);

        flattenMulticells(); // blocks cannot reflow; their text can
        resizeReflow(cols, rows, promptStart, &rowsTracked, &columnsTracked);

        if (const std::size_t top = rowsTracked[own + 1]; top != TrackedRowGone) {
            m_viewportOffset = top < historySize() ? historySize() - top : 0;
        }
        if (const std::size_t saved = rowsTracked[own]; saved != TrackedRowGone) {
            savedCursor.y = saved < historySize() ? 0 : int(saved - historySize());
            const int col = columnsTracked[own];
            savedCursor.pendingWrap = savedCursor.pendingWrap && col >= cols;
            savedCursor.x = std::min(col, cols - 1);
        } else {
            savedCursor.pendingWrap = false;
        }
        if (trackedRows) {
            rowsTracked.resize(own);
            *trackedRows = std::move(rowsTracked);
        }
        if (trackedColumns) {
            columnsTracked.resize(own);
            *trackedColumns = std::move(columnsTracked);
        }
    } else {
        resizeNoReflow(cols, rows, trackedRows, trackedColumns);
    }
    cursor.x = std::clamp(cursor.x, 0, m_cols - 1);
    cursor.y = std::clamp(cursor.y, 0, m_rowCount - 1);
    savedCursor.x = std::clamp(savedCursor.x, 0, m_cols - 1);
    savedCursor.y = std::clamp(savedCursor.y, 0, m_rowCount - 1);
}

void Screen::truncateRow(Row& row, int cols)
{
    if (row.rich) {
        // As a row of cells, which then keeps its text again.
        if (row.textSize <= cols)
            return;
        std::vector<Cell> cells;
        row.copyCells(cells);
        row.text.reset();
        row.textSize = 0;
        row.rich = false;
        row.cells = std::move(cells);
        truncateRow(row, cols);
        compact(row);
        return;
    }
    if (row.hasText()) {
        // Plain cells: nothing to release, and no wide character to cut.
        if (row.textSize > cols) {
            auto text = RichText::allocate(std::size_t(cols));
            std::copy_n(row.text.get(), cols, text.get());
            row.text = std::move(text);
            row.textSize = std::uint16_t(cols);
        }
        return;
    }
    if (row.cells.size() <= std::size_t(cols)) {
        return;
    }
    for (std::size_t x = std::size_t(cols); x < row.cells.size(); ++x) {
        clearCell(row, int(x), StyleTable::DefaultId);
    }
    row.cells.resize(std::size_t(cols));
    if (row.cells.back().width() == 2) {
        // The wide glyph's tail was clipped; discard its head and grapheme too.
        clearCell(row, cols - 1, StyleTable::DefaultId);
    }
}

void Screen::resizeNoReflow(int cols, int rows, std::vector<std::size_t>* tracked, std::vector<int>* trackedColumns)
{
    const std::uint64_t droppedBefore = m_rowsDropped;
    if (cols != m_cols) {
        // The cursor keeps its column; a wrap pending at the old edge is not
        // at the new one.
        cursor.pendingWrap = false;
        savedCursor.pendingWrap = false;
    }
    if (cols < m_cols) {
        // Blocks the new width would cut are erased.
        std::vector<std::pair<int, int>> doomed;
        for (int y = 0; y < m_rowCount; ++y) {
            const Row& r = row(y);
            if (r.multicell()) {
                for (const auto& [col, params] : *r.multicell()) {
                    if (col + params.columns() > cols) {
                        doomed.emplace_back(y, col);
                    }
                }
            }
        }
        for (const auto& [y, x] : doomed) {
            eraseMulticell(y, x);
        }
    }
    if (cols != m_cols) {
        const std::size_t history = historySize();
        for (std::size_t i = 0; i < m_rows.size(); ++i) {
            Row& r = m_rows[i];
            truncateRow(r, cols);
            // A spacer head marks the last column only: wider, it is a blank.
            if (cols > m_cols && r.cells.size() >= std::size_t(m_cols)) {
                r.cells[std::size_t(m_cols - 1)].setSpacerHead(false);
            }
            if (i >= history) {
                r.cells.resize(std::size_t(cols)); // the active area is always full width
            }
        }
        m_cols = cols;
    }

    if (rows < m_rowCount) {
        int excess = m_rowCount - rows;
        // Drop blank rows below the cursor first. Then push rows into history
        // only as far as the cursor's row needs to stay on the screen, and
        // drop the rest from the bottom, as reflow does: the cursor stays on
        // its own line.
        while (excess > 0 && m_rowCount - 1 > cursor.y && rowIsBlank(m_rows.back())) {
            m_rows.pop_back();
            --m_rowCount;
            --excess;
        }
        const int intoHistory = std::clamp(cursor.y + 1 - rows, 0, excess);
        for (int k = intoHistory; k < excess; ++k) {
            releaseRow(m_rows.back());
            m_rows.pop_back();
            --m_rowCount;
        }
        for (int k = 0; k < intoHistory; ++k) {
            compactLater(storedHistory() + std::size_t(k)); // top rows become history
        }
        submitPacking();
        m_rowCount -= intoHistory;
        cursor.y -= intoHistory;
        savedCursor.y -= intoHistory;
    } else if (rows > m_rowCount) {
        const int grow = rows - m_rowCount;
        const int pulled = int(std::min<std::size_t>(std::size_t(grow), historySize()));
        for (int k = 1; k <= pulled; ++k) {
            expand(m_rows[historySize() - std::size_t(k)]); // history rows return to the screen
        }
        if (pulled > 0)
            ++m_historyRewinds;
        m_rowCount += pulled;
        cursor.y += pulled;
        savedCursor.y += pulled;
        while (m_rowCount < rows) {
            m_rows.emplace_back(m_cols);
            ++m_rowCount;
        }
    }
    trimHistory();
    if (trackedColumns)
        for (auto& col : *trackedColumns)
            col = std::clamp(col, 0, cols);
    if (tracked) {
        const std::size_t dropped = std::size_t(m_rowsDropped - droppedBefore);
        for (std::size_t& t : *tracked) {
            t = (t == TrackedRowGone || t < dropped || t - dropped >= m_rows.size()) ? TrackedRowGone : t - dropped;
        }
    }
}

void Screen::resizeReflow(int cols, int rows, std::optional<std::size_t> promptStart, std::vector<std::size_t>* tracked,
                          std::vector<int>* trackedColumns)
{
    const std::size_t cursorAbs = historySize() + std::size_t(cursor.y);
    // Reflow output above a redrawable prompt, preserving the prompt's row
    // count and cells. Shells may repaint only differences after SIGWINCH;
    // blanking their cached content makes an unchanged prompt disappear.
    const bool keepPrompt = promptStart && *promptStart <= cursorAbs;
    const std::size_t reflowEnd = keepPrompt ? *promptStart : m_rows.size();
    const std::size_t promptRows = keepPrompt ? cursorAbs - *promptStart + 1 : 0;
    const bool trackCursor = !keepPrompt;
    // A pending wrap puts the cursor after the last character printed: it
    // follows that position, and is pending again if the position lands
    // right after a full row.
    const bool wasPending = cursor.pendingWrap && trackCursor;
    bool cursorAtEdge = false;

    // Tracked rows are remembered as a cell offset within their logical line
    // and mapped back to rows while rewrapping. Rows of a kept prompt keep
    // their row offset.
    std::vector<std::size_t> trackedNew(tracked ? tracked->size() : 0, TrackedRowGone);
    std::vector<int> mappedColumns(trackedNew.size(), 0);
    std::vector<std::pair<std::size_t, std::size_t>> trackedOrder; // (abs row, index)
    std::vector<std::pair<std::size_t, std::size_t>> trackedInPrompt; // (prompt row, index)
    if (tracked) {
        for (std::size_t k = 0; k < tracked->size(); ++k) {
            const std::size_t t = (*tracked)[k];
            if (t == TrackedRowGone || t >= m_rows.size()) {
                continue;
            }
            if (t >= reflowEnd) {
                trackedInPrompt.emplace_back(t - reflowEnd, k);
            } else {
                trackedOrder.emplace_back(t, k);
            }
        }
        std::sort(trackedOrder.begin(), trackedOrder.end());
    }
    std::size_t trackedNext = 0;
    // Spacer heads are not cells of the line.
    auto trackedOffset = [&](const Row& r, std::size_t index, std::size_t lineCells) {
        const int col = trackedColumns ? std::clamp((*trackedColumns)[index], 0, m_cols) : 0;
        std::size_t offset = lineCells;
        for (int x = 0; x < col; ++x)
            if (!r.at(x).isSpacerHead())
                ++offset;
        return offset;
    };

    for (std::size_t i = reflowEnd + promptRows; i < m_rows.size(); ++i) {
        releaseRow(m_rows[i]);
    }

    // Rewrap one logical line at a time, straight from the old rows into the
    // new ones. A line's cells are the cells of its rows without spacer heads
    // and without the blank cells that end the line. Cells keep their style
    // references, and graphemes move with their cells. The old rows of a
    // line are freed as soon as the line is rewrapped.
    std::deque<Row> out;
    std::size_t cursorRow = 0;
    int cursorCol = 0;
    // Rows that store cells. Those that end in history become text there.
    std::vector<std::size_t> loose;
    // The row being written. A finished row does not store the unwritten
    // cells after its content; active rows expand again below.
    std::vector<Cell> pending(static_cast<std::size_t>(cols));
    auto finishRow = [&] {
        std::size_t n = pending.size();
        while (n > 0 && pending[n - 1] == Cell{}) {
            --n;
        }
        Row& row = out.back();
        if (fitsText(row, pending.data(), std::size_t(n))) {
            // As compact() keeps it in history. A row that ends on the
            // screen gets its cells back below (expand()).
            setText(row, pending.data(), std::size_t(n));
        } else {
            loose.push_back(out.size() - 1);
            row.cells.assign(pending.begin(), pending.begin() + std::ptrdiff_t(n));
        }
        std::fill(pending.begin(), pending.begin() + std::ptrdiff_t(n), Cell{});
    };
    std::vector<std::pair<std::size_t, std::size_t>> marks; // (cell offset, index) in the line
    std::vector<Cell> textCells; // the cells of a text row
    std::size_t i = 0;
    while (i < reflowEnd) {
        Row& first = m_rows[i];
        // A compact hard line that still fits needs no cell reconstruction.
        // Its row moves with its allocation and side tables.
        if (i < historySize() && !first.wrapped && first.size() <= cols && first.lineSize == LineSize::Single) {
            for (; trackedNext < trackedOrder.size() && trackedOrder[trackedNext].first == i; ++trackedNext) {
                const auto index = trackedOrder[trackedNext].second;
                trackedNew[index] = out.size();
                mappedColumns[index] = int(std::min(std::size_t(cols), trackedOffset(first, index, 0)));
            }
            loose.push_back(out.size());
            out.push_back(std::move(first));
            ++i;
            continue;
        }

        const std::size_t lineStart = out.size();
        out.emplace_back();
        bool linePrompt = false;
        // DEC double width or height: kept when the line is one row that
        // still fits at half the new width; otherwise it becomes single size.
        const LineSize lineSize = first.lineSize;
        const bool singleRow = !first.wrapped || i + 1 == reflowEnd;
        std::size_t off = 0; // cells of the line read so far
        int col = 0;
        int headCol = -1; // a wide head that waits for its tail
        marks.clear();
        std::size_t nextMark = 0;
        bool cursorHere = false;
        bool cursorPlaced = false;
        std::size_t cursorOffset = 0;
        auto placeCursorIfHere = [&](std::size_t offset, int mappedCol) {
            while (nextMark < marks.size() && marks[nextMark].first <= offset) {
                const auto index = marks[nextMark++].second;
                trackedNew[index] = out.size() - 1;
                mappedColumns[index] = mappedCol;
            }
            if (cursorHere && !cursorPlaced && offset == cursorOffset) {
                cursorRow = out.size() - 1;
                cursorCol = mappedCol;
                cursorPlaced = true;
            }
        };
        // A wide head takes the tail that follows it in the line, or a new one.
        auto endWide = [&](const Cell* tail) {
            Cell& dst = pending[std::size_t(headCol + 1)];
            if (tail) {
                dst = *tail;
            } else {
                dst.setWidth(0);
                dst.setStyleId(pending[std::size_t(headCol)].styleId());
                m_styles.retain(dst.styleId());
            }
            headCol = -1;
        };
        // Places one cell of the line. The run copy below is the fast case.
        auto placeCell = [&](Row& src, int x, const Cell& c) {
            if (c.isTail()) {
                if (headCol >= 0) {
                    endWide(&c);
                }
                placeCursorIfHere(off++, col - 1);
                return;
            }
            if (headCol >= 0) {
                endWide(nullptr);
            }
            const int w = std::max(1, c.width());
            if (col + w > cols) {
                if (w == 2 && col < cols) {
                    pending[std::size_t(col)].setSpacerHead(true);
                }
                finishRow();
                out.back().wrapped = true;
                out.emplace_back();
                col = 0;
            }
            placeCursorIfHere(off++, col);
            pending[std::size_t(col)] = c;
            if (c.hasGrapheme() && src.graphemes()) {
                // The map node moves to the new row; no string is copied.
                auto node = src.graphemes()->extract(std::uint16_t(x));
                if (!node.empty()) {
                    Row& dst = out.back();
                    if (!dst.graphemes()) {
                        dst.makeGraphemes();
                    }
                    node.key() = std::uint16_t(col);
                    dst.graphemes()->insert(std::move(node));
                }
            }
            if (w == 2) {
                headCol = col;
            }
            col += w;
        };

        std::size_t j = i;
        for (;; ++j) {
            Row& r = m_rows[j];
            const bool lineEnds = !r.wrapped || j + 1 == reflowEnd;
            const std::size_t marked = marks.size();
            for (; trackedNext < trackedOrder.size() && trackedOrder[trackedNext].first == j; ++trackedNext) {
                const auto index = trackedOrder[trackedNext].second;
                marks.emplace_back(trackedOffset(r, index, off), index);
            }
            std::sort(marks.begin() + std::ptrdiff_t(marked), marks.end());
            if (off == 0) {
                linePrompt = r.promptStart;
            }
            int end = m_cols;
            if (lineEnds) {
                while (end > 0 && isBlank(r.at(end - 1))) {
                    --end;
                }
            }
            if (trackCursor && j == cursorAbs) {
                cursorHere = true;
                cursorOffset = off + std::size_t(cursor.x) + (wasPending ? 1 : 0);
            }
            const Cell* cells = r.cells.data();
            int stored = int(r.cells.size());
            if (r.hasText()) {
                r.copyCells(textCells);
                cells = textCells.data();
                stored = int(textCells.size());
            }
            int x = 0;
            while (x < end) {
                // Copy narrow plain cells in one run. A run stops at the end
                // of the new row, at a tracked position or after a wide head.
                int limit = headCol >= 0 ? 0 : std::min(end - x, cols - col);
                if (nextMark < marks.size()) {
                    limit = int(std::min(std::size_t(limit), marks[nextMark].first - off));
                }
                if (cursorHere && !cursorPlaced && cursorOffset >= off) {
                    limit = int(std::min(std::size_t(limit), cursorOffset - off));
                }
                int n = 0;
                while (n < limit && x + n < stored && cells[x + n].width() == 1 && !cells[x + n].hasGrapheme()
                       && !cells[x + n].isSpacerHead()) {
                    ++n;
                }
                if (x + n >= stored) {
                    n = limit; // cells past the stored ones read as blank
                }
                if (x < stored) {
                    std::copy(cells + x, cells + std::min(x + n, stored), pending.begin() + col);
                }
                x += n;
                col += n;
                off += std::size_t(n);
                if (x >= end) {
                    break;
                }
                const Cell c = r.at(x);
                if (c.isSpacerHead()) {
                    m_styles.release(c.styleId());
                } else {
                    placeCell(r, x, c);
                }
                ++x;
            }
            if (lineEnds) {
                break;
            }
        }
        if (headCol >= 0) {
            endWide(nullptr);
        }
        placeCursorIfHere(off, col);
        finishRow();
        while (nextMark < marks.size()) {
            const auto [offset, index] = marks[nextMark++];
            trackedNew[index] = out.size() - 1;
            mappedColumns[index] = std::min(cols, col + int(offset - off));
        }
        if (cursorHere && !cursorPlaced) {
            // Cursor past the end of the content: advance virtually.
            std::size_t extra = cursorOffset - std::min(cursorOffset, off);
            std::size_t r = out.size() - 1;
            std::size_t c = std::size_t(col) + extra;
            if (c == std::size_t(cols)) {
                // Right after content that exactly fills the row: stay on it.
                c = std::size_t(cols) - 1;
                cursorAtEdge = true;
            }
            while (c >= std::size_t(cols)) {
                c -= std::size_t(cols);
                ++r;
            }
            while (out.size() <= r) {
                out.back().wrapped = true;
                loose.push_back(out.size());
                out.emplace_back(cols);
            }
            cursorRow = r;
            cursorCol = int(c);
        }
        out[lineStart].promptStart = linePrompt;
        if (lineSize != LineSize::Single && singleRow && out.size() - lineStart == 1 && col <= cols / 2) {
            out[lineStart].lineSize = lineSize;
        }
        for (; i <= j; ++i) {
            m_rows[i] = Row{};
        }
    }
    const std::size_t promptRegionStart = out.size();
    if (keepPrompt) {
        // Preserve row positions so the shell's cursor-up repaint still lands
        // at the prompt start. Move ownership of styles and graphemes with the
        // cells; only content clipped by a narrower width is discarded.
        for (std::size_t k = 0; k < promptRows; ++k) {
            out.push_back(std::move(m_rows[reflowEnd + k]));
            Row& row = out.back();
            truncateRow(row, cols);
            row.cells.resize(std::size_t(cols));
            row.promptStart = k == 0;
        }
        cursorRow = out.size() - 1;
        cursorCol = std::min(cursor.x, cols - 1);
    }
    if (out.empty()) {
        out.emplace_back(cols);
    }

    for (const auto& [offset, k] : trackedInPrompt) {
        if (keepPrompt && offset < promptRows) {
            trackedNew[k] = promptRegionStart + offset;
            mappedColumns[k] = trackedColumns ? std::clamp((*trackedColumns)[k], 0, cols) : 0;
        }
    }
    if (trackedColumns)
        *trackedColumns = std::move(mappedColumns);

    // Trim blank rows below the cursor, pad to the screen height.
    while (out.size() > cursorRow + 1 && rowIsBlank(out.back()) && !out[out.size() - 2].wrapped) {
        out.pop_back();
    }
    while (out.size() < std::size_t(rows)) {
        out.emplace_back(cols);
    }
    // Keep the cursor inside the active area.
    while (out.size() - std::size_t(rows) > cursorRow && out.size() > std::size_t(rows)) {
        releaseRow(out.back());
        out.pop_back();
    }

    m_rows = std::move(out);
    m_cols = cols;
    m_rowCount = rows;
    cursor.y = int(cursorRow - (m_rows.size() - std::size_t(rows)));
    cursor.pendingWrap = wasPending && (cursorAtEdge || cursorCol >= cols);
    cursor.x = std::min(cursorCol, cols - 1);
    m_viewportOffset = 0; // resize() restores a scrolled-back position
    const std::uint64_t droppedBefore = m_rowsDropped;
    trimHistory();
    const std::size_t dropped = std::size_t(m_rowsDropped - droppedBefore);
    for (const std::size_t k : loose) {
        if (k >= dropped && k - dropped < historySize()) {
            compactLater(k - dropped);
        }
    }
    for (std::size_t i = std::max(promptRegionStart, dropped) - dropped; i < historySize(); ++i) {
        compactLater(i);
    }
    submitPacking();
    // A compact history row can enter the active area when the height grows
    // or preceding lines unwrap. Active rows must always store every column.
    for (std::size_t i = historySize(); i < m_rows.size(); ++i) {
        expand(m_rows[i]);
    }
    if (tracked) {
        for (std::size_t k = 0; k < trackedNew.size(); ++k) {
            const std::size_t t = trackedNew[k];
            (*tracked)[k] =
                (t == TrackedRowGone || t < dropped || t - dropped >= m_rows.size()) ? TrackedRowGone : t - dropped;
        }
    }
}

} // namespace AfterglowVt
