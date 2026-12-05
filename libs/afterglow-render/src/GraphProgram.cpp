// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/GraphProgram.h>

#include "ShaderBindings.h"

#include <PhosphorShaders/ShaderEntryPoint.h>

#include <QRegularExpression>
#include <rhi/qshaderdescription.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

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
    if (target.samples != 1 && target.samples != 2 && target.samples != 4 && target.samples != 8)
        return fail(error, QStringLiteral("Target %1: its samples are 1, 2, 4 or 8").arg(name));
    return true;
}

/// Checks the mesh of mesh pass @p pass against the limits of mesh passes in
/// packs (ShaderProgram::compile()).
bool validMesh(const GraphPass& pass, QString* error)
{
    if (pass.vertex.trimmed().isEmpty())
        return fail(error, QStringLiteral("Pass %1 is a mesh pass with no vertex stage").arg(pass.name));
    if (pass.vertices.size() > std::size_t(GraphLimits::MeshVertices))
        return fail(error,
                    QStringLiteral("Pass %1: a mesh has 3 to 3,145,728 vertices, a multiple of 3").arg(pass.name));
    const int count = pass.vertices.empty() ? pass.vertexCount : int(pass.vertices.size());
    if (!pass.vertices.empty() && pass.vertexCount != 0 && pass.vertexCount != count)
        return fail(error,
                    QStringLiteral("Pass %1: its vertex count is %2, and it imports %3 vertices")
                        .arg(pass.name)
                        .arg(pass.vertexCount)
                        .arg(count));
    if (count < 3 || count > GraphLimits::MeshVertices || count % 3)
        return fail(error,
                    QStringLiteral("Pass %1: a mesh has 3 to 3,145,728 vertices, a multiple of 3").arg(pass.name));
    if (pass.instances < 1 || pass.instances > GraphLimits::MeshInstances)
        return fail(error, QStringLiteral("Pass %1: a mesh has 1 to 4096 instances").arg(pass.name));
    if (qint64(count) * pass.instances > GraphLimits::MeshDrawnVertices)
        return fail(error,
                    QStringLiteral("Pass %1: its instances draw %2 vertices, and a mesh pass draws at most 12,582,912")
                        .arg(pass.name)
                        .arg(qint64(count) * pass.instances));
    for (const ShaderMeshVertex& vertex : pass.vertices) {
        const bool finite = std::all_of(std::begin(vertex.position), std::end(vertex.position),
                                        [](float v) {
                                            return std::isfinite(v);
                                        })
            && std::all_of(std::begin(vertex.normal), std::end(vertex.normal),
                           [](float v) {
                               return std::isfinite(v);
                           })
            && std::all_of(std::begin(vertex.uv), std::end(vertex.uv), [](float v) {
                                return std::isfinite(v);
                            });
        if (!finite)
            return fail(error, QStringLiteral("Pass %1: an imported vertex is not a finite number").arg(pass.name));
    }
    if (pass.objects.empty())
        return true;
    if (pass.objects.size() > std::size_t(MaxSceneObjects) || pass.instances != 1 || pass.vertices.empty())
        return fail(error,
                    QStringLiteral("Pass %1: objects need imported vertices, one instance and at most %2 objects")
                        .arg(pass.name)
                        .arg(MaxSceneObjects));
    for (std::size_t i = 0; i < pass.objects.size(); ++i) {
        const ShaderSceneObject& object = pass.objects[i];
        bool valid = object.parent >= -1 && object.parent < int(i) && object.firstVertex >= 0 && object.vertexCount >= 0
            && object.vertexCount % 3 == 0 && qint64(object.firstVertex) + object.vertexCount <= count;
        for (const auto* values : {&object.translate, &object.rotate, &object.scale, &object.spin})
            for (const ShaderSceneValue& value : *values)
                valid =
                    valid && value.slot >= -1 && value.slot < GraphLimits::NumberUniforms && std::isfinite(value.value);
        if (!valid)
            return fail(error,
                        QStringLiteral("Pass %1, object %2: its parent comes before it, its vertices are a range of "
                                       "the mesh in threes, and its values are finite, or a lane from 0 to 31")
                            .arg(pass.name)
                            .arg(i));
    }
    return true;
}

/// The bytes of one texel of a target in @p format.
std::uint64_t texelBytes(GraphFormat format)
{
    return format == GraphFormat::Rgba16f ? 8 : 4;
}

