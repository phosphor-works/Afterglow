// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "HistoryPacker.h"

#include <pthread.h>

namespace AfterglowVt::detail {

void PackJob::run()
{
    offsets.reserve(cells.size() + 1);
    plain.reserve(cells.size());
    offsets.push_back(0);
    std::size_t i = 0;
    for (; i < cells.size(); ++i) {
        if (cancelled.load(std::memory_order_relaxed))
            break;
        bool allPlain = true;
        RichText::encodeTo(cells[i], counts[i], bytes, allPlain);
        plain.push_back(allPlain);
        offsets.push_back(std::uint32_t(bytes.size()));
    }
    packed = i;
    state.store(Done, std::memory_order_release);
    state.notify_all();
}

std::shared_ptr<HistoryPacker> HistoryPacker::shared()
{
    static std::mutex mutex;
    static std::weak_ptr<HistoryPacker> current;
    std::lock_guard lock(mutex);
    std::shared_ptr<HistoryPacker> packer = current.lock();
    if (!packer) {
        packer = std::make_shared<HistoryPacker>();
        current = packer;
    }
    return packer;
}

HistoryPacker::~HistoryPacker()
{
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
    }
    m_wake.notify_all();
    for (std::thread& thread : m_threads)
        thread.join();
}

void HistoryPacker::submit(std::shared_ptr<PackJob> job)
{
    {
        std::lock_guard lock(m_mutex);
        m_queue.push_back(std::move(job));
        // A job that would wait behind another gets a thread of its own.
        if (m_idle < m_queue.size() && m_threads.size() < maxThreads()) {
            ++m_idle; // counts as waiting until it takes the job
            m_threads.emplace_back([this] {
                loop();
            });
        }
    }
    m_wake.notify_one();
}

void HistoryPacker::loop()
{
    pthread_setname_np(pthread_self(), "afterglow-pack");
    for (;;) {
        std::shared_ptr<PackJob> job;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this] {
                return m_stopping || !m_queue.empty();
            });
            if (m_stopping)
                return;
            job = std::move(m_queue.front());
            m_queue.pop_front();
            --m_idle;
        }
        // A Screen that waits for its job runs it itself.
        if (job->claim())
            job->run();
        std::lock_guard lock(m_mutex);
        ++m_idle;
    }
}

} // namespace AfterglowVt::detail
