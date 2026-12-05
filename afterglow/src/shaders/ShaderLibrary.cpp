// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ShaderLibrary.h"

#include "app/BuildTree.h"
#include "config/AppPaths.h"
#include "scripting/ScriptNames.h"
#include <AfterglowRender/GraphProgram.h>

#include <PhosphorAnimation/CurveRegistry.h>
#include <PhosphorFsLoader/ContainedFileReader.h>
#include <PhosphorPaths/SuiteDirectories.h>
#include <PhosphorShaders/ShaderIncludeResolver.h>
#include <PhosphorShaders/ShaderRegistry.h>
#include <PhosphorShaders/ShaderPresetStore.h>

#include <QBuffer>
#include <QColor>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QImageReader>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>

Q_LOGGING_CATEGORY(lcShaders, "afterglow.shaders", QtInfoMsg)

namespace Afterglow {

namespace {

using PhosphorFsLoader::AbsolutePathPolicy;
using PhosphorShaders::ShaderIncludeResolver;

/// At most @p limit bytes of @p path; false if it cannot be read or is longer.
bool readCapped(const QString& path, qint64 limit, QByteArray& bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    bytes = file.read(limit + 1);
    return bytes.size() <= limit;
}

// Mirror the resolver's include search, retaining missing candidates as well
// as found ones so a broken shader can recover without a config change. The
// watch follows a candidate that is a link to its target.
void collectIncludes(const QString& source, const QString& dir, const QStringList& includeDirs, QStringList& watched,
                     QSet<QString>& seen, int depth = 0)
{
    if (depth > ShaderIncludeResolver::MaxIncludeDepth)
        return;
    static const QRegularExpression pattern(QStringLiteral(R"(^\s*#include\s+(["<])([^">]+)[">]\s*$)"));
    for (const auto& line : source.split(QLatin1Char('\n'))) {
        if (!line.contains(QLatin1String("#include")))
            continue;
        const auto match = pattern.match(line);
        if (!match.hasMatch())
            continue;
        const auto name = match.captured(2).trimmed();
        // The resolver refuses absolute names, so a pack cannot read any file it likes.
        if (name.isEmpty() || QDir::isAbsolutePath(name)
            || QFileInfo(name).fileName() == QLatin1String(ShaderIncludeResolver::GeneratedPreambleInclude))
            continue;
        QStringList search;
        if (match.captured(1) == QLatin1String("\""))
            search << dir;
        search << includeDirs;
        for (const auto& location : search) {
            if (location.isEmpty())
                continue;
            // The contract is built in and never changes; a hit there shadows the disk.
            if (location.startsWith(QLatin1Char(':'))) {
                if (QFileInfo(QDir(location).filePath(name)).isFile())
                    break;
                continue;
            }
            const auto candidate = QDir::cleanPath(QDir(location).absoluteFilePath(name));
            watched << candidate;
            const QFileInfo info(candidate);
            if (!info.exists() || !info.isFile())
                continue;
            const auto resolved = info.canonicalFilePath();
            if (!seen.contains(resolved)) {
                seen.insert(resolved);
                // The resolver reports an oversized include; only watch it here.
                QByteArray bytes;
                if (readCapped(resolved, ShaderIncludeResolver::MaxIncludeBytes, bytes))
                    collectIncludes(QString::fromUtf8(bytes), QFileInfo(resolved).absolutePath(), includeDirs, watched,
                                    seen, depth + 1);
            }
            break;
        }
    }
}

/// Records what a stage includes, resolved or not yet created, for watching.
/// The renderer completes and expands the stage itself.
void watchIncludes(const QByteArray& code, const QString& path, const QStringList& includes, QStringList& watched)
{
    QSet<QString> seen;
    collectIncludes(QString::fromUtf8(code), QFileInfo(path).absolutePath(),
                    QStringList{AfterglowRender::ShaderProgram::contractDirectory()} + includes, watched, seen);
}

QString readStage(const QString& path, const QStringList& includes, QStringList& watched, QByteArray& code)
{
    watched << path;
    // Package packs are third-party files, read on the GUI thread.
    if (!readCapped(path, ShaderIncludeResolver::MaxIncludeBytes, code))
        return QStringLiteral("Cannot read shader, or it exceeds %1 KiB: %2")
            .arg(ShaderIncludeResolver::MaxIncludeBytes / 1024)
            .arg(path);
    watchIncludes(code, path, includes, watched);
    return {};
}

/// An image parameter's file. Under Reject (pack files, scripts, presets) the
/// path must stay inside the pack; under Trust (the user's own config) an
/// absolute or ~/ path may point anywhere.
QString loadImageParameter(const QString& pack, const QString& value, AbsolutePathPolicy policy, QImage& image,
                           QString& resolved)
{
    if (value.isEmpty()) {
        image = {};
        resolved.clear();
        return {};
    }
    const bool trusted = policy == AbsolutePathPolicy::Trust;
    const auto path = trusted && value.startsWith(QLatin1String("~/")) ? QDir::homePath() + value.mid(1) : value;
    // Watched even when unreadable, so fixing the file recovers the shader.
    resolved = QFileInfo(QDir(pack).absoluteFilePath(path)).absoluteFilePath();
    constexpr qint64 MaxBytes = 16 * 1024 * 1024;
    QString error;
    const auto file = PhosphorFsLoader::readFileWithinDirectory(path, pack, policy, MaxBytes, &error);
    if (!file) {
        return trusted
            ? QStringLiteral("Image must be a regular file of at most 16 MiB, inside the pack when relative: %1")
                  .arg(error)
            : QStringLiteral("Image must be a regular file of at most 16 MiB inside the pack: %1").arg(error);
    }
    auto bytes = file->bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    const auto size = reader.size();
    if (size.isEmpty() || size.width() > 4096 || size.height() > 4096
        || qint64(size.width()) * size.height() > 4 * 1024 * 1024)
        return QStringLiteral("Image must fit 4096 pixels per side and 4 megapixels");
    image = reader.read();
    if (image.isNull() || image.size() != size)
        return QStringLiteral("Cannot decode image: %1").arg(value);
    image = image.convertToFormat(QImage::Format_RGBA8888);
    return image.isNull() ? QStringLiteral("Cannot allocate image") : QString();
}

QString readGeometryAsset(const QString& pack, const QString& name, QByteArray& bytes, QString& path)
{
    path = QDir(pack).absoluteFilePath(name);
    QString error;
    const auto file = PhosphorFsLoader::readFileWithinDirectory(
        name, pack, PhosphorFsLoader::AbsolutePathPolicy::Reject, 32 * 1024 * 1024, &error);
    if (!file)
        return QStringLiteral("Geometry assets must be regular files inside the pack, at most 32 MiB: %1").arg(error);
    bytes = file->bytes;
    return {};
}

/// A mesh pass's `objects`: each object's meshes are appended to the pass's
/// vertices. Transform components are numbers or "$id" for a scalar parameter.
QString loadSceneObjects(const QString& pack, const QJsonArray& list, const QHash<QString, int>& scalarSlots,
                         AfterglowRender::ShaderGeometry& geometry, QStringList& watched)
{
    if (list.isEmpty() || list.size() > AfterglowRender::MaxSceneObjects)
        return QStringLiteral("objects needs 1 to %1 entries").arg(AfterglowRender::MaxSceneObjects);
    QHash<QString, int> ids;
    for (int i = 0; i < list.size(); ++i) {
        if (!list[i].isObject())
            return QStringLiteral("Scene object %1 must be an object").arg(i);
        const auto entry = list[i].toObject();
        for (auto it = entry.begin(); it != entry.end(); ++it)
            if (!QStringList{QStringLiteral("id"), QStringLiteral("parent"), QStringLiteral("mesh"),
                             QStringLiteral("translate"), QStringLiteral("rotate"), QStringLiteral("scale"),
                             QStringLiteral("spin")}
                     .contains(it.key()))
                return QStringLiteral("Unknown scene object setting: %1").arg(it.key());
        const QString id = entry.value(QStringLiteral("id")).toString();
        if (id.isEmpty() || ids.contains(id))
            return QStringLiteral("Scene object %1 needs a unique id").arg(i);
        AfterglowRender::ShaderSceneObject object;
        if (entry.contains(QStringLiteral("parent"))) {
            const QString parent = entry.value(QStringLiteral("parent")).toString();
            if (!ids.contains(parent))
                return QStringLiteral("Scene object %1 needs an earlier parent").arg(id);
            object.parent = ids.value(parent);
        }
        auto value = [&](const QJsonValue& v, AfterglowRender::ShaderSceneValue& out) {
            if (v.isDouble() && std::isfinite(v.toDouble())) {
                out = {float(v.toDouble()), -1};
                return true;
            }
            const QString text = v.toString();
            if (!text.startsWith(QLatin1Char('$')) || !scalarSlots.contains(text.mid(1)))
                return false;
            out = {0.0f, scalarSlots.value(text.mid(1))};
            return true;
        };
        auto vector = [&](const char* key, std::array<AfterglowRender::ShaderSceneValue, 3>& out, bool uniform) {
            const auto v = entry.value(QLatin1String(key));
            if (v.isUndefined())
                return true;
            if (uniform && !v.isArray()) {
                if (!value(v, out[0]))
                    return false;
                out[1] = out[2] = out[0];
                return true;
            }
            const auto parts = v.toArray();
            if (parts.size() != 3)
                return false;
            for (int axis = 0; axis < 3; ++axis)
                if (!value(parts[axis], out[axis]))
                    return false;
            return true;
        };
        if (!vector("translate", object.translate, false) || !vector("rotate", object.rotate, false)
            || !vector("scale", object.scale, true) || !vector("spin", object.spin, false))
            return QStringLiteral("Scene object %1 has an invalid transform; use numbers or \"$parameter\"").arg(id);
        if (entry.contains(QStringLiteral("mesh"))) {
            QByteArray data;
            QString path;
            auto error = readGeometryAsset(pack, entry.value(QStringLiteral("mesh")).toString(), data, path);
            watched << path;
            if (!error.isEmpty())
                return error;
            AfterglowRender::ShaderGeometry mesh;
            if (!AfterglowRender::ShaderProgram::loadObj(data, mesh, &error))
                return error;
            if (geometry.vertices.size() + mesh.vertices.size() > std::size_t(3 * 1024 * 1024))
                return QStringLiteral("Scene meshes exceed the triangle budget");
            object.firstVertex = int(geometry.vertices.size());
            object.vertexCount = int(mesh.vertices.size());
            geometry.vertices.insert(geometry.vertices.end(), mesh.vertices.begin(), mesh.vertices.end());
        }
        ids.insert(id, i);
        geometry.objects.push_back(object);
    }
    if (geometry.vertices.empty())
        return QStringLiteral("A scene needs at least one object with a mesh");
    geometry.vertexCount = int(geometry.vertices.size());
    return {};
}

/// The metadata keys that described the shape of a pack before the graph
/// key, and the field of the graph key that replaces each. Afterglow refuses
/// a pack that has one. The Phosphor schema keeps them for the other apps of
/// the suite.
struct RemovedKey
{
    QLatin1String key;
    QLatin1String replacement;
};
constexpr RemovedKey RemovedKeys[] = {
    {QLatin1String("multipass"), QLatin1String("graph.passes")},
    {QLatin1String("bufferShader"), QLatin1String("graph.passes[].fragmentShader")},
    {QLatin1String("bufferShaders"), QLatin1String("graph.passes[].fragmentShader")},
    {QLatin1String("bufferFeedback"), QLatin1String("graph.targets.<name>.feedback")},
    {QLatin1String("bufferScale"), QLatin1String("graph.targets.<name>.scale")},
    {QLatin1String("halfFloatBuffers"), QLatin1String("graph.targets.<name>.format")},
    {QLatin1String("bufferWrap"), QLatin1String("graph.targets.<name>.wrap")},
    {QLatin1String("bufferWraps"), QLatin1String("graph.targets.<name>.wrap")},
    {QLatin1String("bufferFilter"), QLatin1String("graph.targets.<name>.filter")},
    {QLatin1String("bufferFilters"), QLatin1String("graph.targets.<name>.filter")},
    {QLatin1String("depthBuffer"), QLatin1String("graph.passes[].auxOutput")},
    {QLatin1String("vertexShader"), QLatin1String("graph.passes[].quadVertexShader")},
    {QLatin1String("geometryPasses"), QLatin1String("graph.passes[] of kind \"mesh\"")},
    {QLatin1String("windowBackground"), QLatin1String("graph.windowBackground")},
};

/// Refuses a key of @p object that is not in @p known, with @p what in the message.
QString unknownKey(const QJsonObject& object, std::initializer_list<const char*> known, const QString& what)
{
    for (auto it = object.begin(); it != object.end(); ++it)
        if (std::none_of(known.begin(), known.end(), [&](const char* key) {
                return it.key() == QLatin1String(key);
            }))
            return QStringLiteral("Unknown %1 setting: %2").arg(what, it.key());
    return {};
}

/// A whole number in [@p low, @p high], or @p fallback when @p value is absent.
bool readInteger(const QJsonValue& value, qint64 low, qint64 high, qint64 fallback, qint64& out)
{
    if (value.isUndefined()) {
        out = fallback;
        return true;
    }
    const double n = value.toDouble(std::numeric_limits<double>::quiet_NaN());
    if (!value.isDouble() || !(n >= double(low) && n <= double(high)) || n != std::floor(n))
        return false;
    out = qint64(n);
    return true;
}

/// A list of 3 whole numbers in [1, 2^32 - 1], or @p fallback when absent.
bool readAxes(const QJsonValue& value, std::array<std::uint32_t, 3> fallback, std::array<std::uint32_t, 3>& out)
{
    if (value.isUndefined()) {
        out = fallback;
        return true;
    }
    const QJsonArray list = value.toArray();
    if (!value.isArray() || list.size() != 3)
        return false;
    for (int axis = 0; axis < 3; ++axis) {
        qint64 n = 0;
        if (!readInteger(list[axis], 1, std::numeric_limits<std::uint32_t>::max(), 1, n))
            return false;
        out[std::size_t(axis)] = std::uint32_t(n);
    }
    return true;
}

/// A list of names, each a string.
bool readNames(const QJsonValue& value, QStringList& out)
{
    if (value.isUndefined())
        return true;
    if (!value.isArray())
        return false;
    for (const QJsonValue& name : value.toArray()) {
        if (!name.isString())
            return false;
        out << name.toString();
    }
    return true;
}

/// A graph input: {"kind": "terminal"}, or {"kind": "target", "name": ..., "previous": ...}.
QString readGraphInput(const QJsonValue& value, AfterglowRender::GraphInput& input)
{
    const QJsonObject object = value.toObject();
    if (!value.isObject())
        return QStringLiteral("An input must be an object");
    if (auto error = unknownKey(object, {"kind", "name", "previous"}, QStringLiteral("input")); !error.isEmpty())
        return error;
    const QString kind = object.value(QStringLiteral("kind")).toString();
    const QJsonValue previous = object.value(QStringLiteral("previous"));
    if (kind == QLatin1String("terminal")) {
        if (object.contains(QStringLiteral("name")) || object.contains(QStringLiteral("previous")))
            return QStringLiteral("A terminal input has no name and no previous");
        input = {};
        return {};
    }
    if (kind != QLatin1String("target") || !object.value(QStringLiteral("name")).isString()
        || (!previous.isUndefined() && !previous.isBool()))
        return QStringLiteral(
            "An input is {\"kind\": \"terminal\"} or {\"kind\": \"target\", \"name\": ..., \"previous\": true or "
            "false}");
    input.kind = AfterglowRender::GraphInput::Kind::Target;
    input.target = object.value(QStringLiteral("name")).toString();
    input.previous = previous.toBool(false);
    return {};
}

QString readGraphTarget(const QJsonValue& value, AfterglowRender::GraphTarget& target)
{
    const QJsonObject object = value.toObject();
    if (!value.isObject())
        return QStringLiteral("must be an object");
    if (auto error = unknownKey(object, {"size", "scale", "format", "filter", "wrap", "feedback", "samples"},
                                QStringLiteral("target"));
        !error.isEmpty())
        return error;
    if (const QJsonValue size = object.value(QStringLiteral("size")); !size.isUndefined()) {
        const QJsonArray sides = size.toArray();
        qint64 width = 0, height = 0;
        if (!size.isArray() || sides.size() != 2 || !readInteger(sides[0], 1, 65536, 0, width)
            || !readInteger(sides[1], 1, 65536, 0, height))
            return QStringLiteral("size is [width, height] in pixels");
        target.size = QSize(int(width), int(height));
    }
    if (const QJsonValue scale = object.value(QStringLiteral("scale")); !scale.isUndefined()) {
        if (!scale.isDouble())
            return QStringLiteral("scale is a number");
        target.scale = float(scale.toDouble());
    }
    const auto choice = [&](const char* key, std::initializer_list<const char*> values, const char* fallback,
                            QString& out) {
        const QJsonValue v = object.value(QLatin1String(key));
        out = v.isUndefined() ? QLatin1String(fallback) : v.toString();
        return std::any_of(values.begin(), values.end(), [&](const char* allowed) {
            return out == QLatin1String(allowed);
        });
    };
    QString format, filter, wrap;
    if (!choice("format", {"rgba8", "rgba16f", "r32f"}, "rgba16f", format))
        return QStringLiteral("format is \"rgba8\", \"rgba16f\" or \"r32f\"");
    if (!choice("filter", {"linear", "nearest"}, "linear", filter))
        return QStringLiteral("filter is \"linear\" or \"nearest\"");
    if (!choice("wrap", {"clamp", "repeat", "mirror"}, "clamp", wrap))
        return QStringLiteral("wrap is \"clamp\", \"repeat\" or \"mirror\"");
    target.format = format == QLatin1String("rgba8") ? AfterglowRender::GraphFormat::Rgba8
        : format == QLatin1String("r32f")            ? AfterglowRender::GraphFormat::R32f
                                                     : AfterglowRender::GraphFormat::Rgba16f;
    target.nearest = filter == QLatin1String("nearest");
    target.wrap = wrap == QLatin1String("repeat") ? AfterglowRender::ShaderWrap::Repeat
        : wrap == QLatin1String("mirror")         ? AfterglowRender::ShaderWrap::Mirror
                                                  : AfterglowRender::ShaderWrap::Clamp;
    const QJsonValue feedback = object.value(QStringLiteral("feedback"));
    if (!feedback.isUndefined() && !feedback.isBool())
        return QStringLiteral("feedback is true or false");
    target.feedback = feedback.toBool(false);
    qint64 samples = 1;
    if (!readInteger(object.value(QStringLiteral("samples")), 1, 8, 1, samples))
        return QStringLiteral("samples is 1, 2, 4 or 8");
    target.samples = int(samples);
    return {};
}

QString readGraphBuffer(const QJsonValue& value, AfterglowRender::GraphBuffer& buffer)
{
    const QJsonObject object = value.toObject();
    if (!value.isObject())
        return QStringLiteral("must be an object");
    // readback has no reader in a pack: a pack has no script.
    if (object.contains(QStringLiteral("readback")))
        return QStringLiteral("readback is for script graphs: a pack has no script to read it");
    if (auto error = unknownKey(object, {"bytes", "layout", "clear"}, QStringLiteral("buffer")); !error.isEmpty())
        return error;
    qint64 bytes = 0;
    if (!readInteger(object.value(QStringLiteral("bytes")), 1, std::numeric_limits<std::uint32_t>::max(), 0, bytes)
        || bytes == 0)
        return QStringLiteral("bytes is the size in bytes, a whole number");
    buffer.bytes = std::uint32_t(bytes);
    if (!object.value(QStringLiteral("layout")).isString())
        return QStringLiteral("layout is the members of a std430 block, as a string");
    buffer.layout = object.value(QStringLiteral("layout")).toString().toUtf8();
    const QJsonValue clear = object.value(QStringLiteral("clear"));
    if (!clear.isUndefined() && clear != QJsonValue(QStringLiteral("never"))
        && clear != QJsonValue(QStringLiteral("frame")))
        return QStringLiteral("clear is \"never\" or \"frame\"");
    buffer.clearEachFrame = clear == QJsonValue(QStringLiteral("frame"));
    return {};
}

/// What the passes of a pack graph read from the pack.
struct PackFiles
{
    QString pack; ///< the pack directory
    QString fragment; ///< the top-level fragmentShader, which the pass that writes "out" uses
    const QStringList& includes;
    const QHash<QString, int>& scalarSlots;
    QStringList& watched;
    qint64 geometryBytes = 0; ///< the imported vertices of all mesh passes
};

/// The stage file @p name of the pack, its includes watched. @p directory is
/// where its quoted includes resolve: the file's own directory.
QString readPackStage(PackFiles& files, const QString& name, QByteArray& code, QString& directory)
{
    QString error;
    const auto file = PhosphorFsLoader::readFileWithinDirectory(name, files.pack, AbsolutePathPolicy::Reject,
                                                                ShaderIncludeResolver::MaxIncludeBytes, &error);
    if (!file) {
        files.watched << QDir::cleanPath(QDir(files.pack).absoluteFilePath(name));
        return QStringLiteral("Cannot read shader %1: a stage is a file inside the pack, at most %2 KiB: %3")
            .arg(name)
            .arg(ShaderIncludeResolver::MaxIncludeBytes / 1024)
            .arg(error);
    }
    files.watched << file->path;
    code = file->bytes;
    directory = QFileInfo(file->path).absolutePath();
    watchIncludes(code, file->path, files.includes, files.watched);
    return {};
}

/// The mesh of mesh pass @p object: "mesh", "objects" or "vertexCount", with "instances".
QString readGraphMesh(PackFiles& files, const QJsonObject& object, AfterglowRender::GraphPass& pass)
{
    AfterglowRender::ShaderGeometry geometry;
    qint64 instances = 1;
    if (!readInteger(object.value(QStringLiteral("instances")), 1, 3 * 1024 * 1024, 1, instances))
        return QStringLiteral("instances is a whole number, at least 1");
    if (object.contains(QStringLiteral("objects"))) {
        if (object.contains(QStringLiteral("mesh")) || object.contains(QStringLiteral("vertexCount"))
            || object.contains(QStringLiteral("instances")))
            return QStringLiteral("Use objects, or use mesh or vertexCount with instances, not both");
        if (auto error = loadSceneObjects(files.pack, object.value(QStringLiteral("objects")).toArray(),
                                          files.scalarSlots, geometry, files.watched);
            !error.isEmpty())
            return error;
    } else if (object.contains(QStringLiteral("mesh"))) {
        if (object.contains(QStringLiteral("vertexCount")))
            return QStringLiteral("Use mesh or vertexCount, not both");
        QByteArray data;
        QString path;
        auto error = readGeometryAsset(files.pack, object.value(QStringLiteral("mesh")).toString(), data, path);
        files.watched << path;
        if (!error.isEmpty())
            return error;
        if (!AfterglowRender::ShaderProgram::loadObj(data, geometry, &error))
            return error;
    } else {
        qint64 count = 0;
        if (!readInteger(object.value(QStringLiteral("vertexCount")), 1, 3 * 1024 * 1024, 0, count) || count == 0)
            return QStringLiteral("A mesh pass needs mesh, objects or vertexCount, a whole number");
        geometry.vertexCount = int(count);
    }
    files.geometryBytes += qint64(geometry.vertices.size() * sizeof(AfterglowRender::ShaderMeshVertex));
    if (files.geometryBytes > 96 * 1024 * 1024)
        return QStringLiteral("Pack geometry exceeds 96 MiB");
    pass.vertexCount = geometry.vertexCount;
    pass.instances = int(instances);
    pass.vertices = std::move(geometry.vertices);
    pass.objects = std::move(geometry.objects);
    return {};
}

QString readGraphPass(PackFiles& files, const QJsonValue& value, bool last, AfterglowRender::GraphPass& pass)
{
    using AfterglowRender::GraphPass;
    const QJsonObject object = value.toObject();
    if (!value.isObject())
        return QStringLiteral("A pass must be an object");
    pass.name = object.value(QStringLiteral("name")).toString();
    const QString name = pass.name.isEmpty() ? QStringLiteral("(no name)") : pass.name;
    const auto failed = [&](const QString& error) {
        return QStringLiteral("Pass %1: %2").arg(name, error);
    };
    if (auto error = unknownKey(object,
                                {"name", "kind", "fragmentShader", "vertexShader", "computeShader", "quadVertexShader",
                                 "inputs", "output", "auxOutput", "depth", "reads", "writes", "invocations",
                                 "localSize", "vertexCount", "instances", "mesh", "objects"},
                                QStringLiteral("pass"));
        !error.isEmpty())
        return failed(error);
    const QString kind = object.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("fragment"))
        pass.kind = GraphPass::Kind::Fragment;
    else if (kind == QLatin1String("mesh"))
        pass.kind = GraphPass::Kind::Mesh;
    else if (kind == QLatin1String("compute"))
        pass.kind = GraphPass::Kind::Compute;
    else
        return failed(QStringLiteral("kind is \"fragment\", \"mesh\" or \"compute\""));
    const bool compute = pass.kind == GraphPass::Kind::Compute;
    const bool mesh = pass.kind == GraphPass::Kind::Mesh;
    // The keys of the other kinds of pass.
    for (const auto& [key, allowed] :
         {std::pair{"fragmentShader", !compute}, std::pair{"computeShader", compute}, std::pair{"vertexShader", mesh},
          std::pair{"vertexCount", mesh}, std::pair{"instances", mesh}, std::pair{"mesh", mesh},
          std::pair{"objects", mesh}, std::pair{"invocations", compute}, std::pair{"localSize", compute},
          std::pair{"writes", compute}, std::pair{"output", !compute}, std::pair{"auxOutput", !compute}})
        if (!allowed && object.contains(QLatin1String(key)))
            return failed(QStringLiteral("a %1 pass has no %2").arg(kind, QLatin1String(key)));
    for (const char* key :
         {"fragmentShader", "vertexShader", "computeShader", "quadVertexShader", "output", "auxOutput"})
        if (object.contains(QLatin1String(key)) && !object.value(QLatin1String(key)).isString())
            return failed(QStringLiteral("%1 is a string").arg(QLatin1String(key)));
    QString error;
    if (last) {
        // The pass that writes "out" is the pack's own shader: the top-level
        // fragmentShader, which the Phosphor registry reads too.
        const QJsonValue fragment = object.value(QStringLiteral("fragmentShader"));
        if (!fragment.isUndefined()
            && QDir::cleanPath(QDir(files.pack).absoluteFilePath(fragment.toString()))
                != QDir::cleanPath(files.fragment))
            return failed(QStringLiteral("the pass that writes \"out\" uses the top-level fragmentShader"));
        // Its quoted includes resolve in the pack, as they did before graphs.
        error = readStage(files.fragment, files.includes, files.watched, pass.code);
        pass.directory = files.pack;
    } else {
        const char* key = compute ? "computeShader" : "fragmentShader";
        if (!object.contains(QLatin1String(key)))
            return failed(QStringLiteral("a %1 pass needs %2").arg(kind, QLatin1String(key)));
        error = readPackStage(files, object.value(QLatin1String(key)).toString(), pass.code, pass.directory);
    }
    if (!error.isEmpty())
        return error;
    if (const QJsonValue quad = object.value(QStringLiteral("quadVertexShader")); !quad.isUndefined()) {
        QString directory;
        if (error = readPackStage(files, quad.toString(), pass.quadVertex, directory); !error.isEmpty())
            return error;
    }
    if (mesh) {
        if (!object.contains(QStringLiteral("vertexShader")))
            return failed(QStringLiteral("a mesh pass needs vertexShader"));
        if (error = readPackStage(files, object.value(QStringLiteral("vertexShader")).toString(), pass.vertex,
                                  pass.vertexDirectory);
            !error.isEmpty())
            return error;
        if (error = readGraphMesh(files, object, pass); !error.isEmpty())
            return failed(error);
    }
    if (compute) {
        if (!object.contains(QStringLiteral("invocations")))
            return failed(QStringLiteral("a compute pass needs invocations"));
        if (!readAxes(object.value(QStringLiteral("invocations")), {}, pass.invocations))
            return failed(QStringLiteral("invocations is [x, y, z], whole numbers, at least 1"));
        if (!readAxes(object.value(QStringLiteral("localSize")), {64, 1, 1}, pass.localSize))
            return failed(QStringLiteral("localSize is [x, y, z], whole numbers, at least 1"));
    }
    if (const QJsonValue inputs = object.value(QStringLiteral("inputs")); !inputs.isUndefined()) {
        if (!inputs.isObject())
            return failed(QStringLiteral("inputs is an object of inputs by name"));
        const QJsonObject list = inputs.toObject();
        for (auto it = list.begin(); it != list.end(); ++it) {
            AfterglowRender::GraphInput input;
            if (error = readGraphInput(it.value(), input); !error.isEmpty())
                return failed(QStringLiteral("input %1: %2").arg(it.key(), error));
            pass.inputs[it.key()] = input;
        }
    }
    if (const QJsonValue depth = object.value(QStringLiteral("depth")); !depth.isUndefined()) {
        AfterglowRender::GraphInput input;
        if (error = readGraphInput(depth, input); !error.isEmpty())
            return failed(QStringLiteral("depth: %1").arg(error));
        if (input.kind != AfterglowRender::GraphInput::Kind::Target)
            return failed(QStringLiteral("depth reads a target"));
        pass.depth = input;
    }
    pass.output = object.value(QStringLiteral("output")).toString();
    pass.auxOutput = object.value(QStringLiteral("auxOutput")).toString();
    if (!readNames(object.value(QStringLiteral("reads")), pass.reads)
        || !readNames(object.value(QStringLiteral("writes")), pass.writes))
        return failed(QStringLiteral("reads and writes are lists of buffer names"));
    return {};
}

/// The graph key of a pack's metadata (SHADER-API.md, "Render graphs"). A
/// pack with no graph key, or a graph with no passes, has one fragment pass:
/// the top-level fragmentShader, which writes "out".
QString loadPackGraph(PackFiles& files, const QJsonValue& value, AfterglowRender::GraphSpec& graph)
{
    const QJsonObject object = value.toObject();
    if (!value.isUndefined()) {
        if (!value.isObject())
            return QStringLiteral("graph must be an object");
        // The fields of a script graph that a pack takes from elsewhere.
        for (const auto& [key, reason] :
             {std::pair{"chain", "the configuration, or push_shader, names the chain of a pack"},
              std::pair{"uniforms", "the parameters of a pack are its uniforms"},
              std::pair{"includes", "a pack includes its own files"}, std::pair{"frameRate", "a pack has no script"},
              std::pair{"frame_rate", "a pack has no script"}})
            if (object.contains(QLatin1String(key)))
                return QStringLiteral("graph.%1 is not for packs: %2").arg(QLatin1String(key), QLatin1String(reason));
        if (auto error =
                unknownKey(object, {"windowBackground", "targets", "buffers", "passes"}, QStringLiteral("graph"));
            !error.isEmpty())
            return error;
    }
    const QJsonValue windowBackground = object.value(QStringLiteral("windowBackground"));
    if (!windowBackground.isUndefined() && !windowBackground.isBool())
        return QStringLiteral("graph.windowBackground must be true or false");
    graph.windowBackground = windowBackground.toBool(false);
    for (const auto& [key, isTargets] : {std::pair{"targets", true}, std::pair{"buffers", false}}) {
        const QJsonValue list = object.value(QLatin1String(key));
        if (list.isUndefined())
            continue;
        if (!list.isObject())
            return QStringLiteral("graph.%1 must be an object, by name").arg(QLatin1String(key));
        const QJsonObject items = list.toObject();
        for (auto it = items.begin(); it != items.end(); ++it) {
            const QString error = isTargets ? readGraphTarget(it.value(), graph.targets[it.key()])
                                            : readGraphBuffer(it.value(), graph.buffers[it.key()]);
            if (!error.isEmpty())
                return QStringLiteral("graph.%1.%2: %3").arg(QLatin1String(key), it.key(), error);
        }
    }
    const QJsonValue passes = object.value(QStringLiteral("passes"));
    if (passes.isUndefined()) {
        AfterglowRender::GraphPass pass;
        pass.name = QStringLiteral("final");
        pass.output = QStringLiteral("out");
        if (auto error = readStage(files.fragment, files.includes, files.watched, pass.code); !error.isEmpty())
            return error;
        pass.directory = files.pack;
        graph.passes.push_back(std::move(pass));
        return {};
    }
    if (!passes.isArray())
        return QStringLiteral("graph.passes must be a list of passes");
    const QJsonArray list = passes.toArray();
    if (list.size() > AfterglowRender::GraphLimits::Passes)
        return QStringLiteral("A graph has 1 to %1 passes").arg(AfterglowRender::GraphLimits::Passes);
    for (qsizetype i = 0; i < list.size(); ++i) {
        AfterglowRender::GraphPass pass;
        if (auto error = readGraphPass(files, list[i], i + 1 == list.size(), pass); !error.isEmpty())
            return error;
        graph.passes.push_back(std::move(pass));
    }
    return {};
}

/// Afterglow's own metadata keys: the scene flags, the settle time and the graph.
QString loadPackMetadata(PackFiles& files, AfterglowRender::ShaderProgramSource& source,
                         AfterglowRender::GraphSpec& graph)
{
    QByteArray data;
    QString path;
    auto error = readGeometryAsset(files.pack, QStringLiteral("metadata.json"), data, path);
    files.watched << path;
    if (!error.isEmpty())
        return error;
    QJsonParseError parse;
    const auto document = QJsonDocument::fromJson(data, &parse);
    if (parse.error != QJsonParseError::NoError || !document.isObject())
        return QStringLiteral("Invalid pack metadata");
    const QJsonObject root = document.object();
    for (const RemovedKey& removed : RemovedKeys)
        if (root.contains(removed.key))
            return QStringLiteral("The metadata key %1 is gone: use %2 (SHADER-API.md, \"Render graphs\")")
                .arg(removed.key, removed.replacement);
    const auto value = root.value(QStringLiteral("highDynamicRange"));
    if (!value.isUndefined() && !value.isBool())
        return QStringLiteral("highDynamicRange must be true or false");
    source.highDynamicRange = value.toBool(false);
    if (const auto settle = root.value(QStringLiteral("settleSeconds")); !settle.isUndefined()) {
        const double seconds = settle.toDouble(-1);
        if (!settle.isDouble() || !(seconds > 0 && seconds <= 600))
            return QStringLiteral("settleSeconds must be a number above 0, at most 600");
        source.settleSeconds = float(seconds);
    }
    if (const auto navigation = root.value(QStringLiteral("overviewNavigation")); !navigation.isUndefined()) {
        const QString how = navigation.toString();
        if (how != QLatin1String("order") && how != QLatin1String("direction"))
            return QStringLiteral("overviewNavigation must be \"order\" or \"direction\"");
        source.overviewByDirection = how == QLatin1String("direction");
    }
    return loadPackGraph(files, root.value(QStringLiteral("graph")), graph);
}

bool isFileReference(const QString& ref)
{
    return ref.contains(QLatin1Char('/')) || ref.endsWith(QLatin1String(".glsl"))
        || ref.endsWith(QLatin1String(".frag"));
}

QString bundledDirectory()
{
#if defined(AFTERGLOW_INSTALLED_SHADER_DIR)
    // A build-tree binary reads the checkout; an installed one its own prefix,
    // which need not be in XDG_DATA_DIRS.
    return runningFromBuildTree() ? QStringLiteral(AFTERGLOW_SOURCE_SHADER_DIR)
                                  : QStringLiteral(AFTERGLOW_INSTALLED_SHADER_DIR);
#elif defined(AFTERGLOW_SOURCE_SHADER_DIR)
    return QStringLiteral(AFTERGLOW_SOURCE_SHADER_DIR);
#else
    return {};
#endif
}

QString cacheKey(const QString& ref, const QVariantMap& overrides)
{
    return ref + QLatin1Char('\x1f')
        + QString::fromUtf8(QJsonDocument::fromVariant(overrides).toJson(QJsonDocument::Compact));
}

/// What a cached program was built from: each dependency's target, size and
/// times, or its absence. Two change signals for one edit then rebuild once,
/// and a link retargeted to a file of the same size and times still counts.
QByteArray signature(const QStringList& paths)
{
    QByteArray out;
    QSet<QString> seen;
    for (const QString& path : paths) {
        if (seen.contains(path))
            continue;
        seen.insert(path);
        const QFileInfo info(path);
        out += path.toUtf8() + '\0';
        if (info.exists()) {
            out += info.canonicalFilePath().toUtf8() + '\0' + QByteArray::number(info.size()) + ':'
                + QByteArray::number(info.lastModified().toMSecsSinceEpoch()) + ':'
                + QByteArray::number(info.metadataChangeTime().toMSecsSinceEpoch());
        }
        out += '\n';
    }
    return out;
}

using ShaderInfo = PhosphorShaders::ShaderRegistry::ShaderInfo;

/// The id that a pack's metadata.json declares, or empty. The registry keeps
/// only a UUID made from it.
QString declaredId(const QString& packDir)
{
    QByteArray bytes;
    // The package loader's limit for a JSON file: a larger one never loaded.
    if (!readCapped(QDir(packDir).filePath(QStringLiteral("metadata.json")), 64 * 1024, bytes))
        return {};
    return QJsonDocument::fromJson(bytes).object().value(QStringLiteral("id")).toString();
}

/// "<package>.<pack>" for a pack from a script package, else empty.
QString packagedRef(const ShaderInfo& info, const QMap<QString, QString>& packages)
{
    const QString parent = QFileInfo(info.packDir).absolutePath();
    for (auto it = packages.cbegin(); it != packages.cend(); ++it) {
        if (QFileInfo(it.value()).absoluteFilePath() == parent)
            return it.key() + QLatin1Char('.') + QDir(info.packDir).dirName();
    }
    return {};
}

/// Why @p v cannot be a value of @p p, or empty. Phosphor checks only the
/// range, after a conversion that accepts strings, rounds a fraction for an
/// int and passes NaN, so the type and finiteness come first, for every
/// source of values alike.
QString valueTypeProblem(const PhosphorShaders::ShaderRegistry::ParameterInfo& p, const QVariant& v)
{
    const auto type = v.metaType().id();
    if (p.type == QLatin1String("float") || p.type == QLatin1String("int")) {
        const double n = v.toDouble();
        if ((type != QMetaType::Double && type != QMetaType::Int && type != QMetaType::LongLong) || !std::isfinite(n)
            || std::abs(n) > std::numeric_limits<float>::max()
            || (p.type == QLatin1String("int")
                && (n != std::floor(n) || n < std::numeric_limits<int>::min() || n > std::numeric_limits<int>::max())))
            return QStringLiteral("Parameter %1 needs a finite %2").arg(p.id, p.type);
    } else if (p.type == QLatin1String("bool")) {
        if (type != QMetaType::Bool)
            return QStringLiteral("Parameter %1 needs a boolean").arg(p.id);
    } else if (p.type == QLatin1String("color")) {
        if (type != QMetaType::QString || !QColor(v.toString()).isValid())
            return QStringLiteral("Parameter %1 needs a color string").arg(p.id);
    } else if (p.type == QLatin1String("image") || p.type == QLatin1String("texture")) {
        if (type != QMetaType::QString)
            return QStringLiteral("Image parameter needs a path string");
    } else
        return QStringLiteral("Unsupported parameter type: %1").arg(p.type);
    return {};
}

} // namespace

