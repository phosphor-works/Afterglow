// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/afterglowrender_export.h>

#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <vector>

namespace AfterglowRender {

/// The GPU time that the script graphs of a window may take
/// (Scripts.graphGpuBudget and Scripts.graphGpuFrameLimit).
struct GraphTimeLimits
{
    /// One frame of the window that ran a graph and took more GPU time
    /// than this suspends the graphs of the window at once.
    double frameSeconds = 0.100;
    /// The mean GPU time of the window's frames over one second, above
    /// which the graphs of the window are suspended, when the mean was below
    /// it in the second before the newest graph started.
    double budgetSeconds = 0.008;
    bool operator==(const GraphTimeLimits&) const = default;
};

/// The GPU time policy of the script graphs of one window (section 9.3 of the
/// render graph RFC). Afterglow has one QRhi, and a slow GPU frame of one
/// window delays all windows, so a window whose graphs make its frames slow
/// stops running them. The policy knows only the GPU time of whole frames
/// (QRhiCommandBuffer::lastCompletedGpuTime()), not which graph is slow, so it
/// suspends all graphs of the window.
///
/// A suspended graph does not run: its step shows its input, and its state
/// stays. resume() starts it again (graph_update). A graph that is suspended
/// StrikeCount times in StrikeSeconds ends: it stays stopped until forget().
///
/// No Qt and no GPU: the tests give it recorded frame times.
class AFTERGLOWRENDER_EXPORT GraphTimePolicy
{
public:
    /// Suspensions for GPU time that end a graph, in this many seconds.
    static constexpr int StrikeCount = 3;
    static constexpr double StrikeSeconds = 60;
    /// The span of the mean, and of the second before a graph starts.
    static constexpr double MeanSeconds = 1;

    /// A completed frame of the window.
    struct Frame
    {
        double at = 0; ///< when the frame was recorded, in seconds on a steady clock
        double gpuSeconds = 0; ///< its GPU time; 0 when the device did not give one
        std::vector<std::uint64_t> graphs; ///< the script graphs that ran in it
    };
    /// A graph that the policy suspended or ended.
    struct Change
    {
        std::uint64_t graph = 0;
        bool ended = false; ///< StrikeCount suspensions in StrikeSeconds
        bool operator==(const Change&) const = default;
    };

    /// Counts @p frame. @p windowGraphs are the script graphs that the window
    /// holds now, which a suspension stops with the graphs of the frame.
    /// Returns the graphs that this frame suspended or ended, in order of ID.
    std::vector<Change> add(const Frame& frame, const std::vector<std::uint64_t>& windowGraphs,
                            const GraphTimeLimits& limits);
    /// Starts suspended graph @p graph again. Its next frame starts it
    /// for the mean, as a new graph does. An ended graph stays stopped.
    void resume(std::uint64_t graph);
    /// Forgets @p graph: it ended, by its owner or by this policy.
    void forget(std::uint64_t graph);
    /// Whether @p graph is suspended or ended here.
    bool stopped(std::uint64_t graph) const
    {
        return m_stopped.contains(graph);
    }
    const std::set<std::uint64_t>& stoppedGraphs() const noexcept
    {
        return m_stopped;
    }
    bool ended(std::uint64_t graph) const
    {
        return m_ended.contains(graph);
    }

private:
    struct Sample
    {
        double at = 0;
        double gpuSeconds = 0;
    };
    /// The mean GPU time of the samples in (from, to]. 0 with none: a
    /// window that drew no frame took no GPU time.
    double mean(double from, double to) const;
    std::vector<Change> suspend(double at, const std::vector<std::uint64_t>& windowGraphs,
                                const std::vector<std::uint64_t>& frameGraphs);

    std::deque<Sample> m_samples; ///< frames with a GPU time, oldest first
    std::set<std::uint64_t> m_running; ///< graphs that ran since they started
    double m_newestStart = 0; ///< when the newest of m_running started
    double m_meanBefore = 0; ///< the mean in the second before m_newestStart
    std::set<std::uint64_t> m_stopped; ///< suspended or ended
    std::set<std::uint64_t> m_ended;
    std::map<std::uint64_t, std::deque<double>> m_suspensions; ///< the times of each graph's suspensions
};

} // namespace AfterglowRender
