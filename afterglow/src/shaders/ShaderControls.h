// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ShaderLibrary.h"
#include <PhosphorAnimation/AnimatedValue.h>

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace Afterglow {
/// GUI-thread scene state. Rebuilding invalidates the IDs of the configured
/// instances and retires all overrides. The packs that scripts push stay.
class ShaderControls
{
public:
    explicit ShaderControls(ShaderLibrary& library)
        : m_library(library)
    {
    }
    void setClock(PhosphorAnimation::IMotionClock* clock)
    {
        m_clock = clock;
    }
    /// Moves transitions on; true while any is still running.
    bool advance();
    void rebuild(AfterglowRender::ShaderChains& chains);
    QVariantList describe(quint32 pane) const;
    QString update(const QString& owner, const QList<quint32>& panes, const QString& instance, const QString& scope,
                   const QVariantMap& values, const QVariantMap& transition = {});
    AfterglowRender::ShaderParameterMap values(quint32 pane) const;
    /// Releases the owner's overrides and pushes. Returns the panes whose
    /// pushes changed.
    QList<quint32> clearOwner(const QString& owner);
    /// Releases the pane's overrides and pushes. True if it had pushes.
    bool removePane(quint32 pane);

    /// Pushes per pane at most.
    static constexpr int MaxPushesPerPane = 8;
    /// Script render graphs on one pane at most. Each counts as a push too.
    static constexpr int MaxGraphsPerPane = 4;
    /// Script render graphs of the window at most, on the window chain and
    /// as window backgrounds together. They are not pushes of a pane.
    static constexpr int MaxWindowGraphs = 4;
    /// Adds @p program after the configured @p chain of @p pane alone, as a
    /// new instance. @p run: the command run whose end releases it, 0 for
    /// none. A script render graph (graphId()) gives its uniforms as
    /// @p parameters (graphParameters()), in the form of
    /// ShaderLibrary::parameters(): a pack has its own. A script render
    /// graph on the "window" chain, or one with windowBackground() on the
    /// "background" chain, belongs to the window, not to @p pane: it has
    /// pane 0, every pane lists it, and windowGraphs() gives it. Returns an
    /// error, or empty with the instance ID in @p instance.
    QString push(const QString& owner, quint64 run, quint32 pane, const QString& chain,
                 const AfterglowRender::ShaderProgramPtr& program, QString& instance,
                 const std::optional<QVariantList>& parameters = std::nullopt);
    /// Releases the owner's push @p instance. Returns its pane (0 for a
    /// window graph: windowGraphs() changed), or none when the owner has no
    /// such push (released already, or never made).
    std::optional<quint32> release(const QString& owner, const QString& instance);
    /// Releases the pushes that run @p run of @p owner made. Returns their
    /// panes, with 0 when a window graph went.
    QList<quint32> releaseRun(const QString& owner, quint64 run);
    /// Releases the push of script render graph @p graph, of @p owner, or of
    /// any owner when @p owner is empty. Returns its pane (0 for a window
    /// graph), or none.
    std::optional<quint32> releaseGraph(const QString& owner, std::uint64_t graph);
    /// A push holds script render graph @p graph.
    bool holdsGraph(std::uint64_t graph) const;
    /// The program that the push of script render graph @p graph of
    /// @p owner (of any owner when @p owner is empty) holds, or null. @p pane
    /// gets its pane (0 for a window graph).
    AfterglowRender::ShaderProgramPtr graphProgram(const QString& owner, std::uint64_t graph,
                                                   quint32* pane = nullptr) const;
    /// Gives the push of script render graph @p graph of @p owner the new
    /// @p program (graph_update), with the same instance, chain and run.
    /// @p parameters are its uniforms (graphParameters()). An override keeps
    /// the value of each uniform that @p parameters has with the same name
    /// and type, clamped into its new range: the values of the others go.
    /// False when no push of @p owner holds the graph, or when @p program
    /// would move it between a pane and the window.
    bool updateGraph(const QString& owner, std::uint64_t graph, const AfterglowRender::ShaderProgramPtr& program,
                     const QVariantList& parameters);
    /// Sets uniforms of script render graph @p graph of @p owner
    /// (graph_frame), checked as shader_parameters checks them. Each value
    /// replaces the one that @p owner set before for that uniform, and wins
    /// over older values of other owners. The other uniforms keep their
    /// values, and a transition that runs goes on for them. Returns an
    /// error, and changes nothing then.
    QString setGraphValues(const QString& owner, std::uint64_t graph, const QVariantMap& values);
    /// The ID of the script render graph that @p program ends, or 0 for a pack.
    static std::uint64_t graphId(const AfterglowRender::ShaderProgram& program);
    /// The script render graphs that @p pane runs.
    int graphsOn(quint32 pane) const;
    /// Every script render graph that a push holds, in the order of the pushes.
    std::vector<std::uint64_t> graphs() const;
    /// The script render graphs whose pushes went since the last call, in
    /// the order they went: a release, the end of a run, the pane, the owner.
    /// The renderer keeps their state until the window ends them.
    std::vector<std::uint64_t> takeEndedGraphs()
    {
        return std::exchange(m_endedGraphs, {});
    }
    /// What @p pane runs after the configured chains.
    AfterglowRender::PaneShaderChains paneChains(quint32 pane) const;
    /// The script render graphs of the window, in the order they came.
    AfterglowRender::WindowGraphs windowGraphs() const;
    /// Some pushed program matches @p test.
    template<typename Test>
    bool anyPushed(Test test) const
    {
        return std::any_of(m_pushes.begin(), m_pushes.end(), [&](const Push& push) {
            return test(*push.program);
        });
    }

private:
    struct Instance
    {
        AfterglowRender::ShaderProgramPtr program;
        QString layer;
        QVariantList parameters;
        quint32 pane =
            0; ///< a push's pane: only it lists and runs the instance. 0 for every pane, and for a window graph
        std::uint64_t graph = 0; ///< a script render graph: its ID. Its parameters are its uniforms
    };
    struct Push
    {
        QString owner;
        quint64 run = 0;
        quint32 pane = 0; ///< 0 for a window graph
        QString chain;
        AfterglowRender::ShaderProgramPtr program;
        QVariantList parameters; ///< a script render graph: its uniforms (graphParameters())
    };
    /// Removes the pushes that @p test matches, with their instances and
    /// overrides. Returns their panes.
    template<typename Test>
    QList<quint32> releaseIf(Test test);
    struct Transition
    {
        AfterglowRender::ShaderParameterValues from, target;
        std::uint32_t discrete = 0;
        PhosphorAnimation::AnimatedValue<qreal> progress;
    };
    struct Override
    {
        QString owner;
        quint32 pane;
        QString instance;
        AfterglowRender::ShaderParameterValues packed;
        std::shared_ptr<Transition> transition;
    };
    PhosphorAnimation::IMotionClock* m_clock = nullptr;
    ShaderLibrary& m_library;
    QList<Instance> m_instances;
    QList<Override> m_overrides; // last write wins per parameter, across owners
    QList<Push> m_pushes; // in the order that they run on their panes
    std::vector<std::uint64_t> m_endedGraphs; ///< takeEndedGraphs()
};
}
