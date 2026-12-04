// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowVt/Unicode.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace AfterglowVt {

namespace detail {

/// The end of the printable ASCII (0x20 to 0x7E) that starts at @p p, one
/// byte at a time. The fallback of printableAsciiEnd(), and its reference in
/// the tests.
inline const std::uint8_t* printableAsciiEndScalar(const std::uint8_t* p, const std::uint8_t* end) noexcept
{
    while (p < end && *p >= 0x20 && *p < 0x7F) {
        ++p;
    }
    return p;
}

/// The end of the printable ASCII that starts at @p p: the first control
/// byte, DEL or byte of a UTF-8 sequence, or @p end. Sixteen bytes at a time
/// where SSE2 is there, which x86-64 always has.
inline const std::uint8_t* printableAsciiEnd(const std::uint8_t* p, const std::uint8_t* end) noexcept
{
#if defined(__SSE2__)
    // As signed bytes, 0x80 to 0xFF are below 0x20 too: one compare finds
    // the controls and the UTF-8 bytes, a second one DEL.
    const __m128i space = _mm_set1_epi8(0x20);
    const __m128i del = _mm_set1_epi8(0x7F);
    while (end - p >= 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        const int stops = _mm_movemask_epi8(_mm_or_si128(_mm_cmplt_epi8(v, space), _mm_cmpeq_epi8(v, del)));
        if (stops != 0) {
            return p + std::countr_zero(unsigned(stops));
        }
        p += 16;
    }
#endif
    return printableAsciiEndScalar(p, end);
}

} // namespace detail

/// CSI / DCS parameters. A ':' separator marks the following value as a
/// sub-parameter of the one before it (SGR 4:3, 38:2::r:g:b). Only the
/// first @c count entries are valid: the parser does not clear the rest
/// between sequences.
struct Params
{
    static constexpr int Max = 4096;

    std::uint16_t values[Max] = {};
    /// Bit i set: values[i] is a sub-parameter of values[i - 1].
    std::uint64_t subMask[Max / 64] = {};
    /// Bit i set: values[i] had digits (an explicit 0 is not omitted).
    std::uint64_t givenMask[Max / 64] = {};
    int count = 0;
    bool overflow = false;

    /// Sets bit @p i of @p mask to @p on with no branch: the parser sets
    /// both masks for every parameter, and a branch on the bit mispredicted
    /// often in SGR lists that mix ';' and ':'.
    static void setBit(std::uint64_t* mask, int i, bool on) noexcept
    {
        const int shift = i & 63;
        std::uint64_t& word = mask[i >> 6];
        word = (word & ~(std::uint64_t(1) << shift)) | (std::uint64_t(on) << shift);
    }
    static bool bit(const std::uint64_t* mask, int i) noexcept
    {
        return ((mask[i >> 6] >> (i & 63)) & 1) != 0;
    }

    std::uint16_t at(int i, std::uint16_t fallback = 0) const
    {
        return i < count ? values[i] : fallback;
    }
    /// Value at @p i where 0 or absent means @p fallback (the usual "default 1").
    std::uint16_t atOr(int i, std::uint16_t fallback) const
    {
        return (i < count && values[i] != 0) ? values[i] : fallback;
    }
    bool isSub(int i) const
    {
        return i > 0 && i < count && bit(subMask, i);
    }
    bool given(int i) const
    {
        return i < count && bit(givenMask, i);
    }
};

/// Up to two intermediate bytes plus an optional private marker ('?', '>', '<', '=').
struct Intermediates
{
    char marker = 0;
    char bytes[2] = {};
    int count = 0;
    bool overflow = false;

    bool empty() const
    {
        return marker == 0 && count == 0;
    }
    bool is(char m, char i0 = 0) const
    {
        return marker == m && (i0 == 0 ? count == 0 : (count == 1 && bytes[0] == i0));
    }
};

