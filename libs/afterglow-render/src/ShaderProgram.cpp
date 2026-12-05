// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/ShaderProgram.h>

#include <AfterglowRender/GraphProgram.h>

#include "SpirvGuard.h"

#include <PhosphorShaders/ShaderEntryPoint.h>
#include <PhosphorShaders/ShaderIncludeResolver.h>
#include <PhosphorShaders/ShaderParamPreamble.h>

#include <rhi/qshaderbaker.h>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QMatrix4x4>
#include <QMutex>
#include <QRegularExpression>
#include <QSaveFile>
#include <QVector3D>
#include <QVector2D>
#include <algorithm>
#include <atomic>
#include <limits>
#include <span>
#include <cmath>
#include <stdexcept>

namespace AfterglowRender {

namespace {

// Each stage's prologue and generated main(), Phosphor's entry scaffold for
// the terminal family. A stage that defines main() itself gets neither.
QString fragmentPrologue(bool depthOutput)
{
    return QStringLiteral("#version 450\n#include <terminal_lib.glsl>\nlayout(location = 0) out vec4 fragColor;\n")
        + (depthOutput ? QStringLiteral("layout(location = 1) out vec4 depthBuffer;\n")
                       : QStringLiteral("vec4 depthBuffer;\n"));
}

const QList<PhosphorShaders::EntryCandidate>& fragmentEntry()
{
    static const QList<PhosphorShaders::EntryCandidate> candidates{
        {QStringLiteral("pTerminal"),
         QStringLiteral("void main() {\n"
                        "    depthBuffer = vec4(0.0);\n"
                        "    fragColor = pTerminal((gl_FragCoord.xy - uCanvas.xy) / uCanvas.zw);\n"
                        "}\n")}};
    return candidates;
}

// The pointer map stage: the same source, with a main() that writes where
// the content shown at each canvas position comes from (pPointerMap).
const QList<PhosphorShaders::EntryCandidate>& pointerEntry()
{
    static const QList<PhosphorShaders::EntryCandidate> candidates{
        {QStringLiteral("pPointerMap"),
         QStringLiteral("void main() {\n"
                        "    depthBuffer = vec4(0.0);\n"
                        "    fragColor = vec4(pPointerMap((gl_FragCoord.xy - uCanvas.xy) / uCanvas.zw), 0.0, 1.0);\n"
                        "}\n")}};
    return candidates;
}

/// Whether @p code defines the pointer map, and not its own main(): a
/// stage with a main() of its own has no generated entry to choose. The
/// same test as assembleEntryPoint() makes, on the pass's own text with its
/// comments taken out, so a map is baked exactly when its entry is found.
bool definesPointerMap(const QByteArray& code)
{
    const QString text = QString::fromUtf8(code);
    return PhosphorShaders::definesFunction(text, QStringLiteral("pPointerMap")) && !PhosphorShaders::definesMain(text);
}

// The overview card stage: the same source, with a main() that writes the
// card an overview pack draws at the pointer (pOverviewCard). Afterglow picks
// one window pixel with it, so the mouse finds the cards of any layout.
const QList<PhosphorShaders::EntryCandidate>& overviewCardEntry()
{
    static const QList<PhosphorShaders::EntryCandidate> candidates{
        {QStringLiteral("pOverviewCard"),
         QStringLiteral("void main() {\n"
                        "    depthBuffer = vec4(0.0);\n"
                        "    float card = pOverviewCard(uWindowMouse.xy);\n"
                        "    if (card < 0.5) discard;\n"
                        "    // An 8-bit target: the card goes into red (the low 8 bits) and\n"
                        "    // green (the high 8 bits).\n"
                        "    float number = floor(clamp(card, 0.0, 65535.0) + 0.5);\n"
                        "    float high = floor(number / 256.0);\n"
                        "    fragColor = vec4((number - high * 256.0) / 255.0, high / 255.0, 0.0, 1.0);\n"
                        "}\n")}};
    return candidates;
}

QString vertexPrologue()
{
    return QStringLiteral("#version 450\n#define AFTERGLOW_TERMINAL_VERTEX_STAGE 1\n#include <terminal_lib.glsl>\n");
}

const QList<PhosphorShaders::EntryCandidate>& vertexEntry()
{
    // The canvas quad, deformed by the pack, then placed over the canvas in
    // its render target. Scissoring still keeps it to the canvas.
    static const QList<PhosphorShaders::EntryCandidate> candidates{
        {QStringLiteral("pVertex"),
         QStringLiteral(
             "void main() {\n"
             "    const vec2 corners[6] = vec2[6](vec2(0,0),vec2(1,0),vec2(0,1),vec2(0,1),vec2(1,0),vec2(1,1));\n"
             "    vec4 position = pVertex(corners[gl_VertexIndex]);\n"
             "    vec2 center = uCanvas.xy + uCanvas.zw * 0.5;\n"
             "    position.xy = position.xy * uCanvas.zw / uTargetSize + (center * 2.0 / uTargetSize - 1.0) * "
             "position.w;\n"
             "    gl_Position = position;\n"
             "}\n")}};
    return candidates;
}

QString meshPrologue(bool imported)
{
    return vertexPrologue()
        + (imported ? QStringLiteral("layout(location = 0) in vec3 meshPosition;\n"
                                     "layout(location = 1) in vec3 meshNormal;\n"
                                     "layout(location = 2) in vec2 meshUV;\n")
                    : QString());
}

const QList<PhosphorShaders::EntryCandidate>& meshEntry()
{
    static const QList<PhosphorShaders::EntryCandidate> candidates{
        {QStringLiteral("pMesh"), QStringLiteral("void main() {\n    gl_Position = pMesh();\n}\n")}};
    return candidates;
}

// A compute pass of a graph: the group size, and a main() that leaves out
// the invocations past the pass's own count (GraphPass.uInvocations, which
// GraphProgram::stage() declares), as the dispatch rounds up to whole groups.
QString computePrologue(const std::array<std::uint32_t, 3>& localSize)
{
    return QStringLiteral(
               "#version 450\n#define AFTERGLOW_TERMINAL_COMPUTE_STAGE 1\n#include <terminal_lib.glsl>\n"
               "layout(local_size_x = %1, local_size_y = %2, local_size_z = %3) in;\n")
        .arg(localSize[0])
        .arg(localSize[1])
        .arg(localSize[2]);
}

const QList<PhosphorShaders::EntryCandidate>& computeEntry()
{
    static const QList<PhosphorShaders::EntryCandidate> candidates{
        {QStringLiteral("pCompute"),
         QStringLiteral("void main() {\n"
                        "    if (any(greaterThanEqual(gl_GlobalInvocationID, uInvocations.xyz)))\n"
                        "        return;\n"
                        "    pCompute(gl_GlobalInvocationID);\n"
                        "}\n")}};
    return candidates;
}

struct BakeCache
{
    QMutex mutex;
    QString directory;
    /// The stages of script graphs: a cache of their own, so that the
    /// variants of a script do not push the stages of packs out.
    QString scriptDirectory;
    int scriptEntries = ShaderProgram::DefaultScriptBakeCacheEntries;
    std::atomic<std::uint64_t> bakes = 0;
    std::atomic<std::uint32_t> loopLimit = ShaderProgram::DefaultGraphLoopLimit;
};

BakeCache& bakeState()
{
    static BakeCache cache;
    return cache;
}

/// The version of the guard pass in the names of the stages that it
/// changed. A change to SpirvGuard.cpp increases it.
constexpr int GuardVersion = 1;

/// The file of a stage in the cache @p directory: what the baker gets, and
/// what it makes (the Qt version, the target and the variant). A guarded
/// stage has the guard and its loop limit in the name: it never stands for
/// the same source without the guard.
QString bakeCacheFile(const QString& directory, const QByteArray& source, QShader::Stage stage, std::uint32_t loopLimit)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData("afterglow-bake 1 spirv 100 standard ");
    if (loopLimit)
        hash.addData(QStringLiteral("guard %1 %2 ").arg(GuardVersion).arg(loopLimit).toLatin1());
    hash.addData(qVersion());
    hash.addData(QByteArray::number(int(stage)));
    hash.addData("\n");
    hash.addData(source);
    return directory + QLatin1Char('/') + QString::fromLatin1(hash.result().toHex()) + QStringLiteral(".qsb");
}

/// Removes the stages of @p directory that were used longest ago, past
/// @p keep.
void pruneBakeCache(const QString& directory, int keep)
{
    const QFileInfoList entries = QDir(directory).entryInfoList({QStringLiteral("*.qsb")}, QDir::Files, QDir::Time);
    for (qsizetype i = keep; i < entries.size(); ++i)
        QFile::remove(entries.at(i).filePath());
}

/// @p shader with the guard pass on each of its SPIR-V codes.
QShader guarded(QShader shader, std::uint32_t loopLimit, QString* error)
{
    for (const QShaderKey& key : shader.availableShaders()) {
        if (key.source() != QShader::SpirvShader)
            continue;
        QShaderCode code = shader.shader(key);
        const auto spirv = guardSpirv(code.shader(), loopLimit, error);
        if (!spirv)
            return {};
        code.setShader(*spirv);
        shader.setShader(key, code);
    }
    return shader;
}

/// @p source baked for the stage, from the cache when it has it. With a
/// @p loopLimit, the stage is a stage of a script graph: the guard pass runs
/// on it before it goes into the cache of script stages. 0 is a pack stage,
/// with no guard, in the cache of packs.
QShader bakeOrLoad(const QByteArray& source, QShader::Stage stage, const QString& name, std::uint32_t loopLimit,
                   QString* error)
{
    QString directory;
    int keep = ShaderProgram::MaxBakeCacheEntries;
    {
        QMutexLocker lock(&bakeState().mutex);
        if (loopLimit) {
            keep = bakeState().scriptEntries;
            if (keep > 0)
                directory = bakeState().scriptDirectory;
        } else {
            directory = bakeState().directory;
        }
    }
    const QString path = directory.isEmpty() ? QString() : bakeCacheFile(directory, source, stage, loopLimit);
    if (!path.isEmpty()) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            QShader cached = QShader::fromSerialized(file.readAll());
            if (cached.isValid() && cached.stage() == stage) {
                // Used now: the last that pruning removes.
                file.setFileTime(QDateTime::currentDateTimeUtc(), QFileDevice::FileModificationTime);
                return cached;
            }
        }
    }
    QShaderBaker baker;
    // Vulkan only: SPIR-V, nothing else to translate (and fail) to.
    baker.setGeneratedShaders({{QShader::SpirvShader, QShaderVersion(100)}});
    baker.setGeneratedShaderVariants({QShader::StandardShader});
    baker.setSourceString(source, stage, name);
    QShader shader = baker.bake();
    ++bakeState().bakes;
    if (!shader.isValid()) {
        if (error)
            *error = baker.errorMessage();
        return shader;
    }
    if (loopLimit) {
        shader = guarded(std::move(shader), loopLimit, error);
        if (!shader.isValid())
            return shader;
    }
    if (!path.isEmpty() && QDir().mkpath(directory)) {
        // Another process may write the same stage: each writes a whole file.
        QSaveFile file(path);
        const QByteArray bytes = shader.serialized();
        if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit())
            pruneBakeCache(directory, keep);
    }
    return shader;
}

