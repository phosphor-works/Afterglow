// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/GraphProgram.h>

#include <PhosphorShaders/ShaderEntryPoint.h>

#include <QRegularExpression>

#include <cmath>
#include <map>

namespace AfterglowRender {

namespace {

const QString OutName = QStringLiteral("out");

bool fail(QString* error, const QString& message)
{
    if (error)
        *error = message;
    return false;
}

/// A name that becomes part of a GLSL identifier (in_<name>, u_<name>).
bool validName(const QString& name)
{
    static const QRegularExpression pattern(QStringLiteral("^[a-z0-9_]{1,%1}$").arg(GraphLimits::NameLength));
    return pattern.match(name).hasMatch();
}

bool validIncludeName(const QString& name)
{
    static const QRegularExpression pattern(
        QStringLiteral("^[A-Za-z0-9_./-]{1,%1}$").arg(GraphLimits::IncludeNameLength));
    return pattern.match(name).hasMatch();
}

/// Two targets that one pass writes are attachments of one render target:
/// they have the same size.
bool sameSize(const GraphTarget& a, const GraphTarget& b)
{
    return a.size ? b.size && *a.size == *b.size : !b.size && a.scale == b.scale;
}

bool validTarget(const QString& name, const GraphTarget& target, QString* error)
{
    if (!validName(name) || name == OutName)
        return fail(
            error,
            QStringLiteral("Target \"%1\": a name is 1 to 32 characters of a-z, 0-9 and _, and not \"out\"").arg(name));
    if (target.size) {
        const auto side = [](int value) {
            return value >= GraphLimits::MinimumTargetSide && value <= GraphLimits::MaximumTargetSide;
        };
        if (!side(target.size->width()) || !side(target.size->height()))
            return fail(error, QStringLiteral("Target %1: each side of its size is 16 to 4096 pixels").arg(name));
    } else if (!std::isfinite(target.scale) || target.scale < GraphLimits::MinimumScale || target.scale > 1.0f) {
        return fail(error, QStringLiteral("Target %1: its scale is 0.125 to 1").arg(name));
    }
    return true;
}

bool validUniform(const QString& name, const GraphUniform& uniform, QString* error)
{
    if (!validName(name))
        return fail(error, QStringLiteral("Uniform \"%1\": a name is 1 to 32 characters of a-z, 0-9 and _").arg(name));
    const std::size_t values = uniform.type == GraphUniform::Type::Color ? 4 : 1;
    for (std::size_t i = 0; i < values; ++i)
        if (!std::isfinite(uniform.value[i]))
            return fail(error, QStringLiteral("Uniform %1: its default is not a finite number").arg(name));
    if (uniform.type == GraphUniform::Type::Color) {
        for (const float value : uniform.value)
            if (value < 0.0f || value > 1.0f)
                return fail(error, QStringLiteral("Uniform %1: each channel of a color is 0 to 1").arg(name));
        if (uniform.min || uniform.max)
            return fail(error, QStringLiteral("Uniform %1: a color has no minimum or maximum").arg(name));
        return true;
    }
    for (const auto& limit : {uniform.min, uniform.max})
        if (limit && !std::isfinite(*limit))
            return fail(error, QStringLiteral("Uniform %1: its limits are finite numbers").arg(name));
    if ((uniform.min && uniform.value[0] < *uniform.min) || (uniform.max && uniform.value[0] > *uniform.max))
        return fail(error, QStringLiteral("Uniform %1: its default is outside its minimum and maximum").arg(name));
    return true;
}

/// @p text with the comments of GLSL taken out: a note that names main() or
/// #version is not a definition.
QString withoutComments(const QString& text)
{
    static const QRegularExpression comment(QStringLiteral(R"(//[^\n]*|/\*.*?\*/)"),
                                            QRegularExpression::DotMatchesEverythingOption);
    QString result = text;
    return result.remove(comment);
}

/// @p text with each #include "name" replaced by spec.includes[name], at
/// any depth. #include <name> stays for the contract and the shared
/// directories. Fails on an include that the spec does not have, and on an
/// include that includes itself.
bool resolveIncludes(const GraphSpec& spec, const QString& text, QStringList& stack, QString& out, QString* error)
{
    static const QRegularExpression quoted(QStringLiteral(R"re(^\s*#\s*include\s*"([^"\n]*)"[^\n]*$)re"),
                                           QRegularExpression::MultilineOption);
    qsizetype from = 0;
    for (auto it = quoted.globalMatch(text); it.hasNext();) {
        const QRegularExpressionMatch match = it.next();
        out += QStringView(text).mid(from, match.capturedStart() - from);
        from = match.capturedEnd();
        const QString name = match.captured(1);
        const auto include = spec.includes.find(name);
        if (include == spec.includes.end())
            return fail(error, QStringLiteral("#include \"%1\" is not one of the graph's includes").arg(name));
        if (stack.contains(name))
            return fail(error, QStringLiteral("#include \"%1\" includes itself").arg(name));
        stack.push_back(name);
        const bool resolved = resolveIncludes(spec, QString::fromUtf8(include->second), stack, out, error);
        stack.pop_back();
        if (!resolved)
            return false;
        if (out.size() > GraphLimits::GraphBytes)
            return fail(error, QStringLiteral("The pass is over 256 KiB with its includes"));
    }
    out += QStringView(text).mid(from);
    return true;
}

/// The pass code @p code, resolved and checked: a pass leaves its entry
/// point, its version and its extensions to Afterglow.
std::optional<QByteArray> resolvedStage(const GraphSpec& spec, const QByteArray& code, QString* error)
{
    QStringList stack;
    QString text;
    if (!resolveIncludes(spec, QString::fromUtf8(code), stack, text, error))
        return std::nullopt;
    if (text.toUtf8().size() > GraphLimits::GraphBytes) {
        fail(error, QStringLiteral("The pass is over 256 KiB with its includes"));
        return std::nullopt;
    }
    static const QRegularExpression directive(QStringLiteral(R"(^\s*#\s*(version|extension)\b)"),
                                              QRegularExpression::MultilineOption);
    const QString stripped = withoutComments(text);
    if (const QRegularExpressionMatch match = directive.match(stripped); match.hasMatch()) {
        fail(error, QStringLiteral("A graph pass cannot have its own #%1").arg(match.captured(1)));
        return std::nullopt;
    }
    if (PhosphorShaders::definesMain(stripped)) {
        fail(error, QStringLiteral("A graph pass cannot define main()"));
        return std::nullopt;
    }
    return text.toUtf8();
}

/// customParams lane @p lane, as GLSL.
QString lane(int lane)
{
    static const char components[] = "xyzw";
    return QStringLiteral("customParams[%1].%2").arg(lane / 4).arg(QLatin1Char(components[lane % 4]));
}

} // namespace

bool GraphProgram::validate(const GraphSpec& spec, QString* error)
{
    if (spec.passes.empty() || spec.passes.size() > std::size_t(GraphLimits::Passes))
        return fail(error, QStringLiteral("A graph has 1 to 16 passes"));
    if (spec.targets.size() > std::size_t(GraphLimits::Targets))
        return fail(error, QStringLiteral("A graph has at most 8 targets"));
    if (spec.includes.size() > std::size_t(GraphLimits::Includes))
        return fail(error, QStringLiteral("A graph has at most 16 includes"));
    qsizetype bytes = 0;
    for (const auto& [name, code] : spec.includes) {
        if (!validIncludeName(name))
            return fail(error,
                        QStringLiteral("Include \"%1\": a name is 1 to 64 characters of letters, digits, _, -, . and /")
                            .arg(name));
        if (code.size() > GraphLimits::StageBytes)
            return fail(error, QStringLiteral("Include %1 is over 64 KiB").arg(name));
        bytes += code.size();
    }
    for (const auto& [name, target] : spec.targets)
        if (!validTarget(name, target, error))
            return false;
    int numbers = 0, colors = 0;
    for (const auto& [name, uniform] : spec.uniforms) {
        if (!validUniform(name, uniform, error))
            return false;
        ++(uniform.type == GraphUniform::Type::Color ? colors : numbers);
    }
    if (numbers > GraphLimits::NumberUniforms || colors > GraphLimits::ColorUniforms)
        return fail(error, QStringLiteral("A graph has at most 32 number uniforms and 16 color uniforms"));

    // The pass that writes each target, by name.
    std::map<QString, std::size_t> writers;
    for (std::size_t index = 0; index < spec.passes.size(); ++index) {
        const GraphPass& pass = spec.passes[index];
        const bool last = index + 1 == spec.passes.size();
        if (!validName(pass.name))
            return fail(error,
                        QStringLiteral("Pass \"%1\": a name is 1 to 32 characters of a-z, 0-9 and _").arg(pass.name));
        for (std::size_t other = 0; other < index; ++other)
            if (spec.passes[other].name == pass.name)
                return fail(error, QStringLiteral("Two passes have the name %1").arg(pass.name));
        if (pass.code.trimmed().isEmpty())
            return fail(error, QStringLiteral("Pass %1 has no code").arg(pass.name));
        if (pass.code.size() > GraphLimits::StageBytes || pass.quadVertex.size() > GraphLimits::StageBytes)
            return fail(error, QStringLiteral("Pass %1: each stage is at most 64 KiB").arg(pass.name));
        bytes += pass.code.size() + pass.quadVertex.size();
        if (last != (pass.output == OutName))
            return fail(error,
                        last ? QStringLiteral("The last pass, %1, writes \"out\"").arg(pass.name)
                             : QStringLiteral("Pass %1 writes \"out\", and only the last pass does").arg(pass.name));
        if (!last && !spec.targets.contains(pass.output))
            return fail(error,
                        QStringLiteral("Pass %1 writes \"%2\", which is not a target").arg(pass.name, pass.output));
        if (!last && !pass.quadVertex.isEmpty())
            return fail(
                error,
                QStringLiteral("Pass %1 has a quad vertex: only the pass that writes \"out\" has one").arg(pass.name));
        if (!pass.auxOutput.isEmpty()) {
            if (last)
                return fail(error, QStringLiteral("Pass %1 writes \"out\": it has no auxiliary output").arg(pass.name));
            const auto aux = spec.targets.find(pass.auxOutput);
            if (aux == spec.targets.end())
                return fail(error,
                            QStringLiteral("Pass %1 writes \"%2\" as its auxiliary output, which is not a target")
                                .arg(pass.name, pass.auxOutput));
            if (pass.auxOutput == pass.output)
                return fail(error, QStringLiteral("Pass %1 writes %2 two times").arg(pass.name, pass.output));
            if (!sameSize(aux->second, spec.targets.at(pass.output)))
                return fail(
                    error,
                    QStringLiteral("Pass %1: its output and its auxiliary output have different sizes").arg(pass.name));
        }
        if (pass.inputs.size() > std::size_t(GraphLimits::Inputs))
            return fail(error, QStringLiteral("Pass %1 has more than 8 inputs").arg(pass.name));
        for (const auto& [name, input] : pass.inputs) {
            if (!validName(name))
                return fail(error,
                            QStringLiteral("Pass %1, input \"%2\": a name is 1 to 32 characters of a-z, 0-9 and _")
                                .arg(pass.name, name));
            if (input.kind == GraphInput::Kind::Terminal)
                continue;
            const auto target = spec.targets.find(input.target);
            if (target == spec.targets.end())
                return fail(error,
                            QStringLiteral("Pass %1, input %2 reads \"%3\", which is not a target")
                                .arg(pass.name, name, input.target));
            if (input.previous) {
                if (!target->second.feedback)
                    return fail(error,
                                QStringLiteral("Pass %1, input %2 reads the last frame of %3, which has no feedback")
                                    .arg(pass.name, name, input.target));
            } else if (!writers.contains(input.target)) {
                return fail(error,
                            QStringLiteral("Pass %1, input %2 reads %3 before a pass writes it: read the "
                                           "previous frame, or move the pass")
                                .arg(pass.name, name, input.target));
            }
        }
        for (const QString& written : {pass.output, pass.auxOutput}) {
            if (written.isEmpty() || written == OutName)
                continue;
            if (writers.contains(written))
                return fail(error,
                            QStringLiteral("Target %1 has two writers: %2 and %3")
                                .arg(written, spec.passes[writers.at(written)].name, pass.name));
            writers.emplace(written, index);
        }
    }
    for (const auto& [name, target] : spec.targets)
        if (!writers.contains(name))
            return fail(error, QStringLiteral("No pass writes target %1").arg(name));
    if (bytes > GraphLimits::GraphBytes)
        return fail(error, QStringLiteral("The GLSL of the graph is over 256 KiB with its includes"));
    return true;
}

std::optional<GraphStage> GraphProgram::stage(const GraphSpec& spec, std::size_t index, QString* error)
{
    const GraphPass& pass = spec.passes.at(index);
    GraphStage stage;
    const auto code = resolvedStage(spec, pass.code, error);
    if (!code)
        return std::nullopt;
    // The channels, the depth input and the sampler helpers of packs.
    stage.code = "#include <terminal_multipass.glsl>\n" + *code;
    if (!pass.quadVertex.isEmpty()) {
        const auto vertex = resolvedStage(spec, pass.quadVertex, error);
        if (!vertex)
            return std::nullopt;
        stage.vertexCode = *vertex;
    }
    QString preamble;
    int channel = 0;
    for (const auto& [name, input] : pass.inputs)
        preamble += QStringLiteral("#define in_%1 iChannel%2\n").arg(name).arg(channel++);
    int number = 0, color = 0;
    for (const auto& [name, uniform] : spec.uniforms) {
        switch (uniform.type) {
        case GraphUniform::Type::Float:
            preamble += QStringLiteral("#define u_%1 %2\n").arg(name, lane(number++));
            break;
        case GraphUniform::Type::Int:
            preamble += QStringLiteral("#define u_%1 int(%2)\n").arg(name, lane(number++));
            break;
        case GraphUniform::Type::Bool:
            preamble += QStringLiteral("#define u_%1 (%2 != 0.0)\n").arg(name, lane(number++));
            break;
        case GraphUniform::Type::Color:
            preamble += QStringLiteral("#define u_%1 customColors[%2]\n").arg(name).arg(color++);
            break;
        }
    }
    stage.preamble = preamble.toUtf8();
    return stage;
}

std::shared_ptr<ShaderProgram> ShaderProgram::compileGraph(const GraphSpec& spec, std::uint64_t graph, QString* error)
{
    if (!GraphProgram::validate(spec, error))
        return nullptr;
    auto compiled = std::make_shared<GraphProgram>();
    compiled->m_id = graph;
    std::map<QString, int> targets;
    for (const auto& [name, settings] : spec.targets) {
        targets.emplace(name, int(compiled->m_targets.size()));
        compiled->m_targets.push_back({name, settings});
    }
    // Numbers take the lanes of customParams, colors the slots of
    // customColors, each in the order of their names (GraphProgram::stage()).
    std::array<float, 32> params{};
    std::array<float, 64> colors{};
    int number = 0, color = 0;
    for (const auto& [name, uniform] : spec.uniforms) {
        if (uniform.type == GraphUniform::Type::Color) {
            std::copy(uniform.value.begin(), uniform.value.end(), colors.begin() + 4 * color++);
        } else {
            params[std::size_t(number++)] = uniform.type == GraphUniform::Type::Bool
                ? (uniform.value[0] != 0.0f ? 1.0f : 0.0f)
                : uniform.type == GraphUniform::Type::Int ? std::round(uniform.value[0])
                                                          : uniform.value[0];
        }
    }
    std::shared_ptr<ShaderProgram> out;
    for (std::size_t index = 0; index < spec.passes.size(); ++index) {
        const GraphPass& pass = spec.passes[index];
        const bool last = index + 1 == spec.passes.size();
        QString passError;
        const auto stage = GraphProgram::stage(spec, index, &passError);
        ShaderProgramSource source;
        source.id = last ? spec.id : spec.id + QStringLiteral(" pass ") + pass.name;
        std::shared_ptr<ShaderProgram> program;
        if (stage) {
            source.code = stage->code;
            source.vertexCode = stage->vertexCode;
            source.includeDirs = spec.includeDirs;
            source.parameterPreamble = stage->preamble;
            source.params = params;
            source.colors = colors;
            source.graphStage = true;
            source.depthOutput = !pass.auxOutput.isEmpty();
            program = compileStage(source, &passError, !last);
        }
        if (!program) {
            if (error)
                *error = QStringLiteral("Pass %1: %2").arg(pass.name, passError);
            return nullptr;
        }
        GraphProgram::Pass compiledPass;
        compiledPass.name = pass.name;
        for (const auto& [name, input] : pass.inputs) {
            GraphProgram::Channel channel;
            if (input.kind == GraphInput::Kind::Target) {
                channel.source =
                    input.previous ? GraphProgram::Channel::Source::Previous : GraphProgram::Channel::Source::Current;
                channel.target = targets.at(input.target);
            }
            compiledPass.channels.push_back(channel);
        }
        compiledPass.output = last ? -1 : targets.at(pass.output);
        compiledPass.aux = pass.auxOutput.isEmpty() ? -1 : targets.at(pass.auxOutput);
        if (last)
            out = std::move(program);
        else
            compiledPass.program = std::move(program);
        compiled->m_passes.push_back(std::move(compiledPass));
    }
    // The program that ends the graph stands for all of its passes: the
    // window renders while any of them animates or reads an input.
    for (const GraphProgram::Pass& pass : compiled->m_passes) {
        if (!pass.program)
            continue;
        out->m_animated |= pass.program->animated();
        out->m_eventAges |= pass.program->eventAges();
        out->m_readsPreviousText |= pass.program->readsPreviousText();
        out->m_readsScrollback |= pass.program->readsScrollback();
        out->m_readsMouse |= pass.program->readsMouse();
        out->m_requiresAudio |= pass.program->requiresAudio();
    }
    for (const GraphProgram::Target& target : compiled->m_targets)
        out->m_animated |= target.settings.feedback;
    out->m_graph = std::move(compiled);
    return out;
}

} // namespace AfterglowRender
