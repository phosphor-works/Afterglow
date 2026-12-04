// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

// The spec rules, the GLSL and the memory of render graphs. These tests need
// no GPU: the baker makes SPIR-V on the CPU.

#include <AfterglowRender/GraphMemory.h>
#include <AfterglowRender/GraphProgram.h>

#include <rhi/qshaderdescription.h>

#include <gtest/gtest.h>

#include <limits>
#include <string>

using namespace AfterglowRender;

namespace {

GraphPass passOf(const char* name, const char* output, QByteArray code = "vec4 pTerminal(vec2 uv){return vec4(1);}")
{
    GraphPass pass;
    pass.name = QString::fromLatin1(name);
    pass.output = QString::fromLatin1(output);
    pass.code = std::move(code);
    return pass;
}

GraphInput targetInput(const char* name, bool previous = false)
{
    GraphInput input;
    input.kind = GraphInput::Kind::Target;
    input.target = QString::fromLatin1(name);
    input.previous = previous;
    return input;
}

/// A graph with feedback: "trail" keeps its last frame, "out" reads it and the terminal.
GraphSpec feedbackSpec()
{
    GraphSpec spec;
    spec.id = QStringLiteral("trail");
    GraphTarget trail;
    trail.feedback = true;
    trail.scale = 0.5f;
    spec.targets[QStringLiteral("trail")] = trail;
    GraphPass step = passOf("step", "trail", "vec4 pTerminal(vec2 uv){return texture(in_last, uv) * 0.9;}");
    step.inputs[QStringLiteral("last")] = targetInput("trail", true);
    GraphPass out =
        passOf("show", "out", "vec4 pTerminal(vec2 uv){return max(texture(in_text, uv), texture(in_trail, uv));}");
    out.inputs[QStringLiteral("text")] = GraphInput{};
    out.inputs[QStringLiteral("trail")] = targetInput("trail");
    spec.passes = {step, out};
    return spec;
}

/// The message of the rule that refuses @p spec, or "" when it passes.
std::string refusal(const GraphSpec& spec)
{
    QString error;
    if (GraphProgram::validate(spec, &error))
        return {};
    EXPECT_FALSE(error.isEmpty());
    return error.toStdString();
}

#define EXPECT_REFUSED(spec, words) EXPECT_NE(refusal(spec).find(words), std::string::npos) << refusal(spec)

} // namespace

TEST(GraphSpec, AGraphWithFeedbackIsValid)
{
    EXPECT_EQ(refusal(feedbackSpec()), "");
}

TEST(GraphSpec, TheLastPassAndOnlyItWritesOut)
{
    GraphSpec spec = feedbackSpec();
    spec.passes.back().output = QStringLiteral("trail");
    EXPECT_REFUSED(spec, "writes \"out\"");
    spec = feedbackSpec();
    spec.passes.front().output = QStringLiteral("out");
    EXPECT_REFUSED(spec, "only the last pass");
    spec = feedbackSpec();
    spec.passes.clear();
    EXPECT_REFUSED(spec, "1 to 16 passes");
}

TEST(GraphSpec, AnInputReadsATargetAfterItsWriterOrItsLastFrame)
{
    // "show" reads "late" before "late" runs: only its previous frame is there.
    GraphSpec spec = feedbackSpec();
    GraphTarget late;
    late.feedback = true;
    spec.targets[QStringLiteral("late")] = late;
    spec.passes.front().inputs[QStringLiteral("late")] = targetInput("late");
    spec.passes.insert(spec.passes.begin() + 1, passOf("later", "late"));
    EXPECT_REFUSED(spec, "before a pass writes it");
    spec.passes.front().inputs[QStringLiteral("late")] = targetInput("late", true);
    EXPECT_EQ(refusal(spec), "");
    // The last frame needs feedback, which keeps it.
    spec.targets[QStringLiteral("late")].feedback = false;
    EXPECT_REFUSED(spec, "has no feedback");
    // A pass reads what it writes only as the last frame.
    spec = feedbackSpec();
    spec.passes.front().inputs[QStringLiteral("last")] = targetInput("trail");
    EXPECT_REFUSED(spec, "before a pass writes it");
    // Only targets are inputs.
    spec.passes.front().inputs[QStringLiteral("last")] = targetInput("out");
    EXPECT_REFUSED(spec, "not a target");
}

