// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

// The GPU time policy of script graphs, with recorded frame times. These
// tests need no GPU.

#include <AfterglowRender/GraphTimePolicy.h>

#include <gtest/gtest.h>

#include <vector>

using namespace AfterglowRender;

namespace {

using Change = GraphTimePolicy::Change;
using Graphs = std::vector<std::uint64_t>;

constexpr double Frame = 1.0 / 60;

/// Frames of @p gpuMs each from @p from for @p seconds, 60 in each second,
/// that ran @p graphs. Returns the changes of all of them, and moves @p from
/// past the last.
std::vector<Change> frames(GraphTimePolicy& policy, double& from, double seconds, double gpuMs, const Graphs& graphs,
                           const Graphs& window, const GraphTimeLimits& limits = {})
{
    std::vector<Change> changes;
    const int count = int(seconds / Frame + 0.5);
    for (int i = 0; i < count; ++i) {
        const auto made = policy.add({from, gpuMs / 1000, graphs}, window, limits);
        changes.insert(changes.end(), made.begin(), made.end());
        from += Frame;
    }
    return changes;
}

} // namespace

TEST(GraphTime, AFrameOverTheFrameLimitSuspendsEveryGraphOfTheWindow)
{
    GraphTimePolicy policy;
    double at = 10;
    EXPECT_TRUE(frames(policy, at, 0.5, 2, {1}, {1, 2}).empty());
    // Graph 2 is on a pane that does not show: it is suspended too, as the
    // policy cannot tell which graph is slow.
    EXPECT_EQ(policy.add({at, 0.120, {1}}, {1, 2}, {}), (std::vector<Change>{{1, false}, {2, false}}));
    EXPECT_TRUE(policy.stopped(1));
    EXPECT_TRUE(policy.stopped(2));
    EXPECT_FALSE(policy.ended(1));
    // The frame limit is the setting's.
    GraphTimePolicy strict;
    at = 10;
    EXPECT_EQ(strict.add({at, 0.060, {1}}, {1}, {.frameSeconds = 0.050, .budgetSeconds = 0.008}),
              (std::vector<Change>{{1, false}}));
}

TEST(GraphTime, AFrameThatWasInFlightAtTheSuspensionCountsForNothing)
{
    GraphTimePolicy policy;
    double at = 10;
    ASSERT_EQ(policy.add({at, 0.400, {1}}, {1}, {}).size(), 1u);
    // The two frames in flight ran the same slow graph. They complete after
    // the suspension, and suspend nothing again: a strike needs a resume.
    EXPECT_TRUE(policy.add({at + Frame, 0.400, {1}}, {1}, {}).empty());
    EXPECT_TRUE(policy.add({at + 2 * Frame, 0.400, {1}}, {1}, {}).empty());
    policy.resume(1);
    EXPECT_EQ(policy.add({at + 3 * Frame, 0.400, {1}}, {1}, {}), (std::vector<Change>{{1, false}}));
    policy.resume(1);
    // The third suspension in 60 seconds ends the graph.
    EXPECT_EQ(policy.add({at + 4 * Frame, 0.400, {1}}, {1}, {}), (std::vector<Change>{{1, true}}));
    EXPECT_TRUE(policy.ended(1));
}

TEST(GraphTime, TheMeanSuspendsWhenTheWindowWasBelowTheBudgetBeforeTheNewestGraph)
{
    GraphTimePolicy policy;
    double at = 10;
    EXPECT_TRUE(frames(policy, at, 2, 3, {}, {}).empty());
    // 12 ms in each frame, under the frame limit: the mean is judged after
    // one whole second of the graph, not before.
    const double start = at;
    double suspendedAt = 0;
    for (int i = 0; i < 120 && suspendedAt == 0; ++i) {
        if (!policy.add({at, 0.012, {7}}, {7}, {}).empty())
            suspendedAt = at;
        at += Frame;
    }
    EXPECT_GE(suspendedAt - start, GraphTimePolicy::MeanSeconds - 1e-9);
    EXPECT_LT(suspendedAt - start, GraphTimePolicy::MeanSeconds + Frame);
    EXPECT_TRUE(policy.stopped(7));
}

TEST(GraphTime, AWindowThatWasOverTheBudgetBeforeTheGraphIsNotSuspendedForTheMean)
{
    GraphTimePolicy policy;
    double at = 10;
    // The window is over the budget with no graph: no graph is to blame.
    EXPECT_TRUE(frames(policy, at, 2, 12, {}, {}).empty());
    EXPECT_TRUE(frames(policy, at, 3, 12, {3}, {3}).empty());
    EXPECT_FALSE(policy.stopped(3));
    // The 100 ms rule still applies.
    EXPECT_EQ(policy.add({at, 0.150, {3}}, {3}, {}), (std::vector<Change>{{3, false}}));
}

TEST(GraphTime, AWindowWithNoGraphIsNeverSuspended)
{
    GraphTimePolicy policy;
    double at = 10;
    EXPECT_TRUE(frames(policy, at, 2, 20, {}, {}).empty());
    // A slow frame in which no graph ran (its pane does not show) is not
    // the graph's either.
    EXPECT_TRUE(policy.add({at, 0.300, {}}, {4}, {}).empty());
    EXPECT_FALSE(policy.stopped(4));
}