bool validBuffer(const QString& name, const GraphBuffer& buffer, QString* error)
{
    // The name is the instance name of the block in GLSL: an identifier that
    // GLSL does not keep for itself.
    if (!validName(name) || !name.front().isLetter() || name.startsWith(QLatin1String("gl_"))
        || name.contains(QLatin1String("__")))
        return fail(error,
                    QStringLiteral("Buffer \"%1\": a name is 1 to 32 characters of a-z, 0-9 and _, starts with a "
                                   "letter, does not start with gl_ and has no __")
                        .arg(name));
    if (buffer.bytes < GraphLimits::MinimumBufferBytes || buffer.bytes > GraphLimits::MaximumBufferBytes
        || buffer.bytes % GraphLimits::BufferAlignment)
        return fail(error, QStringLiteral("Buffer %1: its size is 16 to 33,554,432 bytes, a multiple of 16").arg(name));
    if (buffer.readback > GraphLimits::Readback || buffer.readback > buffer.bytes)
        return fail(error, QStringLiteral("Buffer %1: its readback is 0 to 256 bytes, inside the buffer").arg(name));
    if (buffer.layout.trimmed().isEmpty())
        return fail(error, QStringLiteral("Buffer %1 has no layout").arg(name));
    if (buffer.layout.size() > GraphLimits::StageBytes)
        return fail(error, QStringLiteral("Buffer %1: its layout is over 64 KiB").arg(name));
    // The layout goes between the braces of the block that Afterglow
    // declares: it cannot close the block, open another declaration, or
    // hide the rest of the stage in a comment or a directive.
    for (const char* token : {"{", "}", "#", "\\", "//", "/*"})
        if (buffer.layout.contains(token))
            return fail(error,
                        QStringLiteral("Buffer %1: a layout is members only, with no %2")
                            .arg(name, QString::fromLatin1(token)));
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

/// The storage buffers that @p pass reads or writes, in the order of their
/// names: the order of their bindings from 23.
QStringList storageOf(const GraphPass& pass)
{
    QStringList names = pass.reads + pass.writes;
    names.sort();
    return names;
}

/// The resource of a script graph stage, from the reflection of its bake,
/// that Afterglow did not declare, as "<kind> <name> at binding <n>". Empty
/// when each resource is one that the terminal contract or
/// GraphProgram::stage() declares, at its own binding: the uniform blocks,
/// the samplers, the pane cards, the storage blocks of @p storage, and the
/// GraphPass block. A pass cannot then bind what PostChain does not give it,
/// such as the wallpaper, or a buffer of another graph.
QString undeclaredResource(const QShader& shader, const QStringList& storage)
{
    namespace Phosphor = PhosphorShaders::Bindings;
    const QShaderDescription description = shader.description();
    const auto where = [](const char* kind, const QByteArray& name, int binding, int set) {
        return QStringLiteral("%1 %2 at binding %3%4")
            .arg(QLatin1String(kind), QString::fromUtf8(name))
            .arg(binding)
            .arg(set > 0 ? QStringLiteral(" of set %1").arg(set) : QString());
    };
    static const std::map<int, QByteArray> blocks{{Phosphor::kUniformBlock, "TerminalUniforms"},
                                                  {Bindings::Scene, "TerminalScene"},
                                                  {Bindings::Panes, "TerminalPanes"},
                                                  {Bindings::GraphPass, "GraphPass"}};
    for (const QShaderDescription::UniformBlock& block : description.uniformBlocks()) {
        const auto it = blocks.find(block.binding);
        if (block.descriptorSet > 0 || it == blocks.end() || it->second != block.blockName)
            return where("uniform block", block.blockName, block.binding, block.descriptorSet);
    }
    static const std::map<int, QByteArray> samplers = [] {
        std::map<int, QByteArray> table{
            {Phosphor::kConsumer, "uTerminal"}, {Phosphor::kAudioSpectrum, "uAudioSpectrum"},
            {Phosphor::kDepth, "uDepthBuffer"}, {Bindings::PreviousText, "uPreviousText"},
            {Bindings::TabImage, "uTabImage"},  {Bindings::TabAtlas, "uTabAtlas"}};
        for (int i = 0; i < Phosphor::kChannelCount; ++i)
            table.emplace(Phosphor::kChannelBase + i, "iChannel" + QByteArray::number(i));
        for (int i = 0; i < Phosphor::kUserTextureCount; ++i)
            table.emplace(Phosphor::kUserTextureBase + i, "uTexture" + QByteArray::number(i));
        return table;
    }();
    for (const QShaderDescription::InOutVariable& sampler : description.combinedImageSamplers()) {
        const auto it = samplers.find(sampler.binding);
        if (sampler.descriptorSet > 0 || it == samplers.end() || it->second != sampler.name
            || sampler.type != QShaderDescription::Sampler2D || !sampler.arrayDims.isEmpty())
            return where("sampler", sampler.name, sampler.binding, sampler.descriptorSet);
    }
    for (const QShaderDescription::StorageBlock& block : description.storageBlocks()) {
        const int index = block.binding - Bindings::GraphBuffers;
        const bool declared = block.binding == Bindings::PaneCards
            ? block.blockName == "TerminalPaneCards"
            : index >= 0 && index < storage.size() && block.blockName == "GraphBuffer_" + storage[index].toUtf8();
        if (block.descriptorSet > 0 || !declared)
            return where("storage block", block.blockName, block.binding, block.descriptorSet);
    }
    // Afterglow declares none of these.
    const auto constants = description.pushConstantBlocks();
    if (!constants.isEmpty())
        return QStringLiteral("push constant block %1").arg(QString::fromUtf8(constants.front().name));
    const std::pair<const char*, QList<QShaderDescription::InOutVariable>> others[] = {
        {"texture", description.separateImages()},
        {"sampler", description.separateSamplers()},
        {"image", description.storageImages()}};
    for (const auto& [kind, list] : others)
        if (!list.isEmpty())
            return where(kind, list.front().name, list.front().binding, list.front().descriptorSet);
    return {};
}

/// Checks the sizes of compute pass @p pass against the API and @p caps, and
/// adds its invocations to @p total.
bool validCompute(const GraphPass& pass, const GraphCaps& caps, std::uint64_t& total, QString* error)
{
    static const QLatin1String axes[] = {QLatin1String("x"), QLatin1String("y"), QLatin1String("z")};
    std::uint64_t local = 1, count = 1;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const std::uint32_t most = std::min(caps.localSizeAxes[axis], GraphLimits::LocalSize);
        if (pass.localSize[axis] < 1 || pass.localSize[axis] > most)
            return fail(
                error,
                QStringLiteral("Pass %1: the %2 of its local size is 1 to %3").arg(pass.name, axes[axis]).arg(most));
        local *= pass.localSize[axis];
        if (pass.invocations[axis] < 1)
            return fail(error,
                        QStringLiteral("Pass %1: the %2 of its invocations is at least 1").arg(pass.name, axes[axis]));
        count *= pass.invocations[axis];
    }
    const std::uint32_t mostLocal = std::min(caps.localSize, GraphLimits::LocalSize);
    if (local > mostLocal)
        return fail(error,
                    QStringLiteral("Pass %1: its local size has %2 invocations, and a group has at most %3")
                        .arg(pass.name)
                        .arg(local)
                        .arg(mostLocal));
    if (count > GraphLimits::PassInvocations)
        return fail(
            error,
            QStringLiteral("Pass %1 has %2 invocations, and a pass has at most 16,777,216").arg(pass.name).arg(count));
    const std::uint32_t mostGroups = std::min(caps.groups, GraphLimits::Groups);
    const auto groups = GraphProgram::groups(pass.invocations, pass.localSize);
    for (std::size_t axis = 0; axis < 3; ++axis)
        if (groups[axis] > mostGroups)
            return fail(error,
                        QStringLiteral("Pass %1 needs %2 groups on %3, and a dispatch has at most %4")
                            .arg(pass.name)
                            .arg(groups[axis])
                            .arg(axes[axis])
                            .arg(mostGroups));
    total += count;
    return true;
}

