// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

// The packer thread makes rich text of the history rows (Screen.h, "Packing
// of the history"): what the history holds must not depend on when it does.

#include "../src/HistoryPacker.h"
#include "TestUtil.h"

#include <AfterglowVt/Selection.h>
#include <AfterglowVt/TextSearch.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace AfterglowVt;
using namespace AfterglowVt::Test;

namespace {

struct Term
{
    RecordingHost host;
    Terminal t;
    Term(int cols, int rows, std::size_t scrollback = 10000)
        : t(cols, rows, host, options(scrollback))
    {
    }
    static TerminalOptions options(std::size_t scrollback)
    {
        TerminalOptions o;
        o.maxScrollback = scrollback;
        return o;
    }
};

/// Line @p n of colored output: its number, then words in 256 colors, some
/// of them wide or with a grapheme, and some lines longer than a row.
std::string coloredLine(int n, std::mt19937& rng)
{
    static const char* const words[] = {
        "red", "\xe7\x95\x8c\xe7\x95\x8c", "caf\xc3\xa9", "e\xcc\x81", "\xf0\x9f\x98\x80", "plain", "\xc4\x80"};
    std::string line = "\x1b[0m#" + std::to_string(n);
    const int count = std::uniform_int_distribution<int>(0, 14)(rng);
    for (int w = 0; w < count; ++w) {
        const int color = std::uniform_int_distribution<int>(0, 255)(rng);
        const int word = std::uniform_int_distribution<int>(0, 6)(rng);
        line += " \x1b[38;5;" + std::to_string(color) + "m" + words[word];
    }
    return line + "\x1b[0m\r\n";
}

std::string coloredLines(int first, int count, std::mt19937& rng)
{
    std::string out;
    for (int i = 0; i < count; ++i)
        out += coloredLine(first + i, rng);
    return out;
}

/// The first difference between the screens of @p a and @p b, cell by cell
/// with each style, or an empty string. The storage of a row can differ.
std::string differs(const Screen& a, const Screen& b)
{
    if (a.cols() != b.cols() || a.rows() != b.rows() || a.historySize() != b.historySize()
        || a.rowsDropped() != b.rowsDropped())
        return "size";
    for (std::size_t i = 0; i < a.totalRows(); ++i) {
        const Row& ra = a.absoluteRow(i);
        const Row& rb = b.absoluteRow(i);
        const std::string at = "row " + std::to_string(i);
        if (ra.wrapped != rb.wrapped || ra.size() != rb.size())
            return at + " flags or size";
        for (int x = 0; x < a.cols(); ++x) {
            const Cell ca = ra.at(x);
            const Cell cb = rb.at(x);
            if (ca.rawCodepoint() != cb.rawCodepoint() || ca.width() != cb.width()
                || ca.hasGrapheme() != cb.hasGrapheme()
                || !(a.styles().get(ca.styleId()) == b.styles().get(cb.styleId())))
                return at + " cell " + std::to_string(x);
            if (a.graphemeExtra(ra, x) != b.graphemeExtra(rb, x))
                return at + " grapheme " + std::to_string(x);
        }
    }
    return {};
}

std::size_t threadsOfProcess()
{
    std::size_t n = 0;
    if (DIR* dir = opendir("/proc/self/task")) {
        while (const dirent* entry = readdir(dir))
            n += entry->d_name[0] != '.';
        closedir(dir);
    }
    return n;
}

} // namespace