/// The registry keys packs by a UUID derived from their id; configs name them
/// by directory (normally the declared id), display name or that UUID. A
/// package's packs answer only to "<package>.<pack>", the id the package
/// loader required them to declare.
struct ShaderLibrary::PackIndex
{
    QList<ShaderInfo> packs; ///< lowest priority first
    QHash<QString, qsizetype> byRef; ///< directory name, UUID or "<package>.<pack>"
    QHash<QString, qsizetype> byName; ///< case-folded display name

    ShaderInfo find(const QString& ref) const
    {
        auto it = byRef.constFind(ref);
        if (it == byRef.constEnd()) {
            it = byName.constFind(ref.toCaseFolded());
            if (it == byName.constEnd())
                return {};
        }
        return packs.at(*it);
    }
};

ShaderLibrary::ShaderLibrary(QObject* parent)
    : ShaderLibrary(PhosphorPaths::appConfigDir(), parent)
{
}

ShaderLibrary::ShaderLibrary(const QString& configDirectory, QObject* parent)
    : QObject(parent)
    , m_userDirectory(configDirectory + QStringLiteral("/shaders"))
    , m_registry(std::make_unique<PhosphorShaders::ShaderRegistry>())
    , m_presets(std::make_unique<PhosphorShaders::ShaderPresetStore>())
    , m_curves(std::make_unique<PhosphorAnimation::CurveRegistry>())
{
    // Lowest priority first: bundled, then system, then the user's own packs.
    // A build-tree binary puts the checkout above the system packs, so that
    // an installed copy does not shadow the packs that it is testing.
    QStringList dirs;
    const QString bundled = bundledDirectory();
    const bool checkout = runningFromBuildTree();
    if (!checkout && !bundled.isEmpty()) {
        dirs << bundled;
    }
    const QStringList system = QStandardPaths::locateAll(QStandardPaths::GenericDataLocation, shaderDataSubdir(),
                                                         QStandardPaths::LocateDirectory);
    for (auto it = system.crbegin(); it != system.crend(); ++it) {
        dirs << *it;
    }
    if (checkout && !bundled.isEmpty()) {
        dirs.removeAll(bundled);
        dirs << bundled;
    }
    QDir().mkpath(m_userDirectory);
    dirs << m_userDirectory;
    dirs.removeDuplicates();
    for (const QString& d : dirs) {
        if (QDir(d).exists())
            m_baseDirectories << d;
    }
    m_presets->load(configDirectory + QStringLiteral("/shader-presets"), {PhosphorShaders::ShaderFamily::Surface});
    buildRegistry();
    // The registry watches the packs too: whichever reports an edit first
    // rebuilds, and the other finds nothing left to drop.
    connect(&m_files, &PhosphorFsLoader::WatchedFileSet::filesChanged, this, [this] {
        if (invalidate())
            Q_EMIT changed();
    });
}

