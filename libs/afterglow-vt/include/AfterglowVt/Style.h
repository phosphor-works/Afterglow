// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowVt/afterglowvt_export.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace AfterglowVt {

/// A terminal colour: the default colour, a palette index, or a direct RGB value.
/// Packed into 32 bits: [31:24] kind, [23:0] RGB or the palette index.
class Color
{
public:
    enum class Kind : std::uint8_t {
        Default,
        Palette,
        Rgb
    };

    constexpr Color() = default;

    static constexpr Color palette(std::uint8_t index)
    {
        return Color(Kind::Palette, index);
    }
    static constexpr Color rgb(std::uint8_t r, std::uint8_t g, std::uint8_t b)
    {
        return Color(Kind::Rgb, (std::uint32_t(r) << 16) | (std::uint32_t(g) << 8) | b);
    }

    constexpr Kind kind() const
    {
        return static_cast<Kind>(m_bits >> 24);
    }
    constexpr bool isDefault() const
    {
        return kind() == Kind::Default;
    }
    constexpr std::uint8_t index() const
    {
        return static_cast<std::uint8_t>(m_bits & 0xFF);
    }
    constexpr std::uint8_t r() const
    {
        return static_cast<std::uint8_t>((m_bits >> 16) & 0xFF);
    }
    constexpr std::uint8_t g() const
    {
        return static_cast<std::uint8_t>((m_bits >> 8) & 0xFF);
    }
    constexpr std::uint8_t b() const
    {
        return static_cast<std::uint8_t>(m_bits & 0xFF);
    }
    constexpr std::uint32_t bits() const
    {
        return m_bits;
    }

    constexpr bool operator==(const Color&) const = default;

private:
    constexpr Color(Kind kind, std::uint32_t value)
        : m_bits((std::uint32_t(kind) << 24) | (value & 0xFFFFFF))
    {
    }

    std::uint32_t m_bits = 0;
};

enum class UnderlineStyle : std::uint8_t {
    None,
    Single,
    Double,
    Curly,
    Dotted,
    Dashed
};

namespace Attr {
inline constexpr std::uint16_t Bold = 1 << 0;
inline constexpr std::uint16_t Faint = 1 << 1;
inline constexpr std::uint16_t Italic = 1 << 2;
inline constexpr std::uint16_t Blink = 1 << 3;
inline constexpr std::uint16_t Inverse = 1 << 4;
inline constexpr std::uint16_t Invisible = 1 << 5;
inline constexpr std::uint16_t Strikethrough = 1 << 6;
inline constexpr std::uint16_t Overline = 1 << 7;
/// Protected from selective erase (DECSCA) or from all erases (ISO SPA),
/// depending on the terminal's protection mode. Not a rendition: SGR keeps it.
inline constexpr std::uint16_t Protected = 1 << 8;
} // namespace Attr

struct Style
{
    Color fg;
    Color bg;
    Color underlineColor;
    std::uint16_t attrs = 0;
    UnderlineStyle underline = UnderlineStyle::None;
    /// OSC 8 hyperlink, an index into the StyleTable's links; 0 for none.
    std::uint32_t link = 0;

    bool has(std::uint16_t attr) const
    {
        return (attrs & attr) != 0;
    }
    bool operator==(const Style&) const = default;
};

struct StyleHash
{
    // Three products that do not wait for each other, not one chain of
    // products: StyleTable::acquire() hashes the pen at each change of it.
    std::size_t operator()(const Style& s) const noexcept
    {
        const std::uint64_t colors = (std::uint64_t(s.fg.bits()) << 32) | s.bg.bits();
        const std::uint64_t rest =
            (std::uint64_t(s.underlineColor.bits()) << 32) | (std::uint64_t(s.attrs) << 8) | std::uint64_t(s.underline);
        const std::uint64_t h = colors * 0x9E3779B97F4A7C15ull ^ rest * 0xC2B2AE3D27D4EB4Full
            ^ std::uint64_t(s.link) * 0x165667B19E3779F9ull;
        return static_cast<std::size_t>(h ^ (h >> 29));
    }
};

/// Interned, reference-counted styles. Cells hold a 24-bit id instead of the
/// full style. Id 0 is the default style and is never freed.
class AFTERGLOWVT_EXPORT StyleTable
{
public:
    static constexpr std::uint32_t DefaultId = 0;
    static constexpr std::uint32_t MaxId = (1u << 24) - 1;
    /// The bytes that live links may hold together (linkCost). A link
    /// without an id is a new entry every time, and a cell in scrollback
    /// keeps it alive, so without a budget a program could hold far more
    /// memory through links than through text.
    static constexpr std::size_t MaxLinkBytes = 16 * 1024 * 1024;
    /// The fixed part of a link's cost: its entry and its lookup node. Links
    /// with a one-byte URI then cost about as much as they hold, where
    /// counting only the URI would let millions of them in.
    static constexpr std::size_t LinkEntryBytes = 160;
    /// What a link counts against MaxLinkBytes: the fixed part, its URI and
    /// id, and the copy of both in the lookup key of a link with an id.
    static constexpr std::size_t linkCost(std::string_view uri, std::string_view id) noexcept
    {
        const std::size_t text = uri.size() + id.size();
        return LinkEntryBytes + text + (id.empty() ? 0 : text + 1);
    }