/// DEC/ANSI escape sequence parser, modelled on Paul Williams' state machine,
/// with UTF-8 decoding in the ground state and payload collection for OSC,
/// DCS and APC strings. C1 controls are not recognised as 8-bit bytes because
/// the stream is UTF-8.
///
/// Handler requirements:
///   void print(char32_t cp);
///   void printAscii(const char* text, std::size_t length); // printable ASCII only
///   void printCodepoints(const char32_t* cps, std::size_t n); // optional: decoded runs
///   void execute(std::uint8_t c);
///   void escDispatch(const Intermediates&, std::uint8_t final);
///   void csiDispatch(const Params&, const Intermediates&, std::uint8_t final);
///   void oscDispatch(std::string_view payload, bool belTerminated);
///   void dcsDispatch(const Params&, const Intermediates&, std::uint8_t final, std::string_view data);
///   void apcDispatch(std::string_view payload);
///
/// Optional, for an OSC string too large to keep (an iTerm2 download):
///   bool oscHead(std::string_view head);   // at the OSC's first ':', when
///       it is in the first MaxStreamHead bytes; @p head ends with that ':'.
///       True to take the rest as a stream.
///   void oscStreamData(std::string_view data);
///   void oscStreamEnd(bool complete);      // true: BEL or ESC \ ended it;
///       false: CAN, SUB, ESC with another byte, a reset or cancelStream()
///   bool holdsInput() const;               // true: feed() stops at once
template<typename Handler>
class Parser
{
public:
    // Room for full-screen sixel images.
    static constexpr std::size_t MaxStringPayload = std::size_t(64) << 20;
    /// An OSC with no ':' in this many bytes is kept whole, up to
    /// MaxStringPayload, and dispatched once it ends.
    static constexpr std::size_t MaxStreamHead = 4096;

    explicit Parser(Handler& handler)
        : m_handler(handler)
    {
    }

    /// Parses @p bytes, and returns how many it took: all of them, unless
    /// the handler holds its input (holdsInput()) after one of them.
    std::size_t feed(std::string_view bytes)
    {
        const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes.data());
        const auto* p = begin;
        const auto* end = p + bytes.size();
        while (p < end) {
            if (holding()) {
                break;
            }
            if (inStringPayload()) {
                // Fast path: inside an OSC, DCS or APC string every byte from
                // 0x20 up (but DEL) is payload; only control bytes can end or
                // otherwise affect the string. Append those in bulk.
                const auto* run = p;
                while (p < end && *p >= 0x20 && *p != 0x7F) {
                    ++p;
                }
                if (p != run) {
                    const std::size_t taken = appendString(reinterpret_cast<const char*>(run), std::size_t(p - run));
                    if (taken < std::size_t(p - run)) {
                        // The handler took a stream's head and holds the rest.
                        return std::size_t(run + taken - begin);
                    }
                }
                // A head that ends the run (an empty download) can hold the
                // input too: its end waits for the answer.
                if (p == end || holding()) {
                    break;
                }
            } else if (m_state == State::Ground && m_utf8Needed == 0) {
                // Fast path: printable ASCII runs go to the handler whole.
                // Most runs between escape sequences are short, and many
                // are empty (a UTF-8 character after an SGR): the first byte
                // decides whether the scan runs at all.
                const auto* run = p;
                if (*p >= 0x20 && *p < 0x7F) {
                    p = detail::printableAsciiEnd(p + 1, end);
                }
                if (p != run) {
                    m_handler.printAscii(reinterpret_cast<const char*>(run), std::size_t(p - run));
                }
                if (p == end) {
                    break;
                }
                // Fast path: a C0 control in the ground state only executes,
                // as advance() would do. ESC, CAN and SUB change the state.
                if (*p < 0x20 && *p != 0x1B && *p != 0x18 && *p != 0x1A) {
                    m_handler.execute(*p++);
                    continue;
                }
                // Fast path: well-formed UTF-8, decoded a run at a time.
                // Anything partial or invalid goes through the state machine.
                if (*p >= 0xC2) {
                    char32_t cps[256];
                    std::size_t n = 0;
                    p = decodeUtf8Run(p, end, cps, n);
                    if (n != 0) {
                        if constexpr (requires { m_handler.printCodepoints(cps, n); }) {
                            m_handler.printCodepoints(cps, n);
                        } else {
                            for (std::size_t i = 0; i < n; ++i) {
                                m_handler.print(cps[i]);
                            }
                        }
                        continue;
                    }
                }
                // Fast path: a whole CSI sequence of parameters and a final
                // byte, as SGR and cursor moves send them.
                if (*p == 0x1B && end - p > 2 && p[1] == '[') {
                    if (const auto* next = csiRun(p + 2, end)) {
                        p = next;
                        continue;
                    }
                }
            }
            advance(*p++);
        }
        return std::size_t(p - begin);
    }

    /// Ends an OSC that streams as incomplete, as CAN would: its sender is
    /// gone. The parser is back in the ground state. Nothing for another
    /// state.
    void cancelStream()
    {
        if (!m_streaming) {
            return;
        }
        abortString();
        clearSequence();
        m_state = State::Ground;
    }

    void reset()
    {
        m_state = State::Ground;
        m_utf8Needed = 0;
        clearSequence();
        abortString();
        m_stringIsApc = false;
    }