TEST(GraphSpec, EachTargetHasOneWriter)
{
    GraphSpec spec = feedbackSpec();
    spec.passes.insert(spec.passes.begin() + 1, passOf("again", "trail"));
    EXPECT_REFUSED(spec, "two writers");
    spec = feedbackSpec();
    spec.targets[QStringLiteral("unused")] = GraphTarget{};
    EXPECT_REFUSED(spec, "No pass writes target unused");
    spec = feedbackSpec();
    spec.passes.front().output = QStringLiteral("missing");
    EXPECT_REFUSED(spec, "not a target");
}

TEST(GraphSpec, AnAuxiliaryOutputIsAnotherTargetOfTheSameSize)
{
    GraphSpec spec = feedbackSpec();
    GraphTarget depth;
    depth.scale = 0.5f;
    depth.format = GraphFormat::R32f;
    spec.targets[QStringLiteral("depth")] = depth;
    spec.passes.front().auxOutput = QStringLiteral("depth");
    EXPECT_EQ(refusal(spec), "");
    spec.targets[QStringLiteral("depth")].scale = 1.0f;
    EXPECT_REFUSED(spec, "different sizes");
    spec.targets[QStringLiteral("depth")].scale = 0.5f;
    spec.passes.front().auxOutput = QStringLiteral("trail");
    EXPECT_REFUSED(spec, "two times");
    spec.passes.front().auxOutput = QStringLiteral("nothing");
    EXPECT_REFUSED(spec, "not a target");
    spec.passes.front().auxOutput.clear();
    spec.passes.back().auxOutput = QStringLiteral("depth");
    EXPECT_REFUSED(spec, "no auxiliary output");
}

TEST(GraphSpec, OnlyThePassThatWritesOutHasAQuadVertex)
{
    GraphSpec spec = feedbackSpec();
    spec.passes.back().quadVertex = "vec4 pVertex(vec2 uv){return vec4(uv * 2.0 - 1.0, 0, 1);}";
    EXPECT_EQ(refusal(spec), "");
    spec.passes.front().quadVertex = spec.passes.back().quadVertex;
    EXPECT_REFUSED(spec, "quad vertex");
}

TEST(GraphSpec, NamesAreShortLowercaseIdentifiers)
{
    for (const char* name : {"", "Upper", "with-dash", "with space", "abcdefghijklmnopqrstuvwxyz0123456"}) {
        SCOPED_TRACE(name);
        GraphSpec spec = feedbackSpec();
        spec.passes.front().name = QString::fromLatin1(name);
        EXPECT_REFUSED(spec, "a name is 1 to 32 characters");
        spec = feedbackSpec();
        spec.passes.back().inputs[QString::fromLatin1(name)] = GraphInput{};
        EXPECT_REFUSED(spec, "a name is 1 to 32 characters");
        spec = feedbackSpec();
        spec.uniforms[QString::fromLatin1(name)] = GraphUniform{};
        EXPECT_REFUSED(spec, "a name is 1 to 32 characters");
    }
    GraphSpec spec = feedbackSpec();
    spec.passes.front().name = QStringLiteral("show");
    EXPECT_REFUSED(spec, "Two passes");
    spec = feedbackSpec();
    spec.targets[QStringLiteral("out")] = GraphTarget{};
    EXPECT_REFUSED(spec, "not \"out\"");
    spec = feedbackSpec();
    spec.includes[QStringLiteral("bad\"name")] = "float x;";
    EXPECT_REFUSED(spec, "Include");
    spec = feedbackSpec();
    spec.passes.front().name = QStringLiteral("abcdefghijklmnopqrstuvwxyz012345");
    EXPECT_EQ(refusal(spec), "");
}

TEST(GraphSpec, TargetSizesAndScalesHaveLimits)
{
    for (const QSize size : {QSize(15, 64), QSize(64, 4097), QSize(0, 0)}) {
        GraphSpec spec = feedbackSpec();
        spec.targets[QStringLiteral("trail")].size = size;
        EXPECT_REFUSED(spec, "16 to 4096");
    }
    GraphSpec spec = feedbackSpec();
    spec.targets[QStringLiteral("trail")].size = QSize(16, 4096);
    EXPECT_EQ(refusal(spec), "");
    for (const float scale : {0.1f, 1.5f, 0.0f, std::numeric_limits<float>::quiet_NaN()}) {
        spec = feedbackSpec();
        spec.targets[QStringLiteral("trail")].scale = scale;
        EXPECT_REFUSED(spec, "0.125 to 1");
    }
}

