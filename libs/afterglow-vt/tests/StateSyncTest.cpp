// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

// The codec of the mux: a replica fed only by StateWriter frames must equal
// the terminal that parsed the bytes.

#include "TestUtil.h"

#include <AfterglowProto/Base64.h>
#include <AfterglowProto/Placeholder.h>
#include <AfterglowVt/StateSync.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <tuple>

using namespace AfterglowVt;
using namespace AfterglowVt::Test;

namespace {

TerminalOptions withScrollback(std::size_t rows)
{
    TerminalOptions o;
    o.maxScrollback = rows;
    return o;
}

/// The first difference of two screens, or an empty string.
std::string differs(const Screen& a, const Screen& b, const char* which)
{
    const auto where = [which](std::string what) {
        return std::string(which) + ": " + what;
    };
    if (a.cols() != b.cols() || a.rows() != b.rows())
        return where("size");
    if (a.historySize() != b.historySize()) {
        return where("history " + std::to_string(a.historySize()) + " and " + std::to_string(b.historySize()));
    }
    if (a.rowsDropped() != b.rowsDropped())
        return where("stable ids");
    if (a.cursor.x != b.cursor.x || a.cursor.y != b.cursor.y || a.cursor.pendingWrap != b.cursor.pendingWrap) {
        return where("cursor");
    }
    for (std::size_t i = 0; i < a.totalRows(); ++i) {
        const Row& ra = a.absoluteRow(i);
        const Row& rb = b.absoluteRow(i);
        const std::string at = "row " + std::to_string(i);
        if (ra.wrapped != rb.wrapped || ra.promptStart != rb.promptStart || ra.lineSize != rb.lineSize)
            return where(at + " flags");
        // The replica keeps its plain history rows as text too (Row::text).
        // Other rows are rich text once a packer packed them, at its own
        // time on each side.
        if ((ra.hasText() && !ra.rich) != (rb.hasText() && !rb.rich))
            return where(at + " storage");
        const std::size_t cells = std::size_t(std::max(ra.size(), rb.size()));
        for (std::size_t x = 0; x < cells; ++x) {
            const Cell& ca = ra.at(int(x));
            const Cell& cb = rb.at(int(x));
            if (ca.codepoint() != cb.codepoint() || ca.width() != cb.width() || ca.hasGrapheme() != cb.hasGrapheme()
                || ca.isSpacerHead() != cb.isSpacerHead() || ca.isMulticell() != cb.isMulticell()
                || ca.multicellDx() != cb.multicellDx() || ca.multicellDy() != cb.multicellDy()) {
                return where(at + " cell " + std::to_string(x));
            }
            Style sa = a.styles().get(ca.styleId());
            Style sb = b.styles().get(cb.styleId());
            // Link indices differ between the two tables: their text counts.
            if (a.styles().linkUri(sa.link) != b.styles().linkUri(sb.link)
                || a.styles().linkId(sa.link) != b.styles().linkId(sb.link)) {
                return where(at + " link " + std::to_string(x) + " '" + std::string(a.styles().linkUri(sa.link))
                             + "' and '" + std::string(b.styles().linkUri(sb.link)) + "' (indices "
                             + std::to_string(sa.link) + " and " + std::to_string(sb.link) + ", style ids "
                             + std::to_string(ca.styleId()) + " and " + std::to_string(cb.styleId()) + ")");
            }
            sa.link = sb.link = 0;
            if (!(sa == sb))
                return where(at + " style " + std::to_string(x));
            if (a.graphemeExtra(ra, int(x)) != b.graphemeExtra(rb, int(x)))
                return where(at + " grapheme " + std::to_string(x));
            const MulticellParams* ma = a.multicellParams(ra, int(x));
            const MulticellParams* mb = b.multicellParams(rb, int(x));
            if (bool(ma) != bool(mb) || (ma && !(*ma == *mb)))
                return where(at + " multicell " + std::to_string(x));
        }
    }
    return {};
}

/// The first difference of the OSC 133 regions as each terminal reports them.
std::string regionsDiffer(const Terminal& a, const Terminal& b)
{
    const auto ra = a.semanticRegions();
    const auto rb = b.semanticRegions();
    if (ra.size() != rb.size())
        return "count " + std::to_string(ra.size()) + " and " + std::to_string(rb.size());
    for (std::size_t i = 0; i < ra.size(); ++i) {
        const SemanticRegion& x = ra[i];
        const SemanticRegion& y = rb[i];
        if (x.id != y.id || x.kind != y.kind || x.start.row != y.start.row || x.start.col != y.start.col
            || x.end.row != y.end.row || x.end.col != y.end.col || x.open != y.open || x.exitCode != y.exitCode
            || x.available != y.available || x.startTrimmed != y.startTrimmed) {
            return "region " + std::to_string(i);
        }
        if (a.semanticRegionText(x.id) != b.semanticRegionText(y.id))
            return "the text of region " + std::to_string(i);
    }
    return {};
}

/// The first difference of the program status records, or an empty string.
std::string statusDiffers(const Terminal& a, const Terminal& b)
{
    const auto& ra = a.programStatus().records();
    const auto& rb = b.programStatus().records();
    if (ra.size() != rb.size())
        return "status count";
    for (std::size_t i = 0; i < ra.size(); ++i) {
        const StatusRecord& x = ra[i];
        const StatusRecord& y = rb[i];
        if (x.id != y.id || x.state != y.state || x.kind != y.kind || x.progress != y.progress || x.app != y.app
            || x.title != y.title || x.msg != y.msg || x.serial != y.serial) {
            return "status record " + std::to_string(i);
        }
    }
    return {};
}

std::string differs(const Terminal& a, const Terminal& b)
{
    if (std::memcmp(&a.modes(), &b.modes(), sizeof(Modes)) != 0)
        return "modes";
    if (a.title() != b.title() || a.workingDirectory() != b.workingDirectory())
        return "text";
    if (a.cursorShape() != b.cursorShape())
        return "cursor shape";
    for (int i = 0; i < 256; ++i) {
        if (!(a.paletteColor(i) == b.paletteColor(i)))
            return "palette " + std::to_string(i);
    }
    if (!(a.defaultForeground() == b.defaultForeground()) || !(a.defaultBackground() == b.defaultBackground()))
        return "defaults";
    const auto same = [](const Rgb* x, const Rgb* y) {
        return bool(x) == bool(y) && (!x || *x == *y);
    };
    if (!same(a.cursorColor(), b.cursorColor()) || !same(a.cursorTextColor(), b.cursorTextColor())
        || !same(a.selectionForeground(), b.selectionForeground())
        || !same(a.selectionBackground(), b.selectionBackground()) || !same(a.visualBellColor(), b.visualBellColor())) {
        return "dynamic colors";
    }
    // An opacity goes in 65535ths, and a negative one (the window's) as -1.
    for (std::size_t i = 0; i < a.transparentColors().size(); ++i) {
        const auto& x = a.transparentColors()[i];
        const auto& y = b.transparentColors()[i];
        if (bool(x) != bool(y)
            || (x
                && (!(x->color == y->color) || (x->opacity < 0) != (y->opacity < 0)
                    || std::abs(x->opacity - y->opacity) > 1.0 / 65535))) {
            return "transparent color " + std::to_string(i + 1);
        }
    }
    if (std::string d = differs(a.primaryScreen(), b.primaryScreen(), "primary"); !d.empty())
        return d;
    if (a.modes().altScreen) {
        if (std::string d = differs(a.screen(), b.screen(), "alternate"); !d.empty())
            return d;
    }
    // What a frame carries besides the screens.
    if (std::string d = regionsDiffer(a, b); !d.empty())
        return "shell marks: " + d;
    if (a.atShellPrompt() != b.atShellPrompt() || a.hasCommandOutput() != b.hasCommandOutput()
        || a.promptRedrawPending() != b.promptRedrawPending() || a.shellState() != b.shellState()
        || a.lastExitCode() != b.lastExitCode() || a.lastPromptId() != b.lastPromptId()
        || a.shellInput() != b.shellInput()) {
        return "shell state";
    }
    // A click on the command line sends the same input from both: a few
    // cells, so that random runs stay fast.
    for (const auto& [x, y] :
         {std::pair{0, 0}, std::pair{a.cols() - 1, a.rows() - 1}, std::pair{a.cols() / 2, a.rows() / 2},
          std::pair{a.screen().cursor.x, a.screen().cursor.y}}) {
        if (a.promptClickInput(x, y) != b.promptClickInput(x, y))
            return "prompt click";
    }
    if (std::string d = statusDiffers(a, b); !d.empty())
        return d;
    if (!(a.contexts().stack() == b.contexts().stack()))
        return "contexts";
    if (a.extraCursors() != b.extraCursors() || !(a.extraCursorColor() == b.extraCursorColor())
        || !(a.extraCursorTextColor() == b.extraCursorTextColor())) {
        return "extra cursors";
    }
    return {};
}

/// @p v as a varint of the codec.
std::string varint(std::uint64_t v)
{
    std::string out;
    while (v >= 0x80) {
        out.push_back(char((v & 0x7f) | 0x80));
        v >>= 7;
    }
    out.push_back(char(v));
    return out;
}

/// A host that also hears of program status and region scrolls.
struct SyncHost : RecordingHost
{
    const Terminal* terminal = nullptr;
    /// The source's: where its scrolls wait for the next frame, as the
    /// daemon's pane keeps them.
    RegionScrolls* record = nullptr;
    /// What the host heard, with the screen that was active then.
    std::vector<std::pair<bool, RegionScroll>> scrolls;
    int statusChanges = 0;
    void programStatusChanged() override
    {
        ++statusChanges;
    }
    // An iTerm2 "animation": two 2x2 frames, red and green, of 30 and 40 ms.
    bool decodeImageFrames(std::string_view data, std::size_t maxBytes, std::vector<ImageFrame>& frames,
                           std::vector<std::uint32_t>& delays) override
    {
        if (data != "animation")
            return RecordingHost::decodeImageFrames(data, maxBytes, frames, delays);
        for (const std::uint8_t channel : {0, 1}) {
            ImageFrame f;
            f.width = f.height = 2;
            for (int i = 0; i < 4; ++i) {
                std::uint8_t px[4] = {0, 0, 0, 255};
                px[channel] = 255;
                f.rgba.insert(f.rgba.end(), px, px + 4);
            }
            frames.push_back(std::move(f));
        }
        delays = {30, 40};
        return true;
    }
    void regionScrolled(const RegionScroll& s) override
    {
        if (record)
            record->add(terminal->modes().altScreen, s);
        scrolls.emplace_back(terminal->modes().altScreen, s);
        // The screen that the host reads is the one that scrolled.
        activeMatches =
            activeMatches && (&terminal->screen() == &terminal->primaryScreen()) == !terminal->modes().altScreen;
    }
    bool activeMatches = true;
};

/// A terminal that parses, and a replica that only takes frames.
struct Pair
{
    SyncHost sourceHost;
    SyncHost replicaHost;
    Terminal source;
    Terminal replica;
    RegionScrolls scrolls;
    StateWriter writer;
    StateReader reader;
    std::size_t budget;
    int frames = 0;

    Pair(int cols, int rows, std::size_t scrollback, std::size_t budget = 1 << 20, std::size_t replicaScrollback = 0)
        : source(cols, rows, sourceHost, withScrollback(scrollback))
        // Another size: the first frame gives the replica the source's.
        , replica(20, 5, replicaHost, withScrollback(replicaScrollback ? replicaScrollback : scrollback))
        , budget(budget)
    {
        sourceHost.terminal = &source;
        sourceHost.record = &scrolls;
        replicaHost.terminal = &replica;
    }

    /// The writer's next frame, with the scrolls since the last one, as the
    /// daemon's pane makes it.
    std::string update()
    {
        std::string frame = writer.update(source, budget, &scrolls);
        scrolls.clear();
        return frame;
    }

