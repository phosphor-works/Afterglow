// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

// The compile of script graphs: the worker and its queue, the time limit,
// the reflection check and the cache of script stages. These tests need no
// GPU: the baker makes SPIR-V on the CPU.

#include <AfterglowRender/GraphCompiler.h>
#include <AfterglowRender/GraphProgram.h>

#include <QCoreApplication>
#include <QDir>
#include <QObject>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

using namespace AfterglowRender;
using namespace std::chrono_literals;
using Status = GraphCompileResult::Status;

namespace {

/// Runs the event loop of this thread until @p done gives true, or until
/// @p timeout. Gives the last value of @p done.
template<typename Predicate>
bool waitFor(Predicate done, std::chrono::milliseconds timeout = 10s)
{
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
        if (std::chrono::steady_clock::now() > end)
            return false;
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

/// Runs the event loop of this thread for @p time.
void spin(std::chrono::milliseconds time)
{
    waitFor(
        [] {
            return false;
        },
        time);
}

/// A compile that blocks until the test opens the gate, as a compiler that
/// takes a long time. It records the graphs that it started.
struct Gate
{
    std::mutex mutex;
    std::condition_variable changed;
    bool open = false;
    std::vector<std::uint64_t> started;

    GraphCompiler::Compile compile()
    {
        return [this](const GraphSpec&, std::uint64_t graph, QString*) {
            std::unique_lock lock(mutex);
            started.push_back(graph);
            changed.notify_all();
            changed.wait(lock, [this] {
                return open;
            });
            return std::make_shared<ShaderProgram>();
        };
    }
    void release()
    {
        std::lock_guard lock(mutex);
        open = true;
        changed.notify_all();
    }
    std::vector<std::uint64_t> startedGraphs()
    {
        std::lock_guard lock(mutex);
        return started;
    }
};

/// The results of each request, by the graph of the request.
struct Results
{
    std::map<std::uint64_t, std::vector<GraphCompileResult>> byGraph;
    std::vector<std::uint64_t> order;

    GraphCompiler::Done done(std::uint64_t graph)
    {
        return [this, graph](GraphCompileResult result) {
            byGraph[graph].push_back(std::move(result));
            order.push_back(graph);
        };
    }
    std::size_t count(std::uint64_t graph) const
    {
        const auto it = byGraph.find(graph);
        return it == byGraph.end() ? 0 : it->second.size();
    }
    Status status(std::uint64_t graph) const
    {
        return byGraph.at(graph).front().status;
    }
};

GraphPass outPass(QByteArray code)
{
    GraphPass pass;
    pass.name = QStringLiteral("show");
    pass.output = QStringLiteral("out");
    pass.code = std::move(code);
    return pass;
}

/// A script graph with one pass and one buffer, "data", which the pass reads.
GraphSpec oneBuffer(QByteArray code)
{
    GraphSpec spec;
    spec.id = QStringLiteral("resources");
    GraphBuffer buffer;
    buffer.bytes = 64;
    buffer.layout = "uint values[];";
    spec.buffers[QStringLiteral("data")] = buffer;
    spec.buffers[QStringLiteral("other")] = buffer;
    GraphPass pass = outPass(std::move(code));
    pass.reads = {QStringLiteral("data")};
    spec.passes.push_back(pass);
    return spec;
}

} // namespace

TEST(GraphCompiler, AScriptHasOneCompileInFlightAndItsOtherGraphsWaitInOrder)
{
    QObject context;
    Gate gate;
    Results results;
    GraphCompiler compiler(&context, gate.compile());
    compiler.submit(QStringLiteral("a"), 1, {}, results.done(1));
    ASSERT_TRUE(waitFor([&] {
        return gate.startedGraphs().size() == 1;
    }));
    // Graphs 2 and 3 of a wait, both. A newer request for graph 2 takes the
    // place of the one that waits, not of the request for graph 3.
    compiler.submit(QStringLiteral("a"), 2, {}, results.done(2));
    compiler.submit(QStringLiteral("a"), 3, {}, results.done(3));
    compiler.submit(QStringLiteral("a"), 2, {}, results.done(2));
    // Another script is in flight behind the first compile.
    compiler.submit(QStringLiteral("b"), 4, {}, results.done(4));
    ASSERT_TRUE(waitFor([&] {
        return results.count(2) == 1;
    }));
    EXPECT_EQ(results.status(2), Status::Cancelled);
    EXPECT_EQ(results.byGraph.at(2).front().error, QStringLiteral("A newer compile of the graph replaced it"));
    EXPECT_TRUE(compiler.busy());
    gate.release();
    ASSERT_TRUE(waitFor([&] {
        return results.order.size() == 5;
    }));
    // The worker took b before the requests of a that waited: a had one in
    // flight while b came. The requests of a then ran in the order they came.
    EXPECT_EQ(gate.startedGraphs(), (std::vector<std::uint64_t>{1, 4, 2, 3}));
    EXPECT_EQ(results.order, (std::vector<std::uint64_t>{2, 1, 4, 2, 3}));
    EXPECT_EQ(results.byGraph.at(2).back().status, Status::Compiled);
    for (const std::uint64_t graph : {1, 3, 4}) {
        EXPECT_EQ(results.status(graph), Status::Compiled) << graph;
        EXPECT_TRUE(results.byGraph.at(graph).front().program) << graph;
    }
    spin(50ms);
    EXPECT_EQ(results.order.size(), 5u);
    EXPECT_FALSE(compiler.busy());
}

TEST(GraphCompiler, AScriptHasAtMostSixteenRequestsThatWait)
{
    QObject context;
    Gate gate;
    Results results;
    GraphCompiler compiler(&context, gate.compile());
    compiler.submit(QStringLiteral("a"), 1, {}, results.done(1));
    ASSERT_TRUE(waitFor([&] {
        return gate.startedGraphs().size() == 1;
    }));
    static_assert(GraphCompiler::MaxWaiting == 16);
    for (std::uint64_t graph = 2; graph <= 17; ++graph)
        compiler.submit(QStringLiteral("a"), graph, {}, results.done(graph));
    // The 17th request that would wait is refused. A newer request for a
    // graph that waits still takes its place, and another script is not
    // bound by the requests of a.
    compiler.submit(QStringLiteral("a"), 18, {}, results.done(18));
    compiler.submit(QStringLiteral("a"), 17, {}, results.done(17));
    compiler.submit(QStringLiteral("b"), 19, {}, results.done(19));
    ASSERT_TRUE(waitFor([&] {
        return results.count(18) == 1 && results.count(17) == 1;
    }));
    EXPECT_EQ(results.status(18), Status::Refused);
    EXPECT_EQ(results.byGraph.at(18).front().error,
              QStringLiteral("The script has 16 graph compiles that wait: await some of them first"));
    EXPECT_EQ(results.status(17), Status::Cancelled);
    gate.release();
    ASSERT_TRUE(waitFor([&] {
        return results.order.size() == 20;
    }));
    std::vector<std::uint64_t> started{1, 19};
    for (std::uint64_t graph = 2; graph <= 17; ++graph)
        started.push_back(graph);
    EXPECT_EQ(gate.startedGraphs(), started);
    for (std::uint64_t graph = 2; graph <= 17; ++graph)
        EXPECT_EQ(results.byGraph.at(graph).back().status, Status::Compiled) << graph;
    EXPECT_EQ(results.count(18), 1u);
}

TEST(GraphCompiler, ACompilePastTheTimeLimitEndsAndTheWorkerStaysBusyUntilItReturns)
{
    QObject context;
    Gate gate;
    Results results;
    GraphCompiler compiler(&context, gate.compile());
    EXPECT_EQ(compiler.timeLimit(), 10s);
    compiler.setTimeLimit(100ms);
    const auto start = std::chrono::steady_clock::now();
    compiler.submit(QStringLiteral("a"), 1, {}, results.done(1));
    ASSERT_TRUE(waitFor([&] {
        return results.count(1) == 1;
    }));
    EXPECT_GE(std::chrono::steady_clock::now() - start, 100ms);
    EXPECT_EQ(results.status(1), Status::TimedOut);
    EXPECT_EQ(results.byGraph.at(1).front().error, QStringLiteral("The compile of the graph took more than 100 ms"));
    // The compiler has not returned: the worker is still busy, and the next
    // requests, also of the same script, wait for it.
    EXPECT_TRUE(compiler.busy());
    compiler.submit(QStringLiteral("a"), 2, {}, results.done(2));
    compiler.submit(QStringLiteral("b"), 3, {}, results.done(3));
    spin(300ms);
    EXPECT_EQ(gate.startedGraphs().size(), 1u);
    EXPECT_EQ(results.order.size(), 1u);
    // The compiler returns: its result is dropped, and the others compile
    // within their own limit.
    gate.release();
    ASSERT_TRUE(waitFor([&] {
        return results.order.size() == 3;
    }));
    EXPECT_EQ(results.count(1), 1u);
    EXPECT_EQ(results.status(2), Status::Compiled);
    EXPECT_EQ(results.status(3), Status::Compiled);
    spin(200ms);
    EXPECT_EQ(results.order.size(), 3u);
}

TEST(GraphCompiler, ACancelEndsTheRequestsOfAScriptOrOfOneGraph)
{
    QObject context;
    Gate gate;
    Results results;
    GraphCompiler compiler(&context, gate.compile());
    compiler.submit(QStringLiteral("a"), 1, {}, results.done(1));
    ASSERT_TRUE(waitFor([&] {
        return gate.startedGraphs().size() == 1;
    }));
    compiler.submit(QStringLiteral("a"), 2, {}, results.done(2));
    // Only graph 2: the compile of graph 1 goes on.
    compiler.cancel(QStringLiteral("a"), 2);
    ASSERT_TRUE(waitFor([&] {
        return results.count(2) == 1;
    }));
    EXPECT_EQ(results.status(2), Status::Cancelled);
    EXPECT_EQ(results.count(1), 0u);
    // The whole script: the one in flight and the one that waits.
    compiler.submit(QStringLiteral("a"), 3, {}, results.done(3));
    compiler.cancel(QStringLiteral("b"));
    compiler.cancel(QStringLiteral("a"));
    ASSERT_TRUE(waitFor([&] {
        return results.order.size() == 3;
    }));
    EXPECT_EQ(results.status(1), Status::Cancelled);
    EXPECT_EQ(results.status(3), Status::Cancelled);
    // The cancelled compile returns, and its result is dropped. The script
    // can compile again.
    gate.release();
    compiler.submit(QStringLiteral("a"), 4, {}, results.done(4));
    ASSERT_TRUE(waitFor([&] {
        return results.count(4) == 1;
    }));
    EXPECT_EQ(results.status(4), Status::Compiled);
    spin(50ms);
    EXPECT_EQ(results.count(1), 1u);
    EXPECT_EQ(gate.startedGraphs(), (std::vector<std::uint64_t>{1, 4}));
}

TEST(GraphCompiler, TheDestructorWaitsForTheCompileAndDropsTheRequestsThatWait)
{
    QObject context;
    Gate gate;
    Results results;
    std::thread opener;
    {
        GraphCompiler compiler(&context, gate.compile());
        compiler.submit(QStringLiteral("a"), 1, {}, results.done(1));
        compiler.submit(QStringLiteral("b"), 2, {}, results.done(2));
        compiler.submit(QStringLiteral("a"), 3, {}, results.done(3));
        ASSERT_TRUE(waitFor([&] {
            return gate.startedGraphs().size() == 1;
        }));
        opener = std::thread([&] {
            std::this_thread::sleep_for(100ms);
            gate.release();
        });
    }
    opener.join();
    spin(100ms);
    EXPECT_TRUE(results.order.empty());
    EXPECT_EQ(gate.startedGraphs().size(), 1u);
}

TEST(GraphCompiler, TheCompilerOfTheLibraryGivesAProgramOrItsError)
{
    QObject context;
    Results results;
    GraphCompiler compiler(&context);
    GraphSpec spec;
    spec.id = QStringLiteral("plain");
    spec.passes.push_back(outPass("vec4 pTerminal(vec2 uv){ return texture(in_text, uv); }"));
    spec.passes.back().inputs[QStringLiteral("text")] = GraphInput{};
    compiler.submit(QStringLiteral("a"), 7, spec, results.done(7));
    GraphSpec broken = spec;
    broken.passes.back().code = "vec4 pTerminal(vec2 uv){ return nothing; }";
    compiler.submit(QStringLiteral("b"), 8, broken, results.done(8));
    ASSERT_TRUE(waitFor([&] {
        return results.order.size() == 2;
    }));
    ASSERT_EQ(results.status(7), Status::Compiled) << results.byGraph.at(7).front().error.toStdString();
    const ShaderProgramPtr& program = results.byGraph.at(7).front().program;
    ASSERT_TRUE(program && program->graph());
    EXPECT_EQ(program->graph()->id(), 7u);
    EXPECT_EQ(results.status(8), Status::Failed);
    EXPECT_TRUE(results.byGraph.at(8).front().error.contains(QStringLiteral("nothing")))
        << results.byGraph.at(8).front().error.toStdString();
}

TEST(GraphCompiler, AScriptGraphCompilesOnTheWorkerWhileAPackCompilesOnThisThread)
{
    QObject context;
    Results results;
    GraphCompiler compiler(&context);
    // Sources that no other test baked, in both threads at once.
    constexpr int Graphs = 6;
    for (int i = 0; i < Graphs; ++i) {
        GraphSpec spec;
        spec.id = QStringLiteral("parallel");
        spec.passes.push_back(outPass(QByteArray("vec4 pTerminal(vec2 uv){ float s = 0.0;"
                                                 " for (int i = 0; i < 8; ++i) s += sin(uv.x * float(i) + ")
                                      + QByteArray::number(i) + ".5); return vec4(s); }"));
        compiler.submit(QStringLiteral("script-%1").arg(i), std::uint64_t(i + 1), spec, results.done(i + 1));
    }
    for (int i = 0; i < 12; ++i) {
        ShaderProgramSource source;
        source.id = QStringLiteral("parallel-pack");
        source.code = "vec4 pTerminal(vec2 uv){ return vec4(uv, " + QByteArray::number(i) + ".25, 1.0); }";
        QString error;
        EXPECT_TRUE(ShaderProgram::compile(source, &error)) << error.toStdString();
    }
    ASSERT_TRUE(waitFor([&] {
        return int(results.order.size()) == Graphs;
    }));
    for (int i = 1; i <= Graphs; ++i)
        EXPECT_EQ(results.status(std::uint64_t(i)), Status::Compiled)
            << results.byGraph.at(std::uint64_t(i)).front().error.toStdString();
}

TEST(GraphReflection, AStageThatDeclaresAResourceOfItsOwnIsRefusedWithItsName)
{
    struct Case
    {
        const char* code;
        const char* message;
    };
    const Case cases[] = {
        {"layout(binding = 15) uniform sampler2D stolen;\n"
         "vec4 pTerminal(vec2 uv){ return texture(stolen, uv) + vec4(data.values[0]); }",
         "sampler stolen at binding 15"},
        {"layout(std140, binding = 28) uniform Extra { vec4 tint; } extra;\n"
         "vec4 pTerminal(vec2 uv){ return extra.tint + vec4(data.values[0]); }",
         "uniform block Extra at binding 28"},
        {"layout(std430, binding = 24) readonly buffer GraphBuffer_other { uint values[]; } other;\n"
         "vec4 pTerminal(vec2 uv){ return vec4(other.values[0] + data.values[0]); }",
         "storage block GraphBuffer_other at binding 24"},
        {"layout(std430, binding = 26) buffer Sneak { uint values[]; } sneak;\n"
         "vec4 pTerminal(vec2 uv){ sneak.values[0] = data.values[0]; return vec4(1.0); }",
         "storage block Sneak at binding 26"},
        {"layout(set = 1, binding = 1) uniform sampler2D uTerminal2;\n"
         "vec4 pTerminal(vec2 uv){ return texture(uTerminal2, uv) + vec4(data.values[0]); }",
         "sampler uTerminal2 at binding 1 of set 1"},
        {"layout(binding = 29, rgba8) uniform writeonly image2D picture;\n"
         "vec4 pTerminal(vec2 uv){ imageStore(picture, ivec2(0), vec4(data.values[0])); return vec4(1.0); }",
         "image picture at binding 29"},
        {"layout(binding = 30) uniform texture2D plain;\nlayout(binding = 31) uniform sampler linear;\n"
         "vec4 pTerminal(vec2 uv){ return texture(sampler2D(plain, linear), uv) + vec4(data.values[0]); }",
         "texture plain at binding 30"},
        {"layout(push_constant) uniform Push { vec4 tint; } push;\n"
         "vec4 pTerminal(vec2 uv){ return push.tint + vec4(data.values[0]); }",
         "push constant block push"},
    };
    for (const Case& test : cases) {
        QString error;
        EXPECT_FALSE(ShaderProgram::compileGraph(oneBuffer(test.code), 1, &error)) << test.message;
        EXPECT_EQ(error,
                  QStringLiteral("Pass show: the pass declares the %1, which the graph does not give it")
                      .arg(QLatin1String(test.message)))
            << error.toStdString();
    }
}

TEST(GraphReflection, EachStageOfAPassIsChecked)
{
    // The quad vertex stage.
    GraphSpec spec = oneBuffer("vec4 pTerminal(vec2 uv){ return vec4(data.values[0]); }");
    spec.passes.back().quadVertex =
        "layout(binding = 15) uniform sampler2D stolen;\n"
        "vec4 pVertex(vec2 uv){ return vec4(uv, textureLod(stolen, uv, 0.0).x, 1.0); }";
    QString error;
    EXPECT_FALSE(ShaderProgram::compileGraph(spec, 1, &error));
    EXPECT_TRUE(error.contains(QStringLiteral("sampler stolen at binding 15"))) << error.toStdString();
    // A compute stage.
    GraphSpec compute = oneBuffer("vec4 pTerminal(vec2 uv){ return vec4(data.values[0]); }");
    GraphPass fill;
    fill.name = QStringLiteral("fill");
    fill.kind = GraphPass::Kind::Compute;
    fill.invocations = {16, 1, 1};
    fill.writes = {QStringLiteral("data")};
    fill.code =
        "layout(binding = 29, r32ui) uniform uimage2D counts;\n"
        "void pCompute(uvec3 id){ data.values[id.x] = imageLoad(counts, ivec2(id.xy)).x; }";
    compute.passes.insert(compute.passes.begin(), fill);
    EXPECT_FALSE(ShaderProgram::compileGraph(compute, 1, &error));
    EXPECT_EQ(error,
              QStringLiteral("Pass fill: the pass declares the image counts at binding 29, which the graph "
                             "does not give it"));
}

TEST(GraphReflection, TheResourcesOfTheContractPass)
{
    // Every module of the contract, four buffers, a compute pass and a mesh
    // pass: all that Afterglow declares, and nothing more.
    GraphSpec spec;
    spec.id = QStringLiteral("contract");
    GraphBuffer buffer;
    buffer.bytes = 64;
    buffer.layout = "uint values[];";
    for (const char* name : {"a", "b", "c", "d"})
        spec.buffers[QString::fromLatin1(name)] = buffer;
    GraphTarget scene;
    scene.samples = 4;
    spec.targets[QStringLiteral("scene")] = scene;
    GraphPass fill;
    fill.name = QStringLiteral("fill");
    fill.kind = GraphPass::Kind::Compute;
    fill.invocations = {16, 1, 1};
    fill.writes = {QStringLiteral("a"), QStringLiteral("b")};
    fill.reads = {QStringLiteral("c"), QStringLiteral("d")};
    fill.code =
        "#include <terminal_audio.glsl>\n"
        "void pCompute(uvec3 id){ a.values[id.x] = c.values[id.x] + d.values[0];"
        " b.values[id.x] = uint(texelFetch(uAudioSpectrum, ivec2(0), 0).x); }";
    GraphPass mesh;
    mesh.name = QStringLiteral("mesh");
    mesh.kind = GraphPass::Kind::Mesh;
    mesh.output = QStringLiteral("scene");
    mesh.vertexCount = 3;
    mesh.reads = {QStringLiteral("a")};
    mesh.vertex =
        "#include <terminal_scene.glsl>\n"
        "vec4 pMesh(){ return uObjectMatrix[0] * vec4(float(a.values[gl_VertexIndex]), 0.0, 0.0, 1.0); }";
    mesh.code = "vec4 pTerminal(vec2 uv){ return vec4(float(a.values[0])); }";
    GraphPass show = outPass(
        "#include <terminal_history.glsl>\n#include <terminal_panes.glsl>\n"
        "vec4 pTerminal(vec2 uv){ return texture(in_scene, uv) + texture(uPreviousText, uv)"
        " + paneTexel(0, uv) + texture(uTexture0, uv) + texture(uDepthBuffer, uv)"
        " + vec4(float(a.values[0] + b.values[0] + c.values[0] + d.values[0])); }");
    show.inputs[QStringLiteral("scene")] = GraphInput{GraphInput::Kind::Target, QStringLiteral("scene"), false};
    show.reads = {QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c"), QStringLiteral("d")};
    spec.passes = {fill, mesh, show};
    QString error;
    EXPECT_TRUE(ShaderProgram::compileGraph(spec, 1, &error)) << error.toStdString();
}

TEST(ShaderBakeCache, ScriptStagesHaveACacheOfTheirOwnWithItsOwnCount)
{
    QTemporaryDir packs, scripts;
    ASSERT_TRUE(packs.isValid() && scripts.isValid());
    const QString previous = ShaderProgram::bakeCache();
    ShaderProgram::setBakeCache(packs.path());
    ShaderProgram::setScriptBakeCache(scripts.path(), 3);
    const auto stages = [](const QTemporaryDir& dir) {
        return QDir(dir.path()).entryList({QStringLiteral("*.qsb")}, QDir::Files).size();
    };
    const auto graph = [](int i) {
        GraphSpec spec;
        spec.id = QStringLiteral("cached-script");
        spec.passes.push_back(
            outPass("vec4 pTerminal(vec2 uv){ return vec4(uv, 0.375, " + QByteArray::number(i) + ".0); }"));
        return spec;
    };
    ShaderProgramSource pack;
    pack.id = QStringLiteral("cached-pack");
    pack.code = "vec4 pTerminal(vec2 uv){ return vec4(uv, 0.625, 1.0); }";
    QString error;
    ASSERT_TRUE(ShaderProgram::compile(pack, &error)) << error.toStdString();
    EXPECT_EQ(stages(packs), 1);
    EXPECT_EQ(stages(scripts), 0);
    // Five variants of a script: the script cache keeps 3, and the cache of
    // packs does not change.
    for (int i = 0; i < 5; ++i)
        ASSERT_TRUE(ShaderProgram::compileGraph(graph(i), 1, &error)) << error.toStdString();
    EXPECT_EQ(stages(scripts), 3);
    EXPECT_EQ(stages(packs), 1);
    // The newest comes from the cache.
    std::uint64_t bakes = ShaderProgram::bakeCount();
    ASSERT_TRUE(ShaderProgram::compileGraph(graph(4), 1, &error)) << error.toStdString();
    EXPECT_EQ(ShaderProgram::bakeCount(), bakes);
    // With 0 entries the script stages bake each time and the cache keeps none.
    ShaderProgram::setScriptBakeCache(scripts.path(), 0);
    ASSERT_TRUE(ShaderProgram::compileGraph(graph(5), 1, &error)) << error.toStdString();
    bakes = ShaderProgram::bakeCount();
    ASSERT_TRUE(ShaderProgram::compileGraph(graph(5), 1, &error)) << error.toStdString();
    EXPECT_GT(ShaderProgram::bakeCount(), bakes);
    EXPECT_EQ(stages(scripts), 3);
    ShaderProgram::setScriptBakeCache({});
    ShaderProgram::setBakeCache(previous);
}