ShaderLibrary::~ShaderLibrary() = default;

void ShaderLibrary::buildRegistry()
{
    // The registry cannot drop a search path, so a change of packages builds a new one.
    m_registry = std::make_unique<PhosphorShaders::ShaderRegistry>();
    // Packages first, below every base directory: the registry keeps one
    // pack for each declared id, from the last directory that has it, so a
    // package pack that declares a base pack's id can never replace it.
    // One call: each call scans every directory that the registry has, so
    // a call for each directory scanned the first ones again and again.
    QStringList directories = m_packageShaders.values();
    directories += m_baseDirectories;
    m_registry->addSearchPaths(directories, PhosphorFsLoader::LiveReload::On,
                               PhosphorFsLoader::RegistrationOrder::LowestPriorityFirst);
    seedPresets();
    reindex();
    connect(m_registry.get(), &PhosphorShaders::ShaderRegistry::shadersChanged, this, [this] {
        seedPresets();
        reindex();
        if (invalidate())
            Q_EMIT changed();
    });
}

void ShaderLibrary::reindex()
{
    auto index = std::make_unique<PackIndex>();
    auto priority = [this](const ShaderInfo& info) {
        const QString parent = QFileInfo(info.packDir).absolutePath();
        for (qsizetype i = 0; i < m_baseDirectories.size(); ++i) {
            if (QFileInfo(m_baseDirectories[i]).absoluteFilePath() == parent)
                return i;
        }
        // Package packs: their namespaced references never meet a base pack's.
        return m_baseDirectories.size();
    };
    auto packs = m_registry->availableShaders();
    std::stable_sort(packs.begin(), packs.end(), [&](const ShaderInfo& a, const ShaderInfo& b) {
        return priority(a) < priority(b);
    });
    // Later, more important packs overwrite the names that earlier ones took.
    for (const ShaderInfo& info : std::as_const(packs)) {
        const QString packaged = packagedRef(info, m_packageShaders);
        // The package loader checked its packs when the package loaded, but
        // the registry also reads a pack that was added or changed after
        // that. Only a pack that the loader would take, by its directory and
        // the id it declares, is there, also before the package loads again
        // with it. The count of packs is the loader's alone: it refuses a
        // package with too many when the new directory makes it load again.
        if (!packaged.isEmpty()
            && (!packageShaderPack(QDir(info.packDir).dirName()) || declaredId(info.packDir) != packaged))
            continue;
        const qsizetype i = index->packs.size();
        index->packs << info;
        if (!packaged.isEmpty()) {
            index->byRef.insert(packaged, i);
            continue;
        }
        index->byRef.insert(QDir(info.packDir).dirName(), i);
        index->byRef.insert(info.id, i);
        index->byName.insert(info.name.toCaseFolded(), i);
    }
    m_index = std::move(index);
}