TEST(GraphSpec, CountsHaveLimits)
{
    GraphSpec spec = feedbackSpec();
    spec.passes.clear();
    for (int i = 0; i < 16; ++i)
        spec.passes.push_back(passOf(("p" + std::to_string(i)).c_str(), "out"));
    for (std::size_t i = 0; i + 1 < spec.passes.size(); ++i) {
        spec.passes[i].output = QStringLiteral("t%1").arg(i);
        spec.targets[spec.passes[i].output] = GraphTarget{};
    }
    spec.targets.erase(QStringLiteral("trail"));
    // 15 targets: too many, and so the first check that fails names targets.
    EXPECT_REFUSED(spec, "at most 8 targets");
    spec.passes.push_back(passOf("p16", "out"));
    EXPECT_REFUSED(spec, "1 to 16 passes");

    spec = feedbackSpec();
    for (int i = 0; i < 9; ++i)
        spec.passes.back().inputs[QStringLiteral("i%1").arg(i)] = GraphInput{};
    EXPECT_REFUSED(spec, "more than 8 inputs");

    spec = feedbackSpec();
    for (int i = 0; i < 17; ++i)
        spec.includes[QStringLiteral("i%1").arg(i)] = "";
    EXPECT_REFUSED(spec, "at most 16 includes");

    spec = feedbackSpec();
    for (int i = 0; i < 33; ++i)
        spec.uniforms[QStringLiteral("n%1").arg(i)] = GraphUniform{};
    EXPECT_REFUSED(spec, "at most 32 number uniforms");
    spec = feedbackSpec();
    GraphUniform color;
    color.type = GraphUniform::Type::Color;
    for (int i = 0; i < 17; ++i)
        spec.uniforms[QStringLiteral("c%1").arg(i)] = color;
    EXPECT_REFUSED(spec, "16 color uniforms");
    spec.uniforms.erase(QStringLiteral("c0"));
    for (int i = 0; i < 32; ++i)
        spec.uniforms[QStringLiteral("n%1").arg(i)] = GraphUniform{};
    EXPECT_EQ(refusal(spec), "");
}

TEST(GraphSpec, TheGlslHasLimitsForEachStageAndTheGraph)
{
    const QByteArray big(64 * 1024 + 1, ' ');
    GraphSpec spec = feedbackSpec();
    spec.passes.front().code += big;
    EXPECT_REFUSED(spec, "64 KiB");
    spec = feedbackSpec();
    spec.includes[QStringLiteral("big")] = big;
    EXPECT_REFUSED(spec, "64 KiB");
    // Each part fits, and all together do not.
    spec = feedbackSpec();
    for (int i = 0; i < 5; ++i)
        spec.includes[QStringLiteral("i%1").arg(i)] = QByteArray(60 * 1024, ' ');
    EXPECT_REFUSED(spec, "256 KiB");
}

TEST(GraphSpec, UniformDefaultsAreInTheirRange)
{
    GraphSpec spec = feedbackSpec();
    GraphUniform speed;
    speed.value[0] = 2.0f;
    speed.min = 0.0f;
    speed.max = 1.0f;
    spec.uniforms[QStringLiteral("speed")] = speed;
    EXPECT_REFUSED(spec, "outside its minimum and maximum");
    spec.uniforms[QStringLiteral("speed")].value[0] = 0.5f;
    EXPECT_EQ(refusal(spec), "");
    GraphUniform tint;
    tint.type = GraphUniform::Type::Color;
    tint.value = {1.0f, 0.5f, 2.0f, 1.0f};
    spec.uniforms[QStringLiteral("tint")] = tint;
    EXPECT_REFUSED(spec, "0 to 1");
    spec.uniforms[QStringLiteral("tint")].value[2] = std::numeric_limits<float>::infinity();
    EXPECT_REFUSED(spec, "finite");
}

TEST(GraphGlsl, InputsTakeChannelsInTheOrderOfTheirNames)
{
    const GraphSpec spec = feedbackSpec();
    QString error;
    const auto stage = GraphProgram::stage(spec, 1, &error);
    ASSERT_TRUE(stage) << error.toStdString();
    EXPECT_EQ(stage->preamble, "#define in_text iChannel0\n#define in_trail iChannel1\n");
    EXPECT_TRUE(stage->code.startsWith("#include <terminal_multipass.glsl>\n"));
}

