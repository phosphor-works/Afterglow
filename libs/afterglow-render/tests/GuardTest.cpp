// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

// The guard pass of script graph stages: loop counters and index clamps in
// SPIR-V (render graph RFC, 9.4 and 9.5). These tests need no GPU: the baker
// makes SPIR-V on the CPU. spirv-val checks the guarded modules where the
// machine has it.

#include "SpirvGuard.h"

#include <AfterglowRender/GraphProgram.h>
#include <AfterglowRender/ShaderProgram.h>

#include <rhi/qshaderbaker.h>

#include <QFile>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <cstring>
#include <map>
#include <set>
#include <vector>

using namespace AfterglowRender;

namespace {

using Words = std::vector<std::uint32_t>;

enum : std::uint32_t {
    OpConstant = 43,
    OpVariable = 59,
    OpStore = 62,
    OpAccessChain = 65,
    OpInBoundsAccessChain = 66,
    OpArrayLength = 68,
    OpSelect = 169,
    OpULessThan = 176,
    OpPhi = 245,
    OpLoopMerge = 246,
    OpLabel = 248,
    OpBranchConditional = 250,
    StorageClassPrivate = 6,
};

std::vector<Words> instructions(const QByteArray& spirv)
{
    Words words(std::size_t(spirv.size()) / 4);
    std::memcpy(words.data(), spirv.constData(), words.size() * 4);
    std::vector<Words> result;
    for (std::size_t at = 5; at < words.size() && (words[at] >> 16) > 0;) {
        const std::size_t count = words[at] >> 16;
        result.emplace_back(words.begin() + std::ptrdiff_t(at), words.begin() + std::ptrdiff_t(at + count));
        at += count;
    }
    return result;
}

std::uint32_t opOf(const Words& inst)
{
    return inst[0] & 0xffffu;
}

/// What a module has of the guard.
struct Shape
{
    int loops = 0; ///< OpLoopMerge
    int guarded = 0; ///< loop headers that count in a Private variable and can exit to their merge block
    int indices = 0; ///< access chain indices that are not constants
    int unclamped = 0; ///< of those, the ones that no OpSelect made
    int lengths = 0; ///< OpArrayLength
    std::set<std::uint32_t> constants; ///< the values of 32-bit constants
};

Shape shapeOf(const QByteArray& spirv)
{
    Shape shape;
    const std::vector<Words> insts = instructions(spirv);
    std::set<std::uint32_t> privates, constants, selects;
    for (const Words& inst : insts) {
        const std::uint32_t op = opOf(inst);
        if (op == OpVariable && inst[3] == StorageClassPrivate)
            privates.insert(inst[2]);
        if (op == OpConstant) {
            constants.insert(inst[2]);
            if (inst.size() == 4)
                shape.constants.insert(inst[3]);
        }
        if (op == OpSelect)
            selects.insert(inst[2]);
        if (op == OpArrayLength)
            ++shape.lengths;
    }
    bool counts = false;
    for (std::size_t i = 0; i < insts.size(); ++i) {
        const Words& inst = insts[i];
        const std::uint32_t op = opOf(inst);
        if (op == OpLabel)
            counts = false;
        if (op == OpStore && privates.contains(inst[1]))
            counts = true;
        if (op == OpAccessChain || op == OpInBoundsAccessChain) {
            for (std::size_t j = 4; j < inst.size(); ++j) {
                if (constants.contains(inst[j]))
                    continue;
                ++shape.indices;
                if (!selects.contains(inst[j]))
                    ++shape.unclamped;
            }
        }
        if (op == OpLoopMerge) {
            ++shape.loops;
            const Words& branch = insts.at(i + 1);
            if (counts && opOf(branch) == OpBranchConditional && (branch[2] == inst[1] || branch[3] == inst[1]))
                ++shape.guarded;
        }
    }
    return shape;
}

QByteArray bake(const QByteArray& glsl, QShader::Stage stage)
{
    QShaderBaker baker;
    baker.setGeneratedShaders({{QShader::SpirvShader, QShaderVersion(100)}});
    baker.setGeneratedShaderVariants({QShader::StandardShader});
    baker.setSourceString(glsl, stage, QStringLiteral("corpus"));
    const QShader shader = baker.bake();
    EXPECT_TRUE(shader.isValid()) << baker.errorMessage().toStdString();
    return shader.shader({QShader::SpirvShader, QShaderVersion(100)}).shader();
}

QByteArray spirvOf(const QShader& shader)
{
    return shader.shader({QShader::SpirvShader, QShaderVersion(100)}).shader();
}

/// spirv-val's message for @p spirv, empty when it accepts it or when the
/// machine has no spirv-val.
std::string validation(const QByteArray& spirv)
{
    const QString tool = QStandardPaths::findExecutable(QStringLiteral("spirv-val"));
    if (tool.isEmpty())
        return {};
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("stage.spv"));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(spirv) != spirv.size())
        return "cannot write " + path.toStdString();
    file.close();
    QProcess process;
    process.start(tool, {QStringLiteral("--target-env"), QStringLiteral("vulkan1.0"), path});
    if (!process.waitForFinished(30000))
        return "spirv-val did not finish";
    if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0)
        return {};
    return (process.readAllStandardOutput() + process.readAllStandardError()).toStdString();
}

