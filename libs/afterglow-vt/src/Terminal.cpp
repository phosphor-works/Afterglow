// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowVt/Input.h>
#include <AfterglowVt/Terminal.h>
#include <AfterglowVt/Sixel.h>
#include <AfterglowVt/afterglowvt_version.h>

#include <AfterglowProto/Base64.h>
#include <AfterglowProto/Color.h>
#include <AfterglowProto/FromChars.h>
#include <AfterglowProto/DragDrop.h>
#include <AfterglowProto/Transfer.h>

#include "ITerm2.h"
#include "Utf8.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <utility>

namespace AfterglowVt {

namespace {

using AfterglowProto::Base64Check;
using AfterglowProto::base64Decode;
using AfterglowProto::base64Encode;

constexpr char32_t DecSpecialGraphics[32] = {
    0x00A0, 0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B,
    0x2518, 0x2510, 0x250C, 0x2514, 0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C,
    0x2524, 0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7,
};

constexpr std::string_view Version = AFTERGLOW_VT_VERSION;

/// Replies one sequence that lists items (OSC 4 queries, XTGETTCAP names)
/// may produce: each is a write to the program, and the list can be long.
constexpr int MaxRepliesPerSequence = 256;

/// Hex digits of an XTGETTCAP name that a reply echoes. Capability names are
/// a few letters: a longer one is malformed, and a reply that echoes a
/// name the size of the DCS payload would flood the program's input.
constexpr std::size_t MaxCapabilityHex = 256;

/// iTerm2 files (OSC 1337): the base64 of an image sent in parts, and the
/// arguments of a MultipartFile. Downloads stream, with no limit here.
constexpr std::size_t MaxITerm2Base64 = 96u * 1024 * 1024;
constexpr std::size_t MaxITerm2Args = 4096;

/// Longest command line a shell can report (OSC 133 cmdline, cmdline_url).
constexpr std::size_t MaxCommandLine = 65536;

/// What OSC 9 and OSC 777 notification text may hold besides printable text.
/// No line feed: the parser drops C0 bytes inside an OSC string, so the text
/// is one line (only OSC 99, through base64, can carry a newline).
constexpr unsigned NotifyText = detail::TextAllow::LineSeparators;

std::array<Rgb, 256> buildPalette(const std::array<Rgb, 16>& base)
{
    std::array<Rgb, 256> p{};
    for (int i = 0; i < 16; ++i) {
        p[std::size_t(i)] = base[std::size_t(i)];
    }
    constexpr std::uint8_t Levels[6] = {0x00, 0x5f, 0x87, 0xaf, 0xd7, 0xff};
    for (int i = 0; i < 216; ++i) {
        p[std::size_t(16 + i)] = Rgb{Levels[i / 36], Levels[(i / 6) % 6], Levels[i % 6]};
    }
    for (int i = 0; i < 24; ++i) {
        const auto v = std::uint8_t(8 + i * 10);
        p[std::size_t(232 + i)] = Rgb{v, v, v};
    }
    return p;
}

int hexDigit(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/// Undoes URL percent-encoding (OSC 133 cmdline_url): exactly two hex digits.
std::string percentDecode(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        const int hi = in[i] == '%' && i + 2 < in.size() ? hexDigit(in[i + 1]) : -1;
        const int lo = hi >= 0 ? hexDigit(in[i + 2]) : -1;
        if (lo >= 0) {
            out += char(hi * 16 + lo);
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

/// One escape of ANSI-C quoting ($'...') that starts at @p in[i], after its
/// backslash, appended to @p out. Returns the index after the escape.
std::size_t ansiCEscape(std::string_view in, std::size_t i, std::string& out)
{
    const auto digits = [&in](std::size_t from, std::size_t max, int base, std::uint32_t& value) {
        std::size_t n = 0;
        value = 0;
        while (n < max && from + n < in.size()) {
            const char c = in[from + n];
            const int d = base == 8 ? (c >= '0' && c <= '7' ? c - '0' : -1) : hexDigit(c);
            if (d < 0)
                break;
            value = value * std::uint32_t(base) + std::uint32_t(d);
            ++n;
        }
        return n;
    };
    const char c = in[i];
    std::uint32_t value = 0;
    switch (c) {
    case 'a':
        out += '\a';
        return i + 1;
    case 'b':
        out += '\b';
        return i + 1;
    case 'e':
    case 'E':
        out += '\x1b';
        return i + 1;
    case 'f':
        out += '\f';
        return i + 1;
    case 'n':
        out += '\n';
        return i + 1;
    case 'r':
        out += '\r';
        return i + 1;
    case 't':
        out += '\t';
        return i + 1;
    case 'v':
        out += '\v';
        return i + 1;
    case 'c':
        if (i + 1 < in.size()) {
            out += char(in[i + 1] & 0x1f);
            return i + 2;
        }
        break;
    case 'x':
        if (const std::size_t n = digits(i + 1, 2, 16, value)) {
            out += char(value);
            return i + 1 + n;
        }
        break;
    case 'u':
    case 'U':
        if (const std::size_t n = digits(i + 1, c == 'u' ? 4 : 8, 16, value)) {
            detail::appendUtf8(out,
                               value <= 0x10FFFF && (value < 0xD800 || value > 0xDFFF) ? char32_t(value) : U'\uFFFD');
            return i + 1 + n;
        }
        break;
    default:
        if (const std::size_t n = digits(i, 3, 8, value)) {
            out += char(value & 0xff);
            return i + n;
        }
        break;
    }
    // \\, \', \", \? and any other character stand for themselves.
    out += c;
    return i + 1;
}

/// Undoes the shell quoting of bash's printf %q, which OSC 133 cmdline
/// carries: a backslash before any character, '...' and "...", and $'...'
/// with the escapes of ANSI-C quoting. An unclosed quote runs to the end.
std::string shellUnquote(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        const char c = in[i];
        if (c == '\\' && i + 1 < in.size()) {
            out += in[i + 1];
            i += 2;
        } else if (c == '\'') {
            const std::size_t end = std::min(in.find('\'', i + 1), in.size());
            out.append(in.substr(i + 1, end - i - 1));
            i = end + 1;
        } else if (c == '"') {
            for (++i; i < in.size() && in[i] != '"'; ++i) {
                if (in[i] == '\\' && i + 1 < in.size() && std::strchr("\"\\$`", in[i + 1]))
                    ++i;
                out += in[i];
            }
            ++i;
        } else if (c == '$' && i + 1 < in.size() && in[i + 1] == '\'') {
            for (i += 2; i < in.size() && in[i] != '\'';) {
                if (in[i] == '\\' && i + 1 < in.size()) {
                    i = ansiCEscape(in, i + 1, out);
                } else {
                    out += in[i++];
                }
            }
            ++i;
        } else {
            out += c;
            ++i;
        }
    }
    return out;
}

/// @p text as UTF-8 without the code points @p drop names. Each byte where
/// no valid UTF-8 sequence starts becomes U+FFFD, so the result is valid
/// UTF-8 whatever a program sent.
template<typename Drop>
std::string filterText(std::string_view text, Drop drop)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t start = i;
        char32_t cp = 0;
        if (!detail::nextUtf8(text, i, cp)) {
            detail::appendUtf8(out, Unicode::ReplacementCharacter);
            i = start + 1;
        } else if (!drop(cp)) {
            out.append(text.substr(start, i - start));
        }
    }
    return out;
}

/// A command line a shell reported (OSC 133 cmdline and cmdline_url, OSC 633
/// E). The parser keeps DEL and C1 controls in an OSC string, and the
/// encodings can carry any byte: all controls go but line breaks and tabs, as
/// a multi-line command typed at the prompt has them too.
std::string withoutControls(std::string_view text)
{
    return filterText(text, [](char32_t cp) {
        return detail::isControl(cp) && cp != '\n' && cp != '\t';
    });
}

/// A title a program set (OSC 0 and 2), which the window shows inside other
/// text (a tab, a dialog caption). No controls, no line or paragraph
/// separator to forge a second line, and no bidirectional control to reorder
/// the text around it.
std::string cleanTitle(std::string_view text)
{
    return filterText(text, [](char32_t cp) {
        return detail::isControl(cp) || AfterglowProto::isBidiControl(cp) || cp == 0x2028 || cp == 0x2029;
    });
}

/// A decimal number, the whole of @p s, read with a '.' whatever the locale
/// (the application's locale may use a comma).
bool parseNumber(std::string_view s, double& out)
{
    const auto parsed = AfterglowProto::fromChars(s.data(), s.data() + s.size(), out);
    return !s.empty() && parsed.ec == std::errc{} && parsed.ptr == s.data() + s.size() && std::isfinite(out);
}

/// A colour spec (X11, OKLCH or LAB), as the protocol library reads it.
bool parseColorSpec(std::string_view spec, Rgb& out)
{
    return AfterglowProto::parseColorSpec(spec, out.r, out.g, out.b);
}

std::string formatColorReply(std::string_view prefix, Rgb c, bool bel)
{
    char buf[64];
    const int n = std::snprintf(buf, sizeof buf, "rgb:%02x%02x/%02x%02x/%02x%02x", c.r, c.r, c.g, c.g, c.b, c.b);
    std::string out = "\x1b]";
    out += prefix;
    out.append(buf, std::size_t(n));
    out += bel ? "\x07" : "\x1b\\";
    return out;
}

/// The width rules of a grapheme cluster, for print(), which joins its
/// characters one at a time, and for Terminal::clusterWidth(). VS16 after a
/// text-default emoji makes a narrow cluster two cells wide (kitty's text
/// sizing spec). So does a character with a width of its own that joins it:
/// a spacing mark (Mc, Thai SARA AM), a consonant after a virama, the digit
/// after a prepended mark. glibc's wcwidth counts those, so programs that
/// measure with it expect the second cell; the cluster stays within two
/// cells, as in wcwidth and ghostty. Emoji joined by a ZWJ keep the width of
/// their first one.
bool widensCluster(char32_t previous, char32_t cp, const Unicode::Props& props)
{
    return (cp == Unicode::VariationSelector16 && Unicode::props(previous).widensWithVs16)
        || (props.width > 0 && !props.extendedPictographic);
}

/// VS15 right after a wide emoji makes its cluster one cell wide.
bool narrowsCluster(char32_t previous, char32_t cp)
{
    return cp == Unicode::VariationSelector15 && Unicode::props(previous).narrowsWithVs15;
}

/// Prints with the G-sets out of the way (OSC 66): GL acts as ASCII and a
/// pending single shift waits, and both come back afterwards.
class CharsetBypass
{
public:
    CharsetBypass(Charset& gl, int& singleShift)
        : m_gl(gl)
        , m_singleShift(singleShift)
        , m_savedGl(gl)
        , m_savedShift(singleShift)
    {
        gl = Charset::Ascii;
        singleShift = 0;
    }
    ~CharsetBypass()
    {
        m_gl = m_savedGl;
        m_singleShift = m_savedShift;
    }
    CharsetBypass(const CharsetBypass&) = delete;
    CharsetBypass& operator=(const CharsetBypass&) = delete;

private:
    Charset& m_gl;
    int& m_singleShift;
    Charset m_savedGl;
    int m_savedShift;
};

/// After rows left @p screen's history (ED 3, a history clear): drops the
/// images anchored to them and keeps the rest where they are.
void dropGoneImages(GraphicsStore& store, const Screen& screen)
{
    store.retarget(screen, store.anchorRows(screen));
}

} // namespace

Terminal::Terminal(int cols, int rows, ITerminalHost& host, const TerminalOptions& options)
    : m_host(host)
    , m_options(options)
    , m_parser(*this)
    , m_primary(std::make_unique<Screen>(cols, rows, options.maxScrollback))
    , m_alternate(std::make_unique<Screen>(cols, rows, 0))
    , m_active(m_primary.get())
    , m_palette(buildPalette(options.basePalette))
    , m_defaultFg(options.defaultForeground)
    , m_defaultBg(options.defaultBackground)
{
    cols = m_primary->cols();
    rows = m_primary->rows();
    m_cursorShape = options.cursorShape;
    m_modes.cursorBlink = options.cursorBlink;
    for (GraphicsStore& store : m_graphics) {
        store.setQuota(options.graphicsQuota);
        store.setFileTransfer(options.graphicsFileTransfer);
    }
    m_margins = Region{0, rows - 1, 0, cols - 1};
    m_tabStops.assign(std::size_t(cols), false);
    resetTabStops();
    m_contentSeen = contentState();
}

Terminal::~Terminal() = default;

Terminal::ContentState Terminal::contentState() const noexcept
{
    const Screen& p = *m_primary;
    const Screen& a = *m_alternate;
    return {m_contentWrites,      p.contentSerial(),    a.contentSerial(), m_active == m_alternate.get(),
            p.cursor.x,           p.cursor.y,           a.cursor.x,        a.cursor.y,
            p.cursor.pendingWrap, a.cursor.pendingWrap, p.viewportOffset()};
}

std::uint64_t Terminal::contentGeneration() const noexcept
{
    // Compared when read, not counted at each change: a parse touches the
    // cursor at nearly every byte, and only the reads need to know.
    if (const ContentState now = contentState(); !(now == m_contentSeen)) {
        m_contentSeen = now;
        ++m_contentGeneration;
    }
    return m_contentGeneration;
}

void Terminal::feed(std::string_view bytes)
{
    if (m_download.waiting) {
        m_heldInput.append(bytes);
        return;
    }
    if (!m_heldInput.empty()) {
        std::string held = std::exchange(m_heldInput, {});
        held.append(bytes);
        parse(held);
        return;
    }
    if (!bytes.empty()) {
        parse(bytes);
    }
}

void Terminal::flushHistoryPacking()
{
    m_primary->flushPacking();
}

void Terminal::finishHistoryPacking()
{
    m_primary->finishPacking();
}

void Terminal::parse(std::string_view bytes)
{
    // The parser stops where a download's question holds the input.
    const std::size_t taken = m_parser.feed(bytes);
    if (taken < bytes.size()) {
        m_heldInput.assign(bytes.substr(taken));
    }
    touch();
}

void Terminal::answerDownload(bool accept)
{
    if (!m_download.waiting) {
        return;
    }
    m_download.waiting = false;
    m_download.refused = !accept;
}

void Terminal::stopDownload()
{
    if (m_download.active && !m_download.waiting) {
        m_download.refused = true;
    }
}

bool Terminal::oscHead(std::string_view head)
{
    // An iTerm2 download, File= without inline=1, streams to the host as it
    // comes, as iTerm2 takes it: no buffer of the parser bounds its size. An
    // inline image stays whole, for its decoder. The head ends with the ':'
    // before the data. VT52 mode takes no OSC.
    if (m_modes.vt52) {
        return false;
    }
    // The number as oscDispatch() reads it: 01337 is 1337 too.
    const std::size_t semi = std::min(head.find(';'), head.size());
    int number = -1;
    if (const auto parsed = std::from_chars(head.data(), head.data() + semi, number);
        parsed.ec != std::errc{} || parsed.ptr != head.data() + semi || number != 1337) {
        return false;
    }
    constexpr std::string_view File = ";File=";
    const std::string_view rest = head.substr(semi);
    if (!rest.starts_with(File)) {
        return false;
    }
    const std::string_view args = rest.substr(File.size(), rest.size() - File.size() - 1);
    detail::ITerm2File file;
    detail::parseITerm2Args(args, file);
    if (file.inlineImage) {
        return false;
    }
    if (m_download.active && m_download.multipart) {
        endITerm2Multipart(); // a new download ends one under way
    }
    beginDownload(file.name, file.size, false);
    return true;
}

void Terminal::beginDownload(std::string_view nameBase64, std::size_t size, bool multipart)
{
    if (m_download.active) {
        endDownload(false);
    }
    // A name that is not base64 is no name: the host asks for one.
    const auto name = base64Decode(nameBase64, Base64Check::Strict);
    m_download = Download{};
    m_download.active = true;
    m_download.multipart = multipart;
    m_download.size = size > 0 ? std::int64_t(std::min<std::size_t>(size, std::size_t(INT64_MAX))) : -1;
    if (m_programExited) {
        // Output that waited behind a download when the program exited: no
        // program is left to send this one, and the host asks nothing.
        m_download.refused = true;
        return;
    }
    if (m_host.downloadBegin(name ? std::string_view(*name) : std::string_view(), m_download.size)) {
        m_download.waiting = true;
    } else {
        m_download.refused = true;
    }
}

void Terminal::downloadBase64(std::string_view base64)
{
    if (!m_download.active || m_download.refused) {
        return;
    }
    // Whole groups of four decode; line breaks in the data do not count.
    std::string& pending = m_download.base64;
    pending.append(base64);
    if (pending.find_first_of("\r\n\t ") != std::string::npos) {
        std::erase_if(pending, [](char c) {
            return c == '\r' || c == '\n' || c == '\t' || c == ' ';
        });
    }
    const std::size_t whole = pending.size() / 4 * 4;
    if (whole == 0) {
        return;
    }
    const auto data = base64Decode(std::string_view(pending).substr(0, whole), Base64Check::Strict);
    pending.erase(0, whole);
    if (!data) {
        failDownload();
        return;
    }
    m_download.written += data->size();
    // More than it declared: iTerm2 stops it too.
    if ((m_download.size >= 0 && m_download.written > std::uint64_t(m_download.size)) || !m_host.downloadData(*data)) {
        failDownload();
    }
}

void Terminal::failDownload()
{
    m_download.refused = true;
    m_host.downloadEnd(false);
}

void Terminal::endDownload(bool complete)
{
    if (!m_download.active) {
        return;
    }
    const Download done = std::exchange(m_download, Download{});
    if (done.refused) {
        // Refused by the host (at its begin, by its answer or by
        // stopDownload()), or failed, which told the host (failDownload()):
        // the host knows that it ended.
        return;
    }
    bool ok = complete && !done.waiting;
    if (ok && !done.base64.empty()) {
        // An unpadded last group.
        std::string last = done.base64;
        last.append((4 - last.size() % 4) % 4, '=');
        const auto data = base64Decode(last, Base64Check::Strict);
        ok = data && (done.size < 0 || done.written + data->size() <= std::uint64_t(done.size))
            && m_host.downloadData(*data);
        if (ok) {
            const std::uint64_t written = done.written + data->size();
            ok = done.size < 0 || written == std::uint64_t(done.size);
        }
    } else if (ok) {
        ok = done.size < 0 || done.written == std::uint64_t(done.size);
    }
    m_host.downloadEnd(ok);
}

bool Terminal::backgroundIsDark() const noexcept
{
    const double luma = 0.2126 * m_defaultBg.r + 0.7152 * m_defaultBg.g + 0.0722 * m_defaultBg.b;
    return luma < 128.0;
}

void Terminal::reportTheme(bool force)
{
    // CSI ? 997 ; 1 (dark) | 2 (light) n, judged by the default background.
    const int dark = backgroundIsDark() ? 1 : 0;
    if (!force && dark == m_reportedDark) {
        return;
    }
    m_reportedDark = dark;
    reply(dark ? "\x1b[?997;1n" : "\x1b[?997;2n");
}

void Terminal::reportVisibility()
{
    reply(m_visible ? "\x1b[?999;1n" : "\x1b[?999;2n");
}

void Terminal::setVisible(bool visible)
{
    if (visible == m_visible) {
        return;
    }
    m_visible = visible;
    if (m_modes.visibilityReports) {
        reportVisibility();
    }
}

void Terminal::reportSize()
{
    char buf[64];
    const int n = std::snprintf(buf, sizeof buf, "\x1b[48;%d;%d;%lld;%lldt", rows(), cols(),
                                1LL * rows() * m_cellHeight, 1LL * cols() * m_cellWidth);
    reply(std::string_view(buf, std::size_t(n)));
}

namespace {

/// Applies the SGR codes of @p p from index @p from to @p s: the pen's SGR,
/// and kitty's DECCARA, which takes every SGR code.
void applySgr(Style& s, const Params& p, int from)
{
    // Reads an extended colour (38/48/58) starting at index i; returns the
    // index of the last parameter consumed. A component above 255 leaves the
    // colour unchanged rather than wrapping to another one.
    auto palette = [](int index, Color& out) {
        if (index <= 255) {
            out = Color::palette(std::uint8_t(index));
        }
    };
    auto rgb = [](int r, int g, int b, Color& out) {
        if (r <= 255 && g <= 255 && b <= 255) {
            out = Color::rgb(std::uint8_t(r), std::uint8_t(g), std::uint8_t(b));
        }
    };
    auto extendedColor = [&p, &palette, &rgb](int i, Color& out) -> int {
        if (p.isSub(i + 1)) {
            int end = i + 1;
            while (p.isSub(end + 1)) {
                ++end;
            }
            const int subs = end - i;
            const int kind = p.at(i + 1);
            if (kind == 5 && subs >= 2) {
                palette(p.at(i + 2), out);
            } else if (kind == 2 && subs >= 5) {
                rgb(p.at(i + 3), p.at(i + 4), p.at(i + 5), out);
            } else if (kind == 2 && subs == 4) {
                rgb(p.at(i + 2), p.at(i + 3), p.at(i + 4), out);
            }
            return end;
        }
        const int kind = p.at(i + 1);
        if (kind == 5 && i + 2 < p.count) {
            palette(p.at(i + 2), out);
            return i + 2;
        }
        if (kind == 2 && i + 4 < p.count) {
            rgb(p.at(i + 2), p.at(i + 3), p.at(i + 4), out);
            return i + 4;
        }
        return p.count;
    };

    for (int i = from; i < p.count; ++i) {
        const int v = p.values[i];
        switch (v) {
        case 0:
            s = Style{};
            break;
        case 1:
            s.attrs |= Attr::Bold;
            break;
        case 2:
            s.attrs |= Attr::Faint;
            break;
        case 3:
            s.attrs |= Attr::Italic;
            break;
        case 4:
            if (p.isSub(i + 1)) {
                const int kind = p.at(++i);
                s.underline = kind <= 5 ? UnderlineStyle(kind) : UnderlineStyle::Single;
                while (p.isSub(i + 1)) {
                    ++i;
                }
            } else {
                s.underline = UnderlineStyle::Single;
            }
            break;
        case 5:
        case 6:
            s.attrs |= Attr::Blink;
            break;
        case 7:
            s.attrs |= Attr::Inverse;
            break;
        case 8:
            s.attrs |= Attr::Invisible;
            break;
        case 9:
            s.attrs |= Attr::Strikethrough;
            break;
        case 21:
            s.underline = UnderlineStyle::Double;
            break;
        case 22:
            s.attrs &= std::uint16_t(~(Attr::Bold | Attr::Faint));
            break;
        case 221: // kitty: bold off, faint stays
            s.attrs &= std::uint16_t(~Attr::Bold);
            break;
        case 222: // kitty: faint off, bold stays
            s.attrs &= std::uint16_t(~Attr::Faint);
            break;
        case 23:
            s.attrs &= std::uint16_t(~Attr::Italic);
            break;
        case 24:
            s.underline = UnderlineStyle::None;
            break;
        case 25:
            s.attrs &= std::uint16_t(~Attr::Blink);
            break;
        case 27:
            s.attrs &= std::uint16_t(~Attr::Inverse);
            break;
        case 28:
            s.attrs &= std::uint16_t(~Attr::Invisible);
            break;
        case 29:
            s.attrs &= std::uint16_t(~Attr::Strikethrough);
            break;
        case 38:
        case 48:
        case 58: {
            // One call: the compiler then puts the colour parser inline.
            Color& out = v == 38 ? s.fg : v == 48 ? s.bg : s.underlineColor;
            i = extendedColor(i, out);
            break;
        }
        case 39:
            s.fg = Color{};
            break;
        case 49:
            s.bg = Color{};
            break;
        case 53:
            s.attrs |= Attr::Overline;
            break;
        case 55:
            s.attrs &= std::uint16_t(~Attr::Overline);
            break;
        case 59:
            s.underlineColor = Color{};
            break;
        default:
            if (v >= 30 && v <= 37) {
                s.fg = Color::palette(std::uint8_t(v - 30));
            } else if (v >= 40 && v <= 47) {
                s.bg = Color::palette(std::uint8_t(v - 40));
            } else if (v >= 90 && v <= 97) {
                s.fg = Color::palette(std::uint8_t(v - 90 + 8));
            } else if (v >= 100 && v <= 107) {
                s.bg = Color::palette(std::uint8_t(v - 100 + 8));
            }
            break;
        }
        // Skip stray sub-parameters of codes that take none.
        while (p.isSub(i + 1)) {
            ++i;
        }
    }
}

/// What SGR codes do to any style. Each code sets fields to values, whatever
/// they were: so a list of them gives each field a value or leaves it. The
/// list applied once to two styles that differ in every field tells which:
/// DECCARA then changes each style of a large rectangle in a few steps, not
/// in one step per code.
class SgrChange
{
public:
    SgrChange(const Params& p, int from)
    {
        m_high.attrs = 0xFFFF;
        m_high.underline = UnderlineStyle::Single;
        m_high.fg = m_high.bg = m_high.underlineColor = Color::rgb(1, 2, 3);
        m_high.link = 1;
        applySgr(m_low, p, from);
        applySgr(m_high, p, from);
    }