    /// Frames until the writer has nothing left. False when the reader
    /// refused one: @p error says why.
    bool sync(std::string* error = nullptr)
    {
        for (int guard = 0; guard < 100000; ++guard) {
            const std::string frame = update();
            if (frame.empty() && !writer.pending())
                return true;
            ++frames;
            std::string why;
            if (!reader.apply(replica, frame, &why)) {
                if (error)
                    *error = why;
                return false;
            }
        }
        if (error)
            *error = "the writer never caught up";
        return false;
    }
};

/// A kitty graphics command (APC G).
std::string apc(std::string_view keys, std::string_view pixels = {})
{
    std::string s = "\x1b_G";
    s += keys;
    if (!pixels.empty()) {
        s += ';';
        s += AfterglowProto::base64Encode(pixels);
    }
    return s + "\x1b\\";
}

/// The RGBA pixels of a @p w by @p h image of one color.
std::string rgba(int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b)
{
    std::string px;
    for (int i = 0; i < w * h; ++i)
        px += {char(r), char(g), char(b), char(255)};
    return px;
}

/// A placeholder cell of image @p id (its low 8 bits in the 256-colour
/// foreground) at row @p row and column @p col of the image.
std::string placeholderCell(std::uint32_t id, int row, int col)
{
    const auto utf8 = [](char32_t cp) {
        std::string out;
        if (cp < 0x80) {
            out += char(cp);
        } else if (cp < 0x800) {
            out += char(0xC0 | (cp >> 6));
            out += char(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += char(0xE0 | (cp >> 12));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        } else {
            out += char(0xF0 | (cp >> 18));
            out += char(0x80 | ((cp >> 12) & 0x3F));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        }
        return out;
    };
    return "\x1b[38;5;" + std::to_string(id) + "m" + utf8(AfterglowProto::PlaceholderChar)
        + utf8(AfterglowProto::PlaceholderDiacritics[row]) + utf8(AfterglowProto::PlaceholderDiacritics[col])
        + "\x1b[39m";
}

/// The first difference of the images and placements of both screens, and
/// of what the active screens draw, each at its own cell size, placeholder
/// cells included.
std::string imagesDiffer(const Terminal& a, const Terminal& b)
{
    for (const bool alternate : {false, true}) {
        const std::string screen = alternate ? "alternate " : "primary ";
        const GraphicsStore& x = a.graphics(alternate);
        const GraphicsStore& y = b.graphics(alternate);
        if (x.images().size() != y.images().size()) {
            return screen + "image count " + std::to_string(x.images().size()) + " and "
                + std::to_string(y.images().size());
        }
        for (const auto& [id, image] : x.images()) {
            const auto other = y.images().find(id);
            if (other == y.images().end())
                return screen + "image " + std::to_string(id) + " is missing";
            const Image& o = other->second;
            if (image.number != o.number || image.isSixel != o.isSixel || image.anonymous != o.anonymous
                || image.transient != o.transient || image.width != o.width || image.height != o.height
                || image.gaps != o.gaps || image.order != o.order || image.sequence != o.sequence
                || image.frames.size() != o.frames.size() || image.animation != o.animation
                || image.maxLoops != o.maxLoops || image.loopsDone != o.loopsDone
                || image.currentFrame != o.currentFrame || image.stateCommands != o.stateCommands
                || image.frameCommands != o.frameCommands) {
                return screen + "image " + std::to_string(id) + " (anim " + std::to_string(int(image.animation)) + "/"
                    + std::to_string(int(o.animation)) + " frame " + std::to_string(image.currentFrame) + "/"
                    + std::to_string(o.currentFrame) + " cmds " + std::to_string(image.stateCommands) + "/"
                    + std::to_string(o.stateCommands) + " seq " + std::to_string(image.sequence) + "/"
                    + std::to_string(o.sequence) + " loops " + std::to_string(image.loopsDone) + "/"
                    + std::to_string(o.loopsDone) + ")";
            }
            for (std::size_t i = 0; i < image.frames.size(); ++i) {
                const ImageFrame& f = *image.frames[i];
                const ImageFrame& g = *o.frames[i];
                if (f.width != g.width || f.height != g.height || f.format != g.format || !(f.rgba == g.rgba)
                    || !(f.indices == g.indices)) {
                    return screen + "frame " + std::to_string(i) + " of image " + std::to_string(id);
                }
            }
        }
        if (x.placements().size() != y.placements().size())
            return screen + "placement count";
        for (std::size_t i = 0; i < x.placements().size(); ++i) {
            const Placement& p = x.placements()[i];
            const Placement& q = y.placements()[i];
            if (p.imageId != q.imageId || p.placementId != q.placementId || p.row != q.row || p.col != q.col
                || p.offsetX != q.offsetX || p.offsetY != q.offsetY || p.srcX != q.srcX || p.srcY != q.srcY
                || p.srcW != q.srcW || p.srcH != q.srcH || p.cols != q.cols || p.rows != q.rows || p.z != q.z
                || p.parentImage != q.parentImage || p.parentPlacement != q.parentPlacement
                || p.relativeX != q.relativeX || p.relativeY != q.relativeY || p.isVirtual != q.isVirtual
                || p.displayWidth != q.displayWidth || p.displayHeight != q.displayHeight) {
                return screen + "placement " + std::to_string(i);
            }
        }
    }
    // What each draws, at its own cell size: a cell size that did not come
    // draws elsewhere.
    if (a.cellWidth() != b.cellWidth() || a.cellHeight() != b.cellHeight())
        return "cell size";
    const int cw = a.cellWidth() > 0 ? a.cellWidth() : 10;
    const int ch = a.cellHeight() > 0 ? a.cellHeight() : 20;
    const auto va = a.graphics().visible(a.screen(), cw, ch);
    const auto vb = b.graphics().visible(b.screen(), cw, ch);
    if (va.size() != vb.size())
        return "visible count";
    for (std::size_t i = 0; i < va.size(); ++i) {
        if (va[i].imageId != vb[i].imageId || va[i].x != vb[i].x || va[i].y != vb[i].y || va[i].width != vb[i].width
            || va[i].height != vb[i].height || va[i].z != vb[i].z) {
            return "visible placement " + std::to_string(i);
        }
    }
    for (const auto& [id, image] : a.graphics().images()) {
        for (int row = 0; row < 2; ++row) {
            for (int col = 0; col < 2; ++col) {
                const auto sa = a.graphics().placeholderSlice(id, 0, row, col, 0, 0, cw, ch);
                const auto sb = b.graphics().placeholderSlice(id, 0, row, col, 0, 0, cw, ch);
                if (sa.has_value() != sb.has_value())
                    return "placeholder slice of image " + std::to_string(id);
                if (sa
                    && (sa->width != sb->width || sa->height != sb->height || sa->srcX != sb->srcX
                        || sa->srcY != sb->srcY || sa->srcW != sb->srcW || sa->srcH != sb->srcH
                        || !(sa->frame->rgba == sb->frame->rgba))) {
                    return "placeholder slice of image " + std::to_string(id);
                }
            }
        }
    }
    return {};
}

} // namespace

TEST(StateSync, TextStylesLinksAndText)
{
    Pair p(30, 6, 100);
    p.source.feed("plain \x1b[1;31mbold red\x1b[0m \x1b[38;2;10;20;30;48;5;200mrgb\x1b[0m\r\n");
    p.source.feed("wide \xe4\xb8\xad\xe6\x96\x87 and \xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9 family\r\n");
    p.source.feed("\x1b]8;id=x;https://example.com\x1b\\link\x1b]8;;\x1b\\ after\r\n");
    p.source.feed("\x1b[4:3;58:2::255:0:0mcurly\x1b[0m\x1b]2;the title\x1b\\\x1b]7;file:///tmp\x1b\\");
    p.source.feed("\x1b[5 q\x1b]4;3;rgb:12/34/56\x1b\\\x1b]12;rgb:aa/bb/cc\x1b\\");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(p.replica.title(), "the title");
}

TEST(StateSync, ViewOptionsLeaveTheReplicaAsItsWriter)
{
    Pair p(20, 4, 10);
    for (int i = 0; i < 12; ++i)
        p.source.feed("row " + std::to_string(i) + "\r\n");
    p.source.feed("\x1b[5 q\x1b]4;3;rgb:12/34/56\x1b\\\x1b]11;rgb:01/02/03\x1b\\\x1b]12;rgb:aa/bb/cc\x1b\\x");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_EQ(differs(p.source, p.replica), "");
    ASSERT_EQ(p.replica.primaryScreen().historySize(), 9u);
    ASSERT_EQ(p.replica.clusterWidth(U"\u03b1"), 1);
    // A reload of the window: other colours and cursor too, which stay the
    // writer's. The history that the replica keeps follows the window, as the
    // writer's daemon sends as much as the window keeps.
    TerminalOptions o = withScrollback(2);
    o.basePalette[3] = {1, 1, 1};
    o.defaultBackground = {9, 9, 9};
    o.cursorColor = Rgb{7, 7, 7};
    o.cursorShape = CursorShape::Underline;
    o.boldIsBright = true;
    o.minimumContrast = 4.5;
    o.wordBoundaries = U"-";
    o.bidi = BidiMode::Auto;
    o.ambiguousWide = true;
    const std::uint64_t before = p.replica.generation();
    p.replica.setViewOptions(o);
    p.writer.setReplicaHistory(2);
    EXPECT_GT(p.replica.generation(), before);
    // Everything but the history is the writer's: the oldest rows went.
    EXPECT_EQ(differs(p.source, p.replica), "primary: history 9 and 2");
    const Screen& replica = p.replica.primaryScreen();
    ASSERT_EQ(replica.historySize(), 2u);
    EXPECT_EQ(rowText(replica, replica.absoluteRow(0)), "row 7");
    EXPECT_EQ(rowText(replica, replica.absoluteRow(1)), "row 8");
    EXPECT_TRUE(p.replica.options().boldIsBright);
    EXPECT_DOUBLE_EQ(p.replica.options().minimumContrast, 4.5);
    EXPECT_TRUE(p.replica.options().wordBoundaries == U"-");
    EXPECT_EQ(p.replica.options().bidi, BidiMode::Auto);
    EXPECT_EQ(p.replica.options().maxScrollback, 2u);
    EXPECT_FALSE(p.replica.options().cursorColor.has_value());
    // What the input method measures follows the window, as the cells that
    // the daemon makes with the same settings do.
    EXPECT_EQ(p.replica.clusterWidth(U"\u03b1"), 2);
    // The same options again draw nothing new.
    const std::uint64_t applied = p.replica.generation();
    p.replica.setViewOptions(o);
    EXPECT_EQ(p.replica.generation(), applied);
    // Frames still apply over them, and the replica keeps the newest rows.
    p.source.feed("\x1b]4;3;rgb:65/43/21\x1b\\y\r\nmore\r\nlast");
    ASSERT_TRUE(p.sync(&error)) << error;
    const Screen& source = p.source.primaryScreen();
    ASSERT_EQ(replica.historySize(), 2u);
    EXPECT_EQ(rowText(replica, replica.absoluteRow(0)), rowText(source, source.absoluteRow(source.historySize() - 2)));
    EXPECT_EQ(rowText(replica, replica.absoluteRow(1)), rowText(source, source.absoluteRow(source.historySize() - 1)));
    EXPECT_EQ(differs(p.source.screen(), p.replica.screen(), "x").find("history"), 3u);
    EXPECT_EQ(p.replica.paletteColor(3), p.source.paletteColor(3));
}

// A window's lower image quota leaves the replica's images alone: they are
// the writer's, which places them again before its daemon has the quota.
TEST(StateSync, ALowerQuotaOfTheWindowKeepsTheWritersImages)
{
    Pair p(30, 8, 100);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=7,q=2", rgba(2, 2, 255, 0, 0)));
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=9,q=2", rgba(2, 2, 0, 0, 255)));
    p.source.feed(apc("a=d,d=i,i=9,q=2")); // its placement goes, its pixels stay
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_EQ(p.replica.graphics().images().size(), 2u);
    TerminalOptions o = p.replica.options();
    o.graphicsQuota = 16; // the bytes of one of the two images
    p.replica.setViewOptions(o);
    EXPECT_EQ(p.replica.options().graphicsQuota, 16u);
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    // The writer counts image 9 as sent: a frame that places it applies.
    p.source.feed(apc("a=p,i=9,q=2") + apc("a=p,i=7,p=2,q=2"));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
}

// A transparent background with the window's opacity (OSC 21 '@' below 0)
// keeps it on the replica: no clamp to fully transparent.
TEST(StateSync, TransparentBackgroundsKeepTheirOpacity)
{
    Pair p(20, 4, 10);
    p.source.feed(
        "\x1b]21;transparent_background_color1=red@-1;transparent_background_color2=#102030@0.5\x1b\\\x1b[41mx");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    const auto& colors = p.replica.transparentColors();
    ASSERT_TRUE(colors[0].has_value());
    EXPECT_LT(colors[0]->opacity, 0.0);
    ASSERT_TRUE(colors[1].has_value());
    EXPECT_NEAR(colors[1]->opacity, 0.5, 1.0 / 65535);
    EXPECT_FALSE(colors[2].has_value());
}

TEST(StateSync, PromptClickModesReachTheReplica)
{
    // click_events=2 with a secondary prompt, then special_key=1: a click on
    // the replica in the window sends what the daemon's terminal would.
    Pair p(30, 8, 100);
    p.source.feed("\x1b]133;A;click_events=2\x1b\\$ \x1b]133;B\x1b\\for x in 1\r\n\x1b]133;A;k=s\x1b\\> echo");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    for (int row = 0; row < 3; ++row) {
        EXPECT_EQ(p.replica.promptClickInput(3, row), p.source.promptClickInput(3, row)) << row;
    }
    EXPECT_EQ(p.replica.promptClickInput(3, 1), "\x1b[<0;4;0M\x1b[<0;4;0m");
    p.source.feed("\r\n\x1b]133;C\x1b\\\x1b]133;D;0\x1b\\\x1b]133;A;special_key=1\x1b\\$ \x1b]133;B\x1b\\ab");
    ASSERT_TRUE(p.sync(&error)) << error;
    const int row = p.source.screen().cursor.y;
    EXPECT_EQ(p.replica.promptClickInput(2, row), "\x1b[1;1u\x1b[1;1u");
    EXPECT_EQ(p.replica.promptClickInput(2, row), p.source.promptClickInput(2, row));
    // With history, the stable ids of the marks are past the indexes of the
    // visible rows: the replica maps them as the source does.
    Pair h(30, 4, 100);
    for (int i = 0; i < 10; ++i)
        h.source.feed("line\r\n");
    h.source.feed("\x1b]133;A;click_events=2\x1b\\$ \x1b]133;B\x1b\\for x in 1\r\n\x1b]133;A;k=s\x1b\\> echo");
    ASSERT_TRUE(h.sync(&error)) << error;
    ASSERT_GT(h.source.primaryScreen().historySize(), 0u);
    const int secondary = h.source.screen().cursor.y;
    for (int y = 0; y < 4; ++y)
        EXPECT_EQ(h.replica.promptClickInput(3, y), h.source.promptClickInput(3, y)) << y;
    EXPECT_EQ(h.replica.promptClickInput(3, secondary), "\x1b[<0;4;0M\x1b[<0;4;0m");
}

// The daemon's pane makes a frame after each read of the PTY, and a large
// image comes in many reads. A part of its payload changes no row: the
// writer hashes no row for it. A change of the text after the image still
// reaches the replica.
TEST(StateSync, ThePartsOfAnImageHashNoRows)
{
    Pair p(40, 10, 100);
    p.source.feed("before\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const std::uint64_t passes = p.writer.rowPasses();
    // In parts of 4096 bytes, as kitty's icat sends it, with no cursor move.
    const std::string data = AfterglowProto::base64Encode(rgba(64, 64, 10, 20, 30));
    std::vector<std::string> parts;
    for (std::size_t at = 0; at < data.size(); at += 4096)
        parts.push_back(data.substr(at, 4096));
    ASSERT_GT(parts.size(), 2u);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string keys = i == 0 ? "a=T,f=32,s=64,v=64,i=3,C=1,q=2," : "";
        const bool last = i + 1 == parts.size();
        p.source.feed("\x1b_G" + keys + (last ? "m=0;" : "m=1;") + parts[i] + "\x1b\\");
        ASSERT_TRUE(p.sync(&error)) << error;
        EXPECT_EQ(p.writer.rowPasses(), passes) << "part " << i;
    }
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(p.replica.graphics().images().size(), 1u);
    p.source.feed("after");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_GT(p.writer.rowPasses(), passes);
    EXPECT_EQ(differs(p.source, p.replica), "");
}

// A shell mark alone changes no text and moves no cursor: it reaches the
// replica too, which jumps to prompts with it.
TEST(StateSync, AShellMarkAloneReachesTheReplica)
{
    for (const std::string mark : {"\x1b]133;A\x1b\\", "\x1b]133;P;k=i\x1b\\", "\x1b]1337;SetMark\x07"}) {
        Pair p(30, 6, 100);
        p.source.feed("$ ls\r\nout\r\n\x1b]133;D;0\x1b\\");
        std::string error;
        ASSERT_TRUE(p.sync(&error)) << error;
        const int row = p.source.screen().cursor.y;
        ASSERT_FALSE(p.source.screen().row(row).promptStart);
        p.source.feed(mark);
        ASSERT_TRUE(p.source.screen().row(row).promptStart) << mark;
        ASSERT_TRUE(p.sync(&error)) << error;
        EXPECT_EQ(differs(p.source, p.replica), "") << mark;
    }
}

TEST(StateSync, ShellIntegrationMarksAndRegions)
{
    Pair p(30, 8, 100);
    p.source.feed(
        "\x1b]133;A;click_events=1\x1b\\$ \x1b]133;B\x1b\\ls\r\n\x1b]133;C\x1b\\one\r\ntwo\r\n\x1b]133;D;3\x1b\\");
    p.source.feed("\x1b]133;A;click_events=1\x1b\\$ \x1b]133;B\x1b\\");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(regionsDiffer(p.source, p.replica), "");
    ASSERT_FALSE(p.source.semanticRegions().empty());
    // The last output, and a click at the prompt that moves the cursor.
    EXPECT_TRUE(p.replica.hasCommandOutput());
    EXPECT_EQ(p.replica.text(Terminal::TextScope::LastOutput), p.source.text(Terminal::TextScope::LastOutput));
    EXPECT_NE(p.replica.text(Terminal::TextScope::LastOutput), "");
    EXPECT_TRUE(p.replica.atShellPrompt());
    EXPECT_NE(p.replica.promptClickInput(0, p.replica.screen().cursor.y), "");
    // A command runs: the replica leaves the prompt with the source.
    p.source.feed("sleep 1\r\n\x1b]133;C\x1b\\");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_FALSE(p.replica.atShellPrompt());
    EXPECT_EQ(p.replica.promptClickInput(0, p.replica.screen().cursor.y), "");
    EXPECT_EQ(regionsDiffer(p.source, p.replica), "");
    // Output past the screen: the regions keep their rows by stable id.
    for (int i = 0; i < 20; ++i)
        p.source.feed("line\r\n");
    p.source.feed("\x1b]133;D;0\x1b\\");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(regionsDiffer(p.source, p.replica), "");
    EXPECT_EQ(p.replica.text(Terminal::TextScope::LastOutput), p.source.text(Terminal::TextScope::LastOutput));
}

// The shell's facts reach the replica whole: a command that runs across a
// reset, its code, the id of the newest prompt, and a secondary prompt on
// the alternate screen, which has no mark of its row.
TEST(StateSync, ShellFactsReachTheReplica)
{
    Pair p(30, 8, 100);
    p.source.feed(
        "\x1b]133;A\x07$ \x1b]133;B\x07make\r\n\x1b]133;C\x07\x1b"
        "c");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.shellState(), ShellState::Running);
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.source.feed("\x1b]133;D;4\x07\x1b]133;A\x07$ ");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.lastExitCode(), 4);
    EXPECT_EQ(p.replica.lastPromptId(), p.source.lastPromptId());
    EXPECT_EQ(p.replica.shellState(), ShellState::Prompt);
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.source.feed(
        "\x1b[?1049h\x1b]133;A\x07$ \x1b]133;B\x07"
        "echo \"\r\n\x1b]133;A;k=s\x07> ");
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_EQ(p.source.shellState(), ShellState::Continuation);
    EXPECT_EQ(p.replica.shellState(), ShellState::Continuation);
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.source.programExited();
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.shellState(), ShellState::None);
}

// A frame of rows changes the replica's text, and one of a title alone does
// not (contentGeneration()). A mark on the replica goes stale with an
// unscroll of the writer.
TEST(StateSync, TheReplicasTextChangesWithRowsOnly)
{
    Pair p(20, 4, 100);
    for (int i = 0; i < 10; ++i)
        p.source.feed("line " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    std::uint64_t generation = p.replica.contentGeneration();
    p.source.feed("\x1b]0;a title\x07\x1b]133;A\x07\x1b[31m");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.title(), "a title");
    EXPECT_EQ(p.replica.contentGeneration(), generation);
    p.source.feed("x");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_NE(p.replica.contentGeneration(), generation);
    generation = p.replica.contentGeneration();
    const TextMark mark = p.replica.textMark();
    bool stale = true;
    EXPECT_EQ(p.replica.textSince(mark, 100, nullptr, nullptr, &stale, {}), "");
    EXPECT_FALSE(stale);
    p.source.feed("\x1b[2+T");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_NE(p.replica.contentGeneration(), generation);
    p.replica.textSince(mark, 100, nullptr, nullptr, &stale, {});
    EXPECT_TRUE(stale);
}

// A replica that nobody sees gets held frames without the rows. Its text
// still changes with the writer's, so that its host tells of each change as
// it comes (the window's textChanged of a session pane that no tab shows).
TEST(StateSync, AHeldFrameChangesTheReplicasTextWithTheWritersText)
{
    Pair p(20, 4, 100);
    p.source.feed("before");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    std::uint64_t generation = p.replica.contentGeneration();
    const std::uint64_t drawn = p.replica.textGeneration();
    p.source.feed(" after");
    const std::string held = p.writer.updateHeld(p.source);
    ASSERT_FALSE(held.empty());
    ASSERT_TRUE(p.reader.apply(p.replica, held, &error)) << error;
    EXPECT_NE(p.replica.contentGeneration(), generation);
    // The rows wait: the replica draws nothing new.
    EXPECT_EQ(rowText(p.replica, 0), "before");
    EXPECT_EQ(p.replica.textGeneration(), drawn);
    EXPECT_FALSE(p.reader.screenChanged());
    // A title alone changes no text, held or not.
    generation = p.replica.contentGeneration();
    p.source.feed("\x1b]0;a title\x07");
    ASSERT_TRUE(p.reader.apply(p.replica, p.writer.updateHeld(p.source), &error)) << error;
    EXPECT_EQ(p.replica.title(), "a title");
    EXPECT_EQ(p.replica.contentGeneration(), generation);
    // The next update() brings the rows, and the text it already told of.
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(rowText(p.replica, 0), "before after");
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, ProgramStatusAndContextsReachTheReplicasHost)
{
    Pair p(30, 6, 100);
    ASSERT_TRUE(p.sync());
    const int statusChanges = p.replicaHost.statusChanges;
    const int contextChanges = p.replicaHost.contextChanges;
    p.source.feed("\x1b]7501;state=blocked:kind=permission:app=terraform:msg=QXBwbHkgMz8\x1b\\");
    p.source.feed("\x1b]7501;id=sub:state=working:progress=40\x1b\\");
    p.source.feed("\x1b]3008;start=a1;type=shell;user=someone;hostname=box\x1b\\");
    p.source.feed("\x1b]3008;start=b2;type=elevate;user=someone;targetuser=root;hostname=box\x1b\\");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const auto& a = p.source.programStatus();
    const auto& b = p.replica.programStatus();
    ASSERT_EQ(a.records().size(), 2u);
    ASSERT_EQ(b.records().size(), a.records().size());
    for (std::size_t i = 0; i < a.records().size(); ++i) {
        const StatusRecord& x = a.records()[i];
        const StatusRecord& y = b.records()[i];
        EXPECT_EQ(x.id, y.id);
        EXPECT_EQ(x.state, y.state);
        EXPECT_EQ(x.kind, y.kind);
        EXPECT_EQ(x.progress, y.progress);
        EXPECT_EQ(x.app, y.app);
        EXPECT_EQ(x.title, y.title);
        EXPECT_EQ(x.msg, y.msg);
        EXPECT_EQ(x.serial, y.serial);
        EXPECT_EQ(a.effectiveApp(x), b.effectiveApp(y));
    }
    EXPECT_TRUE(p.source.contexts().stack() == p.replica.contexts().stack());
    ASSERT_EQ(p.replica.contexts().stack().size(), 2u);
    // One call for each frame that changed them, as a terminal makes for
    // each report that changes them.
    EXPECT_EQ(p.replicaHost.statusChanges, statusChanges + 1);
    EXPECT_EQ(p.replicaHost.contextChanges, contextChanges + 1);
    // A frame that changes neither calls nothing.
    p.source.feed("x");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replicaHost.statusChanges, statusChanges + 1);
    EXPECT_EQ(p.replicaHost.contextChanges, contextChanges + 1);
    // A new prompt ends what was in flight, and the outer context ends both.
    p.source.feed("\x1b]133;A\x1b\\\x1b]3008;end=a1\x1b\\");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(b.records().size(), a.records().size());
    EXPECT_TRUE(p.replica.contexts().stack().empty());
    EXPECT_EQ(p.replicaHost.statusChanges, statusChanges + 2);
    EXPECT_EQ(p.replicaHost.contextChanges, contextChanges + 2);
}

TEST(StateSync, ExtraCursorsAndTheirColors)
{
    Pair p(30, 6, 100);
    p.source.feed("\x1b[>2;4:2:3:3:5 q\x1b[>29;2:5:1 q\x1b[>40;2:255:0:0 q\x1b[>30;5:12 q");
    ASSERT_EQ(p.source.extraCursors().size(), 7u);
    ASSERT_EQ(p.source.extraCursorColor().mode, ExtraCursorColor::Mode::Rgb);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_TRUE(p.replica.extraCursors() == p.source.extraCursors());
    EXPECT_TRUE(p.replica.extraCursorColor() == p.source.extraCursorColor());
    EXPECT_TRUE(p.replica.extraCursorTextColor() == p.source.extraCursorTextColor());
    p.source.feed("\x1b[>0;4 q");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_TRUE(p.replica.extraCursors().empty());
}