QByteArray guarded(const QByteArray& spirv, std::uint32_t limit = 65536, SpirvGuardStats* stats = nullptr)
{
    QString error;
    const auto result = guardSpirv(spirv, limit, &error, stats);
    EXPECT_TRUE(result) << error.toStdString();
    return result.value_or(QByteArray());
}

// Loops of each form, nested loops with break and continue, a loop in a
// function, and indices into a runtime array, fixed arrays, vectors, a
// matrix and shared memory, negative ones too.
const QByteArray Corpus = R"(#version 450
layout(local_size_x = 8) in;
layout(std430, binding = 0) buffer Data { uint head[4]; uvec4 vectors[2]; mat4 m; uint values[]; } data;
shared uint scratch[16];
uint sum(uint n)
{
    uint s = 0u;
    for (uint i = 0u; i < n; ++i)
        s += data.values[i];
    return s;
}
void main()
{
    uint id = gl_GlobalInvocationID.x;
    uint n = 0u;
    for (int i = 0; i < 10; ++i)
        n += data.values[i];
    while (n < 100u)
        n += data.head[n & 7u];
    do {
        n -= 1u;
    } while (n > 50u);
    for (uint i = 0u; i < 4u; ++i)
        for (uint j = 0u; j < 4u; ++j) {
            if (j == i)
                continue;
            if (n > 1000u)
                break;
            n += data.vectors[i & 1u][j];
            scratch[i * 4u + j] = n;
        }
    while (true) {
        n += 1u;
        if (n == 0u)
            break;
    }
    int k = int(n) - 1000;
    data.values[k] = sum(n) + uint(data.m[k][int(id)]) + scratch[id];
    atomicAdd(data.values[id + 3u], 1u);
}
)";

constexpr int CorpusLoops = 7;

/// The words of one instruction.
Words inst(std::uint32_t op, Words operands)
{
    operands.insert(operands.begin(), std::uint32_t(operands.size() + 1) << 16 | op);
    return operands;
}

} // namespace

TEST(SpirvGuard, EachLoopOfTheCorpusHasTheCounterAndAnExit)
{
    const QByteArray plain = bake(Corpus, QShader::ComputeStage);
    const Shape before = shapeOf(plain);
    EXPECT_EQ(before.loops, CorpusLoops);
    // Without the guard, while (true) and the do loop have no exit at their
    // header.
    EXPECT_LT(before.guarded, CorpusLoops);
    SpirvGuardStats stats;
    const QByteArray spirv = guarded(plain, 65536, &stats);
    const Shape after = shapeOf(spirv);
    EXPECT_EQ(stats.loops, CorpusLoops);
    EXPECT_EQ(after.loops, CorpusLoops);
    EXPECT_EQ(after.guarded, CorpusLoops);
    EXPECT_TRUE(after.constants.contains(65536u));
    EXPECT_EQ(validation(spirv), "");
}

