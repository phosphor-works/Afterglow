// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>

namespace AfterglowRender {

/// A map that keeps its entries under a byte limit. Each entry has a cost in
/// bytes that the caller gives. An insert removes the least recently used
/// entries until the costs fit the limit again. A find makes its entry the
/// most recently used.
///
/// Once a caller started generations (newGeneration()), entries used in the
/// current one are never removed: when one frame uses more than the limit,
/// the cache keeps that frame's entries, so the next frame does not do the
/// work again. It goes back under the limit at the first insert of a later
/// generation.
///
/// A reference that find() or insert() returns stays valid until the entry is
/// removed: by insert() of another key, clear() or setLimit().
template<class Key, class Value, class Hash = std::hash<Key>>
class LruCache
{
public:
    explicit LruCache(std::size_t limitBytes)
        : m_limit(limitBytes)
    {
    }
    LruCache(const LruCache&) = delete;
    LruCache& operator=(const LruCache&) = delete;

    /// The value of @p key, made the most recently used; null when absent.
    const Value* find(const Key& key)
    {
        const auto it = m_map.find(key);
        if (it == m_map.end())
            return nullptr;
        touch(it->second);
        return &it->second.value;
    }

    /// Adds @p value for @p key, which must be absent, at a cost of
    /// @p bytes, then removes least recently used entries of earlier
    /// generations until the total fits the limit. The new entry stays,
    /// even when it alone is over the limit.
    const Value& insert(const Key& key, Value&& value, std::size_t bytes)
    {
        auto [it, added] = m_map.try_emplace(key);
        Node& node = it->second;
        if (!added) {
            m_bytes -= node.bytes;
            unlink(node);
        }
        node.value = std::move(value);
        node.key = &it->first;
        node.bytes = bytes;
        m_bytes += bytes;
        node.generation = m_generation;
        pushFront(node);
        trim();
        return node.value;
    }

    /// Starts a generation: entries that later calls do not use become
    /// candidates for removal again.
    void newGeneration()
    {
        ++m_generation;
        m_generations = true;
    }

    void setLimit(std::size_t limitBytes)
    {
        m_limit = limitBytes;
        trim();
    }

    void clear()
    {
        m_map.clear();
        m_newest = m_oldest = nullptr;
        m_bytes = 0;
    }

    std::size_t size() const
    {
        return m_map.size();
    }
    std::size_t bytes() const
    {
        return m_bytes;
    }
    std::size_t limit() const
    {
        return m_limit;
    }

private:
    struct Node
    {
        Value value{};
        const Key* key = nullptr;
        Node* newer = nullptr;
        Node* older = nullptr;
        std::size_t bytes = 0;
        std::uint64_t generation = 0;
    };

    void unlink(Node& node)
    {
        (node.newer ? node.newer->older : m_newest) = node.older;
        (node.older ? node.older->newer : m_oldest) = node.newer;
        node.newer = node.older = nullptr;
    }
    void pushFront(Node& node)
    {
        node.older = m_newest;
        node.newer = nullptr;
        (m_newest ? m_newest->newer : m_oldest) = &node;
        m_newest = &node;
    }
    void touch(Node& node)
    {
        node.generation = m_generation;
        if (&node == m_newest)
            return;
        unlink(node);
        pushFront(node);
    }
    void trim()
    {
        // The list runs from the most to the least recently used: once the
        // oldest is of this generation, every entry is.
        while (m_bytes > m_limit && m_oldest && (!m_generations || m_oldest->generation != m_generation)) {
            Node* victim = m_oldest;
            m_bytes -= victim->bytes;
            unlink(*victim);
            // By iterator: the key belongs to the node that goes.
            m_map.erase(m_map.find(*victim->key));
        }
    }

    // Nodes of an unordered_map keep their address when it rehashes, so the
    // list can link them directly.
    std::unordered_map<Key, Node, Hash> m_map;
    Node* m_newest = nullptr;
    Node* m_oldest = nullptr;
    std::size_t m_bytes = 0;
    std::size_t m_limit;
    std::uint64_t m_generation = 0;
    bool m_generations = false;
};

} // namespace AfterglowRender