// The rows that scroll into the history keep their cells until the packer
// made rich text of them, and then keep only the rich text.
TEST(HistoryPacking, RowsComeBackFromThePackerAsRichText)
{
    Term t(40, 5);
    std::mt19937 rng(1);
    std::vector<std::string> lines;
    std::string output;
    for (int i = 0; i < 3 * int(Screen::PackBatchRows); ++i) {
        std::string line = "\x1b[3" + std::to_string(i % 8) + "mline " + std::to_string(i) + " \xe7\x95\x8c";
        lines.push_back("line " + std::to_string(i) + " \xe7\x95\x8c");
        output += line + "\x1b[0m\r\n";
    }
    t.t.feed(output);
    const Screen& s = t.t.screen();
    ASSERT_EQ(s.historySize(), lines.size() - 4);
    // Whatever each row holds now, it reads the same.
    for (std::size_t i = 0; i < s.historySize(); ++i)
        ASSERT_EQ(rowText(s, s.absoluteRow(i)), lines[i]) << i;
    t.t.finishHistoryPacking();
    EXPECT_EQ(s.rowsToPack(), 0u);
    for (std::size_t i = 0; i < s.historySize(); ++i) {
        const Row& row = s.absoluteRow(i);
        ASSERT_TRUE(row.rich) << i;
        ASSERT_TRUE(row.cells.empty()) << i;
        // The memory of the cells goes back too.
        ASSERT_EQ(row.cells.capacity(), 0u) << i;
        ASSERT_FALSE(row.plain) << i;
        ASSERT_EQ(rowText(s, row), lines[i]) << i;
    }
    // A plain row does not wait for the packer: it keeps one byte for each
    // cell at once.
    t.t.feed("plain\r\n\r\n\r\n\r\n\r\n");
    const Row& plain = s.absoluteRow(s.historySize() - 1);
    EXPECT_TRUE(plain.hasText());
    EXPECT_FALSE(plain.rich);
    EXPECT_EQ(rowText(s, plain), "plain");
}

// A pass of output that ends gives the packer its last rows, which a batch
// would not wait for. The rows come back with the next pass.
TEST(HistoryPacking, TheEndOfAPassGivesThePackerTheLastRows)
{
    Term t(40, 5);
    t.t.feed("\x1b[31mred\x1b[0m\r\n\r\n\r\n\r\n\r\n");
    const Screen& s = t.t.screen();
    ASSERT_EQ(s.historySize(), 1u);
    EXPECT_EQ(s.rowsToPack(), 1u);
    t.t.flushHistoryPacking();
    EXPECT_EQ(s.rowsToPack(), 1u); // the packer has it
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!s.absoluteRow(0).rich && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        t.t.flushHistoryPacking();
    }
    EXPECT_TRUE(s.absoluteRow(0).rich);
    EXPECT_EQ(s.rowsToPack(), 0u);
    EXPECT_EQ(rowText(s, s.absoluteRow(0)), "red");
}

// Every change to the history while the packer holds its rows: a clear
// (ED 3 and RIS), a reflow, an unscroll, a lower limit and the oldest rows
// that the limit drops. Each step goes to a terminal whose packer runs on,
// and to one that waits for its packer after each step. Both must hold the
// same cells with the same styles.
TEST(HistoryPacking, ChangesWhileThePackerHoldsRowsKeepEveryCell)
{
    for (const unsigned seed : {1u, 2u, 3u, 4u, 5u, 6u}) {
        std::mt19937 rng(seed);
        const std::size_t limit = seed % 2 ? 300 : 2000;
        Term lazy(30, 6, limit);
        Term eager(30, 6, limit);
        int line = 0;
        for (int step = 0; step < 120; ++step) {
            const int op = std::uniform_int_distribution<int>(0, 19)(rng);
            std::string bytes;
            int cols = lazy.t.cols();
            int rows = lazy.t.rows();
            std::size_t scrollback = limit;
            if (op < 12) {
                const int count = std::uniform_int_distribution<int>(1, 600)(rng);
                bytes = coloredLines(line, count, rng);
                line += count;
            } else if (op == 12) {
                bytes = "\x1b[3J";
            } else if (op == 13) {
                bytes =
                    "\x1b"
                    "c";
            } else if (op == 14) {
                bytes = "\x1b[" + std::to_string(std::uniform_int_distribution<int>(1, 6)(rng)) + "+T";
            } else if (op < 18) {
                cols = std::uniform_int_distribution<int>(8, 60)(rng);
                rows = std::uniform_int_distribution<int>(2, 10)(rng);
            } else {
                scrollback = std::uniform_int_distribution<std::size_t>(0, limit)(rng);
            }
            for (Term* term : {&lazy, &eager}) {
                if (!bytes.empty())
                    term->t.feed(bytes);
                if (cols != term->t.cols() || rows != term->t.rows())
                    term->t.resize(cols, rows, 8, 16);
                if (op >= 18)
                    term->t.setOptions(Term::options(scrollback));
            }
            if (op % 3 == 0)
                lazy.t.flushHistoryPacking();
            eager.t.finishHistoryPacking();
            ASSERT_EQ(eager.t.screen().rowsToPack(), 0u);
        }
        ASSERT_EQ(differs(lazy.t.screen(), eager.t.screen()), "") << "seed " << seed;
        lazy.t.finishHistoryPacking();
        ASSERT_EQ(differs(lazy.t.screen(), eager.t.screen()), "") << "seed " << seed;
        EXPECT_EQ(lazy.t.screen().styles().liveCount(), eager.t.screen().styles().liveCount()) << "seed " << seed;
        // Every row that is not plain text is rich text now.
        const Screen& s = lazy.t.screen();
        for (std::size_t i = 0; i < s.historySize(); ++i) {
            const Row& row = s.absoluteRow(i);
            EXPECT_TRUE(row.hasText() || row.cells.empty()) << "seed " << seed << " row " << i;
        }
    }
}