TEST(SpirvGuard, EachIndexIntoAnArrayAVectorOrAMatrixIsClamped)
{
    const QByteArray plain = bake(Corpus, QShader::ComputeStage);
    EXPECT_GT(shapeOf(plain).unclamped, 0);
    SpirvGuardStats stats;
    const QByteArray spirv = guarded(plain, 65536, &stats);
    const Shape after = shapeOf(spirv);
    EXPECT_GT(after.indices, 0);
    EXPECT_EQ(after.unclamped, 0);
    EXPECT_EQ(stats.clamps, after.indices);
    // The runtime array takes its length from the buffer.
    EXPECT_GT(after.lengths, 0);
    EXPECT_EQ(validation(spirv), "");
}

TEST(SpirvGuard, AConstantIndexStaysInsideAFixedArrayAndIsClampedInARuntimeArray)
{
    SpirvGuardStats fixed;
    guarded(bake("#version 450\nlayout(local_size_x = 1) in;\n"
                 "layout(std430, binding = 0) buffer Data { uint head[4]; uint values[]; } data;\n"
                 "void main() { data.head[2] = 1u; }\n",
                 QShader::ComputeStage),
            65536, &fixed);
    EXPECT_EQ(fixed.clamps, 0);
    EXPECT_EQ(fixed.loops, 0);
    SpirvGuardStats runtime;
    const QByteArray spirv = guarded(bake("#version 450\nlayout(local_size_x = 1) in;\n"
                                          "layout(std430, binding = 0) buffer Data { uint head[4]; uint values[]; } "
                                          "data;\n"
                                          "void main() { data.values[2] = 1u; }\n",
                                          QShader::ComputeStage),
                                     65536, &runtime);
    EXPECT_EQ(runtime.clamps, 1);
    EXPECT_EQ(validation(spirv), "");
}

TEST(SpirvGuard, FragmentAndVertexStagesAreGuarded)
{
    const QByteArray fragment =
        guarded(bake("#version 450\n"
                     "layout(std430, binding = 0) readonly buffer Data { vec4 v[]; } data;\n"
                     "layout(location = 0) out vec4 color;\n"
                     "void main() {\n"
                     "    vec4 c = vec4(0);\n"
                     "    for (int i = 0; ; ++i) { c += data.v[i]; if (c.x > 1.0) break; }\n"
                     "    color = c;\n"
                     "}\n",
                     QShader::FragmentStage));
    EXPECT_EQ(shapeOf(fragment).guarded, 1);
    EXPECT_EQ(shapeOf(fragment).unclamped, 0);
    EXPECT_EQ(validation(fragment), "");
    const QByteArray vertex =
        guarded(bake("#version 450\n"
                     "layout(std430, binding = 0) readonly buffer Data { vec4 v[]; } data;\n"
                     "void main() {\n"
                     "    vec4 p = vec4(0);\n"
                     "    int i = 0;\n"
                     "    while (p.w < 1.0) p += data.v[i++];\n"
                     "    gl_Position = p;\n"
                     "}\n",
                     QShader::VertexStage));
    EXPECT_EQ(shapeOf(vertex).guarded, 1);
    EXPECT_EQ(shapeOf(vertex).unclamped, 0);
    EXPECT_EQ(validation(vertex), "");
}