/// Completes, expands and bakes one stage. @p expanded receives the GLSL that
/// was baked, for the caller's checks.
QShader bakeStage(const QByteArray& code, const QString& prologue, const QList<PhosphorShaders::EntryCandidate>& entry,
                  QShader::Stage stage, const QString& directory, const QStringList& includeDirs,
                  const QByteArray& preamble, const QString& name, bool guard, QString& expanded, QString* error)
{
    const QString assembled = PhosphorShaders::assembleEntryPoint(QString::fromUtf8(code), prologue, entry);
    QString includeError;
    expanded = PhosphorShaders::ShaderIncludeResolver::expandIncludes(
        assembled, directory, QStringList{ShaderProgram::contractDirectory()} + includeDirs, &includeError);
    if (!includeError.isEmpty()) {
        if (error)
            *error = includeError;
        return {};
    }
    if (!preamble.isEmpty())
        expanded = PhosphorShaders::spliceAfterVersion(expanded, QString::fromUtf8(preamble));
    return bakeOrLoad(expanded.toUtf8(), stage, name, guard ? ShaderProgram::graphLoopLimit() : 0, error);
}

/// @p expanded without the terminal contract's own text, so that what the
/// contract declares is not mistaken for what the pack uses. Every contract
/// file is one include guard, opened and closed by name. Comments go too: a
/// note that mentions iTime does not make a pack render every frame.
QString authorText(const QString& expanded)
{
    static const QRegularExpression comment(QStringLiteral(R"(//[^\n]*|/\*.*?\*/)"),
                                            QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression open(QStringLiteral(R"(^\s*#ifndef\s+AFTERGLOW_TERMINAL_\w+_GLSL\s*$)"));
    static const QRegularExpression close(QStringLiteral(R"(^\s*#endif\s*//\s*AFTERGLOW_TERMINAL_\w+_GLSL\s*$)"));
    QString result;
    int depth = 0;
    for (const QString& line : expanded.split(QLatin1Char('\n'))) {
        if (open.match(line).hasMatch()) {
            ++depth;
        } else if (depth > 0 && close.match(line).hasMatch()) {
            --depth;
        } else if (depth == 0) {
            result += line + QLatin1Char('\n');
        }
    }
    return result.remove(comment);
}

/// Whether one of the opt-in contract modules was included.
bool includesModule(const QString& expanded, QLatin1String guard)
{
    return expanded.contains(QLatin1String("#define ") + guard);
}

/// Whether the expanded stage defines the overview card test (directly or
/// through an included layout such as flat_overview.glsl), and @p code does
/// not define its own main().
bool definesOverviewCard(const QByteArray& code, const QString& expandedFragment)
{
    return !PhosphorShaders::definesMain(QString::fromUtf8(code))
        && PhosphorShaders::definesFunction(authorText(expandedFragment), QStringLiteral("pOverviewCard"));
}

} // namespace