    Style apply(const Style& s) const
    {
        Style out = m_low;
        out.attrs = std::uint16_t((s.attrs & (m_low.attrs ^ m_high.attrs)) | (m_low.attrs & m_high.attrs));
        if (m_low.underline != m_high.underline)
            out.underline = s.underline;
        if (m_low.fg != m_high.fg)
            out.fg = s.fg;
        if (m_low.bg != m_high.bg)
            out.bg = s.bg;
        if (m_low.underlineColor != m_high.underlineColor)
            out.underlineColor = s.underlineColor;
        if (m_low.link != m_high.link)
            out.link = s.link;
        return out;
    }

private:
    Style m_low;
    Style m_high;
};

} // namespace

void Terminal::changeRectAttributes(const Params& p, bool reverse)
{
    // DECCARA (set) / DECRARA (toggle): Pt;Pl;Pb;Pr;Ps... over a rectangle,
    // or with DECSACE in stream mode, the text from (Pt,Pl) to (Pb,Pr).
    int top, left, bottom, right;
    if (!rectFromParams(p, 0, top, left, bottom, right, m_attributeChangeExtent != 2)) {
        return;
    }
    // DECRARA toggles DEC's attributes: bold, underline, blink and inverse,
    // all four for 0. DECCARA takes every SGR code, as kitty extends it.
    std::uint16_t toggleAttrs = 0;
    bool toggleUnderline = false;
    if (reverse) {
        for (int i = 4; i < std::max(p.count, 5); ++i) {
            switch (p.at(i)) {
            case 0:
                toggleAttrs |= Attr::Bold | Attr::Blink | Attr::Inverse;
                toggleUnderline = true;
                break;
            case 1:
                toggleAttrs |= Attr::Bold;
                break;
            case 4:
                toggleUnderline = true;
                break;
            case 5:
                toggleAttrs |= Attr::Blink;
                break;
            case 7:
                toggleAttrs |= Attr::Inverse;
                break;
            default:
                break;
            }
        }
    }
    // No Ps is 0. The codes do the same to each style.
    const std::optional<SgrChange> change =
        !reverse && p.count > 4 ? std::optional<SgrChange>(std::in_place, p, 4) : std::nullopt;
    StyleTable& styles = m_active->styles();
    ++m_contentWrites; // the cells change in place
    // Neighbouring cells mostly share a style: one lookup per run of them,
    // not per cell, since a rectangle can be the whole screen.
    std::uint32_t lastOld = 0;
    std::uint32_t lastNew = 0;
    bool haveLast = false;
    auto apply = [&](int y, int x) {
        Cell& c = m_active->row(y).cells[std::size_t(x)];
        if (haveLast && c.styleId() == lastOld) {
            styles.retain(lastNew);
            styles.release(c.styleId());
            c.setStyleId(lastNew);
            return;
        }
        Style st = styles.get(c.styleId());
        if (reverse) {
            st.attrs ^= toggleAttrs;
            if (toggleUnderline) {
                st.underline = st.underline == UnderlineStyle::None ? UnderlineStyle::Single : UnderlineStyle::None;
            }
        } else {
            // As SGR does it to the pen: the link and DECSCA's protection
            // are no graphic rendition, and no Ps is 0.
            const Style before = st;
            st = change ? change->apply(st) : Style{};
            st.link = before.link;
            st.attrs = std::uint16_t((st.attrs & ~Attr::Protected) | (before.attrs & Attr::Protected));
        }
        const std::uint32_t id = styles.acquire(st);
        lastOld = c.styleId();
        lastNew = id;
        haveLast = true;
        styles.release(c.styleId());
        c.setStyleId(id);
    };
    for (int y = top; y <= bottom; ++y) {
        int x0 = left;
        int x1 = right;
        if (m_attributeChangeExtent != 2) { // stream: whole lines in between
            x0 = y == top ? left : 0;
            x1 = y == bottom ? right : cols() - 1;
        }
        for (int x = x0; x <= x1; ++x) {
            apply(y, x);
        }
    }
}

void Terminal::setOptions(const TerminalOptions& options)
{
    // Only the primary screen retains scrollback.
    if (options.maxScrollback != m_options.maxScrollback) {
        m_primary->setMaxScrollback(options.maxScrollback);
    }
    if (options.graphicsQuota != m_options.graphicsQuota) {
        for (GraphicsStore& store : m_graphics) {
            store.setQuota(options.graphicsQuota);
        }
    }
    for (GraphicsStore& store : m_graphics) {
        store.setFileTransfer(options.graphicsFileTransfer);
    }
    // A reload changes settings unrelated to the cursor too (scrollback,
    // colours): the shape a program chose stays unless the configured one changed.
    const bool cursorChanged =
        options.cursorShape != m_options.cursorShape || options.cursorBlink != m_options.cursorBlink;
    // The colours a program set stay, as they do when a window with another
    // theme shows a session: only those that still have the configured
    // value move to the new one, in the stack too, so that a pop brings back
    // no colour of the old configuration. The cursor and selection colours
    // that no program set read the options.
    const auto before = buildPalette(m_options.basePalette);
    const auto after = buildPalette(options.basePalette);
    const auto rebase = [&](std::array<Rgb, 256>& palette, Rgb& fg, Rgb& bg) {
        for (std::size_t i = 0; i < palette.size(); ++i) {
            if (palette[i] == before[i])
                palette[i] = after[i];
        }
        if (fg == m_options.defaultForeground)
            fg = options.defaultForeground;
        if (bg == m_options.defaultBackground)
            bg = options.defaultBackground;
    };
    rebase(m_palette, m_defaultFg, m_defaultBg);
    for (auto& slot : m_colorSlots) {
        if (slot)
            rebase(slot->palette, slot->foreground, slot->background);
    }
    m_options = options;
    if (cursorChanged) {
        m_cursorShape = m_options.cursorShape;
        m_modes.cursorBlink = m_options.cursorBlink;
    }
    touch();
    if (m_modes.themeReports) {
        reportTheme(false);
    }
}

void Terminal::setViewOptions(const TerminalOptions& options)
{
    // The quota is only kept: a replica's images are the ones its writer's
    // quota keeps. An eviction of its own would drop an image that the
    // writer counts as sent and places again, and the reader refuses that
    // frame.
    m_options.graphicsQuota = options.graphicsQuota;
    const bool scrollback = options.maxScrollback != m_options.maxScrollback;
    if (!scrollback && options.boldIsBright == m_options.boldIsBright
        && options.minimumContrast == m_options.minimumContrast && options.wordBoundaries == m_options.wordBoundaries
        && options.bidi == m_options.bidi && options.ambiguousWide == m_options.ambiguousWide) {
        return;
    }
    if (scrollback) {
        m_primary->setMaxScrollback(options.maxScrollback);
    }
    m_options.boldIsBright = options.boldIsBright;
    m_options.minimumContrast = options.minimumContrast;
    m_options.wordBoundaries = options.wordBoundaries;
    m_options.bidi = options.bidi;
    m_options.ambiguousWide = options.ambiguousWide;
    m_options.maxScrollback = options.maxScrollback;
    touch();
}

void Terminal::resize(int cols, int rows, int cellWidth, int cellHeight)
{
    cols = std::clamp(cols, 2, Screen::MaxColumns);
    rows = std::clamp(rows, 1, int(Screen::MaxCells) / cols);
    // Clipped to the size the screen really takes.
    std::erase_if(m_extraCursors, [&](const auto& c) {
        return c.first.first >= rows || c.first.second >= cols;
    });
    cellWidth = std::clamp(cellWidth, 0, 65535);
    cellHeight = std::clamp(cellHeight, 0, 65535);
    const bool metricsChanged = m_cellWidth != cellWidth || m_cellHeight != cellHeight;
    m_cellWidth = cellWidth;
    m_cellHeight = cellHeight;
    if (cols == this->cols() && rows == this->rows()) {
        if (metricsChanged) {
            touch();
            if (m_modes.sizeReports) {
                reportSize();
            }
        }
        return;
    }
    const std::optional<std::size_t> prompt = m_modes.altScreen ? std::nullopt : redrawablePromptStart();
    // As Screen::resize decides: only a width change reflows.
    const bool reflows = cols != m_primary->cols();
    if (prompt && reflows) {
        m_promptRedrawPending = true;
    }
    // Reflow renumbers rows; images follow the rows they are anchored to.
    std::vector<std::size_t> anchors = m_graphics[0].anchorRows(*m_primary);
    const auto imageAnchors = anchors.size();
    std::vector<int> columns = m_graphics[0].anchorColumns();
    std::vector<SemanticPosition> positions;
    for (const Mark* mark : marks()) {
        positions.push_back({mark->row, mark->col});
    }
    for (const auto& region : m_semanticRegions) {
        positions.push_back(region.start);
        positions.push_back(region.end);
    }
    // A row leaves the top only through the history, which counts it in
    // rowsDropped(): a position there is trimmed. Below the cursor, a resize
    // destroys rows, as a deleted line is: a position after the cursor that
    // the resize loses is gone, not trimmed.
    const Mark cursorBefore = cursorMark();
    std::vector<bool> afterCursor;
    afterCursor.reserve(positions.size());
    for (const auto& point : positions) {
        const auto index = m_primary->absoluteIndexOf(point.row);
        anchors.push_back(index < 0 ? Screen::TrackedRowGone : std::size_t(index));
        columns.push_back(point.col);
        afterCursor.push_back(index >= 0
                              && std::tie(point.row, point.col) > std::tie(cursorBefore.row, cursorBefore.col));
    }
    // Screen::resize moves the saved cursor (DECSC, 1049) itself, with its
    // pending wrap.
    m_primary->resize(cols, rows, true, prompt, &anchors, &columns);
    std::vector<bool> destroyed(positions.size(), false);
    for (std::size_t i = 0; i < positions.size(); ++i) {
        const auto mapped = anchors[imageAnchors + i];
        if (mapped != Screen::TrackedRowGone) {
            positions[i] = {m_primary->rowsDropped() + mapped, columns[imageAnchors + i]};
        } else if (afterCursor[i] || m_primary->rowsDropped() == 0) {
            // With nothing dropped, the row cannot have left the top.
            destroyed[i] = true;
        } else if (positions[i].row >= m_primary->rowsDropped()) {
            positions[i].row = m_primary->rowsDropped() - 1;
        }
    }
    // Output without its end would run on to the cursor: as a completed region
    // does, it goes with its end.
    if (m_outputEnd.valid && destroyed[2])
        destroyed[1] = true;
    std::size_t index = 0;
    for (Mark* mark : marks()) {
        const auto i = index++;
        if (destroyed[i]) {
            *mark = {};
        } else {
            mark->row = positions[i].row;
            mark->col = positions[i].col;
        }
    }
    // As in a region scroll, a region whose start (or end, once closed) was
    // destroyed goes. An open region ends at the cursor: its stored end is
    // not used.
    m_semanticRegionsLastRow = 0;
    std::size_t kept = 0;
    for (std::size_t r = 0; r < m_semanticRegions.size(); ++r, index += 2) {
        SemanticRegion& region = m_semanticRegions[r];
        if (destroyed[index] || (!region.open && destroyed[index + 1])) {
            continue;
        }
        region.start = positions[index];
        region.end = destroyed[index + 1] ? region.start : positions[index + 1];
        m_semanticRegionsLastRow = std::max({m_semanticRegionsLastRow, region.start.row, region.end.row});
        if (kept != r) {
            m_semanticRegions[kept] = std::move(region);
        }
        ++kept;
    }
    m_semanticRegions.resize(kept);
    anchors.resize(imageAnchors);
    columns.resize(imageAnchors);
    // Without a reflow the row ids hold, and an image whose top row left can
    // stay while its lower rows show.
    m_graphics[0].retarget(*m_primary, anchors, &columns, reflows ? 0 : m_cellWidth, reflows ? 0 : m_cellHeight);
    std::vector<std::size_t> altRows = m_graphics[1].anchorRows(*m_alternate);
    std::vector<int> altColumns = m_graphics[1].anchorColumns();
    m_alternate->resize(cols, rows, false, std::nullopt, &altRows, &altColumns);
    m_graphics[1].retarget(*m_alternate, altRows, &altColumns, m_cellWidth, m_cellHeight);
    m_margins = Region{0, rows - 1, 0, cols - 1};

    const std::size_t oldCols = m_tabStops.size();
    m_tabStops.resize(std::size_t(cols), false);
    for (std::size_t x = oldCols; x < std::size_t(cols); ++x) {
        m_tabStops[x] = (x % 8) == 0;
    }
    m_lastX = m_lastY = -1;
    touch();
    if (m_modes.sizeReports) {
        reportSize();
    }
}

Rgb Terminal::resolve(Color color, bool foreground) const noexcept
{
    switch (color.kind()) {
    case Color::Kind::Default:
        return foreground ? m_defaultFg : m_defaultBg;
    case Color::Kind::Palette:
        return m_palette[color.index()];
    case Color::Kind::Rgb:
        return Rgb{color.r(), color.g(), color.b()};
    }
    return m_defaultFg;
}

void Terminal::scrollViewport(long rows)
{
    // At the top or the bottom of the history the view stays: no change.
    const std::size_t before = m_active->viewportOffset();
    m_active->scrollViewport(rows);
    if (m_active->viewportOffset() != before)
        touch();
}

void Terminal::setViewportOffset(std::size_t rows)
{
    const std::size_t before = m_active->viewportOffset();
    m_active->scrollViewport(long(rows) - long(before));
    if (m_active->viewportOffset() != before)
        touch();
}

void Terminal::resetViewport()
{
    if (m_active->viewportOffset() != 0) {
        m_active->resetViewport();
        touch();
    }
}

// --- helpers ---------------------------------------------------------------

std::uint32_t Terminal::acquireFill()
{
    Style fill;
    fill.bg = cursor().pen.bg;
    return m_active->styles().acquire(fill);
}

void Terminal::releaseFill(std::uint32_t id)
{
    m_active->styles().release(id);
}

void Terminal::reply(std::string_view bytes)
{
    m_host.writeToPty(bytes);
}

// --- printing --------------------------------------------------------------

void Terminal::print(char32_t cp)
{
    Cursor& cur = cursor();
    Screen& scr = *m_active;

    if (m_vt52Address > 0) {
        // VT52 ESC Y: row, then column, each offset by 32. A coordinate
        // off the screen leaves that one unchanged (xterm).
        if (m_vt52Address-- == 2) {
            m_vt52Row = int(cp) - 32;
        } else {
            const int col = int(cp) - 32;
            if (m_vt52Row >= 0 && m_vt52Row < rows()) {
                cur.y = m_vt52Row;
            }
            if (col >= 0 && col < cols()) {
                cur.x = col;
            }
            cur.pendingWrap = false;
            clampToLine();
        }
        return;
    }

    const char32_t sent = cp; // what REP repeats, before the charsets map it
    if (cp < 0x80) {
        const Charset set = m_charsets[m_singleShift ? m_singleShift : m_gl];
        m_singleShift = 0;
        switch (set) {
        case Charset::DecSpecialGraphics:
            if (cp >= 0x5F && cp <= 0x7E) {
                cp = DecSpecialGraphics[cp - 0x5F];
            }
            break;
        case Charset::British:
            if (cp == '#') {
                cp = U'\u00A3';
            }
            break;
        case Charset::Latin1Supplemental:
            if (cp >= 0x20) {
                cp += 0x80;
            }
            break;
        case Charset::Ascii:
            break;
        }
    } else if (cp <= 0x9F) {
        // A C1 control sent as UTF-8 is no character: it would join the cell
        // before it as a zero width mark and go out with a copy. As a C0
        // control does, it leaves a single shift for the next character.
        return;
    } else {
        m_singleShift = 0;
    }
    // A character changes cells, some of them in place (the wrap flag).
    ++m_contentWrites;

    // Preserve directional controls as visible cells when bidi layout is enabled.
    Unicode::Props props = propsOf(cp);
    const bool directionalControl = cp == 0x061c || cp == 0x200e || cp == 0x200f || (cp >= 0x202a && cp <= 0x202e)
        || (cp >= 0x2066 && cp <= 0x2069);
    if (directionalControl && m_options.bidi != BidiMode::Off && !m_modes.altScreen
        && m_modes.mouseTracking == MouseTracking::None) {
        // Retain controls in visible cells: the renderer reveals their presence.
        props.width = 1;
        props.graphemeBreak = Unicode::GraphemeBreak::Control;
    }

    // Join the previous cell's cluster when no grapheme boundary falls here.
    if (m_lastX >= 0) {
        const bool brk = m_modes.graphemeClustering ? m_segmenter.breaksBefore(props) : props.width != 0;
        if (!brk) {
            Row& row = scr.row(m_lastY);
            Cell& base = row.cells[std::size_t(m_lastX)];
            const std::u32string_view before = scr.graphemeExtra(row, m_lastX);
            const char32_t previous = before.empty() ? base.codepoint() : before.back();
            scr.appendGrapheme(row, m_lastX, cp);
            // A joined character can change the cluster's width
            // (widensCluster). The tail must fit within the same bounds
            // print() uses (margin, double-width line). A sized block (OSC
            // 66) keeps the width that its program gave it.
            const int right = rightEdge(row, m_lastX);
            if (widensCluster(previous, cp, props) && base.width() == 1 && !base.isMulticell()
                && m_lastX + 1 <= right) {
                setClusterWidth(row, m_lastX, 2);
                if (cur.y == m_lastY && cur.x == m_lastX + 1 && !cur.pendingWrap) {
                    if (cur.x + 1 > right) {
                        cur.pendingWrap = true;
                    } else {
                        ++cur.x;
                    }
                }
            } else if (narrowsCluster(previous, cp) && base.width() == 2 && !base.isMulticell()) {
                setClusterWidth(row, m_lastX, 1);
                if (cur.y == m_lastY && cur.pendingWrap && cur.x == m_lastX + 1) {
                    cur.pendingWrap = false; // the freed cell is where the next character goes
                } else if (cur.y == m_lastY && cur.x == m_lastX + 2 && !cur.pendingWrap) {
                    --cur.x;
                }
            }
            return;
        }
    } else if (m_modes.graphemeClustering) {
        m_segmenter.reset();
        m_segmenter.breaksBefore(props);
    }

    int width = charWidth(props);
    if (width == 0) {
        // A combining mark with no cluster to join: attach to the cell before the cursor.
        const int x = cur.pendingWrap ? cur.x : cur.x - 1;
        if (x >= 0) {
            Row& row = scr.row(cur.y);
            int baseX = x;
            if (row.cells[std::size_t(baseX)].isTail() && baseX > 0) {
                --baseX;
            }
            if (const Cell base = row.cells[std::size_t(baseX)]; base.isMulticell()) {
                // kitty: a combining character joins the block it follows.
                // Each row of a block keeps the block's text under its left
                // column, so the mark goes to every row still on the screen.
                const MulticellParams* params = scr.multicellParams(row, baseX);
                const int left = baseX - base.multicellDx();
                const int top = cur.y - base.multicellDy();
                const int bottom = std::min(top + (params ? params->scale : 1), rows());
                for (int y = std::max(top, 0); y < bottom; ++y) {
                    Row& blockRow = scr.row(y);
                    const Cell& c = blockRow.cells[std::size_t(left)];
                    if (c.isMulticell() && c.multicellDx() == 0 && c.multicellDy() == y - top) {
                        scr.appendGrapheme(blockRow, left, cp);
                    }
                }
            } else {
                scr.appendGrapheme(row, baseX, cp);
            }
        }
        return;
    }

    if (cur.pendingWrap && m_modes.autowrap) {
        scr.row(cur.y).wrapped = true;
        carriageReturn();
        index();
    }
    cur.pendingWrap = false;

    // The cursor's row, looked up once and again only where the cursor
    // moves to another line, which also has its own right edge.
    Row* line = &scr.row(cur.y);
    int right = rightEdge(*line, cur.x);
    cur.x = std::min(cur.x, right); // never into the hidden half of a double-width line
    // Text sizing: writing into a multicell block (kitty's rules). The top
    // left cell erases it, the rest of its top row turns it into spaces, and
    // in its lower rows the text goes after the block. It wraps at most once:
    // after a wrap the cursor is at the left edge, and a block that does not
    // fit from there never will. index() also stays put on the last row below
    // the scroll region, so a second wrap could land on the same block again.
    bool wrapped = false;
    while (line->cells[std::size_t(cur.x)].isMulticell()) {
        const Cell& c = line->cells[std::size_t(cur.x)];
        if (c.multicellDy() == 0) {
            scr.eraseMulticell(cur.y, cur.x, c.multicellDx() != 0);
            break;
        }
        const MulticellParams* p = scr.multicellParams(*line, cur.x);
        const int next = cur.x - c.multicellDx() + (p ? p->columns() : 1);
        if (next <= cur.x) {
            // A block whose cells do not lead past it, as one whose
            // parameters went would: the text would never move on. It goes,
            // as a block that does not fit does.
            scr.eraseMulticell(cur.y, cur.x);
            break;
        }
        if (next <= right) {
            cur.x = next;
        } else if (m_modes.autowrap && !wrapped) {
            wrapped = true;
            line->wrapped = true;
            carriageReturn();
            index();
            line = &scr.row(cur.y);
            right = rightEdge(*line, cur.x);
        } else {
            scr.eraseMulticell(cur.y, cur.x);
            break;
        }
    }
    if (width == 2 && cur.x >= right) {
        if (right == 0) {
            width = 1;
        } else if (m_modes.autowrap) {
            scr.eraseCells(*line, cur.x, cur.x + 1, StyleTable::DefaultId);
            line->cells[std::size_t(cur.x)].setSpacerHead(true);
            line->wrapped = true;
            carriageReturn();
            index();
            line = &scr.row(cur.y);
            right = rightEdge(*line, cur.x);
        } else {
            width = 1;
            cp = Unicode::ReplacementCharacter;
        }
    }

    Row& row = *line;
    if (insertsAt(cur.x)) {
        const std::uint32_t fill = StyleTable::DefaultId;
        scr.insertCells(row, cur.x, right, width, fill);
    }
    scr.writeCell(row, cur.x, cp, scr.penId(), width);
    m_lastPrinted = sent;
    m_lastX = cur.x;
    m_lastY = cur.y;

    if (cur.x + width > right) {
        cur.x = right;
        cur.pendingWrap = true;
    } else {
        cur.x += width;
    }
}

int Terminal::clusterWidth(std::u32string_view cluster) const noexcept
{
    if (cluster.empty()) {
        return 0;
    }
    int width = charWidth(Unicode::props(cluster[0]));
    for (std::size_t i = 1; i < cluster.size(); ++i) {
        if (width == 1 && widensCluster(cluster[i - 1], cluster[i], Unicode::props(cluster[i]))) {
            width = 2;
        } else if (width == 2 && narrowsCluster(cluster[i - 1], cluster[i])) {
            width = 1;
        }
    }
    return width;
}

void Terminal::setClusterWidth(Row& row, int x, int width)
{
    Screen& scr = *m_active;
    Cell& cell = row.cells[std::size_t(x)];
    const char32_t base = cell.codepoint();
    const std::u32string extra(scr.graphemeExtra(row, x));
    if (width == 2 && insertsAt(x + 1)) {
        // The tail needs a cell of its own: shift the text after it.
        scr.insertCells(row, x + 1, rightEdge(row, x), 1, StyleTable::DefaultId);
    }
    // writeCell releases the old style before it takes the new one; this
    // reference keeps the style alive in between.
    const std::uint32_t style = cell.styleId();
    scr.styles().retain(style);
    scr.writeCell(row, x, base, style, width);
    scr.styles().release(style);
    for (char32_t e : extra) {
        scr.appendGrapheme(row, x, e);
    }
}

void Terminal::printAscii(const char* text, std::size_t length)
{
    // Charsets and insert mode change what printing does: take the full path.
    if (m_charsets[m_gl] != Charset::Ascii || m_singleShift != 0 || m_modes.insert || m_vt52Address > 0) {
        for (std::size_t i = 0; i < length; ++i) {
            print(char32_t(static_cast<unsigned char>(text[i])));
        }
        return;
    }
    // The first character joins the previous cluster only after a Prepend
    // (GB9b), which the full path handles. An ASCII character never joins
    // anything else, so the rest skip segmentation and go straight into the
    // row. Most runs are short (between escape sequences), so the first
    // character matters.
    std::size_t i = 0;
    if (m_lastX >= 0 && m_modes.graphemeClustering && m_segmenter.joinsAscii()) {
        print(char32_t(static_cast<unsigned char>(text[0])));
        i = 1;
    }
    ++m_contentWrites; // the cells below change in place
    Screen& scr = *m_active;
    StyleTable& styles = scr.styles();
    Cursor& cur = cursor();
    while (i < length) {
        Row& row = scr.row(cur.y);
        if (cur.pendingWrap || row.cells[std::size_t(cur.x)].isMulticell() || row.lineSize != LineSize::Single) {
            // Wrapping, multicell blocks and double-width lines are the full path's job.
            print(char32_t(static_cast<unsigned char>(text[i++])));
            continue;
        }
        // The run fills the row from the cursor to the right edge at most,
        // with the row, the column and the pen in locals: stores into the
        // cells could alias members, which the compiler then reloads for
        // each cell.
        const int x0 = cur.x;
        const int right = (x0 <= m_margins.right) ? m_margins.right : scr.cols() - 1;
        Cell* const cells = row.cells.data();
        const std::uint32_t pen = scr.penId();
        const std::size_t room = std::size_t(right - x0 + 1);
        const std::size_t count = std::min(length - i, room);
        std::uint32_t retained = 0; // references to the pen that the run takes
        std::size_t k = 0;
        for (; k < count; ++k) {
            const auto ch = char32_t(static_cast<unsigned char>(text[i + k]));
            Cell& c = cells[std::size_t(x0) + k];
            if (c.isPlainNarrow()) {
                if (const std::uint32_t old = c.styleId(); old != pen) {
                    styles.release(old);
                    ++retained;
                }
                c = Cell::narrow(ch, pen);
            } else if (c.isMulticell()) {
                break;
            } else {
                scr.writeCell(row, x0 + int(k), ch, pen, 1); // breaks up a wide character
            }
        }
        styles.retain(pen, retained);
        if (k > 0) {
            // What REP repeats, as print() sets it: a character that starts
            // a cell. One that joined a cluster in print() leaves it.
            m_lastPrinted = char32_t(static_cast<unsigned char>(text[i + k - 1]));
        }
        i += k;
        if (k > 0) {
            m_lastX = x0 + int(k) - 1;
            m_lastY = cur.y;
            if (i < length && m_modes.graphemeClustering) {
                // The cluster ends in an ASCII character now: print() of
                // the character that wraps must not join it to what came
                // before the run (a Prepend). The end of the run does the
                // same for the last part.
                m_segmenter.breaksBeforeSimple();
            }
        }
        if (k == room) {
            cur.x = right;
            cur.pendingWrap = true;
        } else {
            cur.x = x0 + int(k);
        }
    }
    if (m_modes.graphemeClustering) {
        // The cluster now ends in this ASCII character. breaksBeforeSimple()
        // sets every part of the state, as reset() and breaksBefore() of an
        // ASCII character would.
        m_segmenter.breaksBeforeSimple();
    }
}

void Terminal::printCodepoints(const char32_t* cps, std::size_t n)
{
    // Charsets and insert mode change what printing does: take the full path.
    if (m_singleShift != 0 || m_modes.insert || m_vt52Address > 0 || m_charsets[m_gl] != Charset::Ascii) {
        for (std::size_t i = 0; i < n; ++i) {
            print(cps[i]);
        }
        return;
    }
    ++m_contentWrites; // the cells below change in place
    Screen& scr = *m_active;
    Cursor& cur = cursor();
    Row* line = nullptr;
    int lineY = -1;
    // The pen is interned where the first cell takes it, as print() does: a
    // character that joins a cluster interns nothing. Printing does not
    // change the pen, so the id holds for the rest of the run.
    std::uint32_t pen = StyleTable::DefaultId;
    bool havePen = false;
    for (std::size_t i = 0; i < n; ++i) {
        const char32_t cp = cps[i];
        const Unicode::Props props = cp < 0x80 ? Unicode::Props{} : propsOf(cp);
        // A simple character (class Other, no emoji or conjunct rules) that
        // cannot join the cluster before it goes straight into the row;
        // everything else, and any wrapping, is the full path's.
        const bool simple = props.graphemeBreak == Unicode::GraphemeBreak::Other && !props.extendedPictographic
            && props.conjunctBreak == Unicode::ConjunctBreak::None && props.width != 0;
        if (!simple || cur.pendingWrap || (m_lastX >= 0 && m_modes.graphemeClustering && m_segmenter.joinsAscii())) {
            print(cp);
            line = nullptr;
            continue;
        }
        if (lineY != cur.y || !line) {
            line = &scr.row(cur.y);
            lineY = cur.y;
        }
        const int right = (cur.x <= m_margins.right) ? m_margins.right : scr.cols() - 1;
        const int width = charWidth(props);
        if (line->lineSize != LineSize::Single || line->cells[std::size_t(cur.x)].isMulticell()
            || (width == 2 && cur.x >= right)) {
            print(cp);
            line = nullptr;
            continue;
        }
        if (m_modes.graphemeClustering) {
            m_segmenter.breaksBeforeSimple();
        }
        if (!havePen) {
            pen = scr.penId();
            havePen = true;
        }
        Cell& c = line->cells[std::size_t(cur.x)];
        const bool plainCell = !c.hasGrapheme() && !c.isSpacerHead();
        if (width == 1 && plainCell && c.width() == 1) {
            // As printAscii(): a narrow character over a narrow cell.
            if (c.styleId() != pen) {
                scr.styles().release(c.styleId());
                scr.styles().retain(pen);
                c.setStyleId(pen);
            }
            c.setCodepoint(cp);
        } else if (Cell* tail = width == 2 ? &line->cells[std::size_t(cur.x + 1)] : nullptr; tail && plainCell
                   && !tail->hasGrapheme() && !tail->isSpacerHead() && !tail->isMulticell()
                   && ((c.width() == 1 && tail->width() == 1) || (c.width() == 2 && tail->isTail()))) {
            // A wide character over two narrow cells, or over one wide
            // character: no neighbour changes, so the pair is written in place.
            scr.styles().release(c.styleId());
            scr.styles().release(tail->styleId());
            c = Cell{};
            c.setCodepoint(cp);
            c.setStyleId(pen);
            c.setWidth(2);
            *tail = Cell{};
            tail->setStyleId(pen);
            tail->setWidth(0);
            scr.styles().retain(pen, 2);
        } else {
            scr.writeCell(*line, cur.x, cp, pen, width); // breaks up a wide character or a block
        }
        m_lastPrinted = cp;
        m_lastX = cur.x;
        m_lastY = cur.y;
        if (cur.x + width > right) {
            cur.x = right;
            cur.pendingWrap = true;
        } else {
            cur.x += width;
        }
    }
}

void Terminal::repeatLast(int n)
{
    if (m_lastPrinted == 0) {
        return;
    }
    const char32_t cp = m_lastPrinted;
    n = std::min(n, 65535);
    // The character repeats as the program sent it, through the G-set in GL
    // now (xterm, kitty). A pending single shift waits for the next character
    // that the program sends.
    const int singleShift = std::exchange(m_singleShift, 0);
    if (m_modes.insert) {
        repeatInserting(cp, n);
    } else if (cp >= 0x20 && cp < 0x7F) {
        // Printable ASCII: through the run fast path, a chunk at a time.
        // Each repetition starts its own cluster, as below.
        char chunk[256];
        std::memset(chunk, int(cp), sizeof chunk);
        m_lastX = -1;
        while (n > 0) {
            const int count = std::min(n, int(sizeof chunk));
            printAscii(chunk, std::size_t(count));
            n -= count;
        }
    } else {
        for (int i = 0; i < n; ++i) {
            m_lastX = -1;
            print(cp);
        }
    }
    m_singleShift = singleShift;
}

void Terminal::repeatInserting(char32_t cp, int n)
{
    // Under IRM each print() shifts the rest of the line by itself, so a
    // long REP would move the line once per character. The repeats that fit
    // on the line are inserted with one shift instead; the one that reaches
    // the edge, and any wrap, take print().
    const Unicode::Props props = Unicode::props(cp);
    const int width = charWidth(props);
    while (n > 0) {
        Cursor& cur = cursor();
        Row& row = m_active->row(cur.y);
        const int right = rightEdge(row, cur.x);
        const int room = width > 0 && !cur.pendingWrap && cur.x <= right ? (right - cur.x + 1) / width : 0;
        if (room < 2 || !insertsAt(cur.x) || m_charsets[m_gl] != Charset::Ascii
            || row.cells[std::size_t(cur.x)].isMulticell()) {
            m_lastX = -1;
            print(cp);
            --n;
            continue;
        }
        const int k = std::min(n, room - 1);
        m_active->insertCells(row, cur.x, right, k * width, StyleTable::DefaultId);
        for (int i = 0; i < k; ++i) {
            m_active->writeCell(row, cur.x, cp, m_active->penId(), width);
            cur.x += width;
        }
        // As print() leaves it: the last repeat starts a cluster marks can join.
        m_lastX = cur.x - width;
        m_lastY = cur.y;
        if (m_modes.graphemeClustering) {
            m_segmenter.reset();
            m_segmenter.breaksBefore(props);
        }
        n -= k;
    }
}

// --- C0 --------------------------------------------------------------------

void Terminal::execute(std::uint8_t c)
{
    m_lastX = -1;
    switch (c) {
    case 0x07:
        m_host.bell();
        break;
    case 0x08:
        backspace();
        break;
    case 0x09:
        horizontalTab(1);
        break;
    case 0x0A:
    case 0x0B:
    case 0x0C:
        lineFeed();
        break;
    case 0x0D:
        carriageReturn();
        break;
    case 0x0E:
        m_gl = 1;
        break;
    case 0x0F:
        m_gl = 0;
        break;
    default:
        break;
    }
}

void Terminal::carriageReturn()
{
    Cursor& cur = cursor();
    cur.x = (m_modes.originMode || cur.x >= m_margins.left) ? m_margins.left : 0;
    cur.pendingWrap = false;
}

void Terminal::lineFeed()
{
    index();
    if (m_modes.newline) {
        carriageReturn();
    }
}

void Terminal::index()
{
    Cursor& cur = cursor();
    cur.pendingWrap = false;
    if (cur.y == m_margins.bottom) {
        if (cur.x >= m_margins.left && cur.x <= m_margins.right) {
            scrollRegion(m_margins, 1, true, true);
        }
    } else if (cur.y < rows() - 1) {
        ++cur.y;
    }
    clampToLine();
}

void Terminal::reverseIndex()
{
    Cursor& cur = cursor();
    cur.pendingWrap = false;
    if (cur.y == m_margins.top) {
        if (cur.x >= m_margins.left && cur.x <= m_margins.right) {
            scrollRegion(m_margins, 1, false);
        }
    } else if (cur.y > 0) {
        --cur.y;
    }
    clampToLine();
}

void Terminal::backspace()
{
    Cursor& cur = cursor();
    const bool reverse = m_modes.autowrap && (m_modes.reverseWrap || m_modes.reverseWrapExtended);
    if (cur.pendingWrap) {
        cur.pendingWrap = false;
        if (reverse) {
            return; // undoes the pending wrap, as xterm does
        }
    }
    const int left = cur.x >= m_margins.left ? m_margins.left : 0;
    if (cur.x > left) {
        --cur.x;
        return;
    }
    if (reverse) {
        reverseWrapStep();
    }
}

void Terminal::reverseWrapStep()
{
    Cursor& cur = cursor();
    // Reverse wrap: to the right margin of the line above. Mode 45 only
    // follows soft wraps (editing a long wrapped line); 1045 crosses any
    // line and wraps from the top margin to the bottom one.
    const int top = cur.y >= m_margins.top ? m_margins.top : 0;
    const int bottom = cur.y <= m_margins.bottom ? m_margins.bottom : rows() - 1;
    if (cur.y > top) {
        if (m_modes.reverseWrapExtended || m_active->row(cur.y - 1).wrapped) {
            --cur.y;
            cur.x = m_margins.right;
        }
    } else if (m_modes.reverseWrapExtended) {
        cur.y = bottom;
        cur.x = m_margins.right;
    }
    clampToLine();
}

void Terminal::horizontalTab(int count)
{
    Cursor& cur = cursor();
    if (cur.pendingWrap) {
        if (!m_modes.moreFix || !m_modes.autowrap) {
            return; // the wrap stays pending (xterm)
        }
        // Mode 41: wrap first, so the tab lands on the next line.
        m_active->row(cur.y).wrapped = true;
        ++m_contentWrites;
        carriageReturn();
        index();
    }
    const int right = cur.x <= m_margins.right ? m_margins.right : cols() - 1;
    while (count-- > 0 && cur.x < right) {
        ++cur.x;
        while (cur.x < right && !m_tabStops[std::size_t(cur.x)]) {
            ++cur.x;
        }
    }
    cur.pendingWrap = false;
    clampToLine();
}

void Terminal::backTab(int count)
{
    // Unlike forward tabs, CBT is not bounded by the left margin (xterm).
    Cursor& cur = cursor();
    while (count-- > 0 && cur.x > 0) {
        --cur.x;
        while (cur.x > 0 && !m_tabStops[std::size_t(cur.x)]) {
            --cur.x;
        }
    }
    cur.pendingWrap = false;
}

// --- cursor movement -------------------------------------------------------

void Terminal::setCursor(int row, int col)
{
    Cursor& cur = cursor();
    if (m_modes.originMode) {
        cur.y = std::clamp(m_margins.top + row, m_margins.top, m_margins.bottom);
        cur.x = std::clamp(m_margins.left + col, m_margins.left, m_margins.right);
    } else {
        cur.y = std::clamp(row, 0, rows() - 1);
        cur.x = std::clamp(col, 0, cols() - 1);
    }
    cur.pendingWrap = false;
    clampToLine();
}

int Terminal::rightEdge(const Row& row, int x) const
{
    int right = x <= m_margins.right ? m_margins.right : cols() - 1;
    if (row.lineSize != LineSize::Single) {
        right = std::min(right, std::max(1, cols() / 2) - 1); // as lineRight()
    }
    return right;
}

int Terminal::lineRight(int right) const
{
    if (m_active->row(m_active->cursor.y).lineSize == LineSize::Single) {
        return right;
    }
    return std::min(right, std::max(1, cols() / 2) - 1);
}

void Terminal::clampToLine()
{
    Cursor& cur = cursor();
    cur.x = std::min(cur.x, lineRight(cols() - 1));
}

void Terminal::setLineSize(LineSize size)
{
    // DECDWL / DECDHL / DECSWL. Blocks on the line cannot be doubled.
    Row& row = m_active->row(cursor().y);
    ++m_contentWrites; // the text of a double-width line is its left half
    if (row.multicell()) {
        for (int x = 0; x < cols(); ++x) {
            if (row.cells[std::size_t(x)].isMulticell()) {
                m_active->eraseMulticell(cursor().y, x);
            }
        }
    }
    row.lineSize = size;
    clampToLine();
}

void Terminal::textSizing(std::string_view args)
{
    // kitty's OSC 66 ; metadata ; text.
    const auto semi = args.find(';');
    if (semi == std::string_view::npos) {
        return;
    }
    const std::string_view metadata = args.substr(0, semi);
    const std::string_view text = args.substr(semi + 1);
    if (text.size() > 4096) {
        return;
    }
    int s = 1, w = 0, n = 0, d = 0, v = 0, h = 0;
    std::size_t pos = 0;
    while (pos <= metadata.size()) {
        const auto colon = metadata.find(':', pos);
        std::string_view kv = metadata.substr(pos, colon == std::string_view::npos ? colon : colon - pos);
        while (!kv.empty() && kv.front() == ' ') {
            kv.remove_prefix(1);
        }
        while (!kv.empty() && kv.back() == ' ') {
            kv.remove_suffix(1);
        }
        if (kv.size() >= 3 && kv[1] == '=') {
            int value = -1;
            std::from_chars(kv.data() + 2, kv.data() + kv.size(), value);
            auto set = [&](int& target, int lo, int hi) {
                if (value >= lo && value <= hi) {
                    target = value;
                }
            };
            switch (kv[0]) {
            case 's':
                set(s, 1, 7);
                break;
            case 'w':
                set(w, 0, 7);
                break;
            case 'n':
                set(n, 0, 15);
                break;
            case 'd':
                set(d, 0, 15);
                break;
            case 'v':
                set(v, 0, 2);
                break;
            case 'h':
                set(h, 0, 2);
                break;
            default:
                break;
            }
        }
        if (colon == std::string_view::npos) {
            break;
        }
        pos = colon + 1;
    }
    if (d != 0 && n >= d) {
        n = d = 0; // the fraction must be below one
    }

    // Decode the text; ill-formed sequences become U+FFFD, controls and NUL go.
    std::u32string cps;
    for (std::size_t i = 0; i < text.size();) {
        char32_t cp = 0;
        if (!detail::nextUtf8(text, i, cp)) {
            cp = Unicode::ReplacementCharacter;
            ++i;
        }
        if (!detail::isControl(cp)) {
            cps.push_back(cp);
        }
    }
    if (cps.empty()) {
        // No text, also once controls are dropped: kitty ignores the code
        // (screen_handle_multicell_command), whatever its metadata says.
        return;
    }

    if (s == 1 && w == 0 && d == 0) {
        // Nothing to size: ordinary text, but written as sent, as sized text
        // is. Kitty has no G-sets, so they do not map it.
        const CharsetBypass bypass(m_charsets[m_gl], m_singleShift);
        for (char32_t cp : cps) {
            print(cp);
        }
        return;
    }
    MulticellParams params{std::uint8_t(s), 1, std::uint8_t(n), std::uint8_t(d), std::uint8_t(v), std::uint8_t(h)};
    if (w > 0) {
        // Everything in one block of s*w by s cells.
        params.width = std::uint8_t(w);
        placeMulticell(cps[0], std::u32string_view(cps).substr(1), params);
    } else {
        // Cell by cell: each grapheme cluster gets a block as wide as it is.
        Unicode::GraphemeSegmenter seg;
        std::size_t start = 0;
        auto flush = [&](std::size_t end) {
            if (end <= start) {
                return;
            }
            const std::u32string_view cluster = std::u32string_view(cps).substr(start, end - start);
            const int width = clusterWidth(cluster);
            if (width > 0) {
                params.width = std::uint8_t(width);
                placeMulticell(cluster[0], cluster.substr(1), params);
            }
        };
        for (std::size_t i = 0; i < cps.size(); ++i) {
            if (seg.breaksBefore(Unicode::props(cps[i])) && i > start) {
                flush(i);
                start = i;
            }
        }
        flush(cps.size());
    }
    m_lastX = -1;
}

void Terminal::placeMulticell(char32_t cp, std::u32string_view extra, const MulticellParams& params)
{
    Cursor& cur = cursor();
    const int width = params.columns();
    const int height = params.scale;
    if (width > cols() || height > rows()) {
        return; // never fits: discarded
    }
    ++m_contentWrites; // wrap flags and line sizes change in place
    if (cur.pendingWrap) {
        if (m_modes.autowrap) {
            m_active->row(cur.y).wrapped = true;
            carriageReturn();
            index();
        }
        cur.pendingWrap = false;
    }
    const int right = cur.x <= m_margins.right ? m_margins.right : cols() - 1;
    const int left = cur.x >= m_margins.left ? m_margins.left : 0;
    if (cur.x + width - 1 > right) {
        if (m_modes.autowrap && right - left + 1 >= width) {
            m_active->row(cur.y).wrapped = true;
            carriageReturn();
            index();
        } else {
            cur.x = std::max(0, right - width + 1); // back up until it fits
        }
    }
    // Rows below the cursor for the block, scrolling if it would overhang.
    const bool inRegion = cur.y >= m_margins.top && cur.y <= m_margins.bottom;
    const int top = inRegion ? m_margins.top : 0;
    const int bottom = inRegion ? m_margins.bottom : rows() - 1;
    if (bottom - top + 1 < height) {
        return;
    }
    while (cur.y + height - 1 > bottom) {
        Region r = inRegion ? m_margins : Region{0, rows() - 1, 0, cols() - 1};
        scrollRegion(r, 1, true, r.top == 0 && r.left == 0 && r.right == cols() - 1);
        --cur.y;
    }
    // Lines that hold a block are single size, as setLineSize() keeps them:
    // kitty has no double-size lines, and a block must not reach a hidden half.
    for (int dy = 0; dy < height; ++dy) {
        m_active->row(cur.y + dy).lineSize = LineSize::Single;
    }
    m_active->writeMulticell(cur.y, cur.x, cp, extra, m_active->penId(), params);
    cur.x += width;
    if (cur.x > right) {
        cur.x = right;
        cur.pendingWrap = true;
    }
}

void Terminal::moveCursorRelative(int dx, int dy)
{
    Cursor& cur = cursor();
    if (dy != 0) {
        // CUU/CUD stop at the margins when starting inside them.
        const int top = cur.y >= m_margins.top ? m_margins.top : 0;
        const int bottom = cur.y <= m_margins.bottom ? m_margins.bottom : rows() - 1;
        cur.y = std::clamp(cur.y + dy, top, bottom);
    }
    if (dx != 0) {
        const int left = cur.x >= m_margins.left ? m_margins.left : 0;
        const int right = cur.x <= m_margins.right ? m_margins.right : cols() - 1;
        cur.x = std::clamp(cur.x + dx, left, right);
    }
    cur.pendingWrap = false;
    clampToLine();
}

// --- erasing / editing -----------------------------------------------------

bool Terminal::spares(bool selective) const noexcept
{
    // DEC protection only stops the selective erases; ISO protection only
    // stops the ordinary ones.
    return selective ? m_protection == Protection::Dec : m_protection == Protection::Iso;
}

void Terminal::eraseSpan(Row& row, int x0, int x1, std::uint32_t fill, bool selective)
{
    Screen& scr = *m_active;
    if (!spares(selective)) {
        scr.eraseCells(row, x0, x1, fill);
        return;
    }
    // Erase the runs of unprotected cells between protected ones.
    const StyleTable& styles = scr.styles();
    x1 = std::min(x1, cols());
    int x = std::max(x0, 0);
    while (x < x1) {
        while (x < x1 && styles.get(row.cells[std::size_t(x)].styleId()).has(Attr::Protected)) {
            ++x;
        }
        const int start = x;
        while (x < x1 && !styles.get(row.cells[std::size_t(x)].styleId()).has(Attr::Protected)) {
            ++x;
        }
        if (x > start) {
            scr.eraseCells(row, start, x, fill);
        }
    }
}

void Terminal::eraseWholeRow(Row& row, std::uint32_t fill, bool selective)
{
    // Clears the row's flags too (wrap, prompt marks) unless cells survive.
    if (spares(selective)) {
        eraseSpan(row, 0, cols(), fill, selective);
    } else {
        m_active->eraseRow(row, fill);
    }
}

void Terminal::setProtection(bool on, bool iso)
{
    Style pen = cursor().pen;
    pen.attrs = std::uint16_t(on ? (pen.attrs | Attr::Protected) : (pen.attrs & ~Attr::Protected));
    m_active->setPen(pen);
    if (on) {
        m_protection = iso ? Protection::Iso : Protection::Dec;
    }
}

void Terminal::eraseDisplay(int mode, bool selective)
{
    // ED 2 on the primary screen leaves rows whose ids name the text that
    // comes next (textEpoch()), and so does ED 0 from the top left corner,
    // which erases the same rows (clear as CSI H CSI J). ED 22 moves the text
    // into the scrollback with its ids first.
    const bool fromHome = mode == 0 && cursor().x == 0 && cursor().y == 0;
    bool renews = (mode == 2 || mode == 22 || fromHome) && !m_modes.altScreen && !selective;
    if (mode == 22) {
        // kitty: the screen goes into the scrollback, down to its last line
        // with text, and is then erased as ED 2. Only the primary screen
        // with the full scrolling region has a scrollback to go to.
        if (!m_modes.altScreen && m_margins.top == 0 && m_margins.bottom == rows() - 1) {
            renews = false;
            int used = rows();
            while (used > 0 && std::ranges::all_of(m_active->row(used - 1).cells, &Cell::isEmpty)) {
                --used;
            }
            if (used > 0) {
                scrollRegion(Region{0, rows() - 1, 0, cols() - 1}, used, true, true);
            }
        }
        mode = 2;
    }
    if (mode == 2 || mode == 3) {
        m_extraCursors.clear();
    }
    ++m_contentWrites; // a selective erase can spare every cell, but not the wrap flag
    Screen& scr = *m_active;
    Cursor& cur = cursor();
    const std::uint32_t fill = acquireFill();
    switch (mode) {
    case 0:
        eraseSpan(scr.row(cur.y), cur.x, cols(), fill, selective);
        scr.row(cur.y).wrapped = false;
        for (int y = cur.y + 1; y < rows(); ++y) {
            eraseWholeRow(scr.row(y), fill, selective);
        }
        if (!selective) {
            GraphicsStore& graphics = m_graphics[m_modes.altScreen ? 1 : 0];
            graphics.eraseInternalCells(cur.y, cur.y, cur.x, cols() - 1, scr, m_cellWidth, m_cellHeight);
            graphics.eraseInternalCells(cur.y + 1, rows() - 1, 0, cols() - 1, scr, m_cellWidth, m_cellHeight);
        }
        // From the top left corner it erases the whole screen, as ED 2: the
        // output of a running command goes on from the top.
        if (fromHome && !selective) {
            outputScreenErased();
        }
        if (renews)
            ++m_rowRenewals;
        break;
    case 1:
        for (int y = 0; y < cur.y; ++y) {
            eraseWholeRow(scr.row(y), fill, selective);
        }
        eraseSpan(scr.row(cur.y), 0, cur.x + 1, fill, selective);
        if (!selective) {
            GraphicsStore& graphics = m_graphics[m_modes.altScreen ? 1 : 0];
            graphics.eraseInternalCells(0, cur.y - 1, 0, cols() - 1, scr, m_cellWidth, m_cellHeight);
            graphics.eraseInternalCells(cur.y, cur.y, 0, cur.x, scr, m_cellWidth, m_cellHeight);
        }
        break;
    case 2:
        for (int y = 0; y < rows(); ++y) {
            eraseWholeRow(scr.row(y), fill, selective);
        }
        m_graphics[m_modes.altScreen ? 1 : 0].clearPlacements(scr, m_cellWidth, m_cellHeight);
        if (!selective) {
            outputScreenErased();
        }
        if (renews)
            ++m_rowRenewals;
        break;
    case 3:
        // Only the saved lines go (xterm): images on the screen stay with its text.
        scr.clearHistory();
        dropGoneImages(m_graphics[m_modes.altScreen ? 1 : 0], scr);
        break;
    default:
        break;
    }
    releaseFill(fill);
    cur.pendingWrap = false;
}

void Terminal::outputScreenErased()
{
    if (m_modes.altScreen || !m_commandRunning) {
        return;
    }
    // A running command cleared the screen (clear, ^L): its output goes on
    // from the top. A start left on an erased row below the cursor would
    // leave the output empty.
    const Screen& scr = *m_primary;
    const Mark top{scr.rowsDropped() + scr.historySize(), 0, true};
    if (m_outputStart.valid && m_outputStart.row >= top.row) {
        m_outputStart = top;
    }
    if (!m_semanticRegions.empty() && m_semanticRegions.back().open
        && m_semanticRegions.back().kind == SemanticZoneKind::Output && m_semanticRegions.back().start.row >= top.row) {
        m_semanticRegions.back().start = {top.row, 0};
    }
}

void Terminal::eraseLine(int mode, bool selective)
{
    ++m_contentWrites; // as eraseDisplay()
    Screen& scr = *m_active;
    Cursor& cur = cursor();
    Row& row = scr.row(cur.y);
    const std::uint32_t fill = acquireFill();
    switch (mode) {
    case 0:
        eraseSpan(row, cur.x, cols(), fill, selective);
        row.wrapped = false;
        break;
    case 1:
        eraseSpan(row, 0, cur.x + 1, fill, selective);
        break;
    case 2:
        eraseSpan(row, 0, cols(), fill, selective);
        row.wrapped = false;
        break;
    default:
        break;
    }
    // A selective erase spares more than protected cells: images are not
    // characters, so DECSEL and DECSED 0 and 1 leave them.
    if (mode >= 0 && mode <= 2 && !selective) {
        const int first = mode == 0 ? cur.x : 0;
        const int last = mode == 1 ? cur.x : cols() - 1;
        m_graphics[m_modes.altScreen ? 1 : 0].eraseInternalCells(cur.y, cur.y, first, last, scr, m_cellWidth,
                                                                 m_cellHeight);
    }
    releaseFill(fill);
    cur.pendingWrap = false;
}

void Terminal::insertLines(int n)
{
    Cursor& cur = cursor();
    if (cur.y < m_margins.top || cur.y > m_margins.bottom || cur.x < m_margins.left || cur.x > m_margins.right) {
        return;
    }
    Region r = m_margins;
    r.top = cur.y;
    scrollRegion(r, n, false);
    cur.x = m_margins.left;
    cur.pendingWrap = false;
}

void Terminal::deleteLines(int n)
{
    Cursor& cur = cursor();
    if (cur.y < m_margins.top || cur.y > m_margins.bottom || cur.x < m_margins.left || cur.x > m_margins.right) {
        return;
    }
    Region r = m_margins;
    r.top = cur.y;
    scrollRegion(r, n, true);
    cur.x = m_margins.left;
    cur.pendingWrap = false;
}

void Terminal::insertChars(int n)
{
    Cursor& cur = cursor();
    if (cur.x < m_margins.left || cur.x > m_margins.right) {
        return;
    }
    const std::uint32_t fill = acquireFill();
    m_active->insertCells(m_active->row(cur.y), cur.x, m_margins.right, n, fill);
    releaseFill(fill);
    cur.pendingWrap = false;
}

void Terminal::deleteChars(int n)
{
    Cursor& cur = cursor();
    if (cur.x < m_margins.left || cur.x > m_margins.right) {
        return;
    }
    const std::uint32_t fill = acquireFill();
    m_active->deleteCells(m_active->row(cur.y), cur.x, m_margins.right, n, fill);
    releaseFill(fill);
    cur.pendingWrap = false;
}

void Terminal::insertColumns(int n)
{
    // DECIC: columns inserted at the cursor in every line of the scroll region.
    Cursor& cur = cursor();
    if (cur.x < m_margins.left || cur.x > m_margins.right || cur.y < m_margins.top || cur.y > m_margins.bottom) {
        return;
    }
    const std::uint32_t fill = acquireFill();
    for (int y = m_margins.top; y <= m_margins.bottom; ++y) {
        m_active->insertCells(m_active->row(y), cur.x, m_margins.right, n, fill);
    }
    releaseFill(fill);
    cur.pendingWrap = false;
}

void Terminal::deleteColumns(int n)
{
    // DECDC: columns deleted at the cursor in every line of the scroll region.
    Cursor& cur = cursor();
    if (cur.x < m_margins.left || cur.x > m_margins.right || cur.y < m_margins.top || cur.y > m_margins.bottom) {
        return;
    }
    const std::uint32_t fill = acquireFill();
    for (int y = m_margins.top; y <= m_margins.bottom; ++y) {
        m_active->deleteCells(m_active->row(y), cur.x, m_margins.right, n, fill);
    }
    releaseFill(fill);
    cur.pendingWrap = false;
}

void Terminal::backIndex()
{
    // DECBI: left one column; at the left margin the region scrolls right.
    Cursor& cur = cursor();
    cur.pendingWrap = false;
    if (cur.x == m_margins.left && cur.y >= m_margins.top && cur.y <= m_margins.bottom) {
        const std::uint32_t fill = acquireFill();
        for (int y = m_margins.top; y <= m_margins.bottom; ++y) {
            m_active->insertCells(m_active->row(y), m_margins.left, m_margins.right, 1, fill);
        }
        releaseFill(fill);
    } else if (cur.x > 0) {
        --cur.x;
    }
}

void Terminal::forwardIndex()
{
    // DECFI: right one column; at the right margin the region scrolls left.
    Cursor& cur = cursor();
    cur.pendingWrap = false;
    if (cur.x == m_margins.right && cur.y >= m_margins.top && cur.y <= m_margins.bottom) {
        const std::uint32_t fill = acquireFill();
        for (int y = m_margins.top; y <= m_margins.bottom; ++y) {
            m_active->deleteCells(m_active->row(y), m_margins.left, m_margins.right, 1, fill);
        }
        releaseFill(fill);
    } else if (cur.x < cols() - 1) {
        ++cur.x;
    }
    clampToLine();
}

void Terminal::eraseChars(int n)
{
    Cursor& cur = cursor();
    const std::uint32_t fill = acquireFill();
    eraseSpan(m_active->row(cur.y), cur.x, std::min(cols(), cur.x + n), fill, false);
    releaseFill(fill);
    cur.pendingWrap = false;
}

bool Terminal::rectFromParams(const Params& p, int first, int& top, int& left, int& bottom, int& right,
                              bool stream) const
{
    // Pt ; Pl ; Pb ; Pr starting at @p first: 1-based, relative to the
    // margins in origin mode, defaulting to the whole page, clipped to it.
    const bool origin = m_modes.originMode;
    const int top0 = origin ? m_margins.top : 0;
    const int left0 = origin ? m_margins.left : 0;
    const int bottomMax = origin ? m_margins.bottom : rows() - 1;
    const int rightMax = origin ? m_margins.right : cols() - 1;
    top = top0 + p.atOr(first, 1) - 1;
    left = left0 + p.atOr(first + 1, 1) - 1;
    bottom = p.at(first + 2) == 0 ? bottomMax : std::min(bottomMax, top0 + p.at(first + 2) - 1);
    right = p.at(first + 3) == 0 ? rightMax : std::min(rightMax, left0 + p.at(first + 3) - 1);
    return top <= bottom && (left <= right || (stream && top < bottom)) && top <= bottomMax && left <= rightMax;
}

void Terminal::fillRect(const Params& p)
{
    // DECFRA: Pch ; Pt ; Pl ; Pb ; Pr $ x, in the current rendition.
    const int ch = p.at(0);
    if (!((ch >= 32 && ch <= 126) || (ch >= 160 && ch <= 255))) {
        return;
    }
    int top, left, bottom, right;
    if (!rectFromParams(p, 1, top, left, bottom, right)) {
        return;
    }
    const std::uint32_t pen = m_active->penId();
    for (int y = top; y <= bottom; ++y) {
        Row& row = m_active->row(y);
        for (int x = left; x <= right; ++x) {
            m_active->writeCell(row, x, char32_t(ch), pen, 1);
        }
    }
}

void Terminal::eraseRect(const Params& p, bool selective)
{
    // DECERA / DECSERA: Pt ; Pl ; Pb ; Pr $ z / $ {
    int top, left, bottom, right;
    if (!rectFromParams(p, 0, top, left, bottom, right)) {
        return;
    }
    const std::uint32_t fill = selective ? StyleTable::DefaultId : acquireFill();
    for (int y = top; y <= bottom; ++y) {
        eraseSpan(m_active->row(y), left, right + 1, fill, selective);
    }
    if (!selective) {
        releaseFill(fill);
    }
}

void Terminal::copyRect(const Params& p)
{
    // DECCRA: Pts ; Pls ; Pbs ; Prs ; Pps ; Ptd ; Pld ; Ppd $ v. One page,
    // so the page numbers are ignored. Rows go one at a time through a
    // one-row buffer, in the order that reads each source row before the
    // copy can overwrite it, so source and destination may overlap.
    int top, left, bottom, right;
    if (!rectFromParams(p, 0, top, left, bottom, right)) {
        return;
    }
    const bool origin = m_modes.originMode;
    const int destTop = (origin ? m_margins.top : 0) + p.atOr(5, 1) - 1;
    const int destLeft = (origin ? m_margins.left : 0) + p.atOr(6, 1) - 1;
    const int bottomMax = origin ? m_margins.bottom : rows() - 1;
    const int rightMax = origin ? m_margins.right : cols() - 1;

    struct Copied
    {
        char32_t cp;
        std::uint32_t style;
        int width;
        std::u32string extra;
    };
    const int w = right - left + 1;
    const int h = bottom - top + 1;
    std::vector<Copied> buffer;
    buffer.reserve(std::size_t(w));
    StyleTable& styles = m_active->styles();
    const bool downward = destTop > top;
    for (int i = 0; i < h; ++i) {
        const int dy = downward ? h - 1 - i : i;
        if (destTop + dy > bottomMax) {
            continue;
        }
        const Row& source = m_active->row(top + dy);
        buffer.clear();
        for (int x = left; x <= right; ++x) {
            const Cell& c = source.cells[std::size_t(x)];
            Copied cell{c.codepoint(), c.styleId(), c.width(), std::u32string(m_active->graphemeExtra(source, x))};
            // Halves of wide characters cut by the rectangle become blanks,
            // and so do sized (OSC 66) blocks, which copy as no plain cells.
            if (c.isMulticell() || (c.isTail() ? x == left : (c.width() == 2 && x == right))) {
                cell = Copied{0, c.styleId(), 1, {}};
            }
            styles.retain(cell.style); // the source may be overwritten before we write
            buffer.push_back(std::move(cell));
        }
        Row& row = m_active->row(destTop + dy);
        for (int dx = 0; dx < w; ++dx) {
            const int x = destLeft + dx;
            const Copied& c = buffer[std::size_t(dx)];
            if (x <= rightMax && c.width != 0) {
                // A wide character the destination cuts becomes a blank,
                // without the marks that belonged to it.
                const bool cut = c.width == 2 && x + 1 > rightMax;
                m_active->writeCell(row, x, cut ? char32_t(0) : c.cp, c.style, cut ? 1 : c.width);
                if (!cut) {
                    for (char32_t e : c.extra) {
                        m_active->appendGrapheme(row, x, e);
                    }
                }
            }
            styles.release(c.style);
        }
    }
}

void Terminal::scrollUp(int n)
{
    scrollRegion(m_margins, n, true);
}

void Terminal::scrollDown(int n)
{
    scrollRegion(m_margins, n, false);
}

void Terminal::scrollRegion(const Region& r, int n, bool up, bool intoHistory)
{
    const std::uint32_t fill = acquireFill();
    const bool moved = up ? m_active->scrollUp(r, n, fill, intoHistory) : m_active->scrollDown(r, n, fill);
    releaseFill(fill);
    if (!moved) {
        return; // every cell kept its row id: nothing anchored needs to move
    }
    // Stable ids, as images, marks and selections hold them. n is the
    // count Screen clamped to the region's height.
    const Screen& scr = *m_active;
    const std::uint64_t base = scr.rowsDropped() + scr.historySize();
    RegionScroll scroll;
    scroll.top = base + std::uint64_t(r.top);
    scroll.bottom = base + std::uint64_t(r.bottom);
    scroll.left = r.left;
    scroll.right = r.right;
    scroll.fullWidth = r.left == 0 && r.right == cols() - 1;
    const int count = std::min(n, r.bottom - r.top + 1);
    scroll.delta = up ? -count : count;
    moveAnchors(scroll, false);
}

void Terminal::moveAnchors(const RegionScroll& scroll, bool drop)
{
    m_graphics[m_modes.altScreen ? 1 : 0].scrollRegion(scroll, *m_active, m_cellWidth, m_cellHeight, drop);
    if (!m_modes.altScreen) {
        // Shell marks are kept for the primary screen only. One whose cell
        // left the region is gone, as its text is.
        for (Mark* mark : marks()) {
            if (!mark->valid) {
                continue;
            }
            if (const auto to = scroll.map({mark->row, mark->col})) {
                mark->row = to->row;
            } else {
                // Output without its end would run on to the cursor.
                if (mark == &m_outputEnd)
                    m_outputStart = {};
                *mark = {};
            }
        }
        // Regions are kept in the order they began, not by row, so only an
        // upper bound on their rows can skip the walk. Most of them are in
        // the history, above the region.
        if (!m_semanticRegions.empty() && scroll.top <= m_semanticRegionsLastRow) {
            std::uint64_t last = 0;
            std::erase_if(m_semanticRegions, [&](SemanticRegion& region) {
                const auto start = scroll.map({region.start.row, region.start.col});
                if (!start) {
                    return true;
                }
                // An open region ends at the cursor: its stored end is not used.
                if (!region.open) {
                    const auto end = scroll.map({region.end.row, region.end.col});
                    if (!end) {
                        return true;
                    }
                    region.end.row = end->row;
                }
                region.start.row = start->row;
                last = std::max({last, region.start.row, region.end.row});
                return false;
            });
            m_semanticRegionsLastRow = last;
        }
    }
    m_host.regionScrolled(scroll);
}

void Terminal::setTopBottomMargins(int top, int bottom)
{
    top = top <= 0 ? 0 : top - 1;
    bottom = (bottom <= 0 || bottom > rows()) ? rows() - 1 : bottom - 1;
    if (top >= bottom) {
        return;
    }
    m_margins.top = top;
    m_margins.bottom = bottom;
    setCursor(0, 0);
}

void Terminal::setLeftRightMargins(int left, int right)
{
    if (!m_modes.leftRightMargins) {
        return;
    }
    left = left <= 0 ? 0 : left - 1;
    right = (right <= 0 || right > cols()) ? cols() - 1 : right - 1;
    if (left >= right) {
        return;
    }
    m_margins.left = left;
    m_margins.right = right;
    setCursor(0, 0);
}

void Terminal::saveCursor()
{
    const Cursor& cur = cursor();
    SavedCursor& s = m_active->savedCursor;
    s.x = cur.x;
    s.y = cur.y;
    s.pendingWrap = cur.pendingWrap;
    s.originMode = m_modes.originMode;
    const std::uint32_t penId = m_active->penId();
    m_active->styles().retain(penId);
    m_active->styles().release(s.penId);
    s.penId = penId;
    s.pen = cur.pen;
    std::copy(std::begin(m_charsets), std::end(m_charsets), std::begin(s.charsets));
    s.gl = m_gl;
    m_active->hasSavedCursor = true;
}

void Terminal::restoreCursor()
{
    Screen& scr = *m_active;
    if (!scr.hasSavedCursor) {
        // Nothing saved: home, default rendition, ASCII in GL (VT510, xterm).
        m_modes.originMode = false;
        scr.setPen(Style{});
        std::fill(std::begin(m_charsets), std::end(m_charsets), Charset::Ascii);
        m_gl = 0;
        setCursor(0, 0);
        return;
    }
    const SavedCursor& s = scr.savedCursor;
    scr.setPen(s.pen);
    m_modes.originMode = s.originMode;
    std::copy(std::begin(s.charsets), std::end(s.charsets), std::begin(m_charsets));
    m_gl = s.gl;
    Cursor& cur = cursor();
    cur.x = std::clamp(s.x, 0, cols() - 1);
    cur.y = std::clamp(s.y, 0, rows() - 1);
    if (m_modes.originMode) {
        // The margins may have moved since the save: origin mode keeps the
        // cursor inside them, or reports and relative moves start outside.
        cur.x = std::clamp(cur.x, m_margins.left, m_margins.right);
        cur.y = std::clamp(cur.y, m_margins.top, m_margins.bottom);
    }
    cur.pendingWrap = s.pendingWrap;
    clampToLine();
}

void Terminal::setAltScreen(bool on, bool saveRestoreCursor, bool clear)
{
    if (on == m_modes.altScreen) {
        return;
    }
    if (on) {
        if (saveRestoreCursor) {
            saveCursor();
        }
        const Cursor primaryCursor = m_primary->cursor;
        m_active = m_alternate.get();
        m_extraCursors.clear();
        m_modes.altScreen = true;
        syncKittyFlags();
        syncPointerShape();
        auto alternatePen = primaryCursor.pen;
        if (alternatePen.link) {
            const auto& source = m_primary->styles();
            alternatePen.link =
                m_alternate->styles().internLink(source.linkUri(alternatePen.link), source.linkId(alternatePen.link));
        }
        m_alternate->setPen(alternatePen);
        m_alternate->cursor.x = primaryCursor.x;
        m_alternate->cursor.y = primaryCursor.y;
        m_alternate->cursor.pendingWrap = primaryCursor.pendingWrap;
        if (clear) {
            m_graphics[1].clear(); // the images too, with their ids and any unfinished upload
            for (int y = 0; y < rows(); ++y) {
                m_alternate->eraseRow(m_alternate->row(y), StyleTable::DefaultId);
            }
        }
        // 47 and 1047 keep the screen's line sizes: the shared column can be
        // in the hidden half of a double-width line.
        clampToLine();
    } else {
        if (clear) {
            m_graphics[1].clear(); // the images too, with their ids and any unfinished upload
            for (int y = 0; y < rows(); ++y) {
                m_alternate->eraseRow(m_alternate->row(y), StyleTable::DefaultId);
            }
        }
        m_active = m_primary.get();
        m_extraCursors.clear();
        m_modes.altScreen = false;
        syncKittyFlags();
        syncPointerShape();
        if (saveRestoreCursor) {
            restoreCursor();
        } else {
            // Without 1049's save and restore the screens share one cursor,
            // and the rendition is the terminal's, not a screen's (xterm).
            const Cursor& alternateCursor = m_alternate->cursor;
            m_primary->cursor.x = alternateCursor.x;
            m_primary->cursor.y = alternateCursor.y;
            m_primary->cursor.pendingWrap = alternateCursor.pendingWrap;
            auto primaryPen = alternateCursor.pen;
            if (primaryPen.link) {
                const auto& source = m_alternate->styles();
                primaryPen.link =
                    m_primary->styles().internLink(source.linkUri(primaryPen.link), source.linkId(primaryPen.link));
            }
            m_primary->setPen(primaryPen);
            clampToLine();
        }
    }
    m_lastX = -1;
}

void Terminal::reset()
{
    // The rest of a download that waited for its answer is no output.
    m_heldInput.clear();
    m_parser.reset();
    fullReset();
    touch();
}

void Terminal::clearScreenAndHistory()
{
    m_lastX = -1; // the cells a mark could join are gone
    if (m_modes.altScreen) {
        m_primary->clearHistory();
        dropGoneImages(m_graphics[0], *m_primary);
    } else {
        eraseDisplay(3);
        eraseDisplay(2);
        setCursor(0, 0);
    }
    touch();
}

void Terminal::clearHistory()
{
    m_primary->clearHistory();
    dropGoneImages(m_graphics[0], *m_primary);
    touch();
}

void Terminal::setSynchronizedOutput(bool on)
{
    if (on && !m_modes.synchronizedOutput) {
        ++m_synchronizedOutputSerial;
    }
    m_modes.synchronizedOutput = on;
}

void Terminal::resetTabStops()
{
    for (std::size_t x = 0; x < m_tabStops.size(); ++x) {
        m_tabStops[x] = (x % 8) == 0;
    }
}

void Terminal::fullReset()
{
    m_host.terminalProtocol(0, {});
    m_extraCursors.clear();
    m_extraCursorColor = m_extraCursorTextColor = {};
    endITerm2Multipart();
    m_explicitCommand.reset();
    m_promptClicks = PromptClicks::Keys;
    m_promptSpecialKey = false;
    m_secondaryPrompt = {};
    m_continuation = false;
    m_sixelPaletteReady = false;
    // The context stack (OSC 3008) belongs to the processes, not the terminal
    // state: the uapi spec keeps it through resets.
    if (m_modes.altScreen) {
        setAltScreen(false, false, false);
    }
    const bool wide = m_modes.columns132;
    if (wide && cols() != 80 && m_host.requestResize(80, rows())) {
        resize(80, rows(), m_cellWidth, m_cellHeight);
    }
    m_modes = Modes{};
    m_modes.cursorBlink = m_options.cursorBlink;
    // DECRQM 3 reports the width the page has, as after DECCOLM: the host
    // may refuse to go back to 80 columns.
    m_modes.columns132 = wide && cols() == 132;
    m_conformance = 5;
    m_savedDecModes.clear();
    m_savedQuietModes.clear();
    m_haveSavedQuietModes = false;
    // A command still running stays so: the shell owns the OSC 133 cycle, and
    // its D (or next A) finishes the command after a reset in the middle.
    m_inputStart = m_outputEnd = {};
    if (!m_commandRunning) {
        m_outputStart = {};
    }
    m_semanticRegions.clear();
    m_semanticRegionsLastRow = 0;
    m_promptRegionId = m_outputRegionId = 0;
    // The shell's next prompt is a new one, and until it comes there is no
    // shell to tell of. A command that ran before the reset still ends with
    // its D, which gives its code.
    m_shellMarked = false;
    m_endSincePrompt = false;
    m_lastExitCode.reset();
    // The screen and its history are erased: the ids of the rows that come
    // name new text.
    ++m_rowRenewals;
    m_hasSelectionFg = m_hasSelectionBg = false;
    m_reportedDark = -1;
    clearColorStack();
    m_protocolColors = {};
    m_vt52Address = 0;
    m_protection = Protection::Off;
    m_attributeChangeExtent = 0;
    m_kittyStack[0].clear();
    m_kittyStack[1].clear();
    m_pointerStacks[0].clear();
    m_pointerStacks[1].clear();
    syncPointerShape();
    m_notifications.reset();
    m_clipboard.reset();
    if (!m_programStatus.records().empty()) {
        m_programStatus.reset();
        m_host.programStatusChanged();
    } else {
        m_programStatus.reset();
    }
    m_graphics[0].clear();
    m_graphics[1].clear();
    m_cursorShape = m_options.cursorShape;
    m_margins = Region{0, rows() - 1, 0, cols() - 1};
    resetTabStops();
    std::fill(std::begin(m_charsets), std::end(m_charsets), Charset::Ascii);
    m_gl = 0;
    m_singleShift = 0;
    m_palette = buildPalette(m_options.basePalette);
    m_defaultFg = m_options.defaultForeground;
    m_defaultBg = m_options.defaultBackground;
    m_hasCursorColor = false;
    m_titleStack.clear();
    m_semanticZone = SemanticZone::Output;
    m_shellRedrawsPrompt = true;
    m_promptRedrawPending = false;
    for (Screen* scr : {m_primary.get(), m_alternate.get()}) {
        scr->setPen(Style{});
        for (int y = 0; y < scr->rows(); ++y) {
            scr->eraseRow(scr->row(y), StyleTable::DefaultId);
        }
        scr->clearHistory();
        scr->cursor.x = scr->cursor.y = 0;
        scr->cursor.pendingWrap = false;
        scr->styles().release(scr->savedCursor.penId);
        scr->savedCursor.penId = StyleTable::DefaultId;
        scr->hasSavedCursor = false;
    }
    m_lastPrinted = 0;
    m_lastX = -1;
}

void Terminal::decaln()
{
    Screen& scr = *m_active;
    m_margins = Region{0, rows() - 1, 0, cols() - 1};
    for (int y = 0; y < rows(); ++y) {
        Row& row = scr.row(y);
        for (int x = 0; x < cols(); ++x) {
            scr.writeCell(row, x, U'E', StyleTable::DefaultId, 1);
        }
        row.wrapped = false;
        row.lineSize = LineSize::Single;
    }
    setCursor(0, 0);
}

// --- ESC -------------------------------------------------------------------

void Terminal::escDispatch(const Intermediates& inter, std::uint8_t final)
{
    m_lastX = -1;
    if (m_modes.vt52) {
        if (inter.count == 0) {
            vt52Dispatch(final);
        }
        return;
    }
    if (inter.count == 1) {
        const char i = inter.bytes[0];
        if (i == '(' || i == ')' || i == '*' || i == '+') {
            // 94-character sets into G0-G3.
            const int slot = i == '(' ? 0 : i == ')' ? 1 : i == '*' ? 2 : 3;
            m_charsets[slot] = final == '0' ? Charset::DecSpecialGraphics
                : final == 'A'              ? Charset::British
                                            : Charset::Ascii;
        } else if (i == '-' || i == '.' || i == '/') {
            // 96-character sets into G1-G3; ISO Latin-1 is the one there is.
            const int slot = i == '-' ? 1 : i == '.' ? 2 : 3;
            if (final == 'A') {
                m_charsets[slot] = Charset::Latin1Supplemental;
            }
        } else if (i == '#' && final == '8') {
            decaln();
        } else if (i == '#' && final >= '3' && final <= '6') {
            setLineSize(final == '3'       ? LineSize::DoubleTop
                            : final == '4' ? LineSize::DoubleBottom
                            : final == '6' ? LineSize::DoubleWidth
                                           : LineSize::Single);
        }
        return;
    }
    if (inter.count != 0) {
        return;
    }
    switch (final) {
    case '6':
        backIndex();
        break;
    case '7':
        saveCursor();
        break;
    case '8':
        restoreCursor();
        break;
    case '9':
        forwardIndex();
        break;
    case 'Z': // DECID
        reportDeviceAttributes();
        break;
    case 'V': // SPA: start of ISO-protected area
        setProtection(true, true);
        break;
    case 'W': // EPA
        setProtection(false, true);
        break;
    case 'D':
        index();
        break;
    case 'E':
        index();
        carriageReturn();
        break;
    case 'H':
        m_tabStops[std::size_t(cursor().x)] = true;
        break;
    case 'M':
        reverseIndex();
        break;
    case 'c':
        fullReset();
        break;
    case '=':
        m_modes.keypadApp = true;
        break;
    case '>':
        m_modes.keypadApp = false;
        break;
    case 'N': // SS2
        m_singleShift = 2;
        break;
    case 'O': // SS3
        m_singleShift = 3;
        break;
    case 'n':
        m_gl = 2;
        break;
    case 'o':
        m_gl = 3;
        break;
    default:
        break;
    }
}

// --- CSI -------------------------------------------------------------------

void Terminal::csiDispatch(const Params& p, const Intermediates& inter, std::uint8_t final)
{
    m_lastX = -1;
    if (m_modes.vt52) {
        return; // a VT52 has no CSI, OSC, DCS or APC: only ESC < leaves the mode
    }
    const bool priv = inter.marker == '?';

    if (inter.marker == 0 && inter.count == 0) {
        switch (final) {
        case '@':
            insertChars(p.atOr(0, 1));
            return;
        case 'A':
        case 'k': // VPB
            moveCursorRelative(0, -p.atOr(0, 1));
            return;
        case 'B':
        case 'e':
            moveCursorRelative(0, p.atOr(0, 1));
            return;
        case 'C':
        case 'a':
            moveCursorRelative(p.atOr(0, 1), 0);
            return;
        case 'D':
            if (m_modes.autowrap && (m_modes.reverseWrap || m_modes.reverseWrapExtended)) {
                // With reverse wrap, CUB steps back like that many backspaces.
                for (int n = p.atOr(0, 1); n > 0; --n) {
                    backspace();
                }
            } else {
                moveCursorRelative(-p.atOr(0, 1), 0);
            }
            return;
        case 'j': // HPB: a plain move, also with reverse wrap
            moveCursorRelative(-p.atOr(0, 1), 0);
            return;
        case 'E':
            moveCursorRelative(0, p.atOr(0, 1));
            carriageReturn();
            return;
        case 'F':
            moveCursorRelative(0, -p.atOr(0, 1));
            carriageReturn();
            return;
        case 'G':
        case '`': {
            const int col = p.atOr(0, 1) - 1;
            Cursor& cur = cursor();
            const int left = m_modes.originMode ? m_margins.left : 0;
            const int right = m_modes.originMode ? m_margins.right : cols() - 1;
            cur.x = std::clamp(left + col, left, right);
            cur.pendingWrap = false;
            clampToLine();
            return;
        }
        case 'H':
        case 'f':
            setCursor(p.atOr(0, 1) - 1, p.atOr(1, 1) - 1);
            return;
        case 'I':
            horizontalTab(p.atOr(0, 1));
            return;
        case 'J':
            eraseDisplay(p.at(0));
            return;
        case 'K':
            eraseLine(p.at(0));
            return;
        case 'L':
            insertLines(p.atOr(0, 1));
            return;
        case 'M':
            deleteLines(p.atOr(0, 1));
            return;
        case 'P':
            deleteChars(p.atOr(0, 1));
            return;
        case 'S':
            scrollUp(p.atOr(0, 1));
            return;
        case 'T':
            scrollDown(p.atOr(0, 1));
            return;
        case 'X':
            eraseChars(p.atOr(0, 1));
            return;
        case 'Z':
            backTab(p.atOr(0, 1));
            return;
        case 'b':
            repeatLast(p.atOr(0, 1));
            return;
        case 'c':
            if (p.at(0) == 0) {
                reportDeviceAttributes();
            }
            return;
        case 'd': {
            const int row = p.atOr(0, 1) - 1;
            Cursor& cur = cursor();
            const int top = m_modes.originMode ? m_margins.top : 0;
            const int bottom = m_modes.originMode ? m_margins.bottom : rows() - 1;
            cur.y = std::clamp(top + row, top, bottom);
            cur.pendingWrap = false;
            clampToLine();
            return;
        }
        case 'g':
            if (p.at(0) == 0) {
                m_tabStops[std::size_t(cursor().x)] = false;
            } else if (p.at(0) == 3) {
                std::fill(m_tabStops.begin(), m_tabStops.end(), false);
            }
            return;
        case 'h':
            setMode(p, false, true);
            return;
        case 'l':
            setMode(p, false, false);
            return;
        case 'm':
            selectGraphicRendition(p);
            return;
        case 'n':
            deviceStatusReport(p, false);
            return;
        case 'r':
            setTopBottomMargins(p.at(0), p.at(1));
            return;
        case 's':
            if (m_modes.leftRightMargins && m_conformance >= 4) {
                setLeftRightMargins(p.at(0), p.at(1));
            } else {
                saveCursor();
            }
            return;
        case 't':
            windowOp(p);
            return;
        case 'x': // DECREQTPARM: no parity, 8 bits, 38400 baud, clock 1
            if (p.at(0) <= 1) {
                char buf[32];
                const int n = std::snprintf(buf, sizeof buf, "\x1b[%d;1;1;128;128;1;0x", p.at(0) + 2);
                reply(std::string_view(buf, std::size_t(n)));
            }
            return;
        case 'u':
            restoreCursor();
            return;
        default:
            return;
        }
    }

    if (inter.marker == '=' && inter.count == 0 && final == 'c' && p.at(0) == 0) {
        reply("\x1bP!|00000000\x1b\\"); // DA3: unit ID
        return;
    }

    if (final == 'u' && inter.count == 0
        && (inter.marker == '?' || inter.marker == '>' || inter.marker == '<' || inter.marker == '=')) {
        kittyKeyboard(p, inter.marker);
        return;
    }

    if (priv && inter.count == 0) {
        switch (final) {
        case 'h':
            setMode(p, true, true);
            return;
        case 'l':
            setMode(p, true, false);
            return;
        case 'n':
            deviceStatusReport(p, true);
            return;
        case 's':
            saveDecModes(p);
            return;
        case 'S': { // XTSMGRAPHICS: Pi (1 colours, 2 sixel geometry) ; Pa (1 read, 2 reset, 3 set, 4 max)
            char buf[48];
            int n = 0;
            // Both values are fixed: a reset gives the current value, a set
            // fails (status 3), and an unknown Pa is status 2.
            const int item = p.at(0);
            const int action = p.at(1, 1);
            if ((item == 1 || item == 2) && action == 3) {
                n = std::snprintf(buf, sizeof buf, "\x1b[?%d;3S", item);
            } else if ((item == 1 || item == 2) && action > 4) {
                n = std::snprintf(buf, sizeof buf, "\x1b[?%d;2S", item);
            } else if (item == 1) {
                n = std::snprintf(buf, sizeof buf, "\x1b[?1;0;1024S");
            } else if (item == 2 && action == 4) {
                // The largest square decodeSixel takes; a side may be longer
                // when the other is shorter.
                const int side = int(std::min<double>(SixelMaxSide, std::floor(std::sqrt(double(SixelMaxPixels)))));
                n = std::snprintf(buf, sizeof buf, "\x1b[?2;0;%d;%dS", side, side);
            } else if (item == 2) {
                // The page in pixels, within what decodeSixel accepts, so a
                // full-size image is not refused.
                long long width = std::clamp(1LL * cols() * m_cellWidth, 1LL, 1LL * SixelMaxSide);
                long long height = std::clamp(1LL * rows() * m_cellHeight, 1LL, 1LL * SixelMaxSide);
                if (std::uint64_t(width) * std::uint64_t(height) > SixelMaxPixels) {
                    // Down to the area limit at the same aspect ratio.
                    const double scale = std::sqrt(double(SixelMaxPixels) / (double(width) * double(height)));
                    width = std::max(1LL, std::llround(double(width) * scale));
                    height = std::max(1LL, std::llround(double(height) * scale));
                    while (std::uint64_t(width) * std::uint64_t(height) > SixelMaxPixels) {
                        --(width >= height ? width : height);
                    }
                }
                n = std::snprintf(buf, sizeof buf, "\x1b[?2;0;%lld;%lldS", width, height);
            } else {
                n = std::snprintf(buf, sizeof buf, "\x1b[?%d;1;0S", int(p.at(0))); // ReGIS: not supported
            }
            reply(std::string_view(buf, std::size_t(n)));
            return;
        }
        case 'm': { // XTQMODKEYS
            const int resource = p.at(0);
            const int value = resource == 4 ? m_modes.modifyOtherKeys : resource == 0 ? 0 : 2;
            if (resource <= 2 || resource == 4) {
                char buf[32];
                const int n = std::snprintf(buf, sizeof buf, "\x1b[>%d;%dm", resource, value);
                reply(std::string_view(buf, std::size_t(n)));
            }
            return;
        }
        case 'r':
            restoreDecModes(p);
            return;
        case 'J':
            eraseDisplay(p.at(0), true);
            return;
        case 'K':
            eraseLine(p.at(0), true);
            return;
        case 'W': // DECST8C
            if (p.at(0) == 5) {
                resetTabStops();
            }
            return;
        default:
            return;
        }
    }

    if (inter.count == 1 && inter.marker == 0) {
        const char i = inter.bytes[0];
        if (i == '"' && final == 'q') { // DECSCA
            setProtection(p.at(0) == 1, false);
            return;
        }
        if (i == '$') {
            switch (final) {
            case 'v':
                copyRect(p);
                return;
            case 'r':
                changeRectAttributes(p, false);
                return;
            case 't':
                changeRectAttributes(p, true);
                return;
            case 'x':
                fillRect(p);
                return;
            case 'z':
                eraseRect(p, false);
                return;
            case '{':
                eraseRect(p, true);
                return;
            default:
                break;
            }
        }
        if (i == '#' && (final == 'P' || final == 'Q' || final == 'R')) {
            if (final == 'P') { // XTPUSHCOLORS: push, or store in slot 1-10
                pushColors(p.at(0));
            } else if (final == 'Q') { // XTPOPCOLORS: pop, or restore slot 1-10
                popColors(p.at(0));
            } else { // XTREPORTCOLORS: current level and how many are stored
                const auto stored = std::count_if(m_colorSlots.begin(), m_colorSlots.end(), [](const auto& slot) {
                    return slot.has_value();
                });
                char buf[32];
                const int n = std::snprintf(buf, sizeof buf, "\x1b[%zu;%zu#Q", m_colorLevel, std::size_t(stored));
                reply(std::string_view(buf, std::size_t(n)));
            }
            return;
        }
        if (i == '$' && final == 'w') { // DECRQPSR: cursor information or tab stops
            reportPresentationState(p.at(0));
            return;
        }
        if (i == '"' && final == 'v') { // DECRQDE: the displayed extent of the page
            char buf[48];
            const int n = std::snprintf(buf, sizeof buf, "\x1b[%d;%d;1;1;1\"w", rows(), cols());
            reply(std::string_view(buf, std::size_t(n)));
            return;
        }
        if (i == '&' && final == 'u') { // DECRQUPSS: the user-preferred supplemental set is ISO Latin-1
            reply("\x1bP1!uA\x1b\\");
            return;
        }
        if (i == '$' && final == '|') { // DECSCPP: 80 or 132 columns per page
            const int width = p.at(0) == 132 ? 132 : 80;
            if (width != cols() && m_host.requestResize(width, rows())) {
                resize(width, rows(), m_cellWidth, m_cellHeight);
            }
            return;
        }
        if (i == '*' && final == '|') { // DECSNLS: lines per screen
            const int lines = p.at(0);
            if (lines >= 1 && lines != rows() && m_host.requestResize(cols(), lines)) {
                resize(cols(), lines, m_cellWidth, m_cellHeight);
            }
            return;
        }
        if (i == '*' && final == 'x') { // DECSACE
            m_attributeChangeExtent = p.at(0) == 2 ? 2 : 0;
            return;
        }
    }

    if (inter.marker == '>' && inter.count == 0 && (final == 'm' || final == 'n')) {
        // XTMODKEYS (CSI > 4 ; Pv m) and its reset (CSI > 4 n); only
        // modifyOtherKeys is settable, cursor and function keys always carry
        // their modifiers.
        // With no parameters every resource returns to its initial value.
        if (p.count == 0 || p.at(0) == 4) {
            m_modes.modifyOtherKeys = final == 'm' && p.count != 0 ? std::uint8_t(std::min<int>(p.at(1), 2)) : 0;
        }
        return;
    }
    if (inter.marker == '>' && inter.count == 0) {
        if (final == 'c' && p.at(0) == 0) {
            reply("\x1b[>1;10;0c");
        } else if (final == 'q' && p.at(0) == 0) {
            std::string r = "\x1bP>|afterglow ";
            r += Version;
            r += "\x1b\\";
            reply(r);
        }
        return;
    }

    if (inter.is('>', ' ') && final == 'q') {
        setExtraCursors(p);
        return;
    }
    if (inter.count == 1 && inter.bytes[0] == ' ' && inter.marker == 0 && final == 'q') {
        setCursorStyle(p.at(0));
        return;
    }

    if (inter.count == 1 && inter.bytes[0] == '$' && final == 'p') {
        if (m_conformance >= 3) { // DECRQM came with the VT300s
            reportMode(p, priv);
        }
        return;
    }

    if (inter.count == 1 && inter.bytes[0] == '"' && inter.marker == 0 && final == 'p') {
        // DECSCL: conformance level 61-65; a soft reset comes with it.
        const int level = p.atOr(0, 65);
        if (level >= 61 && level <= 65) {
            softReset();
            m_conformance = level - 60;
        }
        return;
    }

    if (inter.count == 1 && inter.bytes[0] == '\'' && inter.marker == 0 && (final == '}' || final == '~')) {
        if (final == '}') {
            insertColumns(p.atOr(0, 1));
        } else {
            deleteColumns(p.atOr(0, 1));
        }
        return;
    }

    if (inter.count == 1 && inter.bytes[0] == '*' && inter.marker == 0 && final == 'y') {
        reportRectChecksum(p);
        return;
    }

    if (inter.count == 1 && inter.bytes[0] == '!' && inter.marker == 0 && final == 'p') {
        softReset();
        return;
    }

    if (inter.count == 1 && inter.bytes[0] == '+' && inter.marker == 0 && final == 'T') {
        unscroll(p.atOr(0, 1));
        return;
    }
}

void Terminal::unscroll(int n)
{
    n = std::clamp(n, 1, rows());
    // kitty's unscroll (CSI n + T): SD that fills the new rows from the
    // scrollback. The history adjoins the region only on the main screen,
    // with the region at the top. Afterglow fills a region of the whole
    // screen, where the rows that stay keep their ids; any other region
    // gets blank rows, as SD gives.
    const bool whole =
        m_margins.top == 0 && m_margins.bottom == rows() - 1 && m_margins.left == 0 && m_margins.right == cols() - 1;
    if (m_modes.altScreen || !whole || m_primary->historySize() == 0) {
        scrollDown(n);
        return;
    }
    Screen& scr = *m_primary;
    const int back = int(std::min<std::size_t>(std::size_t(n), scr.historySize()));
    // The last rows of the screen go: anything on them goes as with a
    // scroll that moves them out of a region of their own.
    const std::uint64_t end = scr.rowsDropped() + scr.historySize() + std::uint64_t(rows());
    RegionScroll gone;
    gone.top = end - std::uint64_t(back);
    gone.bottom = end - 1;
    gone.left = 0;
    gone.right = cols() - 1;
    gone.delta = back;
    moveAnchors(gone, true);
    scr.unscroll(back);
    // The ids of the rows that went name the rows that come next.
    ++m_rowRenewals;
    // Rows the history did not have come in blank above the others.
    if (n > back) {
        scrollDown(n - back);
    }
}

void Terminal::vt52Dispatch(std::uint8_t final)
{
    Cursor& cur = cursor();
    switch (final) {
    case 'A':
        cur.y = std::max(cur.y - 1, 0);
        cur.pendingWrap = false;
        clampToLine(); // the new row may be double width
        break;
    case 'B':
        cur.y = std::min(cur.y + 1, rows() - 1);
        cur.pendingWrap = false;
        clampToLine();
        break;
    case 'C':
        cur.x = std::min(cur.x + 1, cols() - 1);
        cur.pendingWrap = false;
        clampToLine();
        break;
    case 'D':
        cur.x = std::max(cur.x - 1, 0);
        cur.pendingWrap = false;
        break;
    case 'F': // graphics character set
        m_charsets[m_gl] = Charset::DecSpecialGraphics;
        break;
    case 'G':
        m_charsets[m_gl] = Charset::Ascii;
        break;
    case 'H':
        setCursor(0, 0);
        break;
    case 'I':
        reverseIndex();
        break;
    case 'J':
        eraseDisplay(0);
        break;
    case 'K':
        eraseLine(0);
        break;
    case 'Y':
        m_vt52Address = 2;
        break;
    case 'Z':
        reply("\x1b/Z");
        break;
    case '=':
        m_modes.keypadApp = true;
        break;
    case '>':
        m_modes.keypadApp = false;
        break;
    case '<': // back to ANSI mode
        m_modes.vt52 = false;
        m_vt52Address = 0;
        break;
    default:
        break;
    }
}

void Terminal::reportPresentationState(int which)
{
    const Cursor& cur = cursor();
    std::string r;
    if (which == 1) {
        // DECCIR: DCS 1 $ u Pr;Pc;Pp;Srend;Satt;Sflag;Pgl;Pgr;Scss;Sdesig ST
        const Style& pen = cur.pen;
        const char rend = char(0x40 | (pen.has(Attr::Bold) ? 1 : 0) | (pen.underline != UnderlineStyle::None ? 2 : 0)
                               | (pen.has(Attr::Blink) ? 4 : 0) | (pen.has(Attr::Inverse) ? 8 : 0));
        const char att = char(0x40 | (pen.has(Attr::Protected) && m_protection == Protection::Dec ? 1 : 0));
        const char flag = char(0x40 | (m_modes.originMode ? 1 : 0) | (m_singleShift == 2 ? 2 : 0)
                               | (m_singleShift == 3 ? 4 : 0) | (cur.pendingWrap ? 8 : 0));
        int sizes = 0;
        std::string designators;
        for (int g = 0; g < 4; ++g) {
            switch (m_charsets[g]) {
            case Charset::DecSpecialGraphics:
                designators += '0';
                break;
            case Charset::British:
                designators += 'A';
                break;
            case Charset::Latin1Supplemental:
                designators += 'A';
                sizes |= 1 << g; // a 96-character set
                break;
            case Charset::Ascii:
                designators += 'B';
                break;
            }
        }
        r = "\x1bP1$u" + std::to_string(cur.y + 1) + ';' + std::to_string(cur.x + 1) + ";1;" + rend + ';' + att + ';'
            + flag + ';' + std::to_string(m_gl) + ";2;" + char(0x40 | sizes) + ';' + designators + "\x1b\\";
    } else if (which == 2) {
        // DECTABSR: DCS 2 $ u Pt/Pt/... ST, 1-based columns.
        r = "\x1bP2$u";
        bool first = true;
        for (std::size_t x = 0; x < m_tabStops.size(); ++x) {
            if (m_tabStops[x]) {
                if (!first) {
                    r += '/';
                }
                r += std::to_string(x + 1);
                first = false;
            }
        }
        r += "\x1b\\";
    } else {
        return;
    }
    reply(r);
}

void Terminal::sixel(const Params& p, std::string_view data)
{
    // DCS P1 ; P2 ; P3 q <sixel data> ST. P2 = 1 keeps unpainted pixels clear.
    SixelPalette fresh;
    SixelPalette* palette = &fresh;
    if (m_modes.sixelPrivateColors) {
        fresh = defaultSixelPalette();
    } else {
        if (!m_sixelPaletteReady) {
            m_sixelPalette = defaultSixelPalette();
            m_sixelPaletteReady = true;
        }
        palette = &m_sixelPalette;
    }
    ImageFrame frame;
    const std::uint32_t background =
        (std::uint32_t(m_defaultBg.r) << 16) | (std::uint32_t(m_defaultBg.g) << 8) | m_defaultBg.b;
    if (!decodeSixel(data, p.at(1), background, *palette, frame) || m_cellWidth <= 0 || m_cellHeight <= 0) {
        return;
    }
    Cursor& cur = cursor();
    GraphicsStore& store = m_graphics[m_modes.altScreen ? 1 : 0];
    const int cellsWide = int((frame.width + std::uint32_t(m_cellWidth) - 1) / std::uint32_t(m_cellWidth));
    const int cellsHigh = int((frame.height + std::uint32_t(m_cellHeight) - 1) / std::uint32_t(m_cellHeight));
    if (m_modes.sixelDisplay) {
        // DECSDM: at the top left of the page; nothing scrolls, the cursor stays.
        store.addSixel(std::move(frame), *m_active, 0, 0, m_cellWidth, m_cellHeight);
        return;
    }
    const int col = cur.x;
    store.addSixel(std::move(frame), *m_active, cur.y, col, m_cellWidth, m_cellHeight);
    // As foot: down to the last row the image touches (scrolling as needed,
    // bounded), at its left column or right of it with mode 8452.
    const int feeds = std::min(cellsHigh - 1, rows() * 2);
    for (int i = 0; i < feeds; ++i) {
        index();
    }
    cur.pendingWrap = false;
    cur.x = m_modes.sixelCursorRight ? std::min(col + cellsWide, cols() - 1) : col;
    clampToLine();
}

void Terminal::softReset()
{
    m_extraCursors.clear();
    // DECSTR, plus what xterm also resets: reverse wrap and DECLRMM.
    m_modes.insert = false;
    m_modes.originMode = false;
    m_modes.autowrap = true;
    m_modes.cursorVisible = true;
    m_modes.cursorKeysApp = false;
    m_modes.keypadApp = false;
    m_modes.reverseWrap = false;
    m_modes.reverseWrapExtended = false;
    m_modes.leftRightMargins = false;
    m_margins = Region{0, rows() - 1, 0, cols() - 1};
    std::fill(std::begin(m_charsets), std::end(m_charsets), Charset::Ascii);
    m_gl = 0;
    m_singleShift = 0;
    m_active->setPen(Style{}); // DECSCA protection off too
    m_protection = Protection::Off;
    m_active->styles().release(m_active->savedCursor.penId);
    m_active->savedCursor.penId = StyleTable::DefaultId;
    m_active->hasSavedCursor = false;
    // kitty resets the keyboard flags of both screens on a soft reset too.
    m_kittyStack[0].clear();
    m_kittyStack[1].clear();
    syncKittyFlags();
}

void Terminal::setColumnMode(bool wide)
{
    // DECCOLM: 132 or 80 columns when allowed (mode 40). The page is cleared
    // (unless DECNCSM at level 5), margins reset and the cursor homed.
    if (!m_modes.allow132) {
        return;
    }
    const int width = wide ? 132 : 80;
    if (width != cols() && m_host.requestResize(width, rows())) {
        resize(width, rows(), m_cellWidth, m_cellHeight);
    }
    // DECRQM reports the width the page has: the host may refuse the resize.
    m_modes.columns132 = cols() == 132;
    m_margins = Region{0, rows() - 1, 0, cols() - 1};
    m_modes.leftRightMargins = false;
    if (!(m_modes.noClearOnColumnChange && m_conformance >= 5)) {
        // A clear like ED 2: images and extra cursors go with the text.
        for (int y = 0; y < rows(); ++y) {
            m_active->eraseRow(m_active->row(y), StyleTable::DefaultId);
        }
        m_graphics[m_modes.altScreen ? 1 : 0].clearPlacements(*m_active, m_cellWidth, m_cellHeight);
        m_extraCursors.clear();
        outputScreenErased();
    }
    setCursor(0, 0);
}

namespace {

// kitty's XTSAVE and XTRESTORE without modes take "all side-effect free
// modes": the list of kitty's copy_specific_modes(), by number. Every mouse
// tracking mode and format, as kitty saves its tracking mode and protocol.
constexpr int QuietDecModes[] = {1,    5,    7,    8,    25,   9,    1000, 1002, 1003, 1005,
                                 1006, 1015, 1016, 1004, 2004, 2031, 2033, 2048, 5522};

} // namespace

void Terminal::saveDecModes(const Params& p)
{
    if (p.count == 0) {
        m_savedQuietModes.clear();
        for (const int mode : QuietDecModes) {
            const int state = decModeState(mode);
            if (state == 1 || state == 2)
                m_savedQuietModes.emplace_back(mode, state == 1);
        }
        m_savedInsert = m_modes.insert;
        m_savedNewline = m_modes.newline;
        m_haveSavedQuietModes = true;
        return;
    }
    for (int i = 0; i < p.count; ++i) {
        if (p.values[i] == 1048) {
            // An action, not a state (xterm): XTSAVE saves the cursor, and
            // XTRESTORE restores it through the reset, as DECRST 1048 does.
            saveCursor();
            m_savedDecModes[1048] = false;
            continue;
        }
        const int state = decModeState(p.values[i]);
        if (state == 1 || state == 2) {
            m_savedDecModes[p.values[i]] = state == 1;
        }
    }
}

void Terminal::restoreDecModes(const Params& p)
{
    // A set of the size (2048) and visibility (2033) reports answers at once.
    // A restore that leaves such a mode as it is changes nothing to report.
    const auto restore = [this](int mode, bool on) {
        if ((mode == 2033 || mode == 2048) && decModeState(mode) == (on ? 1 : 2))
            return;
        setDecMode(mode, on);
    };
    if (p.count == 0) {
        if (!m_haveSavedQuietModes)
            return;
        // The resets first: a mouse mode or format that is set after them
        // stays, though one reset of the same kind would turn it off.
        for (const bool on : {false, true}) {
            for (const auto& [mode, saved] : m_savedQuietModes) {
                if (saved == on)
                    restore(mode, on);
            }
        }
        m_modes.insert = m_savedInsert;
        m_modes.newline = m_savedNewline;
        return;
    }
    for (int i = 0; i < p.count; ++i) {
        if (auto it = m_savedDecModes.find(p.values[i]); it != m_savedDecModes.end()) {
            restore(it->first, it->second);
        }
    }
}

void Terminal::kittyKeyboard(const Params& p, char marker)
{
    std::vector<std::uint8_t>& stack = m_kittyStack[m_modes.altScreen ? 1 : 0];
    constexpr std::size_t MaxDepth = 64;
    switch (marker) {
    case '?': {
        char buf[16];
        const int n = std::snprintf(buf, sizeof buf, "\x1b[?%du", int(m_modes.kittyKeyboard));
        reply(std::string_view(buf, std::size_t(n)));
        return;
    }
    case '>':
        if (stack.size() >= MaxDepth) {
            stack.erase(stack.begin()); // the oldest entry falls off
        }
        stack.push_back(std::uint8_t(p.at(0) & KittyFlag::All));
        break;
    case '<': {
        const std::size_t n = std::min<std::size_t>(p.atOr(0, 1), stack.size());
        stack.resize(stack.size() - n);
        break;
    }
    case '=': {
        const auto flags = std::uint8_t(p.at(0) & KittyFlag::All);
        if (stack.empty()) {
            stack.push_back(0);
        }
        switch (p.atOr(1, 1)) {
        case 1:
            stack.back() = flags;
            break;
        case 2:
            stack.back() |= flags;
            break;
        case 3:
            stack.back() &= std::uint8_t(~flags);
            break;
        default:
            break;
        }
        break;
    }
    default:
        return;
    }
    syncKittyFlags();
}

void Terminal::syncKittyFlags()
{
    const std::vector<std::uint8_t>& stack = m_kittyStack[m_modes.altScreen ? 1 : 0];
    m_modes.kittyKeyboard = stack.empty() ? 0 : stack.back();
}

void Terminal::setCursorStyle(int ps)
{
    switch (ps) {
    case 0: // the user's configured cursor
        m_cursorShape = m_options.cursorShape;
        m_modes.cursorBlink = m_options.cursorBlink;
        break;
    case 1:
        m_cursorShape = CursorShape::Block;
        m_modes.cursorBlink = true;
        break;
    case 2:
        m_cursorShape = CursorShape::Block;
        m_modes.cursorBlink = false;
        break;
    case 3:
        m_cursorShape = CursorShape::Underline;
        m_modes.cursorBlink = true;
        break;
    case 4:
        m_cursorShape = CursorShape::Underline;
        m_modes.cursorBlink = false;
        break;
    case 5:
        m_cursorShape = CursorShape::Bar;
        m_modes.cursorBlink = true;
        break;
    case 6:
        m_cursorShape = CursorShape::Bar;
        m_modes.cursorBlink = false;
        break;
    default:
        break;
    }
}

// --- SGR -------------------------------------------------------------------

void Terminal::selectGraphicRendition(const Params& p)
{
    // The pen changes in place, and its id waits for the next cell: a copy
    // of the style, written a field at a time and read back whole, stalled
    // the store forwarding of the processor on every SGR.
    Style& pen = m_active->editPen();
    // A hyperlink is not a graphic rendition: SGR resets leave it in place,
    // and the protection too.
    const std::uint32_t link = pen.link;
    const std::uint16_t protection = pen.attrs & Attr::Protected;
    if (p.count == 0) {
        pen = Style{};
    }
    applySgr(pen, p, 0);
    pen.link = link;
    pen.attrs = std::uint16_t((pen.attrs & ~Attr::Protected) | protection);
    if (pen == Style{}) {
        // A reset needs no lookup, and the style that it ends goes now.
        m_active->setPen(pen);
    }
}

// --- modes -----------------------------------------------------------------

void Terminal::setMode(const Params& p, bool priv, bool on)
{
    for (int i = 0; i < p.count; ++i) {
        const int mode = p.values[i];
        if (priv) {
            setDecMode(mode, on);
        } else if (mode == 4) {
            m_modes.insert = on;
        } else if (mode == 20) {
            m_modes.newline = on;
        }
    }
}

void Terminal::setMouseFormat(MouseFormat format, bool on)
{
    // The coordinate formats exclude each other, and a reset turns off only
    // its own (xterm): ?1015l after ?1006h leaves SGR on.
    if (on) {
        m_modes.mouseFormat = format;
    } else if (m_modes.mouseFormat == format) {
        m_modes.mouseFormat = MouseFormat::X10;
    }
}

void Terminal::setDecMode(int mode, bool on)
{
    switch (mode) {
    case 1:
        m_modes.cursorKeysApp = on;
        break;
    case 2: // DECANM: reset enters VT52 mode; ESC < leaves it
        if (!on) {
            m_modes.vt52 = true;
            m_charsets[0] = m_charsets[1] = Charset::Ascii;
            m_gl = 0;
        }
        break;
    case 3:
        setColumnMode(on);
        break;
    case 4:
        m_modes.smoothScroll = on;
        break;
    case 5:
        m_modes.reverseVideo = on;
        break;
    case 18:
        m_modes.printFormFeed = on;
        break;
    case 19:
        m_modes.printExtent = on;
        break;
    case 40:
        m_modes.allow132 = on;
        break;
    case 41:
        m_modes.moreFix = on;
        break;
    case 67:
        m_modes.backarrowSendsBs = on;
        break;
    case 95:
        m_modes.noClearOnColumnChange = on;
        break;
    case 6:
        m_modes.originMode = on;
        setCursor(0, 0);
        break;
    case 7:
        m_modes.autowrap = on;
        break;
    case 9:
        m_modes.mouseTracking = on ? MouseTracking::X10 : MouseTracking::None;
        break;
    case 12:
        m_modes.cursorBlink = on;
        break;
    case 25:
        m_modes.cursorVisible = on;
        break;
    case 45:
        m_modes.reverseWrap = on;
        break;
    case 47:
        setAltScreen(on, false, false);
        break;
    case 66: // DECNKM
        m_modes.keypadApp = on;
        break;
    case 69:
        m_modes.leftRightMargins = on;
        if (!on) {
            m_margins.left = 0;
            m_margins.right = cols() - 1;
        }
        break;
    case 1000:
        m_modes.mouseTracking = on ? MouseTracking::Normal : MouseTracking::None;
        break;
    case 1002:
        m_modes.mouseTracking = on ? MouseTracking::Button : MouseTracking::None;
        break;
    case 1003:
        m_modes.mouseTracking = on ? MouseTracking::Any : MouseTracking::None;
        break;
    case 1004:
        m_modes.focusEvents = on;
        break;
    case 1005:
        setMouseFormat(MouseFormat::Utf8, on);
        break;
    case 1006:
        setMouseFormat(MouseFormat::Sgr, on);
        break;
    case 1007:
        m_modes.altScroll = on;
        break;
    case 1015:
        setMouseFormat(MouseFormat::Urxvt, on);
        break;
    case 1016:
        setMouseFormat(MouseFormat::SgrPixels, on);
        break;
    case 1045:
        m_modes.reverseWrapExtended = on;
        break;
    case 1047:
        setAltScreen(on, false, !on);
        break;
    case 1048:
        if (on) {
            saveCursor();
        } else {
            restoreCursor();
        }
        break;
    case 1049:
        setAltScreen(on, true, true);
        break;
    case 2004:
        m_modes.bracketedPaste = on;
        break;
    case 2026:
        setSynchronizedOutput(on);
        break;
    case 5522:
        m_modes.pasteEvents = on;
        break;
    case 2031:
        m_modes.themeReports = on;
        if (on) {
            m_reportedDark = backgroundIsDark() ? 1 : 0; // later changes are reported
        }
        break;
    case 2033:
        m_modes.visibilityReports = on;
        if (on) {
            reportVisibility();
        }
        break;
    case 80:
        m_modes.sixelDisplay = on;
        break;
    case 1070:
        m_modes.sixelPrivateColors = on;
        break;
    case 8452:
        m_modes.sixelCursorRight = on;
        break;
    case 2048:
        m_modes.sizeReports = on;
        if (on) {
            reportSize();
        }
        break;
    case 2027:
        m_modes.graphemeClustering = on;
        break;
    default:
        break;
    }
}

int Terminal::decModeState(int mode) const
{
    auto b = [](bool v) {
        return v ? 1 : 2;
    };
    switch (mode) {
    case 1:
        return b(m_modes.cursorKeysApp);
    case 5:
        return b(m_modes.reverseVideo);
    case 6:
        return b(m_modes.originMode);
    case 7:
        return b(m_modes.autowrap);
    case 9:
        return b(m_modes.mouseTracking == MouseTracking::X10);
    case 12:
        return b(m_modes.cursorBlink);
    case 25:
        return b(m_modes.cursorVisible);
    case 45:
        return b(m_modes.reverseWrap);
    case 47:
    case 1047:
    case 1049:
        return b(m_modes.altScreen);
    case 66:
        return b(m_modes.keypadApp);
    case 69:
        return b(m_modes.leftRightMargins);
    case 1045:
        return b(m_modes.reverseWrapExtended);
    case 2:
        return b(!m_modes.vt52);
    case 3:
        return b(m_modes.columns132);
    case 4:
        return b(m_modes.smoothScroll);
    case 18:
        return b(m_modes.printFormFeed);
    case 19:
        return b(m_modes.printExtent);
    case 40:
        return b(m_modes.allow132);
    case 41:
        return b(m_modes.moreFix);
    case 67:
        return b(m_modes.backarrowSendsBs);
    case 95:
        return b(m_modes.noClearOnColumnChange);
    case 35: // DECHEBM: no Hebrew keyboard mapping
    case 42: // DECNRCM: no national replacement sets
    case 1048: // save/restore cursor: an action, not a state
        return 2;
    case 1036: // Alt always sends ESC
    case 1046: // switching to the alternate screen is always allowed
        return 3; // permanently set
    // Modes afterglow knows but does not have: hardware features of DEC
    // terminals and xterm's own window options.
    case 8: // DECARM: auto-repeat is the compositor's
    case 10: // DECEDM / xterm toolbar
    case 11: // DECLTM
    case 13: // DECSCFDM / xterm blink option
    case 14: // DECTEM / xterm XOR blink
    case 16: // DECEKEM
    case 30: // xterm scrollbar
    case 38: // DECTEK
    case 43: // DECGEPM
    case 44: // DECGPCM / xterm margin bell
    case 46: // DECGPBM / xterm logging
    case 53: // DEC131TM
    case 59: // DECKKDM
    case 61: // DECVCCM
    case 64: // DECPCCM
    case 68: // DECKBUM
    case 73: // DECXRLM
    case 81: // DECKPM
    case 1010: // scroll on output
    case 1011: // scroll on key
    case 1014: // fast scroll
    case 1034: // 8-bit input
    case 1035: // num lock modifiers
    case 1037: // Delete sends DEL
    case 1040: // keep selection
    case 1041: // select to clipboard
    case 1042: // bell urgency
    case 1043: // raise on bell
    case 2001: // readline mouse modes
    case 2002:
    case 2003:
    case 2005:
    case 2006:
        return 4; // permanently reset
    case 60: // DECHCCM
        return 4;
    case 1000:
        return b(m_modes.mouseTracking == MouseTracking::Normal);
    case 1002:
        return b(m_modes.mouseTracking == MouseTracking::Button);
    case 1003:
        return b(m_modes.mouseTracking == MouseTracking::Any);
    case 1004:
        return b(m_modes.focusEvents);
    case 1005:
        return b(m_modes.mouseFormat == MouseFormat::Utf8);
    case 1006:
        return b(m_modes.mouseFormat == MouseFormat::Sgr);
    case 1007:
        return b(m_modes.altScroll);
    case 1015:
        return b(m_modes.mouseFormat == MouseFormat::Urxvt);
    case 1016:
        return b(m_modes.mouseFormat == MouseFormat::SgrPixels);
    case 2004:
        return b(m_modes.bracketedPaste);
    case 2026:
        return b(m_modes.synchronizedOutput);
    case 5522:
        return b(m_modes.pasteEvents);
    case 2031:
        return b(m_modes.themeReports);
    case 2033:
        return b(m_modes.visibilityReports);
    case 2048:
        return b(m_modes.sizeReports);
    case 80:
        return b(m_modes.sixelDisplay);
    case 1070:
        return b(m_modes.sixelPrivateColors);
    case 8452:
        return b(m_modes.sixelCursorRight);
    case 2027:
        return b(m_modes.graphemeClustering);
    default:
        return 0;
    }
}

int Terminal::ansiModeState(int mode) const
{
    switch (mode) {
    case 4:
        return m_modes.insert ? 1 : 2;
    case 20:
        return m_modes.newline ? 1 : 2;
    case 2: // KAM: the keyboard is never locked
        return 2;
    case 12: // SRM set means no local echo, and there never is any
        return 3;
    case 1: // GATM
    case 5: // SRTM
    case 7: // VEM
    case 10: // HEM
    case 11: // PUM
    case 13: // FEAM
    case 14: // FETM
    case 15: // MATM
    case 16: // TTM
    case 17: // SATM
    case 18: // TSM
    case 19: // EBM
        return 4; // permanently reset
    default:
        return 0;
    }
}

void Terminal::reportMode(const Params& p, bool priv)
{
    const int mode = p.at(0);
    const int state = priv ? decModeState(mode) : ansiModeState(mode);
    char buf[48];
    const int n = std::snprintf(buf, sizeof buf, priv ? "\x1b[?%d;%d$y" : "\x1b[%d;%d$y", mode, state);
    reply(std::string_view(buf, std::size_t(n)));
}

void Terminal::reportRectChecksum(const Params& p)
{
    // DECRQCRA: CSI Pid ; Pp ; Pt ; Pl ; Pb ; Pr * y. Coordinates follow
    // origin mode. The checksum is the 16-bit sum of the characters, blanks
    // counting as spaces, as modern xterm reports it (test suites read the
    // screen one cell at a time through this). That also lets any program,
    // a remote one included, read what earlier programs left on the screen,
    // so it answers only when the host allows it.
    if (!m_options.allowScreenReadback) {
        return;
    }
    const bool origin = m_modes.originMode;
    const int top0 = origin ? m_margins.top : 0;
    const int left0 = origin ? m_margins.left : 0;
    const int bottomMax = origin ? m_margins.bottom : rows() - 1;
    const int rightMax = origin ? m_margins.right : cols() - 1;
    const int top = top0 + p.atOr(2, 1) - 1;
    const int left = left0 + p.atOr(3, 1) - 1;
    // Omitted edges are the page's; a page can be taller than 65535 rows.
    const int bottom = p.at(4) == 0 ? bottomMax : std::min(bottomMax, top0 + p.at(4) - 1);
    const int right = p.at(5) == 0 ? rightMax : std::min(rightMax, left0 + p.at(5) - 1);
    std::uint32_t sum = 0;
    for (int y = top; y <= bottom; ++y) {
        const Row& row = m_active->row(y);
        for (int x = left; x <= right; ++x) {
            const Cell& c = row.at(x);
            if (c.isTail()) {
                continue;
            }
            sum += c.codepoint() == 0 ? U' ' : c.codepoint();
        }
    }
    char buf[32];
    const int n = std::snprintf(buf, sizeof buf, "\x1bP%d!~%04X\x1b\\", int(p.at(0)), unsigned(sum & 0xFFFF));
    reply(std::string_view(buf, std::size_t(n)));
}

Terminal::Mark Terminal::cursorMark() const
{
    const Screen& scr = *m_primary;
    return Mark{scr.rowsDropped() + scr.historySize() + std::uint64_t(scr.cursor.y),
                scr.cursor.x + (scr.cursor.pendingWrap ? 1 : 0), true};
}

void Terminal::finishCommand(int exitCode)
{
    m_commandRunning = false;
    m_outputRegionId = 0;
    m_lastExitCode = exitCode >= 0 ? std::optional<int>(exitCode) : std::nullopt;
    m_host.commandFinished(exitCode);
}

namespace {

/// The SGR parameters that set @p style from the default, from "0". With
/// @p colons, extended colours take the colon form (ITU T.416), as DECRQSS
/// reports them in xterm; else the semicolon form, which more programs read.
std::string sgrParameters(const Style& style, bool colons)
{
    std::string out = "0";
    const auto add = [&out](std::string_view code) {
        out += ';';
        out += code;
    };
    if (style.has(Attr::Bold))
        add("1");
    if (style.has(Attr::Faint))
        add("2");
    if (style.has(Attr::Italic))
        add("3");
    switch (style.underline) {
    case UnderlineStyle::None:
        break;
    case UnderlineStyle::Single:
        add("4");
        break;
    case UnderlineStyle::Double:
        add("4:2");
        break;
    case UnderlineStyle::Curly:
        add("4:3");
        break;
    case UnderlineStyle::Dotted:
        add("4:4");
        break;
    case UnderlineStyle::Dashed:
        add("4:5");
        break;
    }
    if (style.has(Attr::Blink))
        add("5");
    if (style.has(Attr::Inverse))
        add("7");
    if (style.has(Attr::Invisible))
        add("8");
    if (style.has(Attr::Strikethrough))
        add("9");
    if (style.has(Attr::Overline))
        add("53");
    // The 16 colors in their short forms, as programs write them.
    const std::string sep(1, colons ? ':' : ';');
    const auto color = [&add, &sep, colons](const Color& c, int base, int extended) {
        switch (c.kind()) {
        case Color::Kind::Default:
            break;
        case Color::Kind::Palette:
            if (base && c.index() < 8)
                add(std::to_string(base + c.index()));
            else if (base && c.index() < 16)
                add(std::to_string(base + 60 + c.index() - 8));
            else
                add(std::to_string(extended) + sep + "5" + sep + std::to_string(c.index()));
            break;
        case Color::Kind::Rgb:
            add(std::to_string(extended) + sep + "2" + (colons ? "::" : ";") + std::to_string(c.r()) + sep
                + std::to_string(c.g()) + sep + std::to_string(c.b()));
            break;
        }
    };
    color(style.fg, 30, 38);
    color(style.bg, 40, 48);
    color(style.underlineColor, 0, 58);
    return out;
}

/// The SGR sequence that sets @p style from the default.
std::string sgrOf(const Style& style)
{
    return "\x1b[" + sgrParameters(style, false) + "m";
}

/// Writes rows of cells for Terminal::text(): plain, or in a TextFormat.
class TextWriter
{
public:
    TextWriter(const Screen& screen, const TextFormat& format, std::size_t maxBytes)
        : m_screen(screen)
        , m_format(format)
        , m_maxBytes(maxBytes)
    {
    }