void ShaderLibrary::setPackageShaders(const QMap<QString, QString>& directories)
{
    if (directories == m_packageShaders)
        return;
    m_packageShaders = directories;
    buildRegistry();
    m_compiled.clear();
    m_cache.clear();
    m_failed.clear();
    m_valueProblems.clear();
    m_overBudget.clear();
    Q_EMIT changed();
}

void ShaderLibrary::refreshWatches()
{
    QStringList paths;
    for (const auto& dependencies : m_dependencies)
        paths << dependencies;
    m_files.setPaths(paths);
}

bool ShaderLibrary::invalidate()
{
    bool dropped = false;
    // A pack whose files changed, or whose reference now names another pack,
    // compiles again, and every configuration of it goes with it.
    QSet<QString> stale;
    for (auto it = m_compiled.begin(); it != m_compiled.end();) {
        if (signature(it->watched) == it->signature && m_index->find(it.key()).packDir == it->packDir) {
            ++it;
            continue;
        }
        stale.insert(it.key());
        it = m_compiled.erase(it);
    }
    const auto keys = m_dependencies.keys();
    for (const QString& key : keys) {
        const QString ref = key.section(QLatin1Char('\x1f'), 0, 0);
        if (!stale.contains(ref) && signature(m_dependencies.value(key)) == m_signatures.value(key)
            && m_index->find(ref).packDir == m_resolved.value(key))
            continue;
        // Each must be dropped, whichever held it: no short circuit.
        const bool fromCache = m_cache.remove(key);
        const bool fromFailed = m_failed.remove(key);
        const bool fromBudget = m_overBudget.remove(key);
        dropped = dropped || fromCache || fromFailed || fromBudget;
        m_valueProblems.remove(key);
        m_signatures.remove(key);
    }
    return dropped;
}