QString ShaderProgram::contractDirectory()
{
    return QStringLiteral(":/afterglow/shaders");
}

void ShaderProgram::setBakeCache(const QString& directory)
{
    QMutexLocker lock(&bakeState().mutex);
    bakeState().directory = directory;
}

QString ShaderProgram::bakeCache()
{
    QMutexLocker lock(&bakeState().mutex);
    return bakeState().directory;
}

void ShaderProgram::setScriptBakeCache(const QString& directory, int entries)
{
    QMutexLocker lock(&bakeState().mutex);
    bakeState().scriptDirectory = directory;
    bakeState().scriptEntries = std::max(entries, 0);
}

QString ShaderProgram::scriptBakeCache()
{
    QMutexLocker lock(&bakeState().mutex);
    return bakeState().scriptDirectory;
}

std::uint64_t ShaderProgram::bakeCount()
{
    return bakeState().bakes.load();
}

void ShaderProgram::setGraphLoopLimit(std::uint32_t limit)
{
    bakeState().loopLimit = std::max<std::uint32_t>(limit, 1);
}

std::uint32_t ShaderProgram::graphLoopLimit()
{
    return bakeState().loopLimit.load();
}

bool ShaderProgram::loadObj(const QByteArray& data, ShaderGeometry& geometry, QString* error)
{
    constexpr int MaxVertices = 3 * 1024 * 1024;
    auto fail = [&](const char* message) {
        if (error)
            *error = QString::fromLatin1(message);
        return false;
    };
    if (data.size() > 32 * 1024 * 1024)
        return fail("OBJ exceeds 32 MiB");
    std::vector<QVector3D> positions, normals;
    std::vector<QVector2D> uvs;
    std::vector<ShaderMeshVertex> vertices;
    auto index = [](const QByteArray& text, std::size_t count) -> int {
        bool ok = false;
        const qint64 value = text.toLongLong(&ok);
        if (!ok || value == 0 || value > qint64(count) || value < -qint64(count))
            return -1;
        return int(value > 0 ? value - 1 : qint64(count) + value);
    };
    for (qsizetype start = 0; start < data.size();) {
        const auto newline = data.indexOf('\n', start);
        const auto end = newline < 0 ? data.size() : newline;
        if (end - start > 4096)
            return fail("OBJ line exceeds 4096 bytes");
        const auto raw = data.mid(start, end - start);
        start = end + 1;
        const auto line = raw.left(raw.indexOf('#') < 0 ? raw.size() : raw.indexOf('#')).simplified();
        if (line.isEmpty())
            continue;
        const auto fields = line.split(' ');
        const auto type = fields.front();
        if (type == "v" || type == "vn" || type == "vt") {
            // v x y z, with an optional w or an RGB vertex colour (ignored);
            // vn x y z; vt u, with optional v and w (w ignored).
            const qsizetype count = fields.size() - 1;
            if (type == "v" && count != 3 && count != 4 && count != 6)
                return fail("OBJ positions need x y z, optionally w or r g b");
            if (type == "vn" && count != 3)
                return fail("OBJ normals need x y z");
            if (type == "vt" && (count < 1 || count > 3))
                return fail("OBJ texture coordinates need u, optionally v and w");
            const int components = type == "vt" ? int(std::min<qsizetype>(count, 2)) : 3;
            float values[3]{};
            for (int i = 0; i < components; ++i) {
                bool ok = false;
                values[i] = fields[i + 1].toFloat(&ok);
                if (!ok || !std::isfinite(values[i]) || std::abs(values[i]) > 1e6f)
                    return fail("Invalid OBJ coordinate");
            }
            if (type == "v")
                positions.emplace_back(values[0], values[1], values[2]);
            else if (type == "vn")
                normals.emplace_back(values[0], values[1], values[2]);
            else
                uvs.emplace_back(values[0], values[1]);
        } else if (type == "f") {
            // Require explicit triangles: fan triangulation corrupts concave polygons.
            if (fields.size() != 4)
                return fail("OBJ faces must be triangulated before export");
            if (vertices.size() + 3 > MaxVertices)
                return fail("OBJ exceeds triangle budget");
            ShaderMeshVertex triangle[3]{};
            bool hasNormal[3]{};
            for (int i = 0; i < 3; ++i) {
                const auto refs = fields[i + 1].split('/');
                if (refs.size() > 3)
                    return fail("Invalid OBJ face reference");
                const int p = index(refs[0], positions.size());
                if (p < 0)
                    return fail("Invalid OBJ position index");
                const auto v = positions[p];
                triangle[i].position[0] = v.x();
                triangle[i].position[1] = v.y();
                triangle[i].position[2] = v.z();
                if (refs.size() > 1 && !refs[1].isEmpty()) {
                    const int t = index(refs[1], uvs.size());
                    if (t < 0)
                        return fail("Invalid OBJ UV index");
                    triangle[i].uv[0] = uvs[t].x();
                    triangle[i].uv[1] = uvs[t].y();
                }
                if (refs.size() > 2 && !refs[2].isEmpty()) {
                    const int n = index(refs[2], normals.size());
                    if (n < 0 || normals[n].isNull())
                        return fail("Invalid OBJ normal");
                    const auto normal = normals[n].normalized();
                    triangle[i].normal[0] = normal.x();
                    triangle[i].normal[1] = normal.y();
                    triangle[i].normal[2] = normal.z();
                    hasNormal[i] = true;
                }
            }
            const auto point = [&](int i) {
                const auto* p = triangle[i].position;
                return QVector3D(p[0], p[1], p[2]);
            };
            // A face of zero area has no direction: give it +Z rather than a
            // zero normal, which normalize() turns into NaN.
            auto normal = QVector3D::crossProduct(point(1) - point(0), point(2) - point(0)).normalized();
            if (normal.isNull())
                normal = QVector3D(0, 0, 1);
            for (int i = 0; i < 3; ++i) {
                if (!hasNormal[i]) {
                    triangle[i].normal[0] = normal.x();
                    triangle[i].normal[1] = normal.y();
                    triangle[i].normal[2] = normal.z();
                }
                vertices.push_back(triangle[i]);
            }
        } else if (type != "o" && type != "g" && type != "s" && type != "mtllib" && type != "usemtl") {
            return fail("Unsupported OBJ record");
        }
    }
    if (vertices.empty())
        return fail("OBJ has no triangles");
    geometry.vertices = std::move(vertices);
    geometry.vertexCount = int(geometry.vertices.size());
    return true;
}