TEST(StateSync, TheReplicasHostHearsOfRegionScrolls)
{
    Pair p(20, 6, 100);
    p.source.feed("\n\n\n\n\n\n\n\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    p.replicaHost.scrolls.clear();
    p.sourceHost.scrolls.clear();
    // Two scrolls of one region in one direction, then the other way, then
    // another region: three scrolls for the replica's host.
    p.source.feed("\x1b[2;4r\x1b[S\x1b[2S\x1b[T\x1b[3;1H\x1b[2L");
    ASSERT_EQ(p.sourceHost.scrolls.size(), 4u);
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    ASSERT_EQ(p.replicaHost.scrolls.size(), 3u);
    EXPECT_EQ(p.replicaHost.scrolls[0].second.delta, -3);
    EXPECT_EQ(p.replicaHost.scrolls[0].second.top, p.sourceHost.scrolls[0].second.top);
    EXPECT_EQ(p.replicaHost.scrolls[0].second.bottom, p.sourceHost.scrolls[0].second.bottom);
    EXPECT_EQ(p.replicaHost.scrolls[1].second.delta, 1);
    EXPECT_EQ(p.replicaHost.scrolls[2].second.delta, p.sourceHost.scrolls[3].second.delta);
    EXPECT_EQ(p.replicaHost.scrolls[2].second.top, p.sourceHost.scrolls[3].second.top);
    for (const auto& [alt, scroll] : p.replicaHost.scrolls)
        EXPECT_FALSE(alt);
    // On the alternate screen, which the frame then leaves: the host hears
    // of the scroll with the screen that scrolled.
    p.replicaHost.scrolls.clear();
    p.source.feed("\x1b[?1049h\x1b[2;4r\x1b[S\x1b[?1049l");
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_EQ(p.replicaHost.scrolls.size(), 1u);
    EXPECT_TRUE(p.replicaHost.scrolls[0].first);
    EXPECT_FALSE(p.replica.modes().altScreen);
    EXPECT_TRUE(p.replicaHost.activeMatches);
    // A new replica keeps nothing that the scrolls move: its first frame
    // leaves them out.
    p.source.feed("\x1b[2;4r\x1b[S");
    p.writer.reset();
    p.replicaHost.scrolls.clear();
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_TRUE(p.replicaHost.scrolls.empty());
}

TEST(StateSync, ExactlyTheMostRegionScrollsAllGo)
{
    Pair p(20, 6, 100);
    p.source.feed("\n\n\n\n\n\n\n\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    p.replicaHost.scrolls.clear();
    // Two regions in turn: no scroll continues the one before it.
    for (std::size_t i = 0; i < RegionScrolls::Max; ++i)
        p.source.feed(i % 2 ? "\x1b[2;4r\x1b[S" : "\x1b[3;5r\x1b[S");
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_EQ(p.replicaHost.scrolls.size(), RegionScrolls::Max);
    for (const auto& [alt, scroll] : p.replicaHost.scrolls)
        EXPECT_EQ(scroll.delta, -1);
}

TEST(StateSync, TooManyRegionScrollsMoveTheRowsThatTheyTouchedOut)
{
    Pair p(20, 6, 100);
    p.source.feed("\n\n\n\n\n\n\n\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    p.replicaHost.scrolls.clear();
    const Screen& primary = p.replica.primaryScreen();
    const std::uint64_t firstVisible = primary.rowsDropped() + primary.historySize();
    // One past the most: two regions in turn, rows 2 to 5 of the screen.
    for (std::size_t i = 0; i <= RegionScrolls::Max; ++i)
        p.source.feed(i % 2 ? "\x1b[2;4r\x1b[S" : "\x1b[3;5r\x1b[S");
    ASSERT_TRUE(p.sync(&error)) << error;
    // Only the primary screen scrolled: one scroll from the top of the higher
    // region to the bottom of the lower, which every row in it leaves.
    ASSERT_EQ(p.replicaHost.scrolls.size(), 1u);
    const auto& [alt, scroll] = p.replicaHost.scrolls[0];
    EXPECT_FALSE(alt);
    EXPECT_TRUE(scroll.fullWidth);
    EXPECT_EQ(scroll.top, firstVisible + 1);
    EXPECT_EQ(scroll.bottom, firstVisible + 4);
    EXPECT_EQ(scroll.delta, -4);
    for (std::uint64_t row = scroll.top; row <= scroll.bottom; ++row) {
        const SelectionPoint at{row, 3};
        EXPECT_TRUE(scroll.contains(at));
        EXPECT_FALSE(scroll.map(at).has_value());
    }
    // The history and the rows outside the regions stay where they are.
    EXPECT_FALSE(scroll.contains(SelectionPoint{primary.rowsDropped(), 3}));
    EXPECT_FALSE(scroll.contains(SelectionPoint{firstVisible, 3}));
}

TEST(StateSync, ImagesAndTheirPlacements)
{
    Pair p(30, 8, 100);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=7,q=2", rgba(2, 2, 255, 0, 0)));
    p.source.feed("\r\n" + apc("a=T,f=32,s=4,v=3,i=9,p=1,c=3,r=2,z=-1,q=2", rgba(4, 3, 0, 0, 255)));
    p.source.feed(apc("a=p,i=7,p=2,P=9,Q=1,H=2,V=1,q=2"));
    // An image that only placeholder cells show, and a sixel.
    p.source.feed(apc("a=T,f=32,s=1,v=1,i=12,U=1,q=2", rgba(1, 1, 0, 255, 0)));
    p.source.feed("\r\n" + placeholderCell(12, 0, 0));
    p.source.feed("\r\n\x1bPq#1;2;100;0;0#1~~\x1b\\");
    ASSERT_GE(p.source.graphics().images().size(), 4u);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    // A deleted image goes with its placements.
    p.source.feed(apc("a=d,d=I,i=9,q=2"));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_FALSE(p.replica.graphics().images().contains(9));
    // The alternate screen has images of its own.
    p.source.feed("\x1b[?1049h" + apc("a=T,f=32,s=1,v=1,i=3,q=2", rgba(1, 1, 9, 9, 9)));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    p.source.feed("\x1b[?1049l");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_TRUE(p.replica.graphics().images().contains(7));
}

TEST(StateSync, AnImageLargerThanAFrameComesInParts)
{
    // 100 by 100 RGBA is 40000 bytes: frames of about 8 KiB.
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=100,v=100,i=50,q=2", rgba(100, 100, 1, 2, 3)));
    std::string frame = p.writer.update(p.source, p.budget, &p.scrolls);
    ASSERT_TRUE(p.reader.apply(p.replica, frame, nullptr));
    EXPECT_TRUE(p.writer.pending());
    // No image shows before all of its pixels came.
    EXPECT_TRUE(p.replica.graphics().images().empty());
    EXPECT_TRUE(p.replica.graphics().placements().empty());
    // An image of a lower id that comes meanwhile waits for the first.
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=3,q=2", rgba(2, 2, 4, 5, 6)));
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_GT(p.frames, 4);
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    // An image deleted before all of it came: the next one comes all the same.
    p.source.feed(apc("a=T,f=32,s=100,v=100,i=60,q=2", rgba(100, 100, 7, 8, 9)));
    frame = p.writer.update(p.source, p.budget, &p.scrolls);
    ASSERT_TRUE(p.reader.apply(p.replica, frame, nullptr));
    p.source.feed(apc("a=d,d=I,i=60,q=2") + apc("a=T,f=32,s=90,v=90,i=61,q=2", rgba(90, 90, 1, 1, 1)));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_FALSE(p.replica.graphics().images().contains(60));
    EXPECT_TRUE(p.replica.graphics().images().contains(61));
}

TEST(StateSync, AnAnimationRunsOnTheReplicasClock)
{
    Pair p(30, 8, 100);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=10,q=2", rgba(2, 2, 255, 0, 0)));
    p.source.feed(apc("a=f,f=32,s=2,v=2,i=10,z=100,q=2", rgba(2, 2, 0, 255, 0)));
    p.source.feed(apc("a=a,i=10,r=1,z=100,q=2") + apc("a=a,i=10,s=3,q=2"));
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    // The cell size that the window measured comes with the frames: the
    // replica draws and animates the images at it.
    ASSERT_EQ(p.replica.cellWidth(), 10);
    ASSERT_EQ(p.replica.cellHeight(), 20);
    const Image& image = p.replica.graphics().images().at(10);
    ASSERT_EQ(image.animation, Image::Animation::Running);
    p.replica.advanceAnimations(1000);
    p.replica.advanceAnimations(1150);
    ASSERT_EQ(image.currentFrame, 1u);
    // Output and a new frame change no step of the animation.
    p.source.feed("x" + apc("a=f,f=32,s=2,v=2,i=10,z=100,q=2", rgba(2, 2, 0, 0, 255)));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.graphics().images().at(10).frames.size(), 3u);
    EXPECT_EQ(p.replica.graphics().images().at(10).currentFrame, 1u);
    EXPECT_EQ(p.replica.graphics().images().at(10).animation, Image::Animation::Running);
    // A command that stops it does: on the frame that shows, as a local
    // terminal stops it.
    p.source.feed(apc("a=a,i=10,s=1,q=2"));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.graphics().images().at(10).animation, Image::Animation::Stopped);
    EXPECT_EQ(p.replica.graphics().images().at(10).currentFrame, 1u);
    // A frame that a command names shows, also the one that the writer's
    // store already names: its animation never moved.
    p.source.feed(apc("a=a,i=10,c=1,q=2"));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.graphics().images().at(10).currentFrame, 0u);
}

// An animated iTerm2 image is an internal image: its frames and their times
// reach the replica, which runs it on its own clock and moves it with its
// rows.
TEST(StateSync, AnITerm2AnimationReachesTheReplica)
{
    Pair p(30, 8, 100);
    p.source.resize(30, 8, 10, 20);
    p.source.feed("ab\x1b]1337;File=inline=1:" + AfterglowProto::base64Encode("animation") + "\x07");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    ASSERT_EQ(p.replica.graphics().placements().size(), 1u);
    const std::uint32_t id = p.replica.graphics().placements()[0].imageId;
    const Image& image = p.replica.graphics().images().at(id);
    EXPECT_TRUE(image.isSixel);
    ASSERT_EQ(image.frames.size(), 2u);
    EXPECT_EQ(image.gaps, (std::vector<std::uint32_t>{30, 40}));
    ASSERT_EQ(image.animation, Image::Animation::Running);
    p.replica.advanceAnimations(1000);
    p.replica.advanceAnimations(1030);
    EXPECT_EQ(image.currentFrame, 1u);
    // The source's own clock, at the same times.
    p.source.advanceAnimations(1000);
    p.source.advanceAnimations(1030);
    for (int i = 0; i < 10; ++i)
        p.source.feed("\r\n");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
}

TEST(StateSync, AFinishedAnimationPlaysAgainForItsCommand)
{
    Pair p(30, 8, 100);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=10,q=2", rgba(2, 2, 255, 0, 0)));
    p.source.feed(apc("a=f,f=32,s=2,v=2,i=10,z=100,q=2", rgba(2, 2, 0, 255, 0)));
    p.source.feed(apc("a=a,i=10,r=1,z=100,q=2") + apc("a=a,i=10,s=3,v=2,q=2"));
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    // One loop, on the replica's clock: it stays on its last frame.
    for (std::uint64_t now = 1000; now <= 2000; now += 50)
        p.replica.advanceAnimations(now);
    ASSERT_EQ(p.replica.graphics().images().at(10).loopsDone, 1u);
    // The same command again, which changes no value of the writer's store:
    // the animation plays again.
    p.source.feed(apc("a=a,i=10,s=3,q=2"));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.graphics().images().at(10).loopsDone, 0u);
    // A new image under the id starts over, whatever its animation's values.
    for (std::uint64_t now = 3000; now <= 4000; now += 50)
        p.replica.advanceAnimations(now);
    ASSERT_EQ(p.replica.graphics().images().at(10).loopsDone, 1u);
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=10,q=2", rgba(2, 2, 0, 0, 255)));
    p.source.feed(apc("a=f,f=32,s=2,v=2,i=10,z=100,q=2", rgba(2, 2, 255, 255, 0)));
    p.source.feed(apc("a=a,i=10,s=3,v=2,q=2"));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.graphics().images().at(10).loopsDone, 0u);
    EXPECT_EQ(p.replica.graphics().images().at(10).currentFrame, 0u);
}

TEST(StateSync, ADeletedFrameKeepsTheFrameThatShows)
{
    Pair p(30, 8, 100);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=10,q=2", rgba(2, 2, 255, 0, 0)));
    for (const char* color : {"green", "blue"}) {
        p.source.feed(apc("a=f,f=32,s=2,v=2,i=10,z=100,q=2",
                          std::string_view(color) == "green" ? rgba(2, 2, 0, 255, 0) : rgba(2, 2, 0, 0, 255)));
    }
    p.source.feed(apc("a=a,i=10,c=3,q=2"));
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const FramePtr third = p.replica.graphics().images().at(10).frames[2];
    // The first frame goes: the replica keeps showing the third, now second.
    p.source.feed(apc("a=d,d=f,i=10,r=1,q=2"));
    ASSERT_TRUE(p.sync(&error)) << error;
    const Image& image = p.replica.graphics().images().at(10);
    ASSERT_EQ(image.frames.size(), 2u);
    EXPECT_EQ(image.currentFrame, 1u);
    EXPECT_EQ(image.frames[image.currentFrame], third);
}