TEST(GraphTime, ADeviceWithNoGpuTimeSuspendsNothing)
{
    GraphTimePolicy policy;
    double at = 10;
    EXPECT_TRUE(frames(policy, at, 3, 0, {1}, {1}).empty());
    EXPECT_FALSE(policy.stopped(1));
}

TEST(GraphTime, AResumedGraphStartsTheBudgetFromZero)
{
    GraphTimePolicy policy;
    double at = 10;
    EXPECT_TRUE(frames(policy, at, 1, 2, {}, {}).empty());
    EXPECT_FALSE(frames(policy, at, 1.5, 12, {5}, {5}).empty());
    // Suspended: the step shows its input, which takes little GPU time.
    EXPECT_TRUE(frames(policy, at, 1, 2, {}, {5}).empty());
    policy.resume(5);
    EXPECT_FALSE(policy.stopped(5));
    // The mean starts again with its first frame after the resume.
    EXPECT_TRUE(frames(policy, at, 0.9, 12, {5}, {5}).empty());
    EXPECT_FALSE(policy.stopped(5));
    EXPECT_FALSE(frames(policy, at, 0.2, 12, {5}, {5}).empty());
    EXPECT_TRUE(policy.stopped(5));
}

TEST(GraphTime, SuspensionsOlderThanTheStrikeWindowDoNotEndAGraph)
{
    GraphTimePolicy policy;
    const double seconds[] = {10, 40, 75, 90};
    std::vector<Change> last;
    for (const double at : seconds) {
        policy.resume(1);
        last = policy.add({at, 0.200, {1}}, {1}, {});
        ASSERT_EQ(last.size(), 1u);
        // 10, 40 and 75 are not in one span of 60 s. 40, 75 and 90 are.
        EXPECT_EQ(last.front().ended, at == 90) << at;
    }
    // An ended graph does not resume. Its owner ends it, and the policy
    // forgets it.
    policy.resume(1);
    EXPECT_TRUE(policy.stopped(1));
    policy.forget(1);
    EXPECT_FALSE(policy.stopped(1));
    EXPECT_FALSE(policy.ended(1));
}

TEST(GraphTime, ANewGraphIsTheNewestAndTheOthersAreSuspendedWithIt)
{
    GraphTimePolicy policy;
    double at = 10;
    // Graph 1 runs cheaply for two seconds. Graph 2 starts, and the window
    // goes over the budget one second later: both are suspended.
    EXPECT_TRUE(frames(policy, at, 2, 4, {1}, {1}).empty());
    const auto changes = frames(policy, at, 1.1, 14, {1, 2}, {1, 2});
    EXPECT_EQ(changes, (std::vector<Change>{{1, false}, {2, false}}));
}

// The GPU times that Render.ASlowGraphIsSuspendedAndItsWindowRecoversItsFrameRate
// recorded on an RX 9070 XT (RADV): plain frames, then the two frames in
// flight that ran the slow graph, in the order that they completed, then
// plain frames again. The first slow frame suspends it. The second ran
// before the suspension, and counts for nothing.
TEST(GraphTime, TheRecordedFramesOfASlowGraphSuspendItOneTime)
{
    GraphTimePolicy policy;
    const struct
    {
        double gpu;
        bool graph;
        std::vector<Change> changes;
    } recorded[] = {{0.00001, false, {}}, {0.00001, false, {}}, {0.37525, true, {{33, false}}}, {0.32132, true, {}},
                    {0.00002, false, {}}, {0.00002, false, {}}, {0.00001, false, {}},           {0.00001, false, {}}};
    double at = 10;
    for (const auto& frame : recorded) {
        EXPECT_EQ(policy.add({at, frame.gpu, frame.graph ? Graphs{33} : Graphs{}}, {33}, {}), frame.changes) << at;
        at += frame.gpu + 0.001;
    }
    EXPECT_TRUE(policy.stopped(33));
}

// The mean that Render.AGraphOverTheBudgetIsSuspendedAfterOneSecond
// recorded: frames of 0.01 ms with no graph, then frames of 1.47 ms with it,
// 312 in 1.008 s, and a budget half way between, 0.74 ms. The graph is
// suspended after one second of its frames.
TEST(GraphTime, TheRecordedMeanOfAGraphSuspendsItAfterOneSecond)
{
    GraphTimePolicy policy;
    const GraphTimeLimits limits{.frameSeconds = 10, .budgetSeconds = 0.00074};
    const double interval = 1.008 / 312;
    double at = 10;
    for (int i = 0; i < 400; ++i, at += interval)
        ASSERT_TRUE(policy.add({at, 0.00001, {}}, {}, limits).empty());
    const double start = at;
    int frames = 0;
    for (; frames < 1000 && !policy.stopped(35); ++frames, at += interval)
        policy.add({at, 0.00147, {35}}, {35}, limits);
    EXPECT_TRUE(policy.stopped(35));
    EXPECT_NEAR(at - start, 1.0, 2 * interval);
    EXPECT_NEAR(frames, 310, 3);
}