void ShaderProgram::sceneMatrices(const std::vector<ShaderSceneObject>& objects, const std::array<float, 32>& params,
                                  double time, TerminalSceneUniforms& out)
{
    std::array<QMatrix4x4, MaxSceneObjects> world;
    const auto count = std::min<std::size_t>(objects.size(), MaxSceneObjects);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& object = objects[i];
        auto component = [&](const std::array<ShaderSceneValue, 3>& values, int axis) {
            return values[axis].resolve(params);
        };
        // Spin is bounded to one turn so the angle keeps its precision.
        auto angle = [&](int axis) {
            return float(
                std::fmod(double(component(object.rotate, axis)) + double(component(object.spin, axis)) * time, 360.0));
        };
        QMatrix4x4 local;
        local.translate(component(object.translate, 0), component(object.translate, 1), component(object.translate, 2));
        local.rotate(angle(2), 0, 0, 1);
        local.rotate(angle(1), 0, 1, 0);
        local.rotate(angle(0), 1, 0, 0);
        local.scale(component(object.scale, 0), component(object.scale, 1), component(object.scale, 2));
        world[i] =
            object.parent >= 0 && std::size_t(object.parent) < i ? world[std::size_t(object.parent)] * local : local;
        std::copy_n(world[i].constData(), 16, out.uObjectMatrix[i]);
        const QMatrix4x4 normal = world[i].inverted().transposed();
        std::copy_n(normal.constData(), 16, out.uObjectNormalMatrix[i]);
    }
}