TEST(GraphGlsl, UniformsTakeTheParameterSlotsOfAPack)
{
    GraphSpec spec = feedbackSpec();
    GraphUniform number;
    GraphUniform count;
    count.type = GraphUniform::Type::Int;
    GraphUniform on;
    on.type = GraphUniform::Type::Bool;
    GraphUniform tint;
    tint.type = GraphUniform::Type::Color;
    spec.uniforms[QStringLiteral("a_speed")] = number;
    spec.uniforms[QStringLiteral("b_count")] = count;
    spec.uniforms[QStringLiteral("c_tint")] = tint;
    spec.uniforms[QStringLiteral("d_on")] = on;
    for (int i = 0; i < 4; ++i)
        spec.uniforms[QStringLiteral("e%1").arg(i)] = number;
    spec.uniforms[QStringLiteral("f_glow")] = tint;
    QString error;
    const auto stage = GraphProgram::stage(spec, 0, &error);
    ASSERT_TRUE(stage) << error.toStdString();
    EXPECT_EQ(stage->preamble,
              "#define in_last iChannel0\n"
              "#define u_a_speed customParams[0].x\n"
              "#define u_b_count int(customParams[0].y)\n"
              "#define u_c_tint customColors[0]\n"
              "#define u_d_on (customParams[0].z != 0.0)\n"
              "#define u_e0 customParams[0].w\n"
              "#define u_e1 customParams[1].x\n"
              "#define u_e2 customParams[1].y\n"
              "#define u_e3 customParams[1].z\n"
              "#define u_f_glow customColors[1]\n");
}

TEST(GraphGlsl, QuotedIncludesComeFromTheSpecOnly)
{
    GraphSpec spec = feedbackSpec();
    spec.includes[QStringLiteral("common")] =
        "#include \"lib/math.glsl\"\nfloat twice(float x) { return add(x, x); }\n";
    spec.includes[QStringLiteral("lib/math.glsl")] = "float add(float a, float b) { return a + b; }\n";
    spec.passes.front().code =
        "#include \"common\"\n#include <terminal_color.glsl>\n"
        "vec4 pTerminal(vec2 uv){return vec4(twice(0.25));}";
    QString error;
    const auto stage = GraphProgram::stage(spec, 0, &error);
    ASSERT_TRUE(stage) << error.toStdString();
    const QByteArray& code = stage->code;
    EXPECT_FALSE(code.contains("#include \"")) << code.toStdString();
    EXPECT_TRUE(code.contains("#include <terminal_color.glsl>"));
    EXPECT_LT(code.indexOf("float add"), code.indexOf("float twice"));

    spec.passes.front().code = "#include \"missing\"\nvec4 pTerminal(vec2 uv){return vec4(0);}";
    EXPECT_FALSE(GraphProgram::stage(spec, 0, &error));
    EXPECT_TRUE(error.contains(QStringLiteral("missing"))) << error.toStdString();
    spec.includes[QStringLiteral("loop")] = "#include \"loop\"\n";
    spec.passes.front().code = "#include \"loop\"\nvec4 pTerminal(vec2 uv){return vec4(0);}";
    EXPECT_FALSE(GraphProgram::stage(spec, 0, &error));
    EXPECT_TRUE(error.contains(QStringLiteral("includes itself"))) << error.toStdString();
}

TEST(GraphGlsl, APassLeavesMainVersionAndExtensionsToAfterglow)
{
    const QByteArray end = "\nvec4 pTerminal(vec2 uv){return vec4(0);}";
    for (const QByteArray& code : {QByteArray("void main() { }"), QByteArray("#version 450"),
                                   QByteArray("  #  extension GL_EXT_debug_printf : enable")}) {
        SCOPED_TRACE(code.toStdString());
        GraphSpec spec = feedbackSpec();
        spec.passes.front().code = code + end;
        QString error;
        EXPECT_FALSE(GraphProgram::stage(spec, 0, &error));
        EXPECT_TRUE(error.contains(QStringLiteral("cannot"))) << error.toStdString();
        // The same text in an include.
        spec.includes[QStringLiteral("inc")] = code;
        spec.passes.front().code = "#include \"inc\"" + end;
        EXPECT_FALSE(GraphProgram::stage(spec, 0, &error));
        // And in the quad vertex.
        spec = feedbackSpec();
        spec.passes.back().quadVertex = code + "\nvec4 pVertex(vec2 uv){return vec4(uv, 0, 1);}";
        EXPECT_FALSE(GraphProgram::stage(spec, 1, &error));
    }
    // A comment that names them is not a definition.
    GraphSpec spec = feedbackSpec();
    spec.passes.front().code = "// not main(), no #version\n/* void main() { }\n#extension X : enable */" + end;
    QString error;
    EXPECT_TRUE(GraphProgram::stage(spec, 0, &error)) << error.toStdString();
}

