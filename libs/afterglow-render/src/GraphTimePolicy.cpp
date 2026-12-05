// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/GraphTimePolicy.h>

#include <algorithm>

namespace AfterglowRender {

std::vector<GraphTimePolicy::Change>
GraphTimePolicy::add(const Frame& frame, const std::vector<std::uint64_t>& windowGraphs, const GraphTimeLimits& limits)
{
    // A frame that ran a graph that is stopped now was recorded before the
    // suspension, and completed after it: its time is the time that
    // suspended the graph, or a frame of the same graphs. It counts for
    // nothing, so that one slow graph is not suspended two times.
    if (std::any_of(frame.graphs.begin(), frame.graphs.end(), [this](std::uint64_t graph) {
            return m_stopped.contains(graph);
        }))
        return {};
    // A graph that runs for the first time, or for the first time after a
    // resume, starts here: the mean counts from this frame on, and the
    // second before it says whether the window was over the budget before.
    for (const std::uint64_t graph : frame.graphs) {
        if (m_running.insert(graph).second) {
            m_newestStart = frame.at;
            m_meanBefore = mean(frame.at - MeanSeconds, frame.at);
        }
    }
    // A device that gives no GPU time (0) leaves no sample.
    if (frame.gpuSeconds > 0)
        m_samples.push_back({frame.at, frame.gpuSeconds});
    while (!m_samples.empty() && m_samples.front().at <= frame.at - 2 * MeanSeconds)
        m_samples.pop_front();
    if (!frame.graphs.empty() && frame.gpuSeconds > limits.frameSeconds)
        return suspend(frame.at, windowGraphs, frame.graphs);
    // The mean over one whole second since the newest graph started. A
    // window that was over the budget before it, or that has no graph, is
    // not the graphs' fault.
    if (!m_running.empty() && frame.at - m_newestStart >= MeanSeconds && m_meanBefore <= limits.budgetSeconds
        && mean(frame.at - MeanSeconds, frame.at) > limits.budgetSeconds)
        return suspend(frame.at, windowGraphs, frame.graphs);
    return {};
}

void GraphTimePolicy::resume(std::uint64_t graph)
{
    if (!m_ended.contains(graph))
        m_stopped.erase(graph);
}

void GraphTimePolicy::forget(std::uint64_t graph)
{
    m_running.erase(graph);
    m_stopped.erase(graph);
    m_ended.erase(graph);
    m_suspensions.erase(graph);
}

double GraphTimePolicy::mean(double from, double to) const
{
    double sum = 0;
    int count = 0;
    for (const Sample& sample : m_samples) {
        if (sample.at > from && sample.at <= to) {
            sum += sample.gpuSeconds;
            ++count;
        }
    }
    return count > 0 ? sum / count : 0;
}

std::vector<GraphTimePolicy::Change> GraphTimePolicy::suspend(double at, const std::vector<std::uint64_t>& windowGraphs,
                                                              const std::vector<std::uint64_t>& frameGraphs)
{
    // All graphs of the window, not the newest: the newest is possibly not
    // the slow one.
    std::set<std::uint64_t> graphs(windowGraphs.begin(), windowGraphs.end());
    graphs.insert(frameGraphs.begin(), frameGraphs.end());
    std::vector<Change> changes;
    for (const std::uint64_t graph : graphs) {
        if (!m_stopped.insert(graph).second)
            continue;
        m_running.erase(graph);
        std::deque<double>& times = m_suspensions[graph];
        times.push_back(at);
        while (!times.empty() && times.front() <= at - StrikeSeconds)
            times.pop_front();
        const bool ended = int(times.size()) >= StrikeCount;
        if (ended)
            m_ended.insert(graph);
        changes.push_back({graph, ended});
    }
    // The budget counts from zero for the graphs that start again.
    m_samples.clear();
    return changes;
}

} // namespace AfterglowRender