QStringList ShaderLibrary::includeDirs(const QString& packDir) const
{
    QStringList dirs;
    const QString parent = QFileInfo(packDir).absolutePath();
    for (const QString& d : m_packageShaders) {
        if (QFileInfo(d).absoluteFilePath() == parent)
            dirs << d + QStringLiteral("/shared");
    }
    for (auto it = m_baseDirectories.crbegin(); it != m_baseDirectories.crend(); ++it) {
        dirs << *it + QStringLiteral("/shared");
    }
    return dirs;
}

QStringList ShaderLibrary::sharedIncludeDirs() const
{
    QStringList dirs;
    for (auto it = m_baseDirectories.crbegin(); it != m_baseDirectories.crend(); ++it)
        dirs << *it + QStringLiteral("/shared");
    return dirs;
}

QStringList ShaderLibrary::packIds() const
{
    QStringList ids;
    for (const auto& info : m_index->packs) {
        const QString packaged = packagedRef(info, m_packageShaders);
        ids << (packaged.isEmpty() ? QDir(info.packDir).dirName() : packaged);
    }
    ids.removeDuplicates();
    ids.sort();
    return ids;
}

void ShaderLibrary::seedPresets()
{
    PhosphorShaders::seedPackPresets(m_presets->registry(), PhosphorShaders::ShaderFamily::Surface,
                                     m_registry->availableShaders());
}