TEST(StateSync, AnImageSentAgainFasterThanItsPixelsGoStillShows)
{
    // 100 by 100 RGBA is 40000 bytes: at 8 KiB a frame, five frames for one.
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    std::string error;
    for (int version = 0; version < 20; ++version) {
        // A new image under the id before each frame of the codec.
        p.source.feed(apc("a=T,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, std::uint8_t(version), 0, 0)));
        const std::string frame = p.writer.update(p.source, p.budget, &p.scrolls);
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
    }
    // A version that the writer began finished, and shows.
    ASSERT_TRUE(p.replica.graphics().images().contains(1));
    EXPECT_EQ(p.replica.graphics().images().at(1).width, 100u);
    // Once the program stops, the last version comes, and the replica drops
    // the frames of the others.
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_EQ(p.replica.graphics().images().at(1).frames[0]->rgba[0], 19);
    EXPECT_EQ(p.reader.frames(), 1u);
}

TEST(StateSync, AnImageThatAFrameDeletionCompletesShowsAtOnceAndStaysNewest)
{
    // Three frames of 40000 bytes, at 8 KiB a frame of the codec.
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 1, 0, 0)));
    for (const std::uint8_t red : {2, 3})
        p.source.feed(apc("a=f,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, red, 0, 0)));
    std::string error;
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    // The third frame goes while the first goes to the replica: the version
    // that the writer sends keeps its three frames, and the store's image is
    // whole once two of them went. It shows then, and no pixels of the third
    // frame go.
    p.source.feed(apc("a=d,d=f,i=1,r=3,q=2"));
    // Each frame of the codec: the replica never shows the deleted frame.
    const auto apply = [&](const std::string& frame) {
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
        const auto& images = p.replica.graphics().images();
        if (const auto it = images.find(1); it != images.end()) {
            for (const FramePtr& f : it->second.frames)
                ASSERT_NE(f->rgba[0], 3);
        }
    };
    int shown = -1;
    int frames = 0;
    bool caughtUp = false;
    for (int guard = 0; guard < 1000 && !caughtUp; ++guard) {
        const std::string frame = p.update();
        caughtUp = frame.empty() && !p.writer.pending();
        if (caughtUp)
            break;
        ++frames;
        apply(frame);
        if (HasFatalFailure())
            return;
        // No pixels of the third frame go once the first two went.
        if (shown < 0) {
            EXPECT_LE(p.reader.frames(), 2u) << frames;
        }
        if (shown < 0 && p.replica.graphics().images().contains(1)) {
            shown = frames;
            // A new frame comes while the writer would still send the third.
            p.source.feed(apc("a=f,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 4, 0, 0)));
        }
    }
    ASSERT_TRUE(caughtUp);
    ASSERT_GE(shown, 0);
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    ASSERT_EQ(p.replica.graphics().images().at(1).frames.size(), 3u);
    EXPECT_EQ(p.replica.graphics().images().at(1).frames[2]->rgba[0], 4);
    // The replica holds only the store's three frames.
    EXPECT_EQ(p.reader.frames(), 3u);
}

TEST(StateSync, AFrameDeletionThatLeavesTheImageWholeEndsItsTransferAtOnce)
{
    // Three frames of 40000 bytes, at 8 KiB a frame of the codec.
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 1, 0, 0)));
    for (const std::uint8_t red : {2, 3})
        p.source.feed(apc("a=f,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, red, 0, 0)));
    std::string error;
    // The first two frames went, and a part of the third.
    for (int guard = 0; guard < 100 && p.reader.frames() < 3; ++guard) {
        ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    }
    ASSERT_EQ(p.reader.frames(), 3u);
    // The program deletes the third: the store's image is whole, and shows
    // in the next frame, which drops the part of the third.
    p.source.feed(apc("a=d,d=f,i=1,r=3,q=2"));
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_TRUE(p.replica.graphics().images().contains(1));
    EXPECT_EQ(p.replica.graphics().images().at(1).frames.size(), 2u);
    EXPECT_EQ(p.reader.frames(), 2u);
    // A new frame: the version with the deleted frame never shows.
    p.source.feed(apc("a=f,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 4, 0, 0)));
    bool caughtUp = false;
    for (int guard = 0; guard < 1000 && !caughtUp; ++guard) {
        const std::string frame = p.update();
        caughtUp = frame.empty() && !p.writer.pending();
        if (caughtUp)
            break;
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
        for (const FramePtr& f : p.replica.graphics().images().at(1).frames)
            ASSERT_NE(f->rgba[0], 3);
    }
    ASSERT_TRUE(caughtUp);
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_EQ(p.reader.frames(), 3u);
}

TEST(StateSync, TheFramesOfAVersionThatShowedGoWithItsRecord)
{
    // Frames of 4096 bytes: one goes whole in each frame of the codec, at
    // a budget that has room for little else.
    Pair p(30, 8, 100);
    p.source.resize(30, 8, 10, 20);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    p.budget = 128;
    p.source.feed(apc("a=T,f=32,s=32,v=32,i=1,q=2", rgba(32, 32, 1, 0, 0)));
    for (const std::uint8_t red : {2, 3})
        p.source.feed(apc("a=f,f=32,s=32,v=32,i=1,q=2", rgba(32, 32, red, 0, 0)));
    for (int guard = 0; guard < 100 && p.reader.frames() < 2; ++guard) {
        ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    }
    ASSERT_EQ(p.reader.frames(), 2u);
    // The third frame goes and a fourth comes: the version with the third
    // goes whole, and its record waits for room.
    p.source.feed(apc("a=d,d=f,i=1,r=3,q=2") + apc("a=f,f=32,s=32,v=32,i=1,q=2", rgba(32, 32, 4, 0, 0)));
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_EQ(p.reader.frames(), 3u);
    // Then the record of that version, the fourth frame and the store's
    // record go together: nothing else waits, and the third frame, which
    // only that version held, drops all the same.
    p.budget = 1 << 20;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_EQ(p.replica.graphics().images().at(1).frames[2]->rgba[0], 4);
    EXPECT_EQ(p.reader.frames(), 3u);
}

TEST(StateSync, AVersionThatShowedLeavesTheReplicaOnceTheStoresImageShows)
{
    // Two frames of 40000 bytes, at 8 KiB a frame of the codec.
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 1, 0, 0))
                  + apc("a=f,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 2, 0, 0)));
    std::string error;
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    // The second frame goes, and a third takes its place, while the first
    // goes: the version that goes shows first, then the store's.
    p.source.feed(apc("a=d,d=f,i=1,r=2,q=2") + apc("a=f,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 3, 0, 0)));
    // Each frame of the codec: the second frame shows, then the third
    // takes its place for good.
    bool second = false;
    bool third = false;
    bool caughtUp = false;
    for (int guard = 0; guard < 1000 && !caughtUp; ++guard) {
        const std::string frame = p.update();
        caughtUp = frame.empty() && !p.writer.pending();
        if (caughtUp)
            break;
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
        const auto& images = p.replica.graphics().images();
        const auto it = images.find(1);
        if (it == images.end())
            continue;
        ASSERT_EQ(it->second.frames.size(), 2u);
        const std::uint8_t red = it->second.frames[1]->rgba[0];
        if (red == 2) {
            ASSERT_FALSE(third);
            second = true;
        }
        if (red == 3)
            third = true;
    }
    ASSERT_TRUE(caughtUp);
    EXPECT_TRUE(second);
    EXPECT_TRUE(third);
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_EQ(p.replica.graphics().images().at(1).frames[1]->rgba[0], 3);
    // The replica keeps only the frames of the store's image.
    EXPECT_EQ(p.reader.frames(), 2u);
}

TEST(StateSync, ReaderRefusesBadImageSections)
{
    SyncHost host;
    const auto section = [](std::uint8_t tag, const std::string& payload) {
        return std::string(1, char(tag)) + varint(payload.size()) + payload;
    };
    // The first part of frame @p id of @p w by @p h RGBA, with @p bytes of
    // pixels.
    const auto start = [&](std::uint64_t id, std::uint64_t w, std::uint64_t h, std::size_t bytes) {
        return section(
            16, varint(id) + varint(0) + varint(w) + varint(h) + std::string(1, '\0') + std::string(bytes, '\xff'));
    };
    const std::string frame1 = start(1, 1, 1, 4);
    // Image 9 of @p width by 1 on the primary screen, with the frames and
    // the gaps given.
    const auto image = [&](std::vector<std::uint64_t> frames, std::vector<std::uint64_t> gaps,
                           std::uint64_t width = 1) {
        std::string record =
            varint(9) + varint(0) + std::string(1, '\0') + varint(width) + varint(1) + varint(frames.size());
        for (const std::uint64_t id : frames)
            record += varint(id);
        record += varint(gaps.size());
        for (const std::uint64_t gap : gaps)
            record += varint(gap);
        record +=
            std::string(1, '\0') + varint(0) + varint(0) + varint(0) + varint(0) + varint(0) + varint(1) + varint(1);
        return section(17, std::string(1, '\0') + varint(0) + varint(1) + record);
    };
    // A placement of image @p id at stable row @p row.
    const auto placement = [&](std::uint64_t id, std::uint64_t row) {
        std::string p =
            varint(id) + varint(1) + varint(row) + std::string(14, '\0') + std::string(1, '\0') + varint(0) + varint(0);
        return section(18, std::string(1, '\0') + varint(1) + p);
    };
    const std::string version(1, char(1));
    // The builders make what a reader takes.
    {
        StateReader reader;
        Terminal replica(20, 4, host);
        std::string why;
        ASSERT_TRUE(reader.apply(replica, version + frame1 + image({1}, {40}) + placement(9, 0), &why)) << why;
        EXPECT_EQ(replica.graphics().placements().size(), 1u);
    }
    for (const auto& [name, bytes] : std::vector<std::pair<const char*, std::string>>{
             {"a part of a frame that did not start", section(16, varint(1) + varint(4) + std::string(4, '\xff'))},
             {"a frame of no width", start(1, 0, 1, 4)},
             {"a frame of format 3",
              section(16, varint(1) + varint(0) + varint(1) + varint(1) + std::string(1, '\3') + "x")},
             {"more pixels than the frame holds", start(1, 1, 1, 8)},
             {"a frame that starts while another builds", start(1, 2, 2, 4) + start(2, 1, 1, 4)},
             {"a frame id twice", frame1 + frame1},
             {"a part after its frame was dropped",
              start(1, 2, 2, 4) + section(19, varint(1) + varint(1))
                  + section(16, varint(1) + varint(4) + std::string(4, '\xff'))},
             {"an image with a frame that did not come", image({5}, {40})},
             {"an image without frames", frame1 + image({}, {})},
             {"an image without a gap for each frame", frame1 + image({1}, {})},
             {"an image with a frame of another size", frame1 + image({1}, {40}, 2)},
             {"a gap past what a command gives", frame1 + image({1}, {0x80000000u})},
             {"a placement of no image", placement(5, 0)},
             {"a placement row past what a row takes",
              frame1 + image({1}, {40}) + placement(9, std::uint64_t(1) << 62)},
         }) {
        // A reader of its own: a refused frame leaves a reader in no state
        // to judge the next.
        StateReader reader;
        Terminal replica(20, 4, host);
        std::string why;
        EXPECT_FALSE(reader.apply(replica, version + bytes, &why)) << name;
        EXPECT_FALSE(why.empty()) << name;
    }
}

TEST(StateSync, AReaderTakesAWriterThatStartsOver)
{
    Pair p(30, 8, 100);
    p.source.resize(30, 8, 10, 20);
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=7,q=2", rgba(2, 2, 255, 0, 0)));
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    // The same reader, a new writer: its frame ids start over, and the images
    // of the old writer go.
    p.writer.reset();
    p.source.feed(apc("a=d,d=I,i=7,q=2") + apc("a=T,f=32,s=2,v=2,i=8,q=2", rgba(2, 2, 0, 0, 255)));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_FALSE(p.replica.graphics().images().contains(7));
}

TEST(StateSync, ManyImagesComeInFramesThatFit)
{
    // 200 images of 64 frames each: their records are far more than a state
    // frame of 8 KiB, and so are the frames that go when the images do.
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    for (int id = 1; id <= 200; ++id) {
        p.source.feed(apc("a=t,f=32,s=1,v=1,i=" + std::to_string(id) + ",q=2", rgba(1, 1, 1, 2, 3)));
        for (int k = 1; k < 64; ++k)
            p.source.feed(apc("a=f,f=32,s=1,v=1,i=" + std::to_string(id) + ",q=2", rgba(1, 1, 4, 5, 6)));
    }
    std::string error;
    std::size_t largest = 0;
    const auto drain = [&] {
        for (int guard = 0; guard < 100000; ++guard) {
            const std::string frame = p.update();
            if (frame.empty() && !p.writer.pending())
                return true;
            largest = std::max(largest, frame.size());
            if (!p.reader.apply(p.replica, frame, &error))
                return false;
        }
        return false;
    };
    ASSERT_TRUE(drain()) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    ASSERT_EQ(p.replica.graphics().images().size(), 200u);
    // A command to each image at once: 200 records again.
    for (int id = 1; id <= 200; ++id)
        p.source.feed(apc("a=a,i=" + std::to_string(id) + ",c=2,q=2"));
    ASSERT_TRUE(drain()) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    // Every image goes: 12,800 frames to drop.
    for (int id = 1; id <= 200; ++id)
        p.source.feed(apc("a=d,d=I,i=" + std::to_string(id) + ",q=2"));
    ASSERT_TRUE(drain()) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_TRUE(p.replica.graphics().images().empty());
    EXPECT_LT(largest, std::size_t(8192 + 4096));
}

TEST(StateSync, ATransferThatEndsDropsTheFrameThatTheReplicaBuilds)
{
    // A sixel of 200 by 200: its pixels go in parts of 8 KiB.
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    std::string sixel = "\x1bPq\"1;1;200;200#1;2;100;0;0#1";
    for (int band = 0; band < 34; ++band)
        sixel += "!200~-";
    p.source.feed(sixel + "\x1b\\");
    std::uint32_t id = 0;
    for (const auto& [key, image] : p.source.graphics().images()) {
        if (image.isSixel)
            id = key;
    }
    ASSERT_NE(id, 0u);
    std::string error;
    std::string frame = p.update();
    ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    // A kitty image takes the sixel's id, which moves the sixel with its
    // frames to another id, and goes. The frame that the replica builds is
    // still the moved sixel's, and the next image starts.
    const std::string named = "i=" + std::to_string(id);
    p.source.feed(apc("a=t,f=32,s=1,v=1," + named + ",q=2", rgba(1, 1, 1, 1, 1)) + apc("a=d,d=I," + named + ",q=2")
                  + apc("a=T,f=32,s=1,v=1,i=1,q=2", rgba(1, 1, 2, 2, 2)));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
}

TEST(StateSync, ATransferOfAnImageThatAClearReplacedEnds)
{
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    p.source.feed("\x1b[?1049h" + apc("a=T,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 1, 2, 3)));
    std::string error;
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    // The alternate screen goes and comes again with another image under
    // the id: the replica shows that one, never the one that the clear took.
    p.source.feed("\x1b[?1049l\x1b[?1049h" + apc("a=T,f=32,s=100,v=100,i=1,q=2", rgba(100, 100, 7, 8, 9)));
    bool caughtUp = false;
    for (int guard = 0; guard < 1000 && !caughtUp; ++guard) {
        const std::string frame = p.update();
        caughtUp = frame.empty() && !p.writer.pending();
        if (caughtUp)
            break;
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
        const auto& images = p.replica.graphics(true).images();
        if (const auto it = images.find(1); it != images.end()) {
            ASSERT_FALSE(it->second.frames.empty());
            ASSERT_EQ(it->second.frames[0]->rgba[0], 7);
        }
    }
    ASSERT_TRUE(caughtUp);
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_EQ(p.replica.graphics().images().at(1).frames[0]->rgba[0], 7);
}

TEST(StateSync, ReaderRefusesBadNewSections)
{
    Pair p(20, 4, 10);
    ASSERT_TRUE(p.sync());
    // A version byte, then one section: a tag, its length, its payload.
    const auto frame = [](std::uint8_t tag, std::string payload) {
        std::string out(1, char(1));
        out.push_back(char(tag));
        return out + varint(payload.size()) + payload;
    };
    // The shell section: the zone, the click byte, running, the redraw, the
    // four marks (a valid byte, then its row and column), the next region
    // id, the regions (id, flags, start row and column, end row and column),
    // and the facts (a flag byte, an exit code with its flag, the prompt
    // id). @p head is its first four bytes, @p marks the marks.
    const auto shell = [](std::string head, std::string marks, std::string regions,
                          std::string facts = std::string("\x00\x00", 2)) {
        return head + marks + regions + facts;
    };
    const std::string noMarks(4, '\0');
    const std::string past = varint((std::uint64_t(INT64_MAX) / 65536) + 1);
    // Positive controls: each case below differs from one of these in the
    // one thing that it names.
    for (const auto& [name, bytes] : std::vector<std::pair<const char*, std::string>>{
             {"no marks", frame(11, shell(std::string(4, '\0'), noMarks, std::string("\x00\x00", 2)))},
             {"a region",
              frame(11, shell(std::string(4, '\0'), noMarks, std::string("\x02\x01\x01\x00\x00\x00\x00\x00", 8)))},
             {"click mode 2 with the special key",
              frame(11, shell(std::string("\x01\x06\x00\x00", 4), noMarks, std::string("\x00\x00", 2)))},
             {"a mark",
              frame(
                  11,
                  shell(std::string(4, '\0'), std::string("\x00\x00\x00\x01\x05\x02", 6), std::string("\x00\x00", 2)))},
             {"every shell fact",
              frame(11,
                    shell(std::string(4, '\0'), noMarks, std::string("\x00\x00", 2), std::string("\x07\x06\x05", 3)))},
         }) {
        StateReader reader;
        Terminal replica(20, 4, p.replicaHost);
        std::string why;
        EXPECT_TRUE(reader.apply(replica, bytes, &why)) << name << ": " << why;
    }
    for (const auto& [name, bytes] : std::vector<std::pair<const char*, std::string>>{
             {"a scroll of no rows", frame(15, std::string("\x00\x01\x00\x05\x02\x00\x01\x01\x01", 9))},
             {"a scroll that moves nothing", frame(15, std::string("\x00\x01\x00\x01\x02\x00\x01\x01\x00", 9))},
             {"a shell zone past Input",
              frame(11, shell(std::string("\x03\x00\x00\x00", 4), noMarks, std::string("\x00\x00", 2)))},
             {"a click mode of 3",
              frame(11, shell(std::string("\x00\x03\x00\x00", 4), noMarks, std::string("\x00\x00", 2)))},
             {"an unknown click bit",
              frame(11, shell(std::string("\x00\x08\x00\x00", 4), noMarks, std::string("\x00\x00", 2)))},
             {"a region id past the next one",
              frame(11, shell(std::string(4, '\0'), noMarks, std::string("\x01\x01\x01\x00\x00\x00\x00\x00", 8)))},
             {"an unknown shell fact",
              frame(11, shell(std::string(4, '\0'), noMarks, std::string("\x00\x00", 2), std::string("\x10\x00", 2)))},
             {"shell facts cut short",
              frame(11, shell(std::string(4, '\0'), noMarks, std::string("\x00\x00", 2), std::string("\x04\x06", 2)))},
             {"a prompt redraw of 2",
              frame(11, shell(std::string("\x00\x00\x00\x02", 4), noMarks, std::string("\x00\x00", 2)))},
             {"a shell mark that is valid twice",
              frame(11, shell(std::string(4, '\0'), std::string("\x00\x00\x00\x02", 4), std::string("\x00\x00", 2)))},
             {"a shell mark past the last row id",
              frame(11,
                    shell(std::string(4, '\0'), std::string("\x00\x00\x00\x01", 4) + past + std::string(1, '\0'),
                          std::string("\x00\x00", 2)))},
             {"a region of kind 3",
              frame(11, shell(std::string(4, '\0'), noMarks, std::string("\x02\x01\x01\x03\x00\x00\x00\x00", 8)))},
             {"a region with an unknown flag",
              frame(11, shell(std::string(4, '\0'), noMarks, std::string("\x02\x01\x01\x10\x00\x00\x00\x00", 8)))},
             {"a region past the last row id",
              frame(11,
                    shell(std::string(4, '\0'), noMarks,
                          std::string("\x02\x01\x01\x00", 4) + past + std::string(3, '\0')))},
             {"a reset past the last row id",
              frame(4, std::string(1, '\0') + varint(20) + varint(4) + past + std::string(1, '\0'))},
             {"history past the last row id", frame(8, std::string(2, '\0') + past + std::string(1, '\0'))},
             {"a lost flag of 2", frame(15, std::string("\x02\x00", 2))},
             {"a varint of more than 64 bits",
              frame(15, std::string("\x00\x80\x80\x80\x80\x80\x80\x80\x80\x80\x02", 11))},
             {"a status kind past Auth", frame(12, std::string("\x01\x00\x00\x7f\x01\x00\x00\x00\x01", 9))},
             {"status records out of order",
              frame(12,
                    std::string("\x02\x01\x62\x00\x00\x01\x00\x00\x00\x01\x01\x61\x00\x00\x01\x00\x00\x00\x01", 19))},
             {"a status record twice",
              frame(12,
                    std::string("\x02\x01\x61\x00\x00\x01\x00\x00\x00\x01\x01\x61\x00\x00\x01\x00\x00\x00\x01", 19))},
             {"a status id with a control character",
              frame(12, std::string("\x01\x01\x07\x00\x00\x01\x00\x00\x00\x01", 10))},
             {"a context remote byte of 2", frame(13, std::string("\x01\x01\x61\x02\x00\x00\x00\x00\x00\x00\x00", 11))},
             {"a context without an id", frame(13, std::string("\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00", 10))},
             {"two contexts of iTerm2",
              frame(13,
                    std::string("\x02\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00", 19))},
             {"more contexts than the most", frame(13, varint(ShellContexts::MaxDepth + 1))},
             {"an extra cursor past the last column",
              frame(14, std::string(10, '\0') + "\x01\x00" + varint(Screen::MaxColumns) + "\x01")},
             {"a status state past Error", frame(12, std::string("\x01\x00\x05\x00\x01\x00\x00\x00\x01", 9))},
             {"a progress past 100", frame(12, std::string("\x01\x00\x01\x00\xca\x01\x00\x00\x00\x01", 10))},
             {"an extra cursor of shape 4",
              frame(14, std::string("\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x04", 14))},
             {"an extra cursor color mode 3",
              frame(14, std::string("\x03\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00", 11))},
             {"a modifyOtherKeys of 3", frame(1, std::string("\x00\x03\x00\x00\x00\x00", 6))},
             {"a kitty keyboard flag past the last", frame(1, std::string("\x00\x00\x00\x00\x20\x00", 6))},
             {"a title with a control character", frame(3, std::string("\x01\x07\x00", 3))},
             {"a title that is not UTF-8", frame(3, std::string("\x01\xff\x00", 3))},
             {"a title with a bidirectional control", frame(3, std::string("\x03\xe2\x80\xae\x00", 5))},
             {"a title with a line separator", frame(3, std::string("\x03\xe2\x80\xa8\x00", 5))},
             {"a directory with a line feed", frame(3, std::string("\x00\x02/\n", 4))},
             {"a directory with DEL", frame(3, std::string("\x00\x02/\x7f", 4))},
             {"a directory longer than the terminal takes",
              frame(3,
                    std::string(1, '\0') + varint(Terminal::MaxWorkingDirectory + 1)
                        + std::string(Terminal::MaxWorkingDirectory + 1, 'a'))},
         }) {
        // A refused frame leaves a reader unfit to judge the next: each case
        // has its own.
        StateReader reader;
        Terminal replica(20, 4, p.replicaHost);
        std::string why;
        EXPECT_FALSE(reader.apply(replica, bytes, &why)) << name;
        EXPECT_FALSE(why.empty()) << name;
    }
}

TEST(StateSync, NothingChangedIsNoFrame)
{
    Pair p(20, 4, 10);
    p.source.feed("x");
    ASSERT_TRUE(p.sync());
    EXPECT_EQ(p.update(), "");
    // One changed cell sends its row, not the screen.
    p.source.feed("y");
    const std::string frame = p.update();
    EXPECT_FALSE(frame.empty());
    EXPECT_LT(frame.size(), 200u);
    ASSERT_TRUE(p.reader.apply(p.replica, frame, nullptr));
    EXPECT_EQ(differs(p.source, p.replica), "");
}

// A screen with a color for each cell, as DOOM-fire draws it: each style
// goes once, rows whose styles come in another order still mean the same,
// and a frame that repeats them sends nothing.
TEST(StateSync, RowsOfManyStylesGoOnceAndRepeatNothing)
{
    Pair p(40, 6, 0);
    ASSERT_TRUE(p.sync());
    std::string screen = "\x1b[H";
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 40; ++x) {
            // Colors that repeat in a row, in another order on each row.
            const int color = (x * (y + 3) + y * 7) % 23;
            screen += "\x1b[48;5;" + std::to_string(color) + "m ";
        }
        if (y < 5)
            screen += "\r\n";
    }
    p.source.feed(screen);
    const std::string frame = p.update();
    ASSERT_FALSE(frame.empty());
    ASSERT_TRUE(p.reader.apply(p.replica, frame, nullptr));
    EXPECT_EQ(differs(p.source, p.replica), "");
    // The same cells again: no row differs, and the frame tells only that
    // the text was written (ContentTag).
    p.source.feed(screen);
    const std::string again = p.update();
    EXPECT_LT(again.size(), 40u);
    ASSERT_TRUE(p.reader.apply(p.replica, again, nullptr));
    // One cell with a color that the rows used before: only its row goes.
    p.source.feed("\x1b[3;5H\x1b[48;5;1m ");
    const std::string one = p.update();
    EXPECT_FALSE(one.empty());
    EXPECT_LT(one.size(), 200u);
    ASSERT_TRUE(p.reader.apply(p.replica, one, nullptr));
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, ARowOfShortTextSendsItsTextNotItsBlanks)
{
    // A wide screen of short lines, as a flood of output fills it: a row
    // sends its cells up to the last one that is not blank, and a cell of
    // the default style takes one byte besides its character.
    Pair p(212, 59, 0);
    ASSERT_TRUE(p.sync());
    for (int i = 0; i < 58; ++i)
        p.source.feed("line " + std::to_string(i % 10) + "\r\n");
    p.source.feed("end");
    const std::string frame = p.update();
    EXPECT_LT(frame.size(), 59u * 24u);
    ASSERT_TRUE(p.reader.apply(p.replica, frame, nullptr));
    EXPECT_EQ(differs(p.source, p.replica), "");
    // The cells after the text are the screen's blanks in the replica too.
    EXPECT_EQ(p.replica.screen().row(0).size(), 212);
}

TEST(StateSync, AHistoryRowOfTextSendsItsBytes)
{
    // Rows of plain text that scroll into the history go as their bytes,
    // one for each cell, and the replica keeps them as text too.
    Pair p(80, 4, 1000);
    ASSERT_TRUE(p.sync());
    std::string text;
    for (int i = 0; i < 200; ++i)
        text += "plain history row " + std::to_string(i) + " of text\r\n";
    p.source.feed(text);
    std::size_t bytes = 0;
    for (int guard = 0; guard < 1000; ++guard) {
        const std::string frame = p.update();
        if (frame.empty() && !p.writer.pending())
            break;
        bytes += frame.size();
        ASSERT_TRUE(p.reader.apply(p.replica, frame, nullptr));
    }
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_LT(bytes, text.size() + 200u * 8u);
    const AfterglowVt::Screen& history = p.replica.primaryScreen();
    ASSERT_GE(history.historySize(), 190u);
    EXPECT_TRUE(history.absoluteRow(0).hasText());
}

TEST(StateSync, AScreenRowKeepsItsColoredBlanksAtTheEnd)
{
    // Blanks that an erase gave a background color are not the blanks that
    // a row leaves out at its end.
    Pair p(30, 4, 0);
    p.source.feed("ab\x1b[44m\x1b[K\x1b[0m\r\ncd   \r\n\x1b[41m\x1b[2K\x1b[0m");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, TheCellsOfAStyleRunHoldAReferenceEach)
{
    // The replica takes the id of a run's style once, and a reference for
    // each cell of the run: rows that go again or get cleared release them
    // all, and no style stays behind or goes too early.
    Pair p(40, 6, 0);
    const std::size_t blank = p.replica.screen().styles().liveCount();
    p.source.feed("\x1b[31mredredred\x1b[32mgreengreen\x1b[31mred\x1b[0m\r\n");
    p.source.feed("\x1b[1;34mbold blue run of cells\x1b[0m plain\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(p.replica.screen().styles().liveCount(), p.source.screen().styles().liveCount());
    // The first row again, with one cell less of each run.
    p.source.feed("\x1b[1;1H\x1b[31mredred\x1b[32mgreen\x1b[0m\x1b[K");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(p.replica.screen().styles().liveCount(), p.source.screen().styles().liveCount());
    p.source.feed("\x1b[2J");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(p.replica.screen().styles().liveCount(), blank);
}

TEST(StateSync, ScrollingFillsTheHistoryInSmallFrames)
{
    Pair p(40, 10, 500, 1024);
    for (int i = 0; i < 300; ++i) {
        p.source.feed("line " + std::to_string(i) + " \x1b[3" + std::to_string(i % 8) + "mcolor\x1b[0m\r\n");
        if (i % 37 == 0) {
            ASSERT_TRUE(p.sync());
        }
    }
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_GT(p.frames, 10);
}

TEST(StateSync, ALateReplicaGetsTheScreenFirstThenTheHistory)
{
    Pair p(40, 8, 1000, 4096);
    for (int i = 0; i < 600; ++i)
        p.source.feed("history line " + std::to_string(i) + "\r\n");
    p.source.feed("on screen");
    // The first frame shows the screen, before the history is complete.
    const std::string first = p.update();
    ASSERT_TRUE(p.reader.apply(p.replica, first, nullptr));
    EXPECT_TRUE(p.writer.pending());
    EXPECT_LT(p.replica.primaryScreen().historySize(), p.source.primaryScreen().historySize());
    EXPECT_EQ(rowText(p.replica, 7), "on screen");
    // Output that arrives during the backfill lands in order too.
    p.source.feed("\r\nmore\r\nand more\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, AScreenLargerThanTheBudgetGoesInSeveralFrames)
{
    // Each cell carries combining marks, so the visible rows alone are far
    // past the budget: no frame may be much larger than it.
    Pair p(60, 20, 0, 4096);
    std::string row;
    for (int x = 0; x < 59; ++x)
        row += "a\xcc\x81\xcc\x82\xcc\x83";
    for (int y = 0; y < 20; ++y)
        p.source.feed(row + (y < 19 ? "\r\n" : ""));
    std::size_t largest = 0;
    int frames = 0;
    for (int guard = 0; guard < 1000; ++guard) {
        const std::string frame = p.update();
        if (frame.empty() && !p.writer.pending())
            break;
        ++frames;
        largest = std::max(largest, frame.size());
        std::string error;
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
    }
    EXPECT_GT(frames, 1);
    // The budget and one row, which always goes.
    EXPECT_LT(largest, p.budget + row.size() + 512);
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, RowsThatAFrameLeftOutGoFirstInTheNext)
{
    // The top rows change before every frame and fill its budget: a row
    // further down that changed once still goes in the next frame or so,
    // not only once the top rows rest.
    Pair p(30, 20, 0, 1500);
    std::string marks;
    for (int x = 0; x < 25; ++x)
        marks += "a\xcc\x81\xcc\x82\xcc\x83";
    ASSERT_TRUE(p.sync());
    p.source.feed("\x1b[20;1Hbottom");
    bool reached = false;
    for (int frame = 0; frame < 6 && !reached; ++frame) {
        for (int y = 1; y <= 10; ++y)
            p.source.feed("\x1b[" + std::to_string(y) + ";1H" + std::to_string(frame) + marks);
        const std::string update = p.update();
        std::string error;
        ASSERT_TRUE(p.reader.apply(p.replica, update, &error)) << error;
        reached = rowText(p.replica, 19).starts_with("bottom");
    }
    EXPECT_TRUE(reached);
}

TEST(StateSync, EachSynchronizedUpdateReachesTheReplica)
{
    // An update that ends and the next that begins between two frames: the
    // replica sees the mode on in both, and still learns that a new update
    // began, so that its renderer gives it a timeout of its own.
    Pair p(20, 4, 0);
    p.source.feed("\x1b[?2026h");
    ASSERT_TRUE(p.sync());
    const std::uint64_t first = p.replica.synchronizedOutputSerial();
    EXPECT_TRUE(p.replica.modes().synchronizedOutput);
    p.source.feed("x\x1b[?2026l\x1b[?2026h");
    ASSERT_TRUE(p.sync());
    EXPECT_TRUE(p.replica.modes().synchronizedOutput);
    EXPECT_EQ(p.replica.synchronizedOutputSerial(), p.source.synchronizedOutputSerial());
    EXPECT_NE(p.replica.synchronizedOutputSerial(), first);
}

TEST(StateSync, AlternateScreenAndBack)
{
    Pair p(30, 6, 50);
    p.source.feed("primary text\r\n");
    ASSERT_TRUE(p.sync());
    p.source.feed("\x1b[?1049h\x1b[2J\x1b[Hfull screen app\x1b[3;5Hthere");
    ASSERT_TRUE(p.sync());
    EXPECT_TRUE(p.replica.modes().altScreen);
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.source.feed("\x1b[?1049l");
    ASSERT_TRUE(p.sync());
    EXPECT_FALSE(p.replica.modes().altScreen);
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, AResizeStartsTheScreenOver)
{
    Pair p(40, 8, 200);
    for (int i = 0; i < 60; ++i)
        p.source.feed("a fairly long line number " + std::to_string(i) + "\r\n");
    ASSERT_TRUE(p.sync());
    p.source.resize(25, 8, 0, 0);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.source.resize(25, 12, 0, 0);
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, ClearedAndDroppedHistory)
{
    Pair p(30, 5, 40, 1024);
    for (int i = 0; i < 100; ++i)
        p.source.feed("x" + std::to_string(i) + "\r\n");
    ASSERT_TRUE(p.sync());
    // Many more rows than the history holds, between two frames: the rows
    // that scrolled out before a frame could carry them leave a gap.
    for (int i = 0; i < 400; ++i)
        p.source.feed("y" + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.source.feed("\x1b[3J");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.primaryScreen().historySize(), 0u);
    EXPECT_EQ(differs(p.source, p.replica), "");
}

// The packers of the writer and the replica hold history rows while frames
// come: rows that scroll, a gap, a clear, a resize and history that catches
// up. The replica gives its rows to its packer at the end of each frame, as
// the window does. Both sides hold every cell.
TEST(StateSync, AReplicaPacksItsHistoryWhileFramesCome)
{
    for (const std::size_t budget : {std::size_t(2048), std::size_t(1) << 20}) {
        Pair p(40, 6, 3000, budget, 700);
        std::mt19937 rng(budget % 7);
        int line = 0;
        std::string error;
        for (int step = 0; step < 60; ++step) {
            const int op = std::uniform_int_distribution<int>(0, 9)(rng);
            if (op < 7) {
                const int count = std::uniform_int_distribution<int>(1, 900)(rng);
                for (int i = 0; i < count; ++i, ++line)
                    p.source.feed("\x1b[3" + std::to_string(line % 8) + "m#" + std::to_string(line)
                                  + " \xe7\x95\x8c\x1b[0m e\xcc\x81\r\n");
            } else if (op == 7) {
                p.source.feed("\x1b[3J");
            } else {
                p.source.resize(std::uniform_int_distribution<int>(20, 50)(rng), 6, 8, 16);
            }
            // Some frames wait: rows scroll out of the writer's history
            // before they go.
            if (op % 2 == 0) {
                for (int guard = 0; guard < 100000; ++guard) {
                    const std::string frame = p.update();
                    if (frame.empty() && !p.writer.pending())
                        break;
                    ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
                    p.replica.flushHistoryPacking();
                }
            }
        }
        ASSERT_TRUE(p.sync(&error)) << error;
        p.source.finishHistoryPacking();
        p.replica.finishHistoryPacking();
        const Screen& replica = p.replica.primaryScreen();
        const Screen& source = p.source.primaryScreen();
        ASSERT_GT(replica.historySize(), 0u);
        // The replica keeps the newest rows: each as the writer has it.
        ASSERT_GE(replica.rowsDropped(), source.rowsDropped());
        for (std::size_t i = 0; i < replica.totalRows(); ++i) {
            const std::size_t at = std::size_t(replica.rowsDropped() - source.rowsDropped()) + i;
            ASSERT_EQ(rowText(replica, replica.absoluteRow(i)), rowText(source, source.absoluteRow(at)))
                << "budget " << budget << " row " << i;
            const Row& row = replica.absoluteRow(i);
            EXPECT_TRUE(i >= replica.historySize() || row.hasText() || row.cells.empty()) << i;
        }
    }
}

TEST(StateSync, AReplicaWithLessHistoryKeepsTheNewestRows)
{
    // A window whose Terminal.scrollback is lower than the daemon's.
    Pair p(30, 4, 300, 2048, 50);
    for (int i = 0; i < 280; ++i)
        p.source.feed("row " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const Screen& replica = p.replica.primaryScreen();
    ASSERT_EQ(replica.historySize(), 50u);
    EXPECT_EQ(rowText(replica, replica.absoluteRow(0)), "row 227");
    EXPECT_EQ(rowText(replica, replica.absoluteRow(49)), "row 276");
    EXPECT_EQ(differs(p.source.screen(), p.replica.screen(), "x").find("history"), 3u);
}

// A held frame frees the pixels of an image that the program deleted while
// they went: a pane that nobody sees keeps no image that went.
TEST(StateSync, AHeldFrameLetsGoOfAnImageThatWent)
{
    std::string error;
    Pair p(30, 8, 100, 8192);
    p.source.resize(30, 8, 10, 20);
    ASSERT_TRUE(p.sync(&error)) << error;
    // Larger than a frame: its pixels go in parts.
    p.source.feed(apc("a=T,f=32,s=100,v=100,i=50,C=1,q=2", rgba(100, 100, 1, 2, 3)));
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    const auto& images = p.source.graphics(false).images();
    ASSERT_EQ(images.size(), 1u);
    const std::weak_ptr<const AfterglowVt::ImageFrame> frame = images.begin()->second.frames.front();
    p.source.feed(apc("a=d,d=I,i=50,q=2"));
    ASSERT_TRUE(p.reader.apply(p.replica, p.writer.updateHeld(p.source), &error)) << error;
    EXPECT_TRUE(frame.expired());
    // The replica drops its part of the frame with the next update().
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.reader.frames(), 0u);
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
}

// A read marks the text as the terminal has it: the frames that carry it
// mark it sent, also while the program writes more rows than they carry.
TEST(StateSync, AMarkOfTheTextIsReachedWhileRowsKeepComing)
{
    std::string error;
    Pair p(30, 6, 5000, 2048);
    for (int i = 0; i < 50; ++i)
        p.source.feed("old " + std::to_string(i) + "\r\n");
    ASSERT_TRUE(p.sync(&error)) << error;
    // Held: the rows that come meanwhile wait.
    for (int i = 0; i < 300; ++i)
        p.source.feed("held " + std::to_string(i) + "\r\n");
    ASSERT_TRUE(p.reader.apply(p.replica, p.writer.updateHeld(p.source), &error)) << error;
    EXPECT_FALSE(p.writer.textMarked());
    p.writer.markText();
    EXPECT_FALSE(p.writer.textMarked());
    const std::uint64_t marked = p.source.primaryScreen().rowsDropped() + p.source.primaryScreen().historySize();
    int frames = 0;
    for (int line = 0; !p.writer.textMarked(); ++line) {
        ASSERT_LT(++frames, 1000) << "the mark is never reached";
        ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
        // More rows than a frame of 2 KiB carries: the history never
        // catches up while they come.
        for (int i = 0; i < 200; ++i)
            p.source.feed("new " + std::to_string(line) + "." + std::to_string(i) + "\r\n");
    }
    EXPECT_TRUE(p.writer.pending());
    // Every row that the terminal had at the mark is in the replica.
    EXPECT_TRUE(p.reader.received(p.replica.primaryScreen().rowsDropped(), marked - 1));
    const std::string all = p.replica.text(Terminal::TextScope::All);
    for (int i = 0; i < 300; ++i)
        EXPECT_NE(all.find("held " + std::to_string(i) + "\n"), std::string::npos) << i;
    // A new mark waits for the rows that came since.
    p.writer.markText();
    EXPECT_FALSE(p.writer.textMarked());
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_TRUE(p.writer.textMarked());
    // A reset forgets the mark.
    p.writer.reset();
    EXPECT_FALSE(p.writer.textMarked());
}

TEST(StateSync, RandomOutputStaysEqual)
{
    // Text, styles, links, wide and combining characters, scrolling, margins,
    // erasures, insertions, the alternate screen, modes and colors, at random.
    // Images too, with their placements, frames and animations, which those
    // move, erase and reset. Some frames are held, as for a pane that nobody
    // sees, and reads mark the text.
    const std::string pixels = AfterglowProto::base64Encode(rgba(2, 2, 10, 20, 30));
    // Larger than the state frames of every run: it comes in parts.
    const std::string large = AfterglowProto::base64Encode(rgba(40, 40, 40, 50, 60));
    const std::vector<std::string> pieces = {
        "abc",
        "hello world ",
        "\r\n",
        "\n",
        "\r",
        "\t",
        "\b",
        "\xe4\xb8\xad",
        "e\xcc\x81",
        "\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd",
        "\x1b[1m",
        "\x1b[0m",
        "\x1b[3%dm",
        "\x1b[4%dm",
        "\x1b[38;5;%dm",
        "\x1b[48;2;%d;40;50m",
        "\x1b[7m",
        "\x1b[4:2m",
        "\x1b[%d;%dH",
        "\x1b[%dA",
        "\x1b[%dC",
        "\x1b[K",
        "\x1b[1K",
        "\x1b[2J",
        "\x1b[J",
        "\x1b[%dL",
        "\x1b[%dM",
        "\x1b[%d@",
        "\x1b[%dP",
        "\x1b[%dX",
        "\x1b[%dS",
        "\x1b[%dT",
        "\x1b[2;%dr",
        "\x1b[r",
        "\x1b\x4d",
        "\x1b\x44",
        "\x1b\x37",
        "\x1b\x38",
        "\x1b[?1049h",
        "\x1b[?1049l",
        "\x1b[?47h",
        "\x1b[?47l",
        "\x1b[?25l",
        "\x1b[?25h",
        "\x1b[?1000h",
        "\x1b[?1006h",
        "\x1b[?2004h",
        "\x1b[?7l",
        "\x1b[?7h",
        "\x1b]8;;https://x/%d\x1b\\",
        "\x1b]8;;\x1b\\",
        "\x1b]4;%d;rgb:10/20/30\x1b\\",
        "\x1b]2;title %d\x1b\\",
        "\x1b#6",
        "\x1b#3",
        "\x1b]66;s=2;ab\x1b\\",
        "\x1b[3J",
        "\x1b[%d q",
        "\x1b\x63",
        // What a frame carries besides the screens: shell marks, program
        // status, contexts, extra cursors, and scrolls of a region with
        // margins.
        "\x1b]133;A;click_events=1\x1b\\$ ",
        "\x1b]133;B\x1b\\",
        "\x1b]133;C\x1b\\",
        "\x1b]133;D;%d\x1b\\",
        "\x1b]133;D;-%d\x1b\\",
        // Marks with no text, which change only the flags of a row.
        "\x1b]133;A\x1b\\",
        "\x1b]1337;SetMark\x07",
        "\x1b]7501;id=j%d:state=working:progress=%d\x1b\\",
        "\x1b]7501;state=done\x1b\\",
        "\x1b]7501;id=j%d:state=blocked:kind=question\x1b\\",
        "\x1b]3008;start=c%d;type=shell;user=u;hostname=h\x1b\\",
        "\x1b]3008;end=c%d\x1b\\",
        "\x1b]1337;RemoteHost=u@far%d\x07",
        "\x1b[>%d;2:%d:%d q",
        "\x1b[>0;4 q",
        "\x1b[>40;2:%d:0:0 q",
        "\x1b[?69h\x1b[2;%ds",
        "\x1b[?69l",
        "\x1b_Ga=T,f=32,s=2,v=2,i=%d,q=2;" + pixels + "\x1b\\",
        "\x1b_Ga=p,i=%d,q=2\x1b\\",
        "\x1b_Ga=d,d=I,i=%d,q=2\x1b\\",
        "\x1b_Ga=T,f=32,s=40,v=40,i=%d,q=2;" + large + "\x1b\\",
        "\x1b_Ga=f,f=32,s=2,v=2,i=%d,q=2;" + pixels + "\x1b\\",
        "\x1b_Ga=a,i=%d,s=3,q=2\x1b\\",
        "\x1b_Ga=d,d=A,q=2\x1b\\",
        "\x1bPq#1;2;100;0;0#1~~\x1b\\",
        // The colours that programs set, reset, save and restore.
        "\x1b]21;transparent_background_color1=red@-1\x1b\\",
        "\x1b]21;transparent_background_color2=#102030@0.5\x1b\\",
        "\x1b]21;transparent_background_color%d=#a0b0c0\x1b\\",
        "\x1b]21;transparent_background_color1=\x1b\\",
        "\x1b]10;rgb:%d/f/f\x1b\\",
        "\x1b]11;rgb:%d/0/0\x1b\\",
        "\x1b]17;rgb:%d/20/30\x1b\\",
        "\x1b]19;rgb:%d/40/50\x1b\\",
        "\x1b]110\x1b\\",
        "\x1b]111\x1b\\",
        "\x1b]112\x1b\\",
        "\x1b]117\x1b\\",
        "\x1b]119\x1b\\",
        "\x1b]104;%d\x1b\\",
        "\x1b[#P",
        "\x1b[#Q",
        "\x1b]30001\x1b\\",
        "\x1b]30101\x1b\\",
        // Clicks on the command line, kitty's unscroll and DECCARA.
        "\x1b]133;A;click_events=2\x1b\\> ",
        "\x1b]133;A;k=s\x1b\\> ",
        "\x1b]133;A;special_key=1\x1b\\$ ",
        "\x1b[%d+T",
        "\x1b[2;1;%d;%d;1;4:3;3%d$r",
    };
    for (unsigned seed = 1; seed <= 60; ++seed) {
        std::mt19937 rng(seed);
        Pair p(20 + int(rng() % 40), 4 + int(rng() % 12), rng() % 3 ? 60 : 0, 256 + rng() % 4096);
        // A cell size, as a window measures it: images need one.
        p.source.resize(p.source.cols(), p.source.rows(), 10, 20);
        // A run of held frames now and then, of up to 50 steps.
        int heldSteps = 0;
        bool marked = false;
        // The rows of the main screen that the mark took at the next
        // update(): its history from the floor, and the rows that were
        // visible then, in stable ids. Checked once, when textMarked() turns
        // true, while newer rows may still wait.
        bool markWanted = false;
        bool markChecked = true;
        std::uint64_t markFloor = 0;
        std::uint64_t markLast = 0;
        std::uint64_t markEpoch = 0;
        std::uint64_t markRewinds = 0;
        const auto takeMark = [&] {
            if (!markWanted)
                return;
            markWanted = false;
            markChecked = false;
            const AfterglowVt::Screen& s = p.source.primaryScreen();
            markFloor = s.rowsDropped();
            markLast = s.rowsDropped() + s.historySize() + std::uint64_t(s.rows()) - 1;
            markEpoch = s.layoutEpoch();
            markRewinds = s.historyRewinds();
        };
        // A read takes the text that the mark took: the replica has every
        // row of it, unless a reflow or a reset numbered the rows anew since,
        // history rows came back to the screen and its last rows went, or
        // the replica's history let them go.
        const auto checkMark = [&] {
            if (markChecked || !p.writer.textMarked())
                return std::string();
            markChecked = true;
            if (p.source.primaryScreen().layoutEpoch() != markEpoch)
                return std::string();
            if (p.source.primaryScreen().historyRewinds() != markRewinds)
                return std::string();
            const std::uint64_t first = std::max(markFloor, p.replica.primaryScreen().rowsDropped());
            if (first > markLast || p.reader.received(first, markLast))
                return std::string();
            return "rows " + std::to_string(first) + " to " + std::to_string(markLast) + " of the mark did not come";
        };
        for (int step = 0; step < 1500; ++step) {
            std::string piece = pieces[rng() % pieces.size()];
            for (std::size_t at; (at = piece.find("%d")) != std::string::npos;)
                piece.replace(at, 2, std::to_string(rng() % 20));
            p.source.feed(piece);
            if (heldSteps == 0 && rng() % 60 == 0)
                heldSteps = 1 + int(rng() % 50);
            if (rng() % 40 == 0) {
                p.writer.markText();
                marked = true;
                markWanted = true;
            }
            if (rng() % 5 == 0) {
                // One frame, which may leave the pixels of an image half sent
                // when the next output replaces it. A held one keeps the
                // scrolls for the next update().
                std::string error;
                if (heldSteps == 0)
                    takeMark();
                const std::string frame = heldSteps > 0 ? p.writer.updateHeld(p.source) : p.update();
                ASSERT_TRUE(p.reader.apply(p.replica, frame, &error))
                    << "seed " << seed << " step " << step << ": " << error;
                const std::string mark = checkMark();
                ASSERT_TRUE(mark.empty()) << "seed " << seed << " step " << step << ": " << mark;
            }
            // Also in a run of held frames: the next update() takes the size.
            if (step == 700)
                p.source.resize(15 + int(rng() % 40), 3 + int(rng() % 10), 10, 20);
            if (heldSteps > 0) {
                --heldSteps;
                continue;
            }
            if (rng() % 9 == 0) {
                std::string error;
                takeMark();
                ASSERT_TRUE(p.sync(&error)) << "seed " << seed << " step " << step << ": " << error;
                // Nothing waits: the text of the last mark went.
                ASSERT_TRUE(!marked || p.writer.textMarked()) << "seed " << seed << " step " << step;
                const std::string mark = checkMark();
                ASSERT_TRUE(mark.empty()) << "seed " << seed << " step " << step << ": " << mark;
                const std::string d = differs(p.source, p.replica);
                ASSERT_TRUE(d.empty()) << "seed " << seed << " step " << step << ": " << d;
                const std::string images = imagesDiffer(p.source, p.replica);
                ASSERT_TRUE(images.empty()) << "seed " << seed << " step " << step << ": " << images;
            }
        }
    }
}

TEST(StateSync, ReaderRefusesBrokenFrames)
{
    Pair p(20, 4, 10);
    p.source.feed("\x1b[31mred\x1b[0m\r\nmore");
    const std::string frame = p.update();
    ASSERT_FALSE(frame.empty());
    std::string error;
    {
        StateReader reader;
        std::string bad = frame;
        bad[0] = char(99);
        EXPECT_FALSE(reader.apply(p.replica, bad, &error));
        EXPECT_NE(error.find("99"), std::string::npos) << error;
    }
    {
        StateReader reader;
        EXPECT_FALSE(reader.apply(p.replica, frame.substr(0, frame.size() / 2), &error));
    }
    {
        StateReader reader;
        EXPECT_FALSE(reader.apply(p.replica, std::string("\x01\x63\x00", 3), &error));
        EXPECT_NE(error.find("unknown"), std::string::npos) << error;
    }
    // Random damage: refused or applied, never a crash or a leak (the
    // sanitizer build runs this too).
    std::mt19937 rng(7);
    for (int i = 0; i < 2000; ++i) {
        std::string bad = frame;
        for (int k = 0; k < 1 + int(rng() % 4); ++k)
            bad[1 + rng() % (bad.size() - 1)] = char(rng());
        RecordingHost host;
        Terminal replica(20, 4, host, withScrollback(10));
        StateReader reader;
        reader.apply(replica, bad, &error);
        // The same reader takes the first frame of a writer that starts
        // over, which gives the replica everything again.
        StateWriter writer;
        EXPECT_TRUE(reader.apply(replica, writer.update(p.source, p.budget), &error)) << error;
        EXPECT_EQ(differs(p.source, replica), "");
    }
}

TEST(StateSync, ReaderRefusesALinkWithoutAUri)
{
    RecordingHost host;
    Terminal replica(20, 4, host);
    StateReader reader;
    // The version, then a links section of the primary screen: one link,
    // number 1, with an empty URI and an empty id.
    const std::string frame("\x01\x06\x05\x00\x01\x01\x00\x00", 8);
    std::string error;
    EXPECT_FALSE(reader.apply(replica, frame, &error));
    EXPECT_NE(error.find("link"), std::string::npos) << error;
}

TEST(StateSync, ASizedBlockKeepsItsLongText)
{
    // OSC 66 with w= puts all of its text in one block: more codepoints than
    // one cell keeps.
    Pair p(40, 4, 20, 1024);
    p.source.feed("\x1b]66;w=2;" + std::string(300, 'x') + "\x1b\\\r\n");
    const Screen& source = p.source.screen();
    ASSERT_GT(source.graphemeExtra(source.row(0), 0).size(), 64u);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    // In the history, and for a replica that starts late.
    p.source.feed("\n\n\n\n\n");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.writer.reset();
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, AFlattenedBlockKeepsItsTextOnANarrowerScreen)
{
    // A width change turns a block into one plain cell with all of its text:
    // more than the new width gives a block.
    Pair p(200, 4, 20);
    p.source.feed("\x1b]66;w=2;" + std::string(3000, 'x') + "\x1b\\");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    p.source.resize(40, 4, 0, 0);
    const Screen& source = p.source.screen();
    ASSERT_GT(source.graphemeExtra(source.row(0), 0).size(), 40u * Screen::MaxGraphemeExtra);
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, AHistoryRowLargerThanTheBudgetStillGoes)
{
    // A late replica gets the history newest first. Each of these rows
    // takes more bytes than a frame may have, so one row goes in each frame.
    Pair p(200, 4, 30, 512);
    for (int i = 0; i < 20; ++i) {
        std::string line;
        for (int x = 0; x < 200; ++x)
            line += "\x1b[3" + std::to_string(x % 8) + "m" + char('a' + x % 26);
        p.source.feed(line + "\x1b[0m\r\n");
    }
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, TheDefinitionsOfHistoryRowsCountInTheBudget)
{
    // Each history row has a link of its own, with a long URI.
    Pair p(30, 4, 100, 4096);
    for (int i = 0; i < 40; ++i) {
        p.source.feed("\x1b]8;;https://example.com/" + std::string(1000, char('a' + i % 26)) + std::to_string(i)
                      + "\x1b\\link\x1b]8;;\x1b\\\r\n");
    }
    // A frame passes the budget by the bytes of its first row at most, and
    // never by the definitions of a row: its link counts before it goes.
    std::size_t largest = 0;
    for (int guard = 0; guard < 1000; ++guard) {
        const std::string frame = p.update();
        if (frame.empty() && !p.writer.pending())
            break;
        largest = std::max(largest, frame.size());
        std::string error;
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
    }
    EXPECT_FALSE(p.writer.pending());
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_LE(largest, p.budget + 512);
}

TEST(StateSync, AScrolledBackViewStaysOnItsRows)
{
    Pair p(30, 5, 200);
    for (int i = 0; i < 50; ++i)
        p.source.feed("line " + std::to_string(i) + "\r\n");
    ASSERT_TRUE(p.sync());
    p.source.scrollViewport(10);
    p.replica.scrollViewport(10);
    const Screen& replica = p.replica.screen();
    const std::string top = rowText(replica, replica.absoluteRow(replica.viewportTop()));
    for (int i = 0; i < 3; ++i)
        p.source.feed("more " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(replica.viewportOffset(), p.source.screen().viewportOffset());
    EXPECT_EQ(rowText(replica, replica.absoluteRow(replica.viewportTop())), top);
    // More rows than the history holds: the view ends on the oldest row, as
    // it does in the terminal that parsed them.
    for (int i = 0; i < 300; ++i)
        p.source.feed("flood\r\n");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(replica.viewportOffset(), p.source.screen().viewportOffset());
    EXPECT_EQ(differs(p.source, p.replica), "");
}

// An unscroll starts the replica's screen over, and its history comes again:
// a view scrolled back goes back to its rows, as the source's stays on them.
TEST(StateSync, AScrolledBackViewStaysOnItsRowsOverAnUnscroll)
{
    for (const std::size_t budget : {std::size_t(1) << 20, std::size_t(600)}) {
        SCOPED_TRACE(budget);
        Pair p(30, 5, 200, budget);
        for (int i = 0; i < 50; ++i)
            p.source.feed("line " + std::to_string(i) + "\r\n");
        std::string error;
        ASSERT_TRUE(p.sync(&error)) << error;
        p.source.scrollViewport(10);
        p.replica.scrollViewport(10);
        const Screen& replica = p.replica.screen();
        const std::string top = rowText(replica, replica.absoluteRow(replica.viewportTop()));
        p.source.feed("\x1b[3+T");
        ASSERT_TRUE(p.sync(&error)) << error;
        EXPECT_EQ(p.source.screen().viewportOffset(), 7u);
        EXPECT_EQ(replica.viewportOffset(), p.source.screen().viewportOffset());
        EXPECT_EQ(rowText(replica, replica.absoluteRow(replica.viewportTop())), top);
        EXPECT_EQ(differs(p.source, p.replica), "");
    }
}

// A second unscroll before the history came again from the first: the view
// still goes back to its top row, not to the bottom or to the oldest row that
// had come.
TEST(StateSync, AScrolledBackViewStaysOnItsRowsOverTwoUnscrolls)
{
    // A budget that leaves rows of the first unscroll for later frames.
    Pair p(30, 5, 200, 200);
    for (int i = 0; i < 50; ++i)
        p.source.feed("line " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    p.source.scrollViewport(10);
    p.replica.scrollViewport(10);
    const Screen& replica = p.replica.screen();
    const std::string top = rowText(replica, replica.absoluteRow(replica.viewportTop()));
    p.source.feed("\x1b[3+T");
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    ASSERT_NE(rowText(replica, replica.absoluteRow(replica.viewportTop())), top);
    p.source.feed("\x1b[3+T");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.source.screen().viewportOffset(), 4u);
    EXPECT_EQ(replica.viewportOffset(), p.source.screen().viewportOffset());
    EXPECT_EQ(rowText(replica, replica.absoluteRow(replica.viewportTop())), top);
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, MarginsRemoteHostsLargeExitCodesAndPendingWraps)
{
    Pair p(20, 6, 100);
    p.source.feed("\n\n\n\n\n\n\n\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    p.replicaHost.scrolls.clear();
    p.sourceHost.scrolls.clear();
    // A scroll within left and right margins moves part of each row.
    p.source.feed("\x1b[?69h\x1b[2;10s\x1b[2;4r\x1b[S\x1b[?69l\x1b[r");
    ASSERT_EQ(p.sourceHost.scrolls.size(), 1u);
    ASSERT_FALSE(p.sourceHost.scrolls[0].second.fullWidth);
    // An iTerm2 host, an exit code of two varint bytes (the terminal keeps
    // none below 0), and a mark one past the last column, after a full row.
    p.source.feed("\x1b]1337;RemoteHost=user@far\x07");
    p.source.feed("\x1b]133;A\x1b\\" + std::string(20, 'x')
                  + "\x1b]133;B\x1b\\\r\n\x1b]133;C\x1b\\out\r\n\x1b]133;D;200\x1b\\");
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_EQ(p.replicaHost.scrolls.size(), 1u);
    const RegionScroll& theirs = p.sourceHost.scrolls[0].second;
    const RegionScroll& ours = p.replicaHost.scrolls[0].second;
    EXPECT_EQ(ours.left, theirs.left);
    EXPECT_EQ(ours.right, theirs.right);
    EXPECT_FALSE(ours.fullWidth);
    ASSERT_EQ(p.replica.contexts().stack().size(), 1u);
    EXPECT_TRUE(p.replica.contexts().stack()[0].iterm2RemoteHost);
    const auto regions = p.replica.semanticRegions();
    ASSERT_FALSE(regions.empty());
    EXPECT_EQ(regions.back().exitCode, std::optional<int>(200));
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, TheReplicaNumbersItsRowsAsTheWriterWhileTheHistoryCatchesUp)
{
    // A budget of a few rows: the history comes over many frames.
    Pair p(20, 4, 1000, 600);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    for (int i = 0; i < 300; ++i)
        p.source.feed("line " + std::to_string(i) + "\r\n");
    p.source.feed("\x1b]133;A\x1b\\$ \x1b]133;B\x1b\\\x1b[1;3r\x1b[3;1H\n\x1b[r\x1b[4;1H");
    const auto firstVisible = [](const Terminal& t) {
        const Screen& s = t.primaryScreen();
        return s.rowsDropped() + s.historySize();
    };
    bool lagged = false;
    for (int guard = 0; guard < 10000; ++guard) {
        const std::string frame = p.update();
        if (frame.empty() && !p.writer.pending())
            break;
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
        lagged = lagged || p.writer.pending();
        // Every row has the writer's id at every frame: the marks and the
        // scroll name the rows that they name in the source.
        ASSERT_EQ(firstVisible(p.replica), firstVisible(p.source)) << "frame " << guard;
    }
    EXPECT_TRUE(lagged);
    ASSERT_FALSE(p.replicaHost.scrolls.empty());
    EXPECT_EQ(p.replicaHost.scrolls.back().second.top, p.sourceHost.scrolls.back().second.top);
    EXPECT_EQ(differs(p.source, p.replica), "");
}

// History rows that come back to the screen (kitty's unscroll) take ids that
// the replica has as history, or still waits for: it starts over, in the
// same numbering, so that the window keeps what it holds by row id.
TEST(StateSync, AnUnscrollStartsTheReplicasRowsOverInTheSameNumbering)
{
    // Unscrolled while the history still comes, a few rows a frame.
    Pair p(20, 4, 1000, 600);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    for (int i = 0; i < 300; ++i)
        p.source.feed("line " + std::to_string(i) + "\r\n");
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    const std::uint64_t epoch = p.replica.primaryScreen().layoutEpoch();
    p.source.feed("\x1b[3+T");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(p.replica.primaryScreen().layoutEpoch(), epoch);
    // Unscrolled, then written over and scrolled back between two frames:
    // the ids are those of before, and their rows hold other text.
    p.source.feed("\x1b[H\x1b[2Knew a\r\n\x1b[2Knew b\x1b[4;1H\n\n");
    ASSERT_TRUE(p.sync(&error)) << error;
    p.source.feed("\x1b[2+T\x1b[H\x1b[2Kother a\r\n\x1b[2Kother b\x1b[4;1H\n\n");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(p.replica.primaryScreen().layoutEpoch(), epoch);
}

TEST(StateSync, ANewLayoutNumbersTheReplicasRowsAnew)
{
    Pair p(30, 5, 100);
    p.source.feed("one\r\ntwo\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    // Narrower and back between two frames: the source's rows have new ids,
    // and the replica's size is the same as before.
    const std::uint64_t before = p.replica.primaryScreen().layoutEpoch();
    p.source.resize(25, 5, 0, 0);
    p.source.resize(30, 5, 0, 0);
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_NE(p.replica.primaryScreen().layoutEpoch(), before);
    // A change of height keeps every id: what the window keeps by id stays.
    const std::uint64_t kept = p.replica.primaryScreen().layoutEpoch();
    p.source.resize(30, 8, 0, 0);
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(p.replica.primaryScreen().layoutEpoch(), kept);
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, RowsOfLinksNeverMakeAFrameTooLarge)
{
    // Each cell its own link without an id: a row's definitions are far
    // more than the budget of a frame, on the visible rows of both screens
    // and on the newest history row.
    Pair p(60, 4, 100, 16 * 1024);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const auto heavyRow = [](char c) {
        std::string row;
        for (int i = 0; i < 40; ++i)
            row += "\x1b]8;;https://example.com/" + std::string(1500, c) + "\x1b\\" + c + "\x1b]8;;\x1b\\";
        return row;
    };
    p.source.feed("\x1b[?1049h" + heavyRow('z') + "\x1b[?1049l");
    for (int i = 0; i < 6; ++i)
        p.source.feed(heavyRow(char('a' + i)) + "\r\n");
    std::size_t largest = 0;
    for (int guard = 0; guard < 1000; ++guard) {
        const std::string frame = p.update();
        if (frame.empty() && !p.writer.pending())
            break;
        largest = std::max(largest, frame.size());
        ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << error;
    }
    EXPECT_FALSE(p.writer.pending());
    // The budget and one row's own bytes, not its links.
    EXPECT_LE(largest, p.budget + 1024);
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.source.feed("\x1b[?1049h");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, AReplicaThatKeepsLessHistoryGetsNoOlderRows)
{
    const auto bytes = [](std::size_t replicaHistory) {
        Pair p(20, 4, 1000, 1 << 20, 10);
        p.writer.setReplicaHistory(replicaHistory);
        for (int i = 0; i < 500; ++i)
            p.source.feed("row " + std::to_string(i) + "\r\n");
        std::size_t total = 0;
        for (int guard = 0; guard < 1000; ++guard) {
            const std::string frame = p.update();
            if (frame.empty() && !p.writer.pending())
                break;
            total += frame.size();
            std::string error;
            if (!p.reader.apply(p.replica, frame, &error))
                return std::size_t(0);
        }
        // The replica keeps the newest rows either way.
        const Screen& s = p.replica.primaryScreen();
        if (s.historySize() != 10
            || s.rowsDropped() + 10
                != p.source.primaryScreen().rowsDropped() + p.source.primaryScreen().historySize()) {
            return std::size_t(0);
        }
        return total;
    };
    const std::size_t limited = bytes(10);
    const std::size_t all = bytes(~std::size_t(0));
    ASSERT_NE(limited, 0u);
    ASSERT_NE(all, 0u);
    EXPECT_LT(limited * 4, all);
}

namespace {

/// Asks for every page of the replica's absent rows, a few at a time, and
/// applies the frames that bring them.
bool fetchAllPages(Pair& p, std::string* error)
{
    const Screen& s = p.replica.primaryScreen();
    for (std::size_t index = 0; index < s.absentRows();) {
        const std::uint64_t id = s.rowsDropped() + index;
        const std::uint64_t first = id - id % Screen::PageRows;
        if (p.reader.pageWanted(first))
            p.writer.requestPage(first);
        if (!p.sync(error))
            return false;
        if (!p.reader.pagesArrived()) {
            *error = "a page did not come";
            return false;
        }
        index = std::size_t(first + Screen::PageRows - s.rowsDropped());
    }
    return true;
}

} // namespace

// The window keeps fewer history rows than the daemon: the replica counts
// the others as absent rows, with the writer's stable ids, and they come in
// pages when the window asks.
TEST(StateSync, AReplicaCountsTheRowsThatItDoesNotKeepAndFetchesTheirPages)
{
    Pair p(20, 4, 1000);
    p.writer.setReplicaHistory(10);
    p.reader.setFetchesPages(true);
    for (int i = 0; i < 700; ++i)
        p.source.feed("\x1b[3" + std::to_string(i % 8) + "mrow " + std::to_string(i) + "\x1b[0m\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const Screen& source = p.source.primaryScreen();
    const Screen& replica = p.replica.primaryScreen();
    ASSERT_EQ(replica.historySize(), source.historySize());
    ASSERT_EQ(replica.rowsDropped(), source.rowsDropped());
    EXPECT_EQ(replica.absentRows(), source.historySize() - 10);
    EXPECT_FALSE(replica.rowPresent(0));
    EXPECT_EQ(replica.absoluteRow(0).size(), 0);
    // The rows that it keeps are the writer's.
    for (std::size_t i = replica.absentRows(); i < replica.totalRows(); ++i)
        ASSERT_EQ(rowText(replica, replica.absoluteRow(i)), rowText(source, source.absoluteRow(i))) << i;
    // A request waits for its answer: the same page is not asked twice.
    ASSERT_TRUE(p.reader.pageWanted(256));
    EXPECT_FALSE(p.reader.pageWanted(256));
    p.writer.requestPage(256);
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_TRUE(p.reader.pagesArrived());
    for (std::size_t id = 256; id < 512; ++id) {
        const auto index = std::size_t(id - replica.rowsDropped());
        ASSERT_TRUE(replica.rowPresent(index)) << id;
        ASSERT_EQ(rowText(replica, replica.absoluteRow(index)), rowText(source, source.absoluteRow(index))) << id;
    }
    // With every page, the replica is the writer's terminal, the styles of
    // its rows too.
    ASSERT_TRUE(fetchAllPages(p, &error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

// A replica that fetches no pages, such as a restored pane, starts its
// history at the oldest row that the writer sends: it has no absent rows.
TEST(StateSync, AReplicaThatFetchesNoPagesHasNoAbsentRows)
{
    Pair p(20, 4, 1000);
    p.writer.setReplicaHistory(10);
    for (int i = 0; i < 700; ++i)
        p.source.feed("row " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const Screen& replica = p.replica.primaryScreen();
    EXPECT_EQ(replica.historySize(), 10u);
    EXPECT_EQ(replica.absentRows(), 0u);
    EXPECT_EQ(replica.rowsDropped() + 10,
              p.source.primaryScreen().rowsDropped() + p.source.primaryScreen().historySize());
}

// The newest rows that the replica keeps become absent rows as the output
// goes on, and the rows that the writer drops leave the replica, with the
// pages that held them.
TEST(StateSync, KeptRowsBecomeAbsentAndDroppedRowsLeaveWithTheirPages)
{
    Pair p(20, 4, 600);
    p.writer.setReplicaHistory(50);
    p.reader.setFetchesPages(true);
    for (int i = 0; i < 400; ++i)
        p.source.feed("row " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_TRUE(fetchAllPages(p, &error)) << error;
    for (int i = 400; i < 1000; ++i)
        p.source.feed("row " + std::to_string(i) + "\r\n");
    ASSERT_TRUE(p.sync(&error)) << error;
    const Screen& source = p.source.primaryScreen();
    const Screen& replica = p.replica.primaryScreen();
    ASSERT_EQ(replica.historySize(), 600u);
    ASSERT_EQ(replica.rowsDropped(), source.rowsDropped());
    EXPECT_EQ(replica.absentRows(), 550u);
    // No page of the rows before is left: they all went.
    for (std::size_t i = 0; i < replica.absentRows(); ++i)
        ASSERT_FALSE(replica.rowPresent(i)) << i;
    ASSERT_TRUE(fetchAllPages(p, &error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

// A request whose screen starts over before its answer: the answer fills
// the rows of the new layout, which the replica numbers as the writer does,
// and the replica asks again for what it wants.
TEST(StateSync, APageAskedBeforeAResizeFillsTheRowsOfTheNewLayout)
{
    Pair p(20, 4, 1000);
    p.writer.setReplicaHistory(10);
    p.reader.setFetchesPages(true);
    for (int i = 0; i < 700; ++i)
        p.source.feed("row " + std::to_string(i) + " of a long line\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_TRUE(p.reader.pageWanted(0));
    p.writer.requestPage(0);
    // A new width rewraps the rows: the stable ids name other rows now.
    p.source.resize(30, 4, 0, 0);
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_TRUE(p.reader.pagesArrived());
    const Screen& source = p.source.primaryScreen();
    const Screen& replica = p.replica.primaryScreen();
    ASSERT_EQ(replica.rowsDropped(), source.rowsDropped());
    for (std::size_t i = 0; i < replica.totalRows(); ++i) {
        if (replica.rowPresent(i)) {
            ASSERT_EQ(rowText(replica, replica.absoluteRow(i)), rowText(source, source.absoluteRow(i))) << i;
        }
    }
    ASSERT_TRUE(fetchAllPages(p, &error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

// A screen holds at most Screen::MaxPages pages: the one farthest from the
// view goes, and its rows read as blank rows again.
TEST(StateSync, TheReplicaKeepsTheNearestPages)
{
    Pair p(20, 4, 20000);
    p.writer.setReplicaHistory(10);
    p.reader.setFetchesPages(true);
    for (int i = 0; i < 12000; ++i)
        p.source.feed("row " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const Screen& replica = p.replica.primaryScreen();
    const std::size_t pages = Screen::MaxPages + 8;
    for (std::size_t page = 0; page < pages; ++page) {
        ASSERT_TRUE(p.reader.pageWanted(page * Screen::PageRows));
        p.writer.requestPage(page * Screen::PageRows);
        ASSERT_TRUE(p.sync(&error)) << error;
    }
    std::size_t present = 0;
    for (std::size_t i = 0; i < pages * Screen::PageRows; ++i)
        present += replica.rowPresent(i) ? 1 : 0;
    EXPECT_EQ(present, Screen::MaxPages * Screen::PageRows);
    // The view is at the bottom: the oldest pages went.
    EXPECT_FALSE(replica.rowPresent(0));
    EXPECT_TRUE(replica.rowPresent(pages * Screen::PageRows - 1));
}

// Pages that stream through the screen, as a search reads them, while the
// view is at the top: the pages near the view stay, and of the others the
// page that came first goes, not the newest that the reader still needs.
TEST(StateSync, PagesThatStreamPastTheViewLeaveInTheOrderThatTheyCame)
{
    Pair p(20, 4, 20000);
    p.writer.setReplicaHistory(10);
    p.reader.setFetchesPages(true);
    for (int i = 0; i < 12000; ++i)
        p.source.feed("row " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    const Screen& replica = p.replica.primaryScreen();
    p.replica.scrollViewport(long(replica.historySize()));
    ASSERT_EQ(replica.viewportTop(), 0u);
    const std::size_t pages = Screen::MaxPages + 8;
    for (std::size_t page = 0; page < pages; ++page) {
        ASSERT_TRUE(p.reader.pageWanted(page * Screen::PageRows));
        p.writer.requestPage(page * Screen::PageRows);
        ASSERT_TRUE(p.sync(&error)) << error;
        // The newest page is there as soon as it came.
        ASSERT_TRUE(replica.rowsPresent(page * Screen::PageRows, (page + 1) * Screen::PageRows - 1)) << page;
    }
    EXPECT_EQ(replica.viewportTop(), 0u);
    // The page that the view shows stays, and pages 1 to 8 went.
    EXPECT_TRUE(replica.rowsPresent(0, Screen::PageRows - 1));
    for (std::size_t page = 1; page <= 8; ++page)
        EXPECT_FALSE(replica.rowPresent(page * Screen::PageRows)) << page;
    EXPECT_TRUE(replica.rowsPresent(9 * Screen::PageRows, pages * Screen::PageRows - 1));
}

// A replica whose writer is gone forgets its absent rows: the rows that it
// keeps stay with their stable ids.
TEST(StateSync, AReplicaForgetsItsAbsentRows)
{
    Pair p(20, 4, 1000);
    p.writer.setReplicaHistory(10);
    p.reader.setFetchesPages(true);
    for (int i = 0; i < 700; ++i)
        p.source.feed("row " + std::to_string(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    ASSERT_TRUE(p.reader.pageWanted(256));
    p.writer.requestPage(256);
    ASSERT_TRUE(p.sync(&error)) << error;
    const Screen& replica = p.replica.primaryScreen();
    const Screen& source = p.source.primaryScreen();
    p.replica.scrollViewport(long(replica.historySize()));
    const std::uint64_t newest = replica.rowsDropped() + replica.totalRows();
    const std::uint64_t generation = p.replica.generation();
    p.reader.forgetAbsentRows(p.replica);
    EXPECT_NE(p.replica.generation(), generation);
    EXPECT_TRUE(p.reader.pagesArrived());
    EXPECT_EQ(replica.absentRows(), 0u);
    EXPECT_EQ(replica.historySize(), 10u);
    EXPECT_EQ(replica.rowsDropped() + replica.totalRows(), newest);
    EXPECT_LE(replica.viewportOffset(), replica.historySize());
    for (std::size_t i = 0; i < replica.totalRows(); ++i) {
        const std::size_t at = std::size_t(replica.rowsDropped() - source.rowsDropped()) + i;
        ASSERT_EQ(rowText(replica, replica.absoluteRow(i)), rowText(source, source.absoluteRow(at))) << i;
    }
}

TEST(StateSync, ThePromptRedrawOfAResizeReachesTheReplica)
{
    Pair p(30, 5, 100);
    p.source.feed("\x1b]133;A;redraw=1\x1b\\$ \x1b]133;B\x1b\\");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    p.source.resize(25, 5, 0, 0);
    ASSERT_TRUE(p.source.promptRedrawPending());
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_TRUE(p.replica.promptRedrawPending());
    p.source.feed("\x1b]133;A;redraw=1\x1b\\$ \x1b]133;B\x1b\\");
    ASSERT_FALSE(p.source.promptRedrawPending());
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_FALSE(p.replica.promptRedrawPending());
}

TEST(StateSync, AFrameThatFailsLateTellsTheHostNothing)
{
    Pair p(20, 4, 10);
    ASSERT_TRUE(p.sync());
    p.source.feed("\x1b]7501;state=done\x1b\\\x1b]3008;start=a;type=shell\x1b\\");
    std::string frame = p.update();
    ASSERT_FALSE(frame.empty());
    // A section of no known type after the status and the contexts.
    frame += std::string("\x63\x00", 2);
    const int statusChanges = p.replicaHost.statusChanges;
    const int contextChanges = p.replicaHost.contextChanges;
    std::string error;
    EXPECT_FALSE(p.reader.apply(p.replica, frame, &error));
    EXPECT_EQ(p.replicaHost.statusChanges, statusChanges);
    EXPECT_EQ(p.replicaHost.contextChanges, contextChanges);
}

TEST(StateSync, BadModesLeaveTheModesAndTheScreen)
{
    Pair p(20, 4, 10);
    ASSERT_TRUE(p.sync());
    p.source.feed("\x1b[?1049h");
    const std::string frame = p.update();
    // The modes section first, its serial cut off.
    ASSERT_GE(frame.size(), 4u);
    ASSERT_EQ(frame[1], char(1));
    const std::size_t length = std::uint8_t(frame[2]);
    ASSERT_LT(length, 0x80u);
    std::string cut = frame.substr(0, 1) + char(1) + char(length - 1) + frame.substr(3, length - 1);
    std::string error;
    EXPECT_FALSE(p.reader.apply(p.replica, cut, &error));
    EXPECT_FALSE(p.replica.modes().altScreen);
    EXPECT_EQ(&p.replica.screen(), &p.replica.primaryScreen());
}

TEST(StateSync, TheReaderTellsOutputFromHistoryThatCatchesUp)
{
    Pair p(20, 4, 1000, 400);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    for (int i = 0; i < 200; ++i)
        p.source.feed("line\r\n");
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    EXPECT_TRUE(p.reader.screenChanged());
    ASSERT_TRUE(p.writer.pending());
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    EXPECT_FALSE(p.reader.screenChanged());
}

TEST(StateSync, LinksWithoutAnIdStayApartOnTheReplica)
{
    // Each OSC 8 without an id is a link of its own, also with the same URI.
    // Rows that go, and new links in the places that their links freed, must
    // not make two of the writer's links one link of the replica's.
    Pair p(20, 4, 0);
    std::string error;
    const auto links = [](int count) {
        std::string row;
        for (int i = 0; i < count; ++i)
            row += "\x1b]8;;https://same\x1b\\x\x1b]8;;\x1b\\";
        return row;
    };
    p.source.feed(links(4) + "\r\n" + links(4));
    ASSERT_TRUE(p.sync(&error)) << error;
    for (int round = 0; round < 3; ++round) {
        p.source.feed("\x1b[1;1H\x1b[2K" + links(3) + "\x1b[2;1H\x1b[2K" + links(2));
        ASSERT_TRUE(p.sync(&error)) << error;
        // One writer link for each replica link, and the other way round.
        std::map<std::uint32_t, std::uint32_t> writerToReplica;
        std::map<std::uint32_t, std::uint32_t> replicaToWriter;
        const Screen& a = p.source.screen();
        const Screen& b = p.replica.screen();
        for (int y = 0; y < a.rows(); ++y) {
            for (int x = 0; x < a.cols(); ++x) {
                const std::uint32_t theirs = a.styles().get(a.row(y).at(x).styleId()).link;
                const std::uint32_t ours = b.styles().get(b.row(y).at(x).styleId()).link;
                if (!theirs)
                    continue;
                ASSERT_NE(ours, 0u) << "round " << round << " row " << y << " cell " << x;
                EXPECT_EQ(writerToReplica.emplace(theirs, ours).first->second, ours) << "round " << round;
                EXPECT_EQ(replicaToWriter.emplace(ours, theirs).first->second, theirs) << "round " << round;
            }
        }
    }
}

TEST(StateSync, TheReaderTellsWhichRowsCame)
{
    // Output longer than the screen: it starts in the history and ends on
    // the screen.
    Pair p(20, 4, 1000, 300);
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    for (int i = 0; i < 200; ++i)
        p.source.feed("line " + std::to_string(i) + "\r\n");
    const auto firstVisible = [&] {
        return p.replica.primaryScreen().rowsDropped() + p.replica.primaryScreen().historySize();
    };
    // While the history comes: the rows above the screen did not.
    ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    EXPECT_FALSE(p.reader.received(firstVisible() - 5, firstVisible() + 1));
    EXPECT_TRUE(p.reader.received(firstVisible(), firstVisible() + 1));
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_TRUE(p.reader.received(firstVisible() - 5, firstVisible() + 1));
    EXPECT_TRUE(p.reader.received(p.replica.primaryScreen().rowsDropped(), firstVisible()));

    // A new replica gets the screen first, then the history newest first:
    // the older rows are still to come.
    p.writer.reset();
    Terminal late(20, 4, p.replicaHost, withScrollback(1000));
    StateReader reader;
    ASSERT_TRUE(reader.apply(late, p.writer.update(p.source, 300), &error)) << error;
    ASSERT_TRUE(p.writer.pending());
    const std::uint64_t oldest = p.source.primaryScreen().rowsDropped();
    const std::uint64_t visible = late.primaryScreen().rowsDropped() + late.primaryScreen().historySize();
    EXPECT_FALSE(reader.received(oldest, visible));
    EXPECT_TRUE(reader.received(visible, visible + 1));
    // Once the older rows came, all of them did.
    for (int guard = 0; guard < 1000 && p.writer.pending(); ++guard) {
        ASSERT_TRUE(reader.apply(late, p.writer.update(p.source, 300), &error)) << error;
    }
    ASSERT_FALSE(p.writer.pending());
    EXPECT_TRUE(reader.received(oldest, visible));

    // A replica that keeps less history than the writer has drops the older
    // rows as they come, and still hears of the last one.
    p.writer.reset();
    Terminal small(20, 4, p.replicaHost, withScrollback(50));
    StateReader smallReader;
    for (int guard = 0; guard < 1000; ++guard) {
        const std::string frame = p.writer.update(p.source, 300);
        if (frame.empty() && !p.writer.pending())
            break;
        ASSERT_TRUE(smallReader.apply(small, frame, &error)) << error;
    }
    EXPECT_EQ(small.primaryScreen().historySize(), 50u);
    EXPECT_TRUE(smallReader.received(small.primaryScreen().rowsDropped(), visible));
}

// rowsPending() counts the rows of the screen alone: history and the pixels
// of images that wait for later frames do not count.
TEST(StateSync, RowsPendingLeavesOutHistoryAndImages)
{
    std::string error;
    {
        // A screen that does not fit a frame: its rows wait.
        Pair p(400, 50, 0, 4096);
        std::string text;
        for (int row = 0; row < 50; ++row)
            text += std::string(400, char('a' + row % 26));
        p.source.feed(text);
        ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
        EXPECT_TRUE(p.writer.rowsPending());
        ASSERT_TRUE(p.sync(&error)) << error;
        EXPECT_FALSE(p.writer.rowsPending());
        // The same on the alternate screen.
        std::string other = "\x1b[?1049h";
        for (int row = 0; row < 50; ++row)
            other += std::string(400, char('z' - row % 26));
        p.source.feed(other);
        ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
        EXPECT_TRUE(p.writer.rowsPending());
    }
    {
        // History that waits for later frames.
        Pair p(30, 8, 1000, 4096);
        for (int i = 0; i < 600; ++i)
            p.source.feed("line " + std::to_string(i) + "\r\n");
        ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
        EXPECT_TRUE(p.writer.pending());
        EXPECT_FALSE(p.writer.rowsPending());
    }
    {
        // An image larger than a frame.
        Pair p(30, 8, 100, 8192);
        p.source.resize(30, 8, 10, 20);
        ASSERT_TRUE(p.sync(&error)) << error;
        p.source.feed(apc("a=T,f=32,s=100,v=100,i=50,C=1,q=2", rgba(100, 100, 1, 2, 3)));
        ASSERT_TRUE(p.reader.apply(p.replica, p.update(), &error)) << error;
        EXPECT_TRUE(p.writer.pending());
        EXPECT_FALSE(p.writer.rowsPending());
    }
}

// A replica that nobody sees takes what its host shows of a pane that it does
// not draw (the title, the directory, the status, the shell's marks) as it
// changes, and no rows. The screens, the history, the images and the region
// scrolls catch up at the next update(), as the terminal has them then.
TEST(StateSync, AHeldFrameLeavesTheScreensForTheNextUpdate)
{
    std::string error;
    Pair p(30, 6, 100);
    p.source.resize(30, 6, 10, 20);
    p.source.feed("before");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_FALSE(p.writer.screensHeld());
    p.replicaHost.scrolls.clear();
    p.source.feed("\x1b[2;4r\x1b[S\x1b[r\x1b[6;1H");
    for (int i = 0; i < 20; ++i)
        p.source.feed("\r\nflood " + std::to_string(i));
    p.source.feed(apc("a=T,f=32,s=2,v=2,i=7,q=2", rgba(2, 2, 255, 0, 0)));
    p.source.feed("\x1b]2;building\x07\x1b]7;file:///tmp\x07\x1b]7501;state=working:progress=40\x1b\\\x1b]133;A\x07");
    const std::string held = p.writer.updateHeld(p.source);
    ASSERT_FALSE(held.empty());
    ASSERT_TRUE(p.reader.apply(p.replica, held, &error)) << error;
    EXPECT_FALSE(p.reader.screenChanged());
    EXPECT_TRUE(p.writer.screensHeld());
    EXPECT_EQ(p.replica.title(), "building");
    EXPECT_EQ(p.replica.workingDirectory(), "file:///tmp");
    EXPECT_EQ(statusDiffers(p.source, p.replica), "");
    EXPECT_EQ(p.replica.semanticRegions().size(), p.source.semanticRegions().size());
    // The screen as it was, without the image and the scroll.
    EXPECT_EQ(rowText(p.replica, 0), "before");
    EXPECT_EQ(p.replica.primaryScreen().historySize(), 0u);
    EXPECT_TRUE(p.replica.graphics().images().empty());
    EXPECT_TRUE(p.replicaHost.scrolls.empty());
    // Output that changes nothing of those sections makes a held frame that
    // says only that the text changed. With no change, none comes.
    p.source.feed("\r\nmore");
    const std::string more = p.writer.updateHeld(p.source);
    ASSERT_FALSE(more.empty());
    ASSERT_TRUE(p.reader.apply(p.replica, more, &error)) << error;
    EXPECT_EQ(p.writer.updateHeld(p.source), "");
    // The next update() sends the screens as they are, with the scrolls
    // that the caller kept.
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_FALSE(p.writer.screensHeld());
    EXPECT_EQ(differs(p.source, p.replica), "");
    EXPECT_EQ(imagesDiffer(p.source, p.replica), "");
    EXPECT_EQ(p.replicaHost.scrolls.size(), 1u);

    // A writer whose first frame is held: the screens and the images start at
    // its first update(), which leaves out the scrolls before it, as for any
    // new replica.
    Pair q(30, 6, 100);
    q.source.resize(30, 6, 10, 20);
    q.source.feed("text" + apc("a=T,f=32,s=2,v=2,i=9,q=2", rgba(2, 2, 0, 0, 255))
                  + "\x1b]2;first\x07\x1b[2;4r\x1b[S\x1b[r");
    EXPECT_TRUE(q.writer.screensHeld());
    ASSERT_TRUE(q.reader.apply(q.replica, q.writer.updateHeld(q.source), &error)) << error;
    EXPECT_EQ(q.replica.title(), "first");
    EXPECT_EQ(q.replica.cols(), 20);
    EXPECT_TRUE(q.writer.screensHeld());
    ASSERT_TRUE(q.sync(&error)) << error;
    EXPECT_EQ(differs(q.source, q.replica), "");
    EXPECT_EQ(imagesDiffer(q.source, q.replica), "");
    EXPECT_TRUE(q.replicaHost.scrolls.empty());
}

TEST(StateSync, TheFramesKeepTheirBytes)
{
    // The bytes of the frames for a fixed run of text output: styles that
    // drop out with the history and come back under the same ids, links,
    // wide and combining characters, sized blocks, line sizes, margins and
    // the alternate screen, in budgets that make rows wait. The writer can
    // find the changed rows another way, but the frames stay the same bytes
    // and the replica the same terminal. Change the digest only with a
    // change of the format, or of the style ids that the terminal gives (an
    // SGR interns the pen when a cell takes it, not at once).
    const std::vector<std::string> pieces = {
        "abc ",
        "hello world ",
        "\r\n",
        "\n",
        "\r",
        "\t",
        "\b",
        "\xe4\xb8\xad",
        "e\xcc\x81",
        "\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd",
        "\x1b[1m",
        "\x1b[0m",
        "\x1b[7m",
        "\x1b[4:3m",
        "\x1b]8;;https://example.com/a\x1b\\",
        "\x1b]8;id=b;https://example.com/b\x1b\\",
        "\x1b]8;;\x1b\\",
        "\x1b[K",
        "\x1b[2J",
        "\x1b[L",
        "\x1b[M",
        "\x1b[2@",
        "\x1b[2P",
        "\x1b[S",
        "\x1b[T",
        "\x1b[2;4r",
        "\x1b[r",
        "\x1b#6",
        "\x1b#3",
        "\x1b]66;s=2;ab\x1b\\",
        "\x1b]133;A\x1b\\$ ",
        "\x1b[?1049h",
        "\x1b[?1049l",
        "\x1b[?7l",
        "\x1b[?7h",
    };
    std::uint64_t digest = 1469598103934665603ull;
    const auto add = [&digest](std::string_view bytes) {
        for (const char c : bytes) {
            digest ^= std::uint8_t(c);
            digest *= 1099511628211ull;
        }
    };
    std::size_t bytes = 0;
    for (unsigned seed = 1; seed <= 20; ++seed) {
        std::mt19937 rng(seed);
        // One value at a time: the arguments of a call have no order.
        const std::size_t budget = 256 + rng() % 4096;
        const int rows = 4 + int(rng() % 12);
        const int cols = 20 + int(rng() % 40);
        Pair p(cols, rows, 20, budget);
        for (int step = 0; step < 400; ++step) {
            const std::uint32_t pick = rng();
            const std::uint32_t value = rng();
            switch (pick % 4) {
            case 0:
                p.source.feed("\x1b[3" + std::to_string(value % 8) + ";48;5;" + std::to_string(value % 256) + "m");
                break;
            case 1:
                p.source.feed("\x1b[" + std::to_string(1 + value % 16) + ";" + std::to_string(1 + (value >> 8) % 60)
                              + "H");
                break;
            default:
                p.source.feed(pieces[value % pieces.size()]);
                break;
            }
            if (rng() % 3 != 0)
                continue;
            const std::string frame = p.update();
            add(std::to_string(frame.size()));
            add(frame);
            bytes += frame.size();
            std::string error;
            ASSERT_TRUE(p.reader.apply(p.replica, frame, &error)) << "seed " << seed << ": " << error;
        }
        std::string error;
        ASSERT_TRUE(p.sync(&error)) << "seed " << seed << ": " << error;
        EXPECT_EQ(differs(p.source, p.replica), "") << "seed " << seed;
    }
    EXPECT_EQ(bytes, 297128u);
    EXPECT_EQ(digest, 17328488543820923580u);
}

TEST(StateSync, ARowThatLostItsGraphemesIsNotSentAgain)
{
    // A combining mark leaves the row a map of graphemes, which stays empty
    // after the cell is written again. The row then encodes as the replica
    // has it: no row goes, as after any other change that was undone.
    const auto frameAfter = [](const std::string& change) {
        Pair p(20, 4, 10);
        p.source.feed("ab\x1b[1;1H");
        std::string error;
        EXPECT_TRUE(p.sync(&error)) << error;
        p.source.feed(change + "\x1b[1;1Ha\x1b[1;1H");
        return p.update();
    };
    EXPECT_EQ(frameAfter("e\xcc\x81"), frameAfter("x"));
}

namespace {

/// The bytes of a frame with every row of @p source's screen and no history:
/// what one frame cost when each scroll sent the screen again.
std::size_t screenBytes(const Terminal& source)
{
    StateWriter writer;
    writer.setReplicaHistory(0);
    return writer.update(source, std::size_t(1) << 20).size();
}

/// A row of colored words that differs for each @p n.
std::string coloredLine(int n)
{
    std::string line;
    for (int word = 0; word < 6; ++word)
        line += "\x1b[3" + std::to_string((n + word) % 8) + "mword" + std::to_string(n * 6 + word) + " ";
    return line + "\x1b[0m";
}

/// Applies one frame of @p p, which must be smaller than @p most bytes.
::testing::AssertionResult smallFrame(Pair& p, std::size_t most)
{
    const std::string frame = p.update();
    if (frame.size() >= most)
        return ::testing::AssertionFailure() << "a frame of " << frame.size() << " bytes, not under " << most;
    std::string error;
    if (!p.reader.apply(p.replica, frame, &error))
        return ::testing::AssertionFailure() << error;
    if (const std::string d = differs(p.source, p.replica); !d.empty())
        return ::testing::AssertionFailure() << d;
    return ::testing::AssertionSuccess();
}

} // namespace

TEST(StateSync, RowsThatScrollIntoTheHistoryDoNotGoAgain)
{
    Pair p(60, 20, 500);
    for (int i = 0; i < 40; ++i)
        p.source.feed(coloredLine(i) + "\r\n");
    ASSERT_TRUE(p.sync());
    const std::size_t screen = screenBytes(p.source);
    // One new row: the replica moves its rows up, and the row that left the
    // screen is its newest history row. Only the new row goes.
    for (int i = 40; i < 50; ++i) {
        p.source.feed(coloredLine(i) + "\r\n");
        ASSERT_TRUE(smallFrame(p, screen / 8)) << "row " << i;
    }
    // Five rows at once.
    for (int i = 50; i < 55; ++i)
        p.source.feed(coloredLine(i) + "\r\n");
    ASSERT_TRUE(smallFrame(p, screen / 3));
    // More rows than the screen has between two frames: the rows that were
    // never on the replica's screen come as history rows.
    for (int i = 55; i < 100; ++i)
        p.source.feed(coloredLine(i) + "\r\n");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, ARowThatChangedBeforeItScrolledGoesAsAHistoryRow)
{
    Pair p(40, 6, 100);
    for (int i = 0; i < 12; ++i)
        p.source.feed(coloredLine(i) + "\r\n");
    ASSERT_TRUE(p.sync());
    std::string error;
    // The top row changes, then leaves the screen: the replica's copy of it
    // is old, and the history brings the new one.
    p.source.feed("\x1b[1;1Hchanged\x1b[6;1H\r\nnew");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    // The second of three rows that leave changes: the first goes from the
    // replica's screen, the others from the history.
    p.source.feed("\x1b[2;1Hchanged too\x1b[6;1H\r\n\r\n\r\nlast");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    // A row that changes back to the text that the replica has is no change.
    p.source.feed("\x1b[1;1Hx\x1b[1;1H" + std::string(1, rowText(p.replica, 0).front()) + "\x1b[6;1H\r\nmore");
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
}

TEST(StateSync, ARegionThatScrollsCopiesTheRowsThatTheReplicaHas)
{
    Pair p(60, 20, 500);
    // A status row at the top and at the bottom, and a region between them.
    p.source.feed("top status\x1b[20;1Hbottom status\x1b[2;19r\x1b[2;1H");
    for (int i = 0; i < 18; ++i)
        p.source.feed(coloredLine(i) + (i < 17 ? "\r\n" : ""));
    ASSERT_TRUE(p.sync());
    const std::size_t screen = screenBytes(p.source);
    // Up: the region's rows move, and the status rows stay.
    for (int i = 18; i < 24; ++i) {
        p.source.feed("\r\n" + coloredLine(i));
        ASSERT_TRUE(smallFrame(p, screen / 8)) << "row " << i;
    }
    // Down (reverse index at the top of the region).
    for (int i = 24; i < 28; ++i) {
        p.source.feed("\x1b[2;1H\x1bM" + coloredLine(i) + "\x1b[19;1H");
        ASSERT_TRUE(smallFrame(p, screen / 8)) << "row " << i;
    }
    // Lines inserted and deleted in the middle of the region.
    // The blank rows that they leave are new rows.
    p.source.feed("\x1b[8;1H\x1b[2L\x1b[12;1H\x1b[3M");
    ASSERT_TRUE(smallFrame(p, screen / 4));
    // Nothing went into the history.
    EXPECT_EQ(p.replica.primaryScreen().historySize(), 0u);
}

TEST(StateSync, TheAlternateScreenMovesItsRowsToo)
{
    Pair p(60, 20, 500);
    for (int i = 0; i < 30; ++i)
        p.source.feed(coloredLine(i) + "\r\n");
    p.source.feed("\x1b[?1049h\x1b[H");
    for (int i = 0; i < 20; ++i)
        p.source.feed(coloredLine(100 + i) + (i < 19 ? "\r\n" : ""));
    ASSERT_TRUE(p.sync());
    const std::size_t screen = screenBytes(p.source);
    // The alternate screen has no history: its top rows go.
    for (int i = 120; i < 126; ++i) {
        p.source.feed("\r\n" + coloredLine(i));
        ASSERT_TRUE(smallFrame(p, screen / 8)) << "row " << i;
    }
    // And back to the primary screen, which kept its rows.
    p.source.feed("\x1b[?1049l");
    std::string error;
    ASSERT_TRUE(p.sync(&error)) << error;
    EXPECT_EQ(differs(p.source, p.replica), "");
    p.source.feed(coloredLine(200) + "\r\n");
    ASSERT_TRUE(smallFrame(p, screen / 8));
}

TEST(StateSync, RowsMoveAfterAReflowOnAResize)
{
    Pair p(60, 12, 500);
    // Long lines that wrap, so that a narrower screen reflows them.
    for (int i = 0; i < 30; ++i)
        p.source.feed(coloredLine(i) + coloredLine(i + 1) + "\r\n");
    ASSERT_TRUE(p.sync());
    std::string error;
    for (const int cols : {45, 80, 30}) {
        p.source.resize(cols, 12, 0, 0);
        ASSERT_TRUE(p.sync(&error)) << cols << ": " << error;
        EXPECT_EQ(differs(p.source, p.replica), "") << cols;
        // The screen in the new layout moves as before.
        const std::size_t screen = screenBytes(p.source);
        for (int i = 0; i < 4; ++i) {
            p.source.feed("x" + std::to_string(i) + "\r\n");
            ASSERT_TRUE(smallFrame(p, screen / 4)) << cols << " row " << i;
        }
    }
}

TEST(StateSync, AReplicaThatAttachesAgainGetsEverythingThenOnlyTheNewRows)
{
    Pair p(60, 20, 500);
    for (int i = 0; i < 40; ++i)
        p.source.feed(coloredLine(i) + "\r\n");
    ASSERT_TRUE(p.sync());
    // A window that attaches again: a new replica, and the writer starts over.
    SyncHost host;
    Terminal again(20, 5, host, withScrollback(500));
    host.terminal = &again;
    StateReader reader;
    p.writer.reset();
    for (int i = 40; i < 45; ++i)
        p.source.feed(coloredLine(i) + "\r\n");
    std::string error;
    for (int guard = 0; guard < 1000; ++guard) {
        const std::string frame = p.writer.update(p.source, p.budget, nullptr);
        if (frame.empty() && !p.writer.pending())
            break;
        ASSERT_TRUE(reader.apply(again, frame, &error)) << error;
    }
    EXPECT_EQ(differs(p.source, again), "");
    const std::size_t screen = screenBytes(p.source);
    for (int i = 45; i < 50; ++i) {
        p.source.feed(coloredLine(i) + "\r\n");
        const std::string frame = p.writer.update(p.source, p.budget, nullptr);
        EXPECT_LT(frame.size(), screen / 8) << "row " << i;
        ASSERT_TRUE(reader.apply(again, frame, &error)) << error;
        EXPECT_EQ(differs(p.source, again), "") << "row " << i;
    }
}

TEST(StateSync, ReaderRefusesBadMovesOfRows)
{
    // A version byte, then one section: a tag, its length, its payload.
    const auto frame = [](std::uint8_t tag, std::string payload) {
        std::string out(1, char(1));
        out.push_back(char(tag));
        return out + varint(payload.size()) + payload;
    };
    const auto advance = [&](std::uint64_t total, std::uint64_t moved) {
        return frame(23, std::string(1, '\0') + varint(total) + varint(moved));
    };
    const auto copy = [&](std::uint64_t y, std::uint64_t from) {
        return frame(24, std::string(1, '\0') + varint(1) + varint(y) + varint(from));
    };
    // Each list of frames goes to a new replica of a 20 by 4 screen with no
    // history: the last one is refused when the case says so.
    for (const auto& [name, frames, good] : std::vector<std::tuple<const char*, std::vector<std::string>, bool>>{
             {"two rows up, none into the history", {advance(2, 0)}, true},
             {"two rows up, both into the history", {advance(2, 2)}, true},
             {"ten rows up, four into the history", {advance(10, 4)}, true},
             {"more rows into the history than left", {advance(2, 3)}, false},
             {"more rows into the history than the screen has", {advance(10, 5)}, false},
             {"back down", {advance(2, 0), advance(1, 0)}, false},
             {"rows into the history after blank places", {advance(2, 0), advance(3, 1)}, false},
             {"a copy", {copy(0, 3)}, true},
             {"a copy from past the screen", {copy(0, 4)}, false},
             {"a copy to past the screen", {copy(4, 0)}, false},
         }) {
        Pair p(20, 4, 10);
        ASSERT_TRUE(p.sync()) << name;
        for (std::size_t i = 0; i < frames.size(); ++i) {
            std::string error;
            const bool applied = p.reader.apply(p.replica, frames[i], &error);
            EXPECT_EQ(applied, good || i + 1 < frames.size()) << name << ": " << error;
        }
    }
}
