// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowVt/Cell.h>
#include <AfterglowVt/RichText.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace AfterglowVt::detail {

/// History rows that a Screen gives to the packer thread to turn into rich
/// text (RichText::encode()). The thread reads only the cells that the job
/// points to. The Screen does not change or free those cells, and does not
/// read @c out, until the job is Done (Screen::settlePacking()).
struct PackJob
{
    enum State : int {
        Queued,
        Running,
        Done
    };

    /// The stable id of each row, its cells and their count.
    std::vector<std::uint64_t> ids;
    std::vector<const Cell*> cells;
    std::vector<std::uint16_t> counts;
    /// The rich text of the first @c packed rows, one after the other: row
    /// i has the bytes from offsets[i] to offsets[i + 1], none when rich text
    /// cannot hold it. The Screen copies them to texts of its own, so that the
    /// thread that parses frees each text where it was made: a free from
    /// another thread's heap waits for that heap's lock.
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint32_t> offsets;
    std::vector<std::uint8_t> plain;
    std::size_t packed = 0;
    /// Done until the Screen gives the job its rows: the Screen fills a job
    /// only while it is Done, and the packer takes only a queued one, also
    /// from a stale entry of its queue.
    std::atomic<int> state{Done};
    /// Stops a running job after the row that it packs.
    std::atomic<bool> cancelled{false};

    /// Takes a queued job for the calling thread, which then calls run().
    bool claim() noexcept
    {
        int queued = Queued;
        return state.compare_exchange_strong(queued, Running, std::memory_order_acquire);
    }
    /// Packs the rows, up to a cancel, and marks the job Done.
    void run();
    /// Returns when the job is Done.
    void wait() const noexcept
    {
        for (int s = state.load(std::memory_order_acquire); s != Done; s = state.load(std::memory_order_acquire))
            state.wait(s, std::memory_order_acquire);
    }
    bool done() const noexcept
    {
        return state.load(std::memory_order_acquire) == Done;
    }
};

/// The threads that pack the history rows of every Screen of the process.
/// A thread starts when a job waits and no thread is free, up to
/// maxThreads(): one thread keeps up with about four panes that flood at
/// once. The threads stop when the last Screen that holds the packer goes.
class HistoryPacker
{
public:
    static std::shared_ptr<HistoryPacker> shared();

    HistoryPacker() = default;
    ~HistoryPacker();
    HistoryPacker(const HistoryPacker&) = delete;
    HistoryPacker& operator=(const HistoryPacker&) = delete;

    void submit(std::shared_ptr<PackJob> job);
    /// A quarter of the processors, from 1 to 8.
    static std::size_t maxThreads() noexcept
    {
        return std::clamp<std::size_t>(std::thread::hardware_concurrency() / 4, 1, 8);
    }

private:
    void loop();

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<std::shared_ptr<PackJob>> m_queue;
    bool m_stopping = false;
    /// The threads that wait for a job.
    std::size_t m_idle = 0;
    std::vector<std::thread> m_threads;
};

} // namespace AfterglowVt::detail
