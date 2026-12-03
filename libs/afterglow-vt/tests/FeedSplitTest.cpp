// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// The fast paths of the parser and of printing (runs of ASCII and of
// decoded UTF-8, CSI sequences in one piece, controls in the ground state)
// must leave the terminal as the state machine does one byte at a time.
// Random output with the cases that leave those paths (wide characters,
// sized blocks, styles, margins, charsets, insert mode, clusters) goes in
// whole, a byte at a time and cut at every offset, and each terminal must
// give the same frame of the mux codec, which holds the screens, the history,
// the cursor and the styles.

#include "TestUtil.h"

#include <AfterglowVt/Parser.h>
#include <AfterglowVt/StateSync.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace AfterglowVt;
using namespace AfterglowVt::Test;

namespace {

struct Term
{
    RecordingHost host;
    Terminal t;
    Term()
        : t(17, 6, host, [] {
            TerminalOptions o;
            o.maxScrollback = 40;
            return o;
        }())
    {
    }
    std::string state() const
    {
        StateWriter writer;
        return writer.update(t, std::numeric_limits<std::size_t>::max());
    }
    /// What a failure shows: the frame is binary, and long.
    std::string describe() const
    {
        return screenText(t) + "cursor " + std::to_string(t.screen().cursor.x) + ","
            + std::to_string(t.screen().cursor.y) + "\n";
    }
};

/// Random output for a terminal of 17 x 6 cells: text of each kind, the
/// controls and sequences that change how it prints, and broken input.
std::string randomOutput(std::uint32_t seed, std::size_t pieces)
{
    std::mt19937 rng(seed);
    const std::vector<std::string> pieceKinds = {
        "hello world, plain ascii text ",
        "\r\n",
        "\n",
        "\r",
        "\b",
        "\t",
        "\x0b",
        "\x0c",
        "\x07",
        "\x7f",
        "\x0e",
        "\x0f",
        "\x18",
        "\x1a",
        "\xe6\x97\xa5\xe6\x9c\xac", // wide: 日本
        "\xf0\x9f\x98\x80", // wide emoji
        "e\xcc\x81", // e + combining acute
        "\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9", // ZWJ sequence
        "\xd8\x80", // U+0600, a Prepend
        "\xc3\xa9\xc3\xb1", // narrow Latin-1
        "\xe2\x96\x80", // U+2580, as DOOM-fire draws
        "\xea\xb0\x80", // Hangul LV syllable
        "\xe1\x84\x80", // Hangul L jamo
        "\xe1\x85\xa1", // Hangul V jamo
        "\xe1\x86\xa8", // Hangul T jamo
        "\xf0\x9f\x87\xaf", // a regional indicator
        "\xe2\x9d\xa4\xef\xb8\x8f", // heart + VS16
        "\xf0\x9f\x91\x8b\xf0\x9f\x8f\xbd", // emoji + skin tone
        "\xe0\xa4\x95\xe0\xa5\x8d\xe0\xa4\xb7", // Devanagari conjunct
        "\xe0\xa4\xbe", // a spacing mark
        "\xe2\x80\x8e", // LRM, a directional control
        "\xc2\x85", // a C1 control as UTF-8
        "\xe6\x97", // a cut sequence
        "\xff", // never UTF-8
        "\xc0\xaf", // overlong
        "\xed\xa0\x80", // surrogate
        "\x1b[31m",
        "\x1b[38;5;200;48;2;1;2;3m",
        "\x1b[0m",
        "\x1b[1;4:3m",
        "\x1b[H",
        "\x1b[3;5H",
        "\x1b[K",
        "\x1b[2J",
        "\x1b[5b", // REP
        "\x1b[4h", // insert mode
        "\x1b[4l",
        "\x1b[?7l", // no autowrap
        "\x1b[?7h",
        "\x1b[?69h\x1b[3;12s", // left and right margins
        "\x1b[?69l",
        "\x1b[2;5r", // scroll region
        "\x1b[r",
        "\x1b(0", // DEC special graphics
        "\x1b(B",
        "\x1bN", // single shift
        "\x1b#6", // double width line
        "\x1b#5",
        "\x1b[?2027h", // grapheme clustering
        "\x1b[?2027l",
        "\x1b[?1049h", // alternate screen
        "\x1b[?1049l",
        "\x1b]0;title\x07",
        "\x1b]2;other\x1b\\",
        "\x1b]66;s=2;ab\x07", // a sized block
        "\x1b[2;99;3x", // an unknown CSI
        "\x1b[>c",
        "\x1b[?25l",
        "\x1b",
        "\x1b[",
    };
    std::string out;
    for (std::size_t i = 0; i < pieces; ++i) {
        const std::size_t pick = rng() % (pieceKinds.size() + 8);
        if (pick < pieceKinds.size()) {
            out += pieceKinds[pick];
            continue;
        }
        // A run of random printable ASCII of 1 to 40 bytes.
        const std::size_t length = 1 + rng() % 40;
        for (std::size_t k = 0; k < length; ++k) {
            const auto c = char(0x20 + rng() % 95);
            out.push_back(c);
        }
    }
    return out;
}

/// Fails with the screens of both terminals when their frames differ.
::testing::AssertionResult sameTerminal(const Term& whole, const Term& other)
{
    if (whole.state() == other.state()) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << "fed whole:\n" << whole.describe() << "fed in parts:\n" << other.describe();
}

} // namespace

TEST(FeedSplit, PrintableAsciiEndMatchesTheScalarScan)
{
    // Every byte value at every place of runs that span several 16-byte blocks.
    for (int value = 0; value < 256; ++value) {
        for (std::size_t length = 0; length <= 40; ++length) {
            for (std::size_t at = 0; at <= length; ++at) {
                std::string bytes(length, 'a');
                if (at < length) {
                    bytes[at] = char(value);
                }
                const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes.data());
                const auto* end = begin + bytes.size();
                ASSERT_EQ(detail::printableAsciiEnd(begin, end), detail::printableAsciiEndScalar(begin, end))
                    << "byte " << value << " at " << at << " of " << length;
            }
        }
    }
}

TEST(FeedSplit, AByteAtATimeGivesTheSameTerminal)
{
    for (std::uint32_t seed = 1; seed <= 2000; ++seed) {
        const std::string bytes = randomOutput(seed, 80);
        Term whole;
        whole.t.feed(bytes);
        Term single;
        for (char c : bytes) {
            single.t.feed(std::string_view(&c, 1));
        }
        ASSERT_TRUE(sameTerminal(whole, single)) << "seed " << seed;
    }
}

TEST(FeedSplit, ACutAtEveryOffsetGivesTheSameTerminal)
{
    for (std::uint32_t seed = 10000; seed < 10200; ++seed) {
        const std::string bytes = randomOutput(seed, 40);
        Term whole;
        whole.t.feed(bytes);
        for (std::size_t cut = 1; cut < bytes.size(); ++cut) {
            Term parts;
            parts.t.feed(std::string_view(bytes).substr(0, cut));
            parts.t.feed(std::string_view(bytes).substr(cut));
            ASSERT_TRUE(sameTerminal(whole, parts)) << "seed " << seed << ", cut at " << cut;
        }
    }
}