    /// The columns of @p row that the screen shows: the left half of a
    /// double-width or double-height line.
    int visibleColumns(const Row& row) const
    {
        return row.lineSize == LineSize::Single ? m_screen.cols() : std::max(1, m_screen.cols() / 2);
    }

    /// Writes the cells @p c0 to @p c1 of @p row, then a line feed with
    /// @p newline. False once the limit cut the text. @p keepBlanks: the
    /// spaces that a program wrote at the end stay (before the cursor).
    bool row(const Row& row, int c0, int c1, bool continues, bool newline, bool keepBlanks = false)
    {
        c1 = std::min(c1, visibleColumns(row));
        // The blanks at the end of a line go, unless they show a background
        // or a link in ANSI.
        int end = c1;
        if (keepBlanks && !continues) {
            while (end > c0 && row.at(end - 1).isEmpty())
                --end;
        } else if (m_format.ansi && !continues) {
            while (end > c0 && blank(row.at(end - 1)))
                --end;
        }
        // A block of text sizing (OSC 66) keeps its text under the left
        // column of each of its rows: it goes once, at its top row, or at
        // the first row of the text when its top is above it.
        const bool first = std::exchange(m_first, false);
        std::string line;
        for (int x = c0; x < end; ++x) {
            const Cell& c = row.at(x);
            if (c.isTail() || c.isSpacerHead()
                || (c.isMulticell() && (c.multicellDx() || (c.multicellDy() && !first)))) {
                continue;
            }
            if (m_format.ansi)
                styleFor(line, m_screen.styles().get(c.styleId()));
            detail::appendUtf8(line, c.isEmpty() ? U' ' : c.codepoint());
            if (c.hasGrapheme()) {
                for (char32_t e : m_screen.graphemeExtra(row, x)) {
                    detail::appendUtf8(line, e);
                }
            }
        }
        if (!continues) {
            if (!m_format.ansi && !keepBlanks) {
                while (!line.empty() && line.back() == ' ')
                    line.pop_back();
            } else {
                // Each line stands alone: a pager or an editor that shows a
                // part of the text shows each line as it was.
                styleFor(line, Style{});
            }
        } else if (m_format.wrapMarkers) {
            line += '\r';
        }
        if (m_out.size() + line.size() > m_maxBytes) {
            cutWith(line);
            return false;
        }
        m_out += line;
        if (newline) {
            if (m_out.size() == m_maxBytes) {
                // The line ended its style and its link: only the line
                // feed is left out, and what follows it.
                m_truncated = true;
                m_onlyLineFeedCut = true;
                return false;
            }
            m_out += '\n';
        }
        return true;
    }

