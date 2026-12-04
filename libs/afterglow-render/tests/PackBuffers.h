// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/GraphProgram.h>
#include <AfterglowRender/ShaderProgram.h>

#include <QString>

#include <optional>
#include <vector>

// The renderer tests of buffer passes describe a pack as a list of buffers,
// as packs did before the graph key. packGraph() makes the graph that such a
// pack is: the graph key that the pack would have in its metadata.
namespace AfterglowRender::Test {

/// One buffer pass: a pass and a target of the same name, "buffer<i>".
struct PackBuffer
{
    QByteArray code; ///< defines vec4 pTerminal(vec2 uv), or its own main()
    QString directory; ///< resolves the code's quoted includes
    bool feedback = false;
    bool halfFloat = true;
    float scale = 1.0f;
    bool nearest = false;
    ShaderWrap wrap = ShaderWrap::Clamp;
    bool depthBuffer = false; ///< an auxiliary output, "depth<i>"
    ShaderGeometry geometry; ///< a mesh pass when it has vertex code
};

/// A pack with buffers. Its own code is the last pass, "final".
struct PackSource : ShaderProgramSource
{
    std::vector<PackBuffer> buffers;
    bool useDepthBuffer = false; ///< a depth output on every buffer
    bool windowBackground = false;
};

/// The graph of @p source. Channel j of buffer i reads buffer j: this frame
/// when j < i, else the last frame. The final pass reads each buffer at this
/// frame. uDepthBuffer is the newest depth output before the pass, else the
/// last frame of buffer 0's.
inline GraphSpec packGraph(const PackSource& source)
{
    GraphSpec spec;
    spec.windowBackground = source.windowBackground;
    const auto name = [](const char* prefix, std::size_t i) {
        return QLatin1String(prefix) + QString::number(i);
    };
    const std::size_t count = source.buffers.size();
    const auto depthOutput = [&](std::size_t i) {
        return source.useDepthBuffer || source.buffers[i].depthBuffer;
    };
    const auto depthBefore = [&](std::size_t index) -> std::optional<GraphInput> {
        for (std::size_t i = index; i-- > 0;)
            if (depthOutput(i))
                return GraphInput{GraphInput::Kind::Target, name("depth", i), false};
        if (count > 0 && depthOutput(0))
            return GraphInput{GraphInput::Kind::Target, name("depth", 0), true};
        return std::nullopt;
    };
    const auto channels = [&](std::size_t index) {
        std::map<QString, GraphInput> inputs;
        for (std::size_t j = 0; j < count; ++j)
            inputs[name("buffer", j)] = GraphInput{GraphInput::Kind::Target, name("buffer", j), j >= index};
        return inputs;
    };
    for (std::size_t i = 0; i < count; ++i) {
        const PackBuffer& buffer = source.buffers[i];
        GraphTarget target;
        target.scale = buffer.scale;
        target.format = buffer.halfFloat ? GraphFormat::Rgba16f : GraphFormat::Rgba8;
        target.nearest = buffer.nearest;
        target.wrap = buffer.wrap;
        target.feedback = buffer.feedback;
        target.samples = buffer.geometry.samples;
        spec.targets[name("buffer", i)] = target;
        GraphPass pass;
        pass.name = name("buffer", i);
        pass.kind = buffer.geometry.vertexCode.isEmpty() ? GraphPass::Kind::Fragment : GraphPass::Kind::Mesh;
        pass.code = buffer.code;
        pass.directory = buffer.directory;
        pass.inputs = channels(i);
        pass.output = name("buffer", i);
        if (depthOutput(i)) {
            spec.targets[name("depth", i)] = target;
            pass.auxOutput = name("depth", i);
        }
        pass.depth = depthBefore(i);
        pass.vertex = buffer.geometry.vertexCode;
        pass.vertexDirectory = buffer.geometry.directory;
        pass.vertexCount = buffer.geometry.vertexCount;
        pass.instances = buffer.geometry.instances;
        pass.vertices = buffer.geometry.vertices;
        pass.objects = buffer.geometry.objects;
        spec.passes.push_back(std::move(pass));
    }
    GraphPass final;
    final.name = QStringLiteral("final");
    final.code = source.code;
    final.quadVertex = source.vertexCode;
    final.directory = source.directory;
    final.inputs = channels(count);
    final.output = QStringLiteral("out");
    final.depth = depthBefore(count);
    spec.passes.push_back(std::move(final));
    return spec;
}

/// Compiles @p source with its graph (packGraph()).
inline std::shared_ptr<ShaderProgram> compilePack(const PackSource& source, QString* error)
{
    return ShaderProgram::compile(source, packGraph(source), error);
}

} // namespace AfterglowRender::Test
