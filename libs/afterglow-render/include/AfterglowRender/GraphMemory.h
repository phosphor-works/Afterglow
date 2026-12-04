// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <cstdint>

namespace AfterglowRender {

/// The GPU memory that the render graphs of the process hold together, against
/// one limit. GpuDevice keeps the one of the process (GpuDevice::graphMemory()).
/// A graph reserves what its targets and storage buffers take before it makes
/// them (GraphProgram::memory()), and gives it back when they go. Only the GUI
/// thread uses it.
class GraphMemory
{
public:
    /// The default limit: 256 MiB.
    static constexpr std::uint64_t DefaultLimit = 256ull * 1024 * 1024;

    explicit GraphMemory(std::uint64_t limit = DefaultLimit) noexcept
        : m_limit(limit)
    {
    }

    std::uint64_t limit() const noexcept
    {
        return m_limit;
    }
    /// A lower limit frees nothing: the graphs that hold memory keep it, and
    /// a new reservation waits until the use is below the limit.
    void setLimit(std::uint64_t bytes) noexcept
    {
        m_limit = bytes;
    }
    std::uint64_t used() const noexcept
    {
        return m_used;
    }
    /// Whether @p bytes more fit under the limit.
    bool fits(std::uint64_t bytes) const noexcept
    {
        return m_used <= m_limit && bytes <= m_limit - m_used;
    }
    /// Counts @p bytes as used, if they fit. Returns false, and counts
    /// nothing, when they do not.
    bool reserve(std::uint64_t bytes) noexcept
    {
        if (!fits(bytes))
            return false;
        m_used += bytes;
        return true;
    }
    /// Gives back @p bytes of an earlier reservation.
    void release(std::uint64_t bytes) noexcept
    {
        m_used = bytes < m_used ? m_used - bytes : 0;
    }

private:
    std::uint64_t m_limit;
    std::uint64_t m_used = 0;
};

} // namespace AfterglowRender