QVariantList ShaderLibrary::presets(const QString& ref) const
{
    const auto info = m_index->find(ref);
    QVariantList result;
    if (!info.isValid())
        return result;
    result.append(QVariantMap{{QStringLiteral("id"), QStringLiteral("@defaults")},
                              {QStringLiteral("name"), QStringLiteral("Pack defaults")},
                              {QStringLiteral("read_only"), true}});
    for (const auto& preset : m_presets->registry().presetsFor(PhosphorShaders::ShaderFamily::Surface, info.id))
        result.append(QVariantMap{{QStringLiteral("id"), preset.id},
                                  {QStringLiteral("name"), preset.name},
                                  {QStringLiteral("read_only"), preset.readOnly}});
    return result;
}
QString ShaderLibrary::presetParameters(const QString& ref, const QString& id, QVariantMap& values) const
{
    const auto info = m_index->find(ref);
    if (!info.isValid())
        return QStringLiteral("Shader has no preset metadata");
    QVariantMap candidate;
    for (const auto& p : parameters(ref)) {
        const auto metadata = p.toMap();
        if (metadata.value(QStringLiteral("supported")).toBool())
            candidate.insert(metadata.value(QStringLiteral("id")).toString(),
                             metadata.value(QStringLiteral("default")));
    }
    if (id != QLatin1String("@defaults")) {
        const auto preset = m_presets->registry().preset(PhosphorShaders::ShaderFamily::Surface, info.id, id);
        if (!preset.isValid())
            return QStringLiteral("Unknown shader preset");
        const auto resolved =
            m_presets->registry().resolveParams(PhosphorShaders::ShaderFamily::Surface, info.id, id, {});
        for (auto it = resolved.begin(); it != resolved.end(); ++it) {
            if (!candidate.contains(it.key()))
                return QStringLiteral("Preset contains an unknown or unsupported parameter");
            candidate.insert(it.key(), it.value());
        }
    }
    AfterglowRender::ShaderParameterValues packed;
    const auto error = validateParameters(ref, candidate, packed);
    if (error.isEmpty())
        values = candidate;
    return error;
}
QString ShaderLibrary::savePreset(const QString& ref, const QString& name, const QVariantMap& values,
                                  QVariantMap& result)
{
    if (name.trimmed().isEmpty() || name.size() > 128)
        return QStringLiteral("Preset name needs 1 to 128 characters");
    AfterglowRender::ShaderParameterValues packed;
    const auto error = validateParameters(ref, values, packed);
    if (!error.isEmpty())
        return error;
    const auto info = m_index->find(ref);
    // Images inside the pack are stored relative to it, so the preset still
    // works when the pack moves (a rebuilt checkout, a reinstalled package).
    QVariantMap stored = values;
    for (const auto& p : info.parameters) {
        if (p.type != QLatin1String("image") && p.type != QLatin1String("texture"))
            continue;
        const QString path = stored.value(p.id).toString();
        if (!QDir::isAbsolutePath(path))
            continue;
        const QString relative = QDir(info.packDir).relativeFilePath(path);
        if (!relative.startsWith(QLatin1String("..")))
            stored.insert(p.id, relative);
    }
    const auto directory = m_presets->directoryFor(PhosphorShaders::ShaderFamily::Surface);
    if (QDir(directory).entryList({QStringLiteral("*.json")}, QDir::Files).size() >= 128)
        return QStringLiteral("At most 128 user presets can be stored");
    PhosphorShaders::ShaderPreset preset;
    preset.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    preset.name = name.trimmed();
    preset.packId = info.id;
    preset.params = stored;
    if (!QDir().mkpath(directory))
        return QStringLiteral("Cannot create preset directory");
    QSaveFile file(directory + QLatin1Char('/') + preset.id + QStringLiteral(".json"));
    const auto bytes = QJsonDocument(preset.toJson()).toJson();
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        return QStringLiteral("Cannot save shader preset: %1").arg(file.errorString());
    m_presets->rescanNow(PhosphorShaders::ShaderFamily::Surface);
    result = {{QStringLiteral("id"), preset.id}, {QStringLiteral("name"), preset.name}};
    return {};
}

QVariantList ShaderLibrary::parameters(const QString& ref) const
{
    QVariantList result;
    for (const auto& p : m_index->find(ref).parameters) {
        const bool supported = p.slot >= 0
            && (((p.type == QLatin1String("image") || p.type == QLatin1String("texture"))
                 && p.slot < AfterglowRender::MaxShaderImages)
                || (p.type == QLatin1String("color") && p.slot < 16)
                || ((p.type == QLatin1String("float") || p.type == QLatin1String("int")
                     || p.type == QLatin1String("bool"))
                    && p.slot < 32));
        QVariantMap entry{{QStringLiteral("id"), p.id},     {QStringLiteral("name"), p.name},
                          {QStringLiteral("type"), p.type}, {QStringLiteral("default"), p.defaultValue},
                          {QStringLiteral("slot"), p.slot}, {QStringLiteral("supported"), supported},
                          {QStringLiteral("unit"), p.unit}};
        if (p.minValue.isValid())
            entry.insert(QStringLiteral("min"), p.minValue);
        if (p.maxValue.isValid())
            entry.insert(QStringLiteral("max"), p.maxValue);
        result.append(entry);
    }
    return result;
}