    bool truncated() const
    {
        return m_truncated;
    }
    /// The limit left out only a line feed, after a whole line: a text whose
    /// end is trimmed lost nothing when the rows after it write nothing.
    bool onlyLineFeedCut() const
    {
        return m_onlyLineFeedCut;
    }
    std::string take()
    {
        return std::move(m_out);
    }

    /// Whether a program wrote any of the cells @p c0 to @p c1 of @p row,
    /// a space too.
    bool writesAny(const Row& row, int c0, int c1) const
    {
        c1 = std::min(c1, visibleColumns(row));
        for (int x = std::max(c0, 0); x < c1; ++x) {
            if (!row.at(x).isEmpty())
                return true;
        }
        return false;
    }

    /// Whether the cells @p c0 to @p c1 of @p row give an empty line:
    /// blanks that its end trims. A row that continues keeps its blanks.
    bool writesNothing(const Row& row, bool continues, int c0 = 0, int c1 = Screen::MaxColumns) const
    {
        if (continues)
            return false;
        c1 = std::min(c1, visibleColumns(row));
        for (int x = std::max(c0, 0); x < c1; ++x) {
            const Cell& c = row.at(x);
            // The lower rows of a block write its text only at the top of a text.
            if (c.isMulticell() && c.multicellDy())
                continue;
            if (m_format.ansi ? !blank(c) : !c.isEmpty() && c.codepoint() != U' ')
                return false;
        }
        return true;
    }

private:
    bool blank(const Cell& c) const
    {
        if (!c.isEmpty() && c.codepoint() != U' ')
            return false;
        const Style& style = m_screen.styles().get(c.styleId());
        return style.bg.isDefault() && !style.has(Attr::Inverse) && style.link == 0;
    }