// Readers on another thread take the lock of the terminal, as the window
// does, while output floods it and the packer packs its rows. They read
// every history row as the output wrote it.
TEST(HistoryPacking, ReadersUnderTheLockSeeEveryRowWhileThePackerRuns)
{
    Term t(60, 8, 1500);
    std::mutex lock;
    std::atomic<bool> done{false};
    std::atomic<int> reads{0};
    std::atomic<int> wrong{0};
    std::thread reader([&] {
        Selection sel;
        while (!done.load()) {
            // The writer takes the lock between two reads, as the parse does
            // between two frames of the window.
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            std::lock_guard guard(lock);
            const Screen& s = t.t.screen();
            TextSnapshot text;
            for (std::size_t i = 0; i < s.historySize(); ++i) {
                const Row& row = s.absoluteRow(i);
                std::vector<Cell> cells;
                row.copyCells(cells);
                // Each line starts with its number.
                const std::string shown = rowText(s, row);
                const std::uint64_t id = s.rowsDropped() + i;
                if (shown.rfind("#" + std::to_string(id), 0) != 0)
                    wrong.fetch_add(1);
                appendTextRow(text, s, i);
            }
            reads.fetch_add(1);
        }
    });
    std::mt19937 rng(9);
    for (int line = 0; line < 8000;) {
        const int count = std::uniform_int_distribution<int>(1, 400)(rng);
        std::string bytes;
        for (int i = 0; i < count; ++i) {
            // Short lines: one row each, so that row id n holds line n.
            bytes += "\x1b[3" + std::to_string(line % 8) + "m#" + std::to_string(line) + " \xe7\x95\x8c\x1b[0m\r\n";
            ++line;
        }
        std::lock_guard guard(lock);
        t.t.feed(bytes);
        if (count % 2)
            t.t.flushHistoryPacking();
    }
    done.store(true);
    reader.join();
    EXPECT_GT(reads.load(), 0);
    EXPECT_EQ(wrong.load(), 0);
    t.t.finishHistoryPacking();
    const Screen& s = t.t.screen();
    for (std::size_t i = 0; i < s.historySize(); ++i)
        ASSERT_EQ(rowText(s, s.absoluteRow(i)).rfind("#" + std::to_string(s.rowsDropped() + i), 0), 0u) << i;
}

// A terminal that goes while the packer holds its rows waits for the packer
// to let them go. The packer threads stop with the last terminal.
TEST(HistoryPacking, TheLastTerminalStopsThePacker)
{
    const std::size_t before = threadsOfProcess();
    std::mt19937 rng(3);
    const std::string output = coloredLines(0, 4000, rng);
    {
        std::vector<std::unique_ptr<Term>> terms;
        for (int i = 0; i < 8; ++i) {
            terms.push_back(std::make_unique<Term>(80, 24));
            terms.back()->t.feed(output);
        }
        // A thread for each job that would wait, up to the limit.
        EXPECT_GE(threadsOfProcess(), before + 1);
        EXPECT_LE(threadsOfProcess(), before + detail::HistoryPacker::maxThreads());
        // Some go with their rows at the packer, the others after a clear.
        for (std::size_t i = 0; i < terms.size(); i += 2)
            terms[i]->t.feed("\x1b[3J");
    }
    // The kernel lists a thread a moment after it was joined.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (threadsOfProcess() != before && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_EQ(threadsOfProcess(), before);
    // A new terminal starts it again.
    Term again(80, 24);
    again.t.feed(output);
    again.t.finishHistoryPacking();
    EXPECT_TRUE(again.t.screen().absoluteRow(0).rich);
}