QString ShaderLibrary::validateParameters(const QString& ref, const QVariantMap& values,
                                          AfterglowRender::ShaderParameterValues& packed) const
{
    const auto info = m_index->find(ref);
    if (!info.isValid())
        return QStringLiteral("Shader has no parameter metadata");
    AfterglowRender::ShaderParameterValues candidate;
    for (auto it = values.begin(); it != values.end(); ++it) {
        const auto p = std::find_if(info.parameters.begin(), info.parameters.end(), [&](const auto& p) {
            return p.id == it.key();
        });
        if (p == info.parameters.end())
            return QStringLiteral("Unknown shader parameter: %1").arg(it.key());
        if (const QString problem = valueTypeProblem(*p, it.value()); !problem.isEmpty())
            return problem;
        const bool image = p->type == QLatin1String("image") || p->type == QLatin1String("texture");
        if (p->slot < 0
            || p->slot >= (image                                   ? AfterglowRender::MaxShaderImages
                               : p->type == QLatin1String("color") ? 16
                                                                   : 32))
            return QStringLiteral("Parameter has no supported uniform slot");
    }
    if (!m_registry->validateParams(info.id, values))
        return QStringLiteral("Shader parameter outside its declared range");
    const auto validated = m_registry->validateAndCoerceParams(info.id, values);
    for (const auto& p : info.parameters) {
        if (!values.contains(p.id))
            continue;
        const auto v = validated.value(p.id);
        if (p.type == QLatin1String("image") || p.type == QLatin1String("texture")) {
            // Scripts, presets and pack defaults reach only the pack's own files.
            const auto error = loadImageParameter(info.packDir, v.toString(), AbsolutePathPolicy::Reject,
                                                  candidate.images[p.slot], candidate.imagePaths[p.slot]);
            if (!error.isEmpty())
                return error;
            candidate.imageMask |= std::uint8_t(1u << p.slot);
        } else if (p.type == QLatin1String("color")) {
            const QColor c(v.toString());
            candidate.colorMask |= std::uint16_t(1u << p.slot);
            auto* out = candidate.colors.data() + p.slot * 4;
            out[0] = c.redF();
            out[1] = c.greenF();
            out[2] = c.blueF();
            out[3] = c.alphaF();
        } else {
            candidate.paramMask |= std::uint32_t(1) << p.slot;
            candidate.params[p.slot] = p.type == QLatin1String("bool") ? (v.toBool() ? 1.f : 0.f) : v.toFloat();
        }
    }
    packed = candidate;
    return {};
}

AfterglowRender::ShaderChains ShaderLibrary::build(const Refs& refs, const QVariantMap& params)
{
    AfterglowRender::ShaderChains chains;
    QSet<QString> desired;
    QSet<QString> named;
    const QStringList overview = refs.overview.isEmpty() ? QStringList{} : QStringList{refs.overview};
    const QStringList tabTransition = refs.tabTransition.isEmpty() ? QStringList{} : QStringList{refs.tabTransition};
    const QStringList paneEffects = refs.paneEffects.isEmpty() ? QStringList{} : QStringList{refs.paneEffects};
    const QStringList overlayTransition =
        refs.overlayTransition.isEmpty() ? QStringList{} : QStringList{refs.overlayTransition};
    for (const auto& chain : {refs.background, refs.text, refs.cursor, refs.pane, refs.window, overview, tabTransition,
                              paneEffects, overlayTransition})
        for (const auto& ref : chain) {
            desired.insert(cacheKey(ref, params.value(ref).toMap()));
            named.insert(ref);
        }
    // Each window builds the same chains: say what the config gets wrong once.
    if (const QString check = QString::fromUtf8(QJsonDocument::fromVariant(params).toJson(QJsonDocument::Compact))
            + QStringList(named.values()).join(QLatin1Char('\x1f'));
        check != m_paramsChecked) {
        m_paramsChecked = check;
        m_paramsProblems.clear();
        for (auto it = params.begin(); it != params.end(); ++it) {
            // SettingsStore::read() reports and drops an entry that is not an object.
            if (!named.contains(it.key()))
                m_paramsProblems << QStringLiteral(
                                        "Shaders.params.%1 names no shader in any chain, so its values apply nowhere")
                                        .arg(it.key());
        }
        for (const QString& problem : std::as_const(m_paramsProblems))
            qCWarning(lcShaders).noquote() << problem;
    }
    // Configuration changes must release old decoded assets and compiled packs.
    m_compiled.removeIf([&](const auto& item) {
        return !named.contains(item.key());
    });
    m_cache.removeIf([&](const auto& item) {
        return !desired.contains(item.key());
    });
    m_failed.removeIf([&](const auto& item) {
        return !desired.contains(item.key());
    });
    m_valueProblems.removeIf([&](const auto& item) {
        return !desired.contains(item.key());
    });
    m_dependencies.removeIf([&](const auto& item) {
        return !desired.contains(item.key());
    });
    m_signatures.removeIf([&](const auto& item) {
        return !desired.contains(item.key());
    });
    m_resolved.removeIf([&](const auto& item) {
        return !desired.contains(item.key());
    });
    // Budget pressure is transient: a new set of packs may fit, so try again.
    if (desired != m_desired) {
        m_desired = desired;
        m_overBudget.clear();
    }
    QSet<qint64> images;
    qint64 imageBytes = 0;
    auto add = [&](const QStringList& from, std::vector<AfterglowRender::ShaderProgramPtr>& to) {
        for (const QString& ref : from) {
            const QVariantMap overrides = params.value(ref).toMap();
            const QString key = cacheKey(ref, overrides);
            if (m_overBudget.contains(key))
                continue;
            if (auto p = load(ref, overrides)) {
                auto candidate = images;
                qint64 bytes = imageBytes;
                for (const auto& image : p->images())
                    if (!image.isNull() && !candidate.contains(image.cacheKey())) {
                        candidate.insert(image.cacheKey());
                        bytes += image.sizeInBytes();
                    }
                if (bytes > MaxDecodedImageBytes) {
                    qCWarning(lcShaders).noquote() << ref << ": configured images exceed the"
                                                   << (MaxDecodedImageBytes >> 20) << "MiB decoded-image budget";
                    // Not compiled again for every window and change until the set of packs changes.
                    m_cache.remove(key);
                    m_overBudget.insert(key);
                    continue;
                }
                images = std::move(candidate);
                imageBytes = bytes;
                to.push_back(std::move(p));
            }
        }
    };
    add(refs.background, chains.background);
    add(refs.text, chains.text);
    add(refs.cursor, chains.cursor);
    add(refs.pane, chains.pane);
    add(refs.window, chains.window);
    add(overview, chains.overview);
    add(tabTransition, chains.tabTransition);
    add(paneEffects, chains.paneEffects);
    add(overlayTransition, chains.overlayTransition);
    refreshWatches();
    // What the user sees in a notice: each configured pack that does not
    // draw, and why, in a line. Compile logs stay in the afterglow.shaders log.
    QStringList problems = m_paramsProblems;
    QStringList packs;
    for (const QString& key : std::as_const(m_desired)) {
        const QString ref = key.section(QLatin1Char('\x1f'), 0, 0);
        if (const auto failed = m_failed.constFind(key); failed != m_failed.constEnd()) {
            packs << QStringLiteral("shader %1: %2").arg(ref, failed->section(QLatin1Char('\n'), 0, 0).trimmed());
        } else if (m_overBudget.contains(key)) {
            packs << QStringLiteral("shader %1: its images exceed the %2 MiB decoded-image budget")
                         .arg(ref)
                         .arg(MaxDecodedImageBytes >> 20);
        }
        packs << m_valueProblems.value(key);
    }
    packs.sort();
    packs.removeDuplicates();
    problems << packs;
    if (problems != m_problems) {
        m_problems = problems;
        Q_EMIT problemsChanged(m_problems);
    }
    return chains;
}

AfterglowRender::ShaderProgramPtr ShaderLibrary::loadForPane(const QString& ref, const QVariantMap& params,
                                                             const QVariantMap& values, QString& error)
{
    if (!m_index->find(ref).isValid()) {
        error = QStringLiteral("No shader pack %1").arg(ref);
        return nullptr;
    }
    AfterglowRender::ShaderParameterValues packed;
    if (!values.isEmpty()) {
        error = validateParameters(ref, values, packed);
        if (!error.isEmpty())
            return nullptr;
    }
    // Cached as a configured pack is: the next build() drops it unless a
    // chain names it. The program that the pane holds lives on.
    auto program = load(ref, params);
    if (!program) {
        const QString failed = m_failed.value(cacheKey(ref, params));
        error = QStringLiteral("Shader pack %1 did not load: %2")
                    .arg(ref,
                         failed.isEmpty() ? QStringLiteral("see the afterglow.shaders log")
                                          : failed.section(QLatin1Char('\n'), 0, 0).trimmed());
        return nullptr;
    }
    return values.isEmpty() ? program : program->withValues(packed);
}

AfterglowRender::ShaderProgramPtr ShaderLibrary::load(const QString& ref, const QVariantMap& overrides)
{
    const QString key = cacheKey(ref, overrides);
    if (auto it = m_cache.constFind(key); it != m_cache.constEnd()) {
        return *it;
    }
    if (m_failed.contains(key)) {
        return nullptr;
    }
    auto& watched = m_dependencies[key];
    watched.clear();
    auto program = configure(key, ref, overrides, watched);
    m_signatures.insert(key, signature(watched));
    m_resolved.insert(key, m_index->find(ref).packDir);
    return program;
}