/// customParams lane @p lane, as GLSL.
QString lane(int lane)
{
    static const char components[] = "xyzw";
    return QStringLiteral("customParams[%1].%2").arg(lane / 4).arg(QLatin1Char(components[lane % 4]));
}

} // namespace

bool GraphProgram::validate(const GraphSpec& spec, QString* error, int storagePerPass)
{
    GraphCaps caps;
    caps.storagePerPass = storagePerPass;
    return validate(spec, error, caps);
}

std::array<std::uint32_t, 3> GraphProgram::groups(const std::array<std::uint32_t, 3>& invocations,
                                                  const std::array<std::uint32_t, 3>& localSize)
{
    std::array<std::uint32_t, 3> result{};
    for (std::size_t axis = 0; axis < 3; ++axis)
        result[axis] = localSize[axis]
            ? std::uint32_t((std::uint64_t(invocations[axis]) + localSize[axis] - 1) / localSize[axis])
            : 0;
    return result;
}

bool GraphProgram::validate(const GraphSpec& spec, QString* error, const GraphCaps& caps)
{
    const int storagePerPass = std::clamp(caps.storagePerPass, 0, GraphLimits::StoragePerPass);
    if (spec.passes.empty() || spec.passes.size() > std::size_t(GraphLimits::Passes))
        return fail(error, QStringLiteral("A graph has 1 to 16 passes"));
    // A pack keeps the limits of pack buffers: a color and a depth target for
    // each, and no limit on the size of its files.
    const int targetLimit = spec.pack ? GraphLimits::PackTargets : GraphLimits::Targets;
    if (spec.targets.size() > std::size_t(targetLimit))
        return fail(error, QStringLiteral("A graph has at most %1 targets").arg(targetLimit));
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
    if (spec.buffers.size() > std::size_t(GraphLimits::Buffers))
        return fail(error, QStringLiteral("A graph has at most 8 buffers"));
    for (const auto& [name, buffer] : spec.buffers) {
        if (!validBuffer(name, buffer, error))
            return false;
        if (buffer.clearEachFrame && !caps.compute)
            return fail(error,
                        QStringLiteral("Buffer %1 clears each frame with a compute dispatch, and compute is off: "
                                       "the device has no compute, or Shaders.compute is false")
                            .arg(name));
        bytes += buffer.layout.size();
    }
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
    std::uint64_t invocations = 0;
    for (std::size_t index = 0; index < spec.passes.size(); ++index) {
        const GraphPass& pass = spec.passes[index];
        const bool last = index + 1 == spec.passes.size();
        const bool compute = pass.kind == GraphPass::Kind::Compute;
        const bool mesh = pass.kind == GraphPass::Kind::Mesh;
        if (!validName(pass.name))
            return fail(error,
                        QStringLiteral("Pass \"%1\": a name is 1 to 32 characters of a-z, 0-9 and _").arg(pass.name));
        for (std::size_t other = 0; other < index; ++other)
            if (spec.passes[other].name == pass.name)
                return fail(error, QStringLiteral("Two passes have the name %1").arg(pass.name));
        if (pass.code.trimmed().isEmpty())
            return fail(error, QStringLiteral("Pass %1 has no code").arg(pass.name));
        if (!spec.pack
            && (pass.code.size() > GraphLimits::StageBytes || pass.quadVertex.size() > GraphLimits::StageBytes
                || pass.vertex.size() > GraphLimits::StageBytes))
            return fail(error, QStringLiteral("Pass %1: each stage is at most 64 KiB").arg(pass.name));
        bytes += pass.code.size() + pass.quadVertex.size() + pass.vertex.size();
        if (compute) {
            if (!caps.compute)
                return fail(error,
                            QStringLiteral("Pass %1 is a compute pass, and compute passes are off: the device "
                                           "has no compute, or Shaders.compute is false")
                                .arg(pass.name));
            if (last)
                return fail(error,
                            QStringLiteral("The last pass, %1, writes \"out\": it is a fragment pass").arg(pass.name));
            if (!pass.output.isEmpty() || !pass.auxOutput.isEmpty())
                return fail(error,
                            QStringLiteral("Pass %1 is a compute pass: it writes buffers, not targets").arg(pass.name));
            if (!validCompute(pass, caps, invocations, error))
                return false;
        } else {
            if (!pass.writes.isEmpty())
                return fail(error,
                            QStringLiteral("Pass %1 writes buffers, and only a compute pass does").arg(pass.name));
            if (pass.invocations != std::array<std::uint32_t, 3>{})
                return fail(error,
                            QStringLiteral("Pass %1 has invocations, and only a compute pass does").arg(pass.name));
        }
        if (mesh) {
            // The chain's texture has no depth buffer and one sample: the
            // pass that writes "out" draws the canvas quad.
            if (last)
                return fail(error,
                            QStringLiteral("The last pass, %1, writes \"out\": it is a fragment pass").arg(pass.name));
            if (!validMesh(pass, error))
                return false;
        } else if (!pass.vertex.isEmpty() || pass.vertexCount != 0 || pass.instances != 1 || !pass.vertices.empty()
                   || !pass.objects.empty()) {
            return fail(error, QStringLiteral("Pass %1 has a mesh, and only a mesh pass does").arg(pass.name));
        }
        if (!compute && last != (pass.output == OutName))
            return fail(error,
                        last ? QStringLiteral("The last pass, %1, writes \"out\"").arg(pass.name)
                             : QStringLiteral("Pass %1 writes \"out\", and only the last pass does").arg(pass.name));
        if (!compute && !last && !spec.targets.contains(pass.output))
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
            if (aux->second.samples != spec.targets.at(pass.output).samples)
                return fail(error,
                            QStringLiteral("Pass %1: its output and its auxiliary output have different samples")
                                .arg(pass.name));
        }
        // Multisampling is a part of the mesh path.
        for (const QString& written : {pass.output, pass.auxOutput}) {
            const auto target = spec.targets.find(written);
            if (!mesh && target != spec.targets.end() && target->second.samples != 1)
                return fail(error,
                            QStringLiteral("Target %1 has %2 samples, and only a mesh pass writes such a target")
                                .arg(written)
                                .arg(target->second.samples));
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
                // A pack reads zeros there, as a pack buffer without feedback does.
                if (!target->second.feedback && !spec.pack)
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
        if (pass.depth) {
            if (!spec.pack)
                return fail(error, QStringLiteral("Pass %1 reads uDepthBuffer, and only a pack does").arg(pass.name));
            const auto target = spec.targets.find(pass.depth->target);
            if (pass.depth->kind != GraphInput::Kind::Target || target == spec.targets.end())
                return fail(error,
                            QStringLiteral("Pass %1 reads \"%2\" as uDepthBuffer, which is not a target")
                                .arg(pass.name, pass.depth->target));
            if (!pass.depth->previous && !writers.contains(pass.depth->target))
                return fail(error,
                            QStringLiteral("Pass %1 reads %2 as uDepthBuffer before a pass writes it")
                                .arg(pass.name, pass.depth->target));
        }
        const QStringList storage = pass.reads + pass.writes;
        if (storage.size() > storagePerPass)
            return fail(error,
                        (pass.writes.isEmpty() ? QStringLiteral("Pass %1 reads more than %2 storage buffers")
                                               : QStringLiteral("Pass %1 reads and writes more than %2 storage "
                                                                "buffers"))
                            .arg(pass.name)
                            .arg(storagePerPass));
        for (qsizetype used = 0; used < storage.size(); ++used) {
            const QString& name = storage[used];
            if (!spec.buffers.contains(name))
                return fail(error,
                            QStringLiteral("Pass %1 %2 \"%3\", which is not a buffer")
                                .arg(pass.name,
                                     used < pass.reads.size() ? QStringLiteral("reads") : QStringLiteral("writes"),
                                     name));
            if (storage.indexOf(name) != used)
                return fail(error,
                            used < pass.reads.size() ? QStringLiteral("Pass %1 reads %2 two times").arg(pass.name, name)
                                : pass.reads.contains(name)
                                ? QStringLiteral("Pass %1 reads and writes %2: a write "
                                                 "reads too, so name it in writes only")
                                      .arg(pass.name, name)
                                : QStringLiteral("Pass %1 writes %2 two times").arg(pass.name, name));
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
    if (bytes > GraphLimits::GraphBytes && !spec.pack)
        return fail(error, QStringLiteral("The GLSL of the graph is over 256 KiB with its includes"));
    if (invocations > GraphLimits::GraphInvocations)
        return fail(error,
                    QStringLiteral("The compute passes of the graph have %1 invocations, and a graph has at "
                                   "most 67,108,864 in each frame")
                        .arg(invocations));
    return true;
}

bool GraphProgram::validateWrite(const GraphSpec& spec, const GraphBufferWrite& write, QString* error)
{
    const auto buffer = spec.buffers.find(write.buffer);
    if (buffer == spec.buffers.end())
        return fail(error, QStringLiteral("The graph has no buffer \"%1\"").arg(write.buffer));
    if (write.offset % GraphLimits::WriteAlignment)
        return fail(error, QStringLiteral("A write to %1: its offset is a multiple of 4").arg(write.buffer));
    if (std::uint64_t(write.offset) + std::uint64_t(write.data.size()) > buffer->second.bytes)
        return fail(error,
                    QStringLiteral("A write to %1 ends at byte %2, past the end of the buffer (%3 bytes)")
                        .arg(write.buffer)
                        .arg(std::uint64_t(write.offset) + std::uint64_t(write.data.size()))
                        .arg(buffer->second.bytes));
    return true;
}

QSize GraphProgram::targetSize(const GraphTarget& target, QSize canvas)
{
    return target.size ? *target.size
                       : QSize(std::max(1, qRound(canvas.width() * target.scale)),
                               std::max(1, qRound(canvas.height() * target.scale)));
}

const GraphProgram::Buffer* GraphProgram::buffer(const QString& name) const
{
    const auto it = std::find_if(m_buffers.begin(), m_buffers.end(), [&](const Buffer& buffer) {
        return buffer.name == name;
    });
    return it == m_buffers.end() ? nullptr : &*it;
}

std::uint64_t GraphProgram::memory(QSize canvas) const
{
    std::uint64_t bytes = 0;
    for (const Target& target : m_targets) {
        const QSize size = targetSize(target.settings, canvas);
        bytes += std::uint64_t(size.width()) * std::uint64_t(size.height()) * texelBytes(target.settings.format)
            * (target.settings.feedback ? 2 : 1);
    }
    for (const Buffer& buffer : m_buffers)
        bytes += std::uint64_t(buffer.settings.bytes) * (1 + GraphLimits::StagingCopies);
    // A mesh pass draws with a depth buffer of its own, and through
    // multisampled textures when its target has samples. The depth counts 8
    // bytes for each sample, as for the mesh passes of packs.
    for (const Pass& pass : m_passes) {
        if (!pass.program || !pass.program->meshPass())
            continue;
        const ShaderGeometry& geometry = pass.program->geometry();
        const GraphTarget& out = m_targets[std::size_t(pass.output)].settings;
        const QSize size = targetSize(out, canvas);
        const std::uint64_t pixels = std::uint64_t(size.width()) * std::uint64_t(size.height());
        const auto samples = std::uint64_t(geometry.samples);
        std::uint64_t texel = 8;
        if (samples > 1) {
            texel += texelBytes(out.format);
            if (pass.aux >= 0)
                texel += texelBytes(m_targets[std::size_t(pass.aux)].settings.format);
        }
        bytes += pixels * samples * texel + geometry.vertices.size() * sizeof(ShaderMeshVertex);
    }
    return bytes;
}

GraphReset GraphProgram::reset(const GraphProgram& before, QSize canvas) const
{
    GraphReset reset;
    for (const Target& target : m_targets) {
        const auto old = std::find_if(before.m_targets.begin(), before.m_targets.end(), [&](const Target& t) {
            return t.name == target.name;
        });
        if (old == before.m_targets.end() || old->settings.format != target.settings.format
            || targetSize(old->settings, canvas) != targetSize(target.settings, canvas))
            reset.targets.push_back(target.name);
    }
    for (const Buffer& buffer : m_buffers) {
        const Buffer* old = before.buffer(buffer.name);
        if (!old || old->settings.bytes != buffer.settings.bytes || old->settings.layout != buffer.settings.layout)
            reset.buffers.push_back(buffer.name);
    }
    return reset;
}

std::optional<GraphStage> GraphProgram::stage(const GraphSpec& spec, std::size_t index, QString* error)
{
    const GraphPass& pass = spec.passes.at(index);
    GraphStage stage;
    // A pass of a pack is a file of the pack, as it is: the compile resolves
    // its quoted includes in its directory, and it can have its own main().
    const auto resolved = [&](const QByteArray& text) -> std::optional<QByteArray> {
        if (spec.pack)
            return text;
        return resolvedStage(spec, text, error);
    };
    const auto code = resolved(pass.code);
    if (!code)
        return std::nullopt;
    if (pass.kind == GraphPass::Kind::Compute
        && !PhosphorShaders::definesFunction(withoutComments(QString::fromUtf8(*code)), QStringLiteral("pCompute"))) {
        fail(error, QStringLiteral("A compute pass defines void pCompute(uvec3 id)"));
        return std::nullopt;
    }
    if (pass.kind == GraphPass::Kind::Mesh) {
        const auto vertex = resolved(pass.vertex);
        if (!vertex)
            return std::nullopt;
        if (!spec.pack
            && !PhosphorShaders::definesFunction(withoutComments(QString::fromUtf8(*vertex)),
                                                 QStringLiteral("pMesh"))) {
            fail(error, QStringLiteral("A mesh pass defines vec4 pMesh() in its vertex stage"));
            return std::nullopt;
        }
        stage.vertexCode = *vertex;
    }
    // The channels, the depth input and the sampler helpers of packs. A
    // pack includes them itself, as it does today.
    stage.code = spec.pack ? *code : "#include <terminal_multipass.glsl>\n" + *code;
    if (!pass.quadVertex.isEmpty()) {
        const auto vertex = resolved(pass.quadVertex);
        if (!vertex)
            return std::nullopt;
        stage.vertexCode = *vertex;
    }
    // The block of the pass (GraphPassUniforms), in every stage of a script
    // graph, and in the compute passes of a pack, whose main() reads it.
    QString preamble;
    if (!spec.pack || pass.kind == GraphPass::Kind::Compute)
        preamble = QStringLiteral(
                       "layout(std140, binding = %1) uniform GraphPass {\n"
                       "    uvec4 uInvocations;\n"
                       "    uvec4 uGraphFrame;\n"
                       "    vec4 uGraphTime;\n"
                       "};\n")
                       .arg(Bindings::GraphPass);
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
    // The buffers that the pass reads and writes, in the order of their
    // names. The block goes in each stage of the pass: the fragment stage
    // and the quad vertex or the mesh vertex, or the compute stage.
    const QStringList storage = storageOf(pass);
    for (qsizetype i = 0; i < storage.size(); ++i)
        preamble += QStringLiteral("layout(std430, binding = %1) %2buffer GraphBuffer_%3 {\n%4\n} %3;\n")
                        .arg(Bindings::GraphBuffers + i)
                        .arg(pass.writes.contains(storage[i]) ? QString() : QStringLiteral("readonly "))
                        .arg(storage[i], QString::fromUtf8(spec.buffers.at(storage[i]).layout));
    stage.preamble = preamble.toUtf8();
    return stage;
}

std::shared_ptr<ShaderProgram> ShaderProgram::compileGraph(const GraphSpec& spec, std::uint64_t graph, QString* error)
{
    if (spec.pack) {
        if (error)
            *error = QStringLiteral("A pack graph compiles with its pack (ShaderProgram::compile())");
        return nullptr;
    }
    return compileGraph(spec, graph, nullptr, error);
}

std::shared_ptr<ShaderProgram> ShaderProgram::compileGraph(const GraphSpec& spec, std::uint64_t graph,
                                                           const ShaderProgramSource* pack, QString* error)
{
    if (!GraphProgram::validate(spec, error))
        return nullptr;
    auto compiled = std::make_shared<GraphProgram>();
    compiled->m_id = graph;
    compiled->m_pack = spec.pack;
    std::map<QString, int> targets;
    for (const auto& [name, settings] : spec.targets) {
        targets.emplace(name, int(compiled->m_targets.size()));
        compiled->m_targets.push_back({name, settings});
    }
    std::map<QString, int> buffers;
    for (const auto& [name, settings] : spec.buffers) {
        buffers.emplace(name, int(compiled->m_buffers.size()));
        compiled->m_buffers.push_back({name, settings});
    }
    // Numbers take the lanes of customParams, colors the slots of
    // customColors, each in the order of their names (GraphProgram::stage()).
    // A pack's uniforms are its parameters, with their values.
    std::array<float, 32> params = pack ? pack->params : std::array<float, 32>{};
    std::array<float, 64> colors = pack ? pack->colors : std::array<float, 64>{};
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
        // A pack gives each pass its settings: the last pass is the pack's
        // program, with its pointer map, its card test and its flags.
        ShaderProgramSource source;
        if (pack) {
            source.images = pack->images;
            source.imagePaths = pack->imagePaths;
        }
        if (pack && last) {
            source.highDynamicRange = pack->highDynamicRange;
            source.settleSeconds = pack->settleSeconds;
            source.overviewByDirection = pack->overviewByDirection;
        }
        source.id = last || pack ? spec.id : spec.id + QStringLiteral(" pass ") + pass.name;
        std::shared_ptr<ShaderProgram> program;
        if (stage) {
            source.code = stage->code;
            if (spec.pack)
                source.directory = pass.directory;
            if (pass.kind == GraphPass::Kind::Mesh) {
                // The mesh path of packs: hardware depth, and multisampling
                // from the output target.
                source.geometry.vertexCode = stage->vertexCode;
                source.geometry.vertices = pass.vertices;
                source.geometry.vertexCount = pass.vertices.empty() ? pass.vertexCount : int(pass.vertices.size());
                source.geometry.instances = pass.instances;
                source.geometry.samples = spec.targets.at(pass.output).samples;
                source.geometry.objects = pass.objects;
                if (spec.pack)
                    source.geometry.directory = pass.vertexDirectory;
            } else {
                source.vertexCode = stage->vertexCode;
            }
            source.includeDirs = spec.includeDirs;
            source.parameterPreamble = (pack ? pack->parameterPreamble : QByteArray()) + stage->preamble;
            source.params = params;
            source.colors = colors;
            // The GraphPass block, and empty tab images: every stage of a
            // script graph, and a compute pass of a pack.
            source.graphStage = !spec.pack || pass.kind == GraphPass::Kind::Compute;
            // The guard pass: loop counters and index clamps, in every stage
            // of a script graph. Packs do not get it (open question 1).
            source.guarded = !spec.pack;
            source.depthOutput = !pass.auxOutput.isEmpty();
            source.computeStage = pass.kind == GraphPass::Kind::Compute;
            source.localSize = pass.localSize;
            const QStringList storage = storageOf(pass);
            source.storageBuffers = int(storage.size());
            for (qsizetype i = 0; i < storage.size(); ++i)
                if (pass.writes.contains(storage[i]))
                    source.storageWrites |= 1u << i;
            program = compileStage(source, &passError, !last);
        }
        const QStringList reads = storageOf(pass);
        // The reflection check: a stage of a script graph has only the
        // resources that Afterglow declared for it. A pack declares its own.
        if (program && !spec.pack) {
            for (const QShader* shader : {&program->shader(), &program->vertexShader(), &program->pointerShader(),
                                          &program->overviewCardShader()}) {
                if (!shader->isValid())
                    continue;
                const QString undeclared = undeclaredResource(*shader, reads);
                if (!undeclared.isEmpty()) {
                    passError =
                        QStringLiteral("the pass declares the %1, which the graph does not give it").arg(undeclared);
                    program.reset();
                    break;
                }
            }
        }
        if (program) {
            // A block with a fixed size larger than its buffer would read past
            // the end in every invocation.
            for (const QShader* shader : {&program->shader(), &program->vertexShader()}) {
                if (!shader->isValid())
                    continue;
                for (const QShaderDescription::StorageBlock& block : shader->description().storageBlocks()) {
                    const int index = block.binding - Bindings::GraphBuffers;
                    if (index < 0 || index >= reads.size())
                        continue;
                    const std::uint32_t bytes = spec.buffers.at(reads[index]).bytes;
                    if (block.knownSize > 0 && std::uint64_t(block.knownSize) > bytes) {
                        passError = QStringLiteral("the layout of buffer %1 takes %2 bytes, more than its %3")
                                        .arg(reads[index])
                                        .arg(block.knownSize)
                                        .arg(bytes);
                        program.reset();
                        break;
                    }
                    // The guard clamps an index to the last element of a
                    // runtime array: there must be one.
                    if (!spec.pack && block.runtimeArrayStride > 0
                        && std::uint64_t(block.knownSize) + std::uint64_t(block.runtimeArrayStride) > bytes) {
                        passError = QStringLiteral("buffer %1 has no room for one element of its runtime array")
                                        .arg(reads[index]);
                        program.reset();
                        break;
                    }
                }
                if (!program)
                    break;
            }
        }
        if (!program) {
            // A pack's message names its file, as the baker gives it.
            if (error)
                *error = spec.pack ? passError : QStringLiteral("Pass %1: %2").arg(pass.name, passError);
            return nullptr;
        }
        GraphProgram::Pass compiledPass;
        compiledPass.name = pass.name;
        if (pass.kind == GraphPass::Kind::Compute) {
            compiledPass.compute = true;
            compiledPass.invocations = pass.invocations;
            compiledPass.localSize = pass.localSize;
            compiledPass.groups = GraphProgram::groups(pass.invocations, pass.localSize);
        }
        for (const auto& [name, input] : pass.inputs) {
            GraphProgram::Channel channel;
            if (input.kind == GraphInput::Kind::Target) {
                channel.source =
                    input.previous ? GraphProgram::Channel::Source::Previous : GraphProgram::Channel::Source::Current;
                channel.target = targets.at(input.target);
            }
            compiledPass.channels.push_back(channel);
        }
        if (pass.depth)
            compiledPass.depth = {pass.depth->previous ? GraphProgram::Channel::Source::Previous
                                                       : GraphProgram::Channel::Source::Current,
                                  targets.at(pass.depth->target)};
        compiledPass.output = last || compiledPass.compute ? -1 : targets.at(pass.output);
        compiledPass.aux = pass.auxOutput.isEmpty() ? -1 : targets.at(pass.auxOutput);
        for (const QString& read : reads) {
            if (pass.writes.contains(read))
                compiledPass.writes |= 1u << compiledPass.buffers.size();
            compiledPass.buffers.push_back(buffers.at(read));
        }
        compiled->m_storagePerPass = std::max(compiled->m_storagePerPass, int(reads.size()));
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
    // A compute pass that writes a buffer whose contents stay changes it at
    // each step, as a feedback target does.
    for (const GraphPass& pass : spec.passes)
        for (const QString& written : pass.writes)
            out->m_animated |= !spec.buffers.at(written).clearEachFrame;
    out->m_windowBackground = spec.windowBackground;
    out->m_graph = std::move(compiled);
    return out;
}

} // namespace AfterglowRender