// A merge block with a phi gets a value for the new exit from the header.
// glslang keeps the values of loops in variables, so the module is written
// here: a loop whose continue block leaves it with 7.
TEST(SpirvGuard, APhiOfAMergeBlockGetsAValueForTheNewExit)
{
    enum : std::uint32_t {
        Main = 1,
        Void,
        Fn,
        Uint,
        Seven,
        Entry,
        Header,
        Merge,
        Continue,
        Value,
        Bool,
        True,
        Bound
    };
    Words words{0x07230203, 0x00010000, 0, Bound, 0};
    for (const Words& i : {
             inst(17, {1}), // OpCapability Shader
             inst(14, {0, 1}), // OpMemoryModel Logical GLSL450
             inst(15, {5, Main, 0x6e69616d, 0}), // OpEntryPoint GLCompute %main "main"
             inst(16, {Main, 17, 1, 1, 1}), // OpExecutionMode LocalSize 1 1 1
             inst(19, {Void}), // OpTypeVoid
             inst(33, {Fn, Void}), // OpTypeFunction
             inst(21, {Uint, 32, 0}), // OpTypeInt 32 0
             inst(20, {Bool}), // OpTypeBool
             inst(41, {Bool, True}), // OpConstantTrue
             inst(OpConstant, {Uint, Seven, 7}), //
             inst(54, {Void, Main, 0, Fn}), // OpFunction
             inst(OpLabel, {Entry}), //
             inst(249, {Header}), // OpBranch
             inst(OpLabel, {Header}), //
             inst(OpLoopMerge, {Merge, Continue, 0}), //
             inst(249, {Continue}), // OpBranch
             inst(OpLabel, {Continue}), //
             inst(OpBranchConditional, {True, Header, Merge}), //
             inst(OpLabel, {Merge}), //
             inst(OpPhi, {Uint, Value, Seven, Continue}), //
             inst(253, {}), // OpReturn
             inst(56, {}), // OpFunctionEnd
         })
        words.insert(words.end(), i.begin(), i.end());
    QByteArray module(qsizetype(words.size() * 4), Qt::Uninitialized);
    std::memcpy(module.data(), words.data(), words.size() * 4);
    EXPECT_EQ(validation(module), "");
    const QByteArray spirv = guarded(module);
    EXPECT_EQ(shapeOf(spirv).guarded, 1);
    bool found = false;
    for (const Words& i : instructions(spirv)) {
        if (opOf(i) != OpPhi)
            continue;
        found = true;
        ASSERT_EQ(i.size(), 7u);
        EXPECT_EQ(i[3], std::uint32_t(Seven));
        EXPECT_EQ(i[4], std::uint32_t(Continue));
        EXPECT_EQ(i[6], std::uint32_t(Header));
    }
    EXPECT_TRUE(found);
    EXPECT_EQ(validation(spirv), "");
}

// A loop with no exit has a merge block that ends in OpUnreachable. The
// guard's exit returns there instead, with an undefined value from a
// function that returns one.
TEST(SpirvGuard, AnExitIntoAnUnreachableMergeBlockReturns)
{
    const QByteArray plain = bake(
        "#version 450\nlayout(local_size_x = 1) in;\n"
        "layout(std430, binding = 0) buffer Data { uint value; } data;\n"
        "uint spin(uint x) { for (;;) { x++; } return x; }\n"
        "void main() { uint n = spin(data.value); for (;;) { for (;;) { n++; } }"
        " data.value = n; }\n",
        QShader::ComputeStage);
    const auto unreachable = [](const QByteArray& spirv) {
        int count = 0;
        for (const Words& i : instructions(spirv))
            count += opOf(i) == 255 ? 1 : 0;
        return count;
    };
    EXPECT_GE(unreachable(plain), 1);
    const QByteArray spirv = guarded(plain);
    EXPECT_EQ(unreachable(spirv), 0);
    EXPECT_EQ(shapeOf(spirv).guarded, 3);
    EXPECT_EQ(validation(spirv), "");
}

TEST(SpirvGuard, AModuleThatIsNotSpirvIsRefused)
{
    QString error;
    EXPECT_FALSE(guardSpirv(QByteArray("not a module at all"), 65536, &error));
    EXPECT_FALSE(error.isEmpty());
    error.clear();
    EXPECT_FALSE(guardSpirv(QByteArray(20, '\0'), 65536, &error));
    EXPECT_FALSE(error.isEmpty());
}

namespace {

/// A script graph with a loop in each stage: the compute pass, the last
/// pass and its quad vertex.
GraphSpec loopingSpec()
{
    GraphSpec spec;
    spec.id = QStringLiteral("loops");
    GraphBuffer buffer;
    buffer.bytes = 64;
    buffer.layout = "uint values[];";
    spec.buffers[QStringLiteral("state")] = buffer;
    GraphPass count;
    count.name = QStringLiteral("count");
    count.kind = GraphPass::Kind::Compute;
    count.invocations = {1, 1, 1};
    count.localSize = {1, 1, 1};
    count.code =
        "void pCompute(uvec3 id){ uint n = 0u; while (true) { n++; if (n == state.values[0]) break; }"
        " state.values[n] = n; }";
    count.writes = {QStringLiteral("state")};
    spec.passes.push_back(count);
    GraphPass show;
    show.name = QStringLiteral("show");
    show.output = QStringLiteral("out");
    show.reads = {QStringLiteral("state")};
    show.code =
        "vec4 pTerminal(vec2 uv){ uint n = 0u; while (true) { if (state.values[n] == 1u) break; n++; }"
        " return vec4(float(n)); }";
    show.quadVertex =
        "vec4 pVertex(vec2 uv){ float s = 0.0; for (;;) { s += 1.0; if (s > uv.x) break; }"
        " return vec4(uv * 2.0 - 1.0, 0.0, 1.0); }";
    spec.passes.push_back(show);
    return spec;
}

} // namespace

