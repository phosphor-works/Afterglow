// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <AfterglowRender/GraphProgram.h>

#include <QString>
#include <QVariant>
#include <QVariantList>

namespace Afterglow {

/// The spec of afterglow.graph, read from the table that a script gave
/// (docs/SCRIPTING.md, "Render graphs"). The keys are snake_case, and the
/// code of each stage is in the spec, not in a file.
struct ScriptGraphSpec
{
    AfterglowRender::GraphSpec spec;
    /// The chain that the graph joins: background, text, cursor or pane of
    /// its pane, or window. A window graph (window, or background with
    /// spec.windowBackground) belongs to the window of the pane.
    QString chain = QStringLiteral("text");
    /// The on_graph_frame calls each second, 0 to MaxGraphFrameRate. 0: none.
    double frameRate = 0;
};

/// The most on_graph_frame calls of one graph each second (frame_rate).
inline constexpr int MaxGraphFrameRate = 120;

/// Reads @p value, the spec table of afterglow.graph, into @p out. Checks
/// the types and the names of the fields. GraphProgram::validate() checks
/// the rules and limits of the graph after it. Returns an error, or empty.
QString readScriptGraph(const QVariant& value, ScriptGraphSpec& out);

/// The uniforms of @p spec as the parameters of a shader instance
/// (ShaderLibrary::parameters()): id, name, type, default, slot, supported,
/// unit, min and max. Numbers take the lanes of customParams and colors the
/// slots of customColors, each in the order of their names, as
/// ShaderProgram::compileGraph() gives them.
QVariantList graphParameters(const AfterglowRender::GraphSpec& spec);

} // namespace Afterglow