AfterglowRender::ShaderProgramPtr ShaderLibrary::configure(const QString& key, const QString& ref,
                                                           const QVariantMap& overrides, QStringList& watched)
{
    auto compiled = m_compiled.find(ref);
    if (compiled == m_compiled.end())
        compiled = m_compiled.insert(ref, compile(ref));
    watched = compiled->watched;
    m_valueProblems.remove(key);
    if (!compiled->program) {
        // compile() said why, once for the pack.
        m_failed.insert(key, compiled->error);
        return nullptr;
    }
    auto fail = [&](const QString& error) {
        qCWarning(lcShaders).noquote() << ref << ":" << error;
        m_failed.insert(key, error);
        return nullptr;
    };
    const ShaderInfo info = m_index->find(ref);
    // A default image that did not load fails the pack, unless the config names another one.
    // Images, colours and scalars number their slots apart: only an image owns an image slot.
    for (const auto& p : info.parameters) {
        if ((p.type != QLatin1String("image") && p.type != QLatin1String("texture")) || p.slot < 0
            || p.slot >= AfterglowRender::MaxShaderImages || overrides.contains(p.id))
            continue;
        if (const QString& error = compiled->imageErrors[std::size_t(p.slot)]; !error.isEmpty())
            return fail(error);
    }
    if (overrides.isEmpty()) {
        m_cache.insert(key, compiled->program);
        return compiled->program;
    }
    // Values that apply nowhere: build() lists them with the other problems.
    // The result is cached, so they are kept by key.
    QStringList notes;
    for (auto it = overrides.begin(); it != overrides.end(); ++it) {
        if (std::none_of(info.parameters.begin(), info.parameters.end(), [&](const auto& p) {
                return p.id == it.key();
            }))
            notes << QStringLiteral("Shaders.params.%1.%2: the pack has no such parameter").arg(ref, it.key());
    }
    // The same rule as for scripts and D-Bus: the type here, the range by Phosphor.
    // Each value is asked alone, so that one wrong value does not reject the others.
    // A rejected value gives the pack's default.
    QSet<QString> rejected;
    for (const auto& p : info.parameters) {
        if (p.type == QLatin1String("image") || p.type == QLatin1String("texture") || !overrides.contains(p.id))
            continue;
        const QVariant v = overrides.value(p.id);
        if (valueTypeProblem(p, v).isEmpty() && m_registry->validateParams(info.id, QVariantMap{{p.id, v}}))
            continue;
        rejected.insert(p.id);
        notes << QStringLiteral("Shaders.params.%1.%2: the pack does not accept this value, so it uses its default")
                     .arg(ref, p.id);
    }
    // The config's values over the pack's defaults, in phosphor's slot layout.
    AfterglowRender::ShaderParameterValues values;
    for (const auto& p : info.parameters) {
        if (p.slot < 0 || !overrides.contains(p.id)) {
            continue;
        }
        const QVariant v = rejected.contains(p.id) ? p.defaultValue : overrides.value(p.id);
        if (p.type == QLatin1String("image") || p.type == QLatin1String("texture")) {
            if (p.slot >= AfterglowRender::MaxShaderImages)
                continue;
            // The user's config may name any image; the pack's own default stays inside it.
            // A value that is not a path would turn into the pack's default here, read
            // as trusted, so it fails instead.
            const QVariant path = overrides.value(p.id);
            if (path.typeId() != QMetaType::QString)
                return fail(QStringLiteral("Shaders.params sets %1 to a value that is not an image path").arg(p.id));
            const auto error =
                loadImageParameter(info.packDir, path.toString(), AbsolutePathPolicy::Trust,
                                   values.images[std::size_t(p.slot)], values.imagePaths[std::size_t(p.slot)]);
            watched << values.imagePaths[std::size_t(p.slot)];
            if (!error.isEmpty())
                return fail(error);
            values.imageMask |= std::uint8_t(1u << p.slot);
        } else if (p.type == QLatin1String("color")) {
            // A colour that does not parse was rejected above and gave the pack's default.
            const QColor c(v.toString());
            if (p.slot < 16 && c.isValid()) {
                float* out = &values.colors[std::size_t(p.slot) * 4];
                out[0] = float(c.redF());
                out[1] = float(c.greenF());
                out[2] = float(c.blueF());
                out[3] = float(c.alphaF());
                values.colorMask |= std::uint16_t(1u << p.slot);
            }
        } else if (p.slot < 32) {
            values.params[std::size_t(p.slot)] =
                p.type == QLatin1String("bool") ? (v.toBool() ? 1.0f : 0.0f) : v.toFloat();
            values.paramMask |= std::uint32_t(1) << p.slot;
        }
    }
    // Only a pack that draws lists them. A pack that failed above has its one line.
    for (const QString& note : std::as_const(notes))
        qCWarning(lcShaders).noquote() << note;
    if (!notes.isEmpty())
        m_valueProblems.insert(key, notes);
    auto program = compiled->program->withValues(values);
    m_cache.insert(key, program);
    return program;
}

ShaderLibrary::Compiled ShaderLibrary::compile(const QString& ref)
{
    Compiled result;
    const ShaderInfo info = m_index->find(ref);
    result.packDir = info.packDir;
    QStringList& watched = result.watched;
    auto done = [&] {
        result.signature = signature(watched);
        return result;
    };
    auto fail = [&](const QString& error) {
        qCWarning(lcShaders).noquote() << ref << ":" << error;
        result.error = error;
        return done();
    };
    if (!info.isValid()) {
        // A package pack may be named "<package>.glsl", so only a reference
        // that names no pack is taken for a file.
        if (isFileReference(ref)) {
            return fail(QStringLiteral("shaders are packs, referenced by id: put the shader in a directory with a "
                                       "metadata.json under %1")
                            .arg(m_userDirectory));
        }
        // The list goes to the log only: in a notice it would fill the body.
        qCInfo(lcShaders).noquote() << "available shader packs:" << packIds().join(QStringLiteral(", "));
        return fail(QStringLiteral("no shader pack named \"%1\"").arg(ref));
    }
    const QStringList includes = includeDirs(info.packDir);
    AfterglowRender::ShaderProgramSource src;
    src.id = ref;
    src.directory = info.packDir;
    src.includeDirs = includes;
    watched << QDir(info.packDir).filePath(QStringLiteral("metadata.json"));
    QHash<QString, int> scalarSlots;
    for (const auto& p : info.parameters)
        if (p.slot >= 0 && p.slot < 32 && (p.type == QLatin1String("float") || p.type == QLatin1String("int")))
            scalarSlots.insert(p.id, p.slot);
    PackFiles files{info.packDir, info.sourcePath, includes, scalarSlots, watched};
    AfterglowRender::GraphSpec graph;
    if (const auto error = loadPackMetadata(files, src, graph); !error.isEmpty())
        return fail(error);
    // A pack's parameters are the uniforms of its graph: p_<id>, and u_<id>
    // as in a script graph.
    const QString preamble = PhosphorShaders::ShaderRegistry::paramPreamble(info);
    QString aliases;
    static const QRegularExpression parameter(QStringLiteral(R"(^#define p_(\w+)\b)"),
                                              QRegularExpression::MultilineOption);
    for (auto it = parameter.globalMatch(preamble); it.hasNext();)
        aliases += QStringLiteral("#define u_%1 p_%1\n").arg(it.next().captured(1));
    src.parameterPreamble = (preamble + aliases).toUtf8();
    // The pack's defaults, in phosphor's slot layout. configure() lays the config's values over them.
    const auto defaults = m_registry->validateAndCoerceParams(info.id, {});
    for (const auto& p : info.parameters) {
        if (p.slot < 0) {
            continue;
        }
        const QVariant v = defaults.value(p.id, p.defaultValue);
        if (p.type == QLatin1String("image") || p.type == QLatin1String("texture")) {
            if (p.slot >= AfterglowRender::MaxShaderImages)
                continue;
            const auto error = loadImageParameter(info.packDir, v.toString(), AbsolutePathPolicy::Reject,
                                                  src.images[p.slot], src.imagePaths[p.slot]);
            watched << src.imagePaths[p.slot];
            // The pack still compiles: a configured image in this slot can stand in for it (configure()).
            if (!error.isEmpty()) {
                result.imageErrors[std::size_t(p.slot)] = error;
                src.images[p.slot] = {};
            }
        } else if (p.type == QLatin1String("color")) {
            const QColor c(v.toString());
            if (p.slot < 16 && c.isValid()) {
                float* out = &src.colors[std::size_t(p.slot) * 4];
                out[0] = float(c.redF());
                out[1] = float(c.greenF());
                out[2] = float(c.blueF());
                out[3] = float(c.alphaF());
            }
        } else if (p.slot < 32) {
            src.params[std::size_t(p.slot)] =
                p.type == QLatin1String("bool") ? (v.toBool() ? 1.0f : 0.0f) : v.toFloat();
        }
    }

    QString error;
    auto program = AfterglowRender::ShaderProgram::compile(src, graph, &error);
    if (!program) {
        qCWarning(lcShaders).noquote() << "shader" << ref << "failed to compile:\n" << error;
        result.error = error;
        return done();
    }
    qCInfo(lcShaders).noquote() << "loaded shader" << ref
                                << (program->animated()        ? "(animated)"
                                        : program->eventAges() ? "(animated after events)"
                                                               : "");
    result.program = std::move(program);
    return done();
}

} // namespace Afterglow
