// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ShaderLibrary.h"
#include <PhosphorAnimation/AnimatedValue.h>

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
    /// Adds @p program after the configured @p chain of @p pane alone, as a
    /// new instance. @p run: the command run whose end releases it, 0 for
    /// none. Returns an error, or empty with the instance ID in @p instance.
    QString push(const QString& owner, quint64 run, quint32 pane, const QString& chain,
                 const AfterglowRender::ShaderProgramPtr& program, QString& instance);
    /// Releases the owner's push @p instance. Returns its pane, or 0 when the
    /// owner has no such push (released already, or never made).
    quint32 release(const QString& owner, const QString& instance);
    /// Releases the pushes that run @p run of @p owner made. Returns their panes.
    QList<quint32> releaseRun(const QString& owner, quint64 run);
    /// What @p pane runs after the configured chains.
    AfterglowRender::PaneShaderChains paneChains(quint32 pane) const;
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
        quint32 pane = 0; ///< a push's pane: only it lists and runs the instance. 0 for every pane
    };
    struct Push
    {
        QString owner;
        quint64 run = 0;
        quint32 pane = 0;
        QString chain;
        AfterglowRender::ShaderProgramPtr program;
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
};
}