std::shared_ptr<ShaderProgram> ShaderProgram::compile(const ShaderProgramSource& source, QString* error)
{
    // A pack with no graph key: one fragment pass, its own shader.
    GraphSpec graph;
    GraphPass pass;
    pass.name = QStringLiteral("final");
    pass.code = source.code;
    pass.quadVertex = source.vertexCode;
    pass.directory = source.directory;
    pass.output = QStringLiteral("out");
    graph.passes.push_back(std::move(pass));
    return compile(source, graph, error);
}

std::shared_ptr<ShaderProgram> ShaderProgram::compile(const ShaderProgramSource& source, const GraphSpec& graph,
                                                      QString* error)
{
    // PostChain draws the pass that writes "out" on targets with one colour
    // attachment and no depth: a mesh or a second output there fails
    // pipeline creation. The passes of the graph carry their own.
    if (!source.geometry.vertexCode.isEmpty() || source.depthOutput) {
        if (error)
            *error = QStringLiteral("Meshes and depth outputs need an earlier pass of the graph");
        return nullptr;
    }
    if (source.computeStage) {
        if (error)
            *error = QStringLiteral("A compute stage is an earlier pass of a graph, with no vertex stage");
        return nullptr;
    }
    GraphSpec spec = graph;
    spec.id = source.id;
    spec.pack = true;
    spec.includeDirs = source.includeDirs;
    return compileGraph(spec, 0, &source, error);
}