    /// Ends the text with the part of @p line that fits. In ANSI, the cut
    /// text still ends the style and the link that it leaves open, within
    /// the limit: a reader that shows it does not run them on.
    void cutWith(const std::string& line)
    {
        m_truncated = true;
        std::string all = std::move(m_out);
        all += line;
        std::size_t keep = cut(all, m_maxBytes);
        std::string close = m_format.ansi ? closing(std::string_view(all).substr(0, keep)) : std::string();
        while (keep > 0 && keep + close.size() > m_maxBytes) {
            keep = cut(all, keep - 1);
            close = closing(std::string_view(all).substr(0, keep));
        }
        all.resize(keep);
        all += close;
        m_out = std::move(all);
    }

    /// The sequences that end the style and the link open at the end of
    /// @p text: its last SGR is not a reset, its last OSC 8 not an end.
    static std::string closing(std::string_view text)
    {
        std::string close;
        if (const std::size_t sgr = text.rfind("\x1b[");
            sgr != std::string_view::npos && text.substr(sgr, 3) != "\x1b[m") {
            close += "\x1b[m";
        }
        if (const std::size_t link = text.rfind("\x1b]8;");
            link != std::string_view::npos && text.substr(link, 7) != "\x1b]8;;\x1b\\") {
            close += "\x1b]8;;\x1b\\";
        }
        return close;
    }

    /// The escape sequences that change the style and the link to those of
    /// @p style.
    void styleFor(std::string& line, const Style& style)
    {
        // The link goes as OSC 8, and protection is no rendition.
        Style look = style;
        look.link = 0;
        look.attrs &= std::uint16_t(~Attr::Protected);
        if (look != m_style) {
            line += look == Style{} ? std::string("\x1b[m") : sgrOf(look);
            m_style = look;
        }
        if (style.link != m_link) {
            line += "\x1b]8;";
            if (style.link != 0) {
                const std::string_view id = m_screen.styles().linkId(style.link);
                if (!id.empty()) {
                    line += "id=";
                    line += id;
                }
                line += ';';
                line += m_screen.styles().linkUri(style.link);
            } else {
                line += ';';
            }
            line += "\x1b\\";
            m_link = style.link;
        }
    }