// A packed row releases the styles of each run of cells at once
// (StyleTable::release(id, count)), as many references as one at a time.
TEST(HistoryPacking, ARunOfCellsReleasesItsStyleAtOnce)
{
    StyleTable styles;
    Style red;
    red.fg = Color::palette(1);
    const std::uint32_t id = styles.acquire(red);
    styles.retain(id, 9);
    const std::size_t live = styles.liveCount();
    styles.release(id, 6);
    EXPECT_EQ(styles.liveCount(), live);
    styles.release(id, 0);
    EXPECT_EQ(styles.liveCount(), live);
    styles.release(id, 4);
    // No reference is left: the style is idle, and a new acquire revives it.
    EXPECT_EQ(styles.liveCount(), live - 1);
    EXPECT_EQ(styles.acquire(red), id);
    EXPECT_EQ(styles.liveCount(), live);
    styles.release(id, 1);
    styles.release(StyleTable::DefaultId, 5);
    EXPECT_EQ(styles.get(StyleTable::DefaultId), Style());
}

// Row::at() keeps the cells of the last rich text that it read. A new text
// at the address of a freed one reads as its own cells.
TEST(HistoryPacking, ATextAtTheAddressOfAFreedOneReadsAsItsOwn)
{
    std::vector<Cell> a(40);
    std::vector<Cell> b(40);
    for (std::size_t x = 0; x < a.size(); ++x) {
        a[x].setCodepoint(U'a');
        a[x].setStyleId(1);
        b[x].setCodepoint(U'b');
        b[x].setStyleId(2);
    }
    int sameAddress = 0;
    for (int round = 0; round < 64; ++round) {
        RichText::Encoded first = RichText::encode(a.data(), a.size());
        const std::uint8_t* at = first.data.get();
        ASSERT_EQ(RichText::cellAt(first.data.get(), a.size(), 3), a[3]);
        first.data.reset();
        RichText::Encoded second = RichText::encode(b.data(), b.size());
        sameAddress += second.data.get() == at;
        ASSERT_EQ(RichText::cellAt(second.data.get(), b.size(), 3), b[3]) << round;
    }
    // The heap gave the freed block again at least once: the case counts.
    // AddressSanitizer keeps freed blocks back, so there it never does.
#if !defined(__SANITIZE_ADDRESS__)
    EXPECT_GT(sameAddress, 0);
#endif
}

// The texts of a block read as their own bytes, and the block goes with the
// last of them, in any order. A block that holds no text goes at once.
TEST(HistoryPacking, ABlockOfTextsGoesWithTheLastOfThem)
{
    const std::uint8_t one[] = {1, 2, 3};
    const std::uint8_t two[] = {4, 5};
    const std::uint8_t three[] = {6, 7, 8, 9};
    std::vector<RichText::TextPtr> texts;
    {
        RichText::TextBlock block(3, sizeof one + sizeof two + sizeof three);
        texts.push_back(block.add(one, sizeof one));
        texts.push_back(block.add(two, sizeof two));
        texts.push_back(block.add(three, sizeof three));
    }
    EXPECT_EQ(std::vector<std::uint8_t>(texts[0].get(), texts[0].get() + 3), std::vector<std::uint8_t>({1, 2, 3}));
    EXPECT_EQ(std::vector<std::uint8_t>(texts[1].get(), texts[1].get() + 2), std::vector<std::uint8_t>({4, 5}));
    EXPECT_EQ(std::vector<std::uint8_t>(texts[2].get(), texts[2].get() + 4), std::vector<std::uint8_t>({6, 7, 8, 9}));
    texts[1].reset();
    EXPECT_EQ(texts[2].get()[0], 6);
    texts[2].reset();
    EXPECT_EQ(texts[0].get()[2], 3);
    texts[0].reset();
    {
        RichText::TextBlock unused(4, 100);
    }
    // A text of its own still frees itself.
    RichText::TextPtr own = RichText::allocate(5);
    own.get()[4] = 1;
}
