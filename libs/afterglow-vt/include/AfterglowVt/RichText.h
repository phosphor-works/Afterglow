// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowVt/afterglowvt_export.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace AfterglowVt {

class Cell;

/// The compact form of a history row whose cells do not fit one byte each
/// (Row::rich): colored text, wide characters, characters above U+00FF.
/// One heap block holds, in this order:
///
/// | Part | Content |
/// | --- | --- |
/// | Size | a varint of the bytes of the parts below |
/// | Text | a varint byte count, then the character of each cell in UTF-8 (an empty cell is one 0 byte) |
/// | Runs | a varint run count, then for each run of cells with the same style and marks: a varint cell count and a
/// varint of the packed word without the width | | Widths | a varint count, then for each cell whose width is not the
/// expected one: a varint of (cells since the last such cell) << 2, or'ed with its width |
///
/// The expected width is 0 after a cell of width 2, else 1. A row of sized
/// blocks (OSC 66) keeps its cells: the codepoint word of their cells holds
/// more than a character.
namespace RichText {

/// Frees the text of a row (Row::text), plain or rich.
struct AFTERGLOWVT_EXPORT TextDeleter
{
    void operator()(std::uint8_t* text) const noexcept;
};
using TextPtr = std::unique_ptr<std::uint8_t[], TextDeleter>;
/// A text of @p bytes, not initialized.
AFTERGLOWVT_EXPORT TextPtr allocate(std::size_t bytes);
/// The texts of many rows in one heap block, which goes with the last of
/// them: one allocation for a batch of history rows, not one for each row.
/// The rows of a block must be freed one at a time (under the lock of their
/// screen): the count of its texts is not atomic.
class AFTERGLOWVT_EXPORT TextBlock
{
public:
    /// Room for @p texts texts of @p bytes bytes in all.
    TextBlock(std::size_t texts, std::size_t bytes);
    ~TextBlock();
    TextBlock(const TextBlock&) = delete;
    TextBlock& operator=(const TextBlock&) = delete;
    /// A copy of the @p size bytes at @p bytes, in the block.
    TextPtr add(const std::uint8_t* bytes, std::size_t size);

private:
    std::uint8_t* m_block;
    std::uint8_t* m_next;
};

struct Encoded
{
    TextPtr data;
    std::size_t bytes = 0;
    /// Every cell has the default style (Row::plain).
    bool plain = true;
};

/// The rich text of @p count cells, or no data when a cell is part of a
/// sized block.
AFTERGLOWVT_EXPORT Encoded encode(const Cell* cells, std::size_t count);
/// Appends the rich text of @p count cells to @p out, and says in @p plain
/// whether every cell has the default style. False, with nothing appended,
/// when a cell is part of a sized block. Never appends 0 bytes otherwise.
AFTERGLOWVT_EXPORT bool encodeTo(const Cell* cells, std::size_t count, std::vector<std::uint8_t>& out, bool& plain);
/// Writes the @p count cells of @p text to @p out.
AFTERGLOWVT_EXPORT void decode(const std::uint8_t* text, std::size_t count, Cell* out) noexcept;
/// The cell at @p x of the @p count cells of @p text, with @p x below
/// @p count. Each thread keeps the cells of the last text that it read, so a
/// loop over the cells of a row decodes the row once.
AFTERGLOWVT_EXPORT Cell cellAt(const std::uint8_t* text, std::size_t count, std::size_t x) noexcept;
/// The bytes of @p text.
AFTERGLOWVT_EXPORT std::size_t size(const std::uint8_t* text) noexcept;

namespace detail {
inline std::uint64_t varint(const std::uint8_t*& p) noexcept
{
    std::uint64_t v = 0;
    for (int shift = 0;; shift += 7) {
        const std::uint8_t b = *p++;
        v |= std::uint64_t(b & 0x7F) << shift;
        if (!(b & 0x80))
            return v;
    }
}
/// The parts of a rich text after its size.
inline const std::uint8_t* body(const std::uint8_t* text) noexcept
{
    varint(text);
    return text;
}
} // namespace detail

/// Calls @p f(styleId, cells) for each run of cells of @p text with one
/// style, in order.
template<class F>
void forEachStyleRun(const std::uint8_t* text, F&& f)
{
    const std::uint8_t* p = detail::body(text);
    const std::uint64_t textBytes = detail::varint(p);
    p += textBytes;
    for (std::uint64_t runs = detail::varint(p); runs > 0; --runs) {
        const auto cells = std::uint32_t(detail::varint(p));
        const auto packed = std::uint32_t(detail::varint(p));
        f(packed & ((1u << 24) - 1), cells);
    }
}

} // namespace RichText

} // namespace AfterglowVt
