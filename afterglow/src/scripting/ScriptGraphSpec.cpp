// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ScriptGraphSpec.h"

#include <QColor>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <optional>

namespace Afterglow {

namespace {

using AfterglowRender::GraphPass;

bool isNumber(const QVariant& v)
{
    return v.typeId() == QMetaType::Double || v.typeId() == QMetaType::Int || v.typeId() == QMetaType::LongLong;
}

/// A table of the script: a map, or an empty table, which has no array part.
std::optional<QVariantMap> table(const QVariant& v)
{
    if (v.typeId() == QMetaType::QVariantMap)
        return v.toMap();
    return std::nullopt;
}

/// A list of the script. An empty table arrives as an empty map.
std::optional<QVariantList> list(const QVariant& v)
{
    if (v.typeId() == QMetaType::QVariantList)
        return v.toList();
    if (v.typeId() == QMetaType::QVariantMap && v.toMap().isEmpty())
        return QVariantList{};
    return std::nullopt;
}

/// Refuses a key of @p object that is not in @p known, with @p what in the message.
QString unknownKey(const QVariantMap& object, std::initializer_list<const char*> known, const QString& what)
{
    for (auto it = object.cbegin(); it != object.cend(); ++it)
        if (std::none_of(known.begin(), known.end(), [&](const char* key) {
                return it.key() == QLatin1String(key);
            }))
            return QStringLiteral("unknown %1 field %2").arg(what, it.key().left(64));
    return {};
}

/// A whole number in [@p low, @p high], or @p fallback when @p value is absent.
bool readInteger(const QVariant& value, double low, double high, double fallback, double& out)
{
    if (!value.isValid()) {
        out = fallback;
        return true;
    }
    const double n = value.toDouble();
    if (!isNumber(value) || !std::isfinite(n) || n < low || n > high || n != std::floor(n))
        return false;
    out = n;
    return true;
}

/// A list of 1 to 3 whole numbers of at least 1: x, then y and z, which are 1 when absent.
bool readAxes(const QVariant& value, std::array<std::uint32_t, 3>& out)
{
    const auto axes = list(value);
    if (!axes || axes->isEmpty() || axes->size() > 3)
        return false;
    out = {1, 1, 1};
    for (qsizetype axis = 0; axis < axes->size(); ++axis) {
        double n = 0;
        if (!readInteger(axes->at(axis), 1, std::numeric_limits<std::uint32_t>::max(), 1, n))
            return false;
        out[std::size_t(axis)] = std::uint32_t(n);
    }
    return true;
}

/// A list of names, each a string.
bool readNames(const QVariant& value, QStringList& out)
{
    if (!value.isValid())
        return true;
    const auto names = list(value);
    if (!names)
        return false;
    for (const QVariant& name : *names) {
        if (name.typeId() != QMetaType::QString)
            return false;
        out << name.toString();
    }
    return true;
}

/// GLSL text: a string, as UTF-8.
bool readCode(const QVariant& value, QByteArray& out)
{
    if (value.typeId() != QMetaType::QString)
        return false;
    out = value.toString().toUtf8();
    return true;
}

/// A color string, as shader parameters take it, into straight RGBA from 0 to 1.
bool readColor(const QVariant& value, std::array<float, 4>& out)
{
    if (value.typeId() != QMetaType::QString)
        return false;
    const QColor color(value.toString());
    if (!color.isValid())
        return false;
    out = {float(color.redF()), float(color.greenF()), float(color.blueF()), float(color.alphaF())};
    return true;
}

QString readUniform(const QVariant& value, AfterglowRender::GraphUniform& uniform)
{
    using Type = AfterglowRender::GraphUniform::Type;
    const auto object = table(value);
    if (!object)
        return QStringLiteral("must be a table");
    if (auto error = unknownKey(*object, {"type", "default", "min", "max", "label"}, QStringLiteral("uniform"));
        !error.isEmpty())
        return error;
    const QString type = object->value(QStringLiteral("type")).toString();
    if (type == QLatin1String("float"))
        uniform.type = Type::Float;
    else if (type == QLatin1String("int"))
        uniform.type = Type::Int;
    else if (type == QLatin1String("bool"))
        uniform.type = Type::Bool;
    else if (type == QLatin1String("color"))
        uniform.type = Type::Color;
    else
        return QStringLiteral("type is \"float\", \"int\", \"bool\" or \"color\"");
    const QVariant fallback = object->value(QStringLiteral("default"));
    switch (uniform.type) {
    case Type::Float:
    case Type::Int: {
        const double n = fallback.toDouble();
        if (!isNumber(fallback) || !std::isfinite(n) || std::abs(n) > std::numeric_limits<float>::max()
            || (uniform.type == Type::Int && n != std::floor(n)))
            return QStringLiteral("default is a %1")
                .arg(uniform.type == Type::Int ? QStringLiteral("whole number") : QStringLiteral("number"));
        uniform.value[0] = float(n);
        for (const char* key : {"min", "max"}) {
            const QVariant limit = object->value(QLatin1String(key));
            if (!limit.isValid())
                continue;
            const double l = limit.toDouble();
            if (!isNumber(limit) || !std::isfinite(l) || std::abs(l) > std::numeric_limits<float>::max())
                return QStringLiteral("%1 is a number").arg(QLatin1String(key));
            (key[1] == 'i' ? uniform.min : uniform.max) = float(l);
        }
        break;
    }
    case Type::Bool:
        if (fallback.typeId() != QMetaType::Bool)
            return QStringLiteral("default is true or false");
        uniform.value[0] = fallback.toBool() ? 1.0f : 0.0f;
        break;
    case Type::Color:
        if (!readColor(fallback, uniform.value))
            return QStringLiteral("default is a color, such as \"#22d3ee\"");
        break;
    }
    if (uniform.type != Type::Float && uniform.type != Type::Int
        && (object->contains(QStringLiteral("min")) || object->contains(QStringLiteral("max"))))
        return QStringLiteral("a %1 uniform has no min or max").arg(type);
    const QVariant label = object->value(QStringLiteral("label"));
    if (label.isValid() && (label.typeId() != QMetaType::QString || label.toString().size() > 64))
        return QStringLiteral("label is a string of at most 64 characters");
    uniform.label = label.toString();
    return {};
}

QString readTarget(const QVariant& value, AfterglowRender::GraphTarget& target)
{
    const auto object = table(value);
    if (!object)
        return QStringLiteral("must be a table");
    if (auto error = unknownKey(*object, {"size", "scale", "format", "filter", "wrap", "feedback", "samples"},
                                QStringLiteral("target"));
        !error.isEmpty())
        return error;
    if (const QVariant size = object->value(QStringLiteral("size")); size.isValid()) {
        const auto sides = list(size);
        double width = 0, height = 0;
        if (!sides || sides->size() != 2 || !readInteger(sides->at(0), 1, 65536, 0, width)
            || !readInteger(sides->at(1), 1, 65536, 0, height))
            return QStringLiteral("size is {width, height} in pixels");
        target.size = QSize(int(width), int(height));
    }
    if (const QVariant scale = object->value(QStringLiteral("scale")); scale.isValid()) {
        if (!isNumber(scale) || !std::isfinite(scale.toDouble()))
            return QStringLiteral("scale is a number");
        target.scale = float(scale.toDouble());
    }
    const auto choice = [&](const char* key, std::initializer_list<const char*> values, const char* fallback,
                            QString& out) {
        const QVariant v = object->value(QLatin1String(key));
        if (v.isValid() && v.typeId() != QMetaType::QString)
            return false;
        out = v.isValid() ? v.toString() : QLatin1String(fallback);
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
    const QVariant feedback = object->value(QStringLiteral("feedback"));
    if (feedback.isValid() && feedback.typeId() != QMetaType::Bool)
        return QStringLiteral("feedback is true or false");
    target.feedback = feedback.toBool();
    double samples = 1;
    if (!readInteger(object->value(QStringLiteral("samples")), 1, 8, 1, samples))
        return QStringLiteral("samples is 1, 2, 4 or 8");
    target.samples = int(samples);
    return {};
}

QString readBuffer(const QVariant& value, AfterglowRender::GraphBuffer& buffer)
{
    const auto object = table(value);
    if (!object)
        return QStringLiteral("must be a table");
    if (auto error = unknownKey(*object, {"bytes", "layout", "clear", "readback"}, QStringLiteral("buffer"));
        !error.isEmpty())
        return error;
    double bytes = 0;
    if (!readInteger(object->value(QStringLiteral("bytes")), 1, std::numeric_limits<std::uint32_t>::max(), 0, bytes)
        || bytes == 0)
        return QStringLiteral("bytes is the size in bytes, a whole number");
    buffer.bytes = std::uint32_t(bytes);
    if (!readCode(object->value(QStringLiteral("layout")), buffer.layout))
        return QStringLiteral("layout is the members of a std430 block, as a string");
    const QVariant clear = object->value(QStringLiteral("clear"));
    if (clear.isValid() && clear != QStringLiteral("never") && clear != QStringLiteral("frame"))
        return QStringLiteral("clear is \"never\" or \"frame\"");
    buffer.clearEachFrame = clear == QStringLiteral("frame");
    // GraphProgram::validate() checks the limit and the size of the buffer.
    double readback = 0;
    if (!readInteger(object->value(QStringLiteral("readback")), 0, std::numeric_limits<std::uint32_t>::max(), 0,
                     readback))
        return QStringLiteral("readback is the bytes from offset 0 that on_graph_frame gets, a whole number");
    buffer.readback = std::uint32_t(readback);
    return {};
}

/// A graph input: {kind = "terminal"}, or {kind = "target", name = ..., previous = ...}.
QString readInput(const QVariant& value, AfterglowRender::GraphInput& input)
{
    const auto object = table(value);
    if (!object)
        return QStringLiteral("an input must be a table");
    if (auto error = unknownKey(*object, {"kind", "name", "previous"}, QStringLiteral("input")); !error.isEmpty())
        return error;
    const QVariant kind = object->value(QStringLiteral("kind"));
    const QVariant name = object->value(QStringLiteral("name"));
    const QVariant previous = object->value(QStringLiteral("previous"));
    if (kind == QStringLiteral("terminal")) {
        if (name.isValid() || previous.isValid())
            return QStringLiteral("a terminal input has no name and no previous");
        input = {};
        return {};
    }
    if (kind != QStringLiteral("target") || name.typeId() != QMetaType::QString
        || (previous.isValid() && previous.typeId() != QMetaType::Bool))
        return QStringLiteral("an input is afterglow.graph_input.terminal(), .target(name) or .previous(name)");
    input.kind = AfterglowRender::GraphInput::Kind::Target;
    input.target = name.toString();
    input.previous = previous.toBool();
    return {};
}

QString readPass(const QVariant& value, GraphPass& pass)
{
    const auto object = table(value);
    if (!object)
        return QStringLiteral("A pass must be a table");
    pass.name = object->value(QStringLiteral("name")).toString();
    const QString name = pass.name.isEmpty() ? QStringLiteral("(no name)") : pass.name.left(32);
    const auto failed = [&](const QString& error) {
        return QStringLiteral("Pass %1: %2").arg(name, error);
    };
    if (object->value(QStringLiteral("name")).typeId() != QMetaType::QString)
        return failed(QStringLiteral("name is a string"));
    if (auto error = unknownKey(*object,
                                {"name", "kind", "code", "vertex", "vertex_count", "instances", "invocations",
                                 "local_size", "inputs", "output", "aux_output", "quad_vertex", "reads", "writes"},
                                QStringLiteral("pass"));
        !error.isEmpty())
        return failed(error);
    const QString kind = object->value(QStringLiteral("kind")).toString();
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
    // The fields of the other kinds of pass.
    for (const auto& [key, allowed] :
         {std::pair{"vertex", mesh}, std::pair{"vertex_count", mesh}, std::pair{"instances", mesh},
          std::pair{"invocations", compute}, std::pair{"local_size", compute}, std::pair{"writes", compute},
          std::pair{"output", !compute}, std::pair{"aux_output", !compute}, std::pair{"quad_vertex", !compute}})
        if (!allowed && object->contains(QLatin1String(key)))
            return failed(QStringLiteral("a %1 pass has no %2").arg(kind, QLatin1String(key)));
    if (!readCode(object->value(QStringLiteral("code")), pass.code))
        return failed(compute ? QStringLiteral("code is a string that defines pCompute(id)")
                              : QStringLiteral("code is a string that defines pTerminal(uv)"));
    if (const QVariant quad = object->value(QStringLiteral("quad_vertex"));
        quad.isValid() && !readCode(quad, pass.quadVertex))
        return failed(QStringLiteral("quad_vertex is a string that defines pVertex(uv)"));
    if (mesh) {
        if (!readCode(object->value(QStringLiteral("vertex")), pass.vertex))
            return failed(QStringLiteral("a mesh pass needs vertex, a string that defines pMesh()"));
        double count = 0, instances = 1;
        if (!readInteger(object->value(QStringLiteral("vertex_count")), 1, 3 * 1024 * 1024, 0, count) || count == 0)
            return failed(QStringLiteral("a mesh pass needs vertex_count, a whole number"));
        if (!readInteger(object->value(QStringLiteral("instances")), 1, 3 * 1024 * 1024, 1, instances))
            return failed(QStringLiteral("instances is a whole number, at least 1"));
        pass.vertexCount = int(count);
        pass.instances = int(instances);
    }
    if (compute) {
        if (!readAxes(object->value(QStringLiteral("invocations")), pass.invocations))
            return failed(QStringLiteral("a compute pass needs invocations: {x, y, z}, whole numbers, at least 1"));
        if (const QVariant local = object->value(QStringLiteral("local_size"));
            local.isValid() && !readAxes(local, pass.localSize))
            return failed(QStringLiteral("local_size is {x, y, z}, whole numbers, at least 1"));
    }
    if (const QVariant inputs = object->value(QStringLiteral("inputs")); inputs.isValid()) {
        const auto map = table(inputs);
        if (!map)
            return failed(QStringLiteral("inputs is a table of inputs by name"));
        for (auto it = map->cbegin(); it != map->cend(); ++it) {
            AfterglowRender::GraphInput input;
            if (const QString error = readInput(it.value(), input); !error.isEmpty())
                return failed(QStringLiteral("input %1: %2").arg(it.key().left(32), error));
            pass.inputs[it.key()] = input;
        }
    }
    for (const auto& [key, out] : {std::pair{"output", &pass.output}, std::pair{"aux_output", &pass.auxOutput}}) {
        const QVariant v = object->value(QLatin1String(key));
        if (v.isValid() && v.typeId() != QMetaType::QString)
            return failed(QStringLiteral("%1 is the name of a target").arg(QLatin1String(key)));
        *out = v.toString();
    }
    if (!readNames(object->value(QStringLiteral("reads")), pass.reads)
        || !readNames(object->value(QStringLiteral("writes")), pass.writes))
        return failed(QStringLiteral("reads and writes are lists of buffer names"));
    return {};
}

/// The entries of a table by name, read by @p read into @p out.
template<typename T, typename Read>
QString readNamed(const QVariantMap& spec, const char* key, std::map<QString, T>& out, Read read)
{
    const QVariant value = spec.value(QLatin1String(key));
    if (!value.isValid())
        return {};
    const auto map = table(value);
    if (!map)
        return QStringLiteral("%1 is a table by name").arg(QLatin1String(key));
    for (auto it = map->cbegin(); it != map->cend(); ++it)
        if (const QString error = read(it.value(), out[it.key()]); !error.isEmpty())
            return QStringLiteral("%1 %2: %3").arg(QLatin1String(key), it.key().left(64), error);
    return {};
}

} // namespace

QString readScriptGraph(const QVariant& value, ScriptGraphSpec& out)
{
    const auto spec = table(value);
    if (!spec)
        return QStringLiteral("A graph spec must be a table");
    if (auto error = unknownKey(
            *spec, {"chain", "window_background", "includes", "uniforms", "targets", "buffers", "passes", "frame_rate"},
            QStringLiteral("graph"));
        !error.isEmpty())
        return error;
    if (const QVariant rate = spec->value(QStringLiteral("frame_rate")); rate.isValid()) {
        const double n = rate.toDouble();
        if (!isNumber(rate) || !std::isfinite(n) || n < 0 || n > MaxGraphFrameRate)
            return QStringLiteral("frame_rate is the on_graph_frame calls each second, 0 to %1").arg(MaxGraphFrameRate);
        out.frameRate = n;
    }
    const QVariant chain = spec->value(QStringLiteral("chain"), QStringLiteral("text"));
    if (chain != QStringLiteral("background") && chain != QStringLiteral("text") && chain != QStringLiteral("cursor")
        && chain != QStringLiteral("pane") && chain != QStringLiteral("window"))
        return QStringLiteral("A graph goes in the background, text, cursor, pane or window chain");
    out.chain = chain.toString();
    AfterglowRender::GraphSpec& graph = out.spec;
    // One graph for the whole window, in the background chain of each pane.
    if (const QVariant windowBackground = spec->value(QStringLiteral("window_background"));
        windowBackground.isValid()) {
        if (windowBackground.typeId() != QMetaType::Bool)
            return QStringLiteral("window_background is a boolean");
        if (windowBackground.toBool() && out.chain != QLatin1String("background"))
            return QStringLiteral("window_background needs chain \"background\"");
        graph.windowBackground = windowBackground.toBool();
    }
    if (QString error = readNamed(*spec, "includes", graph.includes,
                                  [](const QVariant& code, QByteArray& to) {
                                      return readCode(code, to) ? QString()
                                                                : QStringLiteral("must be a string of GLSL");
                                  });
        !error.isEmpty())
        return error;
    if (QString error = readNamed(*spec, "uniforms", graph.uniforms, readUniform); !error.isEmpty())
        return error;
    if (QString error = readNamed(*spec, "targets", graph.targets, readTarget); !error.isEmpty())
        return error;
    if (QString error = readNamed(*spec, "buffers", graph.buffers, readBuffer); !error.isEmpty())
        return error;
    const auto passes = list(spec->value(QStringLiteral("passes")));
    if (!passes || passes->isEmpty())
        return QStringLiteral("A graph needs passes: a list of 1 to %1 passes")
            .arg(AfterglowRender::GraphLimits::Passes);
    if (passes->size() > AfterglowRender::GraphLimits::Passes)
        return QStringLiteral("A graph has 1 to %1 passes").arg(AfterglowRender::GraphLimits::Passes);
    for (const QVariant& entry : *passes) {
        GraphPass pass;
        if (QString error = readPass(entry, pass); !error.isEmpty())
            return error;
        graph.passes.push_back(std::move(pass));
    }
    return {};
}

QVariantList graphParameters(const AfterglowRender::GraphSpec& spec)
{
    using Type = AfterglowRender::GraphUniform::Type;
    QVariantList result;
    int number = 0, color = 0;
    for (const auto& [name, uniform] : spec.uniforms) {
        const bool isColor = uniform.type == Type::Color;
        const int slot = isColor ? color++ : number++;
        QVariant fallback;
        QString type;
        switch (uniform.type) {
        case Type::Float:
            type = QStringLiteral("float");
            fallback = double(uniform.value[0]);
            break;
        case Type::Int:
            type = QStringLiteral("int");
            fallback = qint64(std::lround(uniform.value[0]));
            break;
        case Type::Bool:
            type = QStringLiteral("bool");
            fallback = uniform.value[0] != 0.0f;
            break;
        case Type::Color:
            type = QStringLiteral("color");
            fallback = QColor::fromRgbF(uniform.value[0], uniform.value[1], uniform.value[2], uniform.value[3])
                           .name(QColor::HexArgb);
            break;
        }
        QVariantMap entry{{QStringLiteral("id"), name},
                          {QStringLiteral("name"), uniform.label.isEmpty() ? name : uniform.label},
                          {QStringLiteral("type"), type},
                          {QStringLiteral("default"), fallback},
                          {QStringLiteral("slot"), slot},
                          {QStringLiteral("supported"), slot < (isColor ? 16 : 32)},
                          {QStringLiteral("unit"), QString()}};
        if (uniform.min)
            entry.insert(QStringLiteral("min"), double(*uniform.min));
        if (uniform.max)
            entry.insert(QStringLiteral("max"), double(*uniform.max));
        result.append(entry);
    }
    return result;
}

} // namespace Afterglow