TEST(GraphCompile, TheLastPassHoldsTheGraphAndTheDefaults)
{
    GraphSpec spec = feedbackSpec();
    GraphUniform fade;
    fade.value[0] = 0.75f;
    spec.uniforms[QStringLiteral("fade")] = fade;
    GraphUniform tint;
    tint.type = GraphUniform::Type::Color;
    tint.value = {0.25f, 0.5f, 0.75f, 1.0f};
    spec.uniforms[QStringLiteral("tint")] = tint;
    spec.passes.front().code = "vec4 pTerminal(vec2 uv){return texture(in_last, uv) * u_fade * u_tint;}";
    QString error;
    const auto program = ShaderProgram::compileGraph(spec, 7, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const GraphProgram* graph = program->graph();
    ASSERT_TRUE(graph);
    EXPECT_EQ(graph->id(), 7u);
    EXPECT_TRUE(program->graphStage());
    // Feedback animates: the window renders every frame while it shows.
    EXPECT_TRUE(program->animated());
    EXPECT_EQ(program->params()[0], 0.75f);
    EXPECT_EQ(program->colors()[1], 0.5f);
    ASSERT_EQ(graph->targets().size(), 1u);
    ASSERT_EQ(graph->passes().size(), 2u);
    const GraphProgram::Pass& step = graph->passes()[0];
    ASSERT_TRUE(step.program);
    EXPECT_TRUE(step.program->graphStage());
    EXPECT_EQ(step.output, 0);
    ASSERT_EQ(step.channels.size(), 1u);
    EXPECT_EQ(step.channels[0].source, GraphProgram::Channel::Source::Previous);
    const GraphProgram::Pass& show = graph->passes()[1];
    EXPECT_FALSE(show.program);
    EXPECT_EQ(show.output, -1);
    ASSERT_EQ(show.channels.size(), 2u);
    EXPECT_EQ(show.channels[0].source, GraphProgram::Channel::Source::Terminal);
    EXPECT_EQ(show.channels[1].source, GraphProgram::Channel::Source::Current);
}

TEST(GraphCompile, AnErrorNamesThePassAndARefusedSpecCompilesNothing)
{
    GraphSpec spec = feedbackSpec();
    spec.passes.front().code = "vec4 pTerminal(vec2 uv){return undefinedThing;}";
    QString error;
    EXPECT_FALSE(ShaderProgram::compileGraph(spec, 1, &error));
    EXPECT_TRUE(error.startsWith(QStringLiteral("Pass step:"))) << error.toStdString();
    const std::uint64_t bakes = ShaderProgram::bakeCount();
    spec = feedbackSpec();
    spec.passes.back().output = QStringLiteral("trail");
    EXPECT_FALSE(ShaderProgram::compileGraph(spec, 1, &error));
    EXPECT_EQ(ShaderProgram::bakeCount(), bakes);
}

namespace {

GraphBuffer bufferOf(std::uint32_t bytes, const char* layout = "uint values[];", std::uint32_t readback = 0)
{
    GraphBuffer buffer;
    buffer.bytes = bytes;
    buffer.layout = layout;
    buffer.readback = readback;
    return buffer;
}

/// One pass that reads "colors" and "counts", and shows the first color.
GraphSpec bufferSpec()
{
    GraphSpec spec;
    spec.id = QStringLiteral("buffers");
    spec.buffers[QStringLiteral("counts")] = bufferOf(64);
    spec.buffers[QStringLiteral("colors")] = bufferOf(256, "vec4 color[16];", 16);
    GraphPass out = passOf("show", "out", "vec4 pTerminal(vec2 uv){return colors.color[counts.values[0] % 16u];}");
    out.reads = {QStringLiteral("counts"), QStringLiteral("colors")};
    spec.passes = {out};
    return spec;
}

GraphBufferWrite writeOf(const char* buffer, std::uint32_t offset, qsizetype bytes)
{
    GraphBufferWrite write;
    write.buffer = QString::fromLatin1(buffer);
    write.offset = offset;
    write.data = QByteArray(bytes, '\x01');
    return write;
}

} // namespace

TEST(GraphBuffer, ABufferSpecIsValid)
{
    EXPECT_EQ(refusal(bufferSpec()), "");
}

TEST(GraphBuffer, SizesAreMultiplesOf16Within32MiB)
{
    for (const std::uint32_t bytes : {0u, 8u, 24u, 32u * 1024u * 1024u + 16u}) {
        GraphSpec spec = bufferSpec();
        spec.buffers[QStringLiteral("counts")].bytes = bytes;
        EXPECT_REFUSED(spec, "its size is 16 to 33,554,432 bytes");
    }
    for (const std::uint32_t bytes : {16u, 4096u, 32u * 1024u * 1024u}) {
        GraphSpec spec = bufferSpec();
        spec.buffers[QStringLiteral("counts")].bytes = bytes;
        EXPECT_EQ(refusal(spec), "") << bytes;
    }
}

TEST(GraphBuffer, AReadbackIsAtMost256BytesInsideTheBuffer)
{
    GraphSpec spec = bufferSpec();
    spec.buffers[QStringLiteral("colors")].readback = 256;
    EXPECT_EQ(refusal(spec), "");
    spec.buffers[QStringLiteral("colors")].readback = 257;
    EXPECT_REFUSED(spec, "its readback is 0 to 256 bytes");
    spec = bufferSpec();
    spec.buffers[QStringLiteral("counts")].readback = 80;
    EXPECT_REFUSED(spec, "inside the buffer");
}

TEST(GraphBuffer, ANameIsAnIdentifierThatGlslDoesNotKeep)
{
    for (const char* name : {"2nd", "_head", "gl_data", "a__b", "Upper", ""}) {
        GraphSpec spec = bufferSpec();
        spec.buffers[QString::fromLatin1(name)] = bufferOf(16);
        EXPECT_REFUSED(spec, "Buffer \"") << name;
    }
    GraphSpec spec = bufferSpec();
    spec.buffers[QStringLiteral("spark_heads2")] = bufferOf(16);
    EXPECT_EQ(refusal(spec), "");
}

TEST(GraphBuffer, ALayoutIsMembersOnly)
{
    GraphSpec spec = bufferSpec();
    spec.buffers[QStringLiteral("counts")].layout = "  \n";
    EXPECT_REFUSED(spec, "has no layout");
    for (const char* layout :
         {"uint a; } x; layout(binding = 5) uniform sampler2D evil; buffer B { uint b;", "uint a; /*", "uint a; // x",
          "#define X\nuint a;", "uint a; \\", "struct S { uint a; }; S s;"}) {
        spec = bufferSpec();
        spec.buffers[QStringLiteral("counts")].layout = layout;
        EXPECT_REFUSED(spec, "a layout is members only") << layout;
    }
    spec = bufferSpec();
    spec.buffers[QStringLiteral("counts")].layout = QByteArray(GraphLimits::StageBytes + 1, ' ') + "uint a;";
    EXPECT_REFUSED(spec, "its layout is over 64 KiB");
}

TEST(GraphBuffer, AGraphHasAtMost8Buffers)
{
    GraphSpec spec = bufferSpec();
    for (int i = 0; i < 6; ++i)
        spec.buffers[QStringLiteral("extra%1").arg(i)] = bufferOf(16);
    EXPECT_EQ(refusal(spec), "");
    spec.buffers[QStringLiteral("extra6")] = bufferOf(16);
    EXPECT_REFUSED(spec, "at most 8 buffers");
}

TEST(GraphBuffer, APassReadsBuffersOfTheGraphOneTimeEachWithinTheDeviceCount)
{
    GraphSpec spec = bufferSpec();
    spec.passes.back().reads.push_back(QStringLiteral("missing"));
    EXPECT_REFUSED(spec, "reads \"missing\", which is not a buffer");
    spec = bufferSpec();
    spec.passes.back().reads.push_back(QStringLiteral("counts"));
    EXPECT_REFUSED(spec, "reads counts two times");
    spec = bufferSpec();
    for (int i = 0; i < 3; ++i) {
        spec.buffers[QStringLiteral("extra%1").arg(i)] = bufferOf(16);
        spec.passes.back().reads.push_back(QStringLiteral("extra%1").arg(i));
    }
    // Five: one past the four bindings, 23 to 26.
    EXPECT_REFUSED(spec, "reads more than 4 storage buffers");
    spec.passes.back().reads.removeLast();
    EXPECT_EQ(refusal(spec), "");
    // A device with 4 storage buffers for each stage binds the pane cards
    // and 3 of a pass.
    QString error;
    EXPECT_FALSE(GraphProgram::validate(spec, &error, 3));
    EXPECT_TRUE(error.contains(QStringLiteral("more than 3"))) << error.toStdString();
    spec.passes.back().reads.removeLast();
    EXPECT_TRUE(GraphProgram::validate(spec, &error, 3)) << error.toStdString();
}

TEST(GraphBuffer, AWriteGoesIntoABufferOfTheSpecAtAnAlignedOffset)
{
    const GraphSpec spec = bufferSpec();
    QString error;
    EXPECT_TRUE(GraphProgram::validateWrite(spec, writeOf("counts", 0, 64), &error)) << error.toStdString();
    EXPECT_TRUE(GraphProgram::validateWrite(spec, writeOf("counts", 60, 4), &error)) << error.toStdString();
    EXPECT_TRUE(GraphProgram::validateWrite(spec, writeOf("counts", 8, 3), &error)) << error.toStdString();
    EXPECT_FALSE(GraphProgram::validateWrite(spec, writeOf("counts", 60, 5), &error));
    EXPECT_TRUE(error.contains(QStringLiteral("ends at byte 65"))) << error.toStdString();
    EXPECT_FALSE(GraphProgram::validateWrite(spec, writeOf("counts", 2, 4), &error));
    EXPECT_TRUE(error.contains(QStringLiteral("multiple of 4"))) << error.toStdString();
    EXPECT_FALSE(GraphProgram::validateWrite(spec, writeOf("counts", 0xFFFFFFFCu, 8), &error));
    EXPECT_FALSE(GraphProgram::validateWrite(spec, writeOf("missing", 0, 4), &error));
    EXPECT_TRUE(error.contains(QStringLiteral("no buffer"))) << error.toStdString();
}

TEST(GraphGlsl, BuffersAreReadonlyBlocksAtBinding23InTheOrderOfTheirNames)
{
    QString error;
    const auto stage = GraphProgram::stage(bufferSpec(), 0, &error);
    ASSERT_TRUE(stage) << error.toStdString();
    const QByteArray preamble = stage->preamble;
    EXPECT_TRUE(
        preamble.contains("layout(std430, binding = 23) readonly buffer GraphBuffer_colors {\nvec4 color[16];\n} "
                          "colors;\n"))
        << preamble.toStdString();
    EXPECT_TRUE(
        preamble.contains("layout(std430, binding = 24) readonly buffer GraphBuffer_counts {\nuint values[];\n} "
                          "counts;\n"))
        << preamble.toStdString();
    // A pass that reads no buffer declares none.
    GraphSpec spec = bufferSpec();
    spec.passes.back().reads.clear();
    spec.passes.back().code = "vec4 pTerminal(vec2 uv){return vec4(1);}";
    const auto plain = GraphProgram::stage(spec, 0, &error);
    ASSERT_TRUE(plain) << error.toStdString();
    EXPECT_FALSE(plain->preamble.contains("buffer")) << plain->preamble.toStdString();
}

TEST(GraphCompile, TheFragmentStageAndTheQuadVertexReadTheBuffers)
{
    GraphSpec spec = bufferSpec();
    spec.passes.back().quadVertex =
        "vec4 pVertex(vec2 uv){return vec4((uv * 2.0 - 1.0) * float(counts.values[1]), 0.0, 1.0);}";
    QString error;
    const auto program = ShaderProgram::compileGraph(spec, 9, &error);
    ASSERT_TRUE(program) << error.toStdString();
    EXPECT_EQ(program->storageBuffers(), 2);
    const GraphProgram* graph = program->graph();
    ASSERT_TRUE(graph);
    ASSERT_EQ(graph->buffers().size(), 2u);
    EXPECT_EQ(graph->buffers()[0].name, QStringLiteral("colors"));
    EXPECT_EQ(graph->buffers()[0].settings.readback, 16u);
    EXPECT_EQ(graph->storagePerPass(), 2);
    EXPECT_EQ(graph->passes().back().buffers, (std::vector<int>{0, 1}));
    ASSERT_TRUE(graph->buffer(QStringLiteral("counts")));
    EXPECT_FALSE(graph->buffer(QStringLiteral("missing")));
    const auto bindings = [](const QShader& shader) {
        std::vector<int> result;
        for (const auto& block : shader.description().storageBlocks())
            if (block.binding >= 23)
                result.push_back(block.binding);
        std::sort(result.begin(), result.end());
        return result;
    };
    EXPECT_EQ(bindings(program->shader()), (std::vector<int>{23, 24}));
    EXPECT_EQ(bindings(program->vertexShader()), (std::vector<int>{23, 24}));
}

TEST(GraphCompile, AnEarlierPassReadsABufferAndTheLastPassReadsNone)
{
    GraphSpec spec = bufferSpec();
    GraphTarget color;
    color.format = GraphFormat::Rgba8;
    spec.targets[QStringLiteral("color")] = color;
    GraphPass first = spec.passes.back();
    first.name = QStringLiteral("pick");
    first.output = QStringLiteral("color");
    first.reads = {QStringLiteral("colors")};
    first.code = "vec4 pTerminal(vec2 uv){return colors.color[0];}";
    GraphPass last = passOf("show", "out", "vec4 pTerminal(vec2 uv){return texture(in_color, uv);}");
    last.inputs[QStringLiteral("color")] = targetInput("color");
    spec.passes = {first, last};
    QString error;
    const auto program = ShaderProgram::compileGraph(spec, 10, &error);
    ASSERT_TRUE(program) << error.toStdString();
    EXPECT_EQ(program->storageBuffers(), 0);
    ASSERT_TRUE(program->graph()->passes()[0].program);
    EXPECT_EQ(program->graph()->passes()[0].program->storageBuffers(), 1);
    EXPECT_EQ(program->graph()->passes()[0].buffers, std::vector<int>{0});
    EXPECT_EQ(program->graph()->storagePerPass(), 1);
}

TEST(GraphCompile, ALayoutLargerThanItsBufferIsRefused)
{
    GraphSpec spec = bufferSpec();
    // 16 colors of 16 bytes: 256 bytes, in a buffer of 128.
    spec.buffers[QStringLiteral("colors")] = bufferOf(128, "vec4 color[16];");
    QString error;
    EXPECT_FALSE(ShaderProgram::compileGraph(spec, 11, &error));
    EXPECT_TRUE(error.contains(QStringLiteral("the layout of buffer colors takes 256 bytes, more than its 128")))
        << error.toStdString();
    // A runtime array has no size of its own: any buffer holds it.
    spec.buffers[QStringLiteral("colors")] = bufferOf(16, "vec4 color[];");
    spec.passes.back().code = "vec4 pTerminal(vec2 uv){return colors.color[counts.values[0] % 1u];}";
    EXPECT_TRUE(ShaderProgram::compileGraph(spec, 11, &error)) << error.toStdString();
}

TEST(GraphMemory, TheMemoryOfAGraphCountsTargetsAndEachBufferThreeTimes)
{
    GraphSpec spec = bufferSpec();
    GraphTarget half;
    half.scale = 0.5f; // RGBA16F: 8 bytes a texel
    half.feedback = true;
    GraphTarget fixed;
    fixed.size = QSize(16, 32);
    fixed.format = GraphFormat::R32f;
    spec.targets[QStringLiteral("half")] = half;
    spec.targets[QStringLiteral("fixed")] = fixed;
    GraphPass first = passOf("a", "half");
    GraphPass second = passOf("b", "fixed");
    spec.passes.insert(spec.passes.begin(), {first, second});
    QString error;
    const auto program = ShaderProgram::compileGraph(spec, 12, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const GraphProgram& graph = *program->graph();
    EXPECT_EQ(GraphProgram::targetSize(half, QSize(201, 100)), QSize(101, 50));
    EXPECT_EQ(GraphProgram::targetSize(fixed, QSize(201, 100)), QSize(16, 32));
    const std::uint64_t buffers = (64 + 256) * 3;
    EXPECT_EQ(graph.memory(QSize(200, 100)), 100u * 50 * 8 * 2 + 16u * 32 * 4 + buffers);
    // A canvas target follows the canvas, a fixed one and the buffers do not.
    EXPECT_EQ(graph.memory(QSize(400, 200)), 200u * 100 * 8 * 2 + 16u * 32 * 4 + buffers);
    // The largest graph: 8 buffers of 32 MiB hold 768 MiB with their copies.
    GraphSpec large;
    large.id = QStringLiteral("large");
    GraphPass only = passOf("only", "out");
    for (int i = 0; i < GraphLimits::Buffers; ++i)
        large.buffers[QStringLiteral("b%1").arg(i)] = bufferOf(GraphLimits::MaximumBufferBytes);
    large.passes = {only};
    const auto largest = ShaderProgram::compileGraph(large, 13, &error);
    ASSERT_TRUE(largest) << error.toStdString();
    EXPECT_EQ(largest->graph()->memory(QSize(100, 100)), 768ull * 1024 * 1024);
}

TEST(GraphMemory, ReservationsStayUnderTheLimit)
{
    GraphMemory memory;
    EXPECT_EQ(memory.limit(), 256ull * 1024 * 1024);
    memory.setLimit(1000);
    EXPECT_TRUE(memory.reserve(600));
    EXPECT_FALSE(memory.reserve(401));
    EXPECT_EQ(memory.used(), 600u);
    EXPECT_TRUE(memory.fits(400));
    EXPECT_TRUE(memory.reserve(400));
    EXPECT_FALSE(memory.reserve(1));
    EXPECT_FALSE(memory.reserve(std::numeric_limits<std::uint64_t>::max()));
    memory.release(500);
    EXPECT_EQ(memory.used(), 500u);
    // A lower limit frees nothing: new reservations wait.
    memory.setLimit(400);
    EXPECT_FALSE(memory.fits(0));
    EXPECT_FALSE(memory.reserve(1));
    memory.release(200);
    EXPECT_TRUE(memory.reserve(100));
    // More given back than held leaves nothing held.
    memory.release(10000);
    EXPECT_EQ(memory.used(), 0u);
}
