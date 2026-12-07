// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/RenderFrame.h>

#include "GpuTestDevice.h"
#include "GraphReadback.h"
#include "PackBuffers.h"

#include <AfterglowProto/Base64.h>
#include <AfterglowRender/GpuDevice.h>
#include <AfterglowRender/GraphCompiler.h>
#include <AfterglowRender/GraphProgram.h>
#include <AfterglowRender/GridRenderer.h>
#include <AfterglowRender/LruCache.h>
#include <AfterglowRender/Snapshot.h>
#include <AfterglowVt/Search.h>
#include <AfterglowVt/Terminal.h>

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <QMatrix4x4>
#include <QFloat16>
#include <QVulkanFunctions>
#include <rhi/qrhi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace AfterglowRender;
using namespace AfterglowRender::Test;

namespace {

class NullHost : public AfterglowVt::ITerminalHost
{
public:
    void writeToPty(std::string_view) override
    {
    }
};

/// The face FontSet picks for @p cp has a glyph for it (not a fallback .notdef).
bool hasGlyph(FontSet& fonts, char32_t cp)
{
    return fonts.hasGlyph(fonts.faceFor(cp, StyleSlot::Regular, false), cp);
}

std::unique_ptr<GpuDevice> s_device;
/// Why there is no device. A machine without Vulkan skips the tests that
/// draw. On one with Vulkan, a device that cannot be made fails them.
std::string s_noDevice;
bool s_noVulkan = false;

class Render : public ::testing::Test
{
protected:
    static constexpr int Cols = 20;
    static constexpr int Rows = 4;

    void SetUp() override
    {
        if (!s_device) {
            if (s_noVulkan)
                GTEST_SKIP() << s_noDevice;
            FAIL() << s_noDevice;
        }
        renderer = std::make_unique<WindowRenderer>(*s_device, nullptr);
        const FontMetrics& m = renderer->fonts().fonts->metrics();
        cw = m.cellWidth;
        ch = m.cellHeight;
        ASSERT_GT(cw, 0);
        ASSERT_GT(ch, 0);
        terminal = std::make_unique<AfterglowVt::Terminal>(Cols, Rows, host);
        terminal->resize(Cols, Rows, cw, ch);
    }

    /// The clear colour is the pane's background unless @p clearColor
    /// differs, which shows where the grid drew nothing.
    QImage render(const std::string& bytes, bool focused = true, std::uint8_t backgroundAlpha = 255,
                  std::optional<std::uint32_t> clearColor = std::nullopt)
    {
        terminal->feed(bytes);
        snapshot.capture(*terminal);
        return draw(focused, backgroundAlpha, clearColor);
    }

    /// Draws the snapshot again without a new capture, as a pane that holds
    /// its frame during synchronized output does.
    QImage draw(bool focused = true, std::uint8_t backgroundAlpha = 255,
                std::optional<std::uint32_t> clearColor = std::nullopt)
    {
        const QSize size(Cols * cw, Rows * ch);
        WindowRenderer::Pane pane;
        pane.snapshot = &snapshot;
        pane.params.rect = QRect(QPoint(0, 0), size);
        pane.params.focused = focused;
        pane.params.backgroundAlpha = backgroundAlpha;
        const std::uint32_t clear =
            clearColor.value_or((snapshot.defaultBg & 0x00FFFFFFu) | (std::uint32_t(backgroundAlpha) << 24));
        return renderer->renderToImage(size, {pane}, {}, clear);
    }

    // Packed 0xAABBGGRR as the snapshot stores colours, as an opaque QRgb:
    // EXPECT_PIXEL compares alpha too.
    static QRgb rgb(std::uint32_t c)
    {
        return qRgb(c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF);
    }
    QPoint cellCenter(int x, int y) const
    {
        return {x * cw + cw / 2, y * ch + ch / 2};
    }

    NullHost host;
    std::unique_ptr<WindowRenderer> renderer;
    std::unique_ptr<AfterglowVt::Terminal> terminal;
    PaneSnapshot snapshot;
    int cw = 0;
    int ch = 0;
};

#define EXPECT_PIXEL_NEAR(image, point, expected, tolerance)                                                           \
    do {                                                                                                               \
        const QRgb _got = (image).pixel(point);                                                                        \
        const QRgb _want = (expected);                                                                                 \
        EXPECT_LE(std::abs(qRed(_got) - qRed(_want)) + std::abs(qGreen(_got) - qGreen(_want))                          \
                      + std::abs(qBlue(_got) - qBlue(_want)) + std::abs(qAlpha(_got) - qAlpha(_want)),                 \
                  tolerance)                                                                                           \
            << "at " << (point).x() << "," << (point).y() << ": got " << std::hex << _got << " want " << _want;        \
    } while (0)
#define EXPECT_PIXEL(image, point, expected) EXPECT_PIXEL_NEAR(image, point, expected, 6)

namespace {

struct Captured
{
    NullHost host;
    AfterglowVt::Terminal terminal;
    PaneSnapshot snapshot;

    explicit Captured(const AfterglowVt::TerminalOptions& options)
        : terminal(20, 2, host, options)
    {
    }
    const SnapshotCell& capture(const std::string& bytes, const AfterglowVt::Selection* selection = nullptr)
    {
        terminal.feed(bytes);
        snapshot.capture(terminal, selection);
        return snapshot.at(0, 0);
    }
    AfterglowVt::Selection word(int col)
    {
        const AfterglowVt::Screen& s = terminal.screen();
        AfterglowVt::Selection sel;
        sel.anchor = sel.head = {s.rowsDropped() + s.historySize(), col};
        sel.mode = AfterglowVt::SelectionMode::Word;
        sel.layoutEpoch = s.layoutEpoch();
        sel.active = true;
        return sel;
    }
};

using Clock = std::chrono::steady_clock;

WindowRenderer::Overview overviewAt(bool open, float amount, float position, std::optional<Clock::time_point> changedAt,
                                    std::optional<Clock::time_point> movedAt = {})
{
    WindowRenderer::Overview overview;
    overview.open = open;
    overview.amount = amount;
    overview.position = position;
    overview.changedAt = changedAt;
    overview.movedAt = movedAt;
    return overview;
}

// Named fields, so a struct that gains one does not warn (-Wmissing-field-initializers).
WindowRenderer::OverviewTab tabOf(int index, std::vector<WindowRenderer::Pane> panes)
{
    WindowRenderer::OverviewTab tab;
    tab.index = index;
    tab.panes = std::move(panes);
    return tab;
}

WindowRenderer::TabTransition switchFrom(float progress, float direction, WindowRenderer::OverviewTab from)
{
    WindowRenderer::TabTransition transition;
    transition.active = true;
    transition.progress = progress;
    transition.direction = direction;
    transition.startedAt = std::chrono::steady_clock::now();
    transition.from = std::move(from);
    return transition;
}

WindowRenderer::Pane::Overlay overlayOf(const PaneSnapshot* snapshot, float progress)
{
    WindowRenderer::Pane::Overlay overlay;
    overlay.snapshot = snapshot;
    overlay.progress = progress;
    return overlay;
}

double contrastRatio(std::uint32_t a, std::uint32_t b)
{
    auto lum = [](std::uint32_t c) {
        auto ch = [](double v) {
            return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * ch((c & 0xFF) / 255.0) + 0.7152 * ch(((c >> 8) & 0xFF) / 255.0)
            + 0.0722 * ch(((c >> 16) & 0xFF) / 255.0);
    };
    const double la = lum(a);
    const double lb = lum(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

} // namespace

TEST(Snapshot, ScrollbackCountsRetainedPrimaryRows)
{
    AfterglowVt::TerminalOptions options;
    options.maxScrollback = 4;
    Captured pane(options);
    pane.capture("one\r\ntwo\r\nthree\r\nfour\r\nfive\r\nsix\r\n");
    EXPECT_EQ(pane.snapshot.scrollbackLines, 4u); // capped; dropped rows do not count
    pane.terminal.setViewportOffset(2);
    pane.capture("");
    EXPECT_EQ(pane.snapshot.scrollbackLines, 4u); // independent of viewport position
    pane.capture("\x1b[?1049hfull-screen app\r\n\r\n\r\n");
    ASSERT_EQ(pane.terminal.screen().historySize(), 0u);
    EXPECT_EQ(pane.snapshot.scrollbackLines, 4u);
    options.maxScrollback = 2;
    pane.terminal.setOptions(options);
    pane.capture("");
    EXPECT_EQ(pane.snapshot.scrollbackLines, 2u);
    pane.terminal.clearScreenAndHistory();
    pane.capture("");
    EXPECT_EQ(pane.snapshot.scrollbackLines, 0u);
    pane.capture("\x1b[?1049l");
    EXPECT_EQ(pane.snapshot.scrollbackLines, 0u);
}

namespace {

/// Where the cells of two snapshots differ, or "" when they are the same.
std::string snapshotsDiffer(const PaneSnapshot& a, const PaneSnapshot& b)
{
    if (a.cols != b.cols || a.rows != b.rows || a.cells.size() != b.cells.size())
        return "size";
    if (a.hasBlinkingText != b.hasBlinkingText)
        return "blinking text";
    if (a.hasTransparentBackgrounds != b.hasTransparentBackgrounds)
        return "transparent backgrounds";
    if (a.graphemes != b.graphemes || a.links != b.links || a.logicalToVisual != b.logicalToVisual)
        return "graphemes, links or the visual order";
    for (std::size_t i = 0; i < a.cells.size(); ++i) {
        const SnapshotCell& x = a.cells[i];
        const SnapshotCell& y = b.cells[i];
        if (std::tie(x.logicalColumn, x.bidiLevel, x.cp, x.fg, x.bg, x.backgroundOverride,
                     x.backgroundUsesWindowOpacity, x.underlineColor, x.grapheme, x.link, x.attrs, x.underline, x.width,
                     x.mcScale, x.mcWidth, x.mcFraction, x.mcAlign, x.mcDx, x.mcDy)
            != std::tie(y.logicalColumn, y.bidiLevel, y.cp, y.fg, y.bg, y.backgroundOverride,
                        y.backgroundUsesWindowOpacity, y.underlineColor, y.grapheme, y.link, y.attrs, y.underline,
                        y.width, y.mcScale, y.mcWidth, y.mcFraction, y.mcAlign, y.mcDx, y.mcDy))
            return "cell " + std::to_string(i % std::size_t(a.cols)) + "," + std::to_string(i / std::size_t(a.cols));
    }
    return "";
}

} // namespace

TEST(Snapshot, AScrolledRowKeepsItsCellsAndStampAtItsNewPlace)
{
    NullHost host;
    AfterglowVt::Terminal terminal(12, 4, host);
    PaneSnapshot snapshot;
    terminal.feed("\x1b[31mzero\x1b[0m\r\n\x1b[1mone\r\n\x1b[0;44mtwo\x1b[0m\r\nthree");
    snapshot.capture(terminal);
    auto stamps = [&] {
        return std::array<std::uint64_t, 4>{snapshot.rowStamp(0), snapshot.rowStamp(1), snapshot.rowStamp(2),
                                            snapshot.rowStamp(3)};
    };
    // Each capture has the cells of a capture into a new snapshot.
    auto expectFresh = [&](const char* what) {
        PaneSnapshot fresh;
        fresh.capture(terminal);
        EXPECT_EQ(snapshotsDiffer(snapshot, fresh), "") << what;
    };
    auto before = stamps();
    // Up by one: rows 1-3 move to 0-2 with their stamps.
    terminal.feed("\r\nfour");
    snapshot.capture(terminal);
    auto after = stamps();
    EXPECT_EQ(after[0], before[1]);
    EXPECT_EQ(after[1], before[2]);
    EXPECT_EQ(after[2], before[3]);
    EXPECT_NE(after[3], before[3]);
    expectFresh("up by one");
    // Down by two (SD).
    before = after;
    terminal.feed("\x1b[2T");
    snapshot.capture(terminal);
    after = stamps();
    EXPECT_EQ(after[2], before[0]);
    EXPECT_EQ(after[3], before[1]);
    expectFresh("down by two");
    // Two rows that change places: one moves up, and the other moves down
    // from a copy of its source, which the first overwrote.
    terminal.feed("\x1b[1;1H\x1b[2Kfour\r\n\x1b[2Kfive");
    snapshot.capture(terminal);
    terminal.feed("\x1b[1;1H\x1b[2Kfive\r\n\x1b[2Kfour");
    before = stamps();
    snapshot.capture(terminal);
    after = stamps();
    EXPECT_EQ(after[0], before[1]);
    EXPECT_EQ(after[1], before[0]);
    expectFresh("rows that change places");
}

TEST(Snapshot, ARowKeepsItsStampWhileItsCellsStayTheSame)
{
    NullHost host;
    AfterglowVt::Terminal terminal(10, 3, host);
    PaneSnapshot snapshot;
    terminal.feed("one\r\ntwo\r\nthree");
    snapshot.capture(terminal);
    const std::array<std::uint64_t, 3> first{snapshot.rowStamp(0), snapshot.rowStamp(1), snapshot.rowStamp(2)};
    for (const std::uint64_t stamp : first)
        EXPECT_NE(stamp, 0u);
    EXPECT_NE(first[0], first[1]);
    // A change to row 1: only it takes a new stamp.
    terminal.feed("\x1b[2;1HTWO");
    snapshot.capture(terminal);
    EXPECT_EQ(snapshot.rowStamp(0), first[0]);
    EXPECT_NE(snapshot.rowStamp(1), first[1]);
    EXPECT_EQ(snapshot.rowStamp(2), first[2]);
    // forgetRow(): a new stamp now.
    const std::uint64_t before = snapshot.rowStamp(2);
    snapshot.forgetRow(2);
    EXPECT_NE(snapshot.rowStamp(2), before);
    EXPECT_NE(snapshot.rowStamp(2), 0u);
    // Cells changed under a version that capture() did not set: no stamps,
    // and the next capture gives every row a new one.
    const std::uint64_t kept = snapshot.rowStamp(0);
    ++snapshot.version;
    EXPECT_EQ(snapshot.rowStamp(0), 0u);
    snapshot.capture(terminal);
    EXPECT_NE(snapshot.rowStamp(0), 0u);
    EXPECT_NE(snapshot.rowStamp(0), kept);
    // A selection converts every row.
    const std::uint64_t plain = snapshot.rowStamp(0);
    AfterglowVt::Selection selection;
    const AfterglowVt::Screen& screen = terminal.screen();
    selection.anchor = selection.head = {screen.rowsDropped() + screen.historySize(), 0};
    selection.layoutEpoch = screen.layoutEpoch();
    selection.active = true;
    snapshot.capture(terminal, &selection);
    EXPECT_NE(snapshot.rowStamp(0), plain);
    // Rows past the capture have none.
    EXPECT_EQ(snapshot.rowStamp(3), 0u);
    EXPECT_EQ(snapshot.rowStamp(-1), 0u);
}

TEST(Snapshot, AKeptRowTakesTheNewMeaningOfItsColours)
{
    NullHost host;
    {
        // A palette colour that changes under a row that does not.
        AfterglowVt::Terminal t(24, 4, host);
        PaneSnapshot kept;
        t.feed("\x1b[31mred\x1b[0m");
        kept.capture(t);
        t.feed("\x1b]4;1;rgb:10/20/30\x1b\\");
        kept.capture(t);
        PaneSnapshot fresh;
        fresh.capture(t);
        EXPECT_EQ(snapshotsDiffer(kept, fresh), "");
    }
    {
        // A style id that another style takes, under a cell that ends with
        // the same character and id: 1,024 idle styles (StyleTable::MaxIdle)
        // and the red one, idle last, go together, and the next new style
        // takes its id.
        AfterglowVt::Terminal t(24, 4, host);
        PaneSnapshot kept;
        t.feed("\x1b[38;2;200;0;0mX\x1b[0m");
        kept.capture(t);
        const std::uint32_t before = t.screen().row(0).at(0).styleId();
        std::string churn = "\x1b[2;1H";
        for (int i = 0; i <= 1024; ++i)
            churn += "\x1b[38;2;" + std::to_string(i & 0xff) + ";" + std::to_string(i >> 8) + ";77mZ\b";
        churn += "\x1b[0m\x1b[1;1HY\x1b[1;1H\x1b[38;2;0;200;0mX\x1b[0m";
        t.feed(churn);
        ASSERT_EQ(t.screen().row(0).at(0).styleId(), before) << "the test no longer takes the same id again";
        kept.capture(t);
        PaneSnapshot fresh;
        fresh.capture(t);
        EXPECT_EQ(snapshotsDiffer(kept, fresh), "");
    }
}

TEST(Snapshot, AKeptRowIsTheRowThatANewCaptureMakes)
{
    // A snapshot keeps the rows that did not change since its last capture.
    // After each step of random output, colour changes, selections and
    // scrolling, it must equal a snapshot that converts every row.
    NullHost host;
    AfterglowVt::TerminalOptions options;
    options.maxScrollback = 40;
    options.bidi = AfterglowVt::BidiMode::Auto;
    AfterglowVt::Terminal t(24, 6, host, options);
    PaneSnapshot kept;
    std::mt19937 rng(11);
    const std::vector<std::string> pieces = {
        "plain ",
        "\x1b[31mred\x1b[0m ",
        "\r\n",
        "\x1b[2;3H",
        "\x1b[K",
        "\x1b[H",
        "\x1b[2J",
        "\x1b]4;1;rgb:10/20/30\x1b\\",
        "\x1b]104\x1b\\",
        "\x1b]10;rgb:ff/ff/00\x1b\\",
        "\x1b]110\x1b\\",
        "\x1b[5mblink\x1b[0m",
        "\x1b[7minv\x1b[0m",
        "wide \xe4\xb8\xad\xe6\x96\x87",
        "e\xcc\x81",
        "\x1b]8;;https://example.com\x1b\\link\x1b]8;;\x1b\\",
        "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d ",
        "\x1b[?5h",
        "\x1b[?5l",
        "\x1b[44m\x1b[K\x1b[0m",
        "\x1b[1;31mbold\x1b[0m",
    };
    for (int step = 0; step < 600; ++step) {
        const std::uint32_t pick = rng();
        if (pick % 7 == 0) {
            // A burst of distinct colours that frees the ids of old styles,
            // which new styles then take.
            std::string burst = "\x1b[6;1H";
            for (int i = 0; i < 300; ++i) {
                const std::uint32_t rgb = rng();
                burst += "\x1b[38;2;" + std::to_string(rgb & 0xff) + ";" + std::to_string((rgb >> 8) & 0xff) + ";"
                    + std::to_string((rgb >> 16) & 0xff) + "mX\b";
            }
            t.feed(burst + "\x1b[0m");
        } else {
            t.feed(pieces[pick % pieces.size()]);
        }
        if (step % 50 == 25)
            t.setViewportOffset(2);
        if (step % 50 == 30)
            t.setViewportOffset(0);
        AfterglowVt::Selection selection;
        const bool selecting = step % 23 < 3;
        if (selecting) {
            const AfterglowVt::Screen& screen = t.screen();
            selection.anchor = {screen.rowsDropped() + screen.historySize(), 1};
            selection.head = {screen.rowsDropped() + screen.historySize() + 1, 5};
            selection.layoutEpoch = screen.layoutEpoch();
            selection.active = true;
        }
        kept.capture(t, selecting ? &selection : nullptr);
        PaneSnapshot fresh;
        fresh.capture(t, selecting ? &selection : nullptr);
        ASSERT_EQ(snapshotsDiffer(kept, fresh), "") << "step " << step;
    }
}

TEST(Snapshot, BoldIsBrightUsesTheBrightColours)
{
    AfterglowVt::TerminalOptions o;
    EXPECT_EQ(Captured(o).capture("\x1b[1;31mA").fg, packRgba(o.basePalette[1]));
    o.boldIsBright = true;
    EXPECT_EQ(Captured(o).capture("\x1b[1;31mA").fg, packRgba(o.basePalette[9]));
    EXPECT_EQ(Captured(o).capture("\x1b[31mA").fg, packRgba(o.basePalette[1])); // not bold
    EXPECT_EQ(Captured(o).capture("\x1b[1;91mA").fg, packRgba(o.basePalette[9])); // already bright
}

TEST(Snapshot, MinimumContrastLiftsFaintColours)
{
    AfterglowVt::TerminalOptions o;
    const std::string dim = "\x1b[38;2;40;40;40mA";
    const SnapshotCell plain = Captured(o).capture(dim);
    EXPECT_EQ(plain.fg, packRgba(40, 40, 40));
    o.minimumContrast = 4.5;
    Captured lifted(o);
    const SnapshotCell cell = lifted.capture(dim);
    EXPECT_GE(contrastRatio(cell.fg, lifted.snapshot.defaultBg), 4.5);
    EXPECT_LT(contrastRatio(cell.fg, lifted.snapshot.defaultBg), 5.0); // only as far as needed
    // Colours that already stand out stay as they are.
    EXPECT_EQ(Captured(o).capture("\x1b[38;2;250;250;250mA").fg, packRgba(250, 250, 250));
}

TEST(Snapshot, ConfiguredSelectionAndCursorTextColours)
{
    AfterglowVt::TerminalOptions o;
    Captured plain(o);
    plain.capture("x");
    EXPECT_EQ(plain.snapshot.cursorTextColor, plain.snapshot.defaultBg);
    o.selectionBackground = AfterglowVt::Rgb{0x20, 0x40, 0x60};
    o.cursorTextColor = AfterglowVt::Rgb{1, 2, 3};
    Captured c(o);
    c.capture("word");
    const AfterglowVt::Selection sel = c.word(0);
    EXPECT_EQ(c.capture("", &sel).bg, packRgba(0x20, 0x40, 0x60));
    EXPECT_EQ(c.snapshot.cursorTextColor, packRgba(1, 2, 3));
}

TEST(Snapshot, WordSeparatorsShapeWordSelections)
{
    AfterglowVt::TerminalOptions o;
    Captured standard(o);
    standard.capture("foo:bar");
    AfterglowVt::Selection sel = standard.word(0);
    standard.capture("", &sel);
    EXPECT_NE(standard.snapshot.at(2, 0).bg, 0u);
    EXPECT_EQ(standard.snapshot.at(3, 0).bg, 0u); // ':' ends the word and is not part of it
    EXPECT_EQ(standard.snapshot.at(4, 0).bg, 0u);
    o.wordBoundaries = U" ";
    Captured custom(o);
    custom.capture("foo:bar");
    sel = custom.word(0);
    custom.capture("", &sel);
    EXPECT_NE(custom.snapshot.at(6, 0).bg, 0u);
}

TEST(Fonts, CellScaleGrowsCellsAndCentresText)
{
    FontSpec spec;
    FontSet natural(spec, 1.0);
    spec.cellHeightScale = 1.5f;
    spec.cellWidthScale = 1.5f;
    FontSet scaled(spec, 1.0);
    const FontMetrics& a = natural.metrics();
    const FontMetrics& b = scaled.metrics();
    EXPECT_NEAR(b.cellHeight, a.cellHeight * 1.5, 1.0);
    EXPECT_NEAR(b.cellWidth, a.cellWidth * 1.5, 1.0);
    EXPECT_EQ(a.glyphOffsetX, 0);
    EXPECT_NEAR(b.glyphOffsetX, (b.cellWidth - a.cellWidth) / 2, 1);
    // The extra height splits evenly above and below the text.
    EXPECT_NEAR(b.baseline - a.baseline, (b.cellHeight - a.cellHeight) / 2, 1);
}

TEST(Fonts, SymbolMapPinsRangesToAFamily)
{
    FontSpec spec;
    spec.symbolMap = {{U'A', U'C', "DejaVu Sans"}};
    FontSet fonts(spec, 1.0);
    const int mapped = fonts.faceFor(U'B', StyleSlot::Regular, false);
    if (fonts.face(mapped).path.find("DejaVu") == std::string::npos) {
        GTEST_SKIP() << "DejaVu Sans is not installed";
    }
    EXPECT_NE(mapped, fonts.primary(StyleSlot::Regular));
    EXPECT_EQ(fonts.faceFor(U'D', StyleSlot::Regular, false), fonts.primary(StyleSlot::Regular)); // outside the range
}

TEST(Fonts, HintingChoosesLoadFlags)
{
    FontSpec spec;
    spec.hinting = Hinting::None;
    const auto none = FontSet(spec, 1.0).loadFlags();
    spec.hinting = Hinting::Full;
    const auto full = FontSet(spec, 1.0).loadFlags();
    spec.hinting = Hinting::Light;
    const auto light = FontSet(spec, 1.0).loadFlags();
    EXPECT_NE(none, full);
    EXPECT_NE(full, light);
    EXPECT_NE(none, light);
}

namespace {

/// A readback of @p format, @p width x @p height, with @p bytes as its data.
QRhiReadbackResult readbackOf(QRhiTexture::Format format, int width, int height, QByteArray bytes)
{
    QRhiReadbackResult readback;
    readback.format = format;
    readback.pixelSize = QSize(width, height);
    readback.data = std::move(bytes);
    return readback;
}

/// The premultiplied ARGB word of @p image at (@p x, @p y).
QRgb word(const QImage& image, int x, int y)
{
    return image.convertToFormat(QImage::Format_ARGB32_Premultiplied).pixel(x, y);
}

} // namespace

TEST(LruCache, AnInsertRemovesTheLeastRecentlyUsedEntries)
{
    AfterglowRender::LruCache<int, std::string> cache(300);
    cache.insert(1, "one", 100);
    cache.newGeneration();
    cache.insert(2, "two", 100);
    cache.newGeneration();
    cache.insert(3, "three", 100);
    cache.newGeneration();
    ASSERT_NE(cache.find(1), nullptr); // 1 is now newer than 2
    cache.newGeneration();
    EXPECT_EQ(cache.insert(4, "four", 100), "four");
    EXPECT_EQ(cache.find(2), nullptr);
    EXPECT_NE(cache.find(1), nullptr);
    EXPECT_NE(cache.find(3), nullptr);
    EXPECT_NE(cache.find(4), nullptr);
    EXPECT_EQ(cache.size(), 3u);
    EXPECT_EQ(cache.bytes(), 300u);

    cache.newGeneration();
    cache.insert(5, "five", 250); // removes 1 and 3, then 4: the oldest first
    EXPECT_EQ(cache.size(), 1u);
    EXPECT_EQ(cache.bytes(), 250u);
    EXPECT_NE(cache.find(5), nullptr);

    cache.newGeneration();
    cache.insert(6, "six", 400); // over the limit alone: kept, and 5 goes
    EXPECT_EQ(cache.size(), 1u);
    EXPECT_EQ(*cache.find(6), "six");
    cache.clear();
    EXPECT_EQ(cache.size(), 0u);
    EXPECT_EQ(cache.bytes(), 0u);
}

TEST(LruCache, WithoutGenerationsKeepsEveryInsertUnderTheLimit)
{
    AfterglowRender::LruCache<int, int> cache(250);
    for (int i = 0; i < 3; ++i)
        cache.insert(i, int(i), 100);
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_EQ(cache.bytes(), 200u);
    EXPECT_EQ(cache.find(0), nullptr);
}

TEST(LruCache, KeepsTheEntriesOfTheCurrentGenerationOverTheLimit)
{
    AfterglowRender::LruCache<int, int> cache(1000);
    cache.newGeneration();
    for (int i = 0; i < 50; ++i)
        cache.insert(i, int(i), 100);
    // One frame that needs 5000 bytes keeps them all.
    EXPECT_EQ(cache.size(), 50u);
    EXPECT_EQ(cache.bytes(), 5000u);
    cache.newGeneration();
    for (int i = 40; i < 45; ++i)
        ASSERT_NE(cache.find(i), nullptr);
    cache.insert(100, 100, 100);
    // The next insert goes back to the limit, and keeps what this frame used.
    EXPECT_EQ(cache.bytes(), 1000u);
    for (int i = 40; i < 45; ++i)
        EXPECT_NE(cache.find(i), nullptr) << i;
    EXPECT_NE(cache.find(100), nullptr);
    EXPECT_NE(cache.find(49), nullptr); // the four newest of the old ones
    EXPECT_EQ(cache.find(45), nullptr);
    // 46 to 48 were not used again: they go, the rest were used in this
    // generation.
    cache.setLimit(200);
    EXPECT_EQ(cache.bytes(), 700u);
    cache.newGeneration();
    cache.setLimit(200);
    EXPECT_EQ(cache.bytes(), 200u);
}

TEST(Readback, EightBitFormatsKeepTheirPremultipliedBytes)
{
    // Two pixels: an opaque red, and a blue at half alpha (premultiplied).
    const char rgba[] = {char(200), 10, 20, char(255), 0, 0, 64, char(128)};
    const char bgra[] = {20, 10, char(200), char(255), 64, 0, 0, char(128)};
    for (auto [format, bytes] : {std::pair{QRhiTexture::RGBA8, rgba}, std::pair{QRhiTexture::BGRA8, bgra}}) {
        QRhiReadbackResult readback = readbackOf(format, 2, 1, QByteArray(bytes, 8));
        const QImage image = WindowRenderer::readbackImage(readback, false, false);
        if (image.isNull()) {
            ADD_FAILURE() << "no image for format " << int(format);
            continue;
        }
        EXPECT_TRUE(readback.data.isEmpty()) << "the image takes the bytes";
        EXPECT_EQ(image.size(), QSize(2, 1));
        EXPECT_EQ(word(image, 0, 0), qRgba(200, 10, 20, 255)) << int(format);
        EXPECT_EQ(word(image, 1, 0), qRgba(0, 0, 64, 128)) << int(format);
    }
}

TEST(Readback, OpaqueSetsAlphaAndKeepsTheShownColours)
{
    // A surface without alpha shows the stored (premultiplied) colour. The
    // bytes are checked as they are: a conversion would set alpha by itself.
    const char bgra[] = {64, 0, 0, char(128)};
    QRhiReadbackResult words = readbackOf(QRhiTexture::BGRA8, 1, 1, QByteArray(bgra, 4));
    const QImage wordImage = WindowRenderer::readbackImage(words, false, true);
    ASSERT_FALSE(wordImage.isNull());
    EXPECT_FALSE(wordImage.hasAlphaChannel());
    if (Q_BYTE_ORDER == Q_LITTLE_ENDIAN) {
        EXPECT_EQ(wordImage.format(), QImage::Format_RGB32);
        EXPECT_EQ(reinterpret_cast<const quint32*>(wordImage.constScanLine(0))[0], 0xff000040u);
    }
    const char rgba[] = {64, 0, 0, char(128)};
    QRhiReadbackResult bytes = readbackOf(QRhiTexture::RGBA8, 1, 1, QByteArray(rgba, 4));
    const QImage byteImage = WindowRenderer::readbackImage(bytes, false, true);
    ASSERT_FALSE(byteImage.isNull());
    EXPECT_EQ(byteImage.format(), QImage::Format_RGBX8888);
    const uchar* pixel = byteImage.constScanLine(0);
    EXPECT_EQ(pixel[0], 64);
    EXPECT_EQ(pixel[1], 0);
    EXPECT_EQ(pixel[2], 0);
    EXPECT_EQ(pixel[3], 0xff);
}

TEST(Readback, YUpFlipsTheRows)
{
    const char rgba[] = {char(255), 0, 0, char(255), 0, char(255), 0, char(255)};
    QRhiReadbackResult readback = readbackOf(QRhiTexture::RGBA8, 1, 2, QByteArray(rgba, 8));
    const QImage image = WindowRenderer::readbackImage(readback, true, false);
    ASSERT_FALSE(image.isNull());
    EXPECT_EQ(word(image, 0, 0), qRgba(0, 255, 0, 255));
    EXPECT_EQ(word(image, 0, 1), qRgba(255, 0, 0, 255));
}

TEST(Readback, TenBitAndFloatFormatsBecomeEightBit)
{
    // A2B10G10R10: R in the low bits.
    const quint32 packed = 1023u | (0u << 10) | (512u << 20) | (3u << 30);
    QRhiReadbackResult tenBit =
        readbackOf(QRhiTexture::RGB10A2, 1, 1, QByteArray(reinterpret_cast<const char*>(&packed), sizeof packed));
    const QImage ten = WindowRenderer::readbackImage(tenBit, false, false);
    ASSERT_FALSE(ten.isNull());
    EXPECT_EQ(ten.format(), QImage::Format_ARGB32_Premultiplied);
    EXPECT_EQ(qRed(word(ten, 0, 0)), 255);
    EXPECT_EQ(qGreen(word(ten, 0, 0)), 0);
    EXPECT_NEAR(qBlue(word(ten, 0, 0)), 128, 1);
    EXPECT_EQ(qAlpha(word(ten, 0, 0)), 255);

    const std::array<qfloat16, 4> halves = {qfloat16(1.0f), qfloat16(0.5f), qfloat16(0.0f), qfloat16(1.0f)};
    QRhiReadbackResult half =
        readbackOf(QRhiTexture::RGBA16F, 1, 1, QByteArray(reinterpret_cast<const char*>(halves.data()), sizeof halves));
    const QImage floats = WindowRenderer::readbackImage(half, false, false);
    ASSERT_FALSE(floats.isNull());
    EXPECT_EQ(qRed(word(floats, 0, 0)), 255);
    EXPECT_NEAR(qGreen(word(floats, 0, 0)), 128, 1);
    EXPECT_EQ(qBlue(word(floats, 0, 0)), 0);

    const std::array<float, 4> singles = {0.0f, 0.5f, 1.0f, 1.0f};
    QRhiReadbackResult single = readbackOf(QRhiTexture::RGBA32F, 1, 1,
                                           QByteArray(reinterpret_cast<const char*>(singles.data()), sizeof singles));
    const QImage wide = WindowRenderer::readbackImage(single, false, false);
    ASSERT_FALSE(wide.isNull());
    EXPECT_EQ(qRed(word(wide, 0, 0)), 0);
    EXPECT_NEAR(qGreen(word(wide, 0, 0)), 128, 1);
    EXPECT_EQ(qBlue(word(wide, 0, 0)), 255);
}

TEST(Readback, OtherFormatsAndShortDataGiveANullImage)
{
    QRhiReadbackResult red = readbackOf(QRhiTexture::R8, 2, 2, QByteArray(4, char(255)));
    EXPECT_TRUE(WindowRenderer::readbackImage(red, false, false).isNull());
    QRhiReadbackResult shortData = readbackOf(QRhiTexture::RGBA8, 2, 2, QByteArray(12, char(255)));
    EXPECT_TRUE(WindowRenderer::readbackImage(shortData, false, false).isNull());
    QRhiReadbackResult empty = readbackOf(QRhiTexture::RGBA8, 0, 0, {});
    EXPECT_TRUE(WindowRenderer::readbackImage(empty, false, false).isNull());
}

class FontRendering : public Render
{
protected:
    void SetUp() override
    {
        if (s_device) {
            saved = s_device->fontSpec();
        }
        Render::SetUp();
    }
    void TearDown() override
    {
        renderer.reset();
        if (s_device) {
            s_device->setFontSpec(saved);
        }
    }
    void mode(Antialiasing aa, float gamma = 1.0f, Hinting hinting = Hinting::Light)
    {
        FontSpec spec = saved;
        spec.antialiasing = aa;
        spec.gamma = gamma;
        spec.hinting = hinting;
        s_device->setFontSpec(spec);
        const auto& metrics = renderer->fonts().fonts->metrics();
        cw = metrics.cellWidth;
        ch = metrics.cellHeight;
        terminal->resize(Cols, Rows, cw, ch);
    }
    QImage sample(const std::string& text = " MWi Il -> fi", const std::string& colors = "255;255;255;48;2;0;0;0")
    {
        return render("\x1b[?25l\x1b[H\x1b#5\x1b[0;38;2;" + colors + "m\x1b[2J" + text);
    }
    static int coloredEdges(const QImage& image)
    {
        int n = 0;
        for (int y = 0; y < image.height(); ++y) {
            for (int x = 0; x < image.width(); ++x) {
                const QRgb c = image.pixel(x, y);
                n += qRed(c) != qGreen(c) || qGreen(c) != qBlue(c);
            }
        }
        return n;
    }
    FontSpec saved;
};

TEST_F(FontRendering, ModesAndHintingProduceTheRequestedCoverage)
{
    for (const auto hint : {Hinting::None, Hinting::Light, Hinting::Full}) {
        for (const auto aa : {Antialiasing::None, Antialiasing::Grayscale, Antialiasing::Rgb, Antialiasing::Bgr}) {
            mode(aa, 1.0f, hint);
            const QImage img = sample();
            // One mode failing does not hide the others.
            EXPECT_FALSE(img.isNull());
            if (img.isNull())
                continue;
            int ink = 0, intermediate = 0, translucent = 0;
            for (int y = 0; y < img.height(); ++y) {
                for (int x = 0; x < img.width(); ++x) {
                    const QRgb c = img.pixel(x, y);
                    translucent += qAlpha(c) != 255;
                    ink += qRed(c) > 0;
                    intermediate += qRed(c) > 0 && qRed(c) < 255;
                }
            }
            EXPECT_EQ(translucent, 0);
            EXPECT_GT(ink, 0);
            if (aa == Antialiasing::None) {
                EXPECT_EQ(intermediate, 0);
            } else {
                EXPECT_GT(intermediate, 0);
            }
            if (aa == Antialiasing::Rgb || aa == Antialiasing::Bgr) {
                EXPECT_GT(coloredEdges(img), 0);
            } else {
                EXPECT_EQ(coloredEdges(img), 0);
            }
        }
    }
}

TEST_F(FontRendering, BgrReversesRedAndBlueCoverage)
{
    mode(Antialiasing::Rgb);
    const QImage rgb = sample();
    mode(Antialiasing::Bgr);
    const QImage bgr = sample();
    ASSERT_EQ(rgb.size(), bgr.size());
    EXPECT_GT(coloredEdges(rgb), 0);
    // A count and the first pixel that differs, not a failure for each pixel.
    int mismatches = 0;
    QPoint first;
    for (int y = 0; y < rgb.height(); ++y) {
        for (int x = 0; x < rgb.width(); ++x) {
            const QRgb a = rgb.pixel(x, y), b = bgr.pixel(x, y);
            if (qRed(a) == qBlue(b) && qGreen(a) == qGreen(b) && qBlue(a) == qRed(b))
                continue;
            if (mismatches++ == 0)
                first = QPoint(x, y);
        }
    }
    EXPECT_EQ(mismatches, 0) << "first at " << first.x() << "," << first.y() << ": rgb " << std::hex << rgb.pixel(first)
                             << " bgr " << bgr.pixel(first);
}

TEST_F(FontRendering, SubpixelCompositesEachChannelOverColoredBackgrounds)
{
    for (const auto aa : {Antialiasing::Rgb, Antialiasing::Bgr}) {
        for (const float gamma : {1.0f, 1.6f}) {
            mode(aa, gamma);
            const QImage coverage = sample();
            const QImage colored = sample(" MWi Il -> fi", "220;90;40;48;2;30;120;200");
            EXPECT_EQ(coverage.size(), colored.size());
            if (coverage.size() != colored.size())
                continue;
            // The text has ink, with channels that differ at its edges: a
            // sample without text would match the background everywhere.
            EXPECT_GT(coloredEdges(coverage), 0);
            int mismatches = 0;
            QPoint first;
            for (int y = 0; y < colored.height(); ++y) {
                for (int x = 0; x < colored.width(); ++x) {
                    const QRgb c = coverage.pixel(x, y), actual = colored.pixel(x, y);
                    const bool near = std::abs(qRed(actual) - (30 + (220 - 30) * qRed(c) / 255.0)) <= 2
                        && std::abs(qGreen(actual) - (120 + (90 - 120) * qGreen(c) / 255.0)) <= 2
                        && std::abs(qBlue(actual) - (200 + (40 - 200) * qBlue(c) / 255.0)) <= 2
                        && qAlpha(actual) == 255;
                    if (!near && mismatches++ == 0)
                        first = QPoint(x, y);
                }
            }
            EXPECT_EQ(mismatches, 0) << "first at " << first.x() << "," << first.y() << ": coverage " << std::hex
                                     << coverage.pixel(first) << " composited " << colored.pixel(first);
        }
    }
}

TEST_F(FontRendering, GammaChangesCoverageButLeavesMonochromeBinary)
{
    for (const auto aa : {Antialiasing::Grayscale, Antialiasing::Rgb, Antialiasing::None}) {
        mode(aa);
        // Isolate one glyph: coverage gamma is applied before overlapping
        // glyphs are composited, so it is not a power of the final pixel.
        const QImage normal = sample(" M ");
        mode(aa, 2.0f);
        const QImage stronger = sample(" M ");
        EXPECT_EQ(normal.size(), stronger.size());
        if (normal.size() != stronger.size())
            continue;
        int changed = 0, mismatches = 0;
        QPoint first;
        const auto near = [](int value, int base) {
            return std::abs(value - 255 * std::sqrt(base / 255.0)) <= 2;
        };
        for (int y = 0; y < normal.height(); ++y) {
            for (int x = 0; x < normal.width(); ++x) {
                const QRgb a = normal.pixel(x, y), b = stronger.pixel(x, y);
                changed += a != b;
                if (!(near(qRed(b), qRed(a)) && near(qGreen(b), qGreen(a)) && near(qBlue(b), qBlue(a)))
                    && mismatches++ == 0)
                    first = QPoint(x, y);
            }
        }
        EXPECT_EQ(mismatches, 0) << "first at " << first.x() << "," << first.y() << ": gamma 1 " << std::hex
                                 << normal.pixel(first) << " gamma 2 " << stronger.pixel(first);
        if (aa == Antialiasing::None) {
            EXPECT_EQ(changed, 0);
        } else {
            EXPECT_GT(changed, 0);
        }
    }
}

TEST_F(FontRendering, SubpixelFallbackTracksShadersAndTranslucencyWithoutSnapshotChanges)
{
    const QImage gray = sample();
    mode(Antialiasing::Rgb);
    const QImage lcd = sample();
    EXPECT_GT(coloredEdges(lcd), 0);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.rect = QRect(QPoint(), lcd.size());
    pane.params.focused = true;
    auto redraw = [&] {
        return renderer->renderToImage(lcd.size(), {pane}, {}, packRgba(0, 0, 0));
    };
    for (int layer = 0; layer < 3; ++layer) {
        ShaderChains chains;
        if (layer == 0)
            chains.text = {ShaderProgram::passthrough()};
        if (layer == 1)
            chains.pane = {ShaderProgram::passthrough()};
        if (layer == 2)
            chains.window = {ShaderProgram::passthrough()};
        renderer->setShaderChains(chains);
        EXPECT_TRUE(redraw() == gray) << "layer " << layer;
        renderer->setShaderChains({});
        EXPECT_TRUE(redraw() == lcd) << "layer " << layer;
    }
    renderer->setTranslucent(true);
    EXPECT_TRUE(redraw() == gray);
    renderer->setTranslucent(false);
    EXPECT_TRUE(redraw() == lcd);
    pane.params.backgroundAlpha = 150;
    // Explicit cell backgrounds are opaque, but the pane still requests the
    // fallback. This also checks cached instances after an opacity change.
    EXPECT_TRUE(redraw() == gray);
    pane.params.backgroundAlpha = 255;
    EXPECT_TRUE(redraw() == lcd);
}

TEST_F(FontRendering, DockTextKeepsSubpixelUnderShadersButNotWhenTranslucent)
{
    // Docks draw into the window after the chains, so no chain resamples
    // their text: it stays subpixel under the text, pane and window chains
    // and the overview. A translucent window has no opaque target, so the
    // docks fall back too.
    mode(Antialiasing::Rgb);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[0;38;2;255;255;255;48;2;0;0;0m\x1b[2J MWi Il -> fi");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    const QSize size(Cols * cw, (Rows + 1) * ch);
    const QRect dockRect(0, Rows * ch, Cols * cw, ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(0, 0, Cols * cw, Rows * ch);
    WindowRenderer::Pane dock{&dockSnapshot, {}};
    dock.params.rect = dockRect;
    dock.params.contentOrigin = dockRect.topLeft();
    auto dockEdges = [&] {
        renderer->setDocks({dock});
        return coloredEdges(renderer->renderToImage(size, {pane}, {}, packRgba(0, 0, 0)).copy(dockRect));
    };
    EXPECT_GT(dockEdges(), 0);
    for (int layer = 0; layer < 4; ++layer) {
        ShaderChains chains;
        if (layer == 0)
            chains.text = {ShaderProgram::passthrough()};
        if (layer == 1)
            chains.pane = {ShaderProgram::passthrough()};
        if (layer == 2)
            chains.window = {ShaderProgram::passthrough()};
        if (layer == 3)
            chains.overview = {ShaderProgram::passthrough()};
        renderer->setShaderChains(chains);
        renderer->setOverview(layer == 3 ? overviewAt(true, 1.0f, 0.0f, Clock::now()) : WindowRenderer::Overview{});
        SCOPED_TRACE(layer);
        EXPECT_GT(dockEdges(), 0);
    }
    renderer->setOverview({});
    renderer->setShaderChains({});
    renderer->setTranslucent(true);
    EXPECT_EQ(dockEdges(), 0);
    renderer->setTranslucent(false);
    EXPECT_GT(dockEdges(), 0);
}

TEST_F(FontRendering, PaneDockTextIsSubpixelOnlyWithoutChains)
{
    // A pane dock is part of its pane: a chain that resamples the pane
    // resamples its docks too, so their text falls back to grayscale under
    // any chain (layer, pane, window, overview) and in a translucent window,
    // and is subpixel otherwise.
    mode(Antialiasing::Rgb);
    terminal->feed("\x1b[?25l\x1b[2J");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[0;38;2;255;255;255;48;2;0;0;0m\x1b[2J MWi Il -> fi");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    const QSize size(Cols * cw, Rows * ch);
    const QRect dockRect(0, (Rows - 1) * ch, Cols * cw, ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.docks.push_back({&dockSnapshot, dockRect});
    auto dockEdges = [&] {
        return coloredEdges(renderer->renderToImage(size, {pane}, {}, packRgba(0, 0, 0)).copy(dockRect));
    };
    EXPECT_GT(dockEdges(), 0);
    for (int layer = 0; layer < 5; ++layer) {
        ShaderChains chains;
        if (layer == 0)
            chains.background = {ShaderProgram::passthrough()};
        if (layer == 1)
            chains.text = {ShaderProgram::passthrough()};
        if (layer == 2)
            chains.pane = {ShaderProgram::passthrough()};
        if (layer == 3)
            chains.window = {ShaderProgram::passthrough()};
        if (layer == 4)
            chains.overview = {ShaderProgram::passthrough()};
        renderer->setShaderChains(chains);
        renderer->setOverview(layer == 4 ? overviewAt(true, 1.0f, 0.0f, Clock::now()) : WindowRenderer::Overview{});
        SCOPED_TRACE(layer);
        EXPECT_EQ(dockEdges(), 0);
    }
    renderer->setOverview({});
    renderer->setShaderChains({});
    EXPECT_GT(dockEdges(), 0);
    renderer->setTranslucent(true);
    EXPECT_EQ(dockEdges(), 0);
    renderer->setTranslucent(false);
    EXPECT_GT(dockEdges(), 0);
}

TEST_F(FontRendering, IconsAndScaledTextWorkInEveryMode)
{
    for (const auto aa : {Antialiasing::None, Antialiasing::Grayscale, Antialiasing::Rgb, Antialiasing::Bgr}) {
        mode(aa);
        if (!hasGlyph(*renderer->fonts().fonts, U'\uf015'))
            GTEST_SKIP() << "no font with Nerd Font icons";
        const QImage icon = sample(" \uf015 ");
        int ink = 0;
        for (int y = 0; y < ch; ++y) {
            for (int x = cw; x < cw * 3; ++x) {
                ink += qRed(icon.pixel(x, y)) != 0;
            }
        }
        EXPECT_GT(ink, 0);
        const QImage scaled = sample("\x1b#6 WMi");
        EXPECT_EQ(coloredEdges(scaled) > 0, aa == Antialiasing::Rgb || aa == Antialiasing::Bgr);
        EXPECT_FALSE(scaled == sample(" WMi"));
    }
}

TEST_F(FontRendering, SubpixelColorRunsRespectFaintTextAndWhiteBackgrounds)
{
    mode(Antialiasing::Rgb);
    const QImage white = sample(" MMMM", "255;255;255;48;2;0;0;0");
    const QImage black = sample(" MMMM", "0;0;0;48;2;255;255;255");
    ASSERT_EQ(white.size(), black.size());
    int mismatches = 0;
    QPoint first;
    for (int y = 0; y < white.height(); ++y) {
        for (int x = 0; x < white.width(); ++x) {
            const QRgb a = white.pixel(x, y), b = black.pixel(x, y);
            const bool inverse = std::abs(qRed(a) + qRed(b) - 255) <= 1 && std::abs(qGreen(a) + qGreen(b) - 255) <= 1
                && std::abs(qBlue(a) + qBlue(b) - 255) <= 1;
            if (!inverse && mismatches++ == 0)
                first = QPoint(x, y);
        }
    }
    EXPECT_EQ(mismatches, 0) << "first at " << first.x() << "," << first.y() << ": white " << std::hex
                             << white.pixel(first) << " black " << black.pixel(first);
    const QImage mixed = sample(" \x1b[31mM\x1b[32mM\x1b[34mM\x1b[2mM");
    const QImage plain = sample(" \x1b[34mMMMM");
    int redInk = 0, greenInk = 0, blueInk = 0, faintInk = 0;
    // The blue cell matches the plain one: a count and the first pixel that
    // differs.
    int differ = 0;
    QPoint firstDiffer;
    for (int y = 0; y < ch; ++y) {
        for (int x = 0; x < cw; ++x) {
            redInk += qRed(mixed.pixel(cw + x, y));
            greenInk += qGreen(mixed.pixel(2 * cw + x, y));
            blueInk += qBlue(mixed.pixel(3 * cw + x, y));
            faintInk += qBlue(mixed.pixel(4 * cw + x, y));
            if (mixed.pixel(3 * cw + x, y) != plain.pixel(3 * cw + x, y) && differ++ == 0)
                firstDiffer = QPoint(3 * cw + x, y);
        }
    }
    EXPECT_EQ(differ, 0) << "first at " << firstDiffer.x() << "," << firstDiffer.y() << ": " << std::hex
                         << mixed.pixel(firstDiffer) << " against " << plain.pixel(firstDiffer);
    EXPECT_GT(redInk, 0);
    EXPECT_GT(greenInk, 0);
    EXPECT_GT(blueInk, faintInk);
    EXPECT_GT(faintInk, 0);
}

TEST_F(FontRendering, ColorEmojiBypassAntialiasingAndGamma)
{
    FontSet& fonts = *renderer->fonts().fonts;
    if (!fonts.face(fonts.faceFor(U'🙂', StyleSlot::Regular, true)).color) {
        GTEST_SKIP() << "no color emoji font";
    }
    const QImage original = sample(" 🙂 ");
    // Colour ink, which the white on black sample has only from the emoji.
    EXPECT_GT(coloredEdges(original), 0);
    for (const auto aa : {Antialiasing::None, Antialiasing::Grayscale, Antialiasing::Rgb, Antialiasing::Bgr}) {
        mode(aa, 2.0f);
        EXPECT_TRUE(sample(" 🙂 ") == original);
    }
}

TEST_F(FontRendering, SubpixelCoverageWorksAtFractionalAndHighDpi)
{
    for (const double dpr : {1.25, 2.0}) {
        renderer->setDevicePixelRatio(dpr);
        mode(Antialiasing::Rgb);
        const QImage lcd = sample();
        EXPECT_GT(coloredEdges(lcd), 0);
        mode(Antialiasing::Grayscale);
        const QImage gray = sample();
        EXPECT_EQ(coloredEdges(gray), 0);
        EXPECT_EQ(gray.size(), lcd.size());
    }
}

TEST_F(Render, EmptyScreenIsBackground)
{
    // A green clear: the background is the grid's.
    const QImage img = render("\x1b[?25l", true, 255, 0xFF00FF00u);
    ASSERT_FALSE(img.isNull());
    EXPECT_EQ(img.size(), QSize(Cols * cw, Rows * ch));
    EXPECT_PIXEL(img, QPoint(0, 0), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, cellCenter(Cols - 1, Rows - 1), rgb(snapshot.defaultBg));
}

TEST_F(Render, TranslucentBackgroundKeepsItsAlpha)
{
    // The pane background over the translucent clear colour must not
    // compound: 0.9 stays 0.9, not 0.99. Text stays opaque.
    const QImage img = render("\x1b[?25l\u2588", true, 230);
    EXPECT_NEAR(qAlpha(img.pixel(cellCenter(5, 2))), 230, 2);
    EXPECT_EQ(qAlpha(img.pixel(cellCenter(0, 0))), 255);
}

TEST_F(Render, TruecolorBackgroundFillsCells)
{
    const QImage img = render("\x1b[?25l\x1b[48;2;200;30;60m  \x1b[0m");
    EXPECT_PIXEL(img, QPoint(0, 0), qRgb(200, 30, 60));
    EXPECT_PIXEL(img, QPoint(2 * cw - 1, ch - 1), qRgb(200, 30, 60));
    EXPECT_PIXEL(img, cellCenter(2, 0), rgb(snapshot.defaultBg));
}

TEST_F(Render, BlockSpritesCoverTheirCell)
{
    // Full block, upper half, lower half, in a known foreground.
    const QImage img = render("\x1b[?25l\x1b[38;2;10;220;90m█▀▄");
    const QRgb fg = qRgb(10, 220, 90);
    const QRgb bg = rgb(snapshot.defaultBg);
    EXPECT_PIXEL(img, QPoint(0, 0), fg);
    EXPECT_PIXEL(img, QPoint(cw - 1, ch - 1), fg);
    EXPECT_PIXEL(img, QPoint(cw + cw / 2, 1), fg);
    EXPECT_PIXEL(img, QPoint(cw + cw / 2, ch - 2), bg);
    EXPECT_PIXEL(img, QPoint(2 * cw + cw / 2, 1), bg);
    EXPECT_PIXEL(img, QPoint(2 * cw + cw / 2, ch - 2), fg);
}

TEST_F(Render, LegacyComputingSpritesFillTheirParts)
{
    // Symbols for Legacy Computing and its Supplement, drawn to the cell:
    // a sample of each family, checked at the centres of its parts.
    const QRgb fg = qRgb(240, 240, 240);
    std::u32string text =
        U"\U0001FB00\U0001FB3B\U0001CD00\U0001CDE5\U0001FB3C\U0001FB41\U0001FB6C\U0001FB68"
        U"\U0001CEA0\U0001CE95\U0001FB82\U0001CC2F\U0001FB8C\U0001FBA2\U0001FB70\U0001FBE6";
    std::string utf8;
    for (char32_t cp : text) {
        utf8 += QString::fromUcs4(&cp, 1).toStdString();
    }
    const QImage img = render("\x1b[?25l\x1b[38;2;240;240;240m" + utf8);
    const QRgb bg = rgb(snapshot.defaultBg);
    // fx and fy are fractions of the cell. Lit: nearer the foreground.
    auto lit = [&](int cell, double fx, double fy) {
        const QRgb p = img.pixel(int(cell * cw + fx * cw), int(fy * ch));
        auto dist = [&](QRgb q) {
            return std::abs(qRed(p) - qRed(q)) + std::abs(qGreen(p) - qGreen(q)) + std::abs(qBlue(p) - qBlue(q));
        };
        return dist(fg) < dist(bg);
    };
    // A grid's part centres, bit 0 at the upper left, row by row.
    auto expectGrid = [&](int cell, unsigned mask, int cols, int rows) {
        for (int i = 0; i < cols * rows; ++i) {
            EXPECT_EQ(lit(cell, (i % cols + 0.5) / cols, (i / cols + 0.5) / rows), bool(mask & (1u << i)))
                << "cell " << cell << " part " << i;
        }
    };
    expectGrid(0, 0b000001, 2, 3); // U+1FB00 BLOCK SEXTANT-1
    expectGrid(1, 0b111110, 2, 3); // U+1FB3B BLOCK SEXTANT-23456
    expectGrid(2, 0b00000100, 2, 4); // U+1CD00 BLOCK OCTANT-3
    expectGrid(3, 0b11111110, 2, 4); // U+1CDE5 BLOCK OCTANT-2345678
    // U+1FB3C: lower left, from the lower third of the left edge to the
    // centre of the bottom edge.
    EXPECT_TRUE(lit(4, 0.05, 0.95));
    EXPECT_FALSE(lit(4, 0.5, 0.5));
    EXPECT_FALSE(lit(4, 0.45, 0.75));
    // U+1FB41: lower right, cut off from the upper third of the left edge to
    // the centre of the top edge.
    EXPECT_FALSE(lit(5, 0.05, 0.05));
    EXPECT_TRUE(lit(5, 0.5, 0.5));
    EXPECT_TRUE(lit(5, 0.6, 0.05));
    // U+1FB6C left triangle to the centre; U+1FB68 the three others.
    EXPECT_TRUE(lit(6, 0.1, 0.5));
    EXPECT_FALSE(lit(6, 0.9, 0.5));
    EXPECT_FALSE(lit(6, 0.5, 0.1));
    EXPECT_FALSE(lit(7, 0.1, 0.5));
    EXPECT_TRUE(lit(7, 0.9, 0.5));
    EXPECT_TRUE(lit(7, 0.5, 0.1));
    EXPECT_TRUE(lit(7, 0.5, 0.9));
    expectGrid(8, 0b1100000000000000, 4, 4); // U+1CEA0 right half, lower quarter
    expectGrid(9, 0b0000000000100000, 4, 4); // U+1CE95 a sixteenth
    expectGrid(10, 0b00000011, 2, 4); // U+1FB82 UPPER ONE QUARTER BLOCK: the first of four rows
    // U+1CC2F separated quadrants: all four parts, with gaps between them
    // and at the edges of the cell.
    expectGrid(11, 0b1111, 2, 2);
    EXPECT_FALSE(lit(11, 0.5, 0.5));
    EXPECT_FALSE(lit(11, 0.0, 0.25));
    // U+1FB8C left half medium shade: half coverage.
    EXPECT_PIXEL_NEAR(img, QPoint(12 * cw + cw / 4, ch / 2),
                      qRgb((qRed(fg) + qRed(bg)) / 2, (qGreen(fg) + qGreen(bg)) / 2, (qBlue(fg) + qBlue(bg)) / 2), 60);
    EXPECT_FALSE(lit(12, 0.75, 0.5));
    // U+1FBA2 a line from the middle of the left edge to the centre of the
    // bottom edge.
    EXPECT_FALSE(lit(13, 0.75, 0.25));
    EXPECT_FALSE(lit(13, 0.1, 0.1));
    // U+1FB70 VERTICAL ONE EIGHTH BLOCK-2: the second of eight columns.
    {
        const int x0 = int(std::lround(cw / 8.0));
        const int x1 = int(std::lround(cw * 2 / 8.0));
        ASSERT_GT(x1, x0);
        EXPECT_PIXEL(img, QPoint(13 * cw + cw + x0, ch / 2), fg);
        EXPECT_PIXEL(img, QPoint(13 * cw + cw + x1, ch / 2), bg);
    }
    // U+1FBE6 middle left quarter.
    EXPECT_TRUE(lit(15, 0.25, 0.5));
    EXPECT_FALSE(lit(15, 0.25, 0.1));
    EXPECT_FALSE(lit(15, 0.75, 0.5));
}

TEST_F(Render, LegacyComputingDiagonalsMeetTheBoxDrawingLines)
{
    // U+2500, then U+1FBA2 and U+1FBA3, then U+2500: the diagonals start at
    // the middle of the edge, where the horizontal line ends.
    const QImage img = render("\x1b[?25l\x1b[38;2;240;240;240m─\U0001FBA2\U0001FBA3─");
    const QRgb fg = qRgb(240, 240, 240);
    int row = -1;
    for (int y = 0; y < ch && row < 0; ++y) {
        if (img.pixel(cw / 2, y) == fg)
            row = y;
    }
    ASSERT_GE(row, 0);
    // At the edge, each diagonal covers the row of the horizontal line (in
    // part: the steep line is antialiased) and nothing above it.
    const int bg = qGray(rgb(snapshot.defaultBg));
    for (const int x : {cw, 3 * cw - 1}) {
        EXPECT_GT(qGray(img.pixel(x, row)), bg + 40) << "column " << x;
        EXPECT_LE(qGray(img.pixel(x, row - 2)), bg + 6) << "column " << x;
    }
}

TEST_F(Render, ScaledLegacyComputingSpritesKeepTheirParts)
{
    // A 2x2 OSC 66 block draws the sprite at twice the size.
    const QImage img = render("\x1b[?25l\x1b[38;2;240;240;240m\x1b]66;s=2;\U0001FB00\U0001CD00\x07");
    const QRgb fg = qRgb(240, 240, 240);
    const QRgb bg = rgb(snapshot.defaultBg);
    // fx and fy are fractions of the 2x2 block.
    auto at = [&](int block, double fx, double fy) {
        return QPoint(int((2 * block + 2 * fx) * cw), int(2 * fy * ch));
    };
    EXPECT_PIXEL(img, at(0, 0.25, 1 / 6.0), fg); // U+1FB00 BLOCK SEXTANT-1: the upper left part
    EXPECT_PIXEL(img, at(0, 0.75, 1 / 6.0), bg);
    EXPECT_PIXEL(img, at(0, 0.25, 0.5), bg);
    EXPECT_PIXEL(img, at(1, 0.25, 3 / 8.0), fg); // U+1CD00 BLOCK OCTANT-3: second row, left
    EXPECT_PIXEL(img, at(1, 0.25, 1 / 8.0), bg);
    EXPECT_PIXEL(img, at(1, 0.75, 3 / 8.0), bg);
}

TEST_F(Render, InverseSwapsColours)
{
    const QImage img = render("\x1b[?25l\x1b[7m \x1b[0m");
    EXPECT_PIXEL(img, cellCenter(0, 0), rgb(snapshot.defaultFg));
}

TEST_F(Render, FocusedBlockCursorFillsItsCell)
{
    const QImage img = render("\x1b[2 q\x1b[2;3H");
    EXPECT_NE(img.pixel(cellCenter(2, 1)), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, cellCenter(3, 1), rgb(snapshot.defaultBg));
}

TEST_F(Render, OwnedCursorBlinkOverridesInvalidateCachedFramesAndRestoreTerminalMode)
{
    for (int terminalStyle : {1, 2}) {
        render("\x1b[" + std::to_string(terminalStyle) + " q");
        WindowRenderer::Pane pane{&snapshot, {}};
        const QSize size(Cols * cw, Rows * ch);
        pane.params.rect = QRect(QPoint(), size);
        pane.params.focused = true;
        pane.params.cursorBlinkOn = false;
        auto draw = [&] {
            return renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg).pixel(cellCenter(0, 0));
        };
        pane.params.cursorBlinkOverride = 0;
        EXPECT_NE(draw(), rgb(snapshot.defaultBg));
        pane.params.cursorBlinkOverride = 1;
        EXPECT_EQ(draw(), rgb(snapshot.defaultBg));
        pane.params.cursorBlinkOverride = -1;
        if (terminalStyle == 1)
            EXPECT_EQ(draw(), rgb(snapshot.defaultBg));
        else
            EXPECT_NE(draw(), rgb(snapshot.defaultBg));
    }
}

TEST_F(Render, ScaledBlockFillsItsCells)
{
    // OSC 66 s=2 with a full block: 2x2 cells of foreground.
    const QImage img = render("\x1b[?25l\x1b[38;2;250;120;20m\x1b]66;s=2;\u2588\x07");
    const QRgb fg = qRgb(250, 120, 20);
    EXPECT_PIXEL(img, cellCenter(0, 0), fg);
    EXPECT_PIXEL(img, cellCenter(1, 1), fg);
    EXPECT_PIXEL(img, QPoint(2 * cw - 1, 2 * ch - 1), fg);
    EXPECT_PIXEL(img, cellCenter(2, 0), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, cellCenter(0, 2), rgb(snapshot.defaultBg));
}

TEST_F(Render, DoubleSizeLines)
{
    const QRgb fg = qRgb(30, 200, 240);
    // Double width: one cell's block covers two cells of one row.
    QImage img = render("\x1b[?25l\x1b[38;2;30;200;240m\x1b#6\u2588");
    EXPECT_PIXEL(img, cellCenter(0, 0), fg);
    EXPECT_PIXEL(img, cellCenter(1, 0), fg);
    EXPECT_PIXEL(img, cellCenter(2, 0), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, cellCenter(0, 1), rgb(snapshot.defaultBg));
    // Double height: top and bottom halves make a 2x2 block across two rows.
    img = render("\x1b[2J\x1b[H\x1b#3\u2588\r\n\x1b#4\u2588");
    EXPECT_PIXEL(img, cellCenter(1, 0), fg);
    EXPECT_PIXEL(img, cellCenter(0, 1), fg);
    EXPECT_PIXEL(img, cellCenter(2, 1), rgb(snapshot.defaultBg));
}

TEST_F(Render, KittyImageIsTopDown)
{
    // A 2x2 image: red, green / blue, white, scaled over 2x2 cells. Its first
    // row must land at the top (an earlier bug drew images upside down).
    const std::string rgba("\xff\x00\x00\xff\x00\xff\x00\xff\x00\x00\xff\xff\xff\xff\xff\xff", 16);
    const std::string enc = AfterglowProto::base64Encode(rgba);
    const QImage img = render("\x1b[?25l\x1b[2;2H\x1b_Ga=T,f=32,s=2,v=2,c=2,r=2,q=2;" + enc + "\x1b\\");
    // With c and r the square keeps its aspect, centred in the 2x2 cells at
    // (1, 1). Each image pixel is a quarter of it; sample their centres. The
    // image is filtered, so points off texel centres blend a little.
    const int side = std::min(2 * cw, 2 * ch);
    const int left = cw + (2 * cw - side) / 2, top = ch + (2 * ch - side) / 2;
    auto quarter = [&](int qx, int qy) {
        return QPoint(left + side * (2 * qx + 1) / 4, top + side * (2 * qy + 1) / 4);
    };
    EXPECT_PIXEL_NEAR(img, quarter(0, 0), qRgb(255, 0, 0), 40);
    EXPECT_PIXEL_NEAR(img, quarter(1, 0), qRgb(0, 255, 0), 40);
    EXPECT_PIXEL_NEAR(img, quarter(0, 1), qRgb(0, 0, 255), 40);
    EXPECT_PIXEL_NEAR(img, quarter(1, 1), qRgb(255, 255, 255), 40);
    EXPECT_PIXEL(img, cellCenter(0, 0), rgb(snapshot.defaultBg));
    // The cells' rows above and below the square, and their columns left and
    // right of it, stay empty: sampled only where the inset leaves a pixel.
    if (top > ch)
        EXPECT_PIXEL(img, QPoint(left + side / 4, ch), rgb(snapshot.defaultBg));
    if (top + side < 3 * ch)
        EXPECT_PIXEL(img, QPoint(left + side / 4, 3 * ch - 1), rgb(snapshot.defaultBg));
    if (left > cw)
        EXPECT_PIXEL(img, QPoint(cw, top + side / 4), rgb(snapshot.defaultBg));
    if (left + side < 3 * cw)
        EXPECT_PIXEL(img, QPoint(3 * cw - 1, top + side / 4), rgb(snapshot.defaultBg));
}

TEST_F(Render, KittyImagePillarboxedInItsCells)
{
    // A square over four cells of one row, which are wider than tall: kept
    // square, centred, with empty columns at both sides.
    if (4 * cw - ch < 4)
        GTEST_SKIP() << "the cells of this font leave no columns at the sides";
    const QImage img = render("\x1b[?25l\x1b_Ga=T,f=32,s=1,v=1,c=4,r=1,q=2;/wAA/w==\x1b\\");
    const int left = (4 * cw - ch) / 2;
    EXPECT_PIXEL(img, QPoint(left / 2, ch / 2), rgb(snapshot.defaultBg));
    EXPECT_PIXEL_NEAR(img, QPoint(2 * cw, ch / 2), qRgb(255, 0, 0), 40);
    EXPECT_PIXEL(img, QPoint(4 * cw - 1 - left / 2, ch / 2), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, cellCenter(4, 0), rgb(snapshot.defaultBg));
}

TEST_F(Render, ALetterboxedKittyImageCutByAScrollRegionKeepsWhatShows)
{
    // A square over one column and two rows, letterboxed, at the top of a
    // scroll region of rows 1 to 3. SU 1 moves it up a row: its top part
    // leaves the region, and the part that stays is drawn where it was,
    // one row higher, from the region's top.
    const int inset = (2 * ch - cw) / 2;
    if (inset < 2 || inset + cw - ch < 4)
        GTEST_SKIP() << "the cells of this font leave no letterbox to cut";
    const QImage img = render("\x1b[?25l\x1b[1;1H\x1b_Ga=T,f=32,s=1,v=1,c=1,r=2,C=1,q=2;/wAA/w==\x1b\\\x1b[1;3r\x1b[S");
    // Before the move the square was at inset .. inset + cw: now ch higher.
    const int bottom = inset + cw - ch;
    EXPECT_PIXEL_NEAR(img, QPoint(cw / 2, bottom / 2), qRgb(255, 0, 0), 40);
    EXPECT_PIXEL(img, QPoint(cw / 2, bottom + 2), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, QPoint(cw + cw / 2, bottom / 2), rgb(snapshot.defaultBg));
}

TEST_F(Render, AKittyAnimationDrawsItsNextFrame)
{
    // One red pixel over a cell, then a green frame 100 ms later, running.
    terminal->feed(
        "\x1b[?25l\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1,i=10,C=1,q=2;/wAA/w==\x1b\\"
        "\x1b_Ga=f,f=32,s=1,v=1,i=10,z=100,q=2;AP8A/w==\x1b\\"
        "\x1b_Ga=a,i=10,r=1,z=40,q=2\x1b\\\x1b_Ga=a,i=10,s=3,v=1,q=2\x1b\\");
    terminal->advanceAnimations(1000); // starts the clock on frame 0
    snapshot.capture(*terminal);
    EXPECT_PIXEL_NEAR(draw(), cellCenter(0, 0), qRgb(255, 0, 0), 40);
    terminal->advanceAnimations(1041);
    snapshot.capture(*terminal);
    EXPECT_PIXEL_NEAR(draw(), cellCenter(0, 0), qRgb(0, 255, 0), 40);
    terminal->advanceAnimations(1141);
    snapshot.capture(*terminal);
    EXPECT_PIXEL_NEAR(draw(), cellCenter(0, 0), qRgb(255, 0, 0), 40);
}

TEST_F(Render, SizedTextKeepsItsBlockWhenCharactersAreInsertedOrDeleted)
{
    // OSC 66 w=2: one cell of text over two columns, in one row. ICH and DCH
    // move it along the row: the snapshot keeps it a block at its new place.
    auto blockAt = [&](int x) {
        snapshot.capture(*terminal);
        const SnapshotCell& head = snapshot.at(x, 0);
        return head.mcScale == 1 && head.mcWidth == 2 && head.mcDx == 0 && snapshot.at(x + 1, 0).mcScale == 1
            && snapshot.at(x + 1, 0).mcDx == 1;
    };
    terminal->feed("\x1b[?25l\x1b]66;w=2;A\x07");
    ASSERT_TRUE(blockAt(0));
    terminal->feed("\x1b[1;1H\x1b[3@");
    EXPECT_TRUE(blockAt(3));
    EXPECT_EQ(snapshot.at(0, 0).mcScale, 0);
    terminal->feed("\x1b[1;1H\x1b[2P");
    EXPECT_TRUE(blockAt(1));
    EXPECT_EQ(snapshot.at(3, 0).mcScale, 0);
}

TEST_F(Render, IndexedImagesTakeTheColoursOfThePane)
{
    // kitty f=8 and f=16: palette indices, drawn in the pane's colours.
    using AfterglowProto::base64Encode;
    const std::string red = "\x1b]4;1;rgb:ff/00/00\x1b\\";
    // Four 1x1 images, one cell each, side by side: palette 1, the cursor
    // colour (252), palette 1 at alpha 0 (f=16), the default background (248).
    std::string bytes = "\x1b[?25l" + red + "\x1b]12;rgb:12/34/56\x1b\\\x1b[1;1H";
    // Selection and cursor text colours of their own, so that 250, 251 and
    // 253 differ from the defaults and from each other.
    bytes += "\x1b]17;rgb:20/40/60\x1b\\\x1b]19;rgb:60/40/20\x1b\\\x1b]21;cursor_text=#0a141e\x1b\\";
    bytes += "\x1b_Ga=T,f=8,s=1,v=1,c=1,r=1,q=2;" + base64Encode(std::string("\x01", 1)) + "\x1b\\";
    bytes += "\x1b[1;2H\x1b_Ga=T,f=8,s=1,v=1,c=1,r=1,q=2;" + base64Encode(std::string("\xfc", 1)) + "\x1b\\";
    bytes += "\x1b[1;3H\x1b_Ga=T,f=16,s=1,v=1,c=1,r=1,q=2;" + base64Encode(std::string("\x01\x00", 2)) + "\x1b\\";
    bytes += "\x1b[1;4H\x1b_Ga=T,f=8,s=1,v=1,c=1,r=1,q=2;" + base64Encode(std::string("\xf8", 1)) + "\x1b\\";
    // Palette 1 at half alpha (f=16).
    bytes += "\x1b[1;5H\x1b_Ga=T,f=16,s=1,v=1,c=1,r=1,q=2;" + base64Encode(std::string("\x01\x80", 2)) + "\x1b\\";
    // The other special entries, one cell each on the second row: the
    // default foreground (249), the selection colours (250, 251), the
    // cursor text (253), link hover (254) and the reserved entry (255).
    const std::string special("\xf9\xfa\xfb\xfd\xfe\xff", 6);
    for (std::size_t i = 0; i < special.size(); ++i) {
        bytes += "\x1b[2;" + std::to_string(i + 1) + "H\x1b_Ga=T,f=8,s=1,v=1,c=1,r=1,q=2;"
            + base64Encode(special.substr(i, 1)) + "\x1b\\";
    }
    // A pane at half opacity: the default background of the image stays opaque.
    QImage img = render(bytes, true, 128, 0x00000000u);
    const QRgb pane = img.pixel(cellCenter(10, 0)); // no image there
    EXPECT_LT(qAlpha(pane), 255);
    EXPECT_PIXEL_NEAR(img, cellCenter(0, 0), qRgb(255, 0, 0), 12);
    EXPECT_PIXEL_NEAR(img, cellCenter(1, 0), qRgb(0x12, 0x34, 0x56), 12);
    EXPECT_PIXEL_NEAR(img, cellCenter(2, 0), pane, 6); // alpha 0: only the pane shows
    EXPECT_EQ(qAlpha(img.pixel(cellCenter(3, 0))), 255);
    EXPECT_PIXEL_NEAR(img, cellCenter(3, 0), rgb(snapshot.defaultBg), 12);
    // Half alpha over the half-transparent pane: 0.5 + 0.5 x 0.5 of coverage.
    const QRgb half = img.pixel(cellCenter(4, 0));
    EXPECT_NEAR(qAlpha(half), 191, 8);
    EXPECT_GT(qRed(half), qRed(pane) + 40);
    ASSERT_EQ(snapshot.selectionBackgroundColor, packRgba(0x20, 0x40, 0x60));
    ASSERT_EQ(snapshot.selectionForegroundColor, packRgba(0x60, 0x40, 0x20));
    ASSERT_EQ(snapshot.cursorTextColor, packRgba(0x0a, 0x14, 0x1e));
    const std::uint32_t expected[] = {snapshot.defaultFg,
                                      snapshot.selectionBackgroundColor,
                                      snapshot.selectionForegroundColor,
                                      snapshot.cursorTextColor,
                                      snapshot.defaultFg,
                                      snapshot.defaultFg};
    for (int i = 0; i < 6; ++i) {
        SCOPED_TRACE(int(std::uint8_t(special[std::size_t(i)])));
        EXPECT_PIXEL_NEAR(img, cellCenter(i, 1), rgb(expected[i]), 12);
    }
    // A new palette entry redraws the image in the new colour.
    img = render("\x1b]4;1;rgb:00/ff/00\x1b\\", true, 128, 0x00000000u);
    EXPECT_PIXEL_NEAR(img, cellCenter(0, 0), qRgb(0, 255, 0), 12);
    // Reverse video swaps the default colours, and 248 and 249 with them.
    const std::uint32_t foreground = snapshot.defaultFg;
    const std::uint32_t background = snapshot.defaultBg;
    img = render("\x1b[?5h", true, 128, 0x00000000u);
    ASSERT_EQ(snapshot.defaultBg, foreground);
    EXPECT_PIXEL_NEAR(img, cellCenter(3, 0), rgb(foreground), 12);
    EXPECT_PIXEL_NEAR(img, cellCenter(0, 1), rgb(background), 12);
}

TEST_F(Render, AHeldFrameKeepsTheImageThatASynchronizedUpdateReplaces)
{
    // kitty 0.49.2: an image replaced during a synchronized update vanished
    // for a frame. The pane draws its held snapshot until the update ends.
    const std::string place = "\x1b[2;2H\x1b_Ga=T,f=24,s=1,v=1,i=1,c=2,r=1,q=2;";
    QImage img = render("\x1b[?25l" + place + "/wAA\x1b\\"); // red
    EXPECT_PIXEL_NEAR(img, cellCenter(1, 1), qRgb(255, 0, 0), 40);
    terminal->feed("\x1b[?2026h" + place + "AAD/\x1b\\"); // blue, inside the update
    img = draw();
    EXPECT_PIXEL_NEAR(img, cellCenter(1, 1), qRgb(255, 0, 0), 40);
    EXPECT_PIXEL_NEAR(img, cellCenter(2, 1), qRgb(255, 0, 0), 40);
    img = render("\x1b[?2026l");
    EXPECT_PIXEL_NEAR(img, cellCenter(1, 1), qRgb(0, 0, 255), 40);
    EXPECT_PIXEL_NEAR(img, cellCenter(2, 1), qRgb(0, 0, 255), 40);
}

} // namespace

namespace {
ShaderProgramPtr layerShader(const char* id, const char* body, bool hdr = false)
{
    ShaderProgramSource src;
    src.id = QString::fromLatin1(id);
    src.highDynamicRange = hdr;
    const QByteArray text(body);
    // A body that reads the previous text opts in to it, as a pack does.
    src.code = QByteArray(text.contains("uPreviousText") ? "#include <terminal_history.glsl>\n" : "")
        + "vec4 pTerminal(vec2 uv)\n{\n    vec4 c = terminalTexel(uv);\n    vec4 fragColor = c;\n" + text
        + "\n    return fragColor;\n}\n";
    QString error;
    auto program = ShaderProgram::compile(src, &error);
    // A failure, and a program that draws, so that the caller goes on to
    // fail its checks instead of crashing on a null chain entry (ShaderChains
    // reads every entry). A caller that holds the program checks it with
    // compiledShader().
    if (!program) {
        ADD_FAILURE() << id << ": " << error.toStdString();
        return ShaderProgram::passthrough();
    }
    return program;
}

/// @p program is one that layerShader, panesShader or keepHistory compiled,
/// not the stand-in that they give for a failure.
bool compiledShader(const ShaderProgramPtr& program)
{
    return program && program != ShaderProgram::passthrough();
}

/// A pack with the panes contract (terminal_panes.glsl): @p body is the
/// whole of pTerminal.
ShaderProgramPtr panesShader(const char* id, const char* body)
{
    ShaderProgramSource source;
    source.id = QString::fromLatin1(id);
    source.code = QByteArray("#include <terminal_panes.glsl>\nvec4 pTerminal(vec2 uv) {\n") + body + "\n}\n";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    if (!program) {
        ADD_FAILURE() << id << ": " << error.toStdString();
        return ShaderProgram::passthrough();
    }
    return program;
}
} // namespace

namespace {
ShaderProgramPtr pointerMapProgram(const char* id, const char* map, float param0 = 0.0f)
{
    ShaderProgramSource src;
    src.id = QString::fromLatin1(id);
    src.code = QByteArray("vec4 pTerminal(vec2 uv) { return terminalTexel(uv); }\n") + map;
    src.params[0] = param0;
    QString error;
    auto program = ShaderProgram::compile(src, &error);
    EXPECT_TRUE(program) << error.toStdString();
    return program ? program->instance(QString::fromLatin1(id)) : nullptr;
}
} // namespace

TEST_F(Render, PointerMapsFindTheContentUnderThePointer)
{
    // A map that mirrors the canvas: the content at x came from width - x.
    auto mirror = pointerMapProgram("mirror", "vec2 pPointerMap(vec2 uv) { return vec2(1.0 - uv.x, uv.y); }\n");
    ASSERT_TRUE(mirror && mirror->hasPointerMap());
    auto none = pointerMapProgram("none", "");
    ASSERT_TRUE(none && !none->hasPointerMap());
    // A map in a comment is no map, and the pack still compiles.
    auto commented = pointerMapProgram("commented",
                                       "// vec2 pPointerMap(vec2 uv) { return uv; }\n"
                                       "/* vec2 pPointerMap(vec2 uv) {\n   return uv;\n} */\n");
    ASSERT_TRUE(commented);
    EXPECT_FALSE(commented->hasPointerMap());
    // A stage with its own main() has no generated entry, so no map.
    ShaderProgramSource own;
    own.id = QStringLiteral("own-main");
    // Such a stage has no prologue either: it declares what it uses.
    own.code =
        "#version 450\nlayout(location = 0) out vec4 fragColor;\nvec2 pPointerMap(vec2 uv) { return uv; }\n"
        "void main() { fragColor = vec4(pPointerMap(vec2(0.5)), 0.0, 1.0); }\n";
    QString error;
    auto ownMain = ShaderProgram::compile(own, &error);
    ASSERT_TRUE(ownMain) << error.toStdString();
    EXPECT_FALSE(ownMain->hasPointerMap());

    // The maps are the drawn ones: a frame draws the pane (id 7) at
    // @p paneRect in a window of @p window, focused, with @p parameters.
    constexpr std::uint32_t Id = 7;
    auto draw = [&](const QSize& window, const QRect& paneRect, const ShaderParameterMap& parameters = {}) {
        WindowRenderer::Pane pane{&snapshot, {}};
        pane.params.rect = paneRect;
        pane.params.id = Id;
        pane.params.focused = true;
        pane.params.shaderParameters = parameters;
        return !renderer->renderToImage(window, {pane}, {}, packRgba(0, 0, 0)).isNull();
    };
    auto near = [](QPointF got, QPointF want) {
        if (std::abs(got.x() - want.x()) < 0.5 && std::abs(got.y() - want.y()) < 0.5)
            return ::testing::AssertionSuccess();
        return ::testing::AssertionFailure()
            << "got " << got.x() << "," << got.y() << ", want " << want.x() << "," << want.y();
    };

    const QSize window(200, 100);
    ShaderChains chains;
    chains.window = {none, mirror};
    renderer->setShaderChains(chains);
    EXPECT_TRUE(renderer->hasPointerMaps());
    // Before a frame draws the chain, no map is known: the point comes back.
    EXPECT_TRUE(near(renderer->windowContentPoint({10, 20}), {10, 20}));
    ASSERT_TRUE(draw(window, QRect(QPoint(), window)));
    EXPECT_TRUE(near(renderer->windowContentPoint({10, 20}), {190, 20}));
    EXPECT_TRUE(near(renderer->windowContentPoint({150, 80}), {50, 80}));
    // At the canvas's edge, and past it, the edge cells carry on in a line.
    EXPECT_TRUE(near(renderer->windowContentPoint({0.25, 20}), {199.75, 20}));
    EXPECT_TRUE(near(renderer->windowContentPoint({-10, 20}), {210, 20}));
    EXPECT_TRUE(near(renderer->windowContentPoint({205, 120}), {-5, 120}));
    // A pane chain maps inside the rectangle that the frame drew the pane at.
    chains = {};
    chains.pane = {mirror};
    renderer->setShaderChains(chains);
    EXPECT_TRUE(renderer->hasPointerMaps());
    ASSERT_TRUE(draw(QSize(400, 200), QRect(100, 50, 200, 100)));
    EXPECT_TRUE(near(renderer->windowContentPoint({110, 60}), {110, 60})); // the window chain has no map
    EXPECT_TRUE(near(renderer->paneContentPoint({110, 60}, Id), {290, 60}));
    // A pane that no frame drew, or none at all, has no map.
    EXPECT_TRUE(near(renderer->paneContentPoint({110, 60}, Id + 1), {110, 60}));
    EXPECT_TRUE(near(renderer->paneContentPoint({110, 60}, 0), {110, 60}));
    // The canvas size: a shift of 10 pixels on any canvas.
    auto shift =
        pointerMapProgram("shift", "vec2 pPointerMap(vec2 uv) { return uv + vec2(10.0 / iResolution.x, 0.0); }\n");
    ASSERT_TRUE(shift && shift->hasPointerMap());
    chains = {};
    chains.window = {shift};
    renderer->setShaderChains(chains);
    ASSERT_TRUE(draw(QSize(300, 200), QRect(0, 0, 300, 200)));
    EXPECT_TRUE(near(renderer->windowContentPoint({50, 50}), {60, 50}));
    ASSERT_TRUE(draw(QSize(800, 600), QRect(0, 0, 800, 600)));
    EXPECT_TRUE(near(renderer->windowContentPoint({50, 50}), {60, 50}));
    // Live parameter values: the map is evaluated again for new ones, and
    // the old one holds until a frame has drawn with them.
    auto scaled =
        pointerMapProgram("scaled", "vec2 pPointerMap(vec2 uv) { return vec2(uv.x * customParams[0].x, uv.y); }\n");
    ASSERT_TRUE(scaled && scaled->hasPointerMap());
    chains = {};
    chains.window = {scaled};
    renderer->setShaderChains(chains);
    ShaderParameterMap parameters;
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = 0.5f;
    parameters.insert(scaled->instanceId(), values);
    ASSERT_TRUE(draw(window, QRect(QPoint(), window), parameters));
    EXPECT_TRUE(near(renderer->windowContentPoint({100, 50}), {50, 50}));
    values.params[0] = 0.25f;
    parameters.insert(scaled->instanceId(), values);
    EXPECT_TRUE(near(renderer->windowContentPoint({100, 50}), {50, 50}));
    ASSERT_TRUE(draw(window, QRect(QPoint(), window), parameters));
    EXPECT_TRUE(near(renderer->windowContentPoint({100, 50}), {25, 50}));
    // The pack's own default, with no live value.
    auto defaulted = pointerMapProgram(
        "defaulted", "vec2 pPointerMap(vec2 uv) { return vec2(uv.x * customParams[0].x, uv.y); }\n", 0.5f);
    ASSERT_TRUE(defaulted && defaulted->hasPointerMap());
    chains = {};
    chains.window = {defaulted};
    renderer->setShaderChains(chains);
    ASSERT_TRUE(draw(window, QRect(QPoint(), window)));
    EXPECT_TRUE(near(renderer->windowContentPoint({100, 50}), {50, 50}));
    // Live colours are values too.
    auto tinted =
        pointerMapProgram("tinted", "vec2 pPointerMap(vec2 uv) { return vec2(uv.x * customColors[0].r, uv.y); }\n");
    ASSERT_TRUE(tinted && tinted->hasPointerMap());
    chains = {};
    chains.window = {tinted};
    renderer->setShaderChains(chains);
    ShaderParameterValues colour;
    colour.colorMask = 1;
    colour.colors[0] = 0.5f;
    ASSERT_TRUE(draw(window, QRect(QPoint(), window), {{tinted->instanceId(), colour}}));
    EXPECT_TRUE(near(renderer->windowContentPoint({100, 50}), {50, 50}));
    colour.colors[0] = 0.25f;
    ASSERT_TRUE(draw(window, QRect(QPoint(), window), {{tinted->instanceId(), colour}}));
    EXPECT_TRUE(near(renderer->windowContentPoint({100, 50}), {25, 50}));
    // Last pack first: the shift's map, then the scale's. The other order
    // gives 60.
    chains = {};
    chains.window = {scaled, shift};
    renderer->setShaderChains(chains);
    values.params[0] = 0.5f;
    parameters.insert(scaled->instanceId(), values);
    ASSERT_TRUE(draw(window, QRect(QPoint(), window), parameters));
    EXPECT_TRUE(near(renderer->windowContentPoint({100, 50}), {55, 50}));
    // Where a map discards, the pointer stays.
    auto holed = pointerMapProgram(
        "holed", "vec2 pPointerMap(vec2 uv) { if (uv.x < 0.5) discard; return vec2(1.0 - uv.x, uv.y); }\n");
    ASSERT_TRUE(holed && holed->hasPointerMap());
    chains = {};
    chains.window = {holed};
    renderer->setShaderChains(chains);
    ASSERT_TRUE(draw(window, QRect(QPoint(), window)));
    EXPECT_TRUE(near(renderer->windowContentPoint({150, 50}), {50, 50}));
    EXPECT_TRUE(near(renderer->windowContentPoint({40, 50}), {40, 50}));
    // Without maps, the point itself.
    chains = {};
    chains.window = {none};
    renderer->setShaderChains(chains);
    EXPECT_FALSE(renderer->hasPointerMaps());
    ASSERT_TRUE(draw(window, QRect(QPoint(), window)));
    EXPECT_EQ(renderer->windowContentPoint({33, 44}), QPointF(33, 44));
}

TEST_F(Render, AnOverviewPackFindsTheCardAtAWindowPixel)
{
    // An overview pack that draws two cards: the left half of the window is
    // card 0 and the right half card 1. Afterglow knows no such layout, so a
    // pick finds a card only through the pack's own pOverviewCard.
    ShaderProgramSource source;
    source.id = QStringLiteral("half-cards");
    source.code =
        "#include <terminal_panes.glsl>\n"
        "vec4 pTerminal(vec2 uv) { return vec4(1.0); }\n"
        "float pOverviewCard(vec2 p) { return p.x < iResolution.x * 0.5 ? 1.0 : 2.0; }\n";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ASSERT_TRUE(program->hasOverviewCard());
    auto without = panesShader("no-cards", "return vec4(1.0);");
    ASSERT_TRUE(without);
    EXPECT_FALSE(without->hasOverviewCard());

    const QSize window(200, 100);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), window);
    pane.params.focused = true;
    const auto draw = [&] {
        return !renderer->renderToImage(window, {pane}, {}, packRgba(0, 0, 0)).isNull();
    };
    ShaderChains chains;
    chains.overview = {without};
    renderer->setShaderChains(chains);
    renderer->setOverview(overviewAt(true, 1.0f, 0.0f, Clock::now()));
    EXPECT_FALSE(renderer->hasOverviewCardMap());
    EXPECT_FALSE(renderer->takeOverviewCard());

    chains.overview = {program};
    renderer->setShaderChains(chains);
    renderer->setOverview(overviewAt(true, 1.0f, 0.0f, Clock::now()));
    ASSERT_TRUE(renderer->hasOverviewCardMap());
    // One pick runs at a time: a request made while one is in flight waits
    // for it. An offscreen frame completes its readback when it ends, and
    // the frame after takes it.
    const std::uint64_t leftSerial = renderer->requestOverviewCard({25, 50});
    ASSERT_NE(leftSerial, 0u);
    ASSERT_TRUE(draw());
    const std::uint64_t rightSerial = renderer->requestOverviewCard({175, 50});
    ASSERT_GT(rightSerial, leftSerial);
    ASSERT_TRUE(draw());
    const auto left = renderer->takeOverviewCard();
    ASSERT_TRUE(left);
    EXPECT_EQ(left->serial, leftSerial);
    EXPECT_EQ(left->point, QPointF(25, 50));
    EXPECT_EQ(left->card, 0);
    EXPECT_FALSE(renderer->takeOverviewCard());
    ASSERT_TRUE(draw());
    const auto right = renderer->takeOverviewCard();
    ASSERT_TRUE(right);
    EXPECT_EQ(right->serial, rightSerial);
    EXPECT_EQ(right->point, QPointF(175, 50));
    EXPECT_EQ(right->card, 1);
}

TEST_F(Render, AnOverviewPackInheritsItsCardTestFromAnInclude)
{
    // Phosphor Overview and Plain Overview include flat_overview.glsl without
    // writing pOverviewCard in effect.frag: the stage must still be baked.
    QTemporaryDir sharedDir;
    ASSERT_TRUE(sharedDir.isValid());
    QFile included(sharedDir.filePath(QStringLiteral("shared_overview.glsl")));
    ASSERT_TRUE(included.open(QIODevice::WriteOnly));
    included.write(
        "#include <terminal_panes.glsl>\n"
        "vec4 sharedOverview(vec2 uv) { return vec4(1.0); }\n"
        "float pOverviewCard(vec2 p) {\n"
        "    if (overviewAmount() <= 0.0005) return 0.0;\n"
        "    return p.x < iResolution.x * 0.5 ? 1.0 : 2.0;\n"
        "}\n");
    included.close();

    ShaderProgramSource source;
    source.id = QStringLiteral("included-overview");
    source.includeDirs = {sharedDir.path()};
    source.code =
        "#include <shared_overview.glsl>\n"
        "vec4 pTerminal(vec2 uv) { return sharedOverview(uv); }\n";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ASSERT_TRUE(program->hasOverviewCard());

    const QSize window(200, 100);
    WindowRenderer::Pane first{&snapshot, {}};
    first.params.rect = QRect(0, 0, 100, 100);
    first.params.focused = true;
    WindowRenderer::Pane second{&snapshot, {}};
    second.params.rect = QRect(100, 0, 100, 100);
    const auto draw = [&] {
        return !renderer->renderToImage(window, {first, second}, {}, packRgba(0, 0, 0)).isNull();
    };
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    renderer->setOverview(overviewAt(true, 1.0f, 0.0f, Clock::now()));
    ASSERT_TRUE(renderer->hasOverviewCardMap());

    const std::uint64_t firstSerial = renderer->requestOverviewCard({50, 50});
    ASSERT_TRUE(draw());
    const std::uint64_t secondSerial = renderer->requestOverviewCard({150, 50});
    ASSERT_TRUE(draw());
    const auto left = renderer->takeOverviewCard();
    ASSERT_TRUE(left);
    EXPECT_EQ(left->serial, firstSerial);
    EXPECT_EQ(left->card, 0);
    ASSERT_TRUE(draw());
    const auto right = renderer->takeOverviewCard();
    ASSERT_TRUE(right);
    EXPECT_EQ(right->serial, secondSerial);
    EXPECT_EQ(right->card, 1);
}

TEST_F(Render, AnOverviewPackSeesThePaneAreaAndTheAreaOfItsCards)
{
    // A pack that answers card 1 inside paneArea(), card 0 elsewhere inside
    // overviewArea(), and no card outside it: the pick shows what the two
    // rectangles are in the shader.
    ShaderProgramSource source;
    source.id = QStringLiteral("area-cards");
    source.code =
        "#include <terminal_panes.glsl>\n"
        "bool inRect(vec2 p, vec4 r) { return all(greaterThanEqual(p, r.xy)) && all(lessThan(p, r.xy + r.zw)); }\n"
        "vec4 pTerminal(vec2 uv) { return vec4(1.0); }\n"
        "float pOverviewCard(vec2 p) {\n"
        "    if (!inRect(p, overviewArea())) return 0.0;\n"
        "    return inRect(p, paneArea()) ? 2.0 : 1.0;\n"
        "}\n";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();

    const QSize window(400, 200);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(100, 0, 300, 200);
    pane.params.focused = true;
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    const auto cardAt = [&](WindowRenderer::Overview overview, QPointF point) {
        renderer->setOverview(std::move(overview));
        const std::uint64_t serial = renderer->requestOverviewCard(point);
        std::optional<WindowRenderer::OverviewCardPick> pick;
        for (int frame = 0; frame < 3 && !(pick && pick->serial == serial); ++frame) {
            if (renderer->renderToImage(window, {pane}, {}, packRgba(0, 0, 0)).isNull())
                return -2;
            pick = renderer->takeOverviewCard();
        }
        return pick && pick->serial == serial ? pick->card : -2;
    };
    // A dock that hides in the overview is left of the panes, and the badges
    // keep the bottom 40 px.
    WindowRenderer::Overview overview = overviewAt(true, 1.0f, 0.0f, Clock::now());
    overview.paneArea = QRect(100, 0, 300, 200);
    overview.cardArea = QRect(0, 0, 400, 160);
    EXPECT_EQ(cardAt(overview, {50, 50}), 0);
    EXPECT_EQ(cardAt(overview, {250, 50}), 1);
    EXPECT_EQ(cardAt(overview, {250, 180}), -1);
    // Empty rectangles are the whole window.
    EXPECT_EQ(cardAt(overviewAt(true, 1.0f, 0.0f, Clock::now()), {50, 190}), 1);
}

TEST_F(Render, OverviewCardPickComposesMultipleProgramsInChainOrder)
{
    // Two overview programs in one chain: back claims card 0 everywhere, front
    // claims card 2 on the right half and returns 0 (transparent) on the left.
    ShaderProgramSource backSource;
    backSource.id = QStringLiteral("back-cards");
    backSource.code =
        "#include <terminal_panes.glsl>\n"
        "vec4 pTerminal(vec2 uv) { return vec4(1.0); }\n"
        "float pOverviewCard(vec2 p) { return 1.0; }\n";
    ShaderProgramSource frontSource;
    frontSource.id = QStringLiteral("front-cards");
    frontSource.code =
        "#include <terminal_panes.glsl>\n"
        "vec4 pTerminal(vec2 uv) { return vec4(1.0); }\n"
        "float pOverviewCard(vec2 p) { return p.x >= iResolution.x * 0.5 ? 3.0 : 0.0; }\n";
    QString error;
    auto back = ShaderProgram::compile(backSource, &error);
    ASSERT_TRUE(back) << error.toStdString();
    auto front = ShaderProgram::compile(frontSource, &error);
    ASSERT_TRUE(front) << error.toStdString();

    const QSize window(200, 100);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), window);
    pane.params.focused = true;
    const auto draw = [&] {
        return !renderer->renderToImage(window, {pane}, {}, packRgba(0, 0, 0)).isNull();
    };
    ShaderChains chains;
    chains.overview = {back, front};
    renderer->setShaderChains(chains);
    renderer->setOverview(overviewAt(true, 1.0f, 0.0f, Clock::now()));
    ASSERT_TRUE(renderer->hasOverviewCardMap());

    renderer->requestOverviewCard({25, 50});
    ASSERT_TRUE(draw());
    renderer->requestOverviewCard({175, 50});
    ASSERT_TRUE(draw());
    const auto left = renderer->takeOverviewCard();
    ASSERT_TRUE(left);
    EXPECT_EQ(left->card, 0);
    ASSERT_TRUE(draw());
    const auto right = renderer->takeOverviewCard();
    ASSERT_TRUE(right);
    EXPECT_EQ(right->card, 2);

    // Replacing the chain while a readback is in flight discards the stale pick.
    renderer->requestOverviewCard({25, 50});
    ASSERT_TRUE(draw());
    chains.overview = {front};
    renderer->setShaderChains(chains);
    ASSERT_TRUE(draw());
    EXPECT_FALSE(renderer->takeOverviewCard());
}

TEST_F(Render, OverviewCardPickDoesNotOverwriteEarlierPassUniforms)
{
    // A window shader reads its own parameter uParams[0] = 1.0 (green) before
    // the overview pass runs; the overview shader has uParams[0] = 0.0 and
    // preserves its input. When a pick runs in the same frame, it must use its
    // own uniform buffer and not clobber the window pass's uniforms.
    ShaderProgramSource windowSource;
    windowSource.id = QStringLiteral("green-from-param");
    windowSource.params[0] = 1.0f;
    windowSource.code = "vec4 pTerminal(vec2 uv) { return vec4(0.0, customParams[0].x, 0.0, 1.0); }\n";
    ShaderProgramSource overviewSource;
    overviewSource.id = QStringLiteral("pass-overview-with-pick");
    overviewSource.params[0] = 0.0f;
    overviewSource.code =
        "#include <terminal_panes.glsl>\n"
        "vec4 pTerminal(vec2 uv) { return terminalTexel(uv); }\n"
        "float pOverviewCard(vec2 p) { return 1.0; }\n";
    QString error;
    auto windowProg = ShaderProgram::compile(windowSource, &error);
    ASSERT_TRUE(windowProg) << error.toStdString();
    auto overviewProg = ShaderProgram::compile(overviewSource, &error);
    ASSERT_TRUE(overviewProg) << error.toStdString();

    const QSize window(100, 100);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), window);
    pane.params.focused = true;
    ShaderChains chains;
    chains.window = {windowProg};
    chains.overview = {overviewProg};
    renderer->setShaderChains(chains);
    renderer->setOverview(overviewAt(true, 1.0f, 0.0f, Clock::now()));

    renderer->requestOverviewCard({50, 50});
    const QImage img = renderer->renderToImage(window, {pane}, {}, packRgba(0, 0, 0));
    ASSERT_FALSE(img.isNull());
    const QRgb px = img.pixel(50, 50);
    EXPECT_GT(qGreen(px), 240);
    EXPECT_LT(qRed(px), 15);
}

TEST_F(Render, APointerMapReadsThePaneCardsAsNone)
{
    // A map that includes terminal_panes.glsl declares the pane cards, a
    // storage buffer: the map reads them as no cards, and mirrors.
    auto mirror = pointerMapProgram("mirror-panes",
                                    "#include <terminal_panes.glsl>\n"
                                    "vec2 pPointerMap(vec2 uv) {\n"
                                    "    float x = paneCount() == 0 && paneRect(3).z == 0.0 ? 1.0 - uv.x : uv.x;\n"
                                    "    return vec2(x, uv.y);\n"
                                    "}\n");
    ASSERT_TRUE(mirror && mirror->hasPointerMap());
    ShaderChains chains;
    chains.window = {mirror};
    renderer->setShaderChains(chains);
    const QSize window(200, 100);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), window);
    pane.params.focused = true;
    ASSERT_FALSE(renderer->renderToImage(window, {pane}, {}, packRgba(0, 0, 0)).isNull());
    const QPointF got = renderer->windowContentPoint({10, 20});
    EXPECT_NEAR(got.x(), 190.0, 0.5);
    EXPECT_NEAR(got.y(), 20.0, 0.5);
}

TEST_F(Render, PointerMapsStopAskingForFramesWhenTheirPackGoes)
{
    // A map's readback asks for frames until it arrives. Its pack can go
    // before a lookup takes it: the frames stop all the same. An offscreen
    // frame completes its readback when it ends, so this pins what
    // pending() counts. A window's frames, whose readbacks complete frames
    // later, are the native tests'.
    auto mirror = pointerMapProgram("mirror", "vec2 pPointerMap(vec2 uv) { return vec2(1.0 - uv.x, uv.y); }\n");
    auto none = pointerMapProgram("none", "");
    ASSERT_TRUE(mirror && none);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(0, 0, 200, 100);
    pane.params.id = 7;
    pane.params.focused = true;
    ShaderChains chains;
    chains.window = {mirror};
    renderer->setShaderChains(chains);
    ASSERT_FALSE(renderer->renderToImage(QSize(200, 100), {pane}, {}, packRgba(0, 0, 0)).isNull());
    chains.window = {none};
    renderer->setShaderChains(chains);
    ASSERT_FALSE(renderer->renderToImage(QSize(200, 100), {pane}, {}, packRgba(0, 0, 0)).isNull());
    EXPECT_FALSE(renderer->animating());
    chains = {};
    renderer->setShaderChains(chains);
    ASSERT_FALSE(renderer->renderToImage(QSize(200, 100), {pane}, {}, packRgba(0, 0, 0)).isNull());
    EXPECT_FALSE(renderer->animating());
    // With its pack, a map that has arrived asks for nothing more either.
    chains.window = {mirror};
    renderer->setShaderChains(chains);
    ASSERT_FALSE(renderer->renderToImage(QSize(200, 100), {pane}, {}, packRgba(0, 0, 0)).isNull());
    EXPECT_FALSE(renderer->animating());
    EXPECT_EQ(renderer->windowContentPoint({10, 20}).toPoint(), QPoint(190, 20));
}

TEST_F(Render, LiveParameterOverridesReachLayerPaneAndWindowUniforms)
{
    auto source = layerShader("live-parameters", "fragColor = vec4(customParams[0].x, customColors[0].g, 0.0, 1.0);");
    ASSERT_TRUE(compiledShader(source));
    auto program = source->instance(QStringLiteral("test-instance"));
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(0, 0), size);
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = 0.25f;
    values.colorMask = 1;
    values.colors[1] = 0.75f;
    for (int layer = 0; layer < 3; ++layer) {
        ShaderChains chains;
        if (layer == 0)
            chains.background = {program};
        if (layer == 1)
            chains.pane = {program};
        if (layer == 2)
            chains.window = {program};
        renderer->setShaderChains(chains);
        pane.params.shaderParameters.insert(program->instanceId(), values);
        // A grey clear: black is the shader's, not a pane that was not drawn.
        auto image = renderer->renderToImage(size, {pane}, {}, 0xFF808080u);
        EXPECT_PIXEL(image, cellCenter(1, 1), qRgb(64, 191, 0));
        pane.params.shaderParameters.clear();
        image = renderer->renderToImage(size, {pane}, {}, 0xFF808080u);
        EXPECT_PIXEL(image, cellCenter(1, 1), qRgb(0, 0, 0));
    }
}

TEST_F(Render, DocksAreDrawnAfterEveryShaderChain)
{
    // Each chain paints everything magenta. A dock below the pane keeps its
    // own red: it goes into the window after the chains, the layered path,
    // the overview and the pane effects included.
    auto source = layerShader("magenta", "fragColor = vec4(1.0, 0.0, 1.0, 1.0);");
    ASSERT_TRUE(compiledShader(source));
    auto program = source->instance(QStringLiteral("magenta"));
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    const QSize size(Cols * cw, (Rows + 1) * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(0, 0, Cols * cw, Rows * ch);
    WindowRenderer::Pane dock{&dockSnapshot, {}};
    dock.params.rect = QRect(0, Rows * ch, Cols * cw, ch);
    dock.params.contentOrigin = dock.params.rect.topLeft();
    const QPoint inDock(cw / 2, Rows * ch + ch / 2);
    enum class Chain {
        None,
        Text,
        Pane,
        Window,
        Overview,
        PaneEffects
    };
    for (const Chain kind :
         {Chain::None, Chain::Text, Chain::Pane, Chain::Window, Chain::Overview, Chain::PaneEffects}) {
        ShaderChains chains;
        if (kind == Chain::Text)
            chains.text = {program};
        if (kind == Chain::Pane)
            chains.pane = {program};
        if (kind == Chain::Window)
            chains.window = {program};
        if (kind == Chain::Overview)
            chains.overview = {program};
        if (kind == Chain::PaneEffects)
            chains.paneEffects = {program};
        renderer->setShaderChains(chains);
        renderer->setOverview(kind == Chain::Overview ? overviewAt(true, 1.0f, 0.0f, Clock::now())
                                                      : WindowRenderer::Overview{});
        renderer->setPaneEffects({kind == Chain::PaneEffects, false, std::nullopt, 1.0f});
        renderer->setDocks({dock});
        SCOPED_TRACE(int(kind));
        const QImage image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
        EXPECT_PIXEL(image, inDock, rgb(dockSnapshot.cells[0].bg));
        if (kind != Chain::None)
            EXPECT_PIXEL(image, cellCenter(1, 1), qRgb(255, 0, 255));
    }
}

TEST_F(Render, AWindowDockThatFadesMixesWithWhatIsUnderIt)
{
    // A window dock below 1 opacity is drawn whole into a texture of its
    // own, then mixed with what is under it (the clear colour here): whole at
    // 1, gone at 0, and the mean of the two at 0.5. The opacities come again
    // and in another order, as an overview that opens, stays open and closes
    // gives them, with and without a chain. The texture stays from the first
    // frame below 1 to the next frame at 1: a cycle makes it once.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    const QSize size(Cols * cw, (Rows + 1) * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(0, 0, Cols * cw, Rows * ch);
    WindowRenderer::Pane dock{&dockSnapshot, {}};
    dock.params.rect = QRect(0, Rows * ch, Cols * cw, ch);
    dock.params.contentOrigin = dock.params.rect.topLeft();
    const QPoint inDock(cw / 2, Rows * ch + ch / 2);
    const QRgb red = rgb(dockSnapshot.cells[0].bg);
    const QRgb half = qRgb(qRed(red) / 2, qGreen(red) / 2, qBlue(red) / 2);
    for (bool shaded : {false, true}) {
        ShaderChains chains;
        if (shaded)
            chains.window = {ShaderProgram::passthrough()};
        renderer->setShaderChains(chains);
        const std::array<std::pair<float, bool>, 8> frames{{{1.0f, false},
                                                            {0.5f, true},
                                                            {0.0f, false},
                                                            {0.0f, false},
                                                            {0.5f, false},
                                                            {1.0f, false},
                                                            {0.5f, true},
                                                            {1.0f, false}}};
        for (const auto& [opacity, made] : frames) {
            SCOPED_TRACE(testing::Message() << "shaded " << shaded << ", opacity " << opacity);
            dock.opacity = opacity;
            renderer->setDocks({dock});
            const std::uint64_t generation = renderer->dockFadeGeneration();
            const QImage image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
            EXPECT_EQ(renderer->dockFadeGeneration() != generation, made);
            if (opacity >= 1.0f)
                EXPECT_PIXEL(image, inDock, red);
            else if (opacity <= 0.0f)
                EXPECT_PIXEL(image, inDock, qRgb(0, 0, 0));
            else
                EXPECT_PIXEL_NEAR(image, inDock, half, 2);
        }
    }
}

TEST_F(Render, DocksAreDrawnOnlyInTheFrameThatSetsThem)
{
    // The renderer keeps no dock pointer past a frame: a frame without its
    // own setDocks() shows the clear colour where the dock was.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K");
    auto dockSnapshot = std::make_unique<PaneSnapshot>();
    dockSnapshot->capture(dockTerminal);
    const QSize size(Cols * cw, (Rows + 1) * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(0, 0, Cols * cw, Rows * ch);
    WindowRenderer::Pane dock{dockSnapshot.get(), {}};
    dock.params.rect = QRect(0, Rows * ch, Cols * cw, ch);
    dock.params.contentOrigin = dock.params.rect.topLeft();
    const QPoint inDock(cw / 2, Rows * ch + ch / 2);
    const QRgb red = rgb(dockSnapshot->cells[0].bg);
    renderer->setDocks({dock});
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xFF000000u), inDock, red);
    // As the window frees a dock between frames.
    dockSnapshot.reset();
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xFF000000u), inDock, qRgb(0, 0, 0));
}

TEST_F(Render, DockImagesAreUploadedWithTheirDock)
{
    // A green 1x1 kitty image in a dock that no pane shows: its texture is
    // uploaded for the dock itself, with and without a chain.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K\x1b[1;2H\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1,C=1,q=2;AP8A/w==\x1b\\");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    ASSERT_EQ(dockSnapshot.images.size(), 1u);
    const QSize size(Cols * cw, (Rows + 1) * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(0, 0, Cols * cw, Rows * ch);
    WindowRenderer::Pane dock{&dockSnapshot, {}};
    dock.params.rect = QRect(0, Rows * ch, Cols * cw, ch);
    dock.params.contentOrigin = dock.params.rect.topLeft();
    for (bool shaded : {false, true}) {
        ShaderChains chains;
        if (shaded)
            chains.window = {ShaderProgram::passthrough()};
        renderer->setShaderChains(chains);
        renderer->setDocks({dock});
        SCOPED_TRACE(shaded);
        const QImage image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
        EXPECT_PIXEL_NEAR(image, QPoint(cw + cw / 2, Rows * ch + ch / 2), qRgb(0, 255, 0), 40);
        EXPECT_PIXEL(image, QPoint(cw / 2, Rows * ch + ch / 2), rgb(dockSnapshot.cells[0].bg));
    }
}

TEST_F(Render, PaneDocksAreDrawnInsideTheirPaneAndUnderItsChains)
{
    // A red pane dock on the pane's last row, with a green image in its
    // second cell, and a red window dock below the pane. The pane dock is
    // part of the pane: drawn over the pane's grid, cut at the pane's edge,
    // and a chain passes it through or halves it as it does the pane. The
    // window dock comes after every chain and keeps its red.
    auto source = layerShader("halve", "fragColor = vec4(c.rgb * 0.5, c.a);");
    ASSERT_TRUE(compiledShader(source));
    auto halve = source->instance(QStringLiteral("halve"));
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K\x1b[1;2H\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1,C=1,q=2;AP8A/w==\x1b\\");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    ASSERT_EQ(dockSnapshot.images.size(), 1u);
    AfterglowVt::Terminal windowDockTerminal(Cols, 1, host);
    windowDockTerminal.resize(Cols, 1, cw, ch);
    windowDockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K");
    PaneSnapshot windowDockSnapshot;
    windowDockSnapshot.capture(windowDockTerminal);
    const QRgb red = rgb(dockSnapshot.cells[0].bg);
    // The pane is one column narrower than the window, and the dock as wide
    // as the window: its last column is cut.
    const QSize size(Cols * cw, (Rows + 1) * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(0, 0, (Cols - 1) * cw, Rows * ch);
    pane.docks.push_back({&dockSnapshot, QRect(0, (Rows - 1) * ch, Cols * cw, ch)});
    WindowRenderer::Pane windowDock{&windowDockSnapshot, {}};
    windowDock.params.rect = QRect(0, Rows * ch, Cols * cw, ch);
    windowDock.params.contentOrigin = windowDock.params.rect.topLeft();
    const QPoint inDock(cw / 2, (Rows - 1) * ch + ch / 2);
    const QPoint onImage(cw + cw / 2, (Rows - 1) * ch + ch / 2);
    const QPoint pastPane((Cols - 1) * cw + cw / 2, (Rows - 1) * ch + ch / 2);
    const QPoint inWindowDock(cw / 2, Rows * ch + ch / 2);
    auto halved = [](QRgb c) {
        return qRgb(qRed(c) / 2, qGreen(c) / 2, qBlue(c) / 2);
    };
    enum class Chain {
        None,
        Pane,
        Window
    };
    for (const Chain kind : {Chain::None, Chain::Pane, Chain::Window}) {
        for (const bool halving : {false, true}) {
            if (kind == Chain::None && halving)
                continue;
            const ShaderProgramPtr program = halving ? halve : ShaderProgramPtr(ShaderProgram::passthrough());
            ShaderChains chains;
            if (kind == Chain::Pane)
                chains.pane = {program};
            if (kind == Chain::Window)
                chains.window = {program};
            renderer->setShaderChains(chains);
            renderer->setDocks({windowDock});
            SCOPED_TRACE(testing::Message() << "chain " << int(kind) << (halving ? " halving" : " passing through"));
            const QImage image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
            auto shaded = [&](QRgb c) {
                return halving ? halved(c) : c;
            };
            EXPECT_PIXEL(image, inDock, shaded(red));
            EXPECT_PIXEL_NEAR(image, onImage, shaded(qRgb(0, 255, 0)), 40);
            EXPECT_PIXEL(image, cellCenter(1, 1), shaded(rgb(snapshot.defaultBg)));
            EXPECT_PIXEL(image, pastPane, qRgb(0, 0, 0));
            EXPECT_PIXEL(image, inWindowDock, rgb(windowDockSnapshot.cells[0].bg));
        }
    }
}

TEST_F(Render, PaneDocksHideThePanesContentInEveryLayer)
{
    // The pane's first and last rows are white full blocks, with a block
    // cursor and a green image on the last row, and a red pane dock covers
    // that row. In one pass the dock's background covers them. In the
    // layered path each layer is a texture of its own, where nothing of the
    // dock covers the pane's text, cursor or image: they must keep out of
    // the dock there too. A top dock does the same for row 0, shifted up
    // into it by a smooth scroll.
    std::string blocks;
    for (int i = 0; i < Cols; ++i)
        blocks += "\xe2\x96\x88";
    const std::string last = std::to_string(Rows);
    terminal->feed("\x1b[2J\x1b[38;2;255;255;255m\x1b[1;1H" + blocks + "\x1b[" + last + ";1H" + blocks + "\x1b[" + last
                   + ";6H\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1,C=1,q=2;AP8A/w==\x1b\\\x1b[" + last + ";3H");
    snapshot.capture(*terminal);
    ASSERT_EQ(snapshot.images.size(), 1u);
    ASSERT_TRUE(snapshot.cursorVisible);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    const QRgb red = rgb(dockSnapshot.cells[0].bg);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.params.focused = true;
    enum class Chain {
        None,
        Background,
        Text,
        Cursor,
        Pane
    };
    auto frame = [&](Chain kind) {
        ShaderChains chains;
        if (kind == Chain::Background)
            chains.background = {ShaderProgram::passthrough()};
        if (kind == Chain::Text)
            chains.text = {ShaderProgram::passthrough()};
        if (kind == Chain::Cursor)
            chains.cursor = {ShaderProgram::passthrough()};
        if (kind == Chain::Pane)
            chains.pane = {ShaderProgram::passthrough()};
        renderer->setShaderChains(chains);
        return renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
    };
    const int lastRow = Rows - 1;
    for (const Chain kind : {Chain::None, Chain::Background, Chain::Text, Chain::Cursor, Chain::Pane}) {
        SCOPED_TRACE(int(kind));
        pane.params.contentOrigin = QPoint();
        pane.params.scrollShift = 0;
        pane.docks.clear();
        pane.docks.push_back({&dockSnapshot, QRect(0, lastRow * ch, size.width(), ch)});
        QImage image = frame(kind);
        EXPECT_PIXEL(image, cellCenter(0, 0), qRgb(255, 255, 255));
        EXPECT_PIXEL(image, cellCenter(0, lastRow), red);
        EXPECT_PIXEL(image, cellCenter(2, lastRow), red); // the cursor
        EXPECT_PIXEL(image, cellCenter(5, lastRow), red); // the image
        EXPECT_PIXEL(image, cellCenter(Cols - 1, lastRow), red);

        // Row 0 is drawn from half a row into the dock down to half a row below it.
        pane.params.contentOrigin = QPoint(0, ch);
        pane.params.scrollShift = float(ch / 2);
        pane.docks.clear();
        pane.docks.push_back({&dockSnapshot, QRect(0, 0, size.width(), ch)});
        image = frame(kind);
        EXPECT_PIXEL(image, QPoint(cw / 2, ch * 3 / 4), red);
        EXPECT_PIXEL(image, QPoint((Cols - 1) * cw + cw / 2, ch * 3 / 4), red);
        EXPECT_PIXEL(image, QPoint(cw / 2, ch + ch / 4), qRgb(255, 255, 255));
    }
}

TEST_F(Render, TheGridRectLeavesOutThePaneDocks)
{
    // A pane at the right of the window, with a dock on its top row: the dock
    // is in the text layer, and insideGrid() leaves it out, in the final pass
    // and in a buffer pass, through the layer and pane chains.
    terminal->feed("\x1b[?25l\x1b[38;2;255;255;255m\x1b[2;1H\xe2\x96\x88");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[38;2;255;255;255m\xe2\x96\x88");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw, Rows * ch), window(size.width() * 2, size.height());
    WindowRenderer::Pane left{&other, {}}, right{&snapshot, {}};
    left.params.id = 1;
    left.params.rect = QRect(QPoint(), size);
    right.params.id = 2;
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft() + QPoint(0, ch);
    right.docks.push_back({&dockSnapshot, QRect(right.params.rect.topLeft(), QSize(size.width(), ch))});
    const QPoint offset(size.width(), 0);
    const QPoint inDock = cellCenter(0, 0) + offset, inGrid = cellCenter(0, 2) + offset;
    const QRgb white = qRgb(255, 255, 255);
    // Without a mask, the dock's glyph is in the text layer.
    const ShaderProgramPtr plain = layerShader("grid-plain", "fragColor = c.a > 0.5 ? vec4(0, 1, 0, 1) : vec4(0);");
    const ShaderProgramPtr masked =
        layerShader("grid-masked", "fragColor = c.a > 0.5 && insideGrid(uv) ? vec4(0, 1, 0, 1) : vec4(0);");
    ASSERT_TRUE(compiledShader(plain));
    ASSERT_TRUE(compiledShader(masked));
    // A buffer pass: the coverage of the grid alone, which the final pass shows.
    PackSource src;
    src.id = QStringLiteral("grid-buffer");
    PackBuffer buffer;
    buffer.scale = .5f;
    buffer.code =
        "vec4 pTerminal(vec2 uv){return terminalTexel(uv).a > 0.5 && insideGrid(uv) ? vec4(0,1,0,1) : "
        "vec4(0);}";
    src.buffers = {buffer};
    src.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    QString error;
    const auto compiled = compilePack(src, &error);
    ASSERT_TRUE(compiled) << error.toStdString();
    const QRgb green = qRgb(0, 255, 0);
    auto run = [&](const ShaderProgramPtr& program, bool layer) {
        PaneShaderChains chains;
        (layer ? chains.text : chains.pane).push_back(program->instance(program->id() + QStringLiteral("-pushed")));
        renderer->setPaneChains(2, chains);
        return renderer->renderToImage(window, {left, right}, {}, 0xFF000000u);
    };
    for (const bool layer : {true, false}) {
        SCOPED_TRACE(layer ? "text chain" : "pane chain");
        // The pane chain's input has the background under the text: its glyphs alone are white.
        const QImage seen = run(plain, layer);
        if (layer) {
            EXPECT_PIXEL(seen, inDock, green);
            EXPECT_PIXEL(seen, inGrid, green);
        }
        const QImage image = run(masked, layer);
        EXPECT_FALSE(image.pixel(inDock) == green);
        if (layer)
            EXPECT_PIXEL(image, inGrid, green);
        const QImage buffered = run(compiled, layer);
        EXPECT_FALSE(buffered.pixel(inDock) == green);
        EXPECT_PIXEL_NEAR(buffered, inGrid, green, 8);
        // The other pane runs none of it.
        EXPECT_PIXEL(buffered, cellCenter(0, 1), white);
    }
    renderer->setPaneChains(2, {});
}

// Draws the fixture's pane with the rows that a renderer keeps from its last
// build, and the same pane built anew by a second renderer, after each step.
class RowReuse : public Render
{
protected:
    static constexpr int C = 30, R = 8;

    void SetUp() override
    {
        Render::SetUp();
        if (HasFatalFailure() || IsSkipped())
            return;
        fresh = std::make_unique<WindowRenderer>(*s_device, nullptr);
        terminal->resize(C, R, cw, ch);
        pane.snapshot = &snapshot;
        pane.params.rect = QRect(QPoint(), QSize(C * cw, R * ch));
        pane.params.focused = true;
    }

    /// Captures the terminal (unless @p capture is false), draws it with
    /// both renderers and expects the same image. Returns what the kept
    /// frame built.
    WindowRenderer::FrameStats step(const char* what, bool capture = true)
    {
        if (capture)
            snapshot.capture(*terminal, selection.active ? &selection : nullptr, search);
        const QSize size = pane.params.rect.size();
        const QImage kept = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
        // A copy is another pane to the second renderer: it builds every row.
        PaneSnapshot copy = snapshot;
        WindowRenderer::Pane built = pane;
        built.snapshot = &copy;
        const QImage whole = fresh->renderToImage(size, {built}, {}, 0xff000000u);
        int differ = 0;
        for (int y = 0; y < kept.height() && kept.size() == whole.size(); ++y)
            for (int x = 0; x < kept.width(); ++x)
                differ += kept.pixel(x, y) != whole.pixel(x, y);
        EXPECT_FALSE(kept.isNull()) << what;
        EXPECT_EQ(kept.size(), whole.size()) << what;
        EXPECT_EQ(differ, 0) << what;
        return renderer->lastFrameStats();
    }

    AfterglowVt::Selection selectionOf(int row, int from, int to) const
    {
        const AfterglowVt::Screen& s = terminal->screen();
        AfterglowVt::Selection sel;
        sel.anchor = {s.rowsDropped() + s.historySize() + std::uint64_t(row), from};
        sel.head = {s.rowsDropped() + s.historySize() + std::uint64_t(row), to};
        sel.mode = AfterglowVt::SelectionMode::Normal;
        sel.layoutEpoch = s.layoutEpoch();
        sel.active = true;
        return sel;
    }

    std::unique_ptr<WindowRenderer> fresh;
    WindowRenderer::Pane pane;
    AfterglowVt::Selection selection;
    SearchHighlight search;
};

TEST_F(RowReuse, AKeptRowDrawsAsARowBuiltAgain)
{
    // Rows of styles, a wide character, a link, blinking text and an
    // underline, then the cursor on the last row.
    terminal->feed(
        "\x1b[?25l\x1b[1;1Hplain row zero\r\n"
        "\x1b[31mred\x1b[0m \x1b[1;44mbold on blue\x1b[0m\r\n"
        "\x1b[4munder\x1b[0m \x1b[4:3mcurly\x1b[0m \x1b[9mstruck\x1b[0m\r\n"
        "wide \xe4\xb8\xad\xe6\x96\x87 text\r\n"
        "\x1b]8;;https://example.com\x1b\\a link\x1b]8;;\x1b\\ after\r\n"
        "\x1b[5mblinks\x1b[0m here\r\n"
        "\x1b[38;5;100mpalette 100\x1b[0m\r\n"
        "\x1b[?25h> ");
    step("first frame");
    // A key that the shell echoes: its row builds, and the row with a link
    // (capture() converts it each time), the others are copied, and only the
    // instances from the first changed row on go to the GPU.
    terminal->feed("l");
    auto stats = step("one key");
    EXPECT_EQ(stats.rowsBuilt, 2u);
    EXPECT_EQ(stats.rowsKept, std::size_t(R - 2));
    EXPECT_LT(stats.instancesUploaded, stats.instances);
    terminal->feed("s");
    step("another key");
    // The same frame again (a cursor blink phase): nothing new to upload.
    stats = step("no change");
    EXPECT_EQ(stats.instancesUploaded, 0u);
    // A row in the middle changes, and its instance count with it.
    terminal->feed("\x1b[s\x1b[2;1H\x1b[32mgreen now and longer\x1b[0m\x1b[u");
    step("a middle row");
    // A row that loses its text.
    terminal->feed("\x1b[s\x1b[3;1H\x1b[2K\x1b[u");
    step("a cleared row");
    // The cursor moves to another row without text: under a block cursor
    // the cell takes the cursor's text colour, on its old row no more.
    terminal->feed("\x1b[1;3H");
    step("cursor on row 0");
    terminal->feed("\x1b[4;2H");
    step("cursor on the wide row");
    // Scrolling moves every row.
    terminal->feed("\x1b[8;1H\r\nscrolled in\r\n");
    step("scroll by two");
    // A style that a row uses takes other colours: the palette.
    terminal->feed("\x1b]4;100;rgb:ff/00/ff\x1b\\");
    step("palette 100");
    terminal->feed("\x1b]10;rgb:20/c0/20\x1b\\");
    step("default foreground");
    terminal->feed("\x1b]11;rgb:10/10/30\x1b\\");
    step("default background");
}

TEST_F(RowReuse, RowsFollowTheSelectionTheMatchesAndTheHover)
{
    terminal->feed("\x1b[?25l");
    for (int y = 0; y < R; ++y)
        terminal->feed(std::string("line ") + char('a' + y) + " needle " + std::to_string(y)
                       + (y + 1 < R ? "\r\n" : ""));
    terminal->feed("\x1b[3;18H\x1b]8;;https://example.com\x1b\\linked\x1b]8;;\x1b\\");
    step("first frame");
    // A selection, moved, then gone.
    selection = selectionOf(1, 2, 10);
    step("selection on row 1");
    selection = selectionOf(4, 0, 6);
    step("selection on row 4");
    selection = {};
    step("no selection");
    // Search matches, and the current one moving between them.
    const auto matches = AfterglowVt::findAll(terminal->screen(), U"needle");
    ASSERT_EQ(matches.size(), std::size_t(R));
    search = {&matches, 0, packRgba(200, 0, 0), packRgba(0, 200, 0), packRgba(1, 2, 3)};
    step("current match 0");
    search.current = 5;
    step("current match 5");
    search = {};
    step("no matches");
    // Hover changes draw without a capture: the link, then a run of a row.
    pane.params.hoveredLink = 1;
    step("link hovered", false);
    pane.params.hoveredLink = 0;
    step("link left", false);
    pane.params.hoverRow = 6;
    pane.params.hoverColStart = 0;
    pane.params.hoverColEnd = 3;
    step("row 6 hovered", false);
    pane.params.hoverColEnd = 8;
    step("a longer run", false);
    pane.params.hoverRow = 2;
    step("row 2 hovered", false);
    pane.params.hoverRow = -1;
    step("no hover", false);
}

TEST_F(RowReuse, BlinkingRowsFollowTheBlinkPhase)
{
    terminal->feed("\x1b[?25lstill\r\n\x1b[5mblinking\x1b[0m\r\nstill too");
    step("visible phase");
    pane.params.textBlinkOn = false;
    const auto stats = step("hidden phase", false);
    // Only the row with blinking text builds again.
    EXPECT_EQ(stats.rowsBuilt, 1u);
    pane.params.textBlinkOn = true;
    step("visible again", false);
}

TEST_F(RowReuse, AScrolledRowIsCopiedToItsNewPlace)
{
    // Rows of styles; the rows that a scroll moves copy their last build,
    // moved by whole rows, and draw as rows built again.
    auto lines = [&](const char* prefix, int count) {
        for (int i = 0; i < count; ++i)
            terminal->feed(std::string("\r\n\x1b[3") + char('1' + i % 7) + "m" + prefix + " " + std::to_string(i)
                           + "\x1b[0m \x1b[4mu\x1b[0m");
    };
    terminal->feed("\x1b[?25l\x1b[1;1Hfirst");
    lines("row", R - 1);
    step("first frame");
    lines("up", 1);
    auto stats = step("scroll up by one");
    EXPECT_EQ(stats.rowsKept, std::size_t(R - 1));
    EXPECT_EQ(stats.rowsBuilt, 1u);
    lines("more", 3);
    stats = step("scroll up by three");
    EXPECT_EQ(stats.rowsKept, std::size_t(R - 3));
    terminal->feed("\x1b[2T");
    stats = step("scroll down by two");
    EXPECT_EQ(stats.rowsKept, std::size_t(R - 2));
    // Scrolls inside margins (DECSTBM): the rows outside stay, the rows
    // inside move up, then down. The new blank row copies a blank row that
    // the scroll down left at the top.
    terminal->feed("\x1b[3;6r\x1b[S");
    stats = step("scroll up inside the margins");
    EXPECT_EQ(stats.rowsKept, std::size_t(R));
    // The two new blank rows copy the blank row of the last build, and the
    // rows that they replace move down from there.
    terminal->feed("\x1b[2T");
    stats = step("scroll down inside the margins");
    EXPECT_EQ(stats.rowsKept, std::size_t(R));
    terminal->feed("\x1b[r\x1b[8;1H");
    // A selection and search matches paint by place: a scroll under them.
    selection = selectionOf(2, 1, 9);
    step("selection");
    lines("sel", 2);
    step("scroll under the selection");
    selection = {};
    step("no selection");
    const auto matches = AfterglowVt::findAll(terminal->screen(), U"sel");
    ASSERT_FALSE(matches.empty());
    search = {&matches, 0, packRgba(200, 0, 0), packRgba(0, 200, 0), packRgba(1, 2, 3)};
    step("matches");
    lines("match", 1);
    step("scroll under the matches");
    search = {};
    step("no matches");
    lines("after", 1);
    stats = step("scroll after the matches");
    EXPECT_EQ(stats.rowsKept, std::size_t(R - 1));
    // The history view: rows move as the view scrolls, up and down.
    terminal->scrollViewport(3);
    stats = step("history view back three");
    EXPECT_EQ(stats.rowsKept, std::size_t(R - 3));
    terminal->scrollViewport(-1);
    stats = step("history view forward one");
    EXPECT_EQ(stats.rowsKept, std::size_t(R - 1));
    terminal->scrollViewport(5);
    step("history view back five");
    terminal->scrollViewport(-7);
    step("history view at the bottom");
}

TEST_F(RowReuse, AnEditOfTheCellsAfterTheCaptureIsDrawn)
{
    // A preedit writes into the cells of a capture and forgets the row; a
    // writer that does not, changes the version.
    terminal->feed("\x1b[?25labc\r\ndef");
    step("first frame");
    snapshot.capture(*terminal);
    snapshot.cells[0].cp = U'X';
    snapshot.forgetRow(0);
    auto stats = step("row 0 edited after its capture", false);
    EXPECT_EQ(stats.rowsBuilt, 1u);
    snapshot.cells[std::size_t(C)].cp = U'Y';
    ++snapshot.version;
    stats = step("row 1 edited with a new version", false);
    EXPECT_EQ(stats.rowsKept, 0u);
}

TEST_F(Render, PaneDockTextBlinksWithItsPane)
{
    // Blinking text in a pane dock follows the pane's blink phase.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[5;38;2;255;255;255m\xe2\x96\x88");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    ASSERT_TRUE(dockSnapshot.hasBlinkingText);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.docks.push_back({&dockSnapshot, QRect(0, (Rows - 1) * ch, size.width(), ch)});
    const QPoint onText = cellCenter(0, Rows - 1);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xFF000000u), onText, qRgb(255, 255, 255));
    pane.params.textBlinkOn = false;
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xFF000000u), onText, rgb(dockSnapshot.defaultBg));
    pane.params.textBlinkOn = true;
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xFF000000u), onText, qRgb(255, 255, 255));
}

TEST_F(Render, PaneDockMovedByARowIsDrawnAtItsNewPlace)
{
    // The same dock snapshot, unchanged, at another place: its cached
    // instances are built again for the new rectangle.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    const QRgb red = rgb(dockSnapshot.cells[0].bg);
    const QRgb background = rgb(snapshot.defaultBg);
    ASSERT_NE(red, background);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    const QRect bottom(0, (Rows - 1) * ch, size.width(), ch);
    pane.docks.push_back({&dockSnapshot, bottom});
    QImage image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, cellCenter(3, Rows - 1), red);
    EXPECT_PIXEL(image, cellCenter(3, Rows - 2), background);
    pane.docks.clear();
    pane.docks.push_back({&dockSnapshot, bottom.translated(0, -ch)});
    image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, cellCenter(3, Rows - 2), red);
    EXPECT_PIXEL(image, cellCenter(3, Rows - 1), background);
}

TEST_F(Render, PaneDocksShowInOtherTabsTheTabBeingLeftAndTheClosedPane)
{
    // A red dock on row 0 of a blue pane that is not in the current tab:
    // an overview card of another tab, the tab a switch leaves, and a
    // closed pane's last frame each show it in their image.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot blue = snapshot;
    blue.defaultBg = 0xFFC00000u;
    AfterglowVt::Terminal dockTerminal(Cols, 1, host);
    dockTerminal.resize(Cols, 1, cw, ch);
    dockTerminal.feed("\x1b[?25l\x1b[41m\x1b[2K");
    PaneSnapshot dockSnapshot;
    dockSnapshot.capture(dockTerminal);
    const QRgb red = rgb(dockSnapshot.cells[0].bg);
    const QSize size(Cols * cw * 2, Rows * ch);
    WindowRenderer::Pane current{&snapshot, {}};
    current.params.rect = QRect(QPoint(), size);
    current.params.focused = true;
    WindowRenderer::Pane other{&blue, {}};
    other.params.rect = current.params.rect;
    other.docks.push_back({&dockSnapshot, QRect(0, 0, size.width(), ch)});
    const QPoint inDock(size.width() / 4, ch / 2), belowDock(size.width() / 4, ch * 5 / 2);

    {
        SCOPED_TRACE("overview card of another tab");
        auto program = panesShader("card", "return vec4(paneTexel(1, uv).rgb, 1.0);");
        ASSERT_TRUE(compiledShader(program));
        ShaderChains chains;
        chains.overview = {program};
        renderer->setShaderChains(chains);
        auto overview = overviewAt(true, 1.0f, 0.0f, Clock::now(), Clock::now());
        overview.otherTabs = {tabOf(1, {other})};
        renderer->setOverview(overview);
        const QImage image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
        EXPECT_PIXEL(image, inDock, red);
        EXPECT_PIXEL(image, belowDock, qRgb(0, 0, 0xC0));
        renderer->setOverview({});
    }
    {
        SCOPED_TRACE("the tab being left");
        auto program = panesShader("leaving", "return vec4(previousTabTexel(uv).rgb, 1.0);");
        ASSERT_TRUE(compiledShader(program));
        ShaderChains chains;
        chains.tabTransition = {program};
        renderer->setShaderChains(chains);
        renderer->setTabTransition(switchFrom(0.5f, 1.0f, tabOf(1, {other})));
        const QImage image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
        EXPECT_PIXEL(image, inDock, red);
        EXPECT_PIXEL(image, belowDock, qRgb(0, 0, 0xC0));
        renderer->setTabTransition({});
    }
    {
        SCOPED_TRACE("the closed pane");
        auto program =
            panesShader("closed", "return vec4(closingPaneActive() ? closingPaneTexel(uv).rgb : vec3(1.0), 1.0);");
        ASSERT_TRUE(compiledShader(program));
        ShaderChains chains;
        chains.paneEffects = {program};
        renderer->setShaderChains(chains);
        WindowRenderer::Pane ghost = other;
        ghost.params.rect = QRect(QPoint(), QSize(size.width() / 2, size.height()));
        ghost.docks.clear();
        ghost.docks.push_back({&dockSnapshot, QRect(0, 0, size.width() / 2, ch)});
        renderer->setPaneEffects({true, true, ghost, 0.25f});
        const QImage image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
        EXPECT_PIXEL(image, inDock, red);
        EXPECT_PIXEL(image, belowDock, qRgb(0, 0, 0xC0));
        renderer->setPaneEffects({});
    }
}

TEST_F(Render, PersistentBufferAccumulatesAcrossFramesAndAllScopes)
{
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(0, 0), size);
    for (bool half : {false, true})
        for (int scope = 0; scope < 5; ++scope) {
            PackSource src;
            src.id = QStringLiteral("feedback");
            PackBuffer buffer;
            buffer.feedback = true;
            buffer.halfFloat = half;
            buffer.scale = .5f;
            buffer.code =
                "#include <terminal_multipass.glsl>\n"
                "vec4 pTerminal(vec2 uv){vec4 c=texture(iChannel0,uv)+vec4(customParams[0].x,0,0,0);c.a=1.;return c;}";
            src.buffers = {buffer};
            src.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
            QString error;
            auto compiled = compilePack(src, &error);
            ASSERT_TRUE(compiled) << error.toStdString();
            auto program = compiled->instance(QStringLiteral("feedback-live"));
            ShaderChains chains;
            auto* chain = scope == 0 ? &chains.background
                : scope == 1         ? &chains.text
                : scope == 2         ? &chains.cursor
                : scope == 3         ? &chains.pane
                                     : &chains.window;
            chain->push_back(program);
            renderer->setShaderChains(chains);
            ShaderParameterValues values;
            values.paramMask = 1;
            values.params[0] = .1f;
            pane.params.shaderParameters.insert(program->instanceId(), values);
            renderer->setClockOverride(1.f);
            auto image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
            EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(26, 0, 0));
            renderer->setClockOverride(2.f);
            image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
            EXPECT_PIXEL_NEAR(image, cellCenter(2, 2), qRgb(51, 0, 0), 3);
            renderer->setClockOverride(.5f); // Clock rewind resets accumulation.
            image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
            EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(26, 0, 0));
            renderer->setShaderChains(chains); // Reload is also a reset.
            image = renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
            EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(26, 0, 0));
            image = renderer->renderToImage(size + QSize(cw, ch), {pane}, {}, 0xFF000000u);
            EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(26, 0, 0));
        }
}

TEST_F(Render, PersistentBufferIsolatesPanesAndResetsIdentityAndTheme)
{
    PackSource src;
    src.id = QStringLiteral("isolation");
    PackBuffer buffer;
    buffer.feedback = true;
    buffer.scale = .375f;
    buffer.code =
        "#include <terminal_multipass.glsl>\n"
        "vec4 pTerminal(vec2 uv){vec4 c=texture(iChannel0,uv+vec2(10,0))+vec4(customParams[0].x,0,0,0);c.a=1.;return "
        "c;}";
    src.buffers = {buffer};
    src.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    QString error;
    auto p = compilePack(src, &error);
    ASSERT_TRUE(p) << error.toStdString();
    auto program = p->instance(QStringLiteral("isolation"));
    ShaderChains chains;
    chains.background = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw + 3, Rows * ch + 1), frame(size.width() * 2, size.height());
    WindowRenderer::Pane left{&snapshot, {}}, right{&other, {}};
    left.params.rect = QRect(QPoint(0, 0), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = .1f;
    left.params.shaderParameters.insert(program->instanceId(), values);
    // The right pane adds its own step every frame, and none of the left
    // pane's resets touch it: 13 a frame in its 8-bit buffer.
    ShaderParameterValues own;
    own.paramMask = 1;
    own.params[0] = .05f;
    right.params.shaderParameters.insert(program->instanceId(), own);
    const QPoint inRight = cellCenter(2, 2) + QPoint(size.width(), 0);
    renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    auto image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(51, 0, 0));
    EXPECT_PIXEL(image, inRight, qRgb(26, 0, 0));
    left.params.shaderParameters.clear();
    left.params.rect.setWidth(size.width() - cw); // Geometry reset.
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(0, 0, 0));
    EXPECT_PIXEL(image, inRight, qRgb(39, 0, 0));
    left.params.shaderParameters.insert(program->instanceId(), values);
    renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    left.params.shaderParameters.clear();
    PaneSnapshot newTab = snapshot;
    left.snapshot = &newTab;
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(0, 0, 0));
    EXPECT_PIXEL(image, inRight, qRgb(65, 0, 0));
    left.params.shaderParameters.insert(program->instanceId(), values);
    renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    left.params.shaderParameters.clear();
    newTab.defaultBg = 0xFF102030u;
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(0, 0, 0));
    EXPECT_PIXEL(image, inRight, qRgb(91, 0, 0));
}

namespace {
/// A pack that paints its whole region in @p color: what a pane's own chain draws.
ShaderProgramPtr solidProgram(const char* id, const char* color)
{
    ShaderProgramSource src;
    src.id = QString::fromLatin1(id);
    src.code = QByteArray("vec4 pTerminal(vec2 uv){return ") + color + ";}";
    QString error;
    auto program = ShaderProgram::compile(src, &error);
    EXPECT_TRUE(program) << error.toStdString();
    return program ? program->instance(QString::fromLatin1(id) + QStringLiteral("-pushed")) : nullptr;
}
} // namespace

TEST_F(Render, PaneChainsRunOnTheirPaneAndLeaveTheOtherPanesBuffers)
{
    PackSource src;
    src.id = QStringLiteral("accumulate");
    PackBuffer buffer;
    buffer.feedback = true;
    buffer.scale = .375f;
    buffer.code =
        "#include <terminal_multipass.glsl>\n"
        "vec4 pTerminal(vec2 uv){vec4 c=texture(iChannel0,uv)+vec4(customParams[0].x,0,0,0);c.a=1.;return c;}";
    src.buffers = {buffer};
    src.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    QString error;
    auto p = compilePack(src, &error);
    ASSERT_TRUE(p) << error.toStdString();
    auto program = p->instance(QStringLiteral("accumulate"));
    ShaderChains chains;
    chains.background = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw + 3, Rows * ch + 1), frame(size.width() * 2, size.height());
    WindowRenderer::Pane left{&snapshot, {}}, right{&other, {}};
    left.params.id = 1;
    right.params.id = 2;
    left.params.rect = QRect(QPoint(0, 0), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = .05f;
    left.params.shaderParameters.insert(program->instanceId(), values);
    right.params.shaderParameters.insert(program->instanceId(), values);
    const QPoint inLeft = cellCenter(2, 2), inRight = cellCenter(2, 2) + QPoint(size.width(), 0);
    // Each frame adds 13 in each pane's 8-bit buffer.
    renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    auto image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(26, 0, 0));
    EXPECT_PIXEL(image, inRight, qRgb(26, 0, 0));
    // The left pane's text layer gets a pack of its own: the right pane keeps
    // its buffer, and so does the left pane's background chain.
    auto green = solidProgram("green", "vec4(0,1,0,1)");
    ASSERT_TRUE(green);
    PaneShaderChains own;
    own.text = {green};
    renderer->setPaneChains(1, own);
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(0, 255, 0));
    EXPECT_PIXEL(image, inRight, qRgb(39, 0, 0));
    // A pane chain step of the right pane runs after its configured pane
    // chain (none here), over the whole pane.
    auto blue = solidProgram("blue", "vec4(0,0,1,1)");
    ASSERT_TRUE(blue);
    PaneShaderChains whole;
    whole.pane = {blue};
    renderer->setPaneChains(2, whole);
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(0, 255, 0));
    EXPECT_PIXEL(image, inRight, qRgb(0, 0, 255));
    // Released: both panes show their buffers, which went on under the packs.
    renderer->setPaneChains(1, {});
    renderer->setPaneChains(2, {});
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(65, 0, 0));
    EXPECT_PIXEL(image, inRight, qRgb(65, 0, 0));
}

TEST_F(Render, APaneChainAloneTurnsShadersOnAndOffForItsPane)
{
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw, Rows * ch), frame(size.width() * 2, size.height());
    WindowRenderer::Pane left{&snapshot, {}}, right{&other, {}};
    left.params.id = 1;
    right.params.id = 2;
    left.params.rect = QRect(QPoint(0, 0), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    const QPoint inLeft = cellCenter(2, 2), inRight = cellCenter(2, 2) + QPoint(size.width(), 0);
    renderer->setShaderChains({});
    auto image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    const QRgb plain = image.pixel(inRight);
    // No configured chain: the pane's own text pack still runs, in layers.
    auto green = solidProgram("green", "vec4(0,1,0,1)");
    ASSERT_TRUE(green);
    PaneShaderChains own;
    own.text = {green};
    renderer->setPaneChains(1, own);
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(0, 255, 0));
    EXPECT_PIXEL(image, inRight, plain);
    // A configured chain that goes keeps the pane's pack.
    renderer->setShaderChains({});
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(0, 255, 0));
    renderer->setPaneChains(1, {});
    image = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(image, inLeft, plain);
    EXPECT_PIXEL(image, inRight, plain);
}

TEST_F(Render, BufferFormatRetainsHdrAndNonfeedbackClears)
{
    for (bool half : {false, true}) {
        PackSource src;
        src.id = QStringLiteral("buffer-format");
        PackBuffer buffer;
        buffer.halfFloat = half;
        // Red goes past 1, which only a half-float buffer keeps. Green stays
        // below 1 in both: a buffer that kept its last frame would double it.
        buffer.code =
            "#include <terminal_multipass.glsl>\n"
            "vec4 pTerminal(vec2 uv){vec4 t=texture(iChannel0,uv);return vec4(t.r+4.,t.g+.25,0,1);}";
        src.buffers = {buffer};
        src.code =
            "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){vec4 t=texture(iChannel0,uv);return "
            "vec4(t.r/4.,t.g,0,1);}";
        QString error;
        auto program = compilePack(src, &error);
        ASSERT_TRUE(program);
        ShaderChains chains;
        chains.pane = {program};
        renderer->setShaderChains(chains);
        auto image = render("\x1b[?25l");
        EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(half ? 255 : 64, 64, 0));
        image = render(""); // No feedback: input remains clear on every pass.
        EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(half ? 255 : 64, 64, 0));
    }
}

TEST_F(Render, FeedbackBufferGoesOnWhileAnHdrEventChainStartsAndEnds)
{
    // The HDR overview changes the window textures' format; the always-on
    // window chain's feedback buffer has its own and keeps accumulating.
    PackSource src;
    src.id = QStringLiteral("feedback-under-hdr");
    PackBuffer buffer;
    buffer.feedback = true;
    buffer.code =
        "#include <terminal_multipass.glsl>\n"
        "vec4 pTerminal(vec2 uv){vec4 c=texture(iChannel0,uv)+vec4(customParams[0].x,0,0,0);c.a=1.;return c;}";
    src.buffers = {buffer};
    src.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    QString error;
    auto compiled = compilePack(src, &error);
    ASSERT_TRUE(compiled) << error.toStdString();
    auto program = compiled->instance(QStringLiteral("feedback-under-hdr"));
    ShaderChains chains;
    chains.window = {program};
    chains.overview = {layerShader("hdr-overview", "", true)};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = .1f;
    pane.params.shaderParameters.insert(program->instanceId(), values);
    auto frameAt = [&](float seconds) {
        renderer->setClockOverride(seconds);
        return renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
    };
    EXPECT_PIXEL(frameAt(1.f), cellCenter(2, 2), qRgb(26, 0, 0));
    EXPECT_PIXEL_NEAR(frameAt(2.f), cellCenter(2, 2), qRgb(51, 0, 0), 3);
    const auto now = Clock::now();
    renderer->setOverview(overviewAt(true, 1.0f, 0.0f, now, now));
    ASSERT_TRUE(renderer->overviewShowing());
    EXPECT_PIXEL_NEAR(frameAt(3.f), cellCenter(2, 2), qRgb(77, 0, 0), 4);
    renderer->setOverview(overviewAt(false, 0.0f, 0.0f, now, now));
    ASSERT_FALSE(renderer->overviewShowing());
    EXPECT_PIXEL_NEAR(frameAt(4.f), cellCenter(2, 2), qRgb(102, 0, 0), 5);
    renderer->setClockOverride(std::nullopt);
}

TEST_F(Render, BufferInstanceLimitUsesTransparentFallback)
{
    PackSource src;
    src.id = QStringLiteral("bounded");
    PackBuffer buffer;
    buffer.feedback = true;
    buffer.code = "vec4 pTerminal(vec2 uv){return vec4(.5,0,0,1);}";
    src.buffers = {buffer};
    src.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    QString error;
    auto program = compilePack(src, &error);
    ASSERT_TRUE(program);
    // Each step of the chain is an occurrence (PostChain::runGraph): 32 of
    // them get their buffers, and the last one draws its opaque red. The
    // 33rd gets a transparent buffer, and the chain ends in it.
    for (const int copies : {32, 33}) {
        SCOPED_TRACE(copies);
        ShaderChains chains;
        for (int i = 0; i < copies; ++i)
            chains.pane.push_back(program);
        renderer->setShaderChains(chains);
        const int alpha = copies > 32 ? 0 : 255;
        auto image = render("\x1b[?25l");
        EXPECT_EQ(image.pixelColor(cellCenter(2, 2)).alpha(), alpha);
        image = render("");
        EXPECT_EQ(image.pixelColor(cellCenter(2, 2)).alpha(), alpha);
    }
    src.buffers.front().scale = 0;
    EXPECT_FALSE(compilePack(src, &error));
}

TEST_F(Render, ExplicitColorConversionsPreserveAlphaAndLinearLight)
{
    // Averaging black and white in linear light is approximately sRGB .735.
    ShaderChains chains;
    chains.window = {layerShader("linear-mix", R"(
        vec4 a=toLinearPremultiplied(vec4(0.0,0.0,0.0,0.5));
        vec4 b=toLinearPremultiplied(vec4(0.5,0.5,0.5,0.5));
        fragColor=toSrgbPremultiplied(mix(a,b,.5));
    )")};
    renderer->setShaderChains(chains);
    auto image = render("\x1b[?25l", true, 128);
    auto pixel = image.pixel(cellCenter(2, 2));
    EXPECT_NEAR(qAlpha(pixel), 128, 1);
    // pixelColor() returns straight color components from premultiplied storage.
    EXPECT_NEAR(image.pixelColor(cellCenter(2, 2)).redF(), .735, .02);
}

TEST_F(Render, IdentityLayerShadersChangeNothing)
{
    // Coloured cells, an underline, translucency and a block cursor on a letter.
    const std::string content = "\x1b[2 q\x1b[42m bg \x1b[0m \x1b[4mul\x1b[0m █x\x1b[1D";
    const QImage plain = render(content, true, 200);
    ShaderChains chains;
    chains.background = {ShaderProgram::passthrough()};
    chains.text = {ShaderProgram::passthrough()};
    chains.cursor = {ShaderProgram::passthrough(), ShaderProgram::passthrough()};
    renderer->setShaderChains(std::move(chains));
    const QImage layered = render("", true, 200);
    ASSERT_EQ(plain.size(), layered.size());
    int worst = 0;
    for (int y = 0; y < plain.height(); ++y) {
        for (int x = 0; x < plain.width(); ++x) {
            const QRgb a = plain.pixel(x, y);
            const QRgb b = layered.pixel(x, y);
            worst = std::max({worst, std::abs(qRed(a) - qRed(b)), std::abs(qGreen(a) - qGreen(b)),
                              std::abs(qBlue(a) - qBlue(b)), std::abs(qAlpha(a) - qAlpha(b))});
        }
    }
    EXPECT_LE(worst, 1);
}

TEST_F(Render, LayerShadersSeeOnlyTheirLayer)
{
    // A full block (text) at 0, a blank cell at 1.
    const std::string content = "\x1b[?25l█";
    const QImage plain = render(content);
    ShaderChains chains;
    chains.text = {layerShader("red-text", "fragColor = vec4(c.a, 0.0, 0.0, c.a);")};
    renderer->setShaderChains(std::move(chains));
    QImage img = render("");
    EXPECT_PIXEL(img, cellCenter(0, 0), qRgb(255, 0, 0));
    EXPECT_PIXEL(img, cellCenter(1, 0), plain.pixel(cellCenter(1, 0)));

    chains = {};
    chains.background = {layerShader("blue-bg", "fragColor = vec4(0.0, 0.0, c.a, c.a);")};
    renderer->setShaderChains(std::move(chains));
    img = render("");
    EXPECT_PIXEL(img, cellCenter(0, 0), rgb(snapshot.defaultFg));
    EXPECT_PIXEL(img, cellCenter(1, 0), qRgb(0, 0, 255));
}

TEST_F(Render, AudioSpectrumIsSharedAcrossPanesAndClearsOnStop)
{
    // The device is shared: a failed assertion leaves no spectrum to the next test.
    const auto clearSpectrum = qScopeGuard([] {
        s_device->setAudioSpectrum({});
    });
    ShaderProgramSource source;
    source.id = QStringLiteral("audio");
    source.code = R"(
#include <terminal_audio.glsl>
vec4 pTerminal(vec2 uv) {
    if (uv.x > 0.5)
        return vec4(audioBar(0), audioBarSmooth(0.5), audioBar(63), 1.0);
    return vec4(getBass(), getMids(), getTreble(), 1.0);
})";
    QString error;
    auto shader = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(shader) << error.toStdString();
    EXPECT_TRUE(shader->requiresAudio());
    EXPECT_FALSE(shader->animated()); // Spectrum updates, not a busy render loop.
    ShaderChains chains;
    chains.pane = {shader};
    EXPECT_TRUE(chains.audioReactive());
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane left{&snapshot, {}}, right{&snapshot, {}};
    left.params.rect = QRect(QPoint(0, 0), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    // A grey clear: black is the shader's, not a pane that was not drawn.
    auto draw = [&] {
        return renderer->renderToImage(QSize(size.width() * 2, size.height()), {left, right}, {}, 0xFF808080u);
    };
    std::array<float, GpuDevice::AudioBars> spectrum;
    std::fill(spectrum.begin(), spectrum.begin() + 20, 0.25f);
    std::fill(spectrum.begin() + 20, spectrum.begin() + 48, 0.5f);
    std::fill(spectrum.begin() + 48, spectrum.end(), 0.75f);
    s_device->setAudioSpectrum(spectrum);
    QImage img = draw();
    for (const QPoint offset : {QPoint(), QPoint(size.width(), 0)}) {
        EXPECT_PIXEL(img, cellCenter(1, 0) + offset, qRgb(64, 128, 191));
        EXPECT_PIXEL(img, cellCenter(15, 0) + offset, qRgb(64, 128, 191));
    }
    s_device->setAudioSpectrum({});
    img = draw();
    EXPECT_PIXEL(img, cellCenter(1, 0), qRgb(0, 0, 0));
    EXPECT_PIXEL(img, cellCenter(15, 0) + QPoint(size.width(), 0), qRgb(0, 0, 0));
    // Non-audio shaders see zeros even while another window uses capture.
    s_device->setAudioSpectrum(spectrum);
    source.code = "vec4 pTerminal(vec2 uv) { return vec4(uAudioLevels.xyz + float(iAudioSpectrumSize), 1.0); }";
    auto disabled = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(disabled);
    ASSERT_FALSE(disabled->requiresAudio());
    chains.pane = {disabled};
    renderer->setShaderChains(chains);
    img = draw();
    EXPECT_PIXEL(img, cellCenter(1, 0), qRgb(0, 0, 0));
    EXPECT_PIXEL(img, cellCenter(15, 0), qRgb(0, 0, 0));
    // Same-size reload must replace the fallback sampler with spectrum data.
    chains.pane = {shader};
    renderer->setShaderChains(chains);
    EXPECT_PIXEL(draw(), cellCenter(15, 0), qRgb(64, 128, 191));
    s_device->setAudioSpectrum({});
}

TEST_F(Render, TheDeviceWakesTheMemoryOfADiscreteGpuOnly)
{
    // The write that wakes the GPU's memory needs host-visible video memory,
    // which only a discrete GPU has. It goes to a page of its own, and a
    // frame drawn after it is the same.
    const auto* handles = static_cast<const QRhiVulkanNativeHandles*>(s_device->rhi()->nativeHandles());
    ASSERT_NE(handles, nullptr);
    QVulkanFunctions* functions = s_device->vulkanInstance()->functions();
    VkPhysicalDeviceProperties properties{};
    functions->vkGetPhysicalDeviceProperties(handles->physDev, &properties);
    VkPhysicalDeviceMemoryProperties memory{};
    functions->vkGetPhysicalDeviceMemoryProperties(handles->physDev, &memory);
    constexpr VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
        | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    bool videoMemory = false;
    for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        videoMemory |= (memory.memoryTypes[i].propertyFlags & wanted) == wanted;
    EXPECT_EQ(s_device->wakesMemory(), properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && videoMemory);
    const QImage before = render("\x1b[31mwake");
    s_device->wakeMemory();
    s_device->wakeMemory();
    EXPECT_EQ(draw(), before);
}

TEST_F(Render, IdleAudioEventChainBindsNoSpectrumBeforeItRuns)
{
    // A device of its own: the shared one may already hold a spectrum texture.
    GpuDevice device{FontSpec{}};
    device.rhi(nullptr);
    ASSERT_EQ(device.audioTexture(), nullptr);
    WindowRenderer fresh(device, nullptr);
    ShaderProgramSource source;
    source.id = QStringLiteral("audio-overview");
    source.code = R"(#include <terminal_audio.glsl>
vec4 pTerminal(vec2 uv) { return vec4(audioBar(0), 0.0, 1.0, 1.0); })";
    QString error;
    auto overview = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(overview) << error.toStdString();
    ASSERT_TRUE(overview->requiresAudio());
    ShaderChains chains;
    chains.window = {layerShader("red-window", "fragColor = vec4(1.0, 0.0, 0.0, 1.0);")};
    chains.overview = {overview};
    fresh.setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    // Closed: the window chain runs, and the audio slot binds the input
    // texture, because no spectrum texture exists yet.
    QImage image = fresh.renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, cellCenter(1, 0), qRgb(255, 0, 0));
    EXPECT_EQ(device.audioTexture(), nullptr);
    // Open: the frame that runs the overview creates and fills the spectrum.
    std::array<float, GpuDevice::AudioBars> spectrum;
    spectrum.fill(1.0f);
    device.setAudioSpectrum(spectrum);
    fresh.setOverview(overviewAt(true, 1.0f, 0.0f, Clock::now()));
    image = fresh.renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_NE(device.audioTexture(), nullptr);
    EXPECT_PIXEL(image, cellCenter(1, 0), qRgb(255, 0, 255));
}

TEST_F(Render, AudioInputSanitizesInvalidAndPartialFrames)
{
    std::array<float, GpuDevice::AudioBars> spectrum;
    spectrum.fill(1.0f);
    spectrum[0] = std::numeric_limits<float>::quiet_NaN();
    spectrum[1] = std::numeric_limits<float>::infinity();
    spectrum[2] = -1.0f;
    spectrum[3] = 9.0f;
    s_device->setAudioSpectrum(spectrum);
    EXPECT_EQ(s_device->audioSpectrumSize(), 64);
    EXPECT_NEAR(s_device->audioLevels()[0], std::sqrt(17.0f / 20.0f), 0.0001f);
    EXPECT_FLOAT_EQ(s_device->audioLevels()[1], 1.0f);
    s_device->setAudioSpectrum(std::span<const float>(spectrum.data(), 12));
    EXPECT_EQ(s_device->audioSpectrumSize(), 0);
    for (float value : s_device->audioLevels())
        EXPECT_EQ(value, 0);
}

TEST_F(Render, ScrollbackCombinesOnlyTheCurrentTabsPanes)
{
    ShaderChains chains;
    chains.pane = {layerShader("scrollback", "fragColor = vec4(uScrollback.xyz / 20.0, 1.0);")};
    chains.window = {layerShader("scrollback-window", "fragColor = vec4(c.r, uScrollback.yz / 20.0, 1.0);")};
    ASSERT_TRUE(chains.readsScrollback());
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l" + std::string(11, '\n'));
    snapshot.capture(*terminal);
    ASSERT_EQ(snapshot.scrollbackLines, 8u);
    AfterglowVt::Terminal other(Cols, Rows, host);
    other.feed("\x1b[?25l" + std::string(7, '\n'));
    PaneSnapshot rightSnapshot;
    rightSnapshot.capture(other);
    ASSERT_EQ(rightSnapshot.scrollbackLines, 4u);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane left{&snapshot, {}}, right{&rightSnapshot, {}};
    left.params.rect = QRect(QPoint(0, 0), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    const QSize frame(size.width() * 2, size.height());
    auto draw = [&](float time, const std::vector<WindowRenderer::Pane>& panes) {
        renderer->setClockOverride(time);
        return renderer->renderToImage(frame, panes, {}, 0xFF000000u);
    };
    auto img = draw(0, {left, right});
    EXPECT_PIXEL(img, cellCenter(1, 0), qRgb(102, 153, 153));
    EXPECT_PIXEL(img, cellCenter(1, 0) + QPoint(size.width(), 0), qRgb(51, 153, 153));
    EXPECT_FALSE(renderer->animating());

    // Output on a background tab is not among the renderer's supplied panes.
    AfterglowVt::Terminal background(Cols, Rows, host);
    background.feed("\x1b[?25l" + std::string(5, '\n'));
    PaneSnapshot backgroundSnapshot;
    backgroundSnapshot.capture(background);
    ASSERT_EQ(backgroundSnapshot.scrollbackLines, 2u);
    img = draw(0.1f, {left, right});
    EXPECT_PIXEL(img, cellCenter(1, 0), qRgb(102, 153, 153));
    EXPECT_FALSE(renderer->animating());

    // Selecting that tab replaces the raw total immediately and eases the look.
    left.snapshot = &backgroundSnapshot;
    img = draw(0.2f, {left});
    QRgb pixel = img.pixel(cellCenter(1, 0));
    EXPECT_NEAR(qRed(pixel), 26, 1);
    EXPECT_NEAR(qGreen(pixel), 26, 1);
    EXPECT_GT(qBlue(pixel), 26);
    EXPECT_LT(qBlue(pixel), 153);
    EXPECT_TRUE(renderer->animating());
    for (int i = 3; i <= 100; ++i)
        img = draw(float(i) * 0.1f, {left});
    EXPECT_PIXEL(img, cellCenter(1, 0), qRgb(26, 26, 26));
    EXPECT_FALSE(renderer->animating());

    background.clearScreenAndHistory();
    backgroundSnapshot.capture(background);
    img = draw(10.1f, {left});
    pixel = img.pixel(cellCenter(1, 0));
    EXPECT_EQ(qGreen(pixel), 0);
    EXPECT_GT(qBlue(pixel), 0);
    EXPECT_TRUE(renderer->animating());
    for (int i = 102; i <= 150; ++i)
        img = draw(float(i) * 0.1f, {left});
    EXPECT_PIXEL(img, cellCenter(1, 0), qRgb(0, 0, 0));
    EXPECT_FALSE(renderer->animating());
}

TEST_F(Render, ScrollbackHandlesPaneRemovalAndClockReset)
{
    ShaderChains chains;
    chains.background = {layerShader("scrollback", "fragColor = vec4(uScrollback.xyz / 20.0, 1.0);")};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l" + std::string(7, '\n'));
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane left{&snapshot, {}}, right{&other, {}};
    left.params.rect = QRect(QPoint(0, 0), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    renderer->setClockOverride(10);
    renderer->renderToImage(size * 2, {left, right}, {}, 0xFF000000u);
    renderer->setClockOverride(10.1f);
    auto img = renderer->renderToImage(size, {left}, {}, 0xFF000000u);
    EXPECT_NEAR(qGreen(img.pixel(cellCenter(1, 0))), 51, 1);
    EXPECT_GT(qBlue(img.pixel(cellCenter(1, 0))), 51);
    EXPECT_TRUE(renderer->animating());
    renderer->setClockOverride(0);
    img = renderer->renderToImage(size, {left}, {}, 0xFF000000u);
    EXPECT_PIXEL(img, cellCenter(1, 0), qRgb(51, 51, 51));
    EXPECT_FALSE(renderer->animating());
    renderer->setScrollbackLinesOverride(20);
    renderer->setClockOverride(0.1f);
    renderer->renderToImage(size, {left}, {}, 0xFF000000u);
    EXPECT_TRUE(renderer->animating());
    renderer->setShaderChains({});
    EXPECT_FALSE(renderer->animating());
}

TEST_F(Render, AgeOnlyShadersSettleThenWakeOnTheNextEvent)
{
    // Event ages are this program's only clock: the window renders every
    // frame while the youngest age it reads is below the settle time.
    ShaderChains chains;
    chains.window = {layerShader("cursor-age", "fragColor = vec4(c.rgb * clamp(cursorAge(), 0.0, 1.0), 1.0);")};
    ASSERT_FALSE(chains.window[0]->animated());
    EXPECT_EQ(chains.window[0]->eventAges(), unsigned(CursorAge));
    EXPECT_FLOAT_EQ(chains.window[0]->settleSeconds(), 2.0f);
    renderer->setShaderChains(chains);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.params.focused = true;
    auto draw = [&](double time, const std::string& output) {
        terminal->feed(output);
        snapshot.capture(*terminal);
        renderer->setClockOverride(time);
        renderer->renderToImage(size, {pane}, {}, 0xFF000000u);
    };
    draw(0, ""); // a pane seen for the first time has no event yet
    EXPECT_FALSE(renderer->animating());
    draw(1, "\x1b[3;5H");
    EXPECT_TRUE(renderer->animating());
    draw(2.9, "");
    EXPECT_TRUE(renderer->animating());
    draw(3.1, "");
    EXPECT_FALSE(renderer->animating());
    draw(10, "\x1b[1;1H");
    EXPECT_TRUE(renderer->animating());
    draw(12.1, "");
    EXPECT_FALSE(renderer->animating());

    // Only the ages a program reads wake it, after its own settle time.
    ShaderProgramSource source;
    source.id = QStringLiteral("focus-age");
    source.code = "vec4 pTerminal(vec2 uv) { return terminalTexel(uv) * clamp(focusAge(), 0.0, 1.0); }\n";
    source.settleSeconds = 0.5f;
    QString error;
    auto focus = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(focus) << error.toStdString();
    EXPECT_EQ(focus->eventAges(), unsigned(FocusAge));
    chains.window = {focus};
    renderer->setShaderChains(chains);
    draw(20, "\x1b[2;2H");
    EXPECT_FALSE(renderer->animating());
    pane.params.focused = false;
    draw(21, "");
    EXPECT_TRUE(renderer->animating());
    draw(21.6, "");
    EXPECT_FALSE(renderer->animating());

    // A signal's age counts from when the script set it.
    chains.window = {layerShader("signal-age", "fragColor = c * clamp(signalAge(3), 0.0, 1.0);")};
    EXPECT_EQ(chains.window[0]->eventAges(), unsigned(SignalAge));
    renderer->setShaderChains(chains);
    // The age is real time since the set, which a loaded machine stretches:
    // times far from the settle time (2 s) on both sides. A signal set a
    // minute ahead is younger than the settle time however long a frame
    // takes.
    pane.params.signals[3] = {1.0f, std::chrono::steady_clock::now() - std::chrono::seconds(5)};
    draw(30, "");
    EXPECT_FALSE(renderer->animating());
    pane.params.signals[3].at = std::chrono::steady_clock::now() + std::chrono::minutes(1);
    draw(30.1, "");
    EXPECT_TRUE(renderer->animating());
}

TEST_F(Render, HdrHighlightsSurviveLayersAndIntermediatePasses)
{
    const QImage plain = render("\x1b[?25l");
    ShaderChains chains;
    chains.background = {layerShader("hdr-light", "fragColor = vec4(4.0, 2.0, 0.5, 1.0);", true)};
    ASSERT_TRUE(chains.background[0]->requiresHdr());
    chains.pane = {ShaderProgram::passthrough()};
    chains.window = {ShaderProgram::passthrough(), layerShader("expose", "fragColor = vec4(c.rgb / 4.0, c.a);")};
    renderer->setShaderChains(chains);
    EXPECT_PIXEL(render(""), cellCenter(1, 0), qRgb(255, 128, 32));
    // Changing formats with an unchanged framebuffer size rebuilds compatible
    // targets and pipelines. Repeated toggles catch descriptor address reuse.
    for (int i = 0; i < 3; ++i) {
        ShaderChains ldr;
        ldr.background = {ShaderProgram::passthrough()};
        renderer->setShaderChains(ldr);
        EXPECT_PIXEL(render(""), cellCenter(1, 0), plain.pixel(cellCenter(1, 0)));
        renderer->setShaderChains(chains);
        EXPECT_PIXEL(render(""), cellCenter(1, 0), qRgb(255, 128, 32));
    }
    renderer->releaseSwapChain();
    EXPECT_PIXEL(render(""), cellCenter(1, 0), qRgb(255, 128, 32));
}

TEST_F(Render, HdrTextHistoryPreservesRadiance)
{
    ShaderChains chains;
    chains.text = {layerShader("hdr-history", R"(
        fragColor = max(vec4(c.rgb * 4.0, c.a), texture(uPreviousText, uv) * 0.5);
    )",
                               true)};
    chains.window = {layerShader("expose", "fragColor = vec4(c.rgb / 4.0, c.a);")};
    renderer->setShaderChains(chains);
    const std::string content = "\x1b[?25l\x1b]11;#000000\x1b\\\x1b[38;2;255;0;0m█";
    EXPECT_PIXEL(render(content), cellCenter(0, 0), qRgb(255, 0, 0));
    EXPECT_PIXEL(render("\x1b[2J"), cellCenter(0, 0), qRgb(128, 0, 0));
    EXPECT_PIXEL(render(""), cellCenter(0, 0), qRgb(64, 0, 0));
}

TEST_F(Render, TextHistoryDecaysAndResets)
{
    ShaderChains chains;
    chains.text = {layerShader("history", R"(
        vec4 previous = texture(uPreviousText, uv);
        fragColor = max(c, previous * 0.5);
    )")};
    renderer->setShaderChains(chains);
    EXPECT_TRUE(renderer->animating());
    renderer->setClockOverride(1.0f);
    // A red block makes the previous frame unambiguous at the cell centre.
    const QImage first = render("\x1b[?25l\x1b]11;#000000\x1b\\\x1b[38;2;255;0;0m█");
    EXPECT_PIXEL(first, cellCenter(0, 0), qRgb(255, 0, 0));
    renderer->setClockOverride(1.1f);
    const QImage second = render("\x1b[2J\x1b[H");
    EXPECT_PIXEL(second, cellCenter(0, 0), qRgb(128, 0, 0));
    EXPECT_PIXEL(second, cellCenter(1, 0), qRgb(0, 0, 0));
    renderer->setClockOverride(1.2f);
    EXPECT_PIXEL(render(""), cellCenter(0, 0), qRgb(64, 0, 0));
    renderer->setShaderChains(chains);
    EXPECT_PIXEL(render(""), cellCenter(0, 0), qRgb(0, 0, 0));

    render("█");
    // A theme switch must not resurrect the old text.
    EXPECT_PIXEL(render("\x1b[2J\x1b]11;#000020\x1b\\"), cellCenter(0, 0), qRgb(0, 0, 32));
    render("\x1b[H█");
    renderer->setClockOverride(0.5f);
    EXPECT_PIXEL(render("\x1b[2J"), cellCenter(0, 0), qRgb(0, 0, 32));
    renderer->setShaderChains({});
    EXPECT_FALSE(renderer->animating());
    EXPECT_PIXEL(render(""), cellCenter(0, 0), qRgb(0, 0, 32));
}

TEST_F(Render, TextHistoryDoesNotLeakAcrossPanesOrLayouts)
{
    ShaderChains chains;
    chains.text = {layerShader("history", "fragColor = max(c, texture(uPreviousText, uv) * 0.5);")};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l\x1b]11;#000000\x1b\\\x1b[38;2;255;0;0m█");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane left{&snapshot, {}}, right{&other, {}};
    left.params.rect = QRect(QPoint(0, 0), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    const QSize frame(size.width() * 2, size.height());
    renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    terminal->feed("\x1b[2J");
    // Each pane captures into its own snapshot, as Pane does: an assignment
    // would make a new snapshot identity, which is a new pane to the renderer.
    snapshot.capture(*terminal);
    other.capture(*terminal);
    QImage img = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(img, cellCenter(0, 0), qRgb(128, 0, 0));
    EXPECT_PIXEL(img, cellCenter(0, 0) + QPoint(size.width(), 0), qRgb(128, 0, 0));
    // Same framebuffer, changed split geometry: both histories are cleared.
    left.params.rect.setWidth(size.width() - cw);
    right.params.rect.setLeft(size.width() - cw);
    img = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(img, cellCenter(0, 0), qRgb(0, 0, 0));
    EXPECT_PIXEL(img, cellCenter(0, 0) + QPoint(size.width(), 0), qRgb(0, 0, 0));
    terminal->feed("\x1b[H█");
    snapshot.capture(*terminal);
    renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    PaneSnapshot newTab = other;
    left.snapshot = &newTab;
    img = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(img, cellCenter(0, 0), qRgb(0, 0, 0));
    // Resize reallocates and clears the history texture: a history that
    // holds half a block shows none of it at the new size.
    terminal->feed("\x1b[H█");
    newTab.capture(*terminal);
    renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    terminal->feed("\x1b[2J");
    newTab.capture(*terminal);
    img = renderer->renderToImage(frame, {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(img, cellCenter(0, 0), qRgb(128, 0, 0));
    img = renderer->renderToImage(frame + QSize(cw, ch), {left, right}, {}, 0xFF000000u);
    EXPECT_PIXEL(img, cellCenter(0, 0), qRgb(0, 0, 0));
}

TEST_F(Render, IconsTakeTwoCellsBeforeABlank)
{
    // A Nerd Font icon followed by a blank is fitted to two cells and
    // centred, as prompts expect; one followed by text keeps to its cell.
    auto inkIn = [&](const QImage& img, int col) {
        int ink = 0;
        for (int y = 0; y < ch; ++y) {
            for (int x = col * cw; x < (col + 1) * cw; ++x) {
                ink += img.pixel(x, y) != rgb(snapshot.defaultBg);
            }
        }
        return ink;
    };
    // Without a Nerd Font the icon is the primary face's .notdef box.
    if (!hasGlyph(*renderer->fonts().fonts, U'\uf015')) {
        GTEST_SKIP() << "no font with Nerd Font icons";
    }
    const QImage spaced = render("\x1b[?25l\uf015 ");
    EXPECT_GT(inkIn(spaced, 1), 0);
    // Centred over both cells: about as much ink in each.
    const double ratio = double(inkIn(spaced, 0)) / std::max(1, inkIn(spaced, 1));
    EXPECT_GT(ratio, 0.6);
    EXPECT_LT(ratio, 1.6);
    terminal->feed("\x1b[2J\x1b[H");
    const QImage tight = render("\uf015\uf015\uf015");
    EXPECT_GT(inkIn(tight, 0), 0);
    EXPECT_GT(inkIn(tight, 1), 0);
}

TEST_F(Render, AnEmojiThatVs15NarrowedStaysInItsCell)
{
    // U+3030 WAVY DASH is wide; VS15 makes it one cell, as in kitty. Its
    // text glyph is as wide as the emoji, and is fitted to the one cell.
    auto inkIn = [&](const QImage& img, int col) {
        int ink = 0;
        for (int y = 0; y < ch; ++y) {
            for (int x = col * cw; x < (col + 1) * cw; ++x) {
                ink += img.pixel(x, y) != rgb(snapshot.defaultBg);
            }
        }
        return ink;
    };
    if (!hasGlyph(*renderer->fonts().fonts, U'〰')) {
        GTEST_SKIP() << "no font with U+3030";
    }
    const QImage img = render("\x1b[?25l〰︎");
    EXPECT_GT(inkIn(img, 0), 0);
    EXPECT_EQ(inkIn(img, 1), 0);
}

TEST_F(Render, ShaderChainsSurviveTranslucencyChanges)
{
    // Toggling translucency releases the swapchain; the shaders must stay.
    ShaderChains chains;
    chains.text = {layerShader("red-text", "fragColor = vec4(c.a, 0.0, 0.0, c.a);")};
    renderer->setShaderChains(std::move(chains));
    render("");
    renderer->releaseSwapChain();
    const QImage img = render("\x1b[?25l\u2588");
    EXPECT_PIXEL(img, cellCenter(0, 0), qRgb(255, 0, 0));
}

TEST_F(Render, BlockCursorLayerStaysUnderItsText)
{
    // The cursor on a full block: its text takes the background colour and
    // must stay over the (now green) cursor.
    const std::string content = "\x1b[2 q█ \x1b[2D";
    ShaderChains chains;
    chains.cursor = {layerShader("green-cursor", "fragColor = vec4(0.0, c.a, 0.0, c.a);")};
    renderer->setShaderChains(std::move(chains));
    const QImage img = render(content);
    EXPECT_PIXEL(img, cellCenter(0, 0), rgb(snapshot.defaultBg));

    // A bar cursor goes over the text instead.
    const QImage bar = render("\x1b[6 q");
    EXPECT_PIXEL(bar, QPoint(0, ch / 2), qRgb(0, 255, 0));
}

TEST_F(Render, MultipleCursorsMixBlocksAndBeamsWithHiddenMainCursor)
{
    const std::string content = "\x1b[?25l\x1b[2 q█ █\x1b[>1;2:1:1 q\x1b[>2;2:1:3 q";
    auto img = render(content);
    EXPECT_PIXEL(img, cellCenter(0, 0), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, QPoint(2 * cw, ch / 2), rgb(snapshot.cursorColor));
    ShaderChains chains;
    chains.cursor = {layerShader("green-cursors", "fragColor = vec4(0.0, c.a, 0.0, c.a);")};
    renderer->setShaderChains(std::move(chains));
    img = render("");
    EXPECT_PIXEL(img, cellCenter(0, 0), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, QPoint(2 * cw, ch / 2), qRgb(0, 255, 0));
    terminal->feed("\x1b[>0;4 q");
    snapshot.capture(*terminal);
    EXPECT_TRUE(snapshot.extraCursors.empty());
}

TEST_F(Render, UnicodePlaceholderImageSurvivesSnapshotCapture)
{
    const QImage img = render(
        "\x1b[?25l\x1b_Ga=T,f=32,s=1,v=1,i=7,p=1,U=1,c=1,r=1,q=2;/wAA/w==\x1b\\"
        "\x1b[38;2;0;0;7m\xf4\x8e\xbb\xae\x1b[0m");
    ASSERT_EQ(snapshot.images.size(), 1u);
    EXPECT_PIXEL(img, cellCenter(0, 0), qRgb(255, 0, 0));
}

TEST_F(Render, ShapeCacheTracksFontResourceAcrossDprChanges)
{
    terminal->feed("office ffi AV ij");
    snapshot.capture(*terminal);
    for (qreal dpr : {1.0, 2.0, 1.25, 1.0}) {
        renderer->setDevicePixelRatio(dpr);
        const auto& metrics = renderer->fonts().fonts->metrics();
        const QSize size(Cols * metrics.cellWidth, Rows * metrics.cellHeight);
        WindowRenderer::Pane pane;
        pane.snapshot = &snapshot;
        pane.params.rect = QRect(QPoint(), size);
        const auto reused = renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg);
        WindowRenderer fresh(*s_device, nullptr);
        fresh.setDevicePixelRatio(dpr);
        const auto expected = fresh.renderToImage(size, {pane}, {}, snapshot.defaultBg);
        EXPECT_TRUE(reused == expected) << "DPR " << dpr;
    }
}

TEST_F(Render, SpriteCachePreservesFullMulticellWidth)
{
    auto& resources = renderer->fonts();
    const auto* wide = resources.glyphs.sprite(*resources.fonts, U'\u2588', 49, 2);
    ASSERT_NE(wide, nullptr);
    EXPECT_EQ(wide->width, cw * 49);
    EXPECT_EQ(wide->height, ch * 2);
    const auto* narrow = resources.glyphs.sprite(*resources.fonts, U'\u2588', 17, 2);
    ASSERT_NE(narrow, nullptr);
    EXPECT_EQ(narrow->width, cw * 17);
}

TEST_F(Render, NonNeutralBackgroundKeepsRedAndBlueChannels)
{
    // A green clear: the background is the grid's.
    const auto image = render("\x1b]11;#b03070\x07\x1b[?25l", true, 255, 0xFF00FF00u);
    EXPECT_PIXEL(image, cellCenter(10, 2), qRgb(0xb0, 0x30, 0x70));
    EXPECT_PIXEL(image, cellCenter(10, 2), rgb(snapshot.defaultBg));
}

TEST_F(Render, FullAtlasAddsPagesWithoutInvalidatingEarlierGlyphs)
{
    auto& cache = renderer->fonts().glyphs;
    cache.reset();
    render("A");
    const auto epoch = cache.epoch();
    int x = 0, y = 0;
    while (cache.grayPage().allocate(128, 128, x, y)) { }
    for (int height = 1; height <= ch; ++height)
        while (cache.grayPage().allocate(1, height, x, y)) { }
    const auto actual = render("B");
    EXPECT_GT(cache.grayPageCount(), 1u);
    EXPECT_EQ(cache.epoch(), epoch);
    cache.reset();
    const auto expected = render("");
    EXPECT_TRUE(actual == expected);
}

TEST(Fonts, StaticStyleSlotsAndSymbolMappingsSelectStyledFaces)
{
    FontSpec spec;
    spec.regular.family = spec.bold.family = spec.italic.family = spec.boldItalic.family = "DejaVu Sans Mono";
    spec.symbolMap = {{U'A', U'Z', "DejaVu Sans Mono"}};
    FontSet fonts(spec, 1.0);
    // DejaVu Sans Mono's own files, not any DejaVu: fontconfig falls back to
    // DejaVuSans.ttf where it has no fonts (a Nix build).
    if (fonts.face(fonts.primary(StyleSlot::Regular)).path.find("DejaVuSansMono") == std::string::npos) {
        GTEST_SKIP() << "DejaVu Sans Mono is not installed";
    }
    EXPECT_NE(fonts.face(fonts.primary(StyleSlot::Regular)).path, fonts.face(fonts.primary(StyleSlot::Bold)).path);
    EXPECT_NE(fonts.face(fonts.primary(StyleSlot::Regular)).path, fonts.face(fonts.primary(StyleSlot::Italic)).path);
    const int regular = fonts.faceFor(U'A', StyleSlot::Regular, false);
    const int bold = fonts.faceFor(U'A', StyleSlot::Bold, false);
    EXPECT_NE(fonts.face(regular).path, fonts.face(bold).path);
}

TEST_F(Render, ArabicLigatureUsesLeftEdgeOfItsVisualCells)
{
    AfterglowVt::TerminalOptions options;
    options.bidi = AfterglowVt::BidiMode::LeftToRight;
    AfterglowVt::Terminal rtl(Cols, Rows, host, options);
    rtl.feed("\x1b[?25l\xd9\x84\xd8\xa7"); // lam + alef
    PaneSnapshot snap;
    snap.capture(rtl);
    ASSERT_EQ(snap.logicalColumn(0, 0), 1);
    FrameBuilder builder;
    std::vector<Instance> instances;
    FrameBuilder::Ranges ranges;
    FrameBuilder::PaneParams params;
    params.rect = QRect(0, 0, Cols * cw, Rows * ch);
    auto& resources = renderer->fonts();
    if (!hasGlyph(*resources.fonts, U'\u0644')) {
        GTEST_SKIP() << "no font with Arabic letters";
    }
    builder.buildPane(snap, params, *resources.fonts, resources.glyphs, instances, ranges);
    std::vector<Instance> text;
    for (std::size_t i = ranges.textStart; i < ranges.cursorStart; ++i)
        if (instances[i].kind == std::uint32_t(InstanceKind::GrayGlyph))
            text.push_back(instances[i]);
    ASSERT_EQ(text.size(), 1u); // contextual lam-alef ligature, not isolated forms
    EXPECT_LT(text.front().x, cw);
}

TEST_F(Render, TheShapeCacheStaysUnderItsLimitWhileTheTextChanges)
{
    FrameBuilder builder;
    constexpr std::size_t Limit = 16 << 10;
    builder.setShapeCacheLimit(Limit);
    std::vector<Instance> instances;
    FrameBuilder::Ranges ranges;
    FrameBuilder::PaneParams params;
    params.rect = QRect(0, 0, Cols * cw, Rows * ch);
    auto& resources = renderer->fonts();
    std::size_t peak = 0;
    for (int frame = 0; frame < 300; ++frame) {
        // Each frame shows rows that no frame before showed.
        std::string text = "\x1b[H\x1b[2J";
        for (int row = 0; row < Rows; ++row)
            text += "w" + std::to_string(frame) + "x" + std::to_string(row) + " text\r\n";
        terminal->feed(text);
        snapshot.capture(*terminal);
        builder.startFrame();
        instances.clear();
        builder.buildPane(snapshot, params, *resources.fonts, resources.glyphs, instances, ranges);
        peak = std::max(peak, builder.shapeCacheBytes());
    }
    EXPECT_GT(builder.shapeCacheEntries(), 0u);
    EXPECT_LE(peak, Limit + 4096); // one frame of new shapes over the limit at most
    EXPECT_LT(builder.shapeCacheEntries(), std::size_t(300 * Rows));
}

TEST_F(Render, ShaderUniformsUseResolvedCursorAndSelectionColors)
{
    snapshot.capture(*terminal);
    snapshot.cursorTextColor = packRgba(11, 22, 33);
    snapshot.selectionForegroundColor = packRgba(44, 55, 66);
    snapshot.selectionBackgroundColor = packRgba(77, 88, 99);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    for (const auto& [name, expected] :
         std::vector<std::pair<const char*, QRgb>>{{"uThemeCursorTextColor", qRgb(11, 22, 33)},
                                                   {"uSelectionForegroundColor", qRgb(44, 55, 66)},
                                                   {"uSelectionBackgroundColor", qRgb(77, 88, 99)}}) {
        const std::string body = std::string("fragColor = vec4(") + name + ".rgb, 1.0);";
        ShaderChains chains;
        chains.pane = {layerShader(name, body.c_str())};
        renderer->setShaderChains(chains);
        const auto image = renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg);
        EXPECT_PIXEL(image, cellCenter(2, 2), expected);
    }
}

TEST_F(Render, MultipleBuffersCarryDepthAndSamplerHelpers)
{
    PackSource source;
    source.id = QStringLiteral("multipass-depth");
    source.useDepthBuffer = true;
    // The first buffer holds its own x in red, and repeats: the second reads
    // it at 2.25 through a helper, which gives 0.25 (a clamp would give
    // about 1). The depth goes from the first buffer through the second.
    PackBuffer first;
    first.code = "vec4 pTerminal(vec2 uv){ depthBuffer=vec4(0.25,0.5,0.75,1); return vec4(uv.x,0,0,1); }";
    first.wrap = ShaderWrap::Repeat;
    first.nearest = true;
    PackBuffer second;
    second.code =
        "#include <terminal_multipass.glsl>\nvec4 sampleIt(sampler2D s,vec2 uv){return texture(s,uv);} "
        "vec4 pTerminal(vec2 uv){depthBuffer=texture(uDepthBuffer,vec2(0.5)); return "
        "sampleIt(iChannel0,vec2(2.25,0.5));}";
    source.buffers = {first, second};
    // Red from the second buffer's colour, green and blue from the depth.
    source.code =
        "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){ vec4 d=texture(uDepthBuffer,vec2(0.5));"
        " return vec4(texture(iChannel1,vec2(0.5)).r,d.g,d.b,1); }";
    QString error;
    const auto program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.window = {program};
    renderer->setShaderChains(chains);
    const auto image = render("\x1b[?25l");
    EXPECT_PIXEL(image, cellCenter(10, 2), qRgb(64, 128, 191));
}

TEST_F(Render, VertexHookDeformsQuadUsingSharedParameters)
{
    ShaderProgramSource source;
    source.id = QStringLiteral("vertex-hook");
    source.vertexCode = "vec4 pVertex(vec2 uv){vec4 p=terminalQuadPosition(uv); p.x *= customParams[0].x; return p;}";
    source.params[0] = .5f;
    source.code = "vec4 pTerminal(vec2 uv){return vec4(1,0,0,1);}";
    QString error;
    const auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const auto instance = program->instance(QStringLiteral("vertex-hook"));
    ShaderChains chains;
    chains.window = {instance};
    renderer->setShaderChains(chains);
    // A green clear, apart from the pane's background.
    const auto image = render("\x1b[?25l", true, 255, 0xFF00FF00u);
    EXPECT_PIXEL(image, cellCenter(10, 2), qRgb(255, 0, 0));
    // Outside the shrunk quad: the window's clear colour.
    EXPECT_PIXEL(image, cellCenter(1, 2), qRgb(0, 255, 0));
    // A live value of the same parameter reaches the vertex stage on the
    // next frame: the quad covers the window.
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = 1.0f;
    pane.params.shaderParameters.insert(instance->instanceId(), values);
    const auto full = renderer->renderToImage(size, {pane}, {}, 0xFF00FF00u);
    EXPECT_PIXEL(full, cellCenter(1, 2), qRgb(255, 0, 0));
    EXPECT_PIXEL(full, cellCenter(10, 2), qRgb(255, 0, 0));
}

TEST_F(Render, ImageOverridesAreLiveAndDefaultsReturnInTheSameChain)
{
    // The chains are set once: each frame below takes the images of the
    // pane's parameters.
    ShaderProgramSource source;
    source.id = QStringLiteral("image-live");
    source.images[0] = QImage(2, 2, QImage::Format_RGBA8888);
    source.images[0].fill(Qt::red);
    source.code =
        "vec4 readImage(sampler2D s,vec2 uv){return texture(s,uv);} vec4 pTerminal(vec2 uv){return "
        "readImage(uTexture0,vec2(.5));}";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.pane = {program->instance(QStringLiteral("image"))};
    renderer->setShaderChains(chains);
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    const auto draw = [&] {
        return renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg);
    };
    EXPECT_PIXEL(draw(), cellCenter(10, 2), qRgb(255, 0, 0));
    ShaderParameterValues values;
    values.imageMask = 1;
    values.images[0] = source.images[0];
    values.images[0].fill(Qt::blue);
    pane.params.shaderParameters.insert(QStringLiteral("image"), values);
    EXPECT_PIXEL(draw(), cellCenter(10, 2), qRgb(0, 0, 255));
    pane.params.shaderParameters.clear();
    EXPECT_PIXEL(draw(), cellCenter(10, 2), qRgb(255, 0, 0));
}

TEST_F(Render, BufferRepeatAndMirrorWorkThroughSamplerHelpers)
{
    for (const auto wrap : {ShaderWrap::Repeat, ShaderWrap::Mirror}) {
        PackSource source;
        source.id = QStringLiteral("wrap-helper");
        PackBuffer buffer;
        buffer.wrap = wrap;
        buffer.nearest = true;
        // The buffer holds its own x in red: at 1.25, Repeat reads 0.25,
        // Mirror 0.75, and ClampToEdge, the default, about 1.
        buffer.code = "vec4 pTerminal(vec2 uv){return vec4(uv.x,0,0,1);}";
        source.buffers = {buffer};
        source.code =
            "#include <terminal_multipass.glsl>\n"
            "vec4 readBuffer(sampler2D s,vec2 uv){return texture(s,uv);} vec4 pTerminal(vec2 uv){return "
            "readBuffer(iChannel0,vec2(1.25,.5));}";
        QString error;
        auto program = compilePack(source, &error);
        ASSERT_TRUE(program) << error.toStdString();
        ShaderChains chains;
        chains.pane = {program};
        renderer->setShaderChains(chains);
        const auto image = render("\x1b[?25l");
        EXPECT_PIXEL(image, cellCenter(10, 2), wrap == ShaderWrap::Repeat ? qRgb(64, 0, 0) : qRgb(191, 0, 0));
    }
}

TEST_F(Render, IntermediateWindowVertexPassClearsUncoveredPixelsEveryFrame)
{
    ShaderProgramSource source;
    source.id = QStringLiteral("vertex-intermediate");
    source.vertexCode =
        "vec4 pVertex(vec2 uv){vec4 p=terminalQuadPosition(uv); p.x *= iTime < 1.0 ? 1.0 : 0.5; return p;}";
    source.code = "vec4 pTerminal(vec2 uv){return vec4(1,0,0,1);}";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.window = {program, ShaderProgram::passthrough()};
    renderer->setShaderChains(chains);
    renderer->setClockOverride(0);
    EXPECT_PIXEL(render("\x1b[?25l"), cellCenter(1, 2), qRgb(255, 0, 0));
    renderer->setClockOverride(2);
    const auto image = render("");
    EXPECT_PIXEL(image, cellCenter(1, 2), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(image, cellCenter(10, 2), qRgb(255, 0, 0));
}

TEST_F(Render, KittyTransparentColorsReplaceThePaneFill)
{
    auto img = render(
        "\x1b[?25l\x1b]21;transparent_background_color1=red@0;transparent_background_color2=blue@.5;transparent_"
        "background_color3=green@-1\x07"
        "\x1b[48;2;255;0;0m \x1b[48;2;0;0;255m \x1b[48;2;0;255;0m \x1b[0m",
        true, 180);
    ASSERT_FALSE(img.isNull());
    EXPECT_EQ(qAlpha(img.pixel(cellCenter(0, 0))), 0);
    EXPECT_NEAR(qAlpha(img.pixel(cellCenter(1, 0))), 128, 2);
    EXPECT_NEAR(qAlpha(img.pixel(cellCenter(2, 0))), 180, 2);
    EXPECT_NEAR(qAlpha(img.pixel(cellCenter(3, 0))), 180, 2);
    img =
        render("\x1b]21;transparent_background_color1;transparent_background_color2;transparent_background_color3\x07",
               true, 180);
    EXPECT_EQ(qAlpha(img.pixel(cellCenter(0, 0))), 255);
    EXPECT_EQ(qAlpha(img.pixel(cellCenter(1, 0))), 255);
    EXPECT_EQ(qAlpha(img.pixel(cellCenter(2, 0))), 255);
}

TEST_F(Render, MeshInstancesUseHardwareDepthAndClearBetweenFrames)
{
    PackSource source;
    source.id = QStringLiteral("mesh-depth");
    source.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    PackBuffer pass;
    pass.geometry.vertexCount = 3;
    pass.geometry.instances = 2;
    pass.geometry.vertexCode = R"(
        layout(location=0) flat out int objectId;
        vec4 pMesh() {
            vec2 corners[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));
            objectId=gl_InstanceIndex;
            float z=gl_InstanceIndex==0 ? 0.2 : 0.8;
            if(customParams[0].x>0.5) z=1.0-z;
            return vec4(corners[gl_VertexIndex],z,1);
        })";
    pass.code = R"(layout(location=0) flat in int objectId;
        vec4 pTerminal(vec2 uv){return objectId==0 ? vec4(0,1,0,1) : vec4(1,0,0,1);})";
    source.buffers = {pass};
    QString error;
    auto program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.pane = {program->instance(QStringLiteral("mesh"))};
    renderer->setShaderChains(chains);
    EXPECT_PIXEL(render("\x1b[?25l"), cellCenter(10, 2), qRgb(0, 255, 0));
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = 1;
    pane.params.shaderParameters.insert(QStringLiteral("mesh"), values);
    const auto image = renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg);
    EXPECT_PIXEL(image, cellCenter(10, 2), qRgb(255, 0, 0));
    // Recreate depth attachments at a different size.
    pane.params.rect = QRect(0, 0, size.width() * 2, size.height() * 2);
    const auto resized = renderer->renderToImage(size * 2, {pane}, {}, snapshot.defaultBg);
    EXPECT_PIXEL(resized, cellCenter(10, 2) * 2, qRgb(255, 0, 0));
    PaneSnapshot otherSnapshot = snapshot;
    WindowRenderer::Pane other{&otherSnapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    other.params.rect = QRect(size.width(), 0, size.width(), size.height());
    other.params.contentOrigin = other.params.rect.topLeft();
    const auto split =
        renderer->renderToImage(QSize(size.width() * 2, size.height()), {pane, other}, {}, snapshot.defaultBg);
    EXPECT_PIXEL(split, cellCenter(10, 2), qRgb(255, 0, 0));
    EXPECT_PIXEL(split, cellCenter(10, 2) + QPoint(size.width(), 0), qRgb(0, 255, 0));
}

TEST_F(Render, WindowBackgroundKeepsMeshHistoryAcrossSplitAnimationAndFocus)
{
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot otherSnapshot = snapshot;
    PackSource source;
    source.id = QStringLiteral("shared-background");
    source.windowBackground = true;
    source.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    PackBuffer pass;
    pass.feedback = true;
    pass.scale = .5f;
    pass.geometry.vertexCount = 3;
    pass.geometry.vertexCode = R"(
        vec4 pMesh() {
            vec2 corners[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));
            return vec4(corners[gl_VertexIndex],0.5,1);
        })";
    pass.code = R"(
        #include <terminal_multipass.glsl>
        vec4 pTerminal(vec2 uv) {
            return vec4(texture(iChannel0,uv).r+0.05,
                customParams[0].x,float(iFrame)/20.0,1);
        })";
    source.buffers = {pass};
    QString error;
    auto program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ASSERT_TRUE(program->windowBackground());
    ShaderChains chains;
    chains.background = {program};
    renderer->setShaderChains(chains);
    const QSize size(320, 240);
    WindowRenderer::Pane first{&snapshot, {}}, second{&otherSnapshot, {}};
    first.params.rect = QRect(QPoint(), size);
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = 0.75f;
    second.params.shaderParameters.insert(program->instanceId(), values);
    auto draw = [&](const std::vector<WindowRenderer::Pane>& panes, int frame) {
        renderer->setClockOverride(float(frame + 1));
        return renderer->renderToImage(size, panes, {}, 0xff000000u);
    };
    EXPECT_PIXEL_NEAR(draw({first}, 0), QPoint(20, 20), qRgb(13, 0, 0), 2);
    for (int frame = 1; frame <= 8; ++frame) {
        const int divider = 100 + frame * 8;
        first.params.rect = QRect(0, 0, divider, 240);
        second.params.rect = QRect(divider + 2, 0, 318 - divider, 240);
        second.params.focused = (frame % 2) == 1;
        first.params.focused = !second.params.focused;
        const auto image = draw({first, second}, frame);
        const auto expected =
            qRgb(qRound((frame + 1) * .05 * 255), second.params.focused ? 191 : 0, qRound(frame * .05 * 255));
        EXPECT_PIXEL_NEAR(image, QPoint(20, 20), expected, 3);
        EXPECT_PIXEL_NEAR(image, QPoint(300, 20), expected, 3);
        EXPECT_PIXEL(image, QPoint(divider, 20), qRgb(0, 0, 0));
    }
    // Removing the original pane must not retire the shared scene's buffers.
    second.params.rect = QRect(QPoint(), size);
    second.params.focused = true;
    EXPECT_PIXEL_NEAR(draw({second}, 9), QPoint(20, 20), qRgb(128, 191, 115), 3);
}

TEST_F(Render, WindowMeshCameraRemainsContinuousAcrossScaledSplits)
{
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot otherSnapshot = snapshot;
    const QSize size(320, 240);
    WindowRenderer::Pane first{&snapshot, {}}, second{&otherSnapshot, {}};
    for (float scale : {0.5f, 0.75f}) {
        PackSource source;
        source.id = QStringLiteral("window-camera");

        source.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
        PackBuffer pass;
        pass.scale = scale;
        pass.geometry.vertexCount = 3;
        pass.geometry.vertexCode = R"(
            vec4 pMesh() {
                vec2 corners[3]=vec2[3](vec2(-0.8,-0.7),vec2(0.7,-0.4),vec2(0.1,0.8));
                vec4 p=vec4(corners[gl_VertexIndex],0.5,1);
                p.xy=(p.xy*uWindowSize+(uWindowSize-2.0*uTerminalRect.xy-uTerminalRect.zw)*p.w)/uTerminalRect.zw;
                return p;
            })";
        pass.code = R"(
            vec4 pTerminal(vec2 uv) {
                vec2 windowPixel=uTerminalRect.xy+uv*uTerminalRect.zw;
                return vec4(windowPixel/uWindowSize,0.7,1);
            })";
        source.buffers = {pass};
        QString error;
        auto program = compilePack(source, &error);
        ASSERT_TRUE(program) << error.toStdString();
        ASSERT_TRUE(program->graph());
        ASSERT_FLOAT_EQ(program->graph()->targets()[0].settings.scale, scale);
        ShaderChains chains;
        chains.pane = {program->instance(QStringLiteral("mesh"))};
        renderer->setShaderChains(chains);
        first.params.rect = QRect(QPoint(), size);
        const auto whole = renderer->renderToImage(size, {first}, {}, 0xff000000u);
        // Unequal splits exercise offsets in both axes, independently of buffer scale.
        for (bool vertical : {false, true}) {
            first.params.rect = vertical ? QRect(0, 0, 320, 96) : QRect(0, 0, 128, 240);
            second.params.rect = vertical ? QRect(0, 96, 320, 144) : QRect(128, 0, 192, 240);
            const auto split = renderer->renderToImage(size, {first, second}, {}, 0xff000000u);
            for (const QPoint point : {QPoint(80, 60), QPoint(180, 72), QPoint(160, 144), QPoint(20, 220)}) {
                SCOPED_TRACE(::testing::Message() << "scale=" << scale << " vertical=" << vertical
                                                  << " point=" << point.x() << "," << point.y());
                EXPECT_PIXEL_NEAR(split, point, whole.pixel(point), 3);
            }
            // Check a known interior point to avoid a vacuous all-clear comparison.
            EXPECT_GT(qBlue(split.pixel(160, 144)), 150);
        }
    }
}

TEST_F(Render, ImportedMeshUsesVertexAttributesAndOcclusion)
{
    PackSource source;
    source.id = QStringLiteral("obj-depth");
    source.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    PackBuffer pass;
    QString error;
    ASSERT_TRUE(
        ShaderProgram::loadObj("v -1 -1 0.2\nv 3 -1 0.2\nv -1 3 0.2\nv -1 -1 0.8\nv 3 -1 0.8\nv -1 3 0.8\n"
                               "vt 0 1\nvt 1 0\nvn 0 0 1\nf 1/1/1 2/1/1 3/1/1\nf -3/2/1 -2/2/1 -1/2/1\n",
                               pass.geometry, &error));
    pass.geometry.vertexCode = R"(
        layout(location=0) out vec3 color;
        vec4 pMesh(){color=vec3(meshUV,meshNormal.z*0.5);return vec4(meshPosition,1);})";
    pass.code = "layout(location=0) in vec3 color;vec4 pTerminal(vec2 uv){return vec4(color,1);}";
    pass.geometry.samples = 4;
    pass.depthBuffer = true;
    pass.code.replace("return vec4(color,1);", "depthBuffer=vec4(gl_FragCoord.z);return vec4(color,1);");
    source.buffers = {pass};
    auto program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.window = {program};
    renderer->setShaderChains(chains);
    EXPECT_PIXEL(render("\x1b[?25l"), cellCenter(10, 2), qRgb(0, 255, 128));
    source.code =
        "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return vec4(texture(uDepthBuffer,uv).rrr,1);}";
    program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    chains.window = {program};
    renderer->setShaderChains(chains);
    EXPECT_PIXEL(render(""), cellCenter(10, 2), qRgb(51, 51, 51));
}

namespace {
/// A pack whose source is its own, so that no other test baked it.
ShaderProgramSource cachedSource(const char* color)
{
    ShaderProgramSource source;
    source.id = QStringLiteral("cached");
    source.code = QByteArray("vec4 pTerminal(vec2 uv) { return vec4(") + color + "); }\n";
    return source;
}
/// The bake cache in @p dir while it lives, then none again.
auto useBakeCache(const QTemporaryDir& dir)
{
    ShaderProgram::setBakeCache(dir.path());
    return qScopeGuard([] {
        ShaderProgram::setBakeCache({});
    });
}
QStringList cachedStages(const QTemporaryDir& dir)
{
    return QDir(dir.path()).entryList({QStringLiteral("*.qsb")}, QDir::Files);
}
} // namespace

TEST(ShaderBakeCache, AStageInTheCacheIsNotBakedAgain)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto restore = useBakeCache(dir);
    QString error;
    const auto before = ShaderProgram::bakeCount();
    const auto first = ShaderProgram::compile(cachedSource("0.1, 0.2, 0.3, 1.0"), &error);
    ASSERT_TRUE(first) << error.toStdString();
    const auto baked = ShaderProgram::bakeCount() - before;
    ASSERT_GT(baked, 0u);
    EXPECT_EQ(std::uint64_t(cachedStages(dir).size()), baked);
    const auto second = ShaderProgram::compile(cachedSource("0.1, 0.2, 0.3, 1.0"), &error);
    ASSERT_TRUE(second) << error.toStdString();
    EXPECT_EQ(ShaderProgram::bakeCount() - before, baked);
    EXPECT_EQ(second->shader(), first->shader());
    // Another source is another stage.
    ASSERT_TRUE(ShaderProgram::compile(cachedSource("0.4, 0.2, 0.3, 1.0"), &error)) << error.toStdString();
    EXPECT_GT(ShaderProgram::bakeCount() - before, baked);
}

TEST(ShaderBakeCache, ABrokenStageInTheCacheIsBakedAgain)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto restore = useBakeCache(dir);
    QString error;
    const auto first = ShaderProgram::compile(cachedSource("0.5, 0.2, 0.3, 1.0"), &error);
    ASSERT_TRUE(first) << error.toStdString();
    for (const QString& name : cachedStages(dir)) {
        QFile file(dir.filePath(name));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("not a shader");
    }
    const auto before = ShaderProgram::bakeCount();
    const auto again = ShaderProgram::compile(cachedSource("0.5, 0.2, 0.3, 1.0"), &error);
    ASSERT_TRUE(again) << error.toStdString();
    EXPECT_GT(ShaderProgram::bakeCount(), before);
    EXPECT_EQ(again->shader(), first->shader());
    // The stage that was baked again took the broken one's place.
    for (const QString& name : cachedStages(dir)) {
        QFile file(dir.filePath(name));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        EXPECT_TRUE(QShader::fromSerialized(file.readAll()).isValid()) << name.toStdString();
    }
}

TEST(ShaderBakeCache, AStageThatFailsIsNotKept)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto restore = useBakeCache(dir);
    QString error;
    EXPECT_FALSE(ShaderProgram::compile(cachedSource("not_a_value"), &error));
    EXPECT_FALSE(error.isEmpty());
    EXPECT_TRUE(cachedStages(dir).isEmpty());
}

TEST(ShaderBakeCache, WithoutACacheEveryStageBakes)
{
    ASSERT_TRUE(ShaderProgram::bakeCache().isEmpty());
    QString error;
    const auto before = ShaderProgram::bakeCount();
    ASSERT_TRUE(ShaderProgram::compile(cachedSource("0.6, 0.2, 0.3, 1.0"), &error)) << error.toStdString();
    const auto baked = ShaderProgram::bakeCount() - before;
    ASSERT_TRUE(ShaderProgram::compile(cachedSource("0.6, 0.2, 0.3, 1.0"), &error)) << error.toStdString();
    EXPECT_EQ(ShaderProgram::bakeCount() - before, 2 * baked);
}

TEST(ShaderBakeCache, TheCacheKeepsTheStagesUsedLast)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto restore = useBakeCache(dir);
    QString error;
    // A stage that is used again stays, though its file is the oldest.
    ASSERT_TRUE(ShaderProgram::compile(cachedSource("0.7, 0.2, 0.3, 1.0"), &error)) << error.toStdString();
    const QStringList used = cachedStages(dir);
    const QDateTime old = QDateTime::currentDateTimeUtc().addDays(-30);
    for (const QString& name : used) {
        QFile file(dir.filePath(name));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        ASSERT_TRUE(file.setFileTime(old, QFileDevice::FileModificationTime));
    }
    // A full cache of stages that were used after it.
    for (int i = 0; i < ShaderProgram::MaxBakeCacheEntries; ++i) {
        QFile file(dir.filePath(QStringLiteral("filler-%1.qsb").arg(i)));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_TRUE(file.setFileTime(old.addSecs(i + 1), QFileDevice::FileModificationTime));
    }
    ASSERT_TRUE(ShaderProgram::compile(cachedSource("0.7, 0.2, 0.3, 1.0"), &error)) << error.toStdString();
    ASSERT_TRUE(ShaderProgram::compile(cachedSource("0.8, 0.2, 0.3, 1.0"), &error)) << error.toStdString();
    const QStringList kept = cachedStages(dir);
    EXPECT_EQ(kept.size(), ShaderProgram::MaxBakeCacheEntries);
    for (const QString& name : used)
        EXPECT_TRUE(kept.contains(name)) << name.toStdString();
    // The fillers that were used longest ago went.
    EXPECT_FALSE(kept.contains(QStringLiteral("filler-0.qsb")));
    EXPECT_TRUE(kept.contains(QStringLiteral("filler-%1.qsb").arg(ShaderProgram::MaxBakeCacheEntries - 1)));
}

TEST(ShaderGeometry, RejectsMalformedMeshesWithoutChangingPreviousGeometry)
{
    ShaderGeometry mesh;
    QString error;
    ASSERT_TRUE(ShaderProgram::loadObj("v 0 0 0\nv 1 0 0\nv 0 1 0\nf -3 -2 -1\n", mesh, &error));
    ASSERT_EQ(mesh.vertexCount, 3);
    EXPECT_FLOAT_EQ(mesh.vertices[0].normal[2], 1.f);
    for (const auto* data : {"v nan 0 0\n", "v 0 0 0\nf 1 1 2\n", "v 0 0 0\nf 1 1 1 1\n", "v 0 0 0\nf 1/7 1/7 1/7\n",
                             "v 0 0 0\nf 9999999999999999999999999999999999 1 1\n"}) {
        EXPECT_FALSE(ShaderProgram::loadObj(data, mesh, &error));
        EXPECT_EQ(mesh.vertexCount, 3);
    }
}

TEST_F(Render, SceneObjectsFollowTheirParentAndLiveParameters)
{
    PackSource source;
    source.id = QStringLiteral("scene-objects");
    source.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    PackBuffer pass;
    QString error;
    // A quad over the left half of clip space.
    ASSERT_TRUE(ShaderProgram::loadObj("v -1 -1 0.5\nv 0 -1 0.5\nv 0 1 0.5\nv -1 1 0.5\nf 1 2 3\nf 1 3 4\n",
                                       pass.geometry, &error));
    pass.geometry.objects.resize(2);
    pass.geometry.objects[0].translate[0] = {0.0f, 0}; // the pivot moves by parameter lane 0
    pass.geometry.objects[1].parent = 0;
    pass.geometry.objects[1].vertexCount = pass.geometry.vertexCount;
    pass.geometry.vertexCode = R"(
        #include <terminal_scene.glsl>
        vec4 pMesh(){return vec4(objectPosition(meshPosition),1);})";
    pass.code = "vec4 pTerminal(vec2 uv){return vec4(1,0,0,1);}";
    source.buffers = {pass};
    auto program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    EXPECT_FALSE(program->animated());
    ShaderChains chains;
    chains.pane = {program->instance(QStringLiteral("scene"))};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    auto image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    // Outside the mesh the buffer stays clear: transparent.
    EXPECT_PIXEL(image, QPoint(size.width() / 4, size.height() / 2), qRgb(255, 0, 0));
    EXPECT_PIXEL(image, QPoint(size.width() * 3 / 4, size.height() / 2), qRgba(0, 0, 0, 0));
    // A live parameter moves the pivot, and the child with it, without recompiling.
    ShaderParameterValues values;
    values.paramMask = 1;
    values.params[0] = 1.0f;
    pane.params.shaderParameters.insert(QStringLiteral("scene"), values);
    image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, QPoint(size.width() / 4, size.height() / 2), qRgba(0, 0, 0, 0));
    EXPECT_PIXEL(image, QPoint(size.width() * 3 / 4, size.height() / 2), qRgb(255, 0, 0));
}

TEST_F(Render, BufferOverBudgetRendersSmallerInsteadOfTransparent)
{
    // A multisampled half-float mesh pass costs 80 bytes a pixel, so a
    // 2048x2048 pane asks for 320 MiB, more than the 256 MiB budget.
    if (!s_device->rhi()->supportedSampleCounts().contains(4))
        GTEST_SKIP() << "no 4x multisampling";
    PackSource source;
    source.id = QStringLiteral("over-budget");
    PackBuffer pass;
    pass.halfFloat = true;
    QString error;
    ASSERT_TRUE(ShaderProgram::loadObj("v -1 -1 0.5\nv 1 -1 0.5\nv 1 1 0.5\nv -1 1 0.5\nf 1 2 3\nf 1 3 4\n",
                                       pass.geometry, &error));
    pass.geometry.samples = 4;
    pass.geometry.vertexCode = "vec4 pMesh(){return vec4(meshPosition,1);}";
    pass.code = "vec4 pTerminal(vec2 uv){return vec4(1,0,0,1);}";
    source.buffers = {pass};
    // Green when the buffer is smaller than asked: it shrank to fit.
    source.code =
        "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return vec4(texture(iChannel0,uv).r,"
        "textureSize(iChannel0,0).x < int(iResolution.x) ? 1.0 : 0.0,0,1);}";
    auto program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.pane = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(2048, 2048);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    auto image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, QPoint(size.width() / 2, size.height() / 2), qRgb(255, 255, 0));
    // A smaller pane fits again and renders at full size.
    pane.params.rect = QRect(QPoint(), QSize(512, 512));
    image = renderer->renderToImage(QSize(512, 512), {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, QPoint(256, 256), qRgb(255, 0, 0));
}

TEST_F(Render, ABufferThatDidNotFitGrowsBackWhenTheBudgetHasRoom)
{
    // A half-float pass costs 16 bytes a pixel (two sides), so a 4096x4096
    // pane fills the 256 MiB budget. A second pane then gets what is left:
    // nothing (a transparent buffer), or a smaller buffer. Once the first
    // pane is gone, its buffer expires and the second grows to full size.
    PackSource source;
    source.id = QStringLiteral("grow-back");
    PackBuffer pass;
    pass.halfFloat = true;
    pass.code = "vec4 pTerminal(vec2 uv){return vec4(1,0,0,1);}";
    source.buffers = {pass};
    // Red from the buffer, green when the buffer is smaller than asked.
    source.code =
        "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return vec4(texture(iChannel0,uv).r,"
        "textureSize(iChannel0,0).x < int(iResolution.x) ? 1.0 : 0.0,0,1);}";
    QString error;
    auto program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QRgb full = qRgb(255, 0, 0), smaller = qRgb(255, 255, 0), blocked = qRgb(0, 255, 0);
    // The first pane's width, and the second pane's side.
    const struct
    {
        int firstWidth;
        int secondSide;
        QRgb before;
    } cases[] = {
        {4096, 64, blocked},
        {4000, 1024, smaller},
    };
    for (const auto& each : cases) {
        SCOPED_TRACE(testing::Message() << "second pane " << each.secondSide);
        // A renderer of its own, with an empty budget.
        renderer = std::make_unique<WindowRenderer>(*s_device, nullptr);
        ShaderChains chains;
        chains.pane = {program};
        renderer->setShaderChains(chains);
        WindowRenderer::Pane first{&snapshot, {}}, second{&other, {}};
        first.params.rect = QRect(0, 0, each.firstWidth, 4096);
        second.params.rect = QRect(each.firstWidth, 0, each.secondSide, each.secondSide);
        second.params.contentOrigin = second.params.rect.topLeft();
        const QSize frame(each.firstWidth + each.secondSide, 4096);
        const QPoint inSecond = second.params.rect.center();
        auto image = renderer->renderToImage(frame, {first, second}, {}, 0xff000000u);
        EXPECT_PIXEL(image, QPoint(each.firstWidth / 2, 2048), full);
        EXPECT_PIXEL(image, inSecond, each.before);
        // The first pane's buffer goes once a frame has not used it.
        for (int frames = 0; frames < 2; ++frames)
            image = renderer->renderToImage(frame, {second}, {}, 0xff000000u);
        EXPECT_PIXEL(image, inSecond, full);
    }
}

TEST_F(Render, PaneBlockDescribesPanesAndTheOverviewRunsOnlyWhileShown)
{
    ShaderProgramSource source;
    source.id = QStringLiteral("overview");
    source.code = R"(#include <terminal_panes.glsl>
vec4 pTerminal(vec2 uv) {
    vec2 p = terminalPixel(uv);
    vec4 r = paneRect(highlightedPane());
    bool inside = all(greaterThanEqual(p, r.xy)) && all(lessThan(p, r.xy + r.zw));
    return vec4(inside ? 1.0 : 0.0, overviewAmount(), float(paneCount()) / 4.0 + highlightPosition() / 4.0, 1.0);
})";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw, Rows * ch), frame(size.width() * 2, size.height());
    WindowRenderer::Pane left{&snapshot, {}}, right{&other, {}};
    left.params.rect = QRect(QPoint(), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    right.params.highlighted = true;
    const QPoint leftCenter(size.width() / 2, size.height() / 2), rightCenter(size.width() * 3 / 2, size.height() / 2);
    // Closed: the overview chain does not run.
    auto image = renderer->renderToImage(frame, {left, right}, {}, 0xff000000u);
    EXPECT_PIXEL(image, leftCenter, rgb(snapshot.defaultBg));
    EXPECT_FALSE(renderer->overviewShowing());
    // Open: two panes, the right one highlighted, half open, the highlight at pane 1.
    const auto now = std::chrono::steady_clock::now();
    renderer->setOverview(overviewAt(true, 0.5f, 1.0f, now, now));
    EXPECT_TRUE(renderer->overviewShowing());
    EXPECT_TRUE(renderer->animating());
    image = renderer->renderToImage(frame, {left, right}, {}, 0xff000000u);
    EXPECT_PIXEL(image, rightCenter, qRgb(255, 128, 191));
    EXPECT_PIXEL(image, leftCenter, qRgb(0, 128, 191));
    // Closing keeps it running until the amount reaches zero.
    renderer->setOverview(overviewAt(false, 0.25f, 1.0f, now, now));
    EXPECT_TRUE(renderer->overviewShowing());
    renderer->setOverview(overviewAt(false, 0.0f, 1.0f, now, now));
    EXPECT_FALSE(renderer->overviewShowing());
    image = renderer->renderToImage(frame, {left, right}, {}, 0xff000000u);
    EXPECT_PIXEL(image, rightCenter, rgb(other.defaultBg));
}

TEST_F(Render, ThePaneBlockNamesTheCardThatTheHighlightLeft)
{
    // Red: the card that the highlight left, counted from 1, in quarters.
    // Green: the highlighted card, the same way.
    ShaderProgramSource source;
    source.id = QStringLiteral("origin");
    source.code = R"(#include <terminal_panes.glsl>
vec4 pTerminal(vec2 uv) {
    return vec4(float(highlightOrigin() + 1) / 4.0, float(highlightedPane() + 1) / 4.0, 0.0, 1.0);
})";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw, Rows * ch), frame(size.width() * 2, size.height());
    WindowRenderer::Pane left{&snapshot, {}}, right{&other, {}};
    left.params.rect = QRect(QPoint(), size);
    right.params.rect = QRect(QPoint(size.width(), 0), size);
    right.params.contentOrigin = right.params.rect.topLeft();
    right.params.highlighted = true;
    const QPoint center(size.width(), size.height() / 2);
    renderer->setOverview(overviewAt(true, 1.0f, 1.0f, Clock::now()));
    // The highlight has not moved since the overview opened: no card.
    auto image = renderer->renderToImage(frame, {left, right}, {}, 0xff000000u);
    EXPECT_PIXEL(image, center, qRgb(0, 128, 0));
    // It came from the left pane, card 0.
    left.params.highlightOrigin = true;
    image = renderer->renderToImage(frame, {left, right}, {}, 0xff000000u);
    EXPECT_PIXEL(image, center, qRgb(64, 128, 0));
    // And back: the right pane, card 1, is where it came from.
    left.params.highlightOrigin = false;
    left.params.highlighted = true;
    right.params.highlighted = false;
    right.params.highlightOrigin = true;
    image = renderer->renderToImage(frame, {left, right}, {}, 0xff000000u);
    EXPECT_PIXEL(image, center, qRgb(128, 64, 0));
}

TEST_F(Render, OverviewCardsSampleEveryTabInTabOrder)
{
    // One vertical stripe per card, filled with the middle of that card's pane.
    ShaderProgramSource source;
    source.id = QStringLiteral("stripes");
    source.code = R"(#include <terminal_panes.glsl>
vec4 pTerminal(vec2 uv) {
    int card = min(int(uv.x * float(paneCount())), paneCount() - 1);
    vec3 color = paneTexel(card, vec2(0.5)).rgb;
    return vec4(uv.y < 0.5 ? color : vec3(float(paneTab(card)) / 4.0, float(uPaneCards[paneSlot(card)].tab.y) / 4.0, float(currentTab()) / 4.0), 1.0);
})";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot first = snapshot, second = snapshot, third = snapshot;
    first.defaultBg = 0xFF0000C0u; // red
    second.defaultBg = 0xFF00C000u; // green
    third.defaultBg = 0xFFC00000u; // blue
    const QSize size(Cols * cw * 3, Rows * ch);
    WindowRenderer::Pane current{&second, {}};
    current.params.rect = QRect(QPoint(), size);
    current.params.focused = true;
    WindowRenderer::Pane before = current, after = current;
    before.snapshot = &first;
    before.params.focused = false;
    after.snapshot = &third;
    after.params.focused = false;
    after.params.highlighted = true; // its tab is drawn at full resolution
    const auto now = std::chrono::steady_clock::now();
    // The current tab is tab 1: tab 0 comes first, tab 2 last.
    auto overview = overviewAt(true, 1.0f, 2.0f, now, now);
    overview.currentTab = 1;
    overview.otherTabs = {tabOf(0, {before}), tabOf(2, {after})};
    renderer->setOverview(overview);
    const auto image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    const int stripe = size.width() / 3, top = size.height() / 4, bottom = size.height() * 3 / 4;
    EXPECT_PIXEL(image, QPoint(stripe / 2, top), qRgb(0xC0, 0, 0));
    EXPECT_PIXEL(image, QPoint(stripe * 3 / 2, top), qRgb(0, 0xC0, 0));
    EXPECT_PIXEL(image, QPoint(stripe * 5 / 2, top), qRgb(0, 0, 0xC0));
    // Tab indices, sources (2 the atlas, 0 the input, 1 the full-resolution tab) and the current tab.
    EXPECT_PIXEL(image, QPoint(stripe / 2, bottom), qRgb(0, 128, 64));
    EXPECT_PIXEL(image, QPoint(stripe * 3 / 2, bottom), qRgb(64, 0, 64));
    EXPECT_PIXEL(image, QPoint(stripe * 5 / 2, bottom), qRgb(128, 64, 64));
}

TEST_F(Render, ClosingOverviewKeepsItsTargetInAnotherTabHighlighted)
{
    // The overview closes onto a card in tab 1 while tab 0, and its focus,
    // stay current until the close ends.
    ShaderProgramSource source;
    source.id = QStringLiteral("close-target");
    source.code = R"(#include <terminal_panes.glsl>
vec4 pTerminal(vec2 uv) {
    int lit = highlightedPane();
    float sharp = lit >= 0 ? float(uPaneCards[paneSlot(lit)].tab.y) / 4.0 : 1.0;
    return vec4(float(lit + 1) / 4.0, float(focusedPane() + 1) / 4.0, overviewOpen() ? 1.0 : sharp, 1.0);
})";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane current{&snapshot, {}};
    current.params.rect = QRect(QPoint(), size);
    current.params.focused = true;
    WindowRenderer::Pane target{&other, {}};
    target.params.rect = current.params.rect;
    target.params.highlighted = true;
    auto overview = overviewAt(false, 0.5f, 1.0f, Clock::now(), Clock::now());
    overview.otherTabs = {tabOf(1, {target})};
    renderer->setOverview(overview);
    ASSERT_TRUE(renderer->overviewShowing());
    const auto image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    // Highlighted card 1, focused card 0, closing, and the target's tab at full resolution.
    EXPECT_PIXEL(image, QPoint(size.width() / 2, size.height() / 2), qRgb(128, 64, 64));
}

TEST_F(Render, TabTransitionSeesTheTabBeingLeftWhileItRuns)
{
    // Left half: the tab being left; right half: the transition's state.
    ShaderProgramSource source;
    source.id = QStringLiteral("switch");
    source.code = R"(#include <terminal_panes.glsl>
vec4 pTerminal(vec2 uv) {
    if (uv.x < 0.5) return vec4(previousTabTexel(uv).rgb, 1.0);
    return vec4(tabTransitionProgress(), tabTransitionDirection() < 0.0 ? 1.0 : 0.0, tabTransitionActive() ? 1.0 : 0.0, 1.0);
})";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.tabTransition = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot left = snapshot;
    left.defaultBg = 0xFFC00000u; // blue
    const QSize size(Cols * cw * 2, Rows * ch);
    WindowRenderer::Pane current{&snapshot, {}};
    current.params.rect = QRect(QPoint(), size);
    WindowRenderer::Pane leaving = current;
    leaving.snapshot = &left;
    const QPoint inLeft(size.width() / 4, size.height() / 2), inRight(size.width() * 3 / 4, size.height() / 2);
    // No switch: the transition chain does not run.
    auto image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    EXPECT_PIXEL(image, inRight, rgb(snapshot.defaultBg));
    EXPECT_FALSE(renderer->transitionShowing());
    renderer->setTabTransition(switchFrom(0.5f, -1.0f, tabOf(3, {leaving})));
    EXPECT_TRUE(renderer->animating());
    image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(0, 0, 0xC0));
    EXPECT_PIXEL(image, inRight, qRgb(128, 255, 255));
    // The overview takes precedence over a switch: the frame shows no switch.
    renderer->setOverview(overviewAt(true, 1.0f, 0.0f, Clock::now()));
    EXPECT_FALSE(renderer->transitionShowing());
    image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    EXPECT_PIXEL(image, inLeft, rgb(snapshot.defaultBg));
    EXPECT_PIXEL(image, inRight, rgb(snapshot.defaultBg));
    renderer->setOverview({});
    renderer->setTabTransition({});
    image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    EXPECT_PIXEL(image, inRight, rgb(snapshot.defaultBg));
}

TEST_F(Render, PaneEffectsSeeOpeningPanesAndTheClosedPanesLastFrame)
{
    // Left half: the closed pane's frame; right half: card 0's opening state.
    ShaderProgramSource source;
    source.id = QStringLiteral("life");
    source.code = R"(#include <terminal_panes.glsl>
vec4 pTerminal(vec2 uv) {
    if (uv.x < 0.5) return vec4(closingPaneActive() ? closingPaneTexel(uv).rgb : vec3(1.0), 1.0);
    return vec4(paneOpening(0), float(paneOpenEdge(0)) / 4.0, closingPaneProgress(), 1.0);
})";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.paneEffects = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot closed = snapshot;
    closed.defaultBg = 0xFFC00000u; // blue
    const QSize size(Cols * cw * 2, Rows * ch);
    WindowRenderer::Pane open{&snapshot, {}};
    open.params.rect = QRect(QPoint(), size);
    open.params.openProgress = 0.5f;
    open.params.openEdge = 2;
    WindowRenderer::Pane ghost = open;
    ghost.snapshot = &closed;
    ghost.params.rect = QRect(QPoint(), QSize(size.width() / 2, size.height()));
    const QPoint inLeft(size.width() / 4, size.height() / 2), inRight(size.width() * 3 / 4, size.height() / 2);
    renderer->setPaneEffects({true, true, ghost, 0.25f});
    EXPECT_TRUE(renderer->paneEffectsShowing());
    auto image = renderer->renderToImage(size, {open}, {}, 0xff000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(0, 0, 0xC0));
    EXPECT_PIXEL(image, inRight, qRgb(128, 128, 64));
    // A tab switch takes precedence: the chain still runs first, under the
    // switch, but the closed pane's frame is not drawn for it. An inactive
    // chain does not run.
    renderer->setTabTransition(switchFrom(0.5f, 1.0f, tabOf(1, {open})));
    EXPECT_FALSE(renderer->paneEffectsShowing());
    image = renderer->renderToImage(size, {open}, {}, 0xff000000u);
    EXPECT_PIXEL(image, inLeft, qRgb(255, 255, 255));
    renderer->setTabTransition({});
    renderer->setPaneEffects({});
    open.params.openProgress = 1.0f;
    image = renderer->renderToImage(size, {open}, {}, 0xff000000u);
    EXPECT_PIXEL(image, inRight, rgb(snapshot.defaultBg));
}

TEST_F(Render, PaneContextAndPreviousContextReachPaneEffects)
{
    ShaderProgramSource source;
    source.id = QStringLiteral("context");
    source.code = R"(#include <terminal_panes.glsl>
vec4 pTerminal(vec2 uv) {
    return vec4(paneContextChange(0), float(paneContext(0)) / 4.0,
                paneInCurrentTab(0) ? 0.5 + float(panePreviousContext(0)) / 8.0 : 0.0, 1.0);
})";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.paneEffects = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.params.context = 1;
    pane.params.previousContext = 2;
    pane.params.contextProgress = 0.5f;
    // A pane away from here keeps the chain on without asking for new frames.
    renderer->setPaneEffects({true, false, std::nullopt, 1.0f});
    EXPECT_TRUE(renderer->paneEffectsShowing());
    EXPECT_FALSE(renderer->animating());
    const auto image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, QPoint(size.width() / 2, size.height() / 2), qRgb(128, 64, 191));
}

TEST_F(Render, CardsPastTheThirtySecondReachThePassesAndThePick)
{
    // 40 panes in a grid of 8 by 5. The cards are a storage buffer: card 37
    // carries its own values to the shader, and a pick finds it.
    ShaderProgramSource source;
    source.id = QStringLiteral("many-cards");
    source.code = R"(#include <terminal_panes.glsl>
int cardAt(vec2 p) {
    for (int i = 0; i < paneCount(); ++i) {
        vec4 r = paneRect(i);
        if (all(greaterThanEqual(p, r.xy)) && all(lessThan(p, r.xy + r.zw))) return i;
    }
    return -1;
}
vec4 pTerminal(vec2 uv) {
    int card = cardAt(terminalPixel(uv));
    if (card < 0) return vec4(0.0, 0.0, 0.0, 1.0);
    return vec4(paneOpening(card), paneCount() == 40 ? 1.0 : 0.0, card == highlightedPane() ? 1.0 : 0.0, 1.0);
}
float pOverviewCard(vec2 p) { return float(cardAt(p) + 1); })";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ASSERT_TRUE(program->hasOverviewCard());
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    constexpr int Columns = 8, Count = 40, Side = 16, Highlighted = 37;
    const QSize window(Columns * Side, Count / Columns * Side);
    std::vector<PaneSnapshot> snapshots(std::size_t(Count), snapshot);
    std::vector<WindowRenderer::Pane> panes;
    for (int i = 0; i < Count; ++i) {
        WindowRenderer::Pane pane{&snapshots[std::size_t(i)], {}};
        pane.params.rect = QRect((i % Columns) * Side, (i / Columns) * Side, Side, Side);
        pane.params.contentOrigin = pane.params.rect.topLeft();
        pane.params.focused = i == 0;
        pane.params.highlighted = i == Highlighted;
        pane.params.openProgress = i == Highlighted ? 0.5f : 1.0f;
        panes.push_back(pane);
    }
    const auto centre = [&](int card) {
        return QPoint((card % Columns) * Side + Side / 2, (card / Columns) * Side + Side / 2);
    };
    renderer->setOverview(overviewAt(true, 1.0f, float(Highlighted), Clock::now()));
    const std::uint64_t serial = renderer->requestOverviewCard(centre(Highlighted));
    ASSERT_NE(serial, 0u);
    QImage image = renderer->renderToImage(window, panes, {}, 0xff000000u);
    EXPECT_PIXEL(image, centre(Highlighted), qRgb(128, 255, 255));
    EXPECT_PIXEL(image, centre(Highlighted - 1), qRgb(255, 255, 0));
    EXPECT_PIXEL(image, centre(Count - 1), qRgb(255, 255, 0));
    // The pick of the frame completes when the next frame begins.
    image = renderer->renderToImage(window, panes, {}, 0xff000000u);
    const auto pick = renderer->takeOverviewCard();
    ASSERT_TRUE(pick);
    EXPECT_EQ(pick->serial, serial);
    EXPECT_EQ(pick->card, Highlighted);
    // Only the cards that change go to the GPU: the next frame shows card 37
    // open and card 36 opening, and keeps the others.
    panes[Highlighted].params.openProgress = 1.0f;
    panes[Highlighted - 1].params.openProgress = 0.25f;
    image = renderer->renderToImage(window, panes, {}, 0xff000000u);
    EXPECT_PIXEL(image, centre(Highlighted), qRgb(255, 255, 255));
    EXPECT_PIXEL(image, centre(Highlighted - 1), qRgb(64, 255, 0));
    EXPECT_PIXEL(image, centre(3), qRgb(255, 255, 0));
    // Fewer cards: the ones that went are not cards any more.
    panes.resize(Highlighted + 1);
    image = renderer->renderToImage(window, panes, {}, 0xff000000u);
    EXPECT_PIXEL(image, centre(Highlighted - 1), qRgb(64, 0, 0));
    EXPECT_PIXEL(image, centre(Count - 1), qRgb(0, 0, 0));
}

TEST_F(Render, AnOverviewCardPickNamesACardPastTheTwoHundredAndFiftyFifth)
{
    // The pick writes a card number of 16 bits: card 299 is not card 43.
    ShaderProgramSource source;
    source.id = QStringLiteral("card-300");
    source.code =
        "#include <terminal_panes.glsl>\n"
        "vec4 pTerminal(vec2 uv) { return vec4(1.0); }\n"
        "float pOverviewCard(vec2 p) { return 300.0; }\n";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    const QSize window(64, 32);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), window);
    pane.params.focused = true;
    renderer->setOverview(overviewAt(true, 1.0f, 0.0f, Clock::now()));
    const std::uint64_t serial = renderer->requestOverviewCard({10, 10});
    ASSERT_FALSE(renderer->renderToImage(window, {pane}, {}, 0xff000000u).isNull());
    ASSERT_FALSE(renderer->renderToImage(window, {pane}, {}, 0xff000000u).isNull());
    const auto pick = renderer->takeOverviewCard();
    ASSERT_TRUE(pick);
    EXPECT_EQ(pick->serial, serial);
    EXPECT_EQ(pick->card, 299);
}

TEST_F(Render, AFlatPanesPackTakesTheEffectsOfThePaneUnderEachPixel)
{
    // Three panes side by side with the Plain Panes pack as it ships: the
    // middle pane opens, the right one is away from here. A pixel takes the
    // effects of its own pane and no other.
    QFile file(QStringLiteral(AFTERGLOW_PLAIN_PANES_PACK));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    ShaderProgramSource source;
    source.id = QStringLiteral("plain-panes");
    source.code = "#define p_fade 0.5\n#define p_rimWidth 4.0\n#define p_mark 1.0\n" + file.readAll();
    source.includeDirs = {QStringLiteral(AFTERGLOW_SHARED_SHADERS)};
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.paneEffects = {program};
    renderer->setShaderChains(chains);
    // Red cells. An opening pane starts from the theme's background.
    terminal->feed("\x1b[?25l\x1b[41m\x1b[2J");
    snapshot.capture(*terminal);
    const QSize paneSize(Cols * cw, Rows * ch);
    const QSize size(paneSize.width() * 3, paneSize.height());
    std::vector<WindowRenderer::Pane> panes(3, WindowRenderer::Pane{&snapshot, {}});
    for (int i = 0; i < 3; ++i)
        panes[std::size_t(i)].params.rect = QRect(QPoint(i * paneSize.width(), 0), paneSize);
    const auto plain = renderer->renderToImage(size, panes, {}, 0xff000000u);
    panes[1].params.openProgress = 0.0f;
    panes[1].params.openEdge = 2;
    panes[2].params.context = 1;
    panes[2].params.contextProgress = 1.0f;
    renderer->setPaneEffects({true, true, std::nullopt, 1.0f});
    const auto image = renderer->renderToImage(size, panes, {}, 0xff000000u);
    const int y = size.height() / 2;
    const auto at = [&](int pane, int x) {
        return QPoint(pane * paneSize.width() + x, y);
    };
    for (const int x : {1, paneSize.width() / 2, paneSize.width() - 2})
        EXPECT_PIXEL(image, at(0, x), plain.pixel(at(0, x)));
    // The opening pane shows its background, at its edges too.
    for (const int x : {1, paneSize.width() / 2, paneSize.width() - 2})
        EXPECT_PIXEL(image, at(1, x), rgb(snapshot.defaultBg));
    // The pane away from here has its line at its edge, and its inside as it is.
    EXPECT_NE(image.pixel(at(2, 1)), plain.pixel(at(2, 1)));
    EXPECT_PIXEL(image, at(2, paneSize.width() / 2), plain.pixel(at(2, paneSize.width() / 2)));
    renderer->setPaneEffects({});
}

TEST(ShaderGeometry, SceneMatricesComposeParentsParametersAndSpin)
{
    std::vector<ShaderSceneObject> objects(3);
    objects[0].translate[0] = {2.0f}; // root two units right
    objects[0].spin[2] = {90.0f}; // turning about Z
    objects[1].parent = 0;
    objects[1].translate[1] = {0.0f, 4}; // up by parameter lane 4
    objects[2].parent = 1;
    objects[2].scale = {ShaderSceneValue{3.0f}, ShaderSceneValue{3.0f}, ShaderSceneValue{3.0f}};
    std::array<float, 32> params{};
    params[4] = 1.0f;
    TerminalSceneUniforms scene{};
    ShaderProgram::sceneMatrices(objects, params, 1.0f, scene);
    auto point = [&](int object, QVector3D p) {
        return QMatrix4x4(scene.uObjectMatrix[object]).transposed().map(p);
    };
    // Each component near its value: qFuzzyCompare has no tolerance at zero.
    auto expectNear = [](QVector3D actual, QVector3D expected) {
        for (int i = 0; i < 3; ++i)
            EXPECT_NEAR(actual[i], expected[i], 1e-5f) << "component " << i;
    };
    // After one second the root has turned 90 degrees, so the child's "up"
    // offset points left of the root.
    expectNear(point(1, {0, 0, 0}), QVector3D(1, 0, 0));
    expectNear(point(2, {1, 0, 0}), QVector3D(1, 3, 0));
    // Normals undo the scale.
    const QMatrix4x4 normal = QMatrix4x4(scene.uObjectNormalMatrix[2]).transposed();
    EXPECT_NEAR(normal.mapVector({1, 0, 0}).length(), 1.0f / 3.0f, 1e-5f);
    params[4] = 2.0f;
    ShaderProgram::sceneMatrices(objects, params, 1.0f, scene);
    expectNear(point(1, {0, 0, 0}), QVector3D(0, 0, 0));
}

TEST(ShaderGeometry, RejectsExcessiveOrIncompleteDraws)
{
    PackSource source;
    source.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    PackBuffer pass;
    pass.code = "vec4 pTerminal(vec2 uv){return vec4(1);}";
    pass.geometry.vertexCode = "vec4 pMesh(){return vec4(0);}";
    QString error;
    auto compileWith = [&](const PackBuffer& buffer) {
        source.buffers = {buffer};
        return compilePack(source, &error);
    };
    for (int count : {0, 1, 4, 3 * 1024 * 1024 + 3}) {
        pass.geometry.vertexCount = count;
        EXPECT_FALSE(compileWith(pass));
    }
    pass.geometry.vertexCount = 3;
    pass.geometry.instances = 4097;
    EXPECT_FALSE(compileWith(pass));
    pass.geometry.instances = 1;
    pass.geometry.vertices.resize(2);
    EXPECT_FALSE(compileWith(pass));
}

TEST(ShaderGeometry, FinalPassRejectsMeshesAndDepthOutputs)
{
    ShaderProgramSource source;
    source.code = "vec4 pTerminal(vec2 uv){return vec4(1);}";
    source.geometry.vertexCode = "vec4 pMesh(){return vec4(0);}";
    source.geometry.vertexCount = 3;
    QString error;
    EXPECT_FALSE(ShaderProgram::compile(source, &error));
    EXPECT_FALSE(error.isEmpty());
    source.geometry = {};
    source.depthOutput = true;
    EXPECT_FALSE(ShaderProgram::compile(source, &error));
    source.depthOutput = false;
    EXPECT_TRUE(ShaderProgram::compile(source, &error)) << error.toStdString();
}

TEST(ShaderGeometry, ClockPointerAndTimeHelpersAreDetected)
{
    QString error;
    auto compileBody = [&](const char* body) {
        ShaderProgramSource source;
        source.code = QByteArray("vec4 pTerminal(vec2 uv){") + body + "}";
        auto program = ShaderProgram::compile(source, &error);
        EXPECT_TRUE(program) << error.toStdString();
        return program;
    };
    // Every body compiles before any program is read: a failure, which
    // compileBody reports, ends the test here.
    const auto date = compileBody("return vec4(fract(iDate.w));");
    const auto angle = compileBody("return vec4(sin(timeAngle(1.0)));");
    const auto still = compileBody("return vec4(1);");
    const auto commented = compileBody("// iTime\n/* timeAngle(1.0) */ return vec4(1);");
    const auto ages = compileBody("return vec4(cursorAge() + focusAge() + signalAge(0));");
    const auto value = compileBody("return vec4(signalValue(0));");
    const auto pointer = compileBody("return vec4(iMouse.x > 0.0 ? 1.0 : 0.0);");
    ASSERT_TRUE(date && angle && still && commented && ages && value && pointer);
    // iDate and the contract's time helpers animate, like iTime.
    EXPECT_TRUE(date->animated());
    EXPECT_TRUE(angle->animated());
    EXPECT_FALSE(still->animated());
    // A comment that mentions the clock is not a read of it.
    EXPECT_FALSE(commented->animated());
    // Event ages are not a clock: they settle (PostChain::animated()).
    EXPECT_FALSE(ages->animated());
    EXPECT_EQ(ages->eventAges(), unsigned(CursorAge | FocusAge | SignalAge));
    EXPECT_EQ(value->eventAges(), 0u);
    // A pack that reads only the pointer asks for frames when it moves.
    EXPECT_TRUE(pointer->readsMouse());
    EXPECT_FALSE(pointer->animated());
    ShaderChains chains;
    chains.window = {pointer};
    EXPECT_TRUE(chains.readsMouse());
}

TEST(ShaderGeometry, ObjAcceptsOptionalComponentsAndGivesFlatFacesANormal)
{
    ShaderGeometry geometry;
    QString error;
    // v with w, v with a vertex colour, vt with one and three components.
    ASSERT_TRUE(ShaderProgram::loadObj("v 0 0 0 1\nv 1 0 0 0.5 0.5 0.5\nv 0 1 0\nvt 0.5\nvt 1 1 0\nf 1/1 2/2 3/1\n",
                                       geometry, &error))
        << error.toStdString();
    EXPECT_EQ(geometry.vertexCount, 3);
    EXPECT_FLOAT_EQ(geometry.vertices[0].uv[0], 0.5f);
    EXPECT_FLOAT_EQ(geometry.vertices[0].uv[1], 0.0f);
    // A zero-area face without normals gets +Z, never a zero normal.
    ASSERT_TRUE(ShaderProgram::loadObj("v 0 0 0\nv 1 1 1\nv 2 2 2\nf 1 2 3\n", geometry, &error))
        << error.toStdString();
    EXPECT_FLOAT_EQ(geometry.vertices[0].normal[2], 1.0f);
    EXPECT_FALSE(ShaderProgram::loadObj("v 0 0\nf 1 1 1\n", geometry, &error));
    EXPECT_TRUE(error.contains(QLatin1String("x y z")));
}

TEST_F(Render, MeshMultisamplingResolvesPartialEdgeCoverage)
{
    PackSource source;
    source.id = QStringLiteral("mesh-antialiasing");
    source.code =
        "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return "
        "vec4(texelFetch(iChannel0,ivec2(gl_FragCoord.xy),0).r,0,0,1);}";
    PackBuffer pass;
    pass.geometry.vertexCount = 3;
    pass.geometry.vertexCode = R"(vec4 pMesh(){
        vec2 points[3]=vec2[3](vec2(-0.8,-0.7),vec2(0.7,-0.6),vec2(-0.45,0.8));
        return vec4(points[gl_VertexIndex],0.5,1);
    })";
    pass.code = "vec4 pTerminal(vec2 uv){return vec4(1,0,0,1);}";
    for (int samples : {1, 4}) {
        pass.geometry.samples = samples;
        source.buffers = {pass};
        QString error;
        const auto program = compilePack(source, &error);
        ASSERT_TRUE(program) << error.toStdString();
        ShaderChains chains;
        chains.window = {program};
        renderer->setShaderChains(chains);
        const auto image = render("\x1b[?25l");
        int partial = 0;
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x) {
                const int red = qRed(image.pixel(x, y));
                if (red > 20 && red < 235)
                    ++partial;
            }
        if (samples == 1)
            EXPECT_EQ(partial, 0);
        else
            EXPECT_GT(partial, 10);
    }
}

TEST_F(Render, ExceptionClosesActivePassAndAllowsNextFrame)
{
    auto* rhi = s_device->rhi();
    std::unique_ptr<QRhiTexture> texture(
        rhi->newTexture(QRhiTexture::RGBA8, QSize(16, 16), 1, QRhiTexture::RenderTarget));
    ASSERT_TRUE(texture->create());
    std::unique_ptr<QRhiTextureRenderTarget> target(rhi->newTextureRenderTarget({texture.get()}));
    std::unique_ptr<QRhiRenderPassDescriptor> pass(target->newCompatibleRenderPassDescriptor());
    target->setRenderPassDescriptor(pass.get());
    ASSERT_TRUE(target->create());
    for (const bool insidePass : {false, true}) {
        QRhiCommandBuffer* cb = nullptr;
        ASSERT_EQ(rhi->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
        int ended = 0;
        EXPECT_THROW(
            {
                RenderFrame frame(cb, [&] {
                    rhi->endOffscreenFrame();
                    ++ended;
                });
                if (insidePass)
                    frame.beginPass(target.get(), Qt::transparent, {1.f, 0});
                throw std::runtime_error("injected render failure");
            },
            std::runtime_error);
        EXPECT_EQ(ended, 1);
        EXPECT_FALSE(rhi->isRecordingFrame());
        EXPECT_FALSE(render("still alive").isNull());
    }
}

TEST_F(Render, AFrameThatFailsSubmitsTheBatchItStaged)
{
    // The uploads of a staged batch are counted as done when they are
    // staged: a frame that throws before its pass submits them anyway.
    auto* rhi = s_device->rhi();
    std::unique_ptr<QRhiTexture> texture(
        rhi->newTexture(QRhiTexture::RGBA8, QSize(4, 4), 1, QRhiTexture::UsedAsTransferSource));
    ASSERT_TRUE(texture->create());
    auto filled = [](QColor color) {
        QImage image(4, 4, QImage::Format_RGBA8888);
        image.fill(color);
        return image;
    };
    auto readBack = [&] {
        QRhiCommandBuffer* cb = nullptr;
        // No frame, no command buffer: the read back ends here.
        if (rhi->beginOffscreenFrame(&cb) != QRhi::FrameOpSuccess) {
            ADD_FAILURE() << "no offscreen frame for the read back";
            return QRgb(0);
        }
        QRhiReadbackResult result;
        QRhiResourceUpdateBatch* updates = rhi->nextResourceUpdateBatch();
        updates->readBackTexture({texture.get()}, &result);
        cb->resourceUpdate(updates);
        EXPECT_EQ(rhi->endOffscreenFrame(), QRhi::FrameOpSuccess);
        return result.data.size() >= 4 ? qRgb(quint8(result.data[0]), quint8(result.data[1]), quint8(result.data[2]))
                                       : QRgb(0);
    };
    QRhiCommandBuffer* cb = nullptr;
    ASSERT_EQ(rhi->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
    QRhiResourceUpdateBatch* red = rhi->nextResourceUpdateBatch();
    red->uploadTexture(texture.get(), filled(Qt::red));
    cb->resourceUpdate(red);
    ASSERT_EQ(rhi->endOffscreenFrame(), QRhi::FrameOpSuccess);
    ASSERT_EQ(readBack(), qRgb(255, 0, 0));
    ASSERT_EQ(rhi->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
    EXPECT_THROW(
        {
            RenderFrame frame(cb, [&] {
                rhi->endOffscreenFrame();
            });
            QRhiResourceUpdateBatch* green = rhi->nextResourceUpdateBatch();
            green->uploadTexture(texture.get(), filled(Qt::green));
            // A second batch merges into the first, after it.
            QRhiResourceUpdateBatch* blue = rhi->nextResourceUpdateBatch();
            blue->uploadTexture(texture.get(), filled(Qt::blue));
            EXPECT_EQ(frame.stage(green), green);
            EXPECT_EQ(frame.stage(blue), green);
            throw std::runtime_error("injected render failure");
        },
        std::runtime_error);
    EXPECT_FALSE(rhi->isRecordingFrame());
    EXPECT_EQ(readBack(), qRgb(0, 0, 255));
}

TEST_F(Render, ADateOverrideReplacesTheWallClocksDate)
{
    ShaderChains chains;
    chains.pane = {layerShader("date", "fragColor = vec4(iDate.y / 12.0, iDate.z / 31.0, iDate.w / 86400.0, 1.0);")};
    renderer->setShaderChains(chains);
    // June 31 does not exist: the fields go to the shader as given.
    renderer->setDateOverride(std::array<float, 4>{2026.0f, 6.0f, 31.0f, 21600.0f});
    EXPECT_PIXEL(render("\x1b[?25l"), cellCenter(2, 2), qRgb(128, 255, 64));
    // Unset: the wall clock's month again. The month can turn during the
    // frame: either one passes.
    renderer->setDateOverride(std::nullopt);
    const int before = QDate::currentDate().month();
    const QImage image = render("");
    const int after = QDate::currentDate().month();
    const int red = qRed(image.pixel(cellCenter(2, 2)));
    EXPECT_TRUE(std::abs(red - before / 12.0 * 255) <= 3 || std::abs(red - after / 12.0 * 255) <= 3)
        << red << " for month " << before << " or " << after;
}

TEST_F(Render, ShaderRegionsClipAnimatedBoundsToSurface)
{
    ShaderProgramSource source;
    source.id = QStringLiteral("clipped-region");
    source.code = "vec4 pTerminal(vec2 uv) { return vec4(1,0,0,1); }";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ShaderChains chains;
    chains.background = {program};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    const QPoint corners[] = {QPoint(0, 0), QPoint(size.width() - 1, 0), QPoint(0, size.height() - 1),
                              QPoint(size.width() - 1, size.height() - 1), QPoint(size.width() / 2, size.height() / 2)};
    // A spring overshoot: the pane's red covers the whole surface.
    pane.params.rect = QRect(-cw, -ch, size.width() + 2 * cw, size.height() + 2 * ch);
    auto image = renderer->renderToImage(size, {pane}, {}, 0xff00ff00u);
    ASSERT_FALSE(image.isNull());
    for (const QPoint& at : corners)
        EXPECT_PIXEL(image, at, qRgb(255, 0, 0));
    // A pane that has moved entirely offscreen: only the clear colour.
    pane.params.rect = QRect(size.width() + cw, 0, cw, ch);
    image = renderer->renderToImage(size, {pane}, {}, 0xff00ff00u);
    ASSERT_FALSE(image.isNull());
    for (const QPoint& at : corners)
        EXPECT_PIXEL(image, at, qRgb(0, 255, 0));
}

TEST_F(Render, ShaderCursorTracksStylesWithoutResettingItsAge)
{
    ShaderChains chains;
    chains.window = {
        layerShader("cursor-styles",
                    "fragColor = vec4(float(uCursorState.x)/4.0, float(uCursorState.y)/4.0, cursorAge()/10.0, 1.0);")};
    renderer->setShaderChains(chains);
    renderer->setClockOverride(0.f);
    render("\x1b[2 q");
    const int commands[] = {6, 4, 2, 6};
    const int styles[] = {2, 3, 0, 2};
    int previous = 0;
    for (int i = 0; i < 4; ++i) {
        const float time = float(i + 1);
        renderer->setClockOverride(time);
        auto image = render("\x1b[" + std::to_string(commands[i]) + " q");
        // Only a move sets cursorAge(): the cursor never moved, so it reads
        // as long ago (blue saturates) while the shapes still follow.
        const QRgb expected = qRgb(qRound(styles[i] * 255.0 / 4), qRound(previous * 255.0 / 4), 255);
        EXPECT_PIXEL(image, cellCenter(10, 2), expected);
        renderer->setClockOverride(time + .5f);
        EXPECT_PIXEL(render(""), cellCenter(10, 2), expected);
        previous = styles[i];
    }
}

TEST_F(Render, ShaderCursorBoxMatchesDoubleWidthAndMulticellDrawing)
{
    const QSize size(Cols * cw, Rows * ch);
    for (bool multicell : {false, true}) {
        terminal->reset();
        terminal->feed(multicell ? "\x1b]66;s=2;A\x07\x1b[2;2H" : "\x1b#6\x1b[1;4H");
        snapshot.capture(*terminal);
        const QRectF expected = multicell ? QRectF(cw, ch, 2 * cw, 2 * ch) : QRectF(7 * cw, ch, 2 * cw, ch);
        WindowRenderer::Pane pane{&snapshot, {}};
        pane.params.rect = QRect(QPoint(), size);
        pane.params.contentOrigin = QPoint(cw, ch);
        pane.params.focused = true;
        FrameBuilder builder;
        FrameBuilder::Ranges ranges;
        std::vector<Instance> instances;
        auto& resources = renderer->fonts();
        builder.buildPane(snapshot, pane.params, *resources.fonts, resources.glyphs, instances, ranges);
        // One case failing does not hide the other.
        EXPECT_LT(ranges.cursorStart, instances.size()) << "multicell " << multicell;
        if (ranges.cursorStart >= instances.size())
            continue;
        const auto& cursor = instances[ranges.cursorStart];
        EXPECT_EQ(QRectF(cursor.x, cursor.y, cursor.w, cursor.h), expected);
        // QString::number ignores LC_NUMERIC; std::to_string would write 63,000000 in de_DE.
        auto glsl = [](double v) {
            return QString::number(v, 'f', 3).toStdString();
        };
        const std::string body = "fragColor = all(lessThan(abs(uCursorRect - vec4(" + glsl(expected.x()) + ","
            + glsl(expected.y()) + "," + glsl(expected.width()) + "," + glsl(expected.height())
            + ")), vec4(0.1))) ? vec4(0,1,0,1) : vec4(1,0,0,1);";
        ShaderChains chains;
        chains.window = {layerShader("cursor-box", body.c_str())};
        renderer->setShaderChains(chains);
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg), cellCenter(10, 2), qRgb(0, 255, 0));
    }
}

TEST(Snapshot, SearchMatchesKeepConcealmentAndYieldToTheSelection)
{
    AfterglowVt::TerminalOptions o;
    Captured c(o);
    c.capture("\x1b[8mab\x1b[0m cd");
    const auto matches = AfterglowVt::findAll(c.terminal.screen(), U"ab");
    ASSERT_EQ(matches.size(), 1u);
    SearchHighlight search{&matches, 0, packRgba(200, 0, 0), packRgba(0, 200, 0), packRgba(1, 2, 3)};
    c.snapshot.capture(c.terminal, nullptr, search);
    EXPECT_EQ(c.snapshot.at(0, 0).bg, packRgba(0, 200, 0)); // the current match
    // The match's text colour, but concealed text stays concealed.
    EXPECT_EQ(c.snapshot.at(0, 0).fg, packRgba(1, 2, 3, 0));
    EXPECT_EQ(c.snapshot.at(2, 0).bg, 0u);
    // A selected cell shows the selection, not the match.
    AfterglowVt::Selection sel = c.word(0);
    c.snapshot.capture(c.terminal, &sel, search);
    EXPECT_NE(c.snapshot.at(0, 0).bg, packRgba(0, 200, 0));
}

TEST(Snapshot, EachCellOfAStyleRunTakesItsOwnSelectionAndMatch)
{
    // The cells of one style share their resolved colors. A selected cell
    // or a match in the middle of the run, and the cells after them, keep
    // their own.
    AfterglowVt::TerminalOptions o;
    Captured c(o);
    c.capture("\x1b[31mfoo bar baz\x1b[32mG\x1b[31mR\r\n\x1b[31mnext");
    const std::uint32_t red = c.snapshot.at(0, 0).fg;
    const std::uint32_t green = c.snapshot.at(11, 0).fg;
    ASSERT_NE(red, green);
    EXPECT_EQ(c.snapshot.at(12, 0).fg, red);
    EXPECT_EQ(c.snapshot.at(0, 1).fg, red);
    const auto matches = AfterglowVt::findAll(c.terminal.screen(), U"ba");
    ASSERT_EQ(matches.size(), 2u);
    const SearchHighlight search{&matches, 0, packRgba(200, 0, 0), packRgba(0, 200, 0), packRgba(1, 2, 3)};
    const AfterglowVt::Selection sel = c.word(4);
    c.snapshot.capture(c.terminal, &sel, search);
    for (int x : {4, 5, 6}) {
        EXPECT_NE(c.snapshot.at(x, 0).bg, 0u) << x;
        EXPECT_NE(c.snapshot.at(x, 0).bg, packRgba(0, 200, 0)) << x;
        EXPECT_NE(c.snapshot.at(x, 0).fg, red) << x;
    }
    for (int x : {8, 9}) {
        EXPECT_EQ(c.snapshot.at(x, 0).bg, packRgba(200, 0, 0)) << x;
        EXPECT_EQ(c.snapshot.at(x, 0).fg, packRgba(1, 2, 3)) << x;
    }
    for (int x : {0, 3, 7, 10, 12}) {
        EXPECT_EQ(c.snapshot.at(x, 0).fg, red) << x;
        EXPECT_EQ(c.snapshot.at(x, 0).bg, 0u) << x;
    }
    EXPECT_EQ(c.snapshot.at(11, 0).fg, green);
    EXPECT_EQ(c.snapshot.at(0, 1).fg, red);
}

TEST(Snapshot, UnderlineColourIsConcealedWithItsText)
{
    AfterglowVt::TerminalOptions o;
    Captured c(o);
    const SnapshotCell& cell = c.capture("\x1b[8;4;58:2::255:0:0mAB");
    EXPECT_EQ(cell.underlineColor >> 24, 0u);
    Captured faint(o);
    EXPECT_EQ(faint.capture("\x1b[2;4;58:2::255:0:0mAB").underlineColor >> 24, 128u);
}

TEST(Snapshot, SelectionStaysOpaqueOverATransparentBackgroundColour)
{
    AfterglowVt::TerminalOptions o;
    Captured c(o);
    // The default foreground is the inverted selection's background.
    c.capture("\x1b]21;transparent_background_color1=#d8d8d8@0\x07word");
    AfterglowVt::Selection sel = c.word(0);
    c.capture("", &sel);
    EXPECT_FALSE(c.snapshot.at(0, 0).backgroundOverride);
    EXPECT_EQ(c.snapshot.at(0, 0).bg >> 24, 255u);
}

TEST(Snapshot, PlaceholderRunsEndAtAnyOtherCell)
{
    Captured pane{AfterglowVt::TerminalOptions{}};
    pane.terminal.resize(20, 2, 10, 20);
    // A 2x1 image on a two-cell grid: each cell shows one pixel column.
    pane.capture(
        "\x1b[?25l\x1b_Ga=T,f=32,s=2,v=1,i=7,p=1,U=1,c=2,r=1,q=2;/wAA/wD/AP8=\x1b\\"
        "\x1b[38;2;0;0;7m\xf4\x8e\xbb\xae\xf4\x8e\xbb\xaeX\xf4\x8e\xbb\xae\x1b[0m");
    const auto& images = pane.snapshot.images;
    ASSERT_EQ(images.size(), 3u);
    EXPECT_EQ(images[0].x, 0);
    EXPECT_EQ(images[1].x, 10);
    EXPECT_EQ(images[2].x, 30);
    // The second cell continues the run; the cell after the X starts a new one.
    EXPECT_GT(images[1].srcX, images[0].srcX);
    EXPECT_EQ(images[2].srcX, images[0].srcX);
    EXPECT_EQ(pane.snapshot.at(0, 0).cp, char32_t(0));
}

TEST(Snapshot, CopiesAndAssignmentsTakeANewIdentity)
{
    PaneSnapshot a;
    PaneSnapshot b = a;
    EXPECT_NE(a.identity.value(), b.identity.value());
    const auto before = b.identity.value();
    b = a;
    EXPECT_NE(b.identity.value(), before);
    EXPECT_NE(b.identity.value(), a.identity.value());
}

TEST(Snapshot, MovesKeepTheIdentityAndLeaveANewOne)
{
    // A snapshot handed on by move (an overlay's last frame) keeps the
    // renderer's caches and buffers that go with it.
    PaneSnapshot a;
    const auto value = a.identity.value();
    PaneSnapshot b = std::move(a);
    EXPECT_EQ(b.identity.value(), value);
    EXPECT_NE(a.identity.value(), value);
    PaneSnapshot c;
    const auto replaced = c.identity.value();
    c = std::move(b);
    EXPECT_EQ(c.identity.value(), value);
    EXPECT_NE(b.identity.value(), value);
    EXPECT_NE(b.identity.value(), replaced);
    EXPECT_NE(b.identity.value(), a.identity.value());
}

TEST(SnapshotImages, IndexedFramesKeepTheirColoursUntilTheColoursChange)
{
    NullHost host;
    AfterglowVt::Terminal terminal(10, 4, host);
    terminal.resize(10, 4, 8, 16);
    terminal.feed("\x1b_Ga=T,f=8,s=2,v=1,i=1,q=2;" + AfterglowProto::base64Encode(std::string("\x01\x02", 2))
                  + "\x1b\\");
    PaneSnapshot snap;
    snap.capture(terminal);
    ASSERT_EQ(snap.images.size(), 1u);
    const AfterglowVt::FramePtr first = snap.images[0].frame;
    ASSERT_FALSE(first->indexed());
    ASSERT_EQ(first->rgba.size(), 8u);
    EXPECT_EQ(first->rgba[0], terminal.paletteColor(1).r);
    EXPECT_EQ(first->rgba[3], 255);
    // Text changes, the colours do not: the same RGBA frame, so the same texture.
    terminal.feed("hello");
    snap.capture(terminal);
    EXPECT_EQ(snap.images[0].frame, first);
    terminal.feed("\x1b]4;2;rgb:01/02/03\x1b\\");
    snap.capture(terminal);
    ASSERT_NE(snap.images[0].frame, first);
    EXPECT_EQ(snap.images[0].frame->rgba[4], 1);
    EXPECT_EQ(snap.images[0].frame->rgba[6], 3);
    // A second image: when one of the two goes, only its colours go, and
    // the other keeps its RGBA frame.
    terminal.feed("\x1b[3;1H\x1b_Ga=T,f=8,s=1,v=1,i=2,q=2;" + AfterglowProto::base64Encode(std::string("\x03", 1))
                  + "\x1b\\");
    snap.capture(terminal);
    ASSERT_EQ(snap.images.size(), 2u);
    EXPECT_EQ(snap.coloredFrames.size(), 2u);
    const auto second =
        std::find_if(snap.images.begin(), snap.images.end(), [](const AfterglowVt::VisiblePlacement& image) {
            return image.imageId == 2;
        });
    ASSERT_NE(second, snap.images.end());
    const AfterglowVt::FramePtr kept = second->frame;
    terminal.feed("\x1b_Ga=d,d=I,i=1\x1b\\");
    snap.capture(terminal);
    ASSERT_EQ(snap.images.size(), 1u);
    EXPECT_EQ(snap.images[0].frame, kept);
    EXPECT_EQ(snap.coloredFrames.size(), 1u);
    // When nothing shows the image, its colours go.
    terminal.feed("\x1b_Ga=d,d=A\x1b\\");
    snap.capture(terminal);
    EXPECT_TRUE(snap.coloredFrames.empty());
}

TEST(GlyphCache, OversizedSpritesDrawNothingInsteadOfThrowing)
{
    FontSet fonts(FontSpec{}, 1.0);
    GlyphCache cache;
    // A device whose textures hold 64 pixels a side.
    cache.beginFrame(1000, 64);
    const GlyphEntry* huge = nullptr;
    ASSERT_NO_THROW(huge = cache.sprite(fonts, U'\u2588', 49, 7));
    ASSERT_NE(huge, nullptr);
    EXPECT_TRUE(huge->empty);
    const GlyphEntry* small = cache.sprite(fonts, U'\u2588');
    ASSERT_NE(small, nullptr);
    EXPECT_FALSE(small->empty);
}

TEST(GlyphCache, LegacyComputingSpritesAreTheFamiliesThatFillCells)
{
    // Every character that the sprites take is drawn, and every other one
    // in the two blocks goes to the font: a sprite has no font fallback.
    auto drawn = [](char32_t cp) {
        return (cp >= 0x1FB00 && cp <= 0x1FB92) || cp == 0x1FB94 || (cp >= 0x1FB9A && cp <= 0x1FBAE) || cp == 0x1FBCE
            || cp == 0x1FBCF || (cp >= 0x1FBD0 && cp <= 0x1FBDF) || (cp >= 0x1FBE4 && cp <= 0x1FBE7)
            || (cp >= 0x1CC21 && cp <= 0x1CC2F) || (cp >= 0x1CD00 && cp <= 0x1CDE5) || (cp >= 0x1CE51 && cp <= 0x1CEAF);
    };
    FontSet fonts(FontSpec{}, 1.0);
    GlyphCache cache;
    cache.beginFrame(1000, 8192);
    std::vector<char32_t> blocks;
    for (char32_t cp = 0x1FB00; cp <= 0x1FBFF; ++cp)
        blocks.push_back(cp);
    for (char32_t cp = 0x1CC00; cp <= 0x1CEBF; ++cp)
        blocks.push_back(cp);
    for (char32_t cp : blocks) {
        const GlyphEntry* e = cache.sprite(fonts, cp);
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(!e->empty, drawn(cp)) << std::hex << std::uint32_t(cp);
        if (e->empty)
            continue;
        const QImage& page = cache.grayPage(e->page).image();
        int coverage = 0;
        for (int y = e->v; y < e->v + e->height; ++y) {
            for (int x = e->u; x < e->u + e->width; ++x)
                coverage += qAlpha(page.pixel(x, y)) > 0;
        }
        EXPECT_GT(coverage, 0) << std::hex << std::uint32_t(cp);
    }
}

TEST(GlyphCache, OverBudgetOnlyAPageUnusedForStaleAfterDiscardsTheCache)
{
    FontSet fonts(FontSpec{}, 1.0);
    GlyphCache cache;
    // The renders' clock is the test's, so a slow setup does not age the pages.
    const auto start = std::chrono::steady_clock::now();
    // Five gray pages: each sprite opens a new page after the one before
    // is full, so four are full and the fifth holds one sprite. 80 MiB,
    // over the 64 MiB budget.
    // The sprites' own shelf is filled too: with a cell of 17 px, a sprite
    // of 7 rows fits a shelf lower than those of the 128 px blocks, and the
    // next sprite would share it on the same page.
    int x = 0, y = 0, width = 49;
    const int rows = 7 * fonts.metrics().cellHeight;
    while (cache.grayPageCount() < 5 && width > 0) {
        while (cache.grayPage(cache.grayPageCount() - 1).allocate(128, 128, x, y)) { }
        while (cache.grayPage(cache.grayPageCount() - 1).allocate(1, rows, x, y)) { }
        cache.beginFrame(std::numeric_limits<std::size_t>::max() / 2, 8192, start);
        cache.sprite(fonts, U'\u2588', width--, 7); // a new size: a new entry, on a new page
    }
    ASSERT_EQ(cache.grayPageCount(), 5u);
    ASSERT_GT(cache.bytes(), 64u * 1024 * 1024);
    const auto epoch = cache.epoch();
    // Other windows render many times in a fraction of a second: no page of
    // this window is stale yet.
    for (int i = 0; i < 10; ++i)
        cache.beginFrame(1000, 8192, start + GlyphCache::StaleAfter / 2);
    EXPECT_EQ(cache.epoch(), epoch);
    // No render used the older pages for longer than StaleAfter: start over.
    cache.beginFrame(1000, 8192, start + GlyphCache::StaleAfter * 2);
    EXPECT_NE(cache.epoch(), epoch);
    EXPECT_EQ(cache.grayPageCount(), 1u);
}

TEST(GlyphCache, DirtyRegionsMergePerShelfAndAWholePageReplacesThem)
{
    AtlasPage page(QImage::Format_Grayscale8, 256, 256);
    int x = 0, y = 0;
    // Two glyphs of different heights on one shelf: one region.
    ASSERT_TRUE(page.allocate(10, 12, x, y));
    page.markDirty(QRect(x, y, 10, 12));
    ASSERT_TRUE(page.allocate(8, 10, x, y));
    ASSERT_EQ(y, 0);
    page.markDirty(QRect(x, y, 8, 10));
    // A taller glyph opens a shelf of its own: a second region.
    ASSERT_TRUE(page.allocate(10, 40, x, y));
    ASSERT_GT(y, 0);
    page.markDirty(QRect(x, y, 10, 40));
    auto dirty = page.takeDirty();
    ASSERT_EQ(dirty.size(), 2u);
    EXPECT_EQ(dirty[0], QRect(0, 0, 19, 12));
    EXPECT_EQ(dirty[1], QRect(0, 13, 10, 40));
    // A region that covers the others (a texture made again) replaces them.
    page.markDirty(QRect(0, 0, 4, 4));
    page.markDirty(QRect(0, 20, 4, 4));
    page.markDirty(page.image().rect());
    dirty = page.takeDirty();
    ASSERT_EQ(dirty.size(), 1u);
    EXPECT_EQ(dirty[0], page.image().rect());
    // Past the limit a region joins its nearest one, not a box around all.
    for (int row = 0; row <= 32; ++row)
        page.markDirty(QRect(0, row * 4, 2, 2));
    dirty = page.takeDirty();
    ASSERT_EQ(dirty.size(), 32u);
    for (const QRect& rect : dirty)
        EXPECT_LE(rect.height(), 6);
}

TEST(GlyphCache, DashedLinesKeepEveryDashOrDrawSolid)
{
    // Four dashes and their gaps need 8 pixels: narrower cells draw solid.
    // The sizes give both.
    bool solid = false, dashed = false;
    for (float points : {4.0f, 6.0f, 8.0f, 11.0f, 14.0f}) {
        FontSpec spec;
        spec.sizePoints = points;
        FontSet fonts(spec, 1.0);
        const int expected = fonts.metrics().cellWidth >= 8 ? 4 : 1;
        GlyphCache cache;
        const GlyphEntry* e = cache.sprite(fonts, U'\u2508'); // four light dashes
        // One size failing does not hide the others.
        EXPECT_NE(e, nullptr) << points << " pt";
        if (!e)
            continue;
        EXPECT_FALSE(e->empty) << points << " pt";
        if (e->empty)
            continue;
        const QImage& page = cache.grayPage(e->page).image();
        const int row = e->v + e->height / 2;
        int runs = 0;
        bool inside = false;
        for (int col = e->u; col < e->u + e->width; ++col) {
            const bool ink = qGray(page.pixel(col, row)) > 0;
            runs += ink && !inside;
            inside = ink;
        }
        EXPECT_EQ(runs, expected) << points << " pt, " << fonts.metrics().cellWidth << " pixels wide";
        (expected == 4 ? dashed : solid) = true;
    }
    EXPECT_TRUE(solid && dashed);
}

TEST_F(Render, OversizedImagesAreNotUploaded)
{
    auto frame = std::make_shared<AfterglowVt::ImageFrame>();
    const int limit = s_device->rhi()->resourceLimit(QRhi::TextureSizeMax);
    frame->width = std::uint32_t(limit + 1);
    frame->height = 1;
    frame->rgba.assign(std::size_t(frame->width) * 4, 0xFF);
    QRhiResourceUpdateBatch* updates = s_device->rhi()->nextResourceUpdateBatch();
    std::uint64_t serial = 0;
    EXPECT_EQ(s_device->imageTexture(frame, updates, serial), nullptr);
    updates->release();
}

TEST_F(Render, FramesWithoutWholeRgbaAreNotUploaded)
{
    // An indexed frame the snapshot did not colour, and an RGBA frame shorter
    // than its size: neither is read past its data.
    auto indexed = std::make_shared<AfterglowVt::ImageFrame>();
    indexed->width = 2;
    indexed->height = 2;
    indexed->format = AfterglowVt::PixelFormat::Indexed;
    indexed->indices.assign(4, 1);
    auto shortFrame = std::make_shared<AfterglowVt::ImageFrame>();
    shortFrame->width = 2;
    shortFrame->height = 2;
    shortFrame->rgba.assign(4, 0xFF);
    // An indexed frame is refused for its format, even with RGBA of the
    // right length, and an empty frame for its size.
    auto indexedWithRgba = std::make_shared<AfterglowVt::ImageFrame>(*indexed);
    indexedWithRgba->rgba.assign(16, 0xFF);
    auto empty = std::make_shared<AfterglowVt::ImageFrame>();
    QRhiResourceUpdateBatch* updates = s_device->rhi()->nextResourceUpdateBatch();
    std::uint64_t serial = 0;
    EXPECT_EQ(s_device->imageTexture(indexed, updates, serial), nullptr);
    EXPECT_EQ(s_device->imageTexture(shortFrame, updates, serial), nullptr);
    EXPECT_EQ(s_device->imageTexture(indexedWithRgba, updates, serial), nullptr);
    EXPECT_EQ(s_device->imageTexture(empty, updates, serial), nullptr);
    updates->release();
}

TEST_F(Render, KittyImagesFarBelowGoUnderCellBackgrounds)
{
    // A red pixel over two cells, a square centred in them, at z below
    // INT32_MIN/2: the first cell has its own green background, which covers
    // its part of the image; the second does not.
    const QImage img = render(
        "\x1b[?25l\x1b[2;2H\x1b[42m \x1b[0m\x1b[2;2H"
        "\x1b_Ga=T,f=32,s=1,v=1,c=2,r=1,z=-1073741825,q=2;/wAA/w==\x1b\\");
    EXPECT_PIXEL(img, cellCenter(1, 1), rgb(packRgba(AfterglowVt::TerminalOptions{}.basePalette[2])));
    EXPECT_PIXEL_NEAR(img, cellCenter(2, 1), qRgb(255, 0, 0), 40);
}

TEST_F(Render, DecorationsUnderABlockCursorTakeItsTextColour)
{
    // A struck-through blank under the focused block cursor: the line is drawn
    // in the cursor's text colour, so it shows on the cursor.
    const FontMetrics& m = renderer->fonts().fonts->metrics();
    const QImage img = render("\x1b[2 q\x1b[9m \x1b[0m\x1b[1D");
    const int y = int(std::lround(m.strikethroughPosition - m.underlineThickness / 2.0)) + m.underlineThickness / 2;
    EXPECT_PIXEL(img, QPoint(cw / 2, y), rgb(snapshot.defaultBg));
    EXPECT_PIXEL(img, QPoint(cw / 2, 1), rgb(snapshot.cursorColor));
}

TEST_F(Render, BlinkingTextHidesItsDecorationsInTheOffPhase)
{
    terminal->feed("\x1b[?25l\x1b[5;9;4m    ");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.params.textBlinkOn = false;
    const QImage off = renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg);
    for (int y = 0; y < ch; ++y)
        EXPECT_PIXEL(off, QPoint(cw + cw / 2, y), rgb(snapshot.defaultBg));
    pane.params.textBlinkOn = true;
    const QImage on = renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg);
    int ink = 0;
    for (int y = 0; y < ch; ++y)
        ink += on.pixel(cw + cw / 2, y) != rgb(snapshot.defaultBg);
    EXPECT_GT(ink, 0);
}

TEST_F(Render, OverviewSurvivesAChangeOfLayerChainsWhileShown)
{
    // The tab image outlives a rebuild of the post textures (new layers):
    // other tabs' cards still sample their own panes, not a stale target.
    ShaderProgramSource source;
    source.id = QStringLiteral("cards");
    source.code = R"(#include <terminal_panes.glsl>
vec4 pTerminal(vec2 uv) {
    int card = min(int(uv.x * float(paneCount())), paneCount() - 1);
    return vec4(paneTexel(card, vec2(0.5)).rgb, 1.0);
})";
    QString error;
    auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    other.defaultBg = 0xFF00C000u; // green
    const QSize size(Cols * cw * 2, Rows * ch);
    WindowRenderer::Pane current{&snapshot, {}};
    current.params.rect = QRect(QPoint(), size);
    current.params.focused = true;
    WindowRenderer::Pane away = current;
    away.snapshot = &other;
    away.params.focused = false;
    auto overview = overviewAt(true, 1.0f, 0.0f, Clock::now(), Clock::now());
    overview.currentTab = 0;
    overview.otherTabs = {tabOf(1, {away})};
    ShaderChains chains;
    chains.overview = {program};
    renderer->setShaderChains(chains);
    renderer->setOverview(overview);
    const QPoint secondCard(size.width() * 3 / 4, size.height() / 2);
    EXPECT_PIXEL(renderer->renderToImage(size, {current}, {}, 0xff000000u), secondCard, qRgb(0, 0xC0, 0));
    chains.text = {layerShader("identity-text", "fragColor = terminalTexel(uv);")};
    renderer->setShaderChains(chains);
    renderer->setOverview(overview);
    for (int frame = 0; frame < 2; ++frame)
        EXPECT_PIXEL(renderer->renderToImage(size, {current}, {}, 0xff000000u), secondCard, qRgb(0, 0xC0, 0));
}

namespace {

/// The terminal of an overlay's program: of its own, the size of the pane.
struct OverlayTerminal
{
    NullHost host;
    AfterglowVt::Terminal terminal;
    PaneSnapshot snapshot;

    OverlayTerminal(int cols, int rows, int cw, int ch, const std::string& bytes)
        : terminal(cols, rows, host)
    {
        terminal.resize(cols, rows, cw, ch);
        terminal.feed(bytes);
        snapshot.capture(terminal);
    }
};

/// The overlay transition pack, as it ships.
ShaderProgramPtr overlayFade()
{
    QFile file(QStringLiteral(AFTERGLOW_OVERLAY_FADE_PACK));
    EXPECT_TRUE(file.open(QIODevice::ReadOnly));
    ShaderProgramSource source;
    source.id = QStringLiteral("overlay-fade");
    source.code = file.readAll();
    QString error;
    ShaderProgramPtr program = ShaderProgram::compile(source, &error);
    EXPECT_TRUE(program) << error.toStdString();
    return program;
}

QRgb halfway(QRgb a, QRgb b)
{
    return qRgb((qRed(a) + qRed(b)) / 2, (qGreen(a) + qGreen(b)) / 2, (qBlue(a) + qBlue(b)) / 2);
}

} // namespace

TEST_F(Render, AnOverlayTransitionCrossFadesThePaneAndItsOverlayThroughThePaneAndLayerChains)
{
    // The pane: a red cell. The overlay: a green cell elsewhere, on a blue background.
    render("\x1b[?25l\x1b[48;2;220;0;0m \x1b[0m");
    OverlayTerminal overlay(Cols, Rows, cw, ch,
                            "\x1b[?25l\x1b]11;rgb:00/00/c0\x1b\\\x1b[2;3H\x1b[48;2;0;200;0m \x1b[0m");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    // A shader that swaps red and green: both images go through it.
    const ShaderProgramPtr swap = layerShader("swap", "fragColor = c.grba;");
    ASSERT_TRUE(compiledShader(swap));
    // As a pane shader, and as a background shader: then the pane under the
    // overlay takes the layered path, with its own composite.
    for (const bool layered : {false, true}) {
        SCOPED_TRACE(layered ? "background chain" : "pane chain");
        ShaderChains chains;
        (layered ? chains.background : chains.pane) = {swap};
        chains.overlayTransition = {fade};
        renderer->setShaderChains(chains);
        auto frame = [&](std::optional<float> progress, bool overlayAlone = false) {
            WindowRenderer::Pane drawn = pane;
            if (overlayAlone)
                drawn.snapshot = &overlay.snapshot;
            else if (progress)
                drawn.overlay = overlayOf(&overlay.snapshot, *progress);
            return renderer->renderToImage(size, {drawn}, {}, snapshot.defaultBg);
        };
        const QImage plain = frame(std::nullopt);
        const QImage alone = frame(std::nullopt, true);
        const QRgb raw = rgb(snapshot.defaultBg);
        const QRgb host = qRgb(0, 220, 0), cell = qRgb(200, 0, 0), blue = qRgb(0, 0, 0xc0),
                   background = qRgb(qGreen(raw), qRed(raw), qBlue(raw));
        EXPECT_PIXEL(plain, cellCenter(0, 0), host);
        EXPECT_PIXEL(alone, cellCenter(2, 1), cell);
        // At 0 the pane alone, at 1 the overlay alone, each with its shaders.
        EXPECT_TRUE(frame(0.0f) == plain);
        EXPECT_TRUE(frame(1.0f) == alone);
        // Between, both at once, in proportion.
        const QImage middle = frame(0.5f);
        EXPECT_PIXEL(middle, cellCenter(0, 0), halfway(host, blue));
        EXPECT_PIXEL(middle, cellCenter(2, 1), halfway(background, cell));
        const QImage quarter = frame(0.25f);
        EXPECT_PIXEL_NEAR(quarter, cellCenter(0, 0), qRgb(0, 165, 48), 8);
        // Once it has ended, nothing of it runs: the frame is the pane's again.
        EXPECT_TRUE(frame(std::nullopt) == plain);
    }
}

TEST_F(Render, AnOverlayFadingInOnePaneLeavesTheOtherPaneAsItWas)
{
    render("\x1b[?25l\x1b[48;2;220;0;0m \x1b[0m");
    PaneSnapshot other = snapshot;
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b]11;rgb:00/00/c0\x1b\\");
    const QSize paneSize(Cols * cw, Rows * ch), size(paneSize.width() * 2, paneSize.height());
    WindowRenderer::Pane left;
    left.snapshot = &snapshot;
    left.params.rect = QRect(QPoint(0, 0), paneSize);
    left.params.focused = true;
    WindowRenderer::Pane right;
    right.snapshot = &other;
    right.params.rect = QRect(QPoint(paneSize.width(), 0), paneSize);
    right.params.contentOrigin = right.params.rect.topLeft();
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    const ShaderProgramPtr swap = layerShader("swap", "fragColor = c.grba;");
    ASSERT_TRUE(compiledShader(swap));
    for (const bool layered : {false, true}) {
        SCOPED_TRACE(layered ? "background chain" : "pane chain");
        ShaderChains chains;
        (layered ? chains.background : chains.pane) = {swap};
        chains.overlayTransition = {fade};
        renderer->setShaderChains(chains);
        const QImage plain = renderer->renderToImage(size, {left, right}, {}, snapshot.defaultBg);
        EXPECT_PIXEL(plain, cellCenter(0, 0), qRgb(0, 220, 0));
        for (const float progress : {0.25f, 0.5f, 0.75f}) {
            SCOPED_TRACE(testing::Message() << "progress " << progress);
            WindowRenderer::Pane fading = left;
            fading.overlay = overlayOf(&overlay.snapshot, progress);
            const QImage image = renderer->renderToImage(size, {fading, right}, {}, snapshot.defaultBg);
            EXPECT_TRUE(image.copy(right.params.rect) == plain.copy(right.params.rect));
            // The swapped red of the pane, to the overlay's blue.
            EXPECT_PIXEL_NEAR(image, cellCenter(0, 0), qRgb(0, qRound(220 * (1 - progress)), qRound(0xc0 * progress)),
                              8);
        }
    }
}

TEST_F(Render, AnOverlaySwitchesAtHalfwayWhileTheTabImageIsTaken)
{
    // The overview with another tab, a tab switch and a closing pane draw into
    // the tab image, which the overlay transition needs too: the overlay
    // switches at once, the pane until halfway and the overlay after.
    render("\x1b[?25l\x1b[48;2;220;0;0m \x1b[0m");
    PaneSnapshot away = snapshot;
    away.defaultBg = 0xFF00C000u;
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b]11;rgb:00/00/c0\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    WindowRenderer::Pane other = pane;
    other.snapshot = &away;
    other.params.focused = false;
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    const ShaderProgramPtr pass = layerShader("pass", "");
    ASSERT_TRUE(compiledShader(pass));
    // Pane effects show the closed pane's last frame on the right half.
    const ShaderProgramPtr ghost =
        panesShader("ghost", "return uv.x > 0.5 ? texture(uTabImage, uv) : terminalTexel(uv);");
    ASSERT_TRUE(compiledShader(ghost));
    ShaderChains chains;
    chains.overlayTransition = {fade};
    chains.overview = {pass};
    chains.tabTransition = {pass};
    chains.paneEffects = {ghost};
    renderer->setShaderChains(chains);
    for (int event = 0; event < 3; ++event) {
        SCOPED_TRACE(event == 0 ? "overview" : event == 1 ? "tab switch" : "closing pane");
        if (event == 0) {
            auto overview = overviewAt(true, 1.0f, 0.0f, Clock::now(), Clock::now());
            overview.otherTabs = {tabOf(1, {other})};
            renderer->setOverview(overview);
        } else if (event == 1) {
            renderer->setTabTransition(switchFrom(0.5f, 1.0f, tabOf(1, {other})));
        } else {
            // The closed pane had an overlay too: its last frame is the overlay's.
            WindowRenderer::Pane closed = other;
            closed.overlay = overlayOf(&overlay.snapshot, 0.75f);
            renderer->setPaneEffects({true, true, closed, 0.5f});
        }
        for (const float progress : {0.25f, 0.75f}) {
            SCOPED_TRACE(testing::Message() << "progress " << progress);
            WindowRenderer::Pane drawn = pane;
            drawn.overlay = overlayOf(&overlay.snapshot, progress);
            const QImage image = renderer->renderToImage(size, {drawn}, {}, snapshot.defaultBg);
            EXPECT_PIXEL(image, cellCenter(0, 0), progress < 0.5f ? qRgb(220, 0, 0) : qRgb(0, 0, 0xc0));
            if (event == 2)
                EXPECT_PIXEL(image, cellCenter(Cols - 3, 2), qRgb(0, 0, 0xc0));
        }
        renderer->setOverview({});
        renderer->setTabTransition({});
        renderer->setPaneEffects({});
    }
}

TEST_F(Render, TheTabImageOfAnOverlayFadeGoesAfterTheFade)
{
    // After the fade the tab image holds nothing: a pane effect that reads it
    // then gets the window, not the pane that was under the overlay.
    render("\x1b[?25l\x1b[48;2;220;0;0m \x1b[0m");
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b]11;rgb:00/00/c0\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    ShaderChains chains;
    // Always on, so the chains stay prepared between the frames.
    chains.pane = {layerShader("plain", "")};
    chains.overlayTransition = {fade};
    // Green marks that the pane effects ran: the overlay alone is blue too.
    chains.paneEffects = {
        panesShader("tab-image", "vec4 t = texture(uTabImage, uv); return vec4(t.r, 1.0, t.b, 1.0);")};
    renderer->setShaderChains(chains);
    WindowRenderer::Pane drawn = pane;
    drawn.overlay = overlayOf(&overlay.snapshot, 0.5f);
    renderer->renderToImage(size, {drawn}, {}, snapshot.defaultBg);
    renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg);
    // The overlay alone, as a pane: what the window shows now.
    drawn = pane;
    drawn.snapshot = &overlay.snapshot;
    renderer->setPaneEffects({true, true, std::nullopt, 1.0f});
    EXPECT_PIXEL(renderer->renderToImage(size, {drawn}, {}, snapshot.defaultBg), cellCenter(0, 0), qRgb(0, 255, 0xc0));
}

TEST_F(Render, AWindowBackgroundBufferStepsOncePerFrameDuringAnOverlayFade)
{
    // The window's one background buffer set: the pane under the overlay and
    // the overlay draw through it in the same frame, and it steps once.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const PaneSnapshot copy = snapshot; // the same colours, an identity of its own
    PackSource source;
    source.id = QStringLiteral("stepping-background");
    source.windowBackground = true;
    source.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    PackBuffer pass;
    pass.feedback = true;
    pass.scale = .5f;
    pass.code =
        "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return vec4(texture(iChannel0,uv).r+0.05,0,0,1);}";
    source.buffers = {pass};
    QString error;
    const ShaderProgramPtr program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ASSERT_TRUE(program->windowBackground());
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    ShaderChains chains;
    chains.background = {program};
    chains.overlayTransition = {fade};
    renderer->setShaderChains(chains);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    auto draw = [&](std::optional<float> progress, int frame) {
        renderer->setClockOverride(float(frame + 1));
        WindowRenderer::Pane drawn = pane;
        if (progress)
            drawn.overlay = overlayOf(&copy, *progress);
        return renderer->renderToImage(size, {drawn}, {}, 0xff000000u);
    };
    const auto steps = [](double count) {
        return qRgb(qRound(count * 0.05 * 255), 0, 0);
    };
    EXPECT_PIXEL_NEAR(draw(std::nullopt, 0), cellCenter(2, 2), steps(1), 3);
    for (int frame = 1; frame <= 3; ++frame) {
        // The pane under the overlay shows the last frame's step, the overlay this one's.
        EXPECT_PIXEL_NEAR(draw(0.5f, frame), cellCenter(2, 2), steps(frame + 0.5), 3);
    }
    EXPECT_PIXEL_NEAR(draw(std::nullopt, 4), cellCenter(2, 2), steps(5), 3);
    // After a reload the set does not exist: the pane under the overlay makes
    // it and steps it once, and the overlay takes that step.
    renderer->setShaderChains(chains);
    EXPECT_PIXEL_NEAR(draw(0.5f, 5), cellCenter(2, 2), steps(1), 3);
}

namespace {

/// A shader that keeps what the text history holds, as a trail pack does.
/// In the text chain it keeps every trail, in the pane chain the last frame's.
ShaderProgramPtr keepHistory()
{
    return layerShader("keep", "fragColor = max(c, texture(uPreviousText, uv));");
}

} // namespace

TEST_F(Render, ThePaneUnderAFadingOverlayKeepsItsOwnTextHistory)
{
    // The pane under the overlay keeps its own trails through the fade, and
    // the overlay's text never comes out of it.
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    const ShaderProgramPtr keep = keepHistory();
    ASSERT_TRUE(compiledShader(keep));
    // The pane's snapshot is taken by each frame below; the first now, for its colours.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b[2;6H\x1b[38;2;0;200;0m█");
    ASSERT_EQ(overlay.snapshot.defaultBg, snapshot.defaultBg);
    const QRgb red = qRgb(220, 0, 0);
    WindowRenderer::Pane drawn;
    drawn.snapshot = &snapshot;
    drawn.params.rect = QRect(QPoint(0, 0), QSize(Cols * cw, Rows * ch));
    drawn.params.focused = true;
    // A red block at a cell of the top row: the same snapshot, so the same pane.
    auto frame = [&](int col, std::optional<float> progress) {
        terminal->feed("\x1b[2J\x1b[1;" + std::to_string(col + 1) + "H█");
        snapshot.capture(*terminal);
        drawn.overlay.reset();
        if (progress)
            drawn.overlay = overlayOf(&overlay.snapshot, *progress);
        return renderer->renderToImage(drawn.params.rect.size(), {drawn}, {}, snapshot.defaultBg);
    };
    for (const bool paneChain : {false, true}) {
        SCOPED_TRACE(paneChain ? "pane chain" : "text chain");
        ShaderChains chains;
        (paneChain ? chains.pane : chains.text) = {keep};
        chains.overlayTransition = {fade};
        renderer->setShaderChains(chains);
        terminal->feed("\x1b[?25l\x1b[38;2;220;0;0m");
        // The pane chain's input has the background under the text: a trail
        // there is the brighter of the two in each channel.
        const QRgb background = rgb(snapshot.defaultBg);
        const QRgb trail = paneChain
            ? qRgb(std::max(qRed(red), qRed(background)), std::max(qGreen(red), qGreen(background)),
                   std::max(qBlue(red), qBlue(background)))
            : red;
        frame(0, std::nullopt);
        const QImage plain = frame(1, std::nullopt);
        EXPECT_PIXEL(plain, cellCenter(0, 0), trail);
        EXPECT_PIXEL(plain, cellCenter(1, 0), red);
        // The first frame of the fade starts from the frame's history; the
        // next one reads what the pane under the overlay drew in the first.
        frame(2, 0.01f);
        const QImage image = frame(3, 0.02f);
        EXPECT_PIXEL_NEAR(image, cellCenter(2, 0), trail, 8);
        EXPECT_PIXEL_NEAR(image, cellCenter(3, 0), red, 8);
        // The text chain keeps every trail, the pane chain the last frame's.
        if (!paneChain)
            EXPECT_PIXEL_NEAR(image, cellCenter(0, 0), red, 8);
        else
            EXPECT_PIXEL_NEAR(image, cellCenter(1, 0), background, 8);
        EXPECT_PIXEL_NEAR(image, cellCenter(5, 1), plain.pixel(cellCenter(5, 1)), 8);
    }
}

TEST_F(Render, TheTrailsOfThePaneUnderAnOverlayOutlastItsFadeOut)
{
    // Once the overlay has faded out, the pane's own history goes on from
    // what it drew under the overlay, without the overlay's text.
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    const ShaderProgramPtr keep = keepHistory();
    ASSERT_TRUE(compiledShader(keep));
    ShaderChains chains;
    chains.text = {keep};
    chains.overlayTransition = {fade};
    renderer->setShaderChains(chains);
    // The pane's snapshot is taken by each frame below; the first now, for its colours.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b[2;6H\x1b[38;2;0;200;0m█");
    ASSERT_EQ(overlay.snapshot.defaultBg, snapshot.defaultBg);
    const QRgb red = qRgb(220, 0, 0);
    WindowRenderer::Pane drawn;
    drawn.snapshot = &snapshot;
    drawn.params.rect = QRect(QPoint(0, 0), QSize(Cols * cw, Rows * ch));
    drawn.params.focused = true;
    auto frame = [&](int col, std::optional<float> progress) {
        terminal->feed("\x1b[2J\x1b[1;" + std::to_string(col + 1) + "H█");
        snapshot.capture(*terminal);
        drawn.overlay.reset();
        if (progress)
            drawn.overlay = overlayOf(&overlay.snapshot, *progress);
        return renderer->renderToImage(drawn.params.rect.size(), {drawn}, {}, snapshot.defaultBg);
    };
    terminal->feed("\x1b[?25l\x1b[38;2;220;0;0m");
    frame(0, std::nullopt);
    frame(1, 1.0f); // the overlay alone: the pane is not drawn
    // The fade out starts after the overlay showed whole: the pane under it
    // has no history yet, so the overlay's block at (5,1), which the frame's
    // own history holds, leaves no trail there. The fade adds 2% of it.
    const QImage start = frame(2, 0.02f);
    EXPECT_PIXEL_NEAR(start, cellCenter(5, 1), rgb(snapshot.defaultBg), 8);
    frame(3, 0.01f);
    const QImage image = frame(4, std::nullopt);
    EXPECT_PIXEL(image, cellCenter(2, 0), red);
    EXPECT_PIXEL(image, cellCenter(3, 0), red);
    EXPECT_PIXEL(image, cellCenter(4, 0), red);
    EXPECT_PIXEL(image, cellCenter(5, 1), rgb(snapshot.defaultBg));
}

TEST_F(Render, TheWindowChainSeesThePaneUntilItsOverlayIsHalfwayIn)
{
    render("\x1b[?25l");
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b]11;rgb:00/00/c0\x1b\\");
    ASSERT_NE(overlay.snapshot.defaultBg, snapshot.defaultBg);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    ShaderChains chains;
    chains.window = {layerShader("theme", "fragColor = vec4(uBackgroundColor.rgb, 1.0);")};
    chains.overlayTransition = {fade};
    renderer->setShaderChains(chains);
    for (const float progress : {0.25f, 0.75f}) {
        SCOPED_TRACE(testing::Message() << "progress " << progress);
        WindowRenderer::Pane drawn = pane;
        drawn.overlay = overlayOf(&overlay.snapshot, progress);
        const QImage image = renderer->renderToImage(size, {drawn}, {}, snapshot.defaultBg);
        EXPECT_PIXEL(image, cellCenter(3, 2), progress < 0.5f ? rgb(snapshot.defaultBg) : qRgb(0, 0, 0xc0));
    }
}

TEST_F(Render, APaneWithAnOverlayKeepsItsOwnScrollbackInputs)
{
    // The overlay's terminal has no history: the chains still count the pane's.
    render("\x1b[?25l1\r\n2\r\n3\r\n4\r\n5\r\n6\r\n7\r\n8");
    ASSERT_GT(snapshot.scrollbackLines, 0u);
    ASSERT_LE(snapshot.scrollbackLines, 16u);
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l");
    ASSERT_EQ(overlay.snapshot.scrollbackLines, 0u);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    pane.overlay = overlayOf(&overlay.snapshot, 1.0f);
    ShaderChains chains;
    chains.pane = {layerShader("rows", "fragColor = vec4(uScrollback.x / 16.0, uScrollback.y / 16.0, 0.0, 1.0);")};
    renderer->setShaderChains(chains);
    const int expected = qRound(double(snapshot.scrollbackLines) / 16.0 * 255.0);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, snapshot.defaultBg), cellCenter(3, 2),
                 qRgb(expected, expected, 0));
}

TEST_F(Render, WithoutAnOverlayTransitionAnOverlaySwitchesAtOnce)
{
    // No Shaders.overlayTransition, or a pack that did not compile: never
    // blank, never a blend, the pane until halfway and the overlay after.
    render("\x1b[?25l\x1b[48;2;220;0;0m \x1b[0m");
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b[48;2;0;200;0m \x1b[0m");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.rect = QRect(QPoint(0, 0), size);
    for (const bool chains : {false, true}) {
        // With other chains, and with none at all.
        ShaderChains set;
        if (chains)
            set.pane = {layerShader("plain", "")};
        renderer->setShaderChains(set);
        for (const float progress : {0.0f, 0.25f, 0.49f, 0.5f, 0.75f, 1.0f}) {
            WindowRenderer::Pane drawn = pane;
            drawn.overlay = overlayOf(&overlay.snapshot, progress);
            SCOPED_TRACE(testing::Message() << "progress " << progress << (chains ? " with a pane chain" : ""));
            const QImage image = renderer->renderToImage(size, {drawn}, {}, snapshot.defaultBg);
            EXPECT_PIXEL(image, cellCenter(0, 0), progress < 0.5f ? qRgb(220, 0, 0) : qRgb(0, 200, 0));
            EXPECT_EQ(qAlpha(image.pixel(cellCenter(5, 2))), 255);
        }
    }
}

class PopupRender : public Render
{
protected:
    /// The pane: red, with a white X in column 0 and in columns 4 to 11,
    /// under the popup and its border. The popup: a 6 by 2 grid at cell
    /// (5, 1), blue, with a green cell at its own (0, 0).
    void SetUp() override
    {
        Render::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        std::string fill = "\x1b[?25l\x1b[48;2;220;0;0m\x1b[38;2;255;255;255m";
        for (int row = 0; row < Rows; ++row)
            fill += "X   " + std::string(8, 'X') + std::string(Cols - 12, ' ');
        render(fill);
        popupTerminal = std::make_unique<AfterglowVt::Terminal>(6, 2, popupHost);
        popupTerminal->resize(6, 2, cw, ch);
        popupTerminal->feed("\x1b[?25l\x1b]11;rgb:00/00/c0\x1b\\\x1b[48;2;0;200;0m \x1b[0m");
        popupSnapshot.capture(*popupTerminal);
        size = QSize(Cols * cw, Rows * ch);
        pane.snapshot = &snapshot;
        pane.params.rect = QRect(QPoint(0, 0), size);
        pane.params.focused = true;
    }

    WindowRenderer::Pane withPopup(bool border, float progress = 1.0f) const
    {
        WindowRenderer::Pane drawn = pane;
        WindowRenderer::Pane::Overlay overlay;
        overlay.snapshot = &popupSnapshot;
        overlay.progress = progress;
        WindowRenderer::Pane::Overlay::Popup popup;
        popup.rect = QRect(5 * cw, ch, 6 * cw, 2 * ch);
        popup.border = border;
        popup.title = "T";
        popup.borderColor = packRgba(0, 255, 255);
        popup.titleColor = packRgba(255, 255, 0);
        popup.dim = 0.5f;
        overlay.popup = popup;
        drawn.overlay = overlay;
        return drawn;
    }

    QImage frame(const WindowRenderer::Pane& drawn)
    {
        return renderer->renderToImage(size, {drawn}, {}, snapshot.defaultBg);
    }

    /// Whether every pixel of @p cell is @p color.
    static bool cellIs(const QImage& image, QRect cell, QRgb color)
    {
        for (int y = cell.top(); y <= cell.bottom(); ++y)
            for (int x = cell.left(); x <= cell.right(); ++x) {
                const QRgb got = image.pixel(x, y);
                if (std::abs(qRed(got) - qRed(color)) + std::abs(qGreen(got) - qGreen(color))
                        + std::abs(qBlue(got) - qBlue(color))
                    > 6)
                    return false;
            }
        return true;
    }
    QRect cell(int x, int y) const
    {
        return QRect(x * cw, y * ch, cw, ch);
    }
    /// Whether some pixel of @p rect is near @p color.
    static bool shows(const QImage& image, QRect rect, QRgb color)
    {
        for (int y = rect.top(); y <= rect.bottom(); ++y)
            for (int x = rect.left(); x <= rect.right(); ++x) {
                const QRgb got = image.pixel(x, y);
                if (std::abs(qRed(got) - qRed(color)) + std::abs(qGreen(got) - qGreen(color))
                        + std::abs(qBlue(got) - qBlue(color))
                    <= 30)
                    return true;
            }
        return false;
    }

    NullHost popupHost;
    std::unique_ptr<AfterglowVt::Terminal> popupTerminal;
    PaneSnapshot popupSnapshot;
    QSize size;
    WindowRenderer::Pane pane;
};

TEST_F(PopupRender, APopupDrawsOverItsPaneWhichShowsDarkerAroundIt)
{
    const QRgb red = qRgb(220, 0, 0), dimmed = qRgb(110, 0, 0), blue = qRgb(0, 0, 0xc0), green = qRgb(0, 200, 0);
    // One pass, the layered path (the pane's text in a layer of its own,
    // which a popup's background does not cover), and a pane chain.
    for (const int path : {0, 1, 2}) {
        ShaderChains chains;
        if (path == 1)
            chains.text = {ShaderProgram::passthrough()};
        if (path == 2)
            chains.pane = {layerShader("plain", "")};
        renderer->setShaderChains(chains);
        SCOPED_TRACE(testing::Message() << "path " << path);
        const QImage plain = frame(pane);
        EXPECT_PIXEL(plain, cellCenter(2, 0), red);
        EXPECT_TRUE(shows(plain, cell(0, 0), qRgb(255, 255, 255)));
        for (const bool border : {true, false}) {
            SCOPED_TRACE(testing::Message() << (border ? "with" : "without") << " a border");
            const QImage image = frame(withPopup(border));
            // The pane around it shows, through a black layer at half.
            EXPECT_PIXEL(image, cellCenter(2, 0), dimmed);
            EXPECT_PIXEL(image, cellCenter(Cols - 1, Rows - 1), dimmed);
            EXPECT_TRUE(shows(image, cell(0, 0), qRgb(128, 128, 128))) << "the pane's text, darker";
            EXPECT_FALSE(shows(image, cell(0, 0), qRgb(255, 255, 255)));
            // The popup's grid as it is, none of the pane's text in it.
            EXPECT_TRUE(cellIs(image, cell(5, 1), green));
            for (int x = 6; x < 11; ++x)
                EXPECT_TRUE(cellIs(image, cell(x, 1), blue)) << x;
            for (int x = 5; x < 11; ++x)
                EXPECT_TRUE(cellIs(image, cell(x, 2), blue)) << x;
            if (border) {
                // A line in its colour on the popup's background, the title in
                // the top edge, and nothing of the pane's text under them.
                for (const QRect& edge : {cell(4, 1), cell(11, 2), cell(9, 0), cell(8, 3), cell(4, 0), cell(11, 3)}) {
                    EXPECT_TRUE(shows(image, edge, qRgb(0, 255, 255))) << edge.x() / cw << "," << edge.y() / ch;
                    EXPECT_TRUE(shows(image, edge, blue)) << edge.x() / cw << "," << edge.y() / ch;
                    EXPECT_FALSE(shows(image, edge, red)) << edge.x() / cw << "," << edge.y() / ch;
                    EXPECT_FALSE(shows(image, edge, qRgb(255, 255, 255))) << edge.x() / cw << "," << edge.y() / ch;
                }
                EXPECT_TRUE(shows(image, cell(7, 0), qRgb(255, 255, 0))) << "the title";
                EXPECT_TRUE(cellIs(image, cell(6, 0), blue)) << "a space before the title";
                EXPECT_TRUE(cellIs(image, cell(8, 0), blue)) << "a space after the title";
            } else {
                // The pane shows right up to the grid, darker.
                for (const QRect& around : {cell(4, 1), cell(11, 2), cell(8, 0), cell(8, 3)}) {
                    EXPECT_TRUE(shows(image, around, dimmed)) << around.x() / cw << "," << around.y() / ch;
                    EXPECT_FALSE(shows(image, around, blue)) << around.x() / cw << "," << around.y() / ch;
                }
            }
        }
        // Without the darkening the pane around it is as it was.
        WindowRenderer::Pane bright = withPopup(true);
        bright.overlay->popup->dim = 0;
        EXPECT_PIXEL(frame(bright), cellCenter(2, 0), red);
    }
}

TEST_F(PopupRender, TheOverlayTransitionBlendsThePaneAndThePaneWithItsPopup)
{
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    ShaderChains chains;
    chains.overlayTransition = {fade};
    renderer->setShaderChains(chains);
    const QImage plain = frame(pane);
    // The second image: the whole pane as it shows with the popup, as
    // without a transition.
    renderer->setShaderChains({});
    const QImage shown = frame(withPopup(true));
    renderer->setShaderChains(chains);
    EXPECT_TRUE(frame(withPopup(true, 0.0f)) == plain);
    EXPECT_TRUE(frame(withPopup(true, 1.0f)) == shown);
    const QImage middle = frame(withPopup(true, 0.5f));
    // The pane, between itself and darker; the popup, between the pane and itself.
    EXPECT_PIXEL(middle, cellCenter(2, 0), qRgb(165, 0, 0));
    EXPECT_PIXEL(middle, cell(6, 1).topLeft(), qRgb(110, 0, 0x60));
    EXPECT_PIXEL(middle, cell(5, 1).topLeft(), qRgb(110, 100, 0));
}

TEST_F(PopupRender, APanesBufferStepsOncePerFrameWhileItsPopupFades)
{
    // The pane under a fading popup and the pane with it carry one snapshot:
    // its buffer set steps once a frame, not once for each.
    PackSource source;
    source.id = QStringLiteral("stepping-pane");
    source.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}";
    PackBuffer pass;
    pass.feedback = true;
    pass.scale = .5f;
    pass.code =
        "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return vec4(texture(iChannel0,uv).r+0.05,0,0,1);}";
    source.buffers = {pass};
    QString error;
    const ShaderProgramPtr program = compilePack(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    ShaderChains chains;
    chains.pane = {program};
    chains.overlayTransition = {fade};
    renderer->setShaderChains(chains);
    auto draw = [&](std::optional<float> progress, int n) {
        renderer->setClockOverride(float(n + 1));
        WindowRenderer::Pane drawn = progress ? withPopup(true, *progress) : pane;
        if (drawn.overlay)
            drawn.overlay->popup->dim = 0;
        return frame(drawn);
    };
    const auto steps = [](double count) {
        return qRgb(qRound(count * 0.05 * 255), 0, 0);
    };
    EXPECT_PIXEL_NEAR(draw(std::nullopt, 0), cellCenter(2, 0), steps(1), 3);
    for (int n = 1; n <= 3; ++n) {
        SCOPED_TRACE(n);
        EXPECT_PIXEL_NEAR(draw(0.5f, n), cellCenter(2, 0), steps(n + 1), 3);
    }
    EXPECT_PIXEL_NEAR(draw(std::nullopt, 4), cellCenter(2, 0), steps(5), 3);
}

TEST_F(PopupRender, ThePanesCursorIsUnfocusedOnlyWhileItsPopupRuns)
{
    // The pane's cursor at (1, 1), beside the popup.
    terminal->feed("\x1b[2;2H\x1b[?25h");
    snapshot.capture(*terminal);
    const QRgb red = qRgb(220, 0, 0);
    WindowRenderer::Pane running = withPopup(true);
    running.overlay->popup->dim = 0;
    // A box: the cell's background shows in its middle, and its outline
    // in the cell's edges.
    const QImage box = frame(running);
    EXPECT_PIXEL(box, cellCenter(1, 1), red);
    EXPECT_FALSE(cellIs(box, cell(1, 1), red)) << "no cursor at all";
    // One that ended fades out: the pane has the keyboard again, and its
    // cursor is a focused block.
    WindowRenderer::Pane ended = running;
    ended.overlay->running = false;
    const QImage image = frame(ended);
    EXPECT_FALSE(shows(image, QRect(cellCenter(1, 1), QSize(1, 1)), red));
}

TEST_F(PopupRender, TheCursorInputsAreThePopupsWhileItRunsAndThePanesOnceItEnds)
{
    // The pane's cursor at its (1, 1), the popup's at its own (1, 0), which
    // is the pane's (6, 1).
    terminal->feed("\x1b[2;2H\x1b[?25h");
    snapshot.capture(*terminal);
    popupTerminal->feed("\x1b[?25h");
    popupSnapshot.capture(*popupTerminal);
    auto glsl = [](double v) {
        return QString::number(v, 'f', 3).toStdString();
    };
    auto cursorAt = [&](int x, int y) {
        const std::string body = "fragColor = all(lessThan(abs(uCursorRect - vec4(" + glsl(x * cw) + "," + glsl(y * ch)
            + "," + glsl(cw) + "," + glsl(ch) + ")), vec4(0.1))) ? vec4(0,1,0,1) : vec4(1,0,0,1);";
        ShaderChains chains;
        chains.pane = {layerShader("cursor-at", body.c_str())};
        renderer->setShaderChains(chains);
    };
    // The pane away from the frame's corner: the inputs are in the pane's
    // own pixels, not the frame's.
    const QPoint offset(2 * cw, ch);
    const QSize bigger = size + QSize(offset.x(), offset.y());
    WindowRenderer::Pane running = withPopup(true);
    running.params.rect.translate(offset);
    running.params.contentOrigin = running.params.rect.topLeft();
    running.overlay->popup->rect.translate(offset);
    cursorAt(6, 1);
    EXPECT_PIXEL(renderer->renderToImage(bigger, {running}, {}, snapshot.defaultBg), cellCenter(4, 1), qRgb(0, 255, 0));
    WindowRenderer::Pane ended = running;
    ended.overlay->running = false;
    cursorAt(1, 1);
    EXPECT_PIXEL(renderer->renderToImage(bigger, {ended}, {}, snapshot.defaultBg), cellCenter(4, 1), qRgb(0, 255, 0));
}

TEST_F(PopupRender, ATitleThatDoesNotFitIsCutAndAZeroWidthCharacterTakesNoCell)
{
    const QRgb yellow = qRgb(255, 255, 0), blue = qRgb(0, 0, 0xc0);
    // The frame is 8 cells wide from cell 4: room for 2 title cells, here
    // one and an ellipsis, between a space each side.
    WindowRenderer::Pane cut = withPopup(true);
    cut.overlay->popup->title = "ABCDEFGHIJ";
    const QImage image = frame(cut);
    EXPECT_TRUE(cellIs(image, cell(6, 0), blue));
    EXPECT_TRUE(shows(image, cell(7, 0), yellow));
    EXPECT_FALSE(cellIs(image, cell(8, 0), blue)) << "the ellipsis, small dots in the title's colour";
    EXPECT_TRUE(cellIs(image, cell(9, 0), blue));
    // A zero-width space with nothing to join takes no cell.
    WindowRenderer::Pane joined = withPopup(true);
    joined.overlay->popup->title = "\u200BT";
    const QImage title = frame(joined);
    EXPECT_TRUE(shows(title, cell(7, 0), yellow));
    EXPECT_TRUE(cellIs(title, cell(8, 0), blue));
}

TEST_F(PopupRender, SquareCornersAndATitleInVisualOrder)
{
    const QRgb yellow = qRgb(255, 255, 0), cyan = qRgb(0, 255, 255);
    // A square corner goes through the middle of its cell.
    WindowRenderer::Pane square = withPopup(true);
    square.overlay->popup->roundedCorners = false;
    const QImage corners = frame(square);
    for (const QRect& corner : {cell(4, 0), cell(11, 0), cell(4, 3), cell(11, 3)})
        EXPECT_TRUE(shows(corners, QRect(corner.center() - QPoint(1, 1), QSize(3, 3)), cyan))
            << corner.x() / cw << "," << corner.y() / ch;
    // An alef, then a full block, which takes the right-to-left direction of
    // the title: with bidi the block shows first.
    WindowRenderer::Pane mixed = withPopup(true);
    mixed.overlay->popup->title = "\u05D0\u2588";
    EXPECT_TRUE(cellIs(frame(mixed), cell(8, 0), yellow));
    mixed.overlay->popup->bidi = AfterglowVt::BidiMode::Auto;
    EXPECT_TRUE(cellIs(frame(mixed), cell(7, 0), yellow));
}

TEST_F(PopupRender, APopupPastItsPaneIsClippedToThePane)
{
    // A frame wider than the pane, and a popup that goes past its right edge.
    const QSize wide((Cols + 4) * cw, Rows * ch);
    WindowRenderer::Pane drawn = withPopup(true);
    drawn.overlay->popup->rect = QRect((Cols - 3) * cw, ch, 6 * cw, 2 * ch);
    const QImage image = renderer->renderToImage(wide, {drawn}, {}, 0xff000000u);
    EXPECT_TRUE(cellIs(image, cell(Cols - 3, 1), qRgb(0, 200, 0)));
    EXPECT_TRUE(cellIs(image, cell(Cols - 1, 2), qRgb(0, 0, 0xc0)));
    for (int x = Cols; x < Cols + 4; ++x) {
        EXPECT_TRUE(cellIs(image, cell(x, 1), qRgb(0, 0, 0))) << x;
        EXPECT_TRUE(cellIs(image, cell(x, 0), qRgb(0, 0, 0))) << x;
    }
}

namespace {

GraphPass graphPassOf(const char* name, const char* output, const char* code, std::map<QString, GraphInput> inputs = {})
{
    GraphPass pass;
    pass.name = QString::fromLatin1(name);
    pass.output = QString::fromLatin1(output);
    pass.code = code;
    pass.inputs = std::move(inputs);
    return pass;
}

GraphInput graphTarget(const char* name, bool previous = false)
{
    GraphInput input;
    input.kind = GraphInput::Kind::Target;
    input.target = QString::fromLatin1(name);
    input.previous = previous;
    return input;
}

/// A graph that adds 0.05 to its feedback target "count" in each step, and
/// shows the count in the channel that @p show names: 13 in an 8-bit pixel
/// for each step.
ShaderProgramPtr countingGraph(std::uint64_t id, const char* show = "vec4(c, 0, 0, 1)")
{
    GraphSpec spec;
    spec.id = QStringLiteral("count");
    GraphTarget count;
    count.feedback = true;
    count.nearest = true;
    count.size = QSize(16, 16);
    spec.targets[QStringLiteral("count")] = count;
    spec.passes.push_back(graphPassOf("step", "count",
                                      "vec4 pTerminal(vec2 uv){return vec4(texture(in_last,uv).r+0.05,0,0,1);}",
                                      {{QStringLiteral("last"), graphTarget("count", true)}}));
    const QByteArray out = QByteArray("vec4 pTerminal(vec2 uv){float c=texture(in_count,uv).r;return ") + show + ";}";
    spec.passes.push_back(
        graphPassOf("show", "out", out.constData(), {{QStringLiteral("count"), graphTarget("count")}}));
    QString error;
    auto program = ShaderProgram::compileGraph(spec, id, &error);
    EXPECT_TRUE(program) << error.toStdString();
    return program ? program->instance(QStringLiteral("graph-%1").arg(id)) : nullptr;
}

QRgb steps(int count, bool green = false)
{
    const int value = std::min(255, qRound(count * 0.05 * 255));
    return green ? qRgb(0, value, 0) : qRgb(value, 0, 0);
}

} // namespace

TEST_F(Render, AGraphKeepsItsFeedbackThroughAnUpdateAHiddenPaneARebuildAndTheWrapOfTime)
{
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot other = snapshot;
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}}, away{&other, {}};
    pane.params.id = 1;
    away.params.id = 2;
    pane.params.rect = away.params.rect = QRect(QPoint(0, 0), size);
    const QPoint inside = cellCenter(2, 2);
    PaneShaderChains chains;
    chains.pane = {countingGraph(1)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    double clock = 1.0;
    auto frame = [&](const WindowRenderer::Pane& shown) {
        renderer->setClockOverride(clock += 1.0);
        return renderer->renderToImage(size, {shown}, {}, 0xFF000000u);
    };
    EXPECT_PIXEL(frame(pane), inside, steps(1));
    EXPECT_PIXEL(frame(pane), inside, steps(2));
    // A new program for the same graph finds the count, which has the same shape.
    chains.pane = {countingGraph(1, "vec4(0, c, 0, 1)")};
    renderer->setPaneChains(1, chains);
    EXPECT_PIXEL(frame(pane), inside, steps(3, true));
    // Another tab shows: the graph does not step, and its count stays.
    for (int i = 0; i < 3; ++i)
        frame(away);
    EXPECT_PIXEL(frame(pane), inside, steps(4, true));
    // A rebuild of the configuration, which starts the buffers of packs again.
    renderer->setShaderChains({});
    EXPECT_PIXEL(frame(pane), inside, steps(5, true));
    ShaderChains configured;
    configured.window = {solidProgram("window-pass", "terminalTexel(uv)")};
    renderer->setShaderChains(configured);
    EXPECT_PIXEL(frame(pane), inside, steps(6, true));
    // The shader time wraps: the graph goes on.
    clock = PhosphorShaders::kShaderTimeWrap - 1.5;
    EXPECT_PIXEL(frame(pane), inside, steps(7, true));
    EXPECT_PIXEL(frame(pane), inside, steps(8, true));
    EXPECT_TRUE(renderer->takeGraphResets().empty());
    // The window frees its GPU resources: the count starts again, and the
    // owner hears of it one time.
    renderer->releaseSwapChain();
    EXPECT_EQ(renderer->takeGraphResets(), std::vector<std::uint64_t>{1});
    EXPECT_TRUE(renderer->takeGraphResets().empty());
    EXPECT_PIXEL(frame(pane), inside, steps(1, true));
    EXPECT_PIXEL(frame(pane), inside, steps(2, true));
    // The end of the graph frees its state: a program that still runs starts from zeros.
    renderer->endGraph(1);
    EXPECT_PIXEL(frame(pane), inside, steps(1, true));
    renderer->setPaneChains(1, {});
    renderer->endGraph(1);
}

TEST_F(Render, AGraphStepsOneTimeInAFrameWhereItsPaneShowsTwoTimes)
{
    // Under an overlay that fades, the pane under the overlay and the
    // overlay both run the pane's chains in one frame.
    render("\x1b[?25l");
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b]11;rgb:00/00/c0\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    ShaderChains chains;
    chains.overlayTransition = {fade};
    renderer->setShaderChains(chains);
    PaneShaderChains own;
    own.pane = {countingGraph(3)};
    ASSERT_TRUE(own.pane.front());
    renderer->setPaneChains(1, own);
    auto draw = [&](std::optional<float> progress, int frame) {
        renderer->setClockOverride(float(frame + 1));
        WindowRenderer::Pane drawn = pane;
        if (progress)
            drawn.overlay = overlayOf(&overlay.snapshot, *progress);
        return renderer->renderToImage(size, {drawn}, {}, 0xff000000u);
    };
    EXPECT_PIXEL(draw(std::nullopt, 0), cellCenter(2, 2), steps(1));
    // Both images show the same count, so the mix shows it too.
    for (int frame = 1; frame <= 4; ++frame) {
        SCOPED_TRACE(testing::Message() << "frame " << frame);
        EXPECT_PIXEL(draw(0.5f, frame), cellCenter(2, 2), steps(frame + 1));
    }
    EXPECT_PIXEL(draw(std::nullopt, 5), cellCenter(2, 2), steps(6));
    renderer->setPaneChains(1, {});
    renderer->endGraph(3);
}

TEST_F(Render, TheTabImageAndTheAtlasAreEmptyInAGraph)
{
    // During an overlay fade the tab image holds the pane under the overlay.
    // A pack sees it, and a graph sees an empty texture.
    render("\x1b[?25l\x1b]11;rgb:c0/40/00\x1b\\");
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l\x1b]11;rgb:c0/40/00\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    ShaderChains chains;
    chains.overlayTransition = {fade};
    renderer->setShaderChains(chains);
    const char* code =
        "#include <terminal_panes.glsl>\n"
        "vec4 pTerminal(vec2 uv){return vec4(texture(uTabImage,uv).rgb+texture(uTabAtlas,uv).rgb,1);}";
    GraphSpec spec;
    spec.id = QStringLiteral("tab-image");
    spec.passes.push_back(graphPassOf("show", "out", code));
    QString error;
    const ShaderProgramPtr graph = ShaderProgram::compileGraph(spec, 4, &error);
    ASSERT_TRUE(graph) << error.toStdString();
    ShaderProgramSource source;
    source.id = QStringLiteral("tab-image-pack");
    source.code = code;
    const ShaderProgramPtr pack = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(pack) << error.toStdString();
    for (const bool isGraph : {false, true}) {
        SCOPED_TRACE(isGraph ? "graph" : "pack");
        PaneShaderChains own;
        own.pane = {isGraph ? graph : pack};
        renderer->setPaneChains(1, own);
        QImage image;
        for (int frame = 0; frame < 2; ++frame) {
            WindowRenderer::Pane drawn = pane;
            drawn.overlay = overlayOf(&overlay.snapshot, 0.5f);
            image = renderer->renderToImage(size, {drawn}, {}, 0xff000000u);
        }
        if (isGraph)
            EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(0, 0, 0));
        else
            EXPECT_GT(qRed(image.pixel(cellCenter(2, 2))), 0x60);
        renderer->setPaneChains(1, {});
    }
    renderer->endGraph(4);
}

TEST_F(Render, AGraphPassWritesTwoTargetsAndTheLastPassMovesTheQuad)
{
    // "split" writes red into "color" and blue into "aux" at once. The last
    // pass reads both and the terminal, over the left half of the pane only:
    // the right half keeps the pane.
    const QImage plain = render("\x1b[?25l\x1b]11;rgb:00/80/00\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    GraphSpec spec;
    spec.id = QStringLiteral("two-targets");
    GraphTarget color;
    color.format = GraphFormat::Rgba8;
    color.scale = 0.5f;
    GraphTarget aux = color;
    aux.format = GraphFormat::R32f;
    spec.targets[QStringLiteral("color")] = color;
    spec.targets[QStringLiteral("aux")] = aux;
    GraphPass split =
        graphPassOf("split", "color", "vec4 pTerminal(vec2 uv){depthBuffer=vec4(0.5);return vec4(1,0,0,1);}");
    split.auxOutput = QStringLiteral("aux");
    spec.passes.push_back(split);
    GraphPass show =
        graphPassOf("show", "out",
                    "vec4 pTerminal(vec2 uv){return vec4(texture(in_a,uv).r,texture(in_t,uv).g,texture(in_b,uv).r,1);}",
                    {{QStringLiteral("a"), graphTarget("color")},
                     {QStringLiteral("b"), graphTarget("aux")},
                     {QStringLiteral("t"), GraphInput{}}});
    show.quadVertex = "vec4 pVertex(vec2 uv){return vec4(uv.x-1.0,uv.y*2.0-1.0,0,1);}";
    spec.passes.push_back(show);
    QString error;
    const ShaderProgramPtr graph = ShaderProgram::compileGraph(spec, 5, &error);
    ASSERT_TRUE(graph) << error.toStdString();
    PaneShaderChains own;
    own.pane = {graph};
    renderer->setPaneChains(1, own);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    const QImage image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(255, 0x80, 128));
    EXPECT_PIXEL(image, cellCenter(Cols - 2, 2), plain.pixel(cellCenter(Cols - 2, 2)));
    renderer->setPaneChains(1, {});
    renderer->endGraph(5);
}

namespace {

/// The bytes of @p values, as a storage buffer holds them.
template<typename T>
QByteArray bytesOf(std::initializer_list<T> values)
{
    QByteArray bytes(qsizetype(values.size() * sizeof(T)), '\0');
    std::memcpy(bytes.data(), values.begin(), std::size_t(bytes.size()));
    return bytes;
}

GraphBufferWrite graphWrite(const char* buffer, std::uint32_t offset, QByteArray data)
{
    GraphBufferWrite write;
    write.buffer = QString::fromLatin1(buffer);
    write.offset = offset;
    write.data = std::move(data);
    return write;
}

/// A graph with one buffer, "data": a color, the corners of the quad in
/// clip space, and four marks. "tint" copies the red of the color into a
/// target. The last pass shows that red and the green of the color, over
/// the quad. The readback is the first 48 bytes.
ShaderProgramPtr bufferGraph(std::uint64_t id, std::uint32_t readback = 48)
{
    GraphSpec spec;
    spec.id = QStringLiteral("buffers");
    GraphBuffer data;
    data.bytes = 64;
    data.layout = "vec4 color; vec4 quad; uint marks[4];";
    data.readback = readback;
    spec.buffers[QStringLiteral("data")] = data;
    GraphTarget tint;
    tint.size = QSize(16, 16);
    tint.format = GraphFormat::Rgba8;
    spec.targets[QStringLiteral("tint")] = tint;
    GraphPass first = graphPassOf("tint", "tint", "vec4 pTerminal(vec2 uv){return vec4(data.color.r,0,0,1);}");
    first.reads = {QStringLiteral("data")};
    spec.passes.push_back(first);
    GraphPass show =
        graphPassOf("show", "out", "vec4 pTerminal(vec2 uv){return vec4(texture(in_tint,uv).r,data.color.g,0,1);}",
                    {{QStringLiteral("tint"), graphTarget("tint")}});
    show.quadVertex = "vec4 pVertex(vec2 uv){return vec4(mix(data.quad.xy,data.quad.zw,uv),0,1);}";
    show.reads = {QStringLiteral("data")};
    spec.passes.push_back(show);
    QString error;
    auto program = ShaderProgram::compileGraph(spec, id, &error);
    EXPECT_TRUE(program) << error.toStdString();
    return program ? program->instance(QStringLiteral("graph-%1").arg(id)) : nullptr;
}

} // namespace

TEST_F(Render, AGraphReadsWritesAtOffsetsInItsFragmentAndVertexStages)
{
    const QImage plain = render("\x1b[?25l\x1b]11;rgb:00/00/80\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    PaneSnapshot other = snapshot;
    WindowRenderer::Pane pane{&snapshot, {}}, away{&other, {}};
    pane.params.id = 1;
    away.params.id = 2;
    pane.params.rect = away.params.rect = QRect(QPoint(0, 0), size);
    PaneShaderChains chains;
    chains.pane = {bufferGraph(6)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    const QPoint left = cellCenter(2, 2), right = cellCenter(Cols - 2, 2);
    // The buffer starts as zeros: the quad has no area, and the pane shows.
    QImage image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, left, plain.pixel(left));
    // Three writes in one call, at three offsets: the color, the quad over
    // the left half, and two marks. They go in before the next step.
    renderer->writeGraphBuffers(6,
                                {graphWrite("data", 0, bytesOf<float>({1, 1, 0, 1})),
                                 graphWrite("data", 16, bytesOf<float>({-1, -1, 0, 1})),
                                 graphWrite("data", 36, bytesOf<std::uint32_t>({7, 9}))});
    image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, left, qRgb(255, 255, 0));
    EXPECT_PIXEL(image, right, plain.pixel(right));
    // A write over part of the color: green goes, red stays.
    renderer->writeGraphBuffers(6, {graphWrite("data", 4, bytesOf<float>({0}))});
    image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, left, qRgb(255, 0, 0));
    // A write while the pane does not show waits for its next step.
    renderer->writeGraphBuffers(6, {graphWrite("data", 0, bytesOf<float>({0, 1}))});
    for (int i = 0; i < 3; ++i)
        renderer->renderToImage(size, {away}, {}, 0xff000000u);
    image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, left, qRgb(0, 255, 0));
    // A write that the program has no place for is dropped, and the rest go in.
    renderer->writeGraphBuffers(6,
                                {graphWrite("data", 62, bytesOf<float>({1})), graphWrite("none", 0, "1234"),
                                 graphWrite("data", 0, bytesOf<float>({1}))});
    image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, left, qRgb(255, 255, 0));
    // The readback has the bytes of the writes, a few frames later.
    for (int i = 0; i < 4; ++i)
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    const std::map<QString, QByteArray> readbacks = renderer->graphReadbacks(6);
    ASSERT_EQ(readbacks.size(), 1u);
    EXPECT_EQ(readbacks.at(QStringLiteral("data")),
              bytesOf<float>({1, 1, 0, 1, -1, -1, 0, 1}) + bytesOf<std::uint32_t>({0, 7, 9, 0}));
    EXPECT_TRUE(renderer->takeGraphMemoryChanges().empty());
    renderer->setPaneChains(1, {});
    renderer->endGraph(6);
    EXPECT_TRUE(renderer->graphReadbacks(6).empty());
}

TEST_F(Render, GraphWritesWaitInBatchesWhileHiddenAndTheFrameInfoTellsWhetherTheGraphRan)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    PaneSnapshot other = snapshot;
    WindowRenderer::Pane pane{&snapshot, {}}, away{&other, {}};
    pane.params.id = 1;
    away.params.id = 2;
    pane.params.rect = away.params.rect = QRect(QPoint(0, 0), size);
    PaneShaderChains chains;
    chains.pane = {bufferGraph(11)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    // No state before the first step.
    EXPECT_FALSE(renderer->takeGraphFrame(11));
    renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    std::optional<PostChain::GraphFrame> frame = renderer->takeGraphFrame(11);
    ASSERT_TRUE(frame);
    EXPECT_TRUE(frame->ran);
    EXPECT_EQ(frame->frame, 1);
    // Taken: no step since.
    EXPECT_FALSE(renderer->takeGraphFrame(11)->ran);

    // While the pane does not show, the graph does not run, and the
    // batches of writes wait, in order, each with its serial and bytes.
    renderer->writeGraphBuffers(11, {graphWrite("data", 32, bytesOf<std::uint32_t>({1, 2}))}, 5);
    renderer->writeGraphBuffers(11, {graphWrite("data", 40, bytesOf<std::uint32_t>({3}))}, 6);
    renderer->writeGraphBuffers(11, {graphWrite("data", 44, bytesOf<std::uint32_t>({4}))}, 7);
    for (int i = 0; i < 3; ++i)
        renderer->renderToImage(size, {away}, {}, 0xff000000u);
    frame = renderer->takeGraphFrame(11);
    EXPECT_FALSE(frame->ran);
    EXPECT_EQ(frame->frame, 1);
    EXPECT_EQ(renderer->graphWritesWaiting(11), (std::vector<PostChain::GraphWriteBatch>{{5, 8}, {6, 4}, {7, 4}}));
    // The owner drops a whole batch past its limit of waiting bytes.
    EXPECT_TRUE(renderer->dropGraphWrites(11, 6));
    EXPECT_FALSE(renderer->dropGraphWrites(11, 6));
    EXPECT_EQ(renderer->graphWritesWaiting(11), (std::vector<PostChain::GraphWriteBatch>{{5, 8}, {7, 4}}));

    // The next step takes the batches that wait, and the readback values
    // arrive some frames later.
    renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_TRUE(renderer->graphWritesWaiting(11).empty());
    EXPECT_TRUE(renderer->takeGraphFrame(11)->ran);
    for (int i = 0; i < 4; ++i)
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_EQ(renderer->takeGraphFrame(11)->frame, 6);
    EXPECT_EQ(renderer->graphReadbacks(11).at(QStringLiteral("data")).mid(32), bytesOf<std::uint32_t>({1, 2, 0, 4}));
    renderer->setPaneChains(1, {});
    renderer->endGraph(11);
    EXPECT_FALSE(renderer->takeGraphFrame(11));
    EXPECT_TRUE(renderer->graphWritesWaiting(11).empty());
}

TEST_F(Render, AGraphKeepsItsBuffersThroughAnUpdateAndStartsAgainAfterARelease)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    PaneShaderChains chains;
    chains.pane = {bufferGraph(7)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    renderer->writeGraphBuffers(7, {graphWrite("data", 0, bytesOf<float>({1, 1, 0, 1, -1, -1, 1, 1}))});
    const QPoint inside = cellCenter(2, 2);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(255, 255, 0));
    // A new program with the same buffer keeps its contents. Its readback
    // is shorter: that is not part of the shape.
    chains.pane = {bufferGraph(7, 16)};
    renderer->setPaneChains(1, chains);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(255, 255, 0));
    for (int i = 0; i < 4; ++i)
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_EQ(renderer->graphReadbacks(7).at(QStringLiteral("data")), bytesOf<float>({1, 1, 0, 1}));
    // The window frees its GPU resources: the buffer starts again as zeros,
    // and no readback from before arrives.
    renderer->releaseSwapChain();
    EXPECT_EQ(renderer->takeGraphResets(), std::vector<std::uint64_t>{7});
    EXPECT_TRUE(renderer->graphReadbacks(7).empty());
    for (int i = 0; i < 4; ++i)
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_EQ(renderer->graphReadbacks(7).at(QStringLiteral("data")), QByteArray(16, '\0'));
    renderer->setPaneChains(1, {});
    renderer->endGraph(7);
}

TEST_F(Render, AGraphIsSuspendedWhileItsCanvasTargetsPassTheMemoryLimit)
{
    const QImage plain = render("\x1b[?25l\x1b]11;rgb:00/00/80\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    GraphMemory& memory = s_device->graphMemory();
    const std::uint64_t before = memory.used();
    const std::uint64_t limit = memory.limit();
    GraphSpec spec;
    spec.id = QStringLiteral("memory");
    GraphTarget canvas;
    canvas.format = GraphFormat::Rgba8;
    spec.targets[QStringLiteral("canvas")] = canvas;
    GraphBuffer data;
    data.bytes = 16;
    data.layout = "vec4 color;";
    spec.buffers[QStringLiteral("data")] = data;
    GraphPass fill = graphPassOf("fill", "canvas", "vec4 pTerminal(vec2 uv){return data.color;}");
    fill.reads = {QStringLiteral("data")};
    spec.passes.push_back(fill);
    spec.passes.push_back(graphPassOf("show", "out", "vec4 pTerminal(vec2 uv){return texture(in_canvas,uv);}",
                                      {{QStringLiteral("canvas"), graphTarget("canvas")}}));
    QString error;
    const ShaderProgramPtr graph = ShaderProgram::compileGraph(spec, 8, &error);
    ASSERT_TRUE(graph) << error.toStdString();
    const QSize half(size.width() / 2, size.height());
    // Room for the graph on half of the window, and not on all of it.
    memory.setLimit(before + graph->graph()->memory(half));
    PaneShaderChains chains;
    chains.pane = {graph};
    renderer->setPaneChains(1, chains);
    renderer->writeGraphBuffers(8, {graphWrite("data", 0, bytesOf<float>({0, 1, 0, 1}))});
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), half);
    const QPoint inside = cellCenter(2, 2);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(0, 255, 0));
    EXPECT_EQ(memory.used(), before + graph->graph()->memory(half));
    // The pane grows: the canvas target does not fit, and the pane shows
    // through. The buffer keeps its contents.
    pane.params.rect = QRect(QPoint(0, 0), size);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, plain.pixel(inside));
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, plain.pixel(inside));
    EXPECT_EQ(renderer->takeGraphMemoryChanges(), (std::vector<PostChain::GraphMemoryChange>{{8, true}}));
    EXPECT_EQ(memory.used(), before + graph->graph()->memory(half));
    // It shrinks again: the graph runs on, with the buffer that it kept.
    pane.params.rect = QRect(QPoint(0, 0), half);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(0, 255, 0));
    EXPECT_EQ(renderer->takeGraphMemoryChanges(), (std::vector<PostChain::GraphMemoryChange>{{8, false}}));
    // The end of the graph gives its memory back.
    renderer->setPaneChains(1, {});
    renderer->endGraph(8);
    EXPECT_EQ(memory.used(), before);
    memory.setLimit(limit);
}

TEST_F(Render, AReadbackOutlivesTheGraphThatDropsItUntilQtCompletesIt)
{
    // Under AddressSanitizer. An offscreen frame of the renderer waits for
    // its readbacks before it ends, so here the graph goes inside the frame,
    // as it can between frames of a window.
    QRhi* rhi = s_device->rhi();
    ASSERT_TRUE(rhi);
    std::unique_ptr<QRhiBuffer> storage(rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, 64));
    ASSERT_TRUE(storage->create());
    QRhiCommandBuffer* cb = nullptr;
    ASSERT_EQ(rhi->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
    QRhiResourceUpdateBatch* updates = rhi->nextResourceUpdateBatch();
    const QByteArray bytes = bytesOf<std::uint32_t>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16});
    updates->uploadStaticBuffer(storage.get(), 0, quint32(bytes.size()), bytes.constData());
    std::shared_ptr<GraphReadback> kept = GraphReadback::start(updates, storage.get(), 32, QStringLiteral("kept"), 1);
    std::shared_ptr<GraphReadback> dropped =
        GraphReadback::start(updates, storage.get(), 16, QStringLiteral("dropped"), 1);
    const std::weak_ptr<GraphReadback> watch = dropped;
    dropped.reset();
    EXPECT_FALSE(watch.expired()) << "Qt still holds the address of its result";
    cb->resourceUpdate(updates);
    ASSERT_EQ(rhi->endOffscreenFrame(), QRhi::FrameOpSuccess);
    // Its callback ran and let it go. The other has its data.
    EXPECT_TRUE(watch.expired());
    EXPECT_TRUE(kept->done);
    EXPECT_FALSE(kept->result.completed);
    EXPECT_EQ(kept->result.data, bytes.left(32));
    const std::weak_ptr<GraphReadback> watchKept = kept;
    kept.reset();
    EXPECT_TRUE(watchKept.expired());
}

TEST_F(Render, AGraphEndsOrItsWindowGoesWhileItsReadbacksAreInFlight)
{
    // Under AddressSanitizer: the readbacks complete into their own objects,
    // after the state that made them has gone.
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    for (const bool window : {false, true}) {
        SCOPED_TRACE(window ? "the window goes" : "the graph ends");
        PaneShaderChains chains;
        chains.pane = {bufferGraph(9)};
        ASSERT_TRUE(chains.pane.front());
        renderer->setPaneChains(1, chains);
        renderer->writeGraphBuffers(9, {graphWrite("data", 0, bytesOf<float>({1, 1, 0, 1}))});
        // Each frame starts a readback, and the newest have not completed.
        for (int i = 0; i < 3; ++i)
            renderer->renderToImage(size, {pane}, {}, 0xff000000u);
        if (window) {
            renderer.reset();
            renderer = std::make_unique<WindowRenderer>(*s_device, nullptr);
        } else {
            renderer->setPaneChains(1, {});
            renderer->endGraph(9);
        }
        // Later frames of the device complete the readbacks.
        for (int i = 0; i < 4; ++i)
            renderer->renderToImage(size, {pane}, {}, 0xff000000u);
        EXPECT_TRUE(renderer->graphReadbacks(9).empty());
    }
}

namespace {

GraphBuffer graphBuffer(std::uint32_t bytes, const char* layout, std::uint32_t readback, bool clear = false)
{
    GraphBuffer buffer;
    buffer.bytes = bytes;
    buffer.layout = layout;
    buffer.readback = readback;
    buffer.clearEachFrame = clear;
    return buffer;
}

GraphPass computePassOf(const char* name, const char* code, std::array<std::uint32_t, 3> invocations,
                        std::array<std::uint32_t, 3> localSize = {64, 1, 1})
{
    GraphPass pass;
    pass.name = QString::fromLatin1(name);
    pass.kind = GraphPass::Kind::Compute;
    pass.code = code;
    pass.invocations = invocations;
    pass.localSize = localSize;
    return pass;
}

/// The words of a readback.
std::vector<std::uint32_t> wordsOf(const QByteArray& bytes)
{
    std::vector<std::uint32_t> words(std::size_t(bytes.size()) / 4);
    std::memcpy(words.data(), bytes.constData(), words.size() * 4);
    return words;
}

/// A compute pass "step" over 70 invocations in groups of 64 writes "state":
/// each invocation counts itself in hits, and the last one counts the step,
/// sets the color to red and keeps uGraphFrame.x and uInvocations.x. "tint"
/// copies the red into a target, and the last pass shows it, with green when
/// the steps are one more than its own uGraphFrame.x.
ShaderProgramPtr computeGraph(std::uint64_t id)
{
    GraphSpec spec;
    spec.id = QStringLiteral("compute");
    spec.buffers[QStringLiteral("state")] =
        graphBuffer(32, "vec4 color; uint steps; uint hits; uint frame; uint size;", 32);
    GraphTarget tint;
    tint.size = QSize(16, 16);
    tint.format = GraphFormat::Rgba8;
    spec.targets[QStringLiteral("tint")] = tint;
    GraphPass step = computePassOf("step",
                                   "void pCompute(uvec3 id){\n"
                                   "    atomicAdd(state.hits, 1u);\n"
                                   "    if (id.x == 69u) {\n"
                                   "        state.steps += 1u;\n"
                                   "        state.color = vec4(1.0, 0.0, 0.0, 1.0);\n"
                                   "        state.frame = uGraphFrame.x;\n"
                                   "        state.size = uInvocations.x;\n"
                                   "    }\n"
                                   "}\n",
                                   {70, 1, 1});
    step.writes = {QStringLiteral("state")};
    spec.passes.push_back(step);
    GraphPass copy = graphPassOf("tint", "tint", "vec4 pTerminal(vec2 uv){return vec4(state.color.r,0,0,1);}");
    copy.reads = {QStringLiteral("state")};
    spec.passes.push_back(copy);
    GraphPass show = graphPassOf("show", "out",
                                 "vec4 pTerminal(vec2 uv){return vec4(texture(in_tint,uv).r,state.steps == "
                                 "uGraphFrame.x + 1u ? 1.0 : 0.0,0,1);}",
                                 {{QStringLiteral("tint"), graphTarget("tint")}});
    show.reads = {QStringLiteral("state")};
    spec.passes.push_back(show);
    QString error;
    auto program = ShaderProgram::compileGraph(spec, id, &error);
    EXPECT_TRUE(program) << error.toStdString();
    return program ? program->instance(QStringLiteral("graph-%1").arg(id)) : nullptr;
}

} // namespace

TEST_F(Render, AComputePassWritesABufferThatTheLaterPassesOfItsStepRead)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    PaneShaderChains chains;
    chains.pane = {computeGraph(20)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    const QPoint inside = cellCenter(2, 2);
    // The first step: the compute pass runs before the passes that read its
    // writes, in the same frame.
    constexpr int Frames = 8;
    for (int i = 0; i < Frames; ++i)
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(255, 255, 0));
    // One step in each frame, and only the 70 invocations of the pass, not
    // the 128 of its two groups. The readback is one of the last steps.
    const std::vector<std::uint32_t> words = wordsOf(renderer->graphReadbacks(20).at(QStringLiteral("state")));
    ASSERT_EQ(words.size(), 8u);
    const std::uint32_t steps = words[4];
    EXPECT_GE(steps, std::uint32_t(Frames - 3));
    EXPECT_LE(steps, std::uint32_t(Frames));
    EXPECT_EQ(words[5], 70u * steps);
    EXPECT_EQ(words[6], steps - 1);
    EXPECT_EQ(words[7], 70u);
    renderer->setPaneChains(1, {});
    renderer->endGraph(20);
}

// graph_update: a new program with other passes in another order runs in
// place of the old one. The targets and buffers with the same shape keep
// their contents, and the others start as zeros, as GraphProgram::reset()
// tells the script.
TEST_F(Render, AGraphUpdateRewiresItsPassesAndKeepsTheStateOfTheSameShape)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    GraphTarget mark;
    mark.size = QSize(16, 16);
    mark.format = GraphFormat::Rgba8;
    mark.feedback = true;
    const auto compile = [](GraphSpec& spec) {
        QString error;
        auto program = ShaderProgram::compileGraph(spec, 40, &error);
        EXPECT_TRUE(program) << error.toStdString();
        return program ? program->instance(QStringLiteral("graph-40")) : nullptr;
    };
    // Before: a compute pass counts the steps and writes 5 into "gone", a
    // pass paints "mark" green, and the last pass shows it.
    GraphSpec before;
    before.id = QStringLiteral("before");
    before.buffers[QStringLiteral("count")] = graphBuffer(16, "uint steps; uint unused[3];", 16);
    before.buffers[QStringLiteral("gone")] = graphBuffer(16, "uint x[4];", 16);
    before.targets[QStringLiteral("mark")] = mark;
    GraphPass tick = computePassOf("tick", "void pCompute(uvec3 id){ count.steps += 1u; gone.x[0] = 5u; }", {1, 1, 1});
    tick.writes = {QStringLiteral("count"), QStringLiteral("gone")};
    before.passes = {tick, graphPassOf("paint", "mark", "vec4 pTerminal(vec2 uv){ return vec4(0.0, 1.0, 0.0, 1.0); }"),
                     graphPassOf("show", "out", "vec4 pTerminal(vec2 uv){ return texture(in_mark, uv); }",
                                 {{QStringLiteral("mark"), graphTarget("mark")}})};
    // After: the passes have other names and another order. "mark" keeps
    // its last frame, which only the old program painted. "gone" has
    // another layout, so it starts as zeros. The last pass shows the green
    // of "mark" and, in red, whether "gone" is zeros.
    GraphSpec after;
    after.id = QStringLiteral("after");
    after.buffers[QStringLiteral("gone")] = graphBuffer(16, "uint y[4];", 16);
    after.buffers[QStringLiteral("count")] = graphBuffer(16, "uint steps; uint unused[3];", 16);
    after.targets[QStringLiteral("mark")] = mark;
    GraphPass keep = graphPassOf("keep", "mark", "vec4 pTerminal(vec2 uv){ return texture(in_last, uv); }",
                                 {{QStringLiteral("last"), graphTarget("mark", true)}});
    GraphPass count = computePassOf("counter", "void pCompute(uvec3 id){ count.steps += 1u; }", {1, 1, 1});
    count.writes = {QStringLiteral("count")};
    GraphPass show = graphPassOf(
        "look", "out",
        "vec4 pTerminal(vec2 uv){ return vec4(gone.y[0] == 0u ? 1.0 : 0.0, texture(in_mark, uv).g, 0.0, 1.0); }",
        {{QStringLiteral("mark"), graphTarget("mark")}});
    show.reads = {QStringLiteral("gone")};
    after.passes = {keep, count, show};
    const ShaderProgramPtr first = compile(before);
    const ShaderProgramPtr second = compile(after);
    ASSERT_TRUE(first && second);
    const GraphReset reset = second->graph()->reset(*first->graph(), size);
    EXPECT_EQ(reset, (GraphReset{{}, {QStringLiteral("gone")}}));

    PaneShaderChains chains;
    chains.pane = {first};
    renderer->setPaneChains(1, chains);
    const QPoint inside = cellCenter(2, 2);
    constexpr int Frames = 6;
    for (int i = 0; i < Frames; ++i)
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(0, 255, 0));
    const std::uint32_t stepsBefore = wordsOf(renderer->graphReadbacks(40).at(QStringLiteral("count")))[0];
    EXPECT_GE(stepsBefore, std::uint32_t(Frames - 3));
    EXPECT_EQ(wordsOf(renderer->graphReadbacks(40).at(QStringLiteral("gone")))[0], 5u);

    // The switch: the first frame of the new program shows the green that
    // the old one painted, and zeros in "gone".
    chains.pane = {second};
    renderer->setPaneChains(1, chains);
    for (int i = 0; i < Frames; ++i)
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(255, 255, 0));
    // The count goes on from where the old program left it.
    const std::uint32_t stepsAfter = wordsOf(renderer->graphReadbacks(40).at(QStringLiteral("count")))[0];
    EXPECT_GT(stepsAfter, stepsBefore);
    EXPECT_GE(stepsAfter, std::uint32_t(2 * Frames - 3));
    EXPECT_LE(stepsAfter, std::uint32_t(2 * Frames));
    EXPECT_EQ(wordsOf(renderer->graphReadbacks(40).at(QStringLiteral("gone")))[0], 0u);
    renderer->setPaneChains(1, {});
    renderer->endGraph(40);
}

// A pack graph can have compute passes and storage buffers. Its storage
// buffers count in the buffer budget of the window, each 3 times: a pack
// whose buffers do not fit shows its input, as a pack that cannot run does.
TEST_F(Render, APackGraphRunsItsComputePassAndItsBuffersFitTheBufferBudget)
{
    const auto pack = [](const char* id, std::uint32_t bytes, int buffers) {
        GraphSpec spec;
        GraphPass count =
            computePassOf("count", "void pCompute(uvec3 id){ atomicAdd(b0.v[0], 1u); }", {1, 1, 1}, {1, 1, 1});
        for (int i = 0; i < buffers; ++i) {
            const QString name = QStringLiteral("b%1").arg(i);
            spec.buffers[name] = graphBuffer(bytes, "uint v[];", 0);
            count.writes << name;
        }
        spec.passes.push_back(count);
        GraphPass show = graphPassOf("final", "out",
                                     "vec4 pTerminal(vec2 uv){return b0.v[0] > 0u ? vec4(1,0,0,1) : vec4(0,0,1,1);}");
        show.reads = {QStringLiteral("b0")};
        spec.passes.push_back(show);
        ShaderProgramSource source;
        source.id = QString::fromLatin1(id);
        QString error;
        auto program = ShaderProgram::compile(source, spec, &error);
        EXPECT_TRUE(program) << error.toStdString();
        return program;
    };
    const QImage plain = render("\x1b[?25l");
    const QPoint inside = cellCenter(2, 2);
    // A small buffer: the compute pass counts, and the last pass shows red.
    const ShaderProgramPtr small = pack("pack-compute", 16, 1);
    ASSERT_TRUE(small);
    ShaderChains chains;
    chains.pane = {small};
    renderer->setShaderChains(chains);
    for (int i = 0; i < 3; ++i)
        EXPECT_PIXEL(render(""), inside, qRgb(255, 0, 0));
    // Three small buffers run: the device binds them in one pass.
    const ShaderProgramPtr three = pack("pack-three", 16, 3);
    ASSERT_TRUE(three);
    chains.pane = {three};
    renderer->setShaderChains(chains);
    EXPECT_PIXEL(render(""), inside, qRgb(255, 0, 0));
    // Three buffers of 32 MiB count 288 MiB, past the budget of 256 MiB.
    const ShaderProgramPtr large = pack("pack-too-large", GraphLimits::MaximumBufferBytes, 3);
    ASSERT_TRUE(large);
    chains.pane = {large};
    renderer->setShaderChains(chains);
    for (int i = 0; i < 2; ++i)
        EXPECT_PIXEL(render(""), inside, plain.pixel(inside));
    // The budget has room again when the large pack goes.
    chains.pane = {small};
    renderer->setShaderChains(chains);
    EXPECT_PIXEL(render(""), inside, qRgb(255, 0, 0));
    renderer->setShaderChains({});
}

TEST_F(Render, ABufferThatClearsEachFrameStartsEachStepAsZerosBeforeItsWrites)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    GraphSpec spec;
    spec.id = QStringLiteral("clear");
    spec.buffers[QStringLiteral("hits")] = graphBuffer(16, "uint count;", 16, true);
    spec.buffers[QStringLiteral("total")] = graphBuffer(16, "uint count;", 16);
    GraphPass count = computePassOf(
        "count", "void pCompute(uvec3 id){atomicAdd(hits.count, 1u); atomicAdd(total.count, 1u);}", {10, 1, 1});
    count.writes = {QStringLiteral("hits"), QStringLiteral("total")};
    spec.passes.push_back(count);
    // Green for the 10 of one step, red for 10 over a write of 5, blue else.
    GraphPass show = graphPassOf("show", "out",
                                 "vec4 pTerminal(vec2 uv){return hits.count == 10u ? vec4(0,1,0,1)"
                                 " : hits.count == 15u ? vec4(1,0,0,1) : vec4(0,0,1,1);}");
    show.reads = {QStringLiteral("hits")};
    spec.passes.push_back(show);
    QString error;
    const ShaderProgramPtr graph = ShaderProgram::compileGraph(spec, 21, &error);
    ASSERT_TRUE(graph) << error.toStdString();
    PaneShaderChains chains;
    chains.pane = {graph};
    renderer->setPaneChains(1, chains);
    const QPoint inside = cellCenter(2, 2);
    for (int i = 0; i < 3; ++i)
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(0, 255, 0));
    // A write goes in after the clear of its step, and the next step clears it.
    renderer->writeGraphBuffers(21, {graphWrite("hits", 0, bytesOf<std::uint32_t>({5}))});
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(255, 0, 0));
    constexpr int Later = 5;
    for (int i = 0; i < Later; ++i)
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(0, 255, 0));
    // The buffer that does not clear counts every step.
    const std::map<QString, QByteArray> readbacks = renderer->graphReadbacks(21);
    EXPECT_EQ(wordsOf(readbacks.at(QStringLiteral("hits"))), (std::vector<std::uint32_t>{10, 0, 0, 0}));
    const std::uint32_t total = wordsOf(readbacks.at(QStringLiteral("total")))[0];
    EXPECT_EQ(total % 10, 0u);
    EXPECT_GE(total, 10u * (3 + 1 + Later - 3));
    EXPECT_LE(total, 10u * (3 + 1 + Later));
    renderer->setPaneChains(1, {});
    renderer->endGraph(21);
}

TEST_F(Render, AGraphWithComputeDoesNotRunWhileComputeIsOffAndKeepsItsState)
{
    const QImage plain = render("\x1b[?25l\x1b]11;rgb:00/00/80\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    PaneShaderChains chains;
    chains.pane = {computeGraph(22)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    const QPoint inside = cellCenter(2, 2);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(255, 255, 0));
    EXPECT_TRUE(s_device->graphCaps().compute);
    s_device->setGraphCompute(false);
    EXPECT_FALSE(s_device->graphCaps().compute);
    // The step shows its input, and the graph does not step.
    for (int i = 0; i < 3; ++i)
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, plain.pixel(inside));
    s_device->setGraphCompute(true);
    // It runs on from its state: the steps still match its frame count.
    for (int i = 0; i < 5; ++i)
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(255, 255, 0));
    const std::vector<std::uint32_t> words = wordsOf(renderer->graphReadbacks(22).at(QStringLiteral("state")));
    ASSERT_EQ(words.size(), 8u);
    EXPECT_LE(words[4], 6u);
    EXPECT_EQ(words[6], words[4] - 1);
    renderer->setPaneChains(1, {});
    renderer->endGraph(22);
}

namespace {

/// Compiles @p spec with the loop limit @p limit, then sets the default again.
ShaderProgramPtr guardedGraph(const GraphSpec& spec, std::uint64_t id, std::uint32_t limit)
{
    ShaderProgram::setGraphLoopLimit(limit);
    QString error;
    auto program = ShaderProgram::compileGraph(spec, id, &error);
    ShaderProgram::setGraphLoopLimit(ShaderProgram::DefaultGraphLoopLimit);
    EXPECT_TRUE(program) << error.toStdString();
    return program ? program->instance(QStringLiteral("graph-%1").arg(id)) : nullptr;
}

} // namespace

// The guard pass gives each invocation one loop counter for all its loops:
// a loop that never ends stops at the limit, a nested one when the two
// together reach it, and the frame completes.
TEST_F(Render, ALoopThatNeverEndsStopsAtTheLoopLimitAndItsFrameCompletes)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    const auto spec = [](std::uint32_t invocations) {
        GraphSpec spec;
        spec.id = QStringLiteral("loops");
        spec.buffers[QStringLiteral("counts")] =
            graphBuffer(16, "uint single; uint nested; uint total; uint pad;", 16, true);
        GraphPass single =
            computePassOf("single", "void pCompute(uvec3 id){ uint n = 0u; while (true) n++; counts.single = n; }",
                          {1, 1, 1}, {1, 1, 1});
        single.writes = {QStringLiteral("counts")};
        spec.passes.push_back(single);
        // The breaks never come: the guard ends the loops, and the code
        // after them runs.
        GraphPass nested = computePassOf("nested",
                                         "void pCompute(uvec3 id){ uint n = 0u;\n"
                                         "    for (;;) { for (;;) { n++; if (n == 0u) break; } if (n == 0u) break; }\n"
                                         "    counts.nested = n; }",
                                         {1, 1, 1}, {1, 1, 1});
        nested.writes = {QStringLiteral("counts")};
        spec.passes.push_back(nested);
        GraphPass many = computePassOf("many",
                                       "void pCompute(uvec3 id){ uint n = 0u; do { n++; } while (n != 0u);"
                                       " atomicAdd(counts.total, n); }",
                                       {invocations, 1, 1});
        // A loop with no exit at all: the code after it never runs, and
        // the guard ends the invocation there. Its frame completes.
        GraphPass endless = computePassOf(
            "endless", "void pCompute(uvec3 id){ uint n = 0u; for (;;) { for (;;) { n++; } } counts.pad = n; }",
            {64, 1, 1});
        endless.writes = {QStringLiteral("counts")};
        spec.passes.push_back(endless);
        many.writes = {QStringLiteral("counts")};
        spec.passes.push_back(many);
        GraphPass show = graphPassOf("show", "out", "vec4 pTerminal(vec2 uv){return vec4(0,1,0,1);}");
        spec.passes.push_back(show);
        return spec;
    };
    const QPoint inside = cellCenter(2, 2);
    for (const auto [limit, invocations] :
         {std::pair<std::uint32_t, std::uint32_t>{1000, 70}, {ShaderProgram::DefaultGraphLoopLimit, 4096}}) {
        PaneShaderChains chains;
        chains.pane = {guardedGraph(spec(invocations), 30, limit)};
        ASSERT_TRUE(chains.pane.front());
        renderer->setPaneChains(1, chains);
        for (int i = 0; i < 4; ++i)
            EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(0, 255, 0));
        const std::vector<std::uint32_t> words = wordsOf(renderer->graphReadbacks(30).at(QStringLiteral("counts")));
        ASSERT_EQ(words.size(), 4u);
        EXPECT_EQ(words[0], limit);
        // The outer header takes one count, and the inner loop the rest.
        EXPECT_EQ(words[1], limit - 1);
        EXPECT_EQ(words[2], limit * invocations);
        EXPECT_EQ(words[3], 0u);
        renderer->setPaneChains(1, {});
        renderer->endGraph(30);
    }
}

// The guard pass clamps each index into a buffer: a write past the end, or
// at a negative index, changes only the last element, and a read past the
// end reads it.
TEST_F(Render, AnIndexPastTheEndOfABufferReachesOnlyItsLastElement)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    GraphSpec spec;
    spec.id = QStringLiteral("clamps");
    spec.buffers[QStringLiteral("data")] = graphBuffer(32, "uint values[];", 32, true);
    spec.buffers[QStringLiteral("slots")] = graphBuffer(16, "uint cells[4];", 16, true);
    GraphPass write = computePassOf("write",
                                    "void pCompute(uvec3 id){\n"
                                    "    int below = int(id.x) - 1;\n"
                                    "    data.values[id.x + 100u] = 7u;\n"
                                    "    data.values[below] += 1u;\n"
                                    "    slots.cells[id.x + 9u] = 9u;\n"
                                    "}\n",
                                    {1, 1, 1}, {1, 1, 1});
    write.writes = {QStringLiteral("data"), QStringLiteral("slots")};
    spec.passes.push_back(write);
    GraphPass show = graphPassOf("show", "out",
                                 "vec4 pTerminal(vec2 uv){ uint far = 1000u + uint(uv.x);\n"
                                 "    return data.values[far] == 8u ? vec4(0,1,0,1) : vec4(1,0,0,1); }");
    show.reads = {QStringLiteral("data")};
    spec.passes.push_back(show);
    QString error;
    const ShaderProgramPtr graph = ShaderProgram::compileGraph(spec, 31, &error);
    ASSERT_TRUE(graph) << error.toStdString();
    PaneShaderChains chains;
    chains.pane = {graph};
    renderer->setPaneChains(1, chains);
    const QPoint inside = cellCenter(2, 2);
    for (int i = 0; i < 4; ++i)
        EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, qRgb(0, 255, 0));
    const std::map<QString, QByteArray> readbacks = renderer->graphReadbacks(31);
    EXPECT_EQ(wordsOf(readbacks.at(QStringLiteral("data"))), (std::vector<std::uint32_t>{0, 0, 0, 0, 0, 0, 0, 8}));
    EXPECT_EQ(wordsOf(readbacks.at(QStringLiteral("slots"))), (std::vector<std::uint32_t>{0, 0, 0, 9}));
    renderer->setPaneChains(1, {});
    renderer->endGraph(31);
}

// The worst case of the guards: the largest compute pass, each invocation
// in nested loops until the limit. It climbs the limit by 4 times up to the
// default while a frame takes less than 50 ms, and gives the time of the
// default limit and of the invocations of one graph in a frame, in
// proportion. That must stay far below the timeout of the driver (10 s on
// amdgpu). On an RX 9070 XT the limit of 65,536 took 0.72 s for the pass
// and 2.9 s in proportion for a graph: the default is 4096.
TEST_F(Render, TheWorstCaseOfTheLoopGuardsIsMeasured)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    constexpr std::uint32_t Groups = 65535, Local = 256;
    const std::uint64_t invocations = std::uint64_t(Groups) * Local;
    GraphSpec spec;
    spec.id = QStringLiteral("worst");
    spec.buffers[QStringLiteral("sink")] = graphBuffer(16, "uint hits; uint pad[3];", 16, true);
    GraphPass spin = computePassOf("spin",
                                   "void pCompute(uvec3 id){\n"
                                   "    uint x = id.x;\n"
                                   "    // The breaks never come: the guard ends the loops.\n"
                                   "    for (;;) {\n"
                                   "        for (;;) {\n"
                                   "            for (;;) { x = x * 1664525u + 1013904223u; if (x == 0u) break; }\n"
                                   "            if (x == 0u) break;\n"
                                   "        }\n"
                                   "        if (x == 0u) break;\n"
                                   "    }\n"
                                   "    atomicAdd(sink.hits, x & 1u);\n"
                                   "}\n",
                                   {Groups * Local, 1, 1}, {Local, 1, 1});
    spin.writes = {QStringLiteral("sink")};
    spec.passes.push_back(spin);
    spec.passes.push_back(graphPassOf("show", "out", "vec4 pTerminal(vec2 uv){return vec4(0,1,0,1);}"));
    double seconds = 0;
    std::uint32_t limit = 64;
    for (; limit <= ShaderProgram::DefaultGraphLoopLimit; limit *= 4) {
        PaneShaderChains chains;
        chains.pane = {guardedGraph(spec, 32, limit)};
        ASSERT_TRUE(chains.pane.front());
        renderer->setPaneChains(1, chains);
        // The first frame makes the pipelines.
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
        double best = std::numeric_limits<double>::max();
        for (int i = 0; i < 3; ++i) {
            const auto start = std::chrono::steady_clock::now();
            renderer->renderToImage(size, {pane}, {}, 0xff000000u);
            best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        }
        // About half of the invocations end with an odd value: the loops ran.
        const std::vector<std::uint32_t> hits = wordsOf(renderer->graphReadbacks(32).at(QStringLiteral("sink")));
        EXPECT_GT(hits.at(0), invocations / 4);
        renderer->setPaneChains(1, {});
        renderer->endGraph(32);
        seconds = best;
        std::printf("loop limit %u, %llu invocations: %.4f s for each frame\n", limit,
                    static_cast<unsigned long long>(invocations), best);
        // The next limit takes 4 times as long: the desktop shares the GPU.
        if (best > 0.05)
            break;
    }
    const std::uint32_t measured = limit > ShaderProgram::DefaultGraphLoopLimit ? limit / 4 : limit;
    const double atDefault = seconds * double(ShaderProgram::DefaultGraphLoopLimit) / double(measured);
    const double graphFrame = atDefault * double(GraphLimits::GraphInvocations) / double(invocations);
    std::printf("the default limit %u: %.2f s for the largest pass, %.2f s for the invocations of one graph\n",
                ShaderProgram::DefaultGraphLoopLimit, atDefault, graphFrame);
    RecordProperty("largest_pass_seconds", std::to_string(atDefault));
    RecordProperty("graph_frame_seconds", std::to_string(graphFrame));
}

namespace {

/// A graph of @p passes compute passes of the largest size, whose
/// invocations spin in nested loops until the loop limit, as in the worst
/// case of the guards. Four passes are the invocations of one graph.
GraphSpec spinGraph(int passes)
{
    constexpr std::uint32_t Groups = 65535, Local = 256;
    GraphSpec spec;
    spec.id = QStringLiteral("spin");
    spec.buffers[QStringLiteral("sink")] = graphBuffer(16, "uint hits; uint pad[3];", 16, true);
    for (int i = 0; i < passes; ++i) {
        const QByteArray name = "spin" + QByteArray::number(i);
        GraphPass spin = computePassOf(name.constData(),
                                       "void pCompute(uvec3 id){\n"
                                       "    uint x = id.x;\n"
                                       "    for (;;) {\n"
                                       "        for (;;) {\n"
                                       "            for (;;) { x = x * 1664525u + 1013904223u; if (x == 0u) break; }\n"
                                       "            if (x == 0u) break;\n"
                                       "        }\n"
                                       "        if (x == 0u) break;\n"
                                       "    }\n"
                                       "    atomicAdd(sink.hits, x & 1u);\n"
                                       "}\n",
                                       {Groups * Local, 1, 1}, {Local, 1, 1});
        spin.writes = {QStringLiteral("sink")};
        spec.passes.push_back(spin);
    }
    spec.passes.push_back(graphPassOf("show", "out", "vec4 pTerminal(vec2 uv){return vec4(0,1,0,1);}"));
    return spec;
}

/// Sets the GPU time limits of the shared device back when it goes.
struct TimeLimitsGuard
{
    ~TimeLimitsGuard()
    {
        s_device->setGraphTimeLimits({});
    }
};

} // namespace

// The GPU time policy, section 9.3 of the render graph RFC: a frame that
// ran a graph and took more than 100 ms of GPU time suspends the graph. The
// time of a frame comes when its slot begins the next frame, so the frames
// in flight run the graph before the policy sees the first one. Then the
// step shows its input, the graph keeps its state, and the window's frames
// are fast again. The third suspension in 60 s ends it. The graph is the
// invocations of one graph at the default loop limit, which took about 0.4 s
// in a frame on an RX 9070 XT.
TEST_F(Render, ASlowGraphIsSuspendedAndItsWindowRecoversItsFrameRate)
{
    const QImage plain = render("\x1b[?25l\x1b]11;rgb:00/00/80\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    renderer->setGpuTimingEnabled(true);
    // The first frames of a renderer have no time yet.
    for (int i = 0; i < 3; ++i)
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    if (renderer->completedGpuSeconds() <= 0)
        GTEST_SKIP() << "the device gives no GPU time";
    const int inFlight = s_device->rhi()->resourceLimit(QRhi::FramesInFlight);
    PaneShaderChains chains;
    chains.pane = {guardedGraph(spinGraph(4), 33, ShaderProgram::DefaultGraphLoopLimit)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    const QPoint inside = cellCenter(2, 2);
    for (int suspension = 1; suspension <= GraphTimePolicy::StrikeCount; ++suspension) {
        int ran = 0;
        std::vector<GraphTimePolicy::Change> changes;
        std::vector<double> times;
        for (int i = 0; i < 8 && changes.empty(); ++i) {
            const QImage image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
            ran += image.pixel(inside) == qRgb(0, 255, 0) ? 1 : 0;
            times.push_back(renderer->completedGpuSeconds());
            changes = renderer->takeGraphTimeChanges();
        }
        EXPECT_EQ(changes, (std::vector<GraphTimePolicy::Change>{{33, suspension == GraphTimePolicy::StrikeCount}}));
        EXPECT_TRUE(renderer->graphStopped(33));
        // The frames in flight ran it, and the frame that saw the first one
        // showed the input.
        EXPECT_EQ(ran, inFlight);
        EXPECT_GT(times.back(), 0.1);
        // The time of the other frames in flight comes, and counts for
        // nothing. Then the frames are fast.
        for (int i = 0; i < inFlight + 3; ++i) {
            EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, plain.pixel(inside));
            times.push_back(renderer->completedGpuSeconds());
            if (i >= inFlight - 1) {
                EXPECT_LT(times.back(), 0.02);
            }
        }
        EXPECT_TRUE(renderer->takeGraphTimeChanges().empty());
        std::printf("suspension %d after %d frames that ran the graph, GPU times:", suspension, ran);
        for (const double time : times)
            std::printf(" %.5f", time);
        std::printf("\n");
        if (suspension < GraphTimePolicy::StrikeCount) {
            // The state stays: the readback of the steps that ran is there.
            const std::map<QString, QByteArray> readbacks = renderer->graphReadbacks(33);
            ASSERT_TRUE(readbacks.contains(QStringLiteral("sink")));
            EXPECT_GT(wordsOf(readbacks.at(QStringLiteral("sink"))).at(0), 0u);
            renderer->resumeGraph(33);
            EXPECT_FALSE(renderer->graphStopped(33));
        }
    }
    // It ended: its state is gone, and it does not resume.
    EXPECT_TRUE(renderer->graphReadbacks(33).empty());
    renderer->resumeGraph(33);
    EXPECT_PIXEL(renderer->renderToImage(size, {pane}, {}, 0xff000000u), inside, plain.pixel(inside));
    EXPECT_TRUE(renderer->takeGraphTimeChanges().empty());
    renderer->setPaneChains(1, {});
    renderer->endGraph(33);
    EXPECT_FALSE(renderer->graphStopped(33));
}

// The mean of section 9.3: a graph that keeps the window's frames over the
// budget for one second, after a second below it, is suspended then. The
// budget is half way between the frames with the graph and without it on
// this GPU, so the test does not depend on the speed of the GPU.
TEST_F(Render, AGraphOverTheBudgetIsSuspendedAfterOneSecond)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    renderer->setGpuTimingEnabled(true);
    // The first frame of a renderer has no time yet.
    for (int i = 0; i < 3; ++i)
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    if (renderer->completedGpuSeconds() <= 0)
        GTEST_SKIP() << "the device gives no GPU time";
    const TimeLimitsGuard restore;
    const auto frames = [&](double seconds, std::vector<double>* times = nullptr) {
        double sum = 0;
        int count = 0;
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < seconds) {
            renderer->renderToImage(size, {pane}, {}, 0xff000000u);
            sum += renderer->completedGpuSeconds();
            ++count;
            if (times)
                times->push_back(renderer->completedGpuSeconds());
            if (!renderer->takeGraphTimeChanges().empty())
                break;
        }
        return count > 0 ? sum / count : 0.0;
    };
    // The GPU time of a frame with the graph, with no limit that applies.
    s_device->setGraphTimeLimits({.frameSeconds = 10, .budgetSeconds = 10});
    PaneShaderChains chains;
    chains.pane = {guardedGraph(spinGraph(1), 34, 128)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    renderer->renderToImage(size, {pane}, {}, 0xff000000u); // makes the pipelines
    const double withGraph = frames(0.3);
    renderer->setPaneChains(1, {});
    renderer->endGraph(34);
    // One second and more below the budget before the graph starts.
    const double without = frames(1.2);
    ASSERT_GT(withGraph, 4 * without) << "the graph is too light on this GPU";
    const double budget = (withGraph + without) / 2;
    s_device->setGraphTimeLimits({.frameSeconds = 10, .budgetSeconds = budget});
    chains.pane = {guardedGraph(spinGraph(1), 35, 128)};
    renderer->setPaneChains(1, chains);
    const auto start = std::chrono::steady_clock::now();
    std::vector<double> times;
    frames(3, &times);
    const double after = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    EXPECT_TRUE(renderer->graphStopped(35));
    EXPECT_GE(after, GraphTimePolicy::MeanSeconds);
    EXPECT_LT(after, GraphTimePolicy::MeanSeconds + 0.5);
    std::printf(
        "frames of %.5f s with the graph and %.5f s without it, a budget of %.5f s: suspended after %.3f s "
        "and %zu frames\n",
        withGraph, without, budget, after, times.size());
    // The window's frames are below the budget again.
    EXPECT_LT(frames(0.3), budget);
    renderer->setPaneChains(1, {});
    renderer->endGraph(35);
}

TEST_F(Render, AGraphCompilesOnTheWorkerWithNoStallOfTheFrames)
{
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    for (int i = 0; i < 3; ++i)
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    // The compile waits at a gate that the test holds, so the frames below
    // run while it is in flight. The time of a frame is not measured: on a
    // busy machine it measures the scheduler, not a wait of the frames.
    struct Gate
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool open = false;
        bool entered = false;
        bool left = false;
        std::thread::id thread;
    } gate;
    const auto inside = [&gate] {
        std::lock_guard lock(gate.mutex);
        return gate.entered && !gate.left;
    };
    QObject context;
    GraphCompiler compiler(
        &context,
        [&gate, frames = std::this_thread::get_id()](const GraphSpec& spec, std::uint64_t graph, QString* error) {
            {
                std::unique_lock lock(gate.mutex);
                gate.thread = std::this_thread::get_id();
                gate.entered = true;
                gate.changed.notify_all();
                // On the thread of the frames, no frame could open the gate.
                if (gate.thread != frames)
                    gate.changed.wait(lock, [&gate] {
                        return gate.open;
                    });
            }
            auto program = ShaderProgram::compileGraph(spec, graph, error);
            std::lock_guard lock(gate.mutex);
            gate.left = true;
            return program;
        });
    // The time limit counts the time at the gate too: on a busy machine the
    // frames below can take longer than the default limit.
    compiler.setTimeLimit(std::chrono::hours(1));
    const auto openGate = [&gate] {
        {
            std::lock_guard lock(gate.mutex);
            gate.open = true;
        }
        gate.changed.notify_all();
    };
    // Before the compiler waits for its worker, also when an assertion ends the test.
    const auto opener = qScopeGuard(openGate);
    GraphSpec spec;
    spec.id = QStringLiteral("green");
    spec.passes.push_back(graphPassOf("show", "out", "vec4 pTerminal(vec2 uv){ return vec4(0.0, 1.0, 0.0, 1.0); }"));
    std::optional<GraphCompileResult> result;
    compiler.submit(QStringLiteral("script"), 1, spec, [&](GraphCompileResult done) {
        result = std::move(done);
    });
    {
        std::unique_lock lock(gate.mutex);
        gate.changed.wait(lock, [&gate] {
            return gate.entered;
        });
        EXPECT_NE(gate.thread, std::this_thread::get_id()) << "the graph compiled on the thread of the frames";
    }
    // The frames go on while the compile is in flight.
    for (int i = 0; i < 5; ++i) {
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
        QCoreApplication::processEvents();
        EXPECT_TRUE(inside()) << "frame " << i << " came after the compile";
    }
    EXPECT_FALSE(result) << "the result came before the compile ended";
    openGate();
    while (!result) {
        renderer->renderToImage(size, {pane}, {}, 0xff000000u);
        QCoreApplication::processEvents();
    }
    // The result is a program for the GUI thread's chains.
    ASSERT_EQ(result->status, GraphCompileResult::Status::Compiled) << result->error.toStdString();
    PaneShaderChains chains;
    chains.pane = {result->program};
    renderer->setPaneChains(1, chains);
    const QImage image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, cellCenter(2, 2), qRgb(0, 255, 0));
    renderer->setPaneChains(1, {});
    renderer->endGraph(1);
}

namespace {

/// A graph whose mesh pass "draw" takes the corners of its triangles from
/// the buffer "points", with 4 samples, into "scene". Its fragment stage
/// paints red, and the last pass shows the scene over the terminal.
ShaderProgramPtr meshGraph(std::uint64_t id)
{
    GraphSpec spec;
    spec.id = QStringLiteral("mesh");
    GraphBuffer points;
    points.bytes = 96;
    points.layout = "vec4 point[6];";
    spec.buffers[QStringLiteral("points")] = points;
    GraphTarget scene;
    scene.samples = 4;
    scene.format = GraphFormat::Rgba8;
    spec.targets[QStringLiteral("scene")] = scene;
    GraphPass draw = graphPassOf("draw", "scene", "vec4 pTerminal(vec2 uv){return vec4(1,0,0,1);}");
    draw.kind = GraphPass::Kind::Mesh;
    draw.vertex = "vec4 pMesh(){return points.point[gl_VertexIndex];}";
    draw.vertexCount = 6;
    draw.reads = {QStringLiteral("points")};
    spec.passes.push_back(draw);
    spec.passes.push_back(
        graphPassOf("show", "out",
                    "vec4 pTerminal(vec2 uv){vec4 s=texture(in_scene,uv);"
                    "return mix(texture(in_text,uv),s,s.a);}",
                    {{QStringLiteral("scene"), graphTarget("scene")}, {QStringLiteral("text"), GraphInput{}}}));
    QString error;
    auto program = ShaderProgram::compileGraph(spec, id, &error);
    EXPECT_TRUE(program) << error.toStdString();
    return program ? program->instance(QStringLiteral("graph-%1").arg(id)) : nullptr;
}

/// The clip corners of two triangles over the left half (x from -1 to
/// @p right), as vec4 values.
QByteArray leftCorners(float right)
{
    return bytesOf<float>({-1,    -1, 0, 1, right, -1, 0, 1, -1, 1, 0, 1, //
                           right, -1, 0, 1, right, 1,  0, 1, -1, 1, 0, 1});
}

} // namespace

TEST_F(Render, AGraphMeshPassTakesItsVerticesFromABuffer)
{
    const QImage plain = render("\x1b[?25l\x1b]11;rgb:00/00/80\x1b\\");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    PaneShaderChains chains;
    chains.pane = {meshGraph(23)};
    ASSERT_TRUE(chains.pane.front());
    renderer->setPaneChains(1, chains);
    const QPoint left = cellCenter(2, 2), right = cellCenter(Cols - 2, 2);
    // The buffer starts as zeros: each triangle has no area.
    QImage image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, left, plain.pixel(left));
    EXPECT_PIXEL(image, right, plain.pixel(right));
    // The vertex stage reads the corners that a write puts in the buffer.
    renderer->writeGraphBuffers(23, {graphWrite("points", 0, leftCorners(0))});
    image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, left, qRgb(255, 0, 0));
    EXPECT_PIXEL(image, right, plain.pixel(right));
    // The mesh draws again in each step: corners that move move the triangles.
    renderer->writeGraphBuffers(23, {graphWrite("points", 0, leftCorners(1))});
    image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, left, qRgb(255, 0, 0));
    EXPECT_PIXEL(image, right, qRgb(255, 0, 0));
    renderer->setPaneChains(1, {});
    renderer->endGraph(23);
}

TEST_F(Render, MultisampledMeshWithAuxTargetResolvesAcrossFramesAndResize)
{
    if (!s_device->rhi()->supportedSampleCounts().contains(4))
        GTEST_SKIP() << "no 4x multisampling";
    GraphSpec spec;
    spec.id = QStringLiteral("mesh-msaa-aux");
    GraphTarget scene;
    scene.samples = 4;
    scene.format = GraphFormat::Rgba16f;
    scene.feedback = true;
    spec.targets[QStringLiteral("scene")] = scene;
    GraphTarget depth;
    depth.samples = 4;
    depth.format = GraphFormat::R32f;
    spec.targets[QStringLiteral("depth")] = depth;
    GraphPass draw =
        graphPassOf("draw", "scene", "vec4 pTerminal(vec2 uv){depthBuffer=vec4(0.5,0,0,1);return vec4(1,0,0,1);}");
    draw.kind = GraphPass::Kind::Mesh;
    draw.auxOutput = QStringLiteral("depth");
    draw.vertex = R"(vec4 pMesh(){
        vec2 points[3]=vec2[3](vec2(-0.8,-0.7),vec2(0.7,-0.6),vec2(-0.45,0.8));
        return vec4(points[gl_VertexIndex],0.5,1);
    })";
    draw.vertexCount = 3;
    spec.passes.push_back(draw);
    spec.passes.push_back(graphPassOf(
        "show", "out",
        "vec4 pTerminal(vec2 uv){"
        "vec4 s=texelFetch(in_scene,ivec2(gl_FragCoord.xy),0);"
        "float d=texelFetch(in_depth,ivec2(gl_FragCoord.xy),0).r;"
        "return vec4(s.r,d,0,1);}",
        {{QStringLiteral("scene"), graphTarget("scene")}, {QStringLiteral("depth"), graphTarget("depth")}}));
    QString error;
    const auto compiled = ShaderProgram::compileGraph(spec, 25, &error);
    ASSERT_TRUE(compiled) << error.toStdString();
    ShaderChains chains;
    chains.window = {compiled->instance(QStringLiteral("graph-25"))};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);

    auto checkSize = [&](QSize size, int frames) {
        WindowRenderer::Pane pane{&snapshot, {}};
        pane.params.rect = QRect(QPoint(0, 0), size);
        pane.params.focused = true;
        QImage image;
        for (int f = 0; f < frames; ++f) {
            renderer->setClockOverride(float(f + 1));
            image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
        }
        int partialRed = 0;
        int partialDepth = 0;
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x) {
                const QRgb px = image.pixel(x, y);
                if (qRed(px) > 20 && qRed(px) < 235)
                    ++partialRed;
                if (qGreen(px) > 10 && qGreen(px) < 115)
                    ++partialDepth;
            }
        EXPECT_GT(partialRed, 10);
        EXPECT_GT(partialDepth, 10);
        // Triangle interior near (-0.2, 0.0): full red and 0.5 depth (~128 green).
        const QPoint inside(size.width() * 2 / 5, size.height() / 2);
        EXPECT_PIXEL_NEAR(image, inside, qRgb(255, 128, 0), 10);
    };
    checkSize(QSize(Cols * cw, Rows * ch), 4);
    checkSize(QSize(Cols * cw + 32, Rows * ch + 16), 2);
}

TEST_F(Render, VertexSampledTextureAndFragmentSampledTextureCoexistAcrossFrames)
{
    if (!s_device->rhi()->supportedSampleCounts().contains(4))
        GTEST_SKIP() << "no 4x multisampling";
    // Pass 1 writes a feedback texture. Pass 2 (mesh) samples it only in the
    // vertex stage. Pass 3 samples both pass 1 and pass 2 only in the fragment stage.
    GraphSpec spec;
    spec.id = QStringLiteral("vert-and-frag-samplers");
    GraphTarget heat;
    heat.feedback = true;
    heat.format = GraphFormat::Rgba16f;
    spec.targets[QStringLiteral("heat")] = heat;
    GraphTarget scene;
    scene.samples = 4;
    scene.format = GraphFormat::Rgba16f;
    spec.targets[QStringLiteral("scene")] = scene;
    spec.passes.push_back(
        graphPassOf("heat", "heat", "vec4 pTerminal(vec2 uv){return vec4(min(texture(in_prev,uv).r+0.25,1.0),0,0,1);}",
                    {{QStringLiteral("prev"), graphTarget("heat", true)}}));
    GraphPass mesh =
        graphPassOf("mesh", "scene", "layout(location=0) in float v; vec4 pTerminal(vec2 uv){return vec4(v,0,0,1);}",
                    {{QStringLiteral("heat"), graphTarget("heat")}});
    mesh.kind = GraphPass::Kind::Mesh;
    mesh.vertex = R"(
        #include <terminal_multipass.glsl>
        layout(location=0) out float v;
        vec4 pMesh(){
            v = textureLod(in_heat, vec2(0.5), 0.0).r;
            vec2 p[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
            return vec4(p[gl_VertexIndex], 0.5, 1.0);
        })";
    mesh.vertexCount = 3;
    spec.passes.push_back(mesh);
    spec.passes.push_back(graphPassOf(
        "show", "out", "vec4 pTerminal(vec2 uv){return vec4(texture(in_scene,uv).r, texture(in_heat,uv).r, 0.0, 1.0);}",
        {{QStringLiteral("heat"), graphTarget("heat")}, {QStringLiteral("scene"), graphTarget("scene")}}));
    QString error;
    const auto compiled = ShaderProgram::compileGraph(spec, 26, &error);
    ASSERT_TRUE(compiled) << error.toStdString();
    ShaderChains chains;
    chains.window = {compiled->instance(QStringLiteral("graph-26"))};
    renderer->setShaderChains(chains);
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    QImage image;
    for (int f = 1; f <= 4; ++f) {
        renderer->setClockOverride(float(f));
        image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    }
    EXPECT_PIXEL_NEAR(image, cellCenter(10, 2), qRgb(255, 255, 0), 10);
}

TEST_F(Render, AWindowBackgroundGraphStepsOneTimeInAFrameOverTwoPanesAndKeepsItsHistoryThroughASplit)
{
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    PaneSnapshot otherSnapshot = snapshot;
    // The count steps in a target of the graph. The last pass shows it in
    // red, and in green the x of the pixel in the window.
    GraphSpec spec;
    spec.id = QStringLiteral("background");
    spec.windowBackground = true;
    GraphTarget count;
    count.feedback = true;
    count.nearest = true;
    count.size = QSize(16, 16);
    spec.targets[QStringLiteral("count")] = count;
    spec.passes.push_back(graphPassOf("step", "count",
                                      "vec4 pTerminal(vec2 uv){return vec4(texture(in_last,uv).r+0.05,0,0,1);}",
                                      {{QStringLiteral("last"), graphTarget("count", true)}}));
    spec.passes.push_back(graphPassOf("show", "out",
                                      "vec4 pTerminal(vec2 uv){return vec4(texture(in_count,uv).r,uv.x,0,1);}",
                                      {{QStringLiteral("count"), graphTarget("count")}}));
    QString error;
    const auto compiled = ShaderProgram::compileGraph(spec, 24, &error);
    ASSERT_TRUE(compiled) << error.toStdString();
    const ShaderProgramPtr program = compiled->instance(QStringLiteral("graph-24"));
    ASSERT_TRUE(program->windowBackground());
    ShaderChains chains;
    chains.background = {program};
    renderer->setShaderChains(chains);
    const QSize size(320, 240);
    WindowRenderer::Pane first{&snapshot, {}}, second{&otherSnapshot, {}};
    first.params.id = 1;
    second.params.id = 2;
    first.params.rect = QRect(QPoint(), size);
    first.params.focused = true;
    auto draw = [&](const std::vector<WindowRenderer::Pane>& panes, int frame) {
        renderer->setClockOverride(float(frame + 1));
        return renderer->renderToImage(size, panes, {}, 0xff000000u);
    };
    const auto shown = [](int steps, int x) {
        return qRgb(qRound(steps * 0.05 * 255), qRound((x + 0.5) / 320.0 * 255), 0);
    };
    EXPECT_PIXEL_NEAR(draw({first}, 0), QPoint(20, 20), shown(1, 20), 3);
    for (int frame = 1; frame <= 6; ++frame) {
        SCOPED_TRACE(testing::Message() << "frame " << frame);
        // A split that moves: two panes in each frame, one step.
        const int divider = 100 + frame * 10;
        first.params.rect = QRect(0, 0, divider, 240);
        second.params.rect = QRect(divider + 2, 0, 318 - divider, 240);
        const QImage image = draw({first, second}, frame);
        // Both panes show one canvas, in window coordinates.
        EXPECT_PIXEL_NEAR(image, QPoint(20, 20), shown(frame + 1, 20), 3);
        EXPECT_PIXEL_NEAR(image, QPoint(300, 20), shown(frame + 1, 300), 3);
        EXPECT_PIXEL(image, QPoint(divider, 20), qRgb(0, 0, 0));
    }
    // The first pane closes: the history stays with the window.
    second.params.rect = QRect(QPoint(), size);
    second.params.focused = true;
    EXPECT_PIXEL_NEAR(draw({second}, 7), QPoint(200, 20), shown(8, 200), 3);
    EXPECT_TRUE(renderer->takeGraphResets().empty());
    renderer->setShaderChains({});
    renderer->endGraph(24);
}

namespace {

/// A script graph whose pass "step" adds 0.05 to the red of a 16x16
/// feedback target in each step. Its last pass shows @p show, which reads
/// the count as in_count and the chain input as in_text.
ShaderProgramPtr countingGraph(std::uint64_t id, bool windowBackground, const char* show)
{
    GraphSpec spec;
    spec.id = QStringLiteral("count-%1").arg(id);
    spec.windowBackground = windowBackground;
    GraphTarget count;
    count.feedback = true;
    count.nearest = true;
    count.size = QSize(16, 16);
    spec.targets[QStringLiteral("count")] = count;
    spec.passes.push_back(graphPassOf("step", "count",
                                      "vec4 pTerminal(vec2 uv){return vec4(texture(in_last,uv).r+0.05,0,0,1);}",
                                      {{QStringLiteral("last"), graphTarget("count", true)}}));
    spec.passes.push_back(
        graphPassOf("show", "out", show,
                    {{QStringLiteral("count"), graphTarget("count")}, {QStringLiteral("text"), GraphInput{}}}));
    QString error;
    const auto compiled = ShaderProgram::compileGraph(spec, id, &error);
    EXPECT_TRUE(compiled) << error.toStdString();
    return compiled ? compiled->instance(QStringLiteral("graph-%1").arg(id)) : nullptr;
}

} // namespace

TEST_F(Render, AScriptWindowGraphRunsAfterTheWindowChainAndKeepsItsStateThroughAConfigurationRebuild)
{
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const QSize size(320, 240);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(), size);
    pane.params.focused = true;
    auto draw = [&](int frame) {
        renderer->setClockOverride(float(frame + 1));
        return renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    };
    const auto shown = [](int steps) {
        return qRgb(qRound(steps * 0.05 * 255), 0, 255);
    };
    // What the window shows with no chain and no graph.
    const QImage plain = draw(0);
    // The configured window chain paints the window blue. The window graph of
    // a script comes after it: it keeps the blue of its input and adds its count.
    ShaderChains chains;
    chains.window = {countingGraph(30, false, "vec4 pTerminal(vec2 uv){return vec4(0,0,1,1);}")};
    renderer->setShaderChains(chains);
    WindowGraphs graphs;
    graphs.window = {countingGraph(
        31, false, "vec4 pTerminal(vec2 uv){return vec4(texture(in_count,uv).r,0,texture(in_text,uv).b,1);}")};
    ASSERT_TRUE(graphs.window.front());
    renderer->setWindowGraphs(graphs);
    for (int frame = 0; frame < 3; ++frame) {
        SCOPED_TRACE(testing::Message() << "frame " << frame);
        EXPECT_PIXEL_NEAR(draw(frame), QPoint(100, 100), shown(frame + 1), 3);
    }
    // A configuration rebuild gives the window new chains: the window graph
    // stays, with its state.
    renderer->setShaderChains(chains);
    EXPECT_PIXEL_NEAR(draw(3), QPoint(100, 100), shown(4), 3);
    // With no configured window chain, it runs alone over the window.
    renderer->setShaderChains({});
    EXPECT_NEAR(qRed(draw(4).pixel(QPoint(100, 100))), qRound(5 * 0.05 * 255), 3);
    // Gone from the list, it draws nothing. Its state stays until it ends.
    renderer->setWindowGraphs({});
    EXPECT_PIXEL(draw(5), QPoint(100, 100), plain.pixel(QPoint(100, 100)));
    EXPECT_TRUE(renderer->takeGraphResets().empty());
    renderer->endGraph(30);
    renderer->endGraph(31);
}

TEST_F(Render, AScriptWindowBackgroundStepsWithNoVisiblePaneAndKeepsItsHistory)
{
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    WindowGraphs graphs;
    graphs.background = {
        countingGraph(32, true, "vec4 pTerminal(vec2 uv){return vec4(texture(in_count,uv).r,0,0,1);}")};
    ASSERT_TRUE(graphs.background.front());
    ASSERT_TRUE(graphs.background.front()->windowBackground());
    renderer->setWindowGraphs(graphs);
    const QSize size(320, 240);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(), size);
    pane.params.focused = true;
    auto draw = [&](const std::vector<WindowRenderer::Pane>& panes, int frame) {
        renderer->setClockOverride(float(frame + 1));
        return renderer->renderToImage(size, panes, {}, 0xff000000u);
    };
    const auto steps = [](int count) {
        return qRgb(qRound(count * 0.05 * 255), 0, 0);
    };
    // With no configured background chain, the window background of the
    // script makes the window draw its layers.
    EXPECT_PIXEL_NEAR(draw({pane}, 0), QPoint(100, 100), steps(1), 3);
    // No pane shows: its passes before the last still step in each frame.
    for (int frame = 1; frame <= 3; ++frame)
        draw({}, frame);
    EXPECT_PIXEL_NEAR(draw({pane}, 4), QPoint(100, 100), steps(5), 3);
    EXPECT_TRUE(renderer->takeGraphResets().empty());
    renderer->setWindowGraphs({});
    renderer->endGraph(32);
}

TEST_F(Render, AWindowBackgroundGraphStepsOneTimeInAFrameDuringAnOverlayFade)
{
    // The pane under the overlay draws first and reads the graph as the last
    // frame left it. The overlay steps it.
    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    const PaneSnapshot copy = snapshot;
    GraphSpec spec;
    spec.id = QStringLiteral("fading-background");
    spec.windowBackground = true;
    GraphTarget count;
    count.feedback = true;
    count.nearest = true;
    count.size = QSize(16, 16);
    spec.targets[QStringLiteral("count")] = count;
    spec.passes.push_back(graphPassOf("step", "count",
                                      "vec4 pTerminal(vec2 uv){return vec4(texture(in_last,uv).r+0.05,0,0,1);}",
                                      {{QStringLiteral("last"), graphTarget("count", true)}}));
    spec.passes.push_back(graphPassOf("show", "out", "vec4 pTerminal(vec2 uv){return texture(in_count,uv);}",
                                      {{QStringLiteral("count"), graphTarget("count")}}));
    QString error;
    const auto compiled = ShaderProgram::compileGraph(spec, 25, &error);
    ASSERT_TRUE(compiled) << error.toStdString();
    const ShaderProgramPtr fade = overlayFade();
    ASSERT_TRUE(fade);
    ShaderChains chains;
    chains.background = {compiled->instance(QStringLiteral("graph-25"))};
    chains.overlayTransition = {fade};
    renderer->setShaderChains(chains);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane;
    pane.snapshot = &snapshot;
    pane.params.id = 1;
    pane.params.rect = QRect(QPoint(0, 0), size);
    pane.params.focused = true;
    auto draw = [&](std::optional<float> progress, int frame) {
        renderer->setClockOverride(float(frame + 1));
        WindowRenderer::Pane drawn = pane;
        if (progress)
            drawn.overlay = overlayOf(&copy, *progress);
        return renderer->renderToImage(size, {drawn}, {}, 0xff000000u);
    };
    const auto steps = [](double count) {
        return qRgb(qRound(count * 0.05 * 255), 0, 0);
    };
    EXPECT_PIXEL_NEAR(draw(std::nullopt, 0), cellCenter(2, 2), steps(1), 3);
    for (int frame = 1; frame <= 3; ++frame) {
        SCOPED_TRACE(testing::Message() << "frame " << frame);
        // The pane under the overlay shows the last frame's step, the overlay this one's.
        EXPECT_PIXEL_NEAR(draw(0.5f, frame), cellCenter(2, 2), steps(frame + 0.5), 3);
    }
    EXPECT_PIXEL_NEAR(draw(std::nullopt, 4), cellCenter(2, 2), steps(5), 3);
    renderer->setShaderChains({});
    renderer->endGraph(25);
}

namespace {
/// A pass that paints @p seed (a GLSL expression in [0, 1)) in three channels
/// of growing precision: two different seeds give the same pixel with a chance
/// of about 2^-24, and one seed always gives the same pixel.
ShaderProgramPtr seedShader(const char* id, const char* seed)
{
    const QByteArray body =
        QByteArray("float s = ") + seed + ";\n    fragColor = vec4(s, fract(s * 255.0), fract(s * 65025.0), 1.0);";
    return layerShader(id, body.constData());
}
} // namespace

TEST_F(Render, EachCursorMoveHasANewSeedThatHoldsUntilTheNextMove)
{
    const ShaderProgramPtr program = seedShader("cursor-seed", "cursorSeed()");
    ASSERT_TRUE(compiledShader(program));
    // cursorSeed() alone is not an age: it asks for no frames after an event.
    EXPECT_EQ(program->eventAges(), 0u);
    ShaderChains chains;
    chains.pane = {program};
    renderer->setShaderChains(chains);
    const QPoint at = cellCenter(10, 2);
    const QRgb never = render("\x1b[?25l").pixel(at);
    EXPECT_EQ(never, qRgb(0, 0, 0)); // a pane seen for the first time: no move yet
    const QRgb first = render("\x1b[3;5H").pixel(at);
    EXPECT_NE(first, never);
    // Frames of one move keep its seed, also frames with other output.
    EXPECT_EQ(draw().pixel(at), first);
    EXPECT_EQ(render("\x1b[?25h\x1b[?25l").pixel(at), first);
    // Each move is a new event: a new seed, also back to an earlier cell.
    const QRgb second = render("\x1b[1;1H").pixel(at);
    EXPECT_NE(second, first);
    EXPECT_NE(render("\x1b[3;5H").pixel(at), second);
}

TEST_F(Render, OneFocusChangeHasOneSeedInBothPanesAndEveryPass)
{
    // Two panes side by side. The focus moves between them: the pane that
    // takes it and the pane that gives it up see one change, one seed.
    OverlayTerminal right(Cols, Rows, cw, ch, "\x1b[?25l");
    render("\x1b[?25l");
    const QSize size(Cols * cw * 2, Rows * ch);
    WindowRenderer::Pane a{&snapshot, {}};
    a.params.rect = QRect(0, 0, Cols * cw, Rows * ch);
    WindowRenderer::Pane b{&right.snapshot, {}};
    b.params.rect = QRect(Cols * cw, 0, Cols * cw, Rows * ch);
    const QPoint inA(Cols * cw / 2, Rows * ch / 2), inB(Cols * cw * 3 / 2, Rows * ch / 2);
    const ShaderProgramPtr program = seedShader("focus-seed", "focusSeed()");
    ASSERT_TRUE(compiledShader(program));
    auto frame = [&](bool focusA, bool window = false) {
        ShaderChains chains;
        (window ? chains.window : chains.pane) = {program};
        renderer->setShaderChains(chains);
        a.params.focused = focusA;
        b.params.focused = !focusA;
        return renderer->renderToImage(size, {a, b}, {}, 0xff000000u);
    };
    QImage image = frame(true);
    EXPECT_EQ(image.pixel(inA), qRgb(0, 0, 0));
    EXPECT_EQ(image.pixel(inB), qRgb(0, 0, 0));
    image = frame(false);
    const QRgb moved = image.pixel(inA);
    EXPECT_NE(moved, qRgb(0, 0, 0));
    EXPECT_EQ(image.pixel(inB), moved);
    // The window pass takes the focused pane's inputs: the same seed.
    image = frame(false, true);
    EXPECT_EQ(image.pixel(inA), moved);
    EXPECT_EQ(image.pixel(inB), moved);
    // The next change is a new event.
    image = frame(true);
    EXPECT_NE(image.pixel(inA), moved);
    EXPECT_EQ(image.pixel(inB), image.pixel(inA));
}

TEST_F(Render, SignalSeedsReachTheirChannels)
{
    // The seed comes with the set (Pane::setSignals); the renderer passes it
    // on to its channel, and a channel never set reads 0.
    const ShaderProgramPtr program =
        layerShader("signal-seed", "fragColor = vec4(signalSeed(3), signalSeed(5), signalSeed(0), 1.0);");
    ASSERT_TRUE(compiledShader(program));
    ShaderChains chains;
    chains.pane = {program};
    renderer->setShaderChains(chains);
    render("\x1b[?25l");
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.params.signals[3] = {1.0f, std::chrono::steady_clock::now(), 0.25f};
    pane.params.signals[5] = {2.0f, std::chrono::steady_clock::now(), 0.75f};
    pane.params.signals[0].seed = 0.5f; // no set: no seed
    const QImage image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, cellCenter(10, 2), qRgb(64, 191, 0));
}

TEST_F(Render, PaneEffectSeedsReachTheCardsAndThePaneBlock)
{
    // Distinct values in each slot pin the offsets of the C++ mirrors against
    // terminal_panes.glsl: a slot that moved reads another slot's value.
    const ShaderProgramPtr program = panesShader("pane-seeds", R"(
    if (uv.x < 1.0 / 3.0) return vec4(paneOpenSeed(0), paneContextSeed(0), panePulseSeed(0), 1.0);
    if (uv.x < 2.0 / 3.0) return vec4(closingPaneSeed(), overviewSeed(), highlightSeed(), 1.0);
    return vec4(tabTransitionSeed(), 0.0, 0.0, 1.0);)");
    ASSERT_TRUE(compiledShader(program));
    ShaderChains chains;
    chains.paneEffects = {program};
    renderer->setShaderChains(chains);
    render("\x1b[?25l");
    const QSize size(Cols * cw * 3, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.params.openProgress = 0.5f;
    pane.params.openSeed = 0.25f;
    pane.params.contextSeed = 0.5f;
    pane.params.pulseSeed = 0.75f;
    WindowRenderer::Pane ghost = pane;
    ghost.params.rect = QRect(0, 0, cw, ch);
    WindowRenderer::PaneEffects effects;
    effects.active = effects.moving = true;
    effects.closing = ghost;
    effects.closingProgress = 0.5f;
    effects.closingSeed = 0.75f;
    renderer->setPaneEffects(effects);
    // A closed overview still gives the seeds of its last open and move.
    WindowRenderer::Overview overview = overviewAt(false, 0.0f, 0.0f, Clock::now(), Clock::now());
    overview.changeSeed = 0.25f;
    overview.moveSeed = 0.5f;
    renderer->setOverview(overview);
    ASSERT_FALSE(renderer->overviewShowing());
    const QPoint first(size.width() / 6, size.height() / 2), second(size.width() / 2, size.height() / 2),
        third(size.width() * 5 / 6, size.height() / 2);
    QImage image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, first, qRgb(64, 128, 191));
    EXPECT_PIXEL(image, second, qRgb(191, 64, 128));
    EXPECT_PIXEL(image, third, qRgb(0, 0, 0)); // no switch
    // The pane effects run under a tab switch, which gives its seed.
    WindowRenderer::TabTransition transition = switchFrom(0.5f, 1.0f, tabOf(1, {pane}));
    transition.seed = 0.5f;
    renderer->setTabTransition(transition);
    image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, third, qRgb(128, 0, 0));
    renderer->setTabTransition({});
    renderer->setPaneEffects({});
    renderer->setOverview({});
}

TEST_F(Render, AnOverlayTransitionReadsTheSeedOfItsFade)
{
    render("\x1b[?25l");
    OverlayTerminal overlay(Cols, Rows, cw, ch, "\x1b[?25l");
    const ShaderProgramPtr program =
        panesShader("overlay-seed", "return vec4(overlayTransitionSeed(), overlayTransitionProgress(), 0.0, 1.0);");
    ASSERT_TRUE(compiledShader(program));
    ShaderChains chains;
    chains.overlayTransition = {program};
    renderer->setShaderChains(chains);
    const QSize size(Cols * cw, Rows * ch);
    WindowRenderer::Pane pane{&snapshot, {}};
    pane.params.rect = QRect(QPoint(), size);
    pane.params.focused = true;
    pane.overlay = overlayOf(&overlay.snapshot, 0.5f);
    pane.overlay->seed = 0.75f;
    const QImage image = renderer->renderToImage(size, {pane}, {}, 0xff000000u);
    EXPECT_PIXEL(image, cellCenter(10, 2), qRgb(191, 128, 0));
}

TEST_F(Render, TabTransitionLeavingTabRunsLayerPanePushedAndWindowShaders)
{
    // The tab being left runs through the layer, pane, per-pane pushed and
    // multi-pass window chains without clobbering the current tab's output.
    const ShaderProgramPtr bg = layerShader("slice-bg", "fragColor = vec4(max(c.r, 0.25), c.gb, 1.0);");
    const ShaderProgramPtr paneRim =
        layerShader("slice-rim", "fragColor = vec4(c.r, max(c.g, signalValue(0)), c.b, 1.0);");
    const ShaderProgramPtr pushed = layerShader("slice-pushed", "fragColor = vec4(c.rg, max(c.b, 0.5), 1.0);");
    ASSERT_TRUE(compiledShader(bg));
    ASSERT_TRUE(compiledShader(paneRim));
    ASSERT_TRUE(compiledShader(pushed));

    PackSource winSrc;
    winSrc.id = QStringLiteral("slice-win-multipass");
    PackBuffer winBuf;
    winBuf.scale = 0.5f;
    winBuf.code =
        "#include <terminal_multipass.glsl>\n"
        "vec4 pTerminal(vec2 uv) { vec4 t = terminalTexel(uv); return vec4(min(t.r + 0.25, 1.0), t.gb, 1.0); }";
    winSrc.buffers = {winBuf};
    winSrc.code = "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv) { return texture(iChannel0, uv); }";
    QString error;
    const auto winPack = compilePack(winSrc, &error);
    ASSERT_TRUE(winPack) << error.toStdString();

    const ShaderProgramPtr transition = panesShader(
        "slice-transition", "return vec4(uv.x < 0.5 ? previousTabTexel(uv).rgb : terminalTexel(uv).rgb, 1.0);");
    ASSERT_TRUE(compiledShader(transition));

    ShaderChains chains;
    chains.background = {bg};
    chains.pane = {paneRim};
    chains.window = {winPack};
    chains.tabTransition = {transition};
    renderer->setShaderChains(chains);

    PaneShaderChains leavingPushed;
    leavingPushed.pane = {pushed};
    renderer->setPaneChains(77, leavingPushed);

    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    snapshot.defaultBg = 0xFF000000u;
    PaneSnapshot leftSnap = snapshot;

    const QSize size(Cols * cw * 2, Rows * ch);
    WindowRenderer::Pane current{&snapshot, {}};
    current.params.rect = QRect(QPoint(), size);
    current.params.focused = true;
    current.params.id = 88;
    WindowRenderer::Pane leaving = current;
    leaving.snapshot = &leftSnap;
    leaving.params.focused = false;
    leaving.params.id = 77;
    leaving.params.signals[0] = {0.75f, Clock::now(), 0.0f};

    renderer->setTabTransition(switchFrom(0.5f, 1.0f, tabOf(0, {leaving})));
    const QImage image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    const QPoint inLeft(size.width() / 4, size.height() / 2), inRight(size.width() * 3 / 4, size.height() / 2);
    // Leaving tab: 0.25 bg + 0.25 multipass window = 0.50 red, 0.75 signal green, 0.50 pushed blue.
    EXPECT_PIXEL(image, inLeft, qRgb(128, 191, 128));
    // Current tab: 0.25 bg + 0.25 multipass window = 0.50 red, 0 signal, 0 pushed.
    EXPECT_PIXEL(image, inRight, qRgb(128, 0, 0));

    renderer->setTabTransition({});
    renderer->setPaneChains(77, {});
}

TEST_F(Render, OverviewOtherTabsRunLayerPaneAndWindowShadersInAtlasAndFullImage)
{
    const ShaderProgramPtr bg = layerShader("ov-bg", "fragColor = vec4(max(c.r, 0.25), c.gb, 1.0);");
    const ShaderProgramPtr paneRim =
        layerShader("ov-rim", "fragColor = vec4(c.r, max(c.g, signalValue(0)), c.b, 1.0);");
    const ShaderProgramPtr win = layerShader("ov-win", "fragColor = vec4(c.rg, max(c.b, 0.25), 1.0);");
    const ShaderProgramPtr overviewShader = panesShader("ov-stripes", R"(
    int card = min(int(uv.x * float(paneCount())), paneCount() - 1);
    return vec4(paneTexel(card, vec2(0.5)).rgb, 1.0);)");
    ASSERT_TRUE(compiledShader(bg));
    ASSERT_TRUE(compiledShader(paneRim));
    ASSERT_TRUE(compiledShader(win));
    ASSERT_TRUE(compiledShader(overviewShader));

    ShaderChains chains;
    chains.background = {bg};
    chains.pane = {paneRim};
    chains.window = {win};
    chains.overview = {overviewShader};
    renderer->setShaderChains(chains);

    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    snapshot.defaultBg = 0xFF000000u;
    PaneSnapshot first = snapshot, second = snapshot, third = snapshot;

    const QSize size(Cols * cw * 3, Rows * ch);
    WindowRenderer::Pane current{&second, {}};
    current.params.rect = QRect(QPoint(), size);
    current.params.focused = true;
    current.params.signals[0] = {0.5f, Clock::now(), 0.0f};
    WindowRenderer::Pane before = current, after = current;
    before.snapshot = &first;
    before.params.focused = false;
    before.params.signals[0] = {0.25f, Clock::now(), 0.0f};
    after.snapshot = &third;
    after.params.focused = false;
    after.params.highlighted = true; // sharp full-resolution tab image
    after.params.signals[0] = {0.75f, Clock::now(), 0.0f};

    auto overview = overviewAt(true, 1.0f, 2.0f, Clock::now(), Clock::now());
    overview.currentTab = 1;
    overview.otherTabs = {tabOf(0, {before}), tabOf(2, {after})};
    renderer->setOverview(overview);

    const QImage image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    const int stripe = size.width() / 3, midY = size.height() / 2;
    EXPECT_PIXEL(image, QPoint(stripe / 2, midY), qRgb(64, 64, 64));
    EXPECT_PIXEL(image, QPoint(stripe * 3 / 2, midY), qRgb(64, 128, 64));
    EXPECT_PIXEL(image, QPoint(stripe * 5 / 2, midY), qRgb(64, 191, 64));

    renderer->setOverview({});
}

TEST_F(Render, ClosingPaneGhostRunsPaneAndWindowShaders)
{
    const ShaderProgramPtr paneRim =
        layerShader("ghost-rim", "fragColor = vec4(c.r, max(c.g, signalValue(0)), c.b, 1.0);");
    const ShaderProgramPtr win = layerShader("ghost-win", "fragColor = vec4(c.rg, max(c.b, 0.25), 1.0);");
    const ShaderProgramPtr effectsShader =
        panesShader("ghost-check", "return vec4(uv.x < 0.5 ? closingPaneTexel(uv).rgb : terminalTexel(uv).rgb, 1.0);");
    ASSERT_TRUE(compiledShader(paneRim));
    ASSERT_TRUE(compiledShader(win));
    ASSERT_TRUE(compiledShader(effectsShader));

    ShaderChains chains;
    chains.pane = {paneRim};
    chains.window = {win};
    chains.paneEffects = {effectsShader};
    renderer->setShaderChains(chains);

    terminal->feed("\x1b[?25l");
    snapshot.capture(*terminal);
    snapshot.defaultBg = 0xFF000000u;
    PaneSnapshot closedSnap = snapshot;

    const QSize size(Cols * cw * 2, Rows * ch);
    WindowRenderer::Pane open{&snapshot, {}};
    open.params.rect = QRect(QPoint(), size);
    open.params.focused = true;
    WindowRenderer::Pane ghost = open;
    ghost.snapshot = &closedSnap;
    ghost.params.focused = false;
    ghost.params.rect = QRect(QPoint(), QSize(size.width() / 2, size.height()));
    ghost.params.signals[0] = {0.75f, Clock::now(), 0.0f};

    renderer->setPaneEffects({true, true, ghost, 0.25f});
    const QImage image = renderer->renderToImage(size, {open}, {}, 0xff000000u);
    const QPoint inLeft(size.width() / 4, size.height() / 2), inRight(size.width() * 3 / 4, size.height() / 2);
    EXPECT_PIXEL(image, inLeft, qRgb(0, 191, 64));
    EXPECT_PIXEL(image, inRight, qRgb(0, 0, 64));

    renderer->setPaneEffects({});
}

TEST_F(Render, OffscreenTabSlicesDoNotCorruptCurrentTabTextHistory)
{
    // A text layer shader copies last frame's green text into red. Rendering an
    // offscreen tab slice in the same frame must not erase the current tab's
    // text history, and the offscreen tab must not sample the current tab's.
    const ShaderProgramPtr trail = layerShader(
        "slice-history",
        "vec4 prev = texture(uPreviousText, uv); fragColor = vec4(max(c.r, prev.g), c.g, c.b, max(c.a, prev.a));");
    const ShaderProgramPtr overviewShader =
        panesShader("hist-ov",
                    "vec2 cell = vec2(uv.x < 0.5 ? uv.x * 2.0 : (uv.x - 0.5) * 2.0, uv.y);"
                    "return vec4(paneTexel(uv.x < 0.5 ? 0 : 1, cell).rgb, 1.0);");
    ASSERT_TRUE(compiledShader(trail));
    ASSERT_TRUE(compiledShader(overviewShader));

    ShaderChains chains;
    chains.text = {trail};
    chains.overview = {overviewShader};
    renderer->setShaderChains(chains);

    const QSize size(Cols * cw, Rows * ch);
    // Frame 1: current tab draws a solid green block at cell (2, 2).
    terminal->feed("\x1b[?25l\x1b[3;3H\x1b[38;2;0;220;0m\xe2\x96\x88\x1b[0m");
    snapshot.capture(*terminal);
    snapshot.defaultBg = 0xFF000000u;
    WindowRenderer::Pane current{&snapshot, {}};
    current.params.rect = QRect(QPoint(), size);
    current.params.focused = true;
    renderer->setClockOverride(1.0);
    renderer->renderToImage(size, {current}, {}, 0xff000000u);

    // Frame 2: current tab clears its glyph while overview draws another blank tab.
    terminal->feed("\x1b[2J\x1b[H");
    snapshot.capture(*terminal);
    snapshot.defaultBg = 0xFF000000u;
    PaneSnapshot otherSnap = snapshot;
    WindowRenderer::Pane other = current;
    other.snapshot = &otherSnap;
    other.params.focused = false;
    other.params.highlighted = true;

    auto overview = overviewAt(true, 1.0f, 1.0f, Clock::now(), Clock::now());
    overview.currentTab = 0;
    overview.otherTabs = {tabOf(1, {other})};
    renderer->setOverview(overview);
    renderer->setClockOverride(2.0);
    const QImage image = renderer->renderToImage(size, {current}, {}, 0xff000000u);
    // Left half shows card 0 (current tab): its cell (2, 2) still carries red from Frame 1's green glyph.
    const QPoint c22 = cellCenter(2, 2);
    const QColor currentPixel(image.pixel(QPoint(c22.x() / 2, c22.y())));
    EXPECT_GT(currentPixel.red(), 150);
    // Right half shows card 1 (other tab): its cell (2, 2) must not inherit card 0's history.
    const QColor otherPixel(image.pixel(QPoint(size.width() / 2 + c22.x() / 2, c22.y())));
    EXPECT_LT(otherPixel.red(), 10);

    renderer->setOverview({});
}

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    // fontconfig reads the user's configuration (aliases, hinting, rejected
    // fonts) from XDG_CONFIG_HOME/fontconfig: an empty one keeps it out of
    // the pixels. The fonts stay: the system's and those in XDG_DATA_HOME.
    const QTemporaryDir config;
    if (config.isValid())
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
    Testing::selectPlatform();
    QGuiApplication app(argc, argv);
    Testing::Device made = Testing::makeDevice();
    s_device = std::move(made.device);
    s_noDevice = std::move(made.reason);
    s_noVulkan = made.skip;
    const int result = RUN_ALL_TESTS();
    s_device.reset();
    return result;
}
