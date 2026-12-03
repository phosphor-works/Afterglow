// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowVt/RichText.h>

#include <AfterglowVt/Cell.h>
#include <AfterglowVt/Style.h>

#include <array>
#include <cstring>
#include <vector>

namespace AfterglowVt::RichText {

namespace {

constexpr std::uint32_t WidthBits = 3u << 24;

std::uint32_t takeUtf8(const std::uint8_t*& p) noexcept
{
    const std::uint8_t b = *p++;
    if (b < 0x80)
        return b;
    if (b < 0xE0) {
        const std::uint32_t cp = (std::uint32_t(b & 0x1F) << 6) | (p[0] & 0x3F);
        p += 1;
        return cp;
    }
    if (b < 0xF0) {
        const std::uint32_t cp = (std::uint32_t(b & 0x0F) << 12) | (std::uint32_t(p[0] & 0x3F) << 6) | (p[1] & 0x3F);
        p += 2;
        return cp;
    }
    const std::uint32_t cp = (std::uint32_t(b & 0x07) << 18) | (std::uint32_t(p[0] & 0x3F) << 12)
        | (std::uint32_t(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    p += 3;
    return cp;
}

constexpr int expectedWidth(int previous)
{
    return previous == 2 ? 0 : 1;
}

} // namespace

bool encodeTo(const Cell* cells, std::size_t count, std::vector<std::uint8_t>& out, bool& plain)
{
    // One buffer for each thread, which the parse fills each time a row
    // scrolls into the history: the characters first, at most 4 bytes each,
    // then the runs and the widths, at most 15 bytes for each cell.
    thread_local std::vector<std::uint8_t> buffer;
    if (buffer.size() < count * 19 + 32)
        buffer.resize(count * 19 + 32);
    std::uint8_t* const text = buffer.data();
    std::uint8_t* const runs = text + count * 4;
    std::uint8_t* const widths = runs + count * 10 + 10;
    std::uint8_t* t = text;
    std::uint8_t* r = runs;
    std::uint8_t* w = widths;
    const auto varint = [](std::uint8_t*& out, std::uint64_t v) {
        while (v >= 0x80) {
            *out++ = std::uint8_t(v | 0x80);
            v >>= 7;
        }
        *out++ = std::uint8_t(v);
    };
    plain = true;
    std::size_t runCount = 0;
    std::size_t widthCount = 0;
    std::uint32_t runPacked = 0;
    std::uint32_t runCells = 0;
    std::size_t afterListed = 0; // the cell after the last listed width
    int previous = 1;
    // ASCII cells of the open run, each of width 1 after a cell of width 1:
    // most cells of colored text. One byte each, no other work.
    constexpr std::uint32_t Narrow = 1u << 24;
    for (std::size_t x = 0; x < count; ++x) {
        if (runCells > 0 && previous == 1) {
            const std::uint32_t ascii = runPacked | Narrow;
            while (x < count && cells[x].rawPacked() == ascii && cells[x].rawCodepoint() < 0x80) {
                *t++ = std::uint8_t(cells[x].rawCodepoint());
                ++runCells;
                ++x;
            }
            if (x == count)
                break;
        }
        const Cell& c = cells[x];
        if (c.isMulticell())
            return false;
        const std::uint32_t cp = c.rawCodepoint();
        if (cp < 0x80) {
            *t++ = std::uint8_t(cp);
        } else if (cp < 0x800) {
            *t++ = std::uint8_t(0xC0 | (cp >> 6));
            *t++ = std::uint8_t(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            *t++ = std::uint8_t(0xE0 | (cp >> 12));
            *t++ = std::uint8_t(0x80 | ((cp >> 6) & 0x3F));
            *t++ = std::uint8_t(0x80 | (cp & 0x3F));
        } else {
            *t++ = std::uint8_t(0xF0 | (cp >> 18));
            *t++ = std::uint8_t(0x80 | ((cp >> 12) & 0x3F));
            *t++ = std::uint8_t(0x80 | ((cp >> 6) & 0x3F));
            *t++ = std::uint8_t(0x80 | (cp & 0x3F));
        }
        const std::uint32_t packed = c.rawPacked() & ~WidthBits;
        if (runCells > 0 && packed == runPacked) {
            ++runCells;
        } else {
            if (runCells > 0) {
                varint(r, runCells);
                varint(r, runPacked);
                ++runCount;
                plain = plain && (runPacked & ((1u << 24) - 1)) == StyleTable::DefaultId;
            }
            runPacked = packed;
            runCells = 1;
        }
        const int width = c.width();
        if (width != expectedWidth(previous)) {
            varint(w, (std::uint64_t(x - afterListed) << 2) | std::uint64_t(width));
            afterListed = x + 1;
            ++widthCount;
        }
        previous = width;
    }
    if (runCells > 0) {
        varint(r, runCells);
        varint(r, runPacked);
        ++runCount;
        plain = plain && (runPacked & ((1u << 24) - 1)) == StyleTable::DefaultId;
    }
    std::uint8_t heads[3][10];
    std::uint8_t* headEnds[3];
    const std::uint64_t values[3] = {std::uint64_t(t - text), runCount, widthCount};
    for (int i = 0; i < 3; ++i) {
        headEnds[i] = heads[i];
        varint(headEnds[i], values[i]);
    }
    const auto headSize = [&](int i) {
        return std::size_t(headEnds[i] - heads[i]);
    };
    const std::size_t bytes = headSize(0) + std::size_t(t - text) + headSize(1) + std::size_t(r - runs) + headSize(2)
        + std::size_t(w - widths);
    std::uint8_t size[10];
    std::uint8_t* sizeEnd = size;
    varint(sizeEnd, bytes);
    const std::size_t at = out.size();
    out.resize(at + std::size_t(sizeEnd - size) + bytes);
    std::uint8_t* to = out.data() + at;
    std::memcpy(to, size, std::size_t(sizeEnd - size));
    to += sizeEnd - size;
    const auto put = [&to](const std::uint8_t* from, std::size_t n) {
        if (n > 0)
            std::memcpy(to, from, n);
        to += n;
    };
    put(heads[0], headSize(0));
    put(text, std::size_t(t - text));
    put(heads[1], headSize(1));
    put(runs, std::size_t(r - runs));
    put(heads[2], headSize(2));
    put(widths, std::size_t(w - widths));
    return true;
}

Encoded encode(const Cell* cells, std::size_t count)
{
    thread_local std::vector<std::uint8_t> bytes;
    bytes.clear();
    Encoded result;
    if (!encodeTo(cells, count, bytes, result.plain))
        return {};
    result.bytes = bytes.size();
    result.data = allocate(bytes.size());
    std::memcpy(result.data.get(), bytes.data(), bytes.size());
    return result;
}

void decode(const std::uint8_t* text, std::size_t count, Cell* out) noexcept
{
    const std::uint8_t* p = detail::body(text);
    const std::uint64_t textBytes = detail::varint(p);
    const std::uint8_t* chars = p;
    p += textBytes;
    std::uint64_t runs = detail::varint(p);
    // The widths follow the runs.
    const std::uint8_t* w = p;
    for (std::uint64_t i = 0; i < runs; ++i) {
        detail::varint(w);
        detail::varint(w);
    }
    std::uint64_t left = detail::varint(w);
    std::size_t listed = count;
    int listedWidth = 1;
    const auto readListed = [&](std::size_t from) {
        if (left == 0) {
            listed = count;
            return;
        }
        --left;
        const std::uint64_t v = detail::varint(w);
        listed = from + std::size_t(v >> 2);
        listedWidth = int(v & 3);
    };
    readListed(0);
    // One pass: each cell takes its character, its run and its width.
    std::size_t x = 0;
    int previous = 1;
    for (; runs > 0; --runs) {
        const std::uint64_t cells = detail::varint(p);
        const auto packed = std::uint32_t(detail::varint(p));
        for (std::uint64_t i = 0; i < cells && x < count; ++i, ++x) {
            int width = expectedWidth(previous);
            if (x == listed) {
                width = listedWidth;
                readListed(x + 1);
            }
            out[x] = Cell::fromRaw(takeUtf8(chars), packed | (std::uint32_t(width) << 24));
            previous = width;
        }
    }
    for (; x < count; ++x)
        out[x] = Cell();
}

Cell cellAt(const std::uint8_t* text, std::size_t count, std::size_t x) noexcept
{
    struct Decoded
    {
        const std::uint8_t* text = nullptr;
        std::vector<std::uint8_t> bytes;
        std::vector<Cell> cells;
    };
    // The last two texts: a loop can compare the cells of two rows.
    thread_local std::array<Decoded, 2> decoded;
    // A text at the same address can be another one, after a free: the same
    // bytes are the same cells, whatever the row. No counter of the frees,
    // which each free of the parse would have to change.
    const std::size_t bytes = size(text);
    const auto holds = [&](const Decoded& d) {
        return d.text == text && d.cells.size() == count && d.bytes.size() == bytes
            && std::memcmp(d.bytes.data(), text, bytes) == 0;
    };
    if (!holds(decoded[0])) {
        std::swap(decoded[0], decoded[1]);
        if (!holds(decoded[0])) {
            decoded[0].text = text;
            decoded[0].bytes.assign(text, text + bytes);
            decoded[0].cells.resize(count);
            decode(text, count, decoded[0].cells.data());
        }
    }
    return decoded[0].cells[x];
}

namespace {
// The byte before each text: a text of its own, or one of a block of texts
// (TextBlock), whose address the bytes before the tag hold.
constexpr std::uint8_t Owned = 0;
constexpr std::uint8_t InBlock = 1;
constexpr std::size_t BlockHeader = sizeof(std::uint32_t); // the texts that live
constexpr std::size_t EntryHeader = sizeof(std::uint8_t*) + 1;
} // namespace

void TextDeleter::operator()(std::uint8_t* text) const noexcept
{
    if (text[-1] == Owned) {
        delete[] (text - 1);
        return;
    }
    std::uint8_t* block = nullptr;
    std::memcpy(&block, text - EntryHeader, sizeof block);
    std::uint32_t texts = 0;
    std::memcpy(&texts, block, sizeof texts);
    if (--texts == 0) {
        delete[] block;
        return;
    }
    std::memcpy(block, &texts, sizeof texts);
}

TextPtr allocate(std::size_t bytes)
{
    std::uint8_t* const text = new std::uint8_t[bytes + 1];
    text[0] = Owned;
    return TextPtr(text + 1);
}

TextBlock::TextBlock(std::size_t texts, std::size_t bytes)
    : m_block(new std::uint8_t[BlockHeader + texts * EntryHeader + bytes])
    , m_next(m_block + BlockHeader)
{
    const std::uint32_t none = 0;
    std::memcpy(m_block, &none, sizeof none);
}

TextBlock::~TextBlock()
{
    std::uint32_t texts = 0;
    std::memcpy(&texts, m_block, sizeof texts);
    if (texts == 0)
        delete[] m_block;
}

TextPtr TextBlock::add(const std::uint8_t* bytes, std::size_t size)
{
    std::memcpy(m_next, &m_block, sizeof m_block);
    m_next[sizeof m_block] = InBlock;
    std::uint8_t* const text = m_next + EntryHeader;
    std::memcpy(text, bytes, size);
    m_next = text + size;
    std::uint32_t texts = 0;
    std::memcpy(&texts, m_block, sizeof texts);
    ++texts;
    std::memcpy(m_block, &texts, sizeof texts);
    return TextPtr(text);
}

std::size_t size(const std::uint8_t* text) noexcept
{
    const std::uint8_t* p = text;
    const std::uint64_t bytes = detail::varint(p);
    return std::size_t(p - text) + std::size_t(bytes);
}

} // namespace AfterglowVt::RichText

namespace AfterglowVt {

Cell Row::textAt(std::size_t x) const noexcept
{
    return rich ? RichText::cellAt(text.get(), textSize, x) : Cell::fromRaw(text[x], Cell().rawPacked());
}

} // namespace AfterglowVt
