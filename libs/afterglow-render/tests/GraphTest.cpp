// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

// The spec rules, the GLSL and the memory of render graphs. These tests need
// no GPU: the baker makes SPIR-V on the CPU.

#include <AfterglowRender/GraphMemory.h>
#include <AfterglowRender/GraphProgram.h>

#include <rhi/qshaderdescription.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <functional>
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

/// The GraphPass block that every stage of a graph declares first.
const QByteArray PassBlock =
    "layout(std140, binding = 27) uniform GraphPass {\n    uvec4 uInvocations;\n"
    "    uvec4 uGraphFrame;\n    vec4 uGraphTime;\n};\n";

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
    EXPECT_EQ(stage->preamble, PassBlock + "#define in_text iChannel0\n#define in_trail iChannel1\n");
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
              PassBlock
                  + "#define in_last iChannel0\n"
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

// graph_update: the targets and buffers of a new spec that keep their
// contents, and those that start as zeros (data.reset).
TEST(GraphUpdate, ATargetOrABufferOfTheSameShapeKeepsItsContents)
{
    const QString half = QStringLiteral("half"), fixed = QStringLiteral("fixed"), counts = QStringLiteral("counts"),
                  colors = QStringLiteral("colors");
    const auto specWith = [&](const std::function<void(GraphSpec&)>& change) {
        GraphSpec spec = bufferSpec();
        GraphTarget scaled;
        scaled.scale = 0.5f;
        scaled.feedback = true;
        GraphTarget sized;
        sized.size = QSize(16, 32);
        sized.format = GraphFormat::R32f;
        spec.targets[half] = scaled;
        spec.targets[fixed] = sized;
        spec.passes.insert(spec.passes.begin(), {passOf("a", "half"), passOf("b", "fixed")});
        change(spec);
        return spec;
    };
    const auto compile = [](const GraphSpec& spec) {
        QString error;
        const auto program = ShaderProgram::compileGraph(spec, 30, &error);
        EXPECT_TRUE(program) << error.toStdString();
        return program;
    };
    const auto before = compile(specWith([](GraphSpec&) { }));
    ASSERT_TRUE(before);
    const QSize canvas(200, 100);
    const auto resetBy = [&](const std::function<void(GraphSpec&)>& change) {
        const auto after = compile(specWith(change));
        return after ? after->graph()->reset(*before->graph(), canvas) : GraphReset{{QStringLiteral("?")}, {}};
    };
    // The same spec keeps everything. So do a new filter, wrap, feedback
    // and readback, new pass code and passes that swap their outputs.
    EXPECT_EQ(resetBy([](GraphSpec&) { }), GraphReset{});
    EXPECT_EQ(resetBy([&](GraphSpec& spec) {
                  GraphTarget& target = spec.targets[half];
                  target.nearest = true;
                  target.wrap = ShaderWrap::Repeat;
                  target.feedback = false;
                  spec.buffers[colors].readback = 0;
                  spec.passes[0].code = "vec4 pTerminal(vec2 uv){return vec4(0.5);}";
                  std::swap(spec.passes[0].output, spec.passes[1].output);
              }),
              GraphReset{});
    // Another rule that gives the same pixels keeps the contents: the
    // renderer compares the textures that it has.
    EXPECT_EQ(resetBy([&](GraphSpec& spec) {
                  spec.targets[half].size = QSize(100, 50);
              }),
              GraphReset{});
    // A new format, a new pixel size or a new name starts as zeros.
    EXPECT_EQ(resetBy([&](GraphSpec& spec) {
                  spec.targets[half].format = GraphFormat::Rgba8;
                  spec.targets[fixed].size = QSize(32, 32);
              }),
              (GraphReset{{fixed, half}, {}}));
    EXPECT_EQ(resetBy([&](GraphSpec& spec) {
                  spec.targets[QStringLiteral("extra")] = spec.targets[fixed];
                  spec.passes.insert(spec.passes.begin(), passOf("c", "extra"));
              }),
              (GraphReset{{QStringLiteral("extra")}, {}}));
    // A buffer with new bytes or a new layout starts as zeros, and so does a new one.
    EXPECT_EQ(resetBy([&](GraphSpec& spec) {
                  spec.buffers[counts].bytes = 128;
                  spec.buffers[QStringLiteral("more")] = bufferOf(16);
              }),
              (GraphReset{{}, {counts, QStringLiteral("more")}}));
    EXPECT_EQ(resetBy([&](GraphSpec& spec) {
                  spec.buffers[colors].layout = "vec4 color[15]; vec4 last;";
              }),
              (GraphReset{{}, {colors}}));
    // A resource that goes is not listed: it has no contents to keep.
    EXPECT_EQ(resetBy([&](GraphSpec& spec) {
                  spec.targets.erase(fixed);
                  spec.passes.erase(spec.passes.begin() + 1);
              }),
              GraphReset{});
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

namespace {

GraphPass computeOf(const char* name, QByteArray code = "void pCompute(uvec3 id){}")
{
    GraphPass pass;
    pass.name = QString::fromLatin1(name);
    pass.kind = GraphPass::Kind::Compute;
    pass.code = std::move(code);
    pass.invocations = {64, 1, 1};
    return pass;
}

/// A compute pass "move" that writes "sparks" and counts its invocations in
/// "hits", which clears each frame. The last pass reads both.
GraphSpec computeSpec()
{
    GraphSpec spec;
    spec.id = QStringLiteral("sparks");
    spec.buffers[QStringLiteral("sparks")] = bufferOf(1024, "vec4 spark[];");
    GraphBuffer hits = bufferOf(16, "uint count;");
    hits.clearEachFrame = true;
    spec.buffers[QStringLiteral("hits")] = hits;
    GraphPass move =
        computeOf("move", "void pCompute(uvec3 id){sparks.spark[id.x] += vec4(1.0); atomicAdd(hits.count, 1u);}");
    move.writes = {QStringLiteral("sparks"), QStringLiteral("hits")};
    GraphPass show = passOf("show", "out", "vec4 pTerminal(vec2 uv){return sparks.spark[0] * float(hits.count);}");
    show.reads = {QStringLiteral("sparks"), QStringLiteral("hits")};
    spec.passes = {move, show};
    return spec;
}

std::string refusal(const GraphSpec& spec, const GraphCaps& caps)
{
    QString error;
    if (GraphProgram::validate(spec, &error, caps))
        return {};
    return error.toStdString();
}

} // namespace

TEST(GraphCompute, AComputeSpecIsValid)
{
    EXPECT_EQ(refusal(computeSpec()), "");
}

TEST(GraphCompute, AComputePassComesBeforeTheLastPassAndWritesNoTarget)
{
    GraphSpec spec = computeSpec();
    spec.targets[QStringLiteral("glow")] = GraphTarget{};
    spec.passes.front().output = QStringLiteral("glow");
    EXPECT_REFUSED(spec, "Pass move is a compute pass: it writes buffers, not targets");
    spec = computeSpec();
    spec.targets[QStringLiteral("glow")] = GraphTarget{};
    spec.passes.front().auxOutput = QStringLiteral("glow");
    EXPECT_REFUSED(spec, "Pass move is a compute pass: it writes buffers, not targets");
    spec = computeSpec();
    spec.passes.front().quadVertex = "vec4 pVertex(vec2 uv){return vec4(0);}";
    EXPECT_REFUSED(spec, "Pass move has a quad vertex");
    spec = computeSpec();
    spec.passes = {spec.passes.front()};
    EXPECT_REFUSED(spec, "The last pass, move, writes \"out\": it is a fragment pass");
}

TEST(GraphCompute, OnlyAComputePassWritesBuffersEachOneTime)
{
    GraphSpec spec = computeSpec();
    spec.passes.back().writes = {QStringLiteral("sparks")};
    EXPECT_REFUSED(spec, "Pass show writes buffers, and only a compute pass does");
    spec = computeSpec();
    spec.passes.back().invocations = {1, 1, 1};
    EXPECT_REFUSED(spec, "Pass show has invocations, and only a compute pass does");
    spec = computeSpec();
    spec.passes.front().writes.push_back(QStringLiteral("missing"));
    EXPECT_REFUSED(spec, "Pass move writes \"missing\", which is not a buffer");
    spec = computeSpec();
    spec.passes.front().reads = {QStringLiteral("sparks")};
    EXPECT_REFUSED(spec, "Pass move reads and writes sparks: a write reads too");
    spec = computeSpec();
    spec.passes.front().writes.push_back(QStringLiteral("hits"));
    EXPECT_REFUSED(spec, "Pass move writes hits two times");
    spec = computeSpec();
    for (int i = 0; i < 3; ++i) {
        spec.buffers[QStringLiteral("extra%1").arg(i)] = bufferOf(16);
        spec.passes.front().reads.push_back(QStringLiteral("extra%1").arg(i));
    }
    // Two writes and three reads: one past the four bindings.
    EXPECT_REFUSED(spec, "Pass move reads and writes more than 4 storage buffers");
    spec.passes.front().reads.removeLast();
    EXPECT_EQ(refusal(spec), "");
}

TEST(GraphCompute, TheSizesOfAComputePassHaveLimits)
{
    GraphSpec spec = computeSpec();
    GraphPass& move = spec.passes.front();
    move.localSize = {0, 1, 1};
    EXPECT_REFUSED(spec, "Pass move: the x of its local size is 1 to 1024");
    move.localSize = {1, 1, 65};
    EXPECT_REFUSED(spec, "Pass move: the z of its local size is 1 to 64");
    move.localSize = {1024, 2, 1};
    EXPECT_REFUSED(spec, "Pass move: its local size has 2048 invocations, and a group has at most 1024");
    move.localSize = {1024, 1, 1};
    move.invocations = {64, 0, 1};
    EXPECT_REFUSED(spec, "Pass move: the y of its invocations is at least 1");
    move.invocations = {4097, 4097, 1};
    EXPECT_REFUSED(spec, "Pass move has 16785409 invocations, and a pass has at most 16,777,216");
    move.invocations = {4096, 4096, 1};
    EXPECT_EQ(refusal(spec), "");
    // Groups of one: 65,536 of them on x is one past a dispatch.
    move.localSize = {1, 1, 1};
    move.invocations = {65536, 1, 1};
    EXPECT_REFUSED(spec, "Pass move needs 65536 groups on x, and a dispatch has at most 65535");
    move.invocations = {65535, 1, 1};
    EXPECT_EQ(refusal(spec), "");
    // Five passes at the limit of a pass are past the limit of a graph, and four are not.
    spec = computeSpec();
    spec.passes.front().invocations = {4096, 4096, 1};
    const GraphPass full = spec.passes.front();
    for (int i = 1; i < 5; ++i) {
        GraphPass more = full;
        more.name = QStringLiteral("move%1").arg(i);
        spec.passes.insert(spec.passes.begin(), more);
    }
    EXPECT_REFUSED(spec, "The compute passes of the graph have 83886080 invocations");
    spec.passes.erase(spec.passes.begin());
    EXPECT_EQ(refusal(spec), "");
}

TEST(GraphCompute, TheLimitsOfTheDeviceApply)
{
    GraphSpec spec = computeSpec();
    spec.passes.front().localSize = {512, 1, 1};
    spec.passes.front().invocations = {512 * 1000, 1, 1};
    EXPECT_EQ(refusal(spec, GraphCaps{}), "");
    GraphCaps small;
    small.localSize = 256;
    EXPECT_NE(refusal(spec, small).find("a group has at most 256"), std::string::npos) << refusal(spec, small);
    small = GraphCaps{};
    small.localSizeAxes = {128, 128, 64};
    EXPECT_NE(refusal(spec, small).find("the x of its local size is 1 to 128"), std::string::npos);
    small = GraphCaps{};
    small.groups = 999;
    EXPECT_NE(refusal(spec, small).find("needs 1000 groups on x, and a dispatch has at most 999"), std::string::npos);
}

TEST(GraphCompute, WithComputeOffAGraphHasNoComputePassAndNoBufferThatClears)
{
    GraphCaps off;
    off.compute = false;
    GraphSpec spec = computeSpec();
    EXPECT_NE(refusal(spec, off).find("Buffer hits clears each frame with a compute dispatch, and compute is off"),
              std::string::npos)
        << refusal(spec, off);
    spec.buffers[QStringLiteral("hits")].clearEachFrame = false;
    EXPECT_NE(refusal(spec, off).find("Pass move is a compute pass, and compute passes are off"), std::string::npos)
        << refusal(spec, off);
    // The same graph with fragment passes only runs.
    EXPECT_EQ(refusal(bufferSpec(), off), "");
}

TEST(GraphGlsl, AComputePassDeclaresWritableBlocksAndEveryStageThePassBlock)
{
    QString error;
    const auto stage = GraphProgram::stage(computeSpec(), 0, &error);
    ASSERT_TRUE(stage) << error.toStdString();
    const QByteArray& preamble = stage->preamble;
    const QByteArray& block = PassBlock;
    EXPECT_TRUE(preamble.contains(block)) << preamble.toStdString();
    EXPECT_TRUE(preamble.contains("layout(std430, binding = 23) buffer GraphBuffer_hits {\nuint count;\n} hits;\n"))
        << preamble.toStdString();
    EXPECT_TRUE(
        preamble.contains("layout(std430, binding = 24) buffer GraphBuffer_sparks {\nvec4 spark[];\n} sparks;\n"))
        << preamble.toStdString();
    // A read and a write take the bindings in the order of their names, and
    // only the write has no readonly.
    GraphSpec spec = computeSpec();
    spec.passes.front().writes = {QStringLiteral("sparks")};
    spec.passes.front().reads = {QStringLiteral("hits")};
    const auto mixed = GraphProgram::stage(spec, 0, &error);
    ASSERT_TRUE(mixed) << error.toStdString();
    EXPECT_TRUE(mixed->preamble.contains("binding = 23) readonly buffer GraphBuffer_hits"))
        << mixed->preamble.toStdString();
    EXPECT_TRUE(mixed->preamble.contains("binding = 24) buffer GraphBuffer_sparks")) << mixed->preamble.toStdString();
    // A fragment pass has the block too.
    const auto fragment = GraphProgram::stage(computeSpec(), 1, &error);
    ASSERT_TRUE(fragment) << error.toStdString();
    EXPECT_TRUE(fragment->preamble.contains(block)) << fragment->preamble.toStdString();
    EXPECT_TRUE(fragment->preamble.contains("binding = 24) readonly buffer GraphBuffer_sparks"));
}

TEST(GraphGlsl, AComputePassDefinesPComputeAndNoMain)
{
    GraphSpec spec = computeSpec();
    spec.passes.front().code = "// void pCompute(uvec3 id) {}\nvoid other(uvec3 id){}";
    QString error;
    EXPECT_FALSE(GraphProgram::stage(spec, 0, &error));
    EXPECT_EQ(error, QStringLiteral("A compute pass defines void pCompute(uvec3 id)"));
    spec.passes.front().code = "void pCompute(uvec3 id){}\nvoid main(){}";
    EXPECT_FALSE(GraphProgram::stage(spec, 0, &error));
    EXPECT_EQ(error, QStringLiteral("A graph pass cannot define main()"));
    // In an include it counts.
    spec.includes[QStringLiteral("step")] = "void pCompute(uvec3 id){}";
    spec.passes.front().code = "#include \"step\"";
    EXPECT_TRUE(GraphProgram::stage(spec, 0, &error)) << error.toStdString();
}

TEST(GraphCompile, AComputeStageBakesWithItsGroupSizeAndItsBoundsCheck)
{
    GraphSpec spec = computeSpec();
    spec.passes.front().localSize = {8, 4, 2};
    spec.passes.front().invocations = {10, 10, 3};
    QString error;
    const auto program = ShaderProgram::compileGraph(spec, 12, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const GraphProgram* graph = program->graph();
    ASSERT_TRUE(graph);
    EXPECT_TRUE(graph->hasCompute());
    const GraphProgram::Pass& move = graph->passes().front();
    EXPECT_TRUE(move.compute);
    EXPECT_EQ(move.output, -1);
    EXPECT_EQ(move.groups, (std::array<std::uint32_t, 3>{2, 3, 2}));
    EXPECT_EQ(move.buffers, (std::vector<int>{0, 1})); // hits, sparks
    EXPECT_EQ(move.writes, 3u);
    ASSERT_TRUE(move.program);
    EXPECT_TRUE(move.program->computeStage());
    EXPECT_TRUE(move.program->graphStage());
    EXPECT_EQ(move.program->storageBuffers(), 2);
    EXPECT_EQ(move.program->storageWrites(), 3u);
    const QShader& shader = move.program->shader();
    EXPECT_EQ(shader.stage(), QShader::ComputeStage);
    const QShaderDescription description = shader.description();
    EXPECT_EQ(description.computeShaderLocalSize(), (std::array<uint, 3>{8, 4, 2}));
    std::vector<int> storage;
    for (const auto& block : description.storageBlocks())
        if (block.binding >= 23)
            storage.push_back(block.binding);
    std::sort(storage.begin(), storage.end());
    EXPECT_EQ(storage, (std::vector<int>{23, 24}));
    // pCompute reads no uniform: the generated main() reads uInvocations
    // for its bounds check.
    const auto blocks = description.uniformBlocks();
    EXPECT_TRUE(std::any_of(blocks.begin(), blocks.end(), [](const QShaderDescription::UniformBlock& block) {
        return block.binding == 27 && block.blockName == "GraphPass";
    }));
    // The last pass reads the two buffers.
    EXPECT_FALSE(program->computeStage());
    EXPECT_EQ(program->storageBuffers(), 2);
    EXPECT_EQ(program->storageWrites(), 0u);
}

TEST(GraphCompile, AComputePassThatKeepsStateAnimatesTheGraph)
{
    // sparks keeps its contents from step to step.
    QString error;
    auto program = ShaderProgram::compileGraph(computeSpec(), 13, &error);
    ASSERT_TRUE(program) << error.toStdString();
    EXPECT_TRUE(program->animated());
    // A pass that writes only a buffer that clears each frame keeps no state.
    GraphSpec spec = computeSpec();
    spec.passes.front().code = "void pCompute(uvec3 id){atomicAdd(hits.count, 1u);}";
    spec.passes.front().writes = {QStringLiteral("hits")};
    spec.passes.front().reads = {QStringLiteral("sparks")};
    program = ShaderProgram::compileGraph(spec, 13, &error);
    ASSERT_TRUE(program) << error.toStdString();
    EXPECT_FALSE(program->animated());
}

TEST(GraphCompile, AComputeStageReadsAudioSignalsTimeAndInputs)
{
    GraphSpec spec = computeSpec();
    GraphPass& move = spec.passes.front();
    move.code =
        "#include <terminal_audio.glsl>\n"
        "void pCompute(uvec3 id){\n"
        "    sparks.spark[id.x] = vec4(audioBar(int(id.x)) + getBass(), signalValue(0), signalAge(1),\n"
        "                              texture(in_text, vec2(0.5)).r + iTime + iResolution.x\n"
        "                              + uTerminalRect.z + u_speed + float(uGraphFrame.x));\n"
        "}\n";
    move.inputs[QStringLiteral("text")] = GraphInput{};
    GraphUniform speed;
    speed.value[0] = 2.0f;
    spec.uniforms[QStringLiteral("speed")] = speed;
    QString error;
    const auto program = ShaderProgram::compileGraph(spec, 14, &error);
    ASSERT_TRUE(program) << error.toStdString();
    // The window captures audio and renders while signals change for the graph.
    EXPECT_TRUE(program->requiresAudio());
    EXPECT_TRUE(program->eventAges() & SignalAge);
    EXPECT_TRUE(program->animated());
    const QShaderDescription description = program->graph()->passes().front().program->shader().description();
    std::vector<int> samplers;
    for (const auto& sampler : description.combinedImageSamplers())
        samplers.push_back(sampler.binding);
    // iChannel0 and uAudioSpectrum.
    for (const int binding : {2, 10})
        EXPECT_NE(std::find(samplers.begin(), samplers.end(), binding), samplers.end()) << binding;
}

namespace {

/// A mesh pass "draw" with 4 samples into "scene": its vertex stage takes
/// the corners of its two triangles from the buffer "points". The last pass
/// shows the scene.
GraphSpec meshSpec()
{
    GraphSpec spec;
    spec.id = QStringLiteral("mesh");
    spec.buffers[QStringLiteral("points")] = bufferOf(96, "vec4 point[];");
    GraphTarget scene;
    scene.samples = 4;
    spec.targets[QStringLiteral("scene")] = scene;
    GraphPass draw = passOf("draw", "scene");
    draw.kind = GraphPass::Kind::Mesh;
    draw.vertex = "vec4 pMesh(){return points.point[gl_VertexIndex];}";
    draw.vertexCount = 6;
    draw.reads = {QStringLiteral("points")};
    GraphPass show = passOf("show", "out", "vec4 pTerminal(vec2 uv){return texture(in_scene, uv);}");
    show.inputs[QStringLiteral("scene")] = targetInput("scene");
    spec.passes = {draw, show};
    return spec;
}

/// @p count imported vertices of a mesh, all at the origin.
std::vector<ShaderMeshVertex> verticesOf(int count)
{
    return std::vector<ShaderMeshVertex>(std::size_t(count), ShaderMeshVertex{{0, 0, 0}, {0, 0, 1}, {0, 0}});
}

} // namespace

TEST(GraphMesh, AMeshSpecIsValid)
{
    EXPECT_EQ(refusal(meshSpec()), "");
    // With imported vertices, the vertex count is 0 or their count.
    GraphSpec spec = meshSpec();
    spec.passes.front().vertices = verticesOf(9);
    spec.passes.front().vertexCount = 0;
    EXPECT_EQ(refusal(spec), "");
    spec.passes.front().vertexCount = 9;
    EXPECT_EQ(refusal(spec), "");
}

TEST(GraphMesh, AMeshPassComesBeforeTheLastPassAndHasAVertexStage)
{
    GraphSpec spec = meshSpec();
    spec.passes.back().kind = GraphPass::Kind::Mesh;
    spec.passes.back().vertex = "vec4 pMesh(){return vec4(0);}";
    spec.passes.back().vertexCount = 3;
    EXPECT_REFUSED(spec, "The last pass, show, writes \"out\": it is a fragment pass");
    spec = meshSpec();
    spec.passes.front().vertex = "  \n";
    EXPECT_REFUSED(spec, "Pass draw is a mesh pass with no vertex stage");
    spec = meshSpec();
    spec.passes.front().vertex = QByteArray(GraphLimits::StageBytes + 1, ' ');
    EXPECT_REFUSED(spec, "Pass draw: each stage is at most 64 KiB");
}

TEST(GraphMesh, TheCountsOfAMeshHaveTheLimitsOfMeshPassesInPacks)
{
    const auto withCounts = [](int vertexCount, int instances) {
        GraphSpec spec = meshSpec();
        spec.passes.front().vertexCount = vertexCount;
        spec.passes.front().instances = instances;
        return spec;
    };
    for (const int count : {0, 4, GraphLimits::MeshVertices + 3})
        EXPECT_REFUSED(withCounts(count, 1), "a mesh has 3 to 3,145,728 vertices, a multiple of 3") << count;
    EXPECT_EQ(refusal(withCounts(GraphLimits::MeshVertices, 4)), "");
    for (const int instances : {0, GraphLimits::MeshInstances + 1})
        EXPECT_REFUSED(withCounts(3, instances), "a mesh has 1 to 4096 instances") << instances;
    EXPECT_EQ(refusal(withCounts(3, GraphLimits::MeshInstances)), "");
    EXPECT_REFUSED(withCounts(GraphLimits::MeshVertices, 5), "a mesh pass draws at most 12,582,912");
    // Imported vertices: their count is the vertex count, and each is finite.
    GraphSpec spec = meshSpec();
    spec.passes.front().vertices = verticesOf(9);
    EXPECT_REFUSED(spec, "Pass draw: its vertex count is 6, and it imports 9 vertices");
    spec.passes.front().vertexCount = 0;
    spec.passes.front().vertices[4].uv[1] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_REFUSED(spec, "Pass draw: an imported vertex is not a finite number");
    spec.passes.front().vertices = verticesOf(8);
    EXPECT_REFUSED(spec, "a mesh has 3 to 3,145,728 vertices, a multiple of 3");
}

TEST(GraphMesh, ObjectsAreRangesOfImportedVerticesInOneInstance)
{
    GraphSpec spec = meshSpec();
    GraphPass& draw = spec.passes.front();
    draw.vertexCount = 0;
    draw.vertices = verticesOf(9);
    ShaderSceneObject root;
    root.vertexCount = 6;
    ShaderSceneObject child;
    child.parent = 0;
    child.firstVertex = 6;
    child.vertexCount = 3;
    child.rotate[1].slot = 2;
    draw.objects = {root, child};
    EXPECT_EQ(refusal(spec), "");
    const std::string rule = "objects need imported vertices, one instance and at most 64 objects";
    GraphSpec many = spec;
    many.passes.front().instances = 2;
    EXPECT_REFUSED(many, rule);
    many = spec;
    many.passes.front().objects.resize(MaxSceneObjects + 1);
    EXPECT_REFUSED(many, rule);
    many = spec;
    many.passes.front().vertices.clear();
    many.passes.front().vertexCount = 9;
    EXPECT_REFUSED(many, rule);
    const std::string object = "Pass draw, object 1: its parent comes before it";
    for (const auto& change :
         std::vector<std::function<void(ShaderSceneObject&)>>{[](ShaderSceneObject& o) {
                                                                  o.parent = 1;
                                                              },
                                                              [](ShaderSceneObject& o) {
                                                                  o.firstVertex = 7;
                                                              },
                                                              [](ShaderSceneObject& o) {
                                                                  o.vertexCount = 2;
                                                              },
                                                              [](ShaderSceneObject& o) {
                                                                  o.rotate[1].slot = GraphLimits::NumberUniforms;
                                                              },
                                                              [](ShaderSceneObject& o) {
                                                                  o.scale[0].value =
                                                                      std::numeric_limits<float>::infinity();
                                                              }}) {
        GraphSpec changed = spec;
        change(changed.passes.front().objects[1]);
        EXPECT_REFUSED(changed, object);
    }
}

TEST(GraphMesh, OnlyAMeshPassHasAMeshOrWritesATargetWithSamples)
{
    GraphSpec spec = meshSpec();
    spec.passes.front().kind = GraphPass::Kind::Fragment;
    EXPECT_REFUSED(spec, "Pass draw has a mesh, and only a mesh pass does");
    spec.passes.front().vertex.clear();
    spec.passes.front().vertexCount = 0;
    EXPECT_REFUSED(spec, "Target scene has 4 samples, and only a mesh pass writes such a target");
    spec.targets[QStringLiteral("scene")].samples = 1;
    EXPECT_EQ(refusal(spec), "");
    for (const int samples : {0, 3, 16}) {
        spec = meshSpec();
        spec.targets[QStringLiteral("scene")].samples = samples;
        EXPECT_REFUSED(spec, "Target scene: its samples are 1, 2, 4 or 8") << samples;
    }
    // The output and the auxiliary output are attachments of one render
    // target: the same samples.
    spec = meshSpec();
    GraphTarget depth;
    depth.format = GraphFormat::R32f;
    spec.targets[QStringLiteral("depth")] = depth;
    spec.passes.front().auxOutput = QStringLiteral("depth");
    EXPECT_REFUSED(spec, "Pass draw: its output and its auxiliary output have different samples");
    spec.targets[QStringLiteral("depth")].samples = 4;
    EXPECT_EQ(refusal(spec), "");
}

TEST(GraphGlsl, AMeshPassDefinesPMeshAndReadsBuffersInItsVertexStage)
{
    QString error;
    const auto stage = GraphProgram::stage(meshSpec(), 0, &error);
    ASSERT_TRUE(stage) << error.toStdString();
    EXPECT_EQ(stage->vertexCode, meshSpec().passes.front().vertex);
    // The preamble goes in each stage of the pass: the vertex stage reads the
    // buffer too.
    EXPECT_TRUE(
        stage->preamble.contains("layout(std430, binding = 23) readonly buffer GraphBuffer_points {\nvec4 point[];\n}"))
        << stage->preamble.toStdString();
    GraphSpec spec = meshSpec();
    spec.passes.front().vertex = "// vec4 pMesh() {}\nvec4 other(){return vec4(0);}";
    EXPECT_FALSE(GraphProgram::stage(spec, 0, &error));
    EXPECT_EQ(error, QStringLiteral("A mesh pass defines vec4 pMesh() in its vertex stage"));
    spec.passes.front().vertex = "vec4 pMesh(){return vec4(0);}\nvoid main(){}";
    EXPECT_FALSE(GraphProgram::stage(spec, 0, &error));
    EXPECT_EQ(error, QStringLiteral("A graph pass cannot define main()"));
    // An include of the spec counts.
    spec.includes[QStringLiteral("corner")] = "vec4 pMesh(){return vec4(0);}";
    spec.passes.front().vertex = "#include \"corner\"";
    EXPECT_TRUE(GraphProgram::stage(spec, 0, &error)) << error.toStdString();
}

TEST(GraphCompile, AMeshPassBakesAsAMeshPassOfAPackWithTheSamplesOfItsTarget)
{
    QString error;
    const auto program = ShaderProgram::compileGraph(meshSpec(), 15, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const GraphProgram::Pass& draw = program->graph()->passes().front();
    ASSERT_TRUE(draw.program);
    EXPECT_TRUE(draw.program->meshPass());
    EXPECT_EQ(draw.program->geometry().samples, 4);
    EXPECT_EQ(draw.program->geometry().instances, 1);
    EXPECT_EQ(draw.program->vertexCount(), 6);
    EXPECT_EQ(draw.program->storageBuffers(), 1);
    EXPECT_EQ(draw.buffers, std::vector<int>{0});
    // The vertex stage reads the buffer at binding 23.
    const QShader& vertex = draw.program->vertexShader();
    ASSERT_TRUE(vertex.isValid());
    EXPECT_EQ(vertex.stage(), QShader::VertexStage);
    const auto blocks = vertex.description().storageBlocks();
    EXPECT_TRUE(std::any_of(blocks.begin(), blocks.end(), [](const QShaderDescription::StorageBlock& block) {
        return block.binding == 23 && block.instanceName == "points";
    }));
    // Imported vertices go with the program, and a window background keeps
    // its flag on the program of the chain.
    GraphSpec spec = meshSpec();
    spec.windowBackground = true;
    spec.passes.front().vertexCount = 0;
    spec.passes.front().vertices = verticesOf(3);
    spec.passes.front().vertex = "vec4 pMesh(){return vec4(meshPosition, 1) + points.point[0];}";
    const auto imported = ShaderProgram::compileGraph(spec, 16, &error);
    ASSERT_TRUE(imported) << error.toStdString();
    EXPECT_TRUE(imported->windowBackground());
    EXPECT_FALSE(program->windowBackground());
    EXPECT_EQ(imported->graph()->passes().front().program->geometry().vertices.size(), 3u);
    // An error in the vertex stage names the pass.
    spec.passes.front().vertex = "vec4 pMesh(){return missing;}";
    EXPECT_FALSE(ShaderProgram::compileGraph(spec, 17, &error));
    EXPECT_TRUE(error.startsWith(QStringLiteral("Pass draw: "))) << error.toStdString();
}

TEST(GraphMemory, AMeshPassCountsItsDepthItsSamplesAndItsVertices)
{
    GraphSpec spec = meshSpec();
    spec.passes.front().vertexCount = 0;
    spec.passes.front().vertices = verticesOf(6);
    spec.passes.front().vertex = "vec4 pMesh(){return vec4(meshPosition, 1);}";
    spec.passes.front().reads.clear();
    QString error;
    auto program = ShaderProgram::compileGraph(spec, 18, &error);
    ASSERT_TRUE(program) << error.toStdString();
    // The scene: RGBA16F, 8 bytes a texel. The mesh: 4 samples of 8 bytes of
    // depth and 8 of multisampled color, and its vertices.
    const std::uint64_t pixels = 100 * 50;
    const std::uint64_t buffer = 96 * 3;
    EXPECT_EQ(program->graph()->memory(QSize(100, 50)),
              pixels * 8 + pixels * 4 * (8 + 8) + 6 * sizeof(ShaderMeshVertex) + buffer);
    // With one sample the mesh has only its depth.
    spec.targets[QStringLiteral("scene")].samples = 1;
    program = ShaderProgram::compileGraph(spec, 18, &error);
    ASSERT_TRUE(program) << error.toStdString();
    EXPECT_EQ(program->graph()->memory(QSize(100, 50)),
              pixels * 8 + pixels * 8 + 6 * sizeof(ShaderMeshVertex) + buffer);
}

namespace {

/// The parts of a pack that are not its passes: an id and a value.
ShaderProgramSource packSource()
{
    ShaderProgramSource source;
    source.id = QStringLiteral("pack");
    return source;
}

/// The graph key of a pack with @p count fragment passes before the last:
/// pass i writes "buffer<i>" and reads the last frame of each buffer, and the
/// last pass, "final", reads them at this frame.
GraphSpec packSpec(std::size_t count)
{
    GraphSpec spec;
    for (std::size_t i = 0; i < count; ++i) {
        const QString name = QStringLiteral("buffer%1").arg(i);
        GraphTarget target;
        target.scale = 0.5f;
        spec.targets[name] = target;
        GraphPass pass = passOf("", "", "vec4 pTerminal(vec2 uv){return vec4(0.5);}");
        pass.name = pass.output = name;
        for (std::size_t j = 0; j < count; ++j)
            pass.inputs[QStringLiteral("buffer%1").arg(j)] =
                GraphInput{GraphInput::Kind::Target, QStringLiteral("buffer%1").arg(j), j >= i};
        spec.passes.push_back(pass);
    }
    GraphPass final = passOf(
        "final", "out", "#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0, uv);}");
    for (std::size_t j = 0; j < count; ++j)
        final.inputs[QStringLiteral("buffer%1").arg(j)] = targetInput(qPrintable(QStringLiteral("buffer%1").arg(j)));
    spec.passes.push_back(final);
    return spec;
}

} // namespace

// A pack with no graph key is one fragment pass, its own shader, which
// writes "out" with its quad vertex.
TEST(GraphPack, APackWithNoGraphIsItsOwnShader)
{
    ShaderProgramSource source = packSource();
    source.code = "vec4 pTerminal(vec2 uv){return vec4(uv, 0.0, 1.0);}";
    source.vertexCode = "vec4 pVertex(vec2 uv){return vec4(uv * 2.0 - 1.0, 0.0, 1.0);}";
    QString error;
    const auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    ASSERT_TRUE(program->graph());
    EXPECT_TRUE(program->graph()->pack());
    ASSERT_EQ(program->graph()->passes().size(), 1u);
    EXPECT_EQ(program->graph()->passes()[0].name, QStringLiteral("final"));
    EXPECT_TRUE(program->vertexShader().isValid());
    EXPECT_FALSE(program->windowBackground());
}

// The graph key gives the passes. The source gives the rest, and its own
// code is not read: the last pass of the graph is the pack's shader.
TEST(GraphPack, APackCompilesAsAGraphWithItsSettingsOnTheLastPass)
{
    ShaderProgramSource source = packSource();
    source.code = "this is not GLSL";
    source.highDynamicRange = true;
    source.settleSeconds = 2.5f;
    source.params[3] = 0.25f;
    GraphSpec spec = packSpec(2);
    spec.windowBackground = true;
    QString error;
    const auto program = ShaderProgram::compile(source, spec, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const GraphProgram* graph = program->graph();
    ASSERT_TRUE(graph);
    EXPECT_TRUE(graph->pack());
    EXPECT_TRUE(program->requiresHdr());
    EXPECT_TRUE(program->windowBackground());
    EXPECT_EQ(program->params()[3], 0.25f);
    // A pass of a pack has no GraphPass block: its main() is the pack's own.
    EXPECT_FALSE(program->graphStage());
    ASSERT_EQ(graph->passes().size(), 3u);
    for (std::size_t i = 0; i < 2; ++i) {
        ASSERT_TRUE(graph->passes()[i].program);
        EXPECT_FALSE(graph->passes()[i].program->graphStage());
        EXPECT_EQ(graph->passes()[i].program->params()[3], 0.25f);
    }
    EXPECT_EQ(graph->passes()[1].channels[0].source, GraphProgram::Channel::Source::Current);
    EXPECT_EQ(graph->passes()[1].channels[1].source, GraphProgram::Channel::Source::Previous);
    // The limits of a graph apply: a scale is 0.125 to 1.
    spec.targets.begin()->second.scale = 2.0f;
    EXPECT_FALSE(ShaderProgram::compile(source, spec, &error));
    EXPECT_NE(error.indexOf(QStringLiteral("scale")), -1) << error.toStdString();
    // A mesh or a depth output belongs to an earlier pass, not to the source.
    source.depthOutput = true;
    EXPECT_FALSE(ShaderProgram::compile(source, packSpec(1), &error));
}

// A pack graph can have compute passes and storage buffers, as a script
// graph can. Its buffers start as zeros, and only its passes write them.
TEST(GraphPack, APackGraphCanHaveComputePassesAndStorageBuffers)
{
    GraphSpec spec;
    GraphBuffer data;
    data.bytes = 64;
    data.layout = "uint values[];";
    spec.buffers[QStringLiteral("data")] = data;
    GraphPass count = passOf("count", "", "void pCompute(uvec3 id){ atomicAdd(data.values[id.x], 1u); }");
    count.kind = GraphPass::Kind::Compute;
    count.invocations = {16, 1, 1};
    count.localSize = {16, 1, 1};
    count.writes = {QStringLiteral("data")};
    GraphPass show = passOf("final", "out", "vec4 pTerminal(vec2 uv){return vec4(float(data.values[0]) / 255.0);}");
    show.reads = {QStringLiteral("data")};
    spec.passes = {count, show};
    QString error;
    const auto program = ShaderProgram::compile(packSource(), spec, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const GraphProgram* graph = program->graph();
    ASSERT_TRUE(graph);
    EXPECT_TRUE(graph->pack());
    ASSERT_EQ(graph->passes().size(), 2u);
    EXPECT_TRUE(graph->passes()[0].compute);
    // The compute pass has the GraphPass block, which its main() reads.
    ASSERT_TRUE(graph->passes()[0].program);
    EXPECT_TRUE(graph->passes()[0].program->graphStage());
    EXPECT_EQ(graph->passes()[1].buffers, std::vector<int>{0});
    EXPECT_EQ(graph->buffers().size(), 1u);
}

// The rules of packs stay for packs: a script graph still refuses the last
// frame of a target with no feedback, and a uDepthBuffer input.
TEST(GraphPack, PackRulesDoNotApplyToScriptGraphs)
{
    GraphSpec spec = packSpec(1);
    spec.pack = true;
    EXPECT_EQ(refusal(spec), "");
    spec.pack = false;
    EXPECT_REFUSED(spec, "feedback");
    spec = feedbackSpec();
    spec.passes.back().depth = targetInput("trail");
    EXPECT_REFUSED(spec, "uDepthBuffer");
    // A pack graph compiles only with its pack.
    spec = packSpec(1);
    spec.pack = true;
    QString error;
    EXPECT_FALSE(ShaderProgram::compileGraph(spec, 1, &error));
    EXPECT_FALSE(error.isEmpty());
}