private:
    enum class State : std::uint8_t {
        Ground,
        Escape,
        EscapeIntermediate,
        CsiEntry,
        CsiParam,
        CsiIntermediate,
        CsiIgnore,
        DcsEntry,
        DcsParam,
        DcsIntermediate,
        DcsPassthrough,
        DcsIgnore,
        OscString,
        SosPmApcString,
    };

    void advance(std::uint8_t b)
    {
        if (m_streamEnding) {
            // The ESC after a stream: ST ends it whole. Another sequence
            // (a prompt mark, RIS) cuts it short, as CAN does.
            m_streamEnding = false;
            endStream(b == '\\');
        }
        // Anywhere transitions.
        if (b == 0x18 || b == 0x1A) { // CAN, SUB
            abortString();
            if (m_utf8Needed != 0) {
                m_utf8Needed = 0;
                m_handler.print(Unicode::ReplacementCharacter);
            }
            m_handler.execute(b);
            m_state = State::Ground;
            return;
        }
        if (b == 0x1B) {
            if (m_utf8Needed != 0) {
                m_utf8Needed = 0;
                m_handler.print(Unicode::ReplacementCharacter);
            }
            finishString(false);
            clearSequence();
            m_state = State::Escape;
            return;
        }

        switch (m_state) {
        case State::Ground:
            ground(b);
            break;
        case State::Escape:
            if (b < 0x20) {
                m_handler.execute(b);
            } else if (b < 0x30) {
                collect(b);
                m_state = State::EscapeIntermediate;
            } else if (b == 'P') {
                m_state = State::DcsEntry;
            } else if (b == '[') {
                m_state = State::CsiEntry;
            } else if (b == ']') {
                m_string.clear();
                m_streamDecided = false;
                m_state = State::OscString;
            } else if (b == 'X' || b == '^' || b == '_') {
                m_string.clear();
                m_stringIsApc = (b == '_');
                m_state = State::SosPmApcString;
            } else if (b < 0x7F) {
                m_handler.escDispatch(m_inter, b);
                m_state = State::Ground;
            } else if (b >= 0x80) {
                m_state = State::Ground;
                ground(b);
            }
            break;
        case State::EscapeIntermediate:
            if (b < 0x20) {
                m_handler.execute(b);
            } else if (b < 0x30) {
                collect(b);
            } else if (b < 0x7F) {
                if (!m_inter.overflow) { // too many intermediates: the whole sequence goes
                    m_handler.escDispatch(m_inter, b);
                }
                m_state = State::Ground;
            } else if (b >= 0x80) {
                m_state = State::Ground;
                ground(b);
            }
            break;
        case State::CsiEntry:
        case State::CsiParam:
            if (b < 0x20) {
                m_handler.execute(b);
            } else if (b < 0x30) {
                collect(b);
                m_state = State::CsiIntermediate;
            } else if (b <= ';') {
                param(b);
                m_state = State::CsiParam;
            } else if (b < 0x40) {
                if (m_state == State::CsiEntry && m_inter.marker == 0) {
                    m_inter.marker = char(b);
                    m_state = State::CsiParam;
                } else {
                    m_state = State::CsiIgnore;
                }
            } else if (b < 0x7F) {
                dispatchCsi(b);
            } else if (b >= 0x80) {
                m_state = State::Ground;
                ground(b);
            }
            break;
        case State::CsiIntermediate:
            if (b < 0x20) {
                m_handler.execute(b);
            } else if (b < 0x30) {
                collect(b);
            } else if (b < 0x40) {
                m_state = State::CsiIgnore;
            } else if (b < 0x7F) {
                dispatchCsi(b);
            } else if (b >= 0x80) {
                m_state = State::Ground;
                ground(b);
            }
            break;
        case State::CsiIgnore:
            if (b < 0x20) {
                m_handler.execute(b);
            } else if (b >= 0x40 && b < 0x7F) {
                m_state = State::Ground;
            } else if (b >= 0x80) {
                m_state = State::Ground;
                ground(b);
            }
            break;
        case State::DcsEntry:
        case State::DcsParam:
            if (b < 0x20 || b == 0x7F) {
                // ignored
            } else if (b < 0x30) {
                collect(b);
                m_state = State::DcsIntermediate;
            } else if (b <= ';') {
                param(b);
                m_state = State::DcsParam;
            } else if (b < 0x40) {
                if (m_state == State::DcsEntry && m_inter.marker == 0) {
                    m_inter.marker = char(b);
                    m_state = State::DcsParam;
                } else {
                    m_state = State::DcsIgnore;
                }
            } else if (b < 0x80) {
                hookDcs(b);
            } else {
                m_state = State::DcsIgnore; // no final byte above 0x7E, as in CSI
            }
            break;
        case State::DcsIntermediate:
            if (b < 0x20 || b == 0x7F) {
                // ignored
            } else if (b < 0x30) {
                collect(b);
            } else if (b < 0x40 || b >= 0x80) {
                m_state = State::DcsIgnore;
            } else {
                hookDcs(b);
            }
            break;
        case State::DcsPassthrough:
            if (b != 0x7F) {
                appendString(b);
            }
            break;
        case State::DcsIgnore:
            break;
        case State::OscString:
            if (b == 0x07) {
                finishString(true);
                m_state = State::Ground;
            } else if (b >= 0x20) {
                appendString(b);
            }
            break;
        case State::SosPmApcString:
            if (m_stringIsApc) {
                appendString(b);
            }
            break;
        }
    }

    void ground(std::uint8_t b)
    {
        if (m_utf8Needed != 0) {
            if ((b & 0xC0) == 0x80) {
                m_utf8Cp = (m_utf8Cp << 6) | (b & 0x3F);
                if (--m_utf8Needed == 0) {
                    const bool overlong = m_utf8Cp < m_utf8Min;
                    const bool surrogate = m_utf8Cp >= 0xD800 && m_utf8Cp <= 0xDFFF;
                    m_handler.print((overlong || surrogate || m_utf8Cp > 0x10FFFF) ? Unicode::ReplacementCharacter
                                                                                   : m_utf8Cp);
                }
                return;
            }
            // Truncated sequence: emit U+FFFD and reprocess this byte.
            m_utf8Needed = 0;
            m_handler.print(Unicode::ReplacementCharacter);
        }

        if (b < 0x20) {
            m_handler.execute(b);
        } else if (b < 0x7F) {
            m_handler.print(char32_t(b));
        } else if (b == 0x7F) {
            // DEL is ignored.
        } else if (b >= 0xC2 && b <= 0xDF) {
            m_utf8Cp = b & 0x1F;
            m_utf8Needed = 1;
            m_utf8Min = 0x80;
        } else if (b >= 0xE0 && b <= 0xEF) {
            m_utf8Cp = b & 0x0F;
            m_utf8Needed = 2;
            m_utf8Min = 0x800;
        } else if (b >= 0xF0 && b <= 0xF4) {
            m_utf8Cp = b & 0x07;
            m_utf8Needed = 3;
            m_utf8Min = 0x10000;
        } else {
            m_handler.print(Unicode::ReplacementCharacter);
        }
    }

    void collect(std::uint8_t b)
    {
        if (m_inter.count < 2) {
            m_inter.bytes[m_inter.count++] = char(b);
        } else {
            m_inter.overflow = true;
        }
    }

    void param(std::uint8_t b)
    {
        if (b == ';' || b == ':') {
            pushParam();
            m_nextIsSub = (b == ':');
            return;
        }
        m_paramActive = true;
        const std::uint32_t v = std::uint32_t(m_current) * 10 + (b - '0');
        m_current = v > 0xFFFF ? 0xFFFF : std::uint16_t(v);
    }

    void pushParam()
    {
        if (m_params.count < Params::Max) {
            // Both bits are written: clearSequence() leaves stale ones behind.
            Params::setBit(m_params.subMask, m_params.count, m_nextIsSub);
            Params::setBit(m_params.givenMask, m_params.count, m_paramActive);
            m_params.values[m_params.count++] = m_current;
        } else {
            m_params.overflow = true;
        }
        m_current = 0;
        m_paramActive = false;
        m_sawSeparator = true;
    }

    void finishParams()
    {
        if (m_paramActive || m_sawSeparator) {
            pushParam();
        }
    }

    void dispatchCsi(std::uint8_t final)
    {
        finishParams();
        if (!m_inter.overflow && !m_params.overflow) {
            m_handler.csiDispatch(m_params, m_inter, final);
        }
        m_state = State::Ground;
    }

    void hookDcs(std::uint8_t final)
    {
        finishParams();
        m_dcsFinal = final;
        m_string.clear();
        // A sequence that will not be dispatched collects nothing: its data
        // could run to MaxStringPayload only to be dropped at the end.
        m_state = m_inter.overflow || m_params.overflow ? State::DcsIgnore : State::DcsPassthrough;
    }

    /// Parses a CSI sequence from just after "ESC [" and dispatches it, as
    /// advance() would. Returns the byte after the final byte, or null for
    /// anything else (intermediates, controls, a sequence cut off by @p end):
    /// the state machine then takes it again from the ESC, which clears what
    /// this left in the parameters.
    const std::uint8_t* csiRun(const std::uint8_t* p, const std::uint8_t* end)
    {
        clearSequence();
        if (*p >= 0x3C && *p <= 0x3F) {
            m_inter.marker = char(*p++);
        }
        while (p < end) {
            const std::uint8_t b = *p++;
            if (b >= '0' && b <= ';') {
                param(b);
            } else if (b >= 0x40 && b < 0x7F) {
                dispatchCsi(b);
                return p;
            } else {
                break;
            }
        }
        return nullptr;
    }

    /// Decodes well-formed UTF-8 (and printable ASCII among it) from @p p,
    /// up to 256 codepoints. Stops before control bytes, invalid or overlong
    /// sequences, surrogates and a sequence cut off by @p end; returns where.
    static const std::uint8_t* decodeUtf8Run(const std::uint8_t* p, const std::uint8_t* end, char32_t* out,
                                             std::size_t& n)
    {
        while (p < end && n < 256) {
            const std::uint8_t b0 = *p;
            if (b0 < 0x80) {
                if (b0 < 0x20 || b0 == 0x7F) {
                    break;
                }
                out[n++] = b0;
                ++p;
                continue;
            }
            const int len = b0 >= 0xF5 ? 0 : b0 >= 0xF0 ? 4 : b0 >= 0xE0 ? 3 : b0 >= 0xC2 ? 2 : 0;
            if (len == 0 || end - p < len) {
                break;
            }
            char32_t cp = b0 & (0x7F >> len);
            bool ok = true;
            for (int k = 1; k < len; ++k) {
                ok &= (p[k] & 0xC0) == 0x80;
                cp = (cp << 6) | (p[k] & 0x3F);
            }
            if (!ok || (len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)))
                || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))) {
                break;
            }
            out[n++] = cp;
            p += len;
        }
        return p;
    }

    /// In a string whose payload is kept (OSC, DCS passthrough, APC).
    bool inStringPayload() const noexcept
    {
        return m_state == State::OscString || m_state == State::DcsPassthrough
            || (m_state == State::SosPmApcString && m_stringIsApc);
    }

    bool holding() const
    {
        if constexpr (requires { m_handler.holdsInput(); }) {
            return m_handler.holdsInput();
        } else {
            return false;
        }
    }

    /// Appends payload, or passes it on for an OSC that the handler streams.
    /// Returns the bytes taken: fewer when the handler took a stream's head
    /// and holds its input.
    std::size_t appendString(const char* bytes, std::size_t length)
    {
        if (m_streaming) {
            if constexpr (requires { m_handler.oscStreamData(std::string_view()); }) {
                m_handler.oscStreamData(std::string_view(bytes, length));
            }
            return length;
        }
        std::size_t taken = 0;
        if constexpr (requires { m_handler.oscHead(std::string_view()); }) {
            // Up to the first ':', which ends the head of a stream.
            if (m_state == State::OscString && !m_streamDecided) {
                const auto* colon = static_cast<const char*>(std::memchr(bytes, ':', length));
                const std::size_t upTo = colon ? std::size_t(colon - bytes) + 1 : length;
                const std::size_t head = std::min(upTo, MaxStreamHead - std::min(MaxStreamHead, m_string.size()));
                m_string.append(bytes, head);
                taken = head;
                if (colon && head == upTo) {
                    decideStream();
                } else if (m_string.size() >= MaxStreamHead) {
                    m_streamDecided = true;
                }
                if (m_streaming) {
                    if (holding()) {
                        return taken;
                    }
                    return taken + appendString(bytes + taken, length - taken);
                }
            }
        }
        const std::size_t rest = length - taken;
        const std::size_t room = MaxStringPayload - std::min(MaxStringPayload, m_string.size());
        m_string.append(bytes + taken, std::min(rest, room));
        if (rest > room) {
            m_stringOverflow = true;
        }
        return length;
    }

    void appendString(std::uint8_t b)
    {
        const char c = char(b);
        appendString(&c, 1);
    }

    /// The head of the OSC is complete: the handler decides whether the rest
    /// streams. The head stays out of the stream.
    void decideStream()
    {
        m_streamDecided = true;
        if constexpr (requires { m_handler.oscHead(std::string_view()); }) {
            m_streaming = m_handler.oscHead(m_string);
        }
    }

    void endStream(bool complete)
    {
        if (!m_streaming) {
            return;
        }
        m_streaming = false;
        m_streamEnding = false;
        if constexpr (requires { m_handler.oscStreamEnd(true); }) {
            m_handler.oscStreamEnd(complete);
        }
    }

    void finishString(bool bel)
    {
        const bool overflow = m_stringOverflow;
        m_stringOverflow = false;
        switch (m_state) {
        case State::OscString:
            if (m_streaming) {
                if (bel) {
                    endStream(true);
                } else {
                    m_streamEnding = true; // the byte after the ESC decides
                }
            } else if (!overflow) {
                m_handler.oscDispatch(m_string, bel);
            }
            break;
        case State::DcsPassthrough:
            if (!overflow) {
                m_handler.dcsDispatch(m_params, m_inter, m_dcsFinal, m_string);
            }
            break;
        case State::SosPmApcString:
            if (m_stringIsApc && !overflow) {
                m_handler.apcDispatch(m_string);
            }
            break;
        default:
            return;
        }
        releaseString();
    }

    void abortString()
    {
        endStream(false);
        releaseString();
        m_stringOverflow = false;
    }

    /// Empties the payload buffer, and frees it after a large string (a
    /// sixel image) so that each pane does not keep up to 64 MiB.
    void releaseString()
    {
        if (m_string.capacity() > KeptStringCapacity) {
            std::string().swap(m_string);
        } else {
            m_string.clear();
        }
    }

    void clearSequence()
    {
        // Runs on every ESC: resetting all of Params would clear about 9 KiB.
        // Readers stop at count, and pushParam() writes every field it sets.
        m_params.count = 0;
        m_params.overflow = false;
        m_inter = Intermediates{};
        m_current = 0;
        m_paramActive = false;
        m_sawSeparator = false;
        m_nextIsSub = false;
    }

    Handler& m_handler;
    State m_state = State::Ground;

    Params m_params;
    Intermediates m_inter;
    std::uint16_t m_current = 0;
    bool m_paramActive = false;
    bool m_sawSeparator = false;
    bool m_nextIsSub = false;

    static constexpr std::size_t KeptStringCapacity = std::size_t(1) << 20;
    std::string m_string;
    bool m_stringIsApc = false;
    bool m_stringOverflow = false;
    /// The OSC's head was seen and the handler asked: whether it streams.
    bool m_streamDecided = false;
    bool m_streaming = false;
    /// An ESC ended the streamed OSC's bytes: whether it ended whole waits
    /// for the next byte.
    bool m_streamEnding = false;
    std::uint8_t m_dcsFinal = 0;

    char32_t m_utf8Cp = 0;
    char32_t m_utf8Min = 0;
    int m_utf8Needed = 0;
};

} // namespace AfterglowVt