    /// The bytes of @p line that fit in @p room: no part of a grapheme
    /// cluster (a character and its marks, one cell) or of an escape
    /// sequence.
    static std::size_t cut(const std::string& line, std::size_t room)
    {
        if (line.size() <= room)
            return line.size();
        std::size_t safe = 0;
        Unicode::GraphemeSegmenter clusters;
        for (std::size_t i = 0; i < line.size() && i <= room;) {
            std::size_t next = i + 1;
            bool boundary = true;
            if (line[i] == '\x1b' && next < line.size() && line[next] == '[') {
                // A CSI ends with its final byte.
                ++next;
                while (next < line.size() && !(line[next] >= 0x40 && line[next] <= 0x7e))
                    ++next;
                ++next;
                clusters.reset(); // a sequence stands between two cells
            } else if (line[i] == '\x1b' && next < line.size() && line[next] == ']') {
                // An OSC ends with ESC backslash.
                const std::size_t end = line.find("\x1b\\", next);
                next = end == std::string::npos ? line.size() : end + 2;
                clusters.reset();
            } else {
                std::size_t at = i;
                char32_t cp = 0;
                if (detail::nextUtf8(line, at, cp)) {
                    next = at;
                    boundary = clusters.breaksBefore(cp);
                } else {
                    while (next < line.size() && (static_cast<unsigned char>(line[next]) & 0xc0) == 0x80)
                        ++next;
                }
            }
            if (boundary)
                safe = i;
            i = std::min(next, line.size());
        }
        return safe;
    }