TEST(GraphGuard, EveryStageOfAScriptGraphIsGuarded)
{
    QString error;
    const auto program = ShaderProgram::compileGraph(loopingSpec(), 1, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const GraphProgram* graph = program->graph();
    ASSERT_TRUE(graph);
    for (const QShader* shader :
         {&graph->passes().front().program->shader(), &program->shader(), &program->vertexShader()}) {
        ASSERT_TRUE(shader->isValid());
        const QByteArray spirv = spirvOf(*shader);
        const Shape shape = shapeOf(spirv);
        EXPECT_GE(shape.loops, 1);
        EXPECT_EQ(shape.guarded, shape.loops);
        EXPECT_EQ(shape.unclamped, 0);
        EXPECT_EQ(validation(spirv), "");
    }
}

TEST(GraphGuard, APackStageIsNotGuarded)
{
    ShaderProgramSource source;
    source.id = QStringLiteral("pack-loop");
    source.code =
        "vec4 pTerminal(vec2 uv){ float s = 0.0; while (true) { s += 0.25; if (s > uv.x) break; }"
        " return vec4(s); }";
    QString error;
    const auto program = ShaderProgram::compile(source, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const Shape shape = shapeOf(spirvOf(program->shader()));
    EXPECT_EQ(shape.loops, 1);
    EXPECT_EQ(shape.guarded, 0);
}

TEST(GraphGuard, TheCacheKeepsAGuardedStageForEachLoopLimit)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString previous = ShaderProgram::bakeCache();
    ShaderProgram::setBakeCache(dir.path());
    ShaderProgram::setGraphLoopLimit(1000);
    QString error;
    ASSERT_TRUE(ShaderProgram::compileGraph(loopingSpec(), 1, &error)) << error.toStdString();
    // The same source and limit: every stage comes from the cache, guarded.
    const std::uint64_t bakes = ShaderProgram::bakeCount();
    const auto cached = ShaderProgram::compileGraph(loopingSpec(), 1, &error);
    ASSERT_TRUE(cached) << error.toStdString();
    EXPECT_EQ(ShaderProgram::bakeCount(), bakes);
    Shape shape = shapeOf(spirvOf(cached->shader()));
    EXPECT_EQ(shape.guarded, shape.loops);
    EXPECT_TRUE(shape.constants.contains(1000u));
    // Another limit bakes again, with that limit.
    ShaderProgram::setGraphLoopLimit(2000);
    const auto other = ShaderProgram::compileGraph(loopingSpec(), 1, &error);
    ASSERT_TRUE(other) << error.toStdString();
    EXPECT_GT(ShaderProgram::bakeCount(), bakes);
    shape = shapeOf(spirvOf(other->shader()));
    EXPECT_TRUE(shape.constants.contains(2000u));
    EXPECT_FALSE(shape.constants.contains(1000u));
    ShaderProgram::setGraphLoopLimit(ShaderProgram::DefaultGraphLoopLimit);
    ShaderProgram::setBakeCache(previous);
}

TEST(GraphGuard, ARuntimeArrayNeedsRoomForOneElement)
{
    GraphSpec spec = loopingSpec();
    spec.buffers[QStringLiteral("state")].bytes = 16;
    spec.buffers[QStringLiteral("state")].layout = "uint head[4]; uint values[];";
    QString error;
    EXPECT_FALSE(ShaderProgram::compileGraph(spec, 1, &error));
    EXPECT_TRUE(error.contains(QStringLiteral("buffer state has no room for one element of its runtime array")))
        << error.toStdString();
    spec.buffers[QStringLiteral("state")].bytes = 32;
    EXPECT_TRUE(ShaderProgram::compileGraph(spec, 1, &error)) << error.toStdString();
}