    StyleTable();

    /// Interns @p style and takes one reference to it.
    std::uint32_t acquire(const Style& style);
    // The default style is never counted; checking for it inline keeps the
    // per-cell paths free of calls for the common case.
    void retain(std::uint32_t id) noexcept
    {
        if (id != DefaultId) {
            ++m_refs[id];
        }
    }
    void retain(std::uint32_t id, std::uint32_t count) noexcept
    {
        if (id != DefaultId) {
            m_refs[id] += count;
        }
    }
    void release(std::uint32_t id) noexcept
    {
        if (id != DefaultId) {
            releaseCounted(id);
        }
    }
    /// Releases @p count references at once: a run of cells with one style.
    void release(std::uint32_t id, std::uint32_t count) noexcept
    {
        if (id != DefaultId && count > 0) {
            m_refs[id] -= count - 1;
            releaseCounted(id);
        }
    }

    const Style& get(std::uint32_t id) const noexcept
    {
        return m_styles[id];
    }
    /// Styles that something holds, the default included.
    std::size_t liveCount() const noexcept
    {
        return m_lookup.size() + 1 - m_idleCount;
    }

    /// Interns an OSC 8 hyperlink for use in a Style. A link lives as long as
    /// some live style refers to it. Links with the same id and URI share an
    /// entry, so a link split across lines stays one link. Returns 0 (no
    /// link) when a new entry would pass MaxLinkBytes.
    std::uint32_t internLink(std::string_view uri, std::string_view id);
    std::string_view linkUri(std::uint32_t link) const noexcept;
    std::string_view linkId(std::uint32_t link) const noexcept
    {
        return link < m_links.size() ? m_links[link].id : std::string_view{};
    }
    std::size_t liveLinks() const noexcept
    {
        return m_linkLookup.size();
    }
    std::size_t linkBytes() const noexcept
    {
        return m_linkBytes;
    }
    /// Changes when an id takes another style, and is never the same for two
    /// tables: what a cache keeps for style ids holds while it stays.
    std::uint64_t epoch() const noexcept
    {
        return m_epoch;
    }

private:
    struct Link
    {
        std::string uri;
        std::string id;
        std::uint32_t refs = 0;
    };
    void releaseCounted(std::uint32_t id) noexcept;
    void retainLink(std::uint32_t link) noexcept;
    void releaseLink(std::uint32_t link) noexcept;
    void forget(std::uint32_t id) noexcept;
    void sweepIdle() noexcept;

    /// A style whose last reference goes stays interned while it is idle, so
    /// that a pen that changes on every cell (a program that redraws the
    /// screen in many colours) revives it instead of erasing and inserting it
    /// again. Up to this many idle styles are kept before they are freed.
    static constexpr std::size_t MaxIdle = 1024;
    std::vector<std::uint32_t> m_idle; ///< may name a style more than once, or one in use again
    std::size_t m_idleCount = 0; ///< interned styles with no reference

    /// Interned style to id: open addressing with linear probing, so that a
    /// lookup on every pen change touches one or two slots and allocates
    /// nothing. A slot holds the hash and the id, not the style, so that the
    /// slots of a screen full of colours stay in the first-level cache. Id 0
    /// (the default style, never interned) marks an empty slot.
    class Index
    {
    public:
        std::uint32_t find(const Style& style, std::uint32_t hash, const std::vector<Style>& styles) const noexcept;
        void insert(std::uint32_t hash, std::uint32_t id);
        void erase(std::uint32_t hash, std::uint32_t id) noexcept;
        std::size_t size() const noexcept
        {
            return m_size;
        }

    private:
        struct Slot
        {
            std::uint32_t hash = 0;
            std::uint32_t id = DefaultId;
        };
        std::size_t home(std::uint32_t hash) const noexcept;
        void grow();

        std::vector<Slot> m_slots;
        std::size_t m_size = 0;
        int m_shift = 32;
    };
    static std::uint32_t hashOf(const Style& style) noexcept;

    std::vector<Link> m_links{Link{}}; // index 0 is "no link"
    std::vector<std::uint32_t> m_freeLinks;
    std::unordered_map<std::string, std::uint32_t> m_linkLookup;
    std::size_t m_linkBytes = 0;

    static std::uint64_t nextEpoch() noexcept;

    std::uint64_t m_epoch = nextEpoch();
    std::vector<Style> m_styles;
    std::vector<std::uint32_t> m_refs;
    std::vector<std::uint32_t> m_free;
    Index m_lookup;
};

} // namespace AfterglowVt