    const Screen& m_screen;
    const TextFormat& m_format;
    std::size_t m_maxBytes;
    std::string m_out;
    bool m_truncated = false;
    bool m_onlyLineFeedCut = false;
    bool m_first = true; ///< no row was written yet
    Style m_style;
    std::uint32_t m_link = 0;
};

} // namespace

std::string Terminal::textBetween(const Mark& from, const Mark& to, std::size_t maxBytes, bool* truncated) const
{
    return textBetween(from, to, maxBytes, truncated, TextFormat{});
}

std::string Terminal::textBetween(const Mark& from, const Mark& to, std::size_t maxBytes, bool* truncated,
                                  const TextFormat& format, bool trimmed, bool toCursor) const
{
    const Screen& scr = *m_primary;
    const long long first = scr.absoluteIndexOf(from.row);
    const long long last = scr.absoluteIndexOf(to.row);
    if (last < 0) {
        if (truncated)
            *truncated = false;
        return {};
    }
    // The start scrolled out of history: from the oldest row kept.
    return textOfRows(scr, first < 0 ? 0 : first, first < 0 ? 0 : from.col, last, to.col, maxBytes, truncated, format,
                      trimmed, toCursor);
}

std::string Terminal::textOfRows(const Screen& scr, long long first, int firstCol, long long last, int lastCol,
                                 std::size_t maxBytes, bool* truncated, const TextFormat& format, bool trimmed,
                                 bool toCursor) const
{
    if (truncated)
        *truncated = false;
    if (first > last)
        return {};
    long long start = first;
    int startCol = std::max(firstCol, 0);
    long long end = last;
    int endCol = lastCol;
    TextWriter blanks(scr, format, 0);
    // A start after the last column (a mark at a pending wrap): the text
    // starts on the next row, with no lone wrap marker or line feed.
    if (start < end && startCol >= blanks.visibleColumns(scr.absoluteRow(std::size_t(start)))) {
        ++start;
        startCol = 0;
    }
    // The blanks that a prompt such as ">>> " ends with, before the cursor,
    // are text: a pattern that waits for the prompt reads them.
    const auto keeps = [&](long long i) {
        return toCursor && i == last
            && blanks.writesAny(scr.absoluteRow(std::size_t(i)), i == start ? startCol : 0, lastCol);
    };
    // Rows that write nothing at the end: the caller trims their line feeds,
    // so they take no room.
    if (trimmed) {
        while (end > start && !keeps(end) && !scr.absoluteRow(std::size_t(end - 1)).wrapped
               && blanks.writesNothing(scr.absoluteRow(std::size_t(end)), false, 0, endCol)) {
            --end;
            endCol = scr.cols();
        }
    }
    bool startCut = false;
    if (format.keepEnd) {
        // The rows from the end that fit, each measured alone. Alone, a row
        // takes no less than in the text, but after a row that wraps: there
        // the text first ends the style and the link that row left open.
        constexpr std::size_t CarriedEnds = 3 + 7; // ESC [ m and an empty OSC 8
        std::size_t total = 0;
        long long fit = end + 1;
        while (fit > start) {
            const long long i = fit - 1;
            const Row& row = scr.absoluteRow(std::size_t(i));
            const bool continues = row.wrapped && i < end;
            const std::size_t carried =
                format.ansi && i > start && scr.absoluteRow(std::size_t(i - 1)).wrapped ? CarriedEnds : 0;
            if (total + carried > maxBytes)
                break;
            TextWriter measure(scr, format, maxBytes - total - carried);
            if (!measure.row(row, i == start ? startCol : 0, i == end ? endCol : scr.cols(), continues,
                             !continues && i < end, keeps(i)))
                break;
            total += measure.take().size() + carried;
            fit = i;
        }
        // All rows fit: nothing is cut. Not even the last row fits: it goes
        // from its start, cut at the limit.
        const long long from = std::min(fit, end);
        for (long long j = start; j < from && !startCut; ++j) {
            const Row& row = scr.absoluteRow(std::size_t(j));
            startCut = !blanks.writesNothing(row, row.wrapped && j < end, j == start ? startCol : 0);
        }
        if (from > start) {
            start = from;
            startCol = 0;
        }
    }
    TextWriter writer(scr, format, maxBytes);
    long long i = start;
    for (; i <= end; ++i) {
        const Row& row = scr.absoluteRow(std::size_t(i));
        const bool continues = row.wrapped && i < end;
        if (!writer.row(row, i == start ? startCol : 0, i == end ? endCol : scr.cols(), continues,
                        !continues && i < end, keeps(i)))
            break;
    }
    if (truncated) {
        *truncated = writer.truncated();
        if (*truncated && trimmed && writer.onlyLineFeedCut()) {
            bool lost = false;
            for (long long j = i + 1; j <= end && !lost; ++j) {
                const Row& row = scr.absoluteRow(std::size_t(j));
                lost = !writer.writesNothing(row, row.wrapped && j < end, 0, j == end ? endCol : scr.cols());
            }
            *truncated = lost;
        }
        *truncated = *truncated || startCut;
    }
    return writer.take();
}

std::string Terminal::screenText(const Screen& scr, std::size_t top, std::size_t maxBytes, bool* truncated,
                                 const TextFormat& format) const
{
    const auto first = static_cast<long long>(top);
    std::string out = textOfRows(scr, first, 0, first + scr.rows() - 1, scr.cols(), maxBytes, truncated, format, true);
    while (!out.empty() && out.back() == '\n') {
        out.pop_back();
    }
    return out;
}

std::string Terminal::text(TextScope scope, std::size_t maxBytes, bool* truncated) const
{
    return text(scope, maxBytes, truncated, TextFormat{});
}

namespace {
void appendHtmlEscaped(std::string& out, char32_t c)
{
    switch (c) {
    case U'&':
        out += "&amp;";
        break;
    case U'<':
        out += "&lt;";
        break;
    case U'>':
        out += "&gt;";
        break;
    case U'"':
        out += "&quot;";
        break;
    default:
        detail::appendUtf8(out, c);
    }
}

std::string cssColor(Rgb c)
{
    static constexpr char Hex[] = "0123456789abcdef";
    std::string out = "#";
    for (std::uint8_t v : {c.r, c.g, c.b}) {
        out += Hex[v >> 4];
        out += Hex[v & 0xF];
    }
    return out;
}
} // namespace

std::string Terminal::selectionHtml(const Selection& selection, std::u32string_view boundaries,
                                    std::string_view fontFamily, std::size_t maxBytes, bool* truncated) const
{
    if (truncated)
        *truncated = false;
    const Screen& scr = screen();
    if (!selection.validFor(scr))
        return {};
    const auto resolve = [this](Color c, Rgb fallback) {
        switch (c.kind()) {
        case Color::Kind::Palette:
            return m_palette[c.index()];
        case Color::Kind::Rgb:
            return Rgb{c.r(), c.g(), c.b()};
        case Color::Kind::Default:
            break;
        }
        return fallback;
    };
    // The CSS of a style, empty for the default look.
    const auto css = [&](const Style& style) {
        Rgb fg = resolve(style.fg, m_defaultFg);
        Rgb bg = resolve(style.bg, m_defaultBg);
        if (style.has(Attr::Inverse))
            std::swap(fg, bg);
        if (style.has(Attr::Invisible))
            fg = bg;
        std::string out;
        if (fg != m_defaultFg)
            out += "color:" + cssColor(fg) + ';';
        if (bg != m_defaultBg)
            out += "background-color:" + cssColor(bg) + ';';
        if (style.has(Attr::Bold))
            out += "font-weight:bold;";
        if (style.has(Attr::Faint))
            out += "opacity:0.5;";
        if (style.has(Attr::Italic))
            out += "font-style:italic;";
        std::string lines;
        if (style.underline != UnderlineStyle::None)
            lines += " underline";
        if (style.has(Attr::Strikethrough))
            lines += " line-through";
        if (style.has(Attr::Overline))
            lines += " overline";
        if (!lines.empty()) {
            out += "text-decoration:" + lines.substr(1) + ';';
            switch (style.underline) {
            case UnderlineStyle::Double:
                out += "text-decoration-style:double;";
                break;
            case UnderlineStyle::Curly:
                out += "text-decoration-style:wavy;";
                break;
            case UnderlineStyle::Dotted:
                out += "text-decoration-style:dotted;";
                break;
            case UnderlineStyle::Dashed:
                out += "text-decoration-style:dashed;";
                break;
            default:
                break;
            }
            if (style.underline != UnderlineStyle::None && !style.underlineColor.isDefault())
                out += "text-decoration-color:" + cssColor(resolve(style.underlineColor, fg)) + ';';
        }
        return out;
    };
    // The family as a CSS string: no quote, markup or declaration can end it.
    std::string family;
    for (char c : fontFamily)
        if (c != '\'' && c != '"' && c != '\\' && c != '<' && c != '>' && c != '&' && c != ';')
            family += c;
    const std::string open = "<pre style=\"font-family:" + (family.empty() ? std::string() : '\'' + family + "',")
        + "monospace;color:" + cssColor(m_defaultFg) + ";background-color:" + cssColor(m_defaultBg) + "\">";
    static constexpr std::string_view Close = "</pre>";
    std::string out = open;
    const Selection::Range r = selection.range(scr, boundaries);
    const long long first = std::max(0LL, scr.absoluteIndexOf(r.start.row));
    const long long last = scr.absoluteIndexOf(r.end.row);
    std::string span; // the CSS of the open span, empty for none
    for (long long a = first; a <= last && last >= 0; ++a) {
        const Row& row = scr.absoluteRow(std::size_t(a));
        const std::uint64_t id = scr.rowsDropped() + std::uint64_t(a);
        int c0 = 0;
        int c1 = scr.cols() - 1;
        if (r.block) {
            c0 = r.blockLeft;
            c1 = r.blockRight;
        } else {
            if (id == r.start.row)
                c0 = r.start.col;
            if (id == r.end.row)
                c1 = r.end.col;
        }
        if (c0 > 0 && row.at(c0).isTail())
            --c0;
        const std::string spanBefore = span;
        const bool joinsNext = !r.block && row.wrapped && a < last;
        // The blanks at the end of a line go, as in the text, unless they
        // show a colour.
        if (!joinsNext)
            while (c1 >= c0 && (row.at(c1).isEmpty() || row.at(c1).codepoint() == U' ')
                   && css(scr.styles().get(row.at(c1).styleId())).empty())
                --c1;
        std::string line;
        for (int x = c0; x <= c1; ++x) {
            const Cell& c = row.at(x);
            if (c.isTail() || c.isSpacerHead() || (c.isMulticell() && (c.multicellDx() != 0 || c.multicellDy() != 0)))
                continue;
            const std::string style = css(scr.styles().get(c.styleId()));
            if (style != span) {
                if (!span.empty())
                    line += "</span>";
                if (!style.empty())
                    line += "<span style=\"" + style + "\">";
                span = style;
            }
            appendHtmlEscaped(line, c.isEmpty() ? U' ' : c.codepoint());
            for (char32_t e : scr.graphemeExtra(row, x))
                appendHtmlEscaped(line, e);
        }
        if (a < last && !joinsNext)
            line += '\n';
        // Whole lines within the limit, with room to close the span.
        if (out.size() + line.size() + 7 + Close.size() > maxBytes) {
            if (truncated)
                *truncated = true;
            span = spanBefore;
            break;
        }
        out += line;
    }
    if (!span.empty())
        out += "</span>";
    out += Close;
    return out;
}

std::string Terminal::text(TextScope scope, std::size_t maxBytes, bool* truncated, const TextFormat& format) const
{
    // The cursor's sequences go after the text, within the limit, or not at all.
    const std::string cursor = format.cursor ? cursorText() : std::string();
    const bool cursorFits = cursor.size() <= maxBytes;
    const std::size_t room = cursorFits ? maxBytes - cursor.size() : maxBytes;
    bool cut = false;
    std::string out;
    switch (scope) {
    case TextScope::LastOutput:
        if (m_outputStart.valid) {
            out = textBetween(m_outputStart, m_outputEnd.valid ? m_outputEnd : cursorMark(), room, &cut, format);
            // Its start left the scrollback: a part of it is gone.
            cut = cut || m_primary->absoluteIndexOf(m_outputStart.row) < 0;
        }
        break;
    case TextScope::All: {
        const Screen& scr = *m_primary;
        const Mark top{scr.rowsDropped(), 0, true};
        const Mark end{scr.rowsDropped() + scr.historySize() + std::uint64_t(scr.rows() - 1), scr.cols(), true};
        out = textBetween(top, end, room, &cut, format, true);
        while (!out.empty() && out.back() == '\n') {
            out.pop_back();
        }
        break;
    }
    case TextScope::Screen:
        // The active screen's rows that the view shows.
        out = screenText(*m_active, m_active->viewportTop(), room, &cut, format);
        break;
    }
    if (cursorFits) {
        out += cursor;
    } else {
        cut = true;
    }
    if (truncated)
        *truncated = cut;
    return out;
}

std::string Terminal::cursorText() const
{
    const Screen& scr = *m_active;
    return "\x1b[" + std::to_string(scr.cursor.y + 1) + ";" + std::to_string(scr.cursor.x + 1) + "H\x1b["
        + std::to_string(cursorStyleNumber()) + " q\x1b[?25" + (m_modes.cursorVisible ? "h" : "l");
}

int Terminal::cursorStyleNumber() const noexcept
{
    // DECSCUSR: 1 and 2 a block, 3 and 4 an underline, 5 and 6 a bar, the
    // odd ones blinking.
    const int base = m_cursorShape == CursorShape::Block ? 1 : m_cursorShape == CursorShape::Underline ? 3 : 5;
    return base + (m_modes.cursorBlink ? 0 : 1);
}

void Terminal::programExited()
{
    // The shell's state changes to None with it (shellState()).
    const bool exited = !std::exchange(m_programExited, true);
    m_host.terminalProtocol(0, {});
    // A download that waits for its answer gets none now: the host's
    // question goes. What the program sent after its head is still parsed,
    // with its data dropped, and a stream that it never ended ends
    // incomplete: the end of the pane's exit message must not end it.
    if (m_download.waiting) {
        m_download.waiting = false;
        failDownload();
    }
    if (!m_heldInput.empty()) {
        parse(std::exchange(m_heldInput, {}));
    }
    m_parser.cancelStream();
    // No shell draws its prompt again: a held pane reflows the prompt it
    // left as any output, holds no frame for a redraw and moves no cursor
    // for a click.
    const bool prompt = m_semanticZone != SemanticZone::Output || m_promptRedrawPending
        || m_promptClicks != PromptClicks::Keys || m_promptSpecialKey || m_secondaryPrompt.valid || m_continuation;
    m_semanticZone = SemanticZone::Output;
    m_promptRedrawPending = false;
    m_promptClicks = PromptClicks::Keys;
    m_promptSpecialKey = false;
    m_secondaryPrompt = {};
    m_continuation = false;
    const bool status = m_programStatus.endActivity();
    if (exited || prompt || status) {
        touch();
    }
    if (status) {
        m_host.programStatusChanged();
    }
    endITerm2Multipart(); // nothing will send its FileEnd now
}

void Terminal::reportDeviceAttributes()
{
    // VT500 level with what afterglow implements: sixel (4), selective erase
    // (6), colour (22), rectangular editing (28) and clipboard access (52).
    reply("\x1b[?65;4;6;22;28;52c");
}

void Terminal::deviceStatusReport(const Params& p, bool priv)
{
    char buf[48];
    if (priv) {
        // DEC status reports for hardware afterglow does not have.
        switch (p.at(0)) {
        case 15: // printer: none
            reply("\x1b[?13n");
            return;
        case 25: // user-defined keys: locked
            reply("\x1b[?21n");
            return;
        case 26: // keyboard: North American, ready, LK401 (the last two from level 4)
            reply(m_conformance >= 4 ? "\x1b[?27;1;0;1n" : m_conformance == 3 ? "\x1b[?27;1;0n" : "\x1b[?27;1n");
            return;
        case 55: // locator: none
            reply("\x1b[?50n");
            return;
        case 56: // locator type: unknown
            reply("\x1b[?57;0n");
            return;
        case 62: // DECMSR: no macro space
            reply("\x1b[0*{");
            return;
        case 63: { // DECCKSR: macro memory checksum
            const int n = std::snprintf(buf, sizeof buf, "\x1bP%d!~0000\x1b\\", int(p.at(1)));
            reply(std::string_view(buf, std::size_t(n)));
            return;
        }
        case 75: // data integrity: no errors
            reply("\x1b[?70n");
            return;
        case 85: // multiple sessions: not supported
            reply("\x1b[?83n");
            return;
        case 996: // the colour theme: dark or light
            reportTheme(true);
            return;
        case 998: // visibility
            reportVisibility();
            return;
        default:
            break;
        }
    }
    switch (p.at(0)) {
    case 5:
        if (!priv) {
            reply("\x1b[0n");
        }
        break;
    case 6: {
        const Cursor& cur = cursor();
        // A cursor outside the margins in origin mode (moved there before
        // DECOM was set) reports as their first row or column, never as 0.
        const int y = std::max(0, m_modes.originMode ? cur.y - m_margins.top : cur.y);
        const int x = std::max(0, m_modes.originMode ? cur.x - m_margins.left : cur.x);
        const int n = std::snprintf(buf, sizeof buf, priv ? "\x1b[?%d;%dR" : "\x1b[%d;%dR", y + 1, x + 1);
        reply(std::string_view(buf, std::size_t(n)));
        break;
    }
    default:
        break;
    }
}

void Terminal::windowOp(const Params& p)
{
    char buf[64];
    int n = 0;
    switch (p.at(0)) {
    case 4: // resize to height;width in pixels
    case 8: { // resize to rows;cols
        // Omitted keeps the current size; 0 means as large as the display.
        int screenW = 0;
        int screenH = 0;
        const bool known = m_host.screenSize(screenW, screenH) && m_cellWidth > 0 && m_cellHeight > 0;
        auto cells = [&](int index, int current, int screenPx, int cellPx) {
            if (!p.given(index)) {
                return current;
            }
            const int value = p.at(index);
            if (value == 0) {
                return known ? screenPx / cellPx : current;
            }
            return p.at(0) == 4 ? (cellPx > 0 ? value / cellPx : current) : value;
        };
        const int r = std::max(1, cells(1, rows(), screenH, m_cellHeight));
        const int c = std::max(2, cells(2, cols(), screenW, m_cellWidth));
        if ((r != rows() || c != cols()) && m_host.requestResize(c, r)) {
            resize(c, r, m_cellWidth, m_cellHeight);
        }
        return;
    }
    case 11: // window state: never iconified as far as programs can tell
        n = std::snprintf(buf, sizeof buf, "\x1b[1t");
        break;
    case 13: // window position: unknown on Wayland
        n = std::snprintf(buf, sizeof buf, "\x1b[3;0;0t");
        break;
    case 15:
    case 19: {
        int w = 0;
        int h = 0;
        if (!m_host.screenSize(w, h)) {
            return;
        }
        if (p.at(0) == 15) {
            n = std::snprintf(buf, sizeof buf, "\x1b[5;%d;%dt", h, w);
        } else if (m_cellWidth > 0 && m_cellHeight > 0) {
            n = std::snprintf(buf, sizeof buf, "\x1b[9;%d;%dt", h / m_cellHeight, w / m_cellWidth);
        } else {
            return;
        }
        break;
    }
    case 14:
        n = std::snprintf(buf, sizeof buf, "\x1b[4;%lld;%lldt", 1LL * rows() * m_cellHeight,
                          1LL * cols() * m_cellWidth);
        break;
    case 16:
        n = std::snprintf(buf, sizeof buf, "\x1b[6;%d;%dt", m_cellHeight, m_cellWidth);
        break;
    case 18:
        n = std::snprintf(buf, sizeof buf, "\x1b[8;%d;%dt", rows(), cols());
        break;
    case 22:
        if (m_titleStack.size() < 64) {
            m_titleStack.push_back(m_title);
        }
        return;
    case 23:
        if (!m_titleStack.empty()) {
            m_title = std::move(m_titleStack.back());
            m_titleStack.pop_back();
            m_host.titleChanged(m_title);
        }
        return;
    default:
        // DECSLPP: 24 or more sets the lines per page.
        if (p.at(0) >= 24 && p.at(0) != rows() && m_host.requestResize(cols(), p.at(0))) {
            resize(cols(), p.at(0), m_cellWidth, m_cellHeight);
        }
        return;
    }
    reply(std::string_view(buf, std::size_t(n)));
}

// --- OSC / DCS / APC -------------------------------------------------------

bool Terminal::applyColorOsc(std::string_view payload)
{
    const std::string_view number = payload.substr(0, payload.find(';'));
    static constexpr std::string_view Colors[] = {"4",   "10",  "11",  "12",  "17",  "19",
                                                  "104", "110", "111", "112", "117", "119"};
    if (std::find(std::begin(Colors), std::end(Colors), number) == std::end(Colors))
        return false;
    if (payload.find('?') != std::string_view::npos)
        return false;
    // Not program output: it applies in VT52 mode too, leaves the cell that
    // the next mark joins, and is new content for the snapshot and the
    // state stream, which follow generation().
    oscCommand(payload, false);
    touch();
    return true;
}

std::vector<Terminal::NamedColor> Terminal::namedColors() const
{
    const auto value = [](const Rgb* rgb) {
        return rgb ? std::optional<Rgb>(*rgb) : std::nullopt;
    };
    std::vector<NamedColor> out{{"foreground", m_defaultFg},
                                {"background", m_defaultBg},
                                {"cursor", value(cursorColor())},
                                {"selection_foreground", value(selectionForeground())},
                                {"selection_background", value(selectionBackground())}};
    for (int i = 0; i < 256; ++i)
        out.push_back({"color" + std::to_string(i), m_palette[std::size_t(i)]});
    return out;
}

std::optional<std::string> Terminal::colorOscOf(std::string_view name, Rgb rgb)
{
    char hex[8];
    std::snprintf(hex, sizeof hex, "#%02x%02x%02x", rgb.r, rgb.g, rgb.b);
    if (name == "foreground")
        return std::string("10;") + hex;
    if (name == "background")
        return std::string("11;") + hex;
    if (name == "cursor")
        return std::string("12;") + hex;
    if (name == "selection_background")
        return std::string("17;") + hex;
    if (name == "selection_foreground")
        return std::string("19;") + hex;
    if (name.starts_with("color") && name.size() > 5 && name.size() <= 8) {
        const std::string_view digits = name.substr(5);
        int index = -1;
        // No sign and no leading zero: color007 is no colour.
        if ((digits.size() == 1 || digits[0] != '0')
            && std::from_chars(digits.data(), digits.data() + digits.size(), index).ec == std::errc{}
            && std::to_string(index).size() == digits.size() && index >= 0 && index < 256) {
            return "4;" + std::to_string(index) + ";" + hex;
        }
    }
    return std::nullopt;
}

std::vector<std::string> Terminal::colorResetOscs()
{
    return {"104", "110", "111", "112", "117", "119"};
}

void Terminal::oscDispatch(std::string_view payload, bool bel)
{
    m_lastX = -1;
    if (m_modes.vt52) {
        return;
    }
    oscCommand(payload, bel);
}

void Terminal::oscCommand(std::string_view payload, bool bel)
{
    const auto semi = payload.find(';');
    const std::string_view numStr = payload.substr(0, semi);
    const std::string_view rest = semi == std::string_view::npos ? std::string_view{} : payload.substr(semi + 1);
    int num = -1;
    if (const auto parsed = std::from_chars(numStr.data(), numStr.data() + numStr.size(), num);
        parsed.ec != std::errc{} || parsed.ptr != numStr.data() + numStr.size()) {
        return; // "52x" is not OSC 52
    }

    // Payloads that are text, or that build a reply per item, are kept
    // small; images, clipboard data and other bulk payloads have their own
    // limits. OSC 133 has none: its mark must not go with a long command line
    // (semanticPrompt() drops only that option).
    const std::size_t fieldLimit = num == 0 || num == 1 || num == 2 || num == 22       ? 4096
        : num == 10 || num == 11 || num == 12 || num == 17 || num == 19                ? 4096
        : num == 7 || num == 8                                                         ? 8192
        : num == 4 || num == 9 || num == 21 || num == 633 || num == 777 || num == 3008 ? 65536
                                                                                       : 0;
    if (fieldLimit && rest.size() > fieldLimit) {
        if (num == 8) {
            // A link too long to keep still ends the one before it: the text
            // after it is not part of that link.
            Style pen = cursor().pen;
            pen.link = 0;
            m_active->setPen(pen);
        }
        return;
    }

    switch (num) {
    case 0:
    case 2:
        m_title = cleanTitle(rest);
        m_host.titleChanged(m_title);
        break;
    case 4:
        oscPalette(rest, bel);
        break;
    case 1: // icon name: nothing shows one
        break;
    case 7:
        setWorkingDirectory(rest);
        break;
    case 633:
        vscodeShellIntegration(rest);
        break;
    case 1337:
        iterm2(rest, bel);
        break;
    case 3008:
        if (m_contexts.apply(rest)) {
            m_host.contextChanged();
        }
        break;
    case 113: // reset the pointer's foreground, background, and the
    case 114: // Tektronix colours: afterglow has none of them to reset
    case 115:
    case 116:
    case 118:
        break;
    case 10:
    case 11:
    case 12:
        oscColor(num, rest, bel);
        break;
    case 9: {
        // iTerm2 notification, or a ConEmu command when it starts with a
        // number: "9;4;st;pr" is its progress report, which feeds program
        // status until a program speaks OSC 7501, "9;9;path" its directory.
        // The number may have leading zeros, so its arguments start after
        // its own digits. A number too large to read is still a ConEmu
        // command, one that afterglow does not know.
        const std::size_t digits = std::min(rest.find_first_not_of("0123456789"), rest.size());
        const bool conEmuForm = digits > 0 && (digits == rest.size() || rest[digits] == ';');
        int conEmu = -1;
        if (conEmuForm) {
            std::from_chars(rest.data(), rest.data() + digits, conEmu);
        }
        const std::string_view args = conEmuForm && digits < rest.size() ? rest.substr(digits + 1) : std::string_view{};
        if (conEmu == 9) {
            std::string_view path = args;
            if (path.size() >= 2 && path.front() == '"' && path.back() == '"') {
                path = path.substr(1, path.size() - 2);
            }
            setWorkingDirectory(path);
        } else if (conEmuForm && conEmu != 4) {
            // Another ConEmu command: not a notification.
        } else if (conEmu == 4) {
            int st = 0;
            int pr = 0;
            const auto semi2 = args.find(';');
            std::from_chars(args.data(), args.data() + (semi2 == std::string_view::npos ? args.size() : semi2), st);
            if (semi2 != std::string_view::npos) {
                std::from_chars(args.data() + semi2 + 1, args.data() + args.size(), pr);
            }
            if (m_programStatus.applyLegacyProgress(st, pr)) {
                m_host.programStatusChanged();
            }
        } else if (!rest.empty() && detail::isCleanText(rest, NotifyText)) {
            m_host.notify({}, rest);
        }
        break;
    }
    // An oversized command goes on cut to one byte over the limit: the host
    // sees it is too large and ends the session with an error, where a
    // dropped chunk would leave a message that silently lacks data.
    case 72:
        m_host.terminalProtocol(72, rest.substr(0, AfterglowProto::DndMaxCommand + 1));
        break;
    case 5113:
        m_host.terminalProtocol(5113, rest.substr(0, AfterglowProto::TransferMaxCommand + 1));
        break;
    case AfterglowProto::Remote::Osc:
        if (AfterglowProto::Remote::isQuery(rest)) {
            if (const auto answer = m_host.remoteSocket())
                reply(AfterglowProto::Remote::reply(*answer, bel));
        }
        break;
    case 66:
        textSizing(rest);
        break;
    case 99: {
        NotificationRequest request;
        switch (m_notifications.feed(rest, request)) {
        case NotificationAssembler::Result::Ready:
            m_host.desktopNotification(request);
            break;
        case NotificationAssembler::Result::Query:
            if (const std::string caps = m_host.notificationCapabilities(); !caps.empty()) {
                reply(NotificationAssembler::queryReply(request.id, caps));
            }
            break;
        case NotificationAssembler::Result::Pending:
        case NotificationAssembler::Result::Ignored:
            break;
        }
        break;
    }
    case 5522: {
        ClipboardRequest request;
        std::string error;
        switch (m_clipboard.feed(rest, request, error)) {
        case ClipboardAssembler::Result::Ready:
            if (!m_host.clipboardRequest(request)) {
                reply(request.refusal("ENOSYS"));
            }
            break;
        case ClipboardAssembler::Result::Error:
            reply(error);
            break;
        case ClipboardAssembler::Result::Pending:
        case ClipboardAssembler::Result::Ignored:
            break;
        }
        break;
    }
    case 7501:
        switch (m_programStatus.apply(rest, bel ? 1 : 2)) {
        case ProgramStatus::Result::Changed:
            m_host.programStatusChanged();
            break;
        case ProgramStatus::Result::Query: {
            std::string r = "\x1b]7501;";
            r += ProgramStatus::queryReply();
            r += bel ? "\x07" : "\x1b\\";
            reply(r);
            break;
        }
        case ProgramStatus::Result::Ignored:
            break;
        }
        break;
    case 777: {
        // urxvt: 777;notify;title;body
        if (rest.starts_with("notify;")) {
            const std::string_view args = rest.substr(7);
            const auto semi2 = args.find(';');
            const std::string_view title = args.substr(0, semi2);
            const std::string_view body = semi2 == std::string_view::npos ? std::string_view{} : args.substr(semi2 + 1);
            if (detail::isCleanText(title, NotifyText) && detail::isCleanText(body, NotifyText)) {
                m_host.notify(title, body);
            }
        }
        break;
    }
    case 22:
        pointerShape(rest, bel);
        break;
    case 8: {
        // OSC 8 ; params ; URI. An empty URI ends the link.
        const auto semi2 = rest.find(';');
        if (semi2 == std::string_view::npos) {
            break;
        }
        const std::string_view params = rest.substr(0, semi2);
        const std::string_view uri = rest.substr(semi2 + 1);
        std::string_view id;
        for (std::size_t pos = 0; pos <= params.size();) {
            const auto colon = params.find(':', pos);
            const std::string_view kv = params.substr(pos, colon == std::string_view::npos ? colon : colon - pos);
            if (kv.starts_with("id=")) {
                id = kv.substr(3);
            }
            if (colon == std::string_view::npos) {
                break;
            }
            pos = colon + 1;
        }
        Style pen = cursor().pen;
        pen.link = uri.empty() ? 0 : m_active->styles().internLink(uri, id);
        m_active->setPen(pen);
        break;
    }
    case 52: {
        const auto s = rest.find(';');
        if (s == std::string_view::npos) {
            break;
        }
        const std::string_view selection = rest.substr(0, s);
        const std::string_view data = rest.substr(s + 1);
        if (data != "?") {
            m_host.clipboardWrite(selection, data);
            break;
        }
        // A read: the host asks the user (or follows its setting) before
        // anything of the clipboard reaches the program.
        ClipboardRequest request;
        request.kind = ClipboardRequest::Kind::Read;
        request.primary = !selection.empty() && selection.find('c') == std::string_view::npos
            && (selection.find('p') != std::string_view::npos || selection.find('s') != std::string_view::npos);
        request.mimes = {"text/plain"};
        request.osc52 = true;
        request.osc52Bel = bel;
        // The reply echoes the selection: only xterm's selection letters go back.
        std::string echoed = AfterglowProto::osc52Letters(selection);
        request.osc52Selection = echoed.empty() ? std::string("c") : std::move(echoed);
        if (!m_host.clipboardRequest(request)) {
            reply(request.refusal("ENOSYS"));
        }
        break;
    }
    case 133:
        semanticPrompt(rest);
        break;
    case 104:
        if (rest.empty()) {
            const auto fresh = buildPalette(m_options.basePalette);
            m_palette = fresh;
        } else {
            const auto fresh = buildPalette(m_options.basePalette);
            std::size_t pos = 0;
            while (pos <= rest.size()) {
                const auto next = rest.find(';', pos);
                const std::string_view item = rest.substr(pos, next - pos);
                int idx = -1;
                if (std::from_chars(item.data(), item.data() + item.size(), idx).ec == std::errc{} && idx >= 0
                    && idx < 256) {
                    m_palette[std::size_t(idx)] = fresh[std::size_t(idx)];
                }
                if (next == std::string_view::npos) {
                    break;
                }
                pos = next + 1;
            }
        }
        break;
    case 21:
        oscColorControl(rest, bel);
        break;
    case 17: // selection background
    case 19: { // selection foreground
        Rgb& target = num == 17 ? m_selectionBg : m_selectionFg;
        bool& has = num == 17 ? m_hasSelectionBg : m_hasSelectionFg;
        if (rest == "?") {
            // Unset: the configured colour, else the inverse of the defaults, as drawn.
            const Rgb* current = num == 17 ? selectionBackground() : selectionForeground();
            const Rgb value = current ? *current : (num == 17 ? m_defaultFg : m_defaultBg);
            reply(formatColorReply(num == 17 ? "17;" : "19;", value, bel));
        } else if (Rgb c; parseColorSpec(rest, c)) {
            target = c;
            has = true;
            (num == 17 ? m_protocolColors.selectionBgDynamic : m_protocolColors.selectionFgDynamic) = false;
        }
        break;
    }
    case 117:
        m_hasSelectionBg = false;
        m_protocolColors.selectionBgDynamic = false;
        break;
    case 119:
        m_hasSelectionFg = false;
        m_protocolColors.selectionFgDynamic = false;
        break;
    case 555:
        m_host.flash();
        break;
    case 30001: // kitty: push colours
        pushColors(0);
        break;
    case 30101: // kitty: pop colours
        popColors(0);
        break;
    case 110:
        m_defaultFg = m_options.defaultForeground;
        break;
    case 111:
        m_defaultBg = m_options.defaultBackground;
        break;
    case 112:
        m_hasCursorColor = false;
        m_protocolColors.cursorDynamic = false;
        break;
    default:
        break;
    }
    // Mode 2031: the change is reported where it happens in the stream, so a
    // reply or a later change in the same read keeps its order.
    if (m_modes.themeReports) {
        reportTheme(false);
    }
}

void Terminal::closeSemanticRegion()
{
    if (m_semanticRegions.empty() || !m_semanticRegions.back().open)
        return;
    auto& region = m_semanticRegions.back();
    const auto mark = cursorMark();
    region.end = {mark.row, mark.col};
    m_semanticRegionsLastRow = std::max(m_semanticRegionsLastRow, mark.row);
    region.open = false;
}

std::uint64_t Terminal::beginSemanticRegion(SemanticZoneKind kind)
{
    if (m_modes.altScreen)
        return 0;
    closeSemanticRegion();
    const auto mark = cursorMark();
    SemanticRegion region;
    region.id = m_nextSemanticId++;
    region.kind = kind;
    region.start = region.end = {mark.row, mark.col};
    m_semanticRegionsLastRow = std::max(m_semanticRegionsLastRow, mark.row);
    region.open = true;
    if (m_semanticRegions.size() == MaxSemanticRegions)
        m_semanticRegions.pop_front();
    m_semanticRegions.push_back(region);
    return region.id;
}

std::vector<SemanticRegion> Terminal::semanticRegions() const
{
    std::vector<SemanticRegion> result(m_semanticRegions.begin(), m_semanticRegions.end());
    for (auto& region : result) {
        if (region.open) {
            const auto mark = cursorMark();
            region.end = {mark.row, mark.col};
        }
        region.startTrimmed = m_primary->absoluteIndexOf(region.start.row) < 0;
        region.available = m_primary->absoluteIndexOf(region.end.row) >= 0;
    }
    return result;
}

std::optional<std::string> Terminal::semanticRegionText(std::uint64_t id, std::size_t maxBytes, bool* truncated) const
{
    return semanticRegionText(id, maxBytes, truncated, TextFormat{});
}

std::optional<std::string> Terminal::semanticRegionText(std::uint64_t id, std::size_t maxBytes, bool* truncated,
                                                        const TextFormat& format) const
{
    if (truncated)
        *truncated = false;
    for (const auto& region : semanticRegions()) {
        if (region.id != id)
            continue;
        if (!region.available)
            return std::nullopt;
        return textBetween({region.start.row, region.start.col, true}, {region.end.row, region.end.col, true}, maxBytes,
                           truncated, format);
    }
    return std::nullopt;
}

ShellState Terminal::shellState() const noexcept
{
    // A program that exited, a shell or not, has no prompt any more. A
    // command runs from its C to its D, also across a reset, which the
    // shell does not see.
    if (m_programExited)
        return ShellState::None;
    if (m_commandRunning)
        return ShellState::Running;
    if (!m_shellMarked)
        return ShellState::None;
    if (m_semanticZone == SemanticZone::Output)
        return ShellState::Running;
    return m_continuation ? ShellState::Continuation : ShellState::Prompt;
}

bool Terminal::shellInput() const
{
    if (m_semanticZone != SemanticZone::Input || !m_inputStart.valid || m_modes.altScreen)
        return false;
    // To the cursor, not to the end of its row: a right prompt (zsh's
    // RPROMPT) and an autosuggestion stand after it. When the row of the
    // mark left the scrollback, every row that is kept up to the cursor
    // came after it, and is typed text: the text starts at the oldest.
    const std::string typed = textBetween(m_inputStart, cursorMark(), 4096);
    return typed.find_first_not_of(" \n") != std::string::npos;
}

TextMark Terminal::textMark() const
{
    const Mark mark = cursorMark();
    return {mark.row, mark.col, textEpoch()};
}

std::string Terminal::textSince(const TextMark& from, std::size_t maxBytes, bool* truncated, bool* trimmed, bool* stale,
                                const TextFormat& format) const
{
    if (trimmed)
        *trimmed = false;
    if (stale)
        *stale = from.epoch != textEpoch();
    // The ids name rows of other text now: no text could be the right one.
    if (from.epoch != textEpoch()) {
        if (truncated)
            *truncated = false;
        return {};
    }
    // The live screen, not the part of the history that the view shows.
    if (m_modes.altScreen)
        return screenText(*m_active, m_active->historySize(), maxBytes, truncated, format);
    const Mark cursor = cursorMark();
    // The cursor went above the mark's row: a program moved it there and
    // wrote over the rows of the mark. What it wrote since is on the screen.
    if (from.row > cursor.row)
        return screenText(*m_primary, m_primary->historySize(), maxBytes, truncated, format);
    if (trimmed && from.row < m_primary->rowsDropped())
        *trimmed = true;
    const int col = std::clamp(from.col, 0, m_primary->cols());
    // A carriage return left the cursor before the mark on its row: what
    // the program wrote over the row after the mark.
    const bool returned = from.row == cursor.row && col > cursor.col;
    const Mark to = returned ? Mark{cursor.row, m_primary->cols(), true} : cursor;
    std::string out = textBetween({from.row, col, true}, to, maxBytes, truncated, format, true, !returned);
    while (!out.empty() && out.back() == '\n')
        out.pop_back();
    return out;
}

std::optional<std::uint64_t> Terminal::commandOutputAt(std::uint64_t row) const
{
    const auto regions = semanticRegions();
    // The commands in their order: each from its first region to the first
    // region of the next, whose rows it holds.
    std::optional<std::uint64_t> output;
    std::uint64_t first = 0;
    bool open = false;
    for (std::size_t i = 0; i <= regions.size(); ++i) {
        const bool next = i == regions.size()
            || (open
                && (regions[i].kind == SemanticZoneKind::Prompt
                    || (regions[i].kind == SemanticZoneKind::Output && output)));
        if (next && open) {
            const std::uint64_t end = i == regions.size() ? regions[i - 1].end.row : regions[i].start.row;
            // A command's last row can be the next one's first: the next
            // one holds it, unless this is the last command.
            if (row >= first && (row < end || (i == regions.size() && row <= end)))
                return output;
            open = false;
            output.reset();
        }
        if (i == regions.size())
            break;
        if (!open) {
            open = true;
            first = regions[i].start.row;
        }
        if (regions[i].kind == SemanticZoneKind::Output && !output)
            output = regions[i].id;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> Terminal::firstCommandOutputIn(std::uint64_t top, std::uint64_t bottom) const
{
    for (const auto& region : semanticRegions()) {
        // An output that ends at the start of a row (D after the last line
        // feed) has nothing on that row.
        const std::uint64_t last =
            region.end.col == 0 && region.end.row > region.start.row ? region.end.row - 1 : region.end.row;
        if (region.kind == SemanticZoneKind::Output && region.available && region.start.row <= bottom && last >= top) {
            return region.id;
        }
    }
    return std::nullopt;
}

std::string Terminal::promptClickInput(int col, int row) const
{
    const Screen& screen = *m_active;
    // As kitty (screen_cursor_at_a_shell_prompt): the cursor shows, on the
    // main screen.
    if (m_semanticZone == SemanticZone::Output || m_modes.altScreen || !m_modes.cursorVisible
        || screen.viewportOffset() != 0 || m_modes.mouseTracking != MouseTracking::None || col < 0 || col >= cols()
        || row < 0 || row >= rows()) {
        return {};
    }
    const auto& cur = screen.cursor;
    // Only on the prompt's own lines: from where it starts to the bottom.
    // With no prompt start on the screen at or above the cursor, the cursor
    // may be in a program that reads its input (cat, ssh) and that a
    // cursor key would reach: nothing goes, as in kitty.
    int promptRow = cur.y;
    while (promptRow >= 0 && !screen.row(promptRow).promptStart) {
        --promptRow;
    }
    if (promptRow < 0 || row < promptRow) {
        return {};
    }
    if (m_promptClicks != PromptClicks::Keys) {
        // y relative to the secondary prompt when it starts on or above the
        // click, else to the primary prompt; 0 is the top line. Unsigned:
        // the mark's row can be any id that a replica got.
        int top = promptRow;
        if (m_promptClicks == PromptClicks::Relative && m_secondaryPrompt.valid) {
            const std::uint64_t base = screen.rowsDropped() + screen.historySize();
            const std::uint64_t mark = m_secondaryPrompt.row;
            if (mark >= base + std::uint64_t(promptRow) && mark <= base + std::uint64_t(row))
                top = int(mark - base);
        }
        const int y = m_promptClicks == PromptClicks::Absolute ? row + 1 : row - top;
        char buf[64];
        const int n = std::snprintf(buf, sizeof buf, "\x1b[<0;%d;%dM\x1b[<0;%d;%dm", col + 1, y, col + 1, y);
        return std::string(buf, std::size_t(n));
    }
    // As many cursor keys as characters between the cursor and the click:
    // a line editor moves by character, not by cell. A row's text ends where
    // a wrapped row runs on into the next, or after the last character of a
    // row that ends in a line break, and the break is one more character.
    const auto contentEnd = [&screen, this](int y) {
        const auto& r = screen.row(y);
        if (r.wrapped)
            return cols();
        int end = cols();
        while (end > 0 && r.at(end - 1).codepoint() == 0)
            --end;
        return end;
    };
    const auto characters = [&screen](int y, int from, int to) {
        long n = 0;
        for (int x = std::max(0, from); x < to; ++x)
            n += screen.row(y).at(x).isTail() ? 0 : 1;
        return n;
    };
    // Counted from the earlier position to the later one, in reading order.
    const bool forward = row > cur.y || (row == cur.y && col > cur.x);
    int fromX = cur.x, fromY = cur.y, toX = col, toY = row;
    if (!forward) {
        std::swap(fromX, toX);
        std::swap(fromY, toY);
    }
    if (!screen.row(toY).wrapped)
        toX = std::min(toX, std::max(contentEnd(toY), toY == cur.y ? cur.x : 0));
    long delta = 0;
    for (int y = fromY; y <= toY; ++y) {
        delta += characters(y, y == fromY ? fromX : 0, y == toY ? toX : contentEnd(y));
        if (y < toY && !screen.row(y).wrapped)
            ++delta;
    }
    if (!forward)
        delta = -delta;
    if (delta == 0 || std::labs(delta) > long(cols()) * rows()) {
        return {};
    }
    std::string one;
    if (m_promptSpecialKey) {
        // kitty's special key, which its fish integration binds to moving
        // one character: key code 1, with no modifier for right.
        one = delta < 0 ? "\x1b[1;1u" : "\x1b[1u";
    } else {
        KeyEvent ev;
        ev.key = delta < 0 ? Key::Left : Key::Right;
        one = encodeKey(ev, m_modes);
    }
    std::string out;
    out.reserve(one.size() * std::size_t(std::labs(delta)));
    for (long i = 0; i < std::labs(delta); ++i)
        out += one;
    return out;
}

void Terminal::semanticPrompt(std::string_view args)
{
    // OSC 133 ; <kind> [; key=value ...]
    const char kind = args.empty() ? '\0' : args[0];
    PromptClicks clicks = PromptClicks::Keys;
    bool specialKey = false;
    bool secondary = false;
    bool commandGiven = false;
    std::size_t pos = args.find(';');
    while (pos != std::string_view::npos) {
        const auto next = args.find(';', pos + 1);
        const std::string_view opt = args.substr(pos + 1, next == std::string_view::npos ? next : next - pos - 1);
        if (opt == "redraw=0") {
            m_shellRedrawsPrompt = false;
        } else if (opt == "redraw=1") {
            m_shellRedrawsPrompt = true;
        } else if (opt == "click_events=1") {
            clicks = PromptClicks::Absolute;
        } else if (opt == "click_events=2") {
            clicks = PromptClicks::Relative;
        } else if (opt == "special_key=1") {
            specialKey = true;
        } else if (opt == "k=s") {
            secondary = true;
        } else if (opt.starts_with("cmdline_url=") || opt.starts_with("cmdline=")) {
            // A command line too long to keep goes alone: the mark still
            // counts, and C falls back to the text typed after B.
            const bool encoded = opt[7] == '_';
            // A quoted command line (bash's %q) can hold a ';' of its own,
            // as "\;": it runs to the end of the OSC. The shells send it
            // last. A URL encodes its ';'.
            const std::string_view value = encoded ? opt.substr(12) : args.substr(pos + 1 + 8);
            commandGiven = true;
            if (value.size() > MaxCommandLine) {
                m_explicitCommand.reset();
            } else {
                m_explicitCommand = withoutControls(encoded ? percentDecode(value) : shellUnquote(value));
            }
            if (!encoded)
                break;
        }
        pos = next;
    }
    if ((kind == 'A' || kind == 'P') && secondary) {
        continuationPrompt();
        return;
    }
    switch (kind) {
    case 'A': // prompt start
    case 'N': { // new command: prompt start after implicitly finishing the last one
        // Shells send A again each time they draw the same prompt again (a
        // resize, Ctrl+L, an async prompt segment), with no C or D between:
        // that prompt goes on, with its region and its id. N ends the last
        // command by itself: it always starts a new prompt.
        const bool fresh = kind == 'N' || promptIsNew();
        if (m_commandRunning) {
            m_outputEnd = cursorMark();
            finishCommand(-1); // no D: the exit code is unknown
        }
        m_inputStart = {}; // a C without a B in this cycle has no typed command
        if (!commandGiven) {
            m_explicitCommand.reset(); // nor one a shell reported (OSC 633 E) in the last
        }
        backAtPrompt();
        if (fresh) {
            ++m_lastPromptId;
            m_promptRegionId = beginSemanticRegion(SemanticZoneKind::Prompt);
        } else if (!m_modes.altScreen) {
            // The prompt drawn again starts here. The input that it had
            // comes again after its next B.
            if (!m_semanticRegions.empty() && m_semanticRegions.back().open
                && m_semanticRegions.back().kind == SemanticZoneKind::Input
                && m_semanticRegions.back().id > m_promptRegionId) {
                m_semanticRegions.pop_back();
            }
            if (!m_semanticRegions.empty() && m_semanticRegions.back().id == m_promptRegionId) {
                SemanticRegion& region = m_semanticRegions.back();
                const Mark mark = cursorMark();
                region.start = region.end = {mark.row, mark.col};
                region.open = true;
                m_semanticRegionsLastRow = std::max(m_semanticRegionsLastRow, mark.row);
            } else {
                // Its region went (scrolled out, evicted): a new region,
                // for the same prompt.
                m_promptRegionId = beginSemanticRegion(SemanticZoneKind::Prompt);
            }
        }
        m_shellMarked = true;
        m_semanticZone = SemanticZone::Prompt;
        m_promptClicks = clicks;
        m_promptSpecialKey = specialKey;
        m_secondaryPrompt = {};
        m_continuation = false;
        if (!m_modes.altScreen) {
            m_active->row(cursor().y).promptStart = true;
            ++m_rowMarks;
        }
        break;
    }
    case 'P': // a part of the prompt (k=i, k=r, k=c)
        // Only a shell that sends no A starts a prompt with it, from the
        // output of a command, as A starts one. A right prompt (k=r) drawn
        // after the input mark leaves the cursor in it.
        if (m_commandRunning || m_semanticZone != SemanticZone::Output)
            break;
        if (promptIsNew()) {
            backAtPrompt();
            ++m_lastPromptId;
        }
        m_promptRegionId = beginSemanticRegion(SemanticZoneKind::Prompt);
        m_shellMarked = true;
        m_semanticZone = SemanticZone::Prompt;
        // The row of the prompt, as for A: jumps to prompts, clicks that
        // move the cursor and a resize that keeps the prompt find it.
        if (!m_modes.altScreen) {
            m_active->row(cursor().y).promptStart = true;
            ++m_rowMarks;
        }
        break;
    case 'B': // prompt end, user input begins
        beginSemanticRegion(SemanticZoneKind::Input);
        m_shellMarked = true;
        m_semanticZone = SemanticZone::Input;
        m_promptRedrawPending = false;
        if (!m_modes.altScreen) {
            m_inputStart = cursorMark();
        }
        break;
    case 'C': { // command output begins
        m_outputRegionId = beginSemanticRegion(SemanticZoneKind::Output);
        m_semanticZone = SemanticZone::Output;
        m_promptClicks = PromptClicks::Keys;
        m_promptSpecialKey = false;
        m_secondaryPrompt = {};
        m_continuation = false;
        m_promptRedrawPending = false;
        m_commandSincePrompt = true;
        std::optional<std::string> reported = std::exchange(m_explicitCommand, std::nullopt);
        // The command line the shell reported, else what was typed between
        // B and here. On the alternate screen, where a killed full-screen
        // program left the shell, the command runs too: only its rows are
        // not the primary screen's, so it has no output to read and no
        // typed text.
        std::string command = reported                 ? std::move(*reported)
            : m_inputStart.valid && !m_modes.altScreen ? textBetween(m_inputStart, cursorMark())
                                                       : std::string{};
        m_inputStart = {};
        while (!command.empty() && (command.back() == '\n' || command.back() == ' ')) {
            command.pop_back();
        }
        m_outputStart = m_modes.altScreen ? Mark{} : cursorMark();
        m_outputEnd = {};
        m_commandRunning = true;
        m_host.commandStarted(command);
        break;
    }
    case 'D': { // command finished, D ; exit-code
        m_endSincePrompt = true;
        m_promptRedrawPending = false;
        int code = -1;
        if (args.size() > 2 && args[1] == ';') {
            const std::string_view rest = args.substr(2);
            const auto end = rest.find(';');
            std::from_chars(rest.data(), rest.data() + (end == std::string_view::npos ? rest.size() : end), code);
            code = std::max(code, -1); // a negative code is no code: the host hears -1
        }
        // Also while a full-screen program still has the alternate screen
        // (it was killed): the marks are on the primary screen either way.
        // A D with no command (Enter on an empty line) leaves the shell at
        // its prompt.
        if (m_commandRunning) {
            m_semanticZone = SemanticZone::Output;
            m_outputEnd = cursorMark();
            closeSemanticRegion();
            // The code is the output's, also when a program's marks opened
            // another region in it since.
            for (auto it = m_semanticRegions.rbegin(); it != m_semanticRegions.rend() && m_outputRegionId; ++it) {
                if (it->id == m_outputRegionId) {
                    if (it->open) {
                        it->end = {m_outputEnd.row, m_outputEnd.col};
                        it->open = false;
                    }
                    if (code >= 0)
                        it->exitCode = code;
                    break;
                }
            }
            finishCommand(code);
        }
        break;
    }
    default:
        break;
    }
}

void Terminal::backAtPrompt()
{
    // Back at the shell: whatever a program reported in flight is over. An
    // iTerm2 file in parts goes on over one prompt: a job in the background
    // (imgcat &) still sends it while the shell shows its prompt. A second
    // prompt with no part since the first means the sender is gone (an
    // interrupted imgcat): its data is given back. Only a prompt after a
    // command counts: a prompt drawn again has no C before it. A D alone is
    // no command either: Afterglow's bash and zsh integration sends one after
    // each command, also after Enter on an empty line.
    if (m_iterm2Receiving && m_commandSincePrompt) {
        if (m_iterm2PromptSincePart) {
            endITerm2Multipart();
        } else {
            m_iterm2PromptSincePart = true;
        }
    }
    m_commandSincePrompt = false;
    m_endSincePrompt = false;
    if (m_programStatus.endActivity()) {
        m_host.programStatusChanged();
    }
}

void Terminal::continuationPrompt()
{
    // The secondary (PS2) prompt of the command line being typed: no new
    // prompt, so the typed command, the prompt mark and the click settings
    // stay. Only click_events=2 needs where it starts. The shell has drawn
    // it: a prompt that waited for its repaint after a resize has it.
    if (m_commandRunning)
        return;
    // The mark is of the primary screen's rows, as the clicks read them.
    if (!m_modes.altScreen)
        m_secondaryPrompt = cursorMark();
    m_continuation = true;
    m_promptRedrawPending = false;
    m_shellMarked = true;
    if (m_semanticZone == SemanticZone::Output)
        m_semanticZone = SemanticZone::Prompt;
}

void Terminal::vscodeShellIntegration(std::string_view args)
{
    // VS Code's OSC 633: A to D as OSC 133, E the command line (escaped, then
    // a nonce), P properties.
    const char kind = args.empty() ? '\0' : args[0];
    const std::string_view rest = args.size() > 2 ? args.substr(2) : std::string_view{};
    auto unescape = [](std::string_view in) {
        std::string out;
        for (std::size_t i = 0; i < in.size(); ++i) {
            if (in[i] == '\\' && i + 1 < in.size()) {
                if (in[i + 1] == '\\') {
                    out += '\\';
                    ++i;
                    continue;
                }
                const int hi = in[i + 1] == 'x' && i + 3 < in.size() ? hexDigit(in[i + 2]) : -1;
                const int lo = hi >= 0 ? hexDigit(in[i + 3]) : -1;
                if (lo >= 0) {
                    out += char(hi * 16 + lo);
                    i += 3;
                    continue;
                }
            }
            out += in[i];
        }
        return out;
    };
    switch (kind) {
    case 'A':
    case 'B':
    case 'C':
    case 'D':
        semanticPrompt(args);
        break;
    case 'E':
        m_explicitCommand = withoutControls(unescape(rest.substr(0, rest.find(';'))));
        break;
    case 'F': // the continuation prompt starts; G, its end, and H and I, a right prompt, change nothing
        continuationPrompt();
        break;
    case 'P':
        if (rest.starts_with("Cwd=")) {
            setWorkingDirectory(unescape(rest.substr(4)));
        }
        break;
    default:
        break;
    }
}

void Terminal::setWorkingDirectory(std::string_view path)
{
    // A cut path or one with control bytes names another directory: both are
    // refused whole. Shells repeat it at every prompt; the host hears changes.
    if (path.size() > MaxWorkingDirectory || path == m_cwd || std::any_of(path.begin(), path.end(), [](char c) {
            return (unsigned char)c < 0x20 || c == 0x7F;
        })) {
        return;
    }
    m_cwd.assign(path);
    m_host.workingDirectoryChanged(m_cwd);
}

void Terminal::iterm2(std::string_view args, bool bel)
{
    // OSC 1337 ; Key=Value. https://iterm2.com/documentation-escape-codes.html
    const auto eq = args.find('=');
    const std::string_view key = args.substr(0, eq);
    const std::string_view value = eq == std::string_view::npos ? std::string_view{} : args.substr(eq + 1);
    if (key == "MultipartFile") {
        // A new file ends an earlier one that never ended, also when this
        // one is refused. Arguments too long to be real are refused, not cut.
        endITerm2Multipart();
        if (value.size() > MaxITerm2Args) {
            return;
        }
        detail::ITerm2File file;
        detail::parseITerm2Args(value, file);
        m_iterm2Receiving = true;
        if (!file.inlineImage) {
            // A download streams to the host, part by part.
            beginDownload(file.name, file.size, true);
            return;
        }
        m_iterm2Args.assign(value);
        return;
    }
    if (key != "File" && key != "FilePart" && value.size() > 65536)
        return;
    if (key == "File") {
        const auto colon = value.find(':');
        if (colon != std::string_view::npos) {
            iterm2File(value.substr(0, colon), value.substr(colon + 1));
        }
    } else if (key == "FilePart") {
        if (m_iterm2Receiving && m_download.active && m_download.multipart) {
            downloadBase64(value);
            m_iterm2PromptSincePart = false;
        } else if (m_iterm2Receiving) {
            // An image's parts, up to 96 MiB: past that, give it back. A
            // download whose stream is gone (no arguments kept) ends too.
            if (m_iterm2Args.empty() || m_iterm2Data.size() + value.size() > MaxITerm2Base64) {
                endITerm2Multipart();
            } else {
                m_iterm2Data.append(value);
                m_iterm2PromptSincePart = false;
            }
        }
    } else if (key == "FileEnd") {
        if (m_iterm2Receiving) {
            m_iterm2Receiving = false;
            if (m_download.active && m_download.multipart) {
                endDownload(true);
            } else {
                iterm2File(m_iterm2Args, m_iterm2Data);
            }
            endITerm2Multipart();
        }
    } else if (key == "RequestUpload") {
        // format=tgz;version=BASE64 (the program's tar --version). iTerm2
        // sends tgz alone. Another format, or a host that cannot ask, gets
        // no answer: Ctrl+C, iTerm2's answer to a cancel, is a signal to
        // the foreground job, which output must not be able to send. Only a
        // person who cancels the host's question sends it (the host).
        std::string_view format = "tgz";
        for (std::size_t at = 0; at <= value.size();) {
            const std::size_t end = std::min(value.find(';', at), value.size());
            const std::string_view item = value.substr(at, end - at);
            if (item.starts_with("format="))
                format = item.substr(7);
            at = end + 1;
        }
        if (format == "tgz")
            m_host.uploadRequested();
    } else if (key == "SetUserVar") {
        const auto eq2 = value.find('=');
        if (eq2 != std::string_view::npos && eq2 > 0 && eq2 <= ITerminalHost::MaxUserVarName) {
            m_host.userVarChanged(value.substr(0, eq2), base64Decode(value.substr(eq2 + 1)));
        }
    } else if (key == "CurrentDir") {
        setWorkingDirectory(value);
    } else if (key == "ClearScrollback") {
        m_primary->clearHistory();
        dropGoneImages(m_graphics[0], *m_primary);
    } else if (key == "ReportCellSize") {
        char buf[96];
        std::snprintf(buf, sizeof buf, "\x1b]1337;ReportCellSize=%d.0;%d.0;1.0%s", m_cellHeight, m_cellWidth,
                      bel ? "\x07" : "\x1b\\");
        reply(buf);
    } else if (key == "SetMark") {
        if (!m_modes.altScreen) {
            m_active->row(cursor().y).promptStart = true;
            ++m_rowMarks;
        }
    } else if (key == "RemoteHost") {
        if (m_contexts.setRemoteHost(value)) {
            m_host.contextChanged();
        }
    } else if (key == "Copy") {
        // Copy=:<base64>, as an OSC 52 write.
        m_host.clipboardWrite("c", value.starts_with(':') ? value.substr(1) : value);
    } else if (key == "RequestAttention") {
        if (value != "no") {
            m_host.bell();
        }
    } else if (key == "CursorShape") {
        // 0 block, 1 bar, 2 underline, as DECSCUSR's steady shapes.
        setCursorStyle(value == "1" ? 6 : value == "2" ? 4 : 2);
    }
    // StealFocus, SetBadgeFormat, SetProfile, ShellIntegrationVersion and the
    // rest are not for afterglow to act on.
}

void Terminal::endITerm2Multipart()
{
    if (m_download.active && m_download.multipart) {
        endDownload(false);
    }
    m_iterm2Receiving = false;
    m_iterm2Args.clear();
    std::string().swap(m_iterm2Data);
    m_iterm2PromptSincePart = false;
}

void Terminal::iterm2File(std::string_view args, std::string_view base64)
{
    detail::ITerm2File file;
    detail::parseITerm2Args(args, file);
    if (!file.inlineImage) {
        // Downloads stream (oscHead, MultipartFile). This one came whole: its
        // arguments passed the head's 4 KiB, which no real file needs.
        return;
    }
    // A quota of 0 keeps no image: the decode would be for nothing.
    if (m_cellWidth <= 0 || m_cellHeight <= 0 || m_options.graphicsQuota == 0)
        return;
    // Each frame of an animation (GIF, WebP, APNG), as iTerm2 and WezTerm play
    // it. The decode is at the natural size, before width= and height= shrink
    // it: it gets at least the default quota, so that a large photo shown
    // small still shows with a low quota. The quota bounds what is kept.
    std::vector<ImageFrame> frames;
    std::vector<std::uint32_t> delays;
    const std::size_t decodeBudget = std::max(m_options.graphicsQuota, GraphicsStore::DefaultQuota);
    if (!m_host.decodeImageFrames(base64Decode(base64), decodeBudget, frames, delays) || frames.empty()
        || delays.size() != frames.size()) {
        return;
    }
    const std::uint32_t naturalWidth = frames.front().width;
    const std::uint32_t naturalHeight = frames.front().height;
    for (const ImageFrame& f : frames) {
        if (f.width == 0 || f.height == 0 || f.width != naturalWidth || f.height != naturalHeight
            || f.rgba.size() != std::size_t(f.width) * f.height * 4) {
            return;
        }
    }
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    if (!detail::iterm2ImageSize(file, naturalWidth, naturalHeight, m_cellWidth, m_cellHeight, cols(), rows(), width,
                                 height)) {
        return;
    }
    // Stored at its natural size, shrunk only: an enlargement is drawn by the
    // renderer at the display size, so it costs no quota and stays sharp.
    for (ImageFrame& f : frames)
        f = detail::scaleFrame(f, std::min(width, f.width), std::min(height, f.height));
    // An animation stops at the last frame that fits the quota once shrunk.
    std::size_t kept = 0;
    std::size_t bytes = 0;
    while (kept < frames.size() && bytes + frames[kept].byteSize() <= m_options.graphicsQuota) {
        bytes += frames[kept++].byteSize();
    }
    if (kept == 0)
        return;
    frames.resize(kept);
    delays.resize(kept);
    // A frame of 10 ms or less shows for 100 ms, as browsers and iTerm2 play
    // an animated GIF, and also a WebP or APNG one: old GIFs count on that.
    // A still image has no time.
    if (frames.size() > 1) {
        for (std::uint32_t& delay : delays)
            delay = delay <= 10 ? 100 : delay;
    }
    Cursor& cur = cursor();
    const int cellsWide = int((width + std::uint32_t(m_cellWidth) - 1) / std::uint32_t(m_cellWidth));
    const int cellsHigh = int((height + std::uint32_t(m_cellHeight) - 1) / std::uint32_t(m_cellHeight));
    const int col = cur.x;
    const int row = cur.y;
    m_graphics[m_modes.altScreen ? 1 : 0].addInternalImage(std::move(frames), std::move(delays), *m_active, row, col,
                                                           m_cellWidth, m_cellHeight, width, height);
    if (file.doNotMoveCursor) {
        return;
    }
    // To the last row the image covers (scrolling as needed), right of it.
    for (int i = 0; i < std::min(cellsHigh - 1, rows() * 2); ++i) {
        index();
    }
    cur.x = std::min(col + cellsWide, cols() - 1);
    cur.pendingWrap = col + cellsWide >= cols();
    clampToLine();
}

std::optional<std::size_t> Terminal::redrawablePromptStart() const
{
    if (!m_shellRedrawsPrompt || m_semanticZone == SemanticZone::Output) {
        return std::nullopt;
    }
    // Only a prompt start on screen counts. A shell that sends A but never C
    // would otherwise leave a stale mark far up whose rows we must not blank.
    const Screen& scr = *m_primary;
    // At a secondary prompt the shell draws that one again, not the lines
    // that it accepted before it: those reflow as any output.
    if (m_secondaryPrompt.valid) {
        const long long at = scr.absoluteIndexOf(m_secondaryPrompt.row);
        const auto top = static_cast<long long>(scr.historySize());
        if (at >= top && at <= top + scr.cursor.y)
            return std::size_t(at);
    }
    for (int y = scr.cursor.y; y >= 0; --y) {
        if (scr.row(y).promptStart) {
            return scr.historySize() + std::size_t(y);
        }
    }
    return std::nullopt;
}

void Terminal::pushColors(int slot)
{
    // A plain push stores at the level and raises it; a slot (1-10) is
    // stored without pushing.
    const std::size_t index = slot <= 0 ? m_colorLevel : std::size_t(slot) - 1;
    if (index >= MaxColorStack) {
        return;
    }
    m_colorSlots[index] =
        SavedColors{m_palette,     m_defaultFg,   m_defaultBg,      m_cursorColor,    m_hasCursorColor,
                    m_selectionFg, m_selectionBg, m_hasSelectionFg, m_hasSelectionBg, m_protocolColors};
    if (slot <= 0) {
        ++m_colorLevel;
    }
}

void Terminal::popColors(int slot)
{
    // A plain pop restores the slot below the level and lowers it; a slot
    // (1-10) is restored without popping.
    if (slot <= 0 && m_colorLevel == 0) {
        return;
    }
    const std::size_t index = slot <= 0 ? m_colorLevel - 1 : std::size_t(slot) - 1;
    if (index >= MaxColorStack || !m_colorSlots[index]) {
        return;
    }
    const SavedColors& from = *m_colorSlots[index];
    m_palette = from.palette;
    m_defaultFg = from.foreground;
    m_defaultBg = from.background;
    m_cursorColor = from.cursor;
    m_hasCursorColor = from.hasCursor;
    m_selectionFg = from.selectionFg;
    m_selectionBg = from.selectionBg;
    m_hasSelectionFg = from.hasSelectionFg;
    m_hasSelectionBg = from.hasSelectionBg;
    m_protocolColors = from.protocol;
    if (slot <= 0) {
        m_colorSlots[index].reset();
        --m_colorLevel;
    }
    if (m_modes.themeReports) {
        reportTheme(false); // XTPOPCOLORS may bring back another background
    }
}

void Terminal::clearColorStack()
{
    m_colorSlots = {};
    m_colorLevel = 0;
}

void Terminal::syncPointerShape()
{
    // The host hears the shape in effect only when it changes: setting the
    // same name, or an unsupported one, is common and costs it a cursor change.
    const auto& stack = m_pointerStacks[m_modes.altScreen ? 1 : 0];
    const std::string_view shape = stack.empty() ? std::string_view{} : stack.back();
    if (shape == m_reportedPointerShape) {
        return;
    }
    m_reportedPointerShape.assign(shape);
    m_host.pointerShapeChanged(shape);
}

void Terminal::pointerShape(std::string_view command, bool bel)
{
    static constexpr std::string_view names[] = {
        "alias",    "cell",        "copy",       "crosshair", "default",       "e-resize",  "ew-resize",
        "grab",     "grabbing",    "help",       "move",      "n-resize",      "ne-resize", "nesw-resize",
        "no-drop",  "not-allowed", "ns-resize",  "nw-resize", "nwse-resize",   "pointer",   "progress",
        "s-resize", "se-resize",   "sw-resize",  "text",      "vertical-text", "w-resize",  "wait",
        "zoom-in",  "zoom-out",    "col-resize", "row-resize"};
    char operation = '=';
    if (!command.empty() && std::string_view("=<>?").find(command.front()) != std::string_view::npos) {
        operation = command.front();
        command.remove_prefix(1);
    }
    auto& stack = m_pointerStacks[m_modes.altScreen ? 1 : 0];
    if (operation == '<') {
        if (!stack.empty())
            stack.pop_back();
    } else {
        std::string answer;
        for (std::size_t start = 0; start <= command.size();) {
            const auto end = command.find(',', start);
            const auto name = command.substr(start, end == std::string_view::npos ? end : end - start);
            const bool supported = std::find(std::begin(names), std::end(names), name) != std::end(names);
            if (operation == '?') {
                if (start)
                    answer += ',';
                if (name == "__current__")
                    answer += stack.empty() || stack.back().empty() ? "0" : stack.back();
                else if (name == "__default__" || name == "__grabbed__")
                    answer += "text";
                else
                    answer += supported ? '1' : '0';
            } else if (supported || (operation == '=' && name.empty())) {
                if (operation == '=' && !stack.empty())
                    stack.back() = name;
                else {
                    if (stack.size() == 32)
                        stack.erase(stack.begin());
                    stack.emplace_back(name);
                }
            }
            if (end == std::string_view::npos)
                break;
            start = end + 1;
        }
        if (operation == '?') {
            reply("\x1b]22;" + answer + (bel ? "\x07" : "\x1b\\"));
            return;
        }
    }
    syncPointerShape();
}

void Terminal::oscColorControl(std::string_view args, bool bel)
{
    std::string response;
    auto append = [&](std::string_view key, const Rgb* color, std::optional<double> opacity = std::nullopt) {
        response += ';';
        response += key;
        response += '=';
        if (color) {
            char buffer[80];
            std::snprintf(buffer, sizeof buffer, "rgb:%02x/%02x/%02x", color->r, color->g, color->b);
            response += buffer;
            if (opacity) {
                // As %.6g, but with a '.' in every locale.
                const auto written =
                    std::to_chars(buffer, buffer + sizeof buffer, *opacity, std::chars_format::general, 6);
                response += '@';
                response.append(buffer, written.ptr);
            }
        }
    };
    const auto defaults = buildPalette(m_options.basePalette);
    for (std::size_t start = 0; start <= args.size();) {
        const auto end = args.find(';', start);
        const auto field = args.substr(start, end == std::string_view::npos ? end : end - start);
        start = end == std::string_view::npos ? args.size() + 1 : end + 1;
        if (field.empty()) {
            continue;
        }
        const auto equal = field.find('=');
        const auto key = field.substr(0, equal);
        const bool reset = equal == std::string_view::npos;
        const auto value = reset ? std::string_view{} : field.substr(equal + 1);
        const bool query = value == "?";
        const auto at = value.find('@');
        // Parsed only for a key that sets a colour: a query, a reset or an
        // unknown key has no use for it, and an OKLCH value costs a gamut
        // search.
        Rgb parsed;
        const auto valid = [&] {
            return parseColorSpec(value.substr(0, at), parsed);
        };
        int number = -1;
        const auto numeric = std::from_chars(key.data(), key.data() + key.size(), number);
        if (numeric.ec == std::errc{} && numeric.ptr == key.data() + key.size() && number >= 0 && number < 256) {
            if (query) {
                append(key, &m_palette[std::size_t(number)]);
            } else if (reset) {
                m_palette[std::size_t(number)] = defaults[std::size_t(number)];
            } else if (valid()) {
                m_palette[std::size_t(number)] = parsed;
            }
            continue;
        }
        if (key == "foreground" || key == "background") {
            auto& target = key == "foreground" ? m_defaultFg : m_defaultBg;
            if (query) {
                append(key, &target);
            } else if (reset || value.empty()) {
                target = key == "foreground" ? m_options.defaultForeground : m_options.defaultBackground;
            } else if (valid()) {
                target = parsed;
            }
            continue;
        }
        if (key == "cursor" || key == "selection_foreground" || key == "selection_background") {
            Rgb& target = key == "cursor"       ? m_cursorColor
                : key == "selection_foreground" ? m_selectionFg
                                                : m_selectionBg;
            bool& has = key == "cursor"         ? m_hasCursorColor
                : key == "selection_foreground" ? m_hasSelectionFg
                                                : m_hasSelectionBg;
            bool& dynamic = key == "cursor"     ? m_protocolColors.cursorDynamic
                : key == "selection_foreground" ? m_protocolColors.selectionFgDynamic
                                                : m_protocolColors.selectionBgDynamic;
            if (query) {
                append(key,
                       key == "cursor"                     ? cursorColor()
                           : key == "selection_foreground" ? selectionForeground()
                                                           : selectionBackground());
            } else if (reset || value.empty()) {
                has = false;
                dynamic = !reset;
            } else if (valid()) {
                target = parsed;
                has = true;
                dynamic = false;
            }
            continue;
        }
        if (key == "cursor_text" || key == "visual_bell") {
            auto& target = key == "cursor_text" ? m_protocolColors.cursorText : m_protocolColors.bell;
            if (query) {
                append(key, key == "cursor_text" ? cursorTextColor() : visualBellColor());
            } else if (const bool set = !reset && !value.empty() && valid(); reset || value.empty() || set) {
                if (key == "cursor_text") {
                    m_protocolColors.cursorTextSet = !reset;
                }
                target = set ? std::optional<Rgb>(parsed) : std::nullopt;
            }
            continue;
        }
        constexpr std::string_view prefix = "transparent_background_color";
        if (key.size() == prefix.size() + 1 && key.starts_with(prefix) && key.back() >= '1' && key.back() <= '8') {
            auto& target = m_protocolColors.transparent[std::size_t(key.back() - '1')];
            if (query) {
                append(key, target ? &target->color : nullptr,
                       target ? std::optional<double>(target->opacity) : std::nullopt);
            } else if (reset || value.empty()) {
                target.reset();
            } else if (valid()) {
                double opacity = 1.0;
                if (at != std::string_view::npos) {
                    if (!parseNumber(value.substr(at + 1), opacity)) {
                        continue;
                    }
                    opacity = opacity < 0 ? -1.0 : std::clamp(opacity, 0.0, 1.0);
                }
                target = TransparentColor{parsed, opacity};
            }
            continue;
        }
        response += ";unknown=" + base64Encode(key, false);
    }
    if (!response.empty()) {
        reply("\x1b]21" + response + (bel ? "\x07" : "\x1b\\"));
    }
}

void Terminal::oscColor(int which, std::string_view spec, bool bel)
{
    // OSC 10;fg;bg;cursor: each further argument targets the next colour.
    std::size_t pos = 0;
    for (int target = which; target <= 12 && pos <= spec.size(); ++target) {
        const auto next = spec.find(';', pos);
        const std::string_view item = spec.substr(pos, next - pos);
        Rgb* dst = target == 10 ? &m_defaultFg : target == 11 ? &m_defaultBg : &m_cursorColor;
        if (item == "?") {
            const Rgb* configured = target == 12 ? cursorColor() : dst;
            const Rgb value = configured ? *configured : m_defaultFg;
            char prefix[8];
            const int n = std::snprintf(prefix, sizeof prefix, "%d;", target);
            reply(formatColorReply(std::string_view(prefix, std::size_t(n)), value, bel));
        } else if (Rgb c; parseColorSpec(item, c)) {
            *dst = c;
            if (target == 12) {
                m_hasCursorColor = true;
                m_protocolColors.cursorDynamic = false;
            }
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
}

void Terminal::oscPalette(std::string_view args, bool bel)
{
    std::size_t pos = 0;
    int answered = 0;
    while (pos < args.size()) {
        const auto s1 = args.find(';', pos);
        if (s1 == std::string_view::npos) {
            return;
        }
        const auto s2 = args.find(';', s1 + 1);
        const std::string_view idxStr = args.substr(pos, s1 - pos);
        const std::string_view spec = args.substr(s1 + 1, s2 == std::string_view::npos ? s2 : s2 - s1 - 1);
        int idx = -1;
        if (std::from_chars(idxStr.data(), idxStr.data() + idxStr.size(), idx).ec == std::errc{} && idx >= 0
            && idx < 256) {
            if (spec == "?") {
                // One reply each, so the queries of one sequence are bounded.
                // The sets after the last answered query still apply.
                if (answered < MaxRepliesPerSequence) {
                    ++answered;
                    char prefix[16];
                    const int n = std::snprintf(prefix, sizeof prefix, "4;%d;", idx);
                    reply(formatColorReply(std::string_view(prefix, std::size_t(n)), m_palette[std::size_t(idx)], bel));
                }
            } else if (Rgb c; parseColorSpec(spec, c)) {
                m_palette[std::size_t(idx)] = c;
            }
        }
        if (s2 == std::string_view::npos) {
            return;
        }
        pos = s2 + 1;
    }
}

namespace {

std::string toHex(std::string_view s)
{
    static constexpr char Digits[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        out.push_back(Digits[c >> 4]);
        out.push_back(Digits[c & 15]);
    }
    return out;
}

/// Hex pairs to bytes; nothing unless @p s is all hex digits, in pairs.
std::optional<std::string> fromHex(std::string_view s)
{
    if (s.size() % 2 != 0) {
        return std::nullopt;
    }
    std::string out;
    for (std::size_t i = 0; i < s.size(); i += 2) {
        const int hi = hexDigit(s[i]);
        const int lo = hexDigit(s[i + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        out.push_back(char(hi * 16 + lo));
    }
    return out;
}

/// Capabilities answered by XTGETTCAP, as terminfo would hold them (ESC as
/// a byte). An empty value marks a boolean capability.
const std::pair<std::string_view, std::string_view>* findCapability(std::string_view name)
{
    static const std::pair<std::string_view, std::string_view> Caps[] = {
        {"TN", "afterglow"},
        {"name", "afterglow"},
        {"Co", "256"},
        {"colors", "256"},
        {"RGB", "8/8/8"},
        {"Tc", ""},
        {"Su", ""},
        {"XT", ""},
        {"Smulx", "\x1b[4:%p1%dm"},
        {"Setulc", "\x1b[58:2::%p1%{65536}%/%d:%p1%{256}%/%{255}%&%d:%p1%{255}%&%d%;m"},
        {"Ss", "\x1b[%p1%d q"},
        {"Se", "\x1b[0 q"}, // DECSCUSR 0: back to the configured cursor
        {"Ms", "\x1b]52;%p1%s;%p2%s\x1b\\"},
        {"Sync", "\x1b[?2026%?%p1%{1}%-%tl%eh%;"},
        {"BE", "\x1b[?2004h"},
        {"BD", "\x1b[?2004l"},
        {"PS", "\x1b[200~"},
        {"PE", "\x1b[201~"},
        {"fe", "\x1b[?1004h"},
        {"fd", "\x1b[?1004l"},
        {"kxIN", "\x1b[I"},
        {"kxOUT", "\x1b[O"},
        {"setrgbf", "\x1b[38:2::%p1%d:%p2%d:%p3%dm"},
        {"setrgbb", "\x1b[48:2::%p1%d:%p2%d:%p3%dm"},
    };
    for (const auto& cap : Caps) {
        if (cap.first == name) {
            return &cap;
        }
    }
    return nullptr;
}

} // namespace

void Terminal::dcsDispatch(const Params& params, const Intermediates& inter, std::uint8_t final, std::string_view data)
{
    m_lastX = -1;
    if (m_modes.vt52) {
        return;
    }
    if (inter.marker == 0 && inter.count == 0 && final == 'q') {
        sixel(params, data);
        return;
    }
    if (inter.marker == '=' && inter.count == 0 && final == 's') {
        // The older form of synchronized updates: 1 begins, 2 ends.
        if (params.at(0) == 1 || params.at(0) == 2) {
            setSynchronizedOutput(params.at(0) == 1);
        }
        return;
    }
    if (inter.count != 1 || final != 'q') {
        return;
    }
    if (inter.bytes[0] == '+') {
        // XTGETTCAP: each requested name gets its own reply, up to a limit.
        // A name goes back into the program's input, so only a well-formed
        // hex name is echoed: DCS data can carry control bytes, and a line
        // break there would reach the shell as typed input.
        std::size_t pos = 0;
        for (int answered = 0; pos <= data.size() && answered < MaxRepliesPerSequence; ++answered) {
            const auto semi = data.find(';', pos);
            const std::string_view hexName = data.substr(pos, semi == std::string_view::npos ? semi : semi - pos);
            const std::optional<std::string> name =
                hexName.size() <= MaxCapabilityHex ? fromHex(hexName) : std::nullopt;
            const auto* cap = name ? findCapability(*name) : nullptr;
            std::string r;
            if (cap) {
                r = "\x1bP1+r" + std::string(hexName);
                if (!cap->second.empty()) {
                    r += '=' + toHex(cap->second);
                }
            } else if (name) {
                r = "\x1bP0+r" + std::string(hexName);
            } else {
                r = "\x1bP0+r";
            }
            r += "\x1b\\";
            reply(r);
            if (semi == std::string_view::npos) {
                break;
            }
            pos = semi + 1;
        }
        return;
    }
    if (inter.bytes[0] == '$') {
        // DECRQSS: report a setting as the sequence that would set it.
        std::string value;
        if (data == "m") {
            value = sgrParameters(cursor().pen, true);
            value += 'm';
        } else if (data == "r") {
            value = std::to_string(m_margins.top + 1) + ';' + std::to_string(m_margins.bottom + 1) + 'r';
        } else if (data == "s") {
            value = std::to_string(m_margins.left + 1) + ';' + std::to_string(m_margins.right + 1) + 's';
        } else if (data == "\"q") {
            value = cursor().pen.has(Attr::Protected) && m_protection == Protection::Dec ? "1\"q" : "0\"q";
        } else if (data == "\"p") {
            value = std::to_string(60 + m_conformance) + ";1\"p";
        } else if (data == "*x") {
            value = std::to_string(m_attributeChangeExtent) + "*x";
        } else if (data == "$}") {
            value = "0$}"; // the main display is active
        } else if (data == "$~") {
            value = "0$~"; // no status line
        } else if (data == "t") {
            value = std::to_string(rows()) + 't';
        } else if (data == "*|") {
            value = std::to_string(rows()) + "*|";
        } else if (data == "$|") {
            value = std::to_string(cols()) + "$|";
        } else if (data == ">0m" || data == ">1m" || data == ">2m" || data == ">4m") {
            const int resource = data[1] - '0';
            const int level = resource == 4 ? m_modes.modifyOtherKeys : resource == 0 ? 0 : 2;
            value = ">" + std::to_string(resource) + ";" + std::to_string(level) + "m";
        } else if (data == " q") {
            value = std::to_string(cursorStyleNumber()) + " q";
        }
        reply(value.empty() ? std::string("\x1bP0$r\x1b\\") : "\x1bP1$r" + value + "\x1b\\");
    }
}

void Terminal::apcDispatch(std::string_view payload)
{
    m_lastX = -1;
    if (m_modes.vt52 || payload.empty() || payload[0] != 'G') {
        return;
    }
    GraphicsStore::Context ctx{
        *m_active,
        m_host,
        m_cellWidth,
        m_cellHeight,
        [this](std::string_view bytes) {
            reply(bytes);
        },
        [this] {
            index();
        },
    };
    m_graphics[m_modes.altScreen ? 1 : 0].handle(payload.substr(1), ctx);
}

std::uint64_t Terminal::advanceAnimations(std::uint64_t nowMs)
{
    std::uint64_t next = 0;
    if (m_graphics[m_modes.altScreen ? 1 : 0].advanceAnimations(*m_active, m_cellWidth, m_cellHeight, nowMs, next)) {
        touchImages();
    }
    return next;
}

void Terminal::setExtraCursors(const Params& p)
{
    if (!p.given(0)) {
        reply("\x1b[>1;2;3;29;30;40;100;101 q");
        return;
    }
    const int shape = p.at(0);
    if (shape == 30 || shape == 40) {
        if (!p.given(1) || p.isSub(1)) {
            return;
        }
        ExtraCursorColor value;
        const int space = p.at(1);
        if ((space == 0 || space == 1) && p.count == 2) {
            value.mode = space ? ExtraCursorColor::Mode::Reverse : ExtraCursorColor::Mode::Main;
        } else if (space == 2 && p.count == 5 && p.isSub(2) && p.isSub(3) && p.isSub(4) && p.given(2) && p.given(3)
                   && p.given(4) && p.at(2) <= 255 && p.at(3) <= 255 && p.at(4) <= 255) {
            value.mode = ExtraCursorColor::Mode::Rgb;
            value.color = Color::rgb(p.at(2), p.at(3), p.at(4));
        } else if (space == 5 && p.count == 3 && p.isSub(2) && p.given(2) && p.at(2) <= 255) {
            value.mode = ExtraCursorColor::Mode::Palette;
            value.color = Color::palette(p.at(2));
        } else {
            return;
        }
        (shape == 30 ? m_extraCursorTextColor : m_extraCursorColor) = value;
        touch();
        return;
    }
    if (shape == 101) {
        auto encoded = [](const ExtraCursorColor& value) {
            std::string result = std::to_string(int(value.mode));
            if (value.mode == ExtraCursorColor::Mode::Rgb) {
                result += ":" + std::to_string(value.color.r()) + ":" + std::to_string(value.color.g()) + ":"
                    + std::to_string(value.color.b());
            } else if (value.mode == ExtraCursorColor::Mode::Palette) {
                result += ":" + std::to_string(value.color.index());
            }
            return result;
        };
        reply("\x1b[>101;30:" + encoded(m_extraCursorTextColor) + ";40:" + encoded(m_extraCursorColor) + " q");
        return;
    }
    if (shape == 100) {
        // As rectangles: each run of cells along a row, merged with the same
        // run on the row above, so that a block of cursors answers in a few
        // bytes, not a pair for each of up to MaxExtraCursors cells.
        struct Run
        {
            int value, top, left, bottom, right;
        };
        std::vector<Run> runs;
        std::map<std::tuple<int, int, int>, std::size_t> open; // (shape, left, right): the run that may grow down
        for (auto it = m_extraCursors.begin(); it != m_extraCursors.end();) {
            const auto [y, x] = it->first;
            const int value = it->second;
            int right = x;
            for (++it; it != m_extraCursors.end() && it->first == std::pair(y, right + 1) && it->second == value;
                 ++it) {
                ++right;
            }
            const auto key = std::tuple(value, x, right);
            if (const auto above = open.find(key); above != open.end() && runs[above->second].bottom == y - 1) {
                runs[above->second].bottom = y;
            } else {
                open[key] = runs.size();
                runs.push_back({value, y, x, y, right});
            }
        }
        std::stable_sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) {
            return a.value < b.value;
        });
        std::string response = "\x1b[>100";
        for (const Run& r : runs) {
            response += ";" + std::to_string(r.value);
            if (r.top == r.bottom && r.left == r.right) {
                response += ":2:" + std::to_string(r.top + 1) + ":" + std::to_string(r.left + 1);
            } else {
                response += ":4:" + std::to_string(r.top + 1) + ":" + std::to_string(r.left + 1) + ":"
                    + std::to_string(r.bottom + 1) + ":" + std::to_string(r.right + 1);
            }
        }
        reply(response + " q");
        return;
    }
    if (shape != 0 && shape != 1 && shape != 2 && shape != 3 && shape != 29) {
        return;
    }

    // Every group of one sequence applies the same shape: gather the cells as
    // rectangles (0-based, inclusive), sort them, then change the cursors
    // once. Repeated groups count once, and each cell gets at most one map
    // operation, so a screen smaller than the cursor limit cannot be walked
    // again for every group. The order shows only at the cursor limit: the
    // cells kept are those of the rectangles that start nearest the top, then
    // the left, not the first ones given.
    struct Rect
    {
        int top, left, bottom, right;
        bool operator==(const Rect&) const = default;
    };
    std::vector<Rect> rects;
    auto addPoint = [&](int y, int x) {
        if (x >= 1 && y >= 1 && x <= cols() && y <= rows()) {
            rects.push_back({y - 1, x - 1, y - 1, x - 1});
        }
    };
    auto addRect = [&](int top, int left, int bottom, int right) {
        top = std::max(1, top);
        left = std::max(1, left);
        bottom = std::min(rows(), bottom);
        right = std::min(cols(), right);
        if (top <= bottom && left <= right) {
            rects.push_back({top - 1, left - 1, bottom - 1, right - 1});
        }
    };
    for (int i = 1; i < p.count;) {
        int end = i + 1;
        while (end < p.count && p.isSub(end)) {
            ++end;
        }
        if (p.at(i) == 0) {
            addPoint(cursor().y + 1, cursor().x + 1);
        } else if (p.at(i) == 2) {
            for (int j = i + 1; j + 1 < end; j += 2) {
                addPoint(p.at(j), p.at(j + 1));
            }
        } else if (p.at(i) == 4) {
            if (end == i + 1) {
                addRect(1, 1, rows(), cols());
            }
            for (int j = i + 1; j + 3 < end; j += 4) {
                addRect(p.at(j), p.at(j + 1), p.at(j + 2), p.at(j + 3));
            }
        }
        i = end;
    }
    std::sort(rects.begin(), rects.end(), [](const Rect& a, const Rect& b) {
        return std::tie(a.top, a.left, a.bottom, a.right) < std::tie(b.top, b.left, b.bottom, b.right);
    });
    rects.erase(std::unique(rects.begin(), rects.end()), rects.end());
    auto covered = [&](const std::pair<int, int>& cell) {
        for (const Rect& r : rects) {
            if (r.top > cell.first) {
                break; // sorted by top: no later one reaches this row
            }
            if (cell.first <= r.bottom && cell.second >= r.left && cell.second <= r.right) {
                return true;
            }
        }
        return false;
    };
    if (shape == 0) {
        std::erase_if(m_extraCursors, [&](const auto& entry) {
            return covered(entry.first);
        });
    } else {
        for (auto& [cell, value] : m_extraCursors) {
            if (covered(cell)) {
                value = shape;
            }
        }
        // New cursors up to the limit; the rest are ignored. One rectangle
        // names each cell once, so only several need the bitmap.
        std::vector<bool> seen(rects.size() > 1 ? std::size_t(rows()) * std::size_t(cols()) : 0, false);
        for (const Rect& r : rects) {
            for (int y = r.top; y <= r.bottom && m_extraCursors.size() < MaxExtraCursors; ++y) {
                for (int x = r.left; x <= r.right && m_extraCursors.size() < MaxExtraCursors; ++x) {
                    if (!seen.empty()) {
                        auto cell = seen[std::size_t(y) * std::size_t(cols()) + std::size_t(x)];
                        if (cell) {
                            continue;
                        }
                        cell = true;
                    }
                    m_extraCursors.try_emplace({y, x}, shape);
                }
            }
        }
    }
    touch();
}

} // namespace AfterglowVt