std::shared_ptr<ShaderProgram> ShaderProgram::compileStage(const ShaderProgramSource& source, QString* error,
                                                           bool bufferPass)
{
    // PostChain draws a final pass on targets with one colour attachment and
    // no depth: a mesh or a second output there fails pipeline creation.
    if (!bufferPass && (!source.geometry.vertexCode.isEmpty() || source.depthOutput)) {
        if (error)
            *error = QStringLiteral("Meshes and depth outputs need an earlier pass of the graph");
        return nullptr;
    }
    const auto& geometry = source.geometry;
    if (!geometry.vertexCode.isEmpty()) {
        if (geometry.vertexCount < 3 || geometry.vertexCount > MaxMeshVertices
            || (geometry.samples != 1 && geometry.samples != 2 && geometry.samples != 4 && geometry.samples != 8)
            || geometry.vertexCount % 3 || geometry.instances < 1 || geometry.instances > MaxMeshInstances
            || qint64(geometry.vertexCount) * geometry.instances > MaxMeshDrawnVertices
            || (!geometry.vertices.empty() && geometry.vertices.size() != std::size_t(geometry.vertexCount))) {
            if (error)
                *error = QStringLiteral("Invalid mesh size, instance count or nested passes");
            return nullptr;
        }
        for (const auto& v : geometry.vertices) {
            for (const auto& values : {std::span(v.position), std::span(v.normal)})
                for (float value : values)
                    if (!std::isfinite(value)) {
                        if (error)
                            *error = QStringLiteral("Non-finite mesh vertex");
                        return nullptr;
                    }
            for (float value : v.uv)
                if (!std::isfinite(value)) {
                    if (error)
                        *error = QStringLiteral("Non-finite mesh UV");
                    return nullptr;
                }
        }
    } else if (geometry.vertexCount || !geometry.vertices.empty() || geometry.instances != 1 || geometry.samples != 1
               || !geometry.objects.empty()) {
        if (error)
            *error = QStringLiteral("Mesh requires a vertex shader");
        return nullptr;
    }
    if (!geometry.objects.empty()) {
        if (geometry.objects.size() > std::size_t(MaxSceneObjects) || geometry.instances != 1
            || geometry.vertices.empty()) {
            if (error)
                *error = QStringLiteral("Objects need imported meshes, one instance and at most %1 objects")
                             .arg(MaxSceneObjects);
            return nullptr;
        }
        for (std::size_t i = 0; i < geometry.objects.size(); ++i) {
            const auto& object = geometry.objects[i];
            bool valid = object.parent < int(i) && object.firstVertex >= 0 && object.vertexCount >= 0
                && object.vertexCount % 3 == 0
                && qint64(object.firstVertex) + object.vertexCount <= geometry.vertexCount;
            for (const auto* values : {&object.translate, &object.rotate, &object.scale, &object.spin})
                for (const auto& value : *values)
                    valid = valid && value.slot < 32 && std::isfinite(value.value);
            if (!valid) {
                if (error)
                    *error = QStringLiteral("Invalid scene object %1").arg(i);
                return nullptr;
            }
        }
    }

    if (source.computeStage && (!bufferPass || !source.vertexCode.isEmpty() || !geometry.vertexCode.isEmpty())) {
        if (error)
            *error = QStringLiteral("A compute stage is an earlier pass of a graph, with no vertex stage");
        return nullptr;
    }
    auto program = std::make_shared<ShaderProgram>();
    QString fragment, vertex;
    // A compute stage takes the place of the fragment stage: the same
    // contract, the same checks of what it reads.
    program->m_shader = source.computeStage
        ? bakeStage(source.code, computePrologue(source.localSize), computeEntry(), QShader::ComputeStage,
                    source.directory, source.includeDirs, source.parameterPreamble, source.id, source.guarded, fragment,
                    error)
        : bakeStage(source.code, fragmentPrologue(source.depthOutput), fragmentEntry(), QShader::FragmentStage,
                    source.directory, source.includeDirs, source.parameterPreamble, source.id, source.guarded, fragment,
                    error);
    if (!program->m_shader.isValid())
        return nullptr;
    if (!bufferPass && definesPointerMap(source.code)) {
        QString pointer;
        program->m_pointerShader =
            bakeStage(source.code, fragmentPrologue(false), pointerEntry(), QShader::FragmentStage, source.directory,
                      source.includeDirs, source.parameterPreamble, source.id + QStringLiteral(" pointer map"),
                      source.guarded, pointer, error);
        if (!program->m_pointerShader.isValid())
            return nullptr;
    }
    if (!bufferPass && definesOverviewCard(source.code, fragment)) {
        // Expand includes first so assembleEntryPoint() sees pOverviewCard
        // when a pack inherits it from an included file like flat_overview.glsl.
        QString includeError;
        const QString expandedSource = PhosphorShaders::ShaderIncludeResolver::expandIncludes(
            QString::fromUtf8(source.code), source.directory,
            QStringList{ShaderProgram::contractDirectory()} + source.includeDirs, &includeError);
        if (!includeError.isEmpty()) {
            if (error)
                *error = includeError;
            return nullptr;
        }
        QString card;
        program->m_overviewCardShader =
            bakeStage(expandedSource.toUtf8(), fragmentPrologue(false), overviewCardEntry(), QShader::FragmentStage,
                      source.directory, source.includeDirs, source.parameterPreamble,
                      source.id + QStringLiteral(" overview card"), source.guarded, card, error);
        if (!program->m_overviewCardShader.isValid())
            return nullptr;
    }
    if (!geometry.vertexCode.isEmpty()) {
        program->m_vertexShader =
            bakeStage(geometry.vertexCode, meshPrologue(!geometry.vertices.empty()), meshEntry(), QShader::VertexStage,
                      geometry.directory, source.includeDirs, source.parameterPreamble,
                      source.id + QStringLiteral(" mesh vertex"), source.guarded, vertex, error);
        if (!program->m_vertexShader.isValid())
            return nullptr;
    } else if (!source.vertexCode.isEmpty()) {
        program->m_vertexShader = bakeStage(source.vertexCode, vertexPrologue(), vertexEntry(), QShader::VertexStage,
                                            source.directory, source.includeDirs, source.parameterPreamble,
                                            source.id + QStringLiteral(" vertex"), source.guarded, vertex, error);
        if (!program->m_vertexShader.isValid())
            return nullptr;
    }
    program->m_depthOutput = source.depthOutput;
    program->m_graphStage = source.graphStage;
    program->m_storageBuffers = source.storageBuffers;
    program->m_storageWrites = source.storageWrites;
    program->m_computeStage = source.computeStage;
    program->m_geometry = geometry;
    program->m_id = source.id;
    static const QRegularExpression usesTime(
        QStringLiteral("\\b(?:iTime|iTimeDelta|iTimeHi|iFrame|iDate|timeAngle|timeCycle|timeSeconds)\\b"));
    static const QRegularExpression usesCursorAge(QStringLiteral("\\b(?:cursorAge|uEventAges)\\b"));
    static const QRegularExpression usesFocusAge(QStringLiteral("\\b(?:focusAge|uEventAges)\\b"));
    static const QRegularExpression usesSignalAge(QStringLiteral("\\b(?:signalAge|uSignal)\\b"));
    static const QRegularExpression usesScrollback(QStringLiteral("\\buScrollback\\b"));
    static const QRegularExpression usesMouse(QStringLiteral("\\b(?:iMouse|uWindowMouse)\\b"));
    const QString expanded = fragment + QLatin1Char('\n') + vertex;
    const QString author = authorText(expanded);
    program->m_readsPreviousText = includesModule(expanded, QLatin1String("AFTERGLOW_TERMINAL_HISTORY_GLSL"));
    program->m_requiresAudio = includesModule(expanded, QLatin1String("AFTERGLOW_TERMINAL_AUDIO_GLSL"));
    program->m_requiresHdr = source.highDynamicRange;
    program->m_overviewByDirection = source.overviewByDirection;
    program->m_readsScrollback = author.contains(usesScrollback);
    program->m_readsMouse = author.contains(usesMouse);
    program->m_animated = author.contains(usesTime) || program->m_readsPreviousText;
    program->m_eventAges = (author.contains(usesCursorAge) ? CursorAge : 0u)
        | (author.contains(usesFocusAge) ? FocusAge : 0u) | (author.contains(usesSignalAge) ? SignalAge : 0u);
    program->m_settleSeconds = source.settleSeconds;
    // Spinning objects move without the shader reading time.
    for (const auto& object : geometry.objects)
        for (const auto& value : object.spin)
            program->m_animated |= value.slot >= 0 || value.value != 0.0f;
    program->m_params = source.params;
    program->m_colors = source.colors;
    program->m_images = source.images;
    program->m_imagePaths = source.imagePaths;
    return program;
}

std::shared_ptr<ShaderProgram> ShaderProgram::passthrough()
{
    static std::shared_ptr<ShaderProgram> instance = [] {
        ShaderProgramSource src;
        src.id = QStringLiteral("passthrough");
        src.code = "vec4 pTerminal(vec2 uv)\n{\n    return terminalTexel(uv);\n}\n";
        QString error;
        auto p = compile(src, &error);
        if (!p)
            throw std::runtime_error("passthrough shader failed: " + error.toStdString());
        return p;
    }();
    return instance;
}

} // namespace AfterglowRender
