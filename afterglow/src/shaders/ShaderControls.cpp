// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ShaderControls.h"
#include <QSet>
#include <QColor>
#include <PhosphorAnimation/CurveRegistry.h>
#include <QUuid>
#include <AfterglowRender/GraphProgram.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace Afterglow {
namespace {
/// The documented names, or any Phosphor curve spec ("0.2,0,0,1", "spring:20,1").
std::shared_ptr<const PhosphorAnimation::Curve> transitionCurve(const PhosphorAnimation::CurveRegistry& curves,
                                                                const QString& name)
{
    if (name == QLatin1String("linear"))
        return curves.tryCreate(QStringLiteral("0,0,1,1"));
    if (name == QLatin1String("ease-in-out"))
        return curves.tryCreate(QStringLiteral("0.42,0,0.58,1"));
    if (name == QLatin1String("spring"))
        return curves.tryCreate(QStringLiteral("spring:12,1"));
    return curves.tryCreate(name);
}

/// Checks @p values against the uniforms of a script render graph, in the
/// form of ShaderLibrary::parameters() (graphParameters()), as
/// ShaderLibrary::validateParameters() checks the parameters of a pack.
QString validateGraphValues(const QVariantList& parameters, const QVariantMap& values,
                            AfterglowRender::ShaderParameterValues& packed)
{
    AfterglowRender::ShaderParameterValues candidate;
    for (auto it = values.begin(); it != values.end(); ++it) {
        const auto found = std::find_if(parameters.begin(), parameters.end(), [&](const QVariant& p) {
            return p.toMap().value(QStringLiteral("id")) == it.key();
        });
        if (found == parameters.end())
            return QStringLiteral("Unknown shader parameter: %1").arg(it.key());
        const QVariantMap p = found->toMap();
        const QString type = p.value(QStringLiteral("type")).toString();
        const int slot = p.value(QStringLiteral("slot")).toInt();
        const QVariant& v = it.value();
        const int id = v.metaType().id();
        if (type == QLatin1String("color")) {
            const QColor c(v.toString());
            if (id != QMetaType::QString || !c.isValid())
                return QStringLiteral("Parameter %1 needs a color string").arg(it.key());
            candidate.colorMask |= std::uint16_t(1u << slot);
            float* out = candidate.colors.data() + slot * 4;
            out[0] = float(c.redF());
            out[1] = float(c.greenF());
            out[2] = float(c.blueF());
            out[3] = float(c.alphaF());
            continue;
        }
        float value = 0;
        if (type == QLatin1String("bool")) {
            if (id != QMetaType::Bool)
                return QStringLiteral("Parameter %1 needs a boolean").arg(it.key());
            value = v.toBool() ? 1.0f : 0.0f;
        } else {
            const double n = v.toDouble();
            if ((id != QMetaType::Double && id != QMetaType::Int && id != QMetaType::LongLong) || !std::isfinite(n)
                || std::abs(n) > std::numeric_limits<float>::max()
                || (type == QLatin1String("int") && n != std::floor(n)))
                return QStringLiteral("Parameter %1 needs a finite %2").arg(it.key(), type);
            if ((p.contains(QStringLiteral("min")) && n < p.value(QStringLiteral("min")).toDouble())
                || (p.contains(QStringLiteral("max")) && n > p.value(QStringLiteral("max")).toDouble()))
                return QStringLiteral("Shader parameter outside its declared range");
            value = float(n);
        }
        candidate.paramMask |= std::uint32_t(1) << slot;
        candidate.params[std::size_t(slot)] = value;
    }
    packed = candidate;
    return {};
}
/// The values of @p values for the uniforms @p before, moved to the slots
/// of the uniforms @p after with the same name and type (graph_update). A
/// number is clamped into its new range. @p discrete: the bits of the
/// number slots that jump in a transition, moved with them.
AfterglowRender::ShaderParameterValues moveGraphValues(const AfterglowRender::ShaderParameterValues& values,
                                                       const QVariantList& before, const QVariantList& after,
                                                       std::uint32_t* discrete = nullptr)
{
    AfterglowRender::ShaderParameterValues moved;
    std::uint32_t jumps = 0;
    for (const QVariant& item : before) {
        const QVariantMap from = item.toMap();
        const QString type = from.value(QStringLiteral("type")).toString();
        const int slot = from.value(QStringLiteral("slot")).toInt();
        const bool color = type == QLatin1String("color");
        if (slot < 0
            || (color ? slot >= 16 || !(values.colorMask & (1u << slot))
                      : slot >= 32 || !(values.paramMask & (std::uint32_t(1) << slot))))
            continue;
        const auto found = std::find_if(after.begin(), after.end(), [&](const QVariant& p) {
            const QVariantMap to = p.toMap();
            return to.value(QStringLiteral("id")) == from.value(QStringLiteral("id"))
                && to.value(QStringLiteral("type")) == type;
        });
        if (found == after.end())
            continue;
        const QVariantMap to = found->toMap();
        const int target = to.value(QStringLiteral("slot")).toInt();
        if (color) {
            if (target < 0 || target >= 16)
                continue;
            std::copy_n(values.colors.begin() + slot * 4, 4, moved.colors.begin() + target * 4);
            moved.colorMask |= std::uint16_t(1u << target);
            continue;
        }
        if (target < 0 || target >= 32)
            continue;
        double value = values.params[std::size_t(slot)];
        if (to.contains(QStringLiteral("min")))
            value = std::max(value, to.value(QStringLiteral("min")).toDouble());
        if (to.contains(QStringLiteral("max")))
            value = std::min(value, to.value(QStringLiteral("max")).toDouble());
        moved.params[std::size_t(target)] = float(value);
        moved.paramMask |= std::uint32_t(1) << target;
        if (discrete && (*discrete & (std::uint32_t(1) << slot)))
            jumps |= std::uint32_t(1) << target;
    }
    if (discrete)
        *discrete = jumps;
    return moved;
}
} // namespace

bool ShaderControls::advance()
{
    bool active = false;
    for (auto& item : m_overrides) {
        if (!item.transition)
            continue;
        auto& t = *item.transition;
        t.progress.advance();
        const double progress = std::clamp(double(t.progress.value()), 0.0, 1.0);
        item.packed = t.target;
        if (t.progress.isAnimating()) {
            item.packed.images = t.from.images;
            item.packed.imagePaths = t.from.imagePaths;
        }
        for (int i = 0; i < 32; ++i) {
            if (!(t.target.paramMask & (std::uint32_t(1) << i)))
                continue;
            item.packed.params[i] = (t.discrete & (std::uint32_t(1) << i))
                ? (t.progress.isAnimating() ? t.from.params[i] : t.target.params[i])
                : float(std::lerp(double(t.from.params[i]), double(t.target.params[i]), progress));
        }
        for (int i = 0; i < 16; ++i) {
            if (!(t.target.colorMask & (1u << i)))
                continue;
            const float* a = t.from.colors.data() + i * 4;
            const float* b = t.target.colors.data() + i * 4;
            const auto color = PhosphorAnimation::Interpolate<QColor>::lerp(
                QColor::fromRgbF(a[0], a[1], a[2], a[3]), QColor::fromRgbF(b[0], b[1], b[2], b[3]), progress);
            float* out = item.packed.colors.data() + i * 4;
            out[0] = color.redF();
            out[1] = color.greenF();
            out[2] = color.blueF();
            out[3] = color.alphaF();
        }
        if (t.progress.isAnimating())
            active = true;
        else {
            item.packed = t.target;
            item.transition.reset();
        }
    }
    return active;
}

void ShaderControls::rebuild(AfterglowRender::ShaderChains& chains)
{
    m_instances.clear();
    m_overrides.clear();
    const auto generation = QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto add = [&](auto& chain, const QString& layer) {
        int index = 0;
        for (auto& program : chain) {
            program =
                program->instance(generation + QLatin1Char(':') + layer + QLatin1Char(':') + QString::number(++index));
            m_instances.append({program, layer, m_library.parameters(program->id())});
        }
    };
    add(chains.background, QStringLiteral("background"));
    add(chains.text, QStringLiteral("text"));
    add(chains.cursor, QStringLiteral("cursor"));
    add(chains.pane, QStringLiteral("pane"));
    add(chains.window, QStringLiteral("window"));
    // A push keeps its instance: a script that holds the ID can still release it.
    for (const Push& push : std::as_const(m_pushes)) {
        const std::uint64_t graph = graphId(*push.program);
        m_instances.append({push.program, push.chain,
                            graph ? push.parameters : m_library.parameters(push.program->id()), push.pane, graph});
    }
}

AfterglowRender::ShaderParameterMap ShaderControls::values(quint32 pane) const
{
    AfterglowRender::ShaderParameterMap result;
    for (const auto& item : m_overrides)
        if (item.pane == pane || item.pane == 0)
            result[item.instance].merge(item.packed);
    return result;
}

QVariantList ShaderControls::describe(quint32 pane) const
{
    QVariantList result;
    const auto overrides = values(pane);
    for (const auto& instance : m_instances) {
        if (instance.pane != 0 && instance.pane != pane)
            continue;
        const auto& program = *instance.program;
        PhosphorShaders::BaseUniforms u{};
        std::memcpy(u.customParams, program.params().data(), sizeof u.customParams);
        std::memcpy(u.customColors, program.colors().data(), sizeof u.customColors);
        overrides.value(program.instanceId()).apply(u);
        QVariantMap effective;
        for (const auto& parameter : instance.parameters) {
            const auto p = parameter.toMap();
            if (!p.value(QStringLiteral("supported")).toBool())
                continue;
            const int slot = p.value(QStringLiteral("slot")).toInt();
            const auto type = p.value(QStringLiteral("type")).toString();
            QVariant value;
            if (type == QLatin1String("image") || type == QLatin1String("texture")) {
                const auto packed = overrides.value(program.instanceId());
                value = packed.imageMask & (1u << slot) ? packed.imagePaths[slot] : program.imagePaths()[slot];
            } else if (type == QLatin1String("color")) {
                const float* c = u.customColors[slot];
                value = QColor::fromRgbF(c[0], c[1], c[2], c[3]).name(QColor::HexArgb);
            } else if (type == QLatin1String("bool"))
                value = bool(u.customParams[slot / 4][slot % 4]);
            else {
                double number = u.customParams[slot / 4][slot % 4];
                if (p.contains(QStringLiteral("min")))
                    number = std::max(number, p.value(QStringLiteral("min")).toDouble());
                if (p.contains(QStringLiteral("max")))
                    number = std::min(number, p.value(QStringLiteral("max")).toDouble());
                value = number;
            }
            effective.insert(p.value(QStringLiteral("id")).toString(), value);
        }
        QVariantMap entry{{QStringLiteral("instance"), program.instanceId()},
                          {QStringLiteral("shader"), program.id()},
                          {QStringLiteral("kind"), instance.graph ? QStringLiteral("graph") : QStringLiteral("pack")},
                          {QStringLiteral("layer"), instance.layer},
                          {QStringLiteral("parameters"), instance.parameters},
                          {QStringLiteral("values"), effective}};
        if (instance.graph)
            entry.insert(QStringLiteral("graph"), qulonglong(instance.graph));
        result.append(entry);
    }
    return result;
}

QString ShaderControls::update(const QString& owner, const QList<quint32>& panes, const QString& id,
                               const QString& scope, const QVariantMap& values, const QVariantMap& transition)
{
    const auto instance = std::find_if(m_instances.begin(), m_instances.end(), [&](const auto& i) {
        return i.program->instanceId() == id;
    });
    if (instance == m_instances.end())
        return QStringLiteral("Shader instance expired or belongs to another window. Query shaders again");
    if (scope != QLatin1String("pane") && scope != QLatin1String("tab") && scope != QLatin1String("window"))
        return QStringLiteral("Shader scope must be pane, tab or window");
    if (panes.isEmpty() || panes.size() > 128 || panes.contains(0))
        return QStringLiteral("Shader update needs 1 to 128 live panes");
    // A window graph of a script runs for the window, as the window chain does.
    const bool window = instance->layer == QLatin1String("window") || (instance->graph && instance->pane == 0);
    if (window && scope != QLatin1String("window"))
        return QStringLiteral("Window shader instances require window scope");
    // A pushed instance runs on its own pane only: the scope reaches no other.
    if (instance->pane != 0 && !panes.contains(instance->pane))
        return QStringLiteral("The pushed shader instance belongs to another pane");
    AfterglowRender::ShaderParameterValues packed;
    if (!values.isEmpty()) {
        const auto error = instance->graph ? validateGraphValues(instance->parameters, values, packed)
                                           : m_library.validateParameters(instance->program->id(), values, packed);
        if (!error.isEmpty())
            return error;
    }
    const auto durationValue = transition.value(QStringLiteral("duration_ms"), 0.0);
    const double duration = durationValue.toDouble();
    if ((durationValue.metaType().id() != QMetaType::Double && durationValue.metaType().id() != QMetaType::Int
         && durationValue.metaType().id() != QMetaType::LongLong)
        || !std::isfinite(duration) || duration < 0 || duration > 60000)
        return QStringLiteral("Transition needs duration_ms between 0 and 60000");
    const auto curve = transitionCurve(
        m_library.curves(), transition.value(QStringLiteral("curve"), QStringLiteral("ease-in-out")).toString());
    if (!curve)
        return QStringLiteral("Unknown transition curve");
    // Float parameters must stay between their endpoints.
    if (curve->overshoots())
        return QStringLiteral("Transition curves must not overshoot");
    for (auto it = transition.begin(); it != transition.end(); ++it)
        if (it.key() != QLatin1String("duration_ms") && it.key() != QLatin1String("curve"))
            return QStringLiteral("Unknown transition option");
    if (duration > 0 && !m_clock)
        return QStringLiteral("No animation clock");
    const auto targets = window ? QList<quint32>{0} : instance->pane != 0 ? QList<quint32>{instance->pane} : panes;
    auto matches = [&](const auto& item) {
        return item.owner == owner && item.instance == id && targets.contains(item.pane);
    };
    const auto removed = std::count_if(m_overrides.begin(), m_overrides.end(), matches);
    if (!values.isEmpty() && m_overrides.size() - removed + targets.size() > 4096)
        return QStringLiteral("Too many shader overrides");
    // Advance once before taking starts; retargeting preserves the visible position.
    advance();
    QList<Override> replacements;
    if (!values.isEmpty())
        for (auto pane : targets) {
            Override item{owner, pane, id, packed, {}};
            if (duration > 0) {
                auto t = std::make_shared<Transition>();
                t->from.params = instance->program->params();
                t->from.colors = instance->program->colors();
                t->from.images = instance->program->images();
                t->from.imagePaths = instance->program->imagePaths();
                t->from.merge(this->values(pane).value(id));
                t->from.paramMask = packed.paramMask;
                t->from.colorMask = packed.colorMask;
                t->from.imageMask = packed.imageMask;
                t->target = packed;
                for (const auto& metadata : instance->parameters) {
                    const auto p = metadata.toMap();
                    const int slot = p.value(QStringLiteral("slot")).toInt();
                    if (slot >= 0 && slot < 32
                        && (p.value(QStringLiteral("type")) == QLatin1String("bool")
                            || p.value(QStringLiteral("type")) == QLatin1String("int")))
                        t->discrete |= std::uint32_t(1) << slot;
                }
                PhosphorAnimation::MotionSpec<qreal> spec;
                spec.clock = m_clock;
                spec.profile.duration = duration;
                spec.maxLifetimeMs = int(std::ceil(duration));
                spec.profile.curve = curve;
                t->progress.start(0.0, 1.0, spec);
                t->progress.advance();
                item.packed = t->from;
                item.transition = std::move(t);
            }
            replacements.append(std::move(item));
        }
    // Count shared image storage once, including both endpoints of transitions.
    // Reject the whole update before replacing any owner's current values.
    QSet<qint64> imageKeys;
    qint64 imageBytes = 0;
    auto countImages = [&](const auto& images) {
        for (const auto& image : images)
            if (!image.isNull() && !imageKeys.contains(image.cacheKey())) {
                imageKeys.insert(image.cacheKey());
                imageBytes += image.sizeInBytes();
            }
    };
    auto countOverride = [&](const Override& item) {
        countImages(item.packed.images);
        if (item.transition) {
            countImages(item.transition->from.images);
            countImages(item.transition->target.images);
        }
    };
    for (const auto& configured : m_instances)
        countImages(configured.program->images());
    for (const auto& item : m_overrides)
        if (!matches(item))
            countOverride(item);
    for (const auto& item : replacements)
        countOverride(item);
    if (!values.isEmpty() && imageBytes > ShaderLibrary::MaxDecodedImageBytes)
        return QStringLiteral("Shader images exceed the %1 MiB decoded-image budget")
            .arg(ShaderLibrary::MaxDecodedImageBytes >> 20);
    m_overrides.removeIf(matches);
    m_overrides.append(replacements);
    return {};
}
QList<quint32> ShaderControls::clearOwner(const QString& owner)
{
    m_overrides.removeIf([&](const auto& item) {
        return item.owner == owner;
    });
    return releaseIf([&](const Push& push) {
        return push.owner == owner;
    });
}
bool ShaderControls::removePane(quint32 pane)
{
    m_overrides.removeIf([&](const auto& item) {
        return item.pane == pane;
    });
    return !releaseIf([&](const Push& push) {
                return push.pane == pane;
            }).isEmpty();
}
QString ShaderControls::push(const QString& owner, quint64 run, quint32 pane, const QString& chain,
                             const AfterglowRender::ShaderProgramPtr& program, QString& instance,
                             const std::optional<QVariantList>& parameters)
{
    const std::uint64_t graph = graphId(*program);
    // Only a graph goes in the window chain.
    if (!(graph && chain == QLatin1String("window")) && chain != QLatin1String("background")
        && chain != QLatin1String("text") && chain != QLatin1String("cursor") && chain != QLatin1String("pane"))
        return QStringLiteral("A pushed shader goes in the background, text, cursor or pane chain");
    // A window graph belongs to the window, not to the pane that named it.
    const bool window = graph && (chain == QLatin1String("window") || program->windowBackground());
    if (window && program->windowBackground() && chain != QLatin1String("background"))
        return QStringLiteral("A window background graph goes in the background chain");
    if (window) {
        if (graphsOn(0) >= MaxWindowGraphs)
            return QStringLiteral("A window runs at most %1 render graphs").arg(MaxWindowGraphs);
        pane = 0;
    } else {
        if (std::count_if(m_pushes.begin(), m_pushes.end(),
                          [pane](const Push& push) {
                              return push.pane == pane;
                          })
            >= MaxPushesPerPane)
            return QStringLiteral("A pane runs at most %1 pushed shaders and graphs").arg(MaxPushesPerPane);
        if (graph && graphsOn(pane) >= MaxGraphsPerPane)
            return QStringLiteral("A pane runs at most %1 render graphs").arg(MaxGraphsPerPane);
    }
    // The same budget as the configured packs and the overrides together.
    QSet<qint64> imageKeys;
    qint64 imageBytes = 0;
    auto countImages = [&](const auto& images) {
        for (const auto& image : images)
            if (!image.isNull() && !imageKeys.contains(image.cacheKey())) {
                imageKeys.insert(image.cacheKey());
                imageBytes += image.sizeInBytes();
            }
    };
    for (const auto& configured : m_instances)
        countImages(configured.program->images());
    for (const auto& item : m_overrides)
        countImages(item.packed.images);
    countImages(program->images());
    if (imageBytes > ShaderLibrary::MaxDecodedImageBytes)
        return QStringLiteral("Shader images exceed the %1 MiB decoded-image budget")
            .arg(ShaderLibrary::MaxDecodedImageBytes >> 20);
    instance = QStringLiteral("push:") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    Push item{owner,
              run,
              pane,
              chain,
              program->instance(instance),
              graph ? parameters.value_or(QVariantList{}) : QVariantList{}};
    m_instances.append(
        {item.program, chain, graph ? item.parameters : m_library.parameters(program->id()), pane, graph});
    m_pushes.append(std::move(item));
    return {};
}
std::optional<quint32> ShaderControls::release(const QString& owner, const QString& instance)
{
    const auto panes = releaseIf([&](const Push& push) {
        return push.owner == owner && push.program->instanceId() == instance;
    });
    return panes.isEmpty() ? std::nullopt : std::optional<quint32>(panes.front());
}
QList<quint32> ShaderControls::releaseRun(const QString& owner, quint64 run)
{
    if (run == 0)
        return {};
    return releaseIf([&](const Push& push) {
        return push.owner == owner && push.run == run;
    });
}
template<typename Test>
QList<quint32> ShaderControls::releaseIf(Test test)
{
    QList<quint32> panes;
    QSet<QString> instances;
    m_pushes.removeIf([&](const Push& push) {
        if (!test(push))
            return false;
        if (!panes.contains(push.pane))
            panes.append(push.pane);
        instances.insert(push.program->instanceId());
        if (const std::uint64_t graph = graphId(*push.program))
            m_endedGraphs.push_back(graph);
        return true;
    });
    if (instances.isEmpty())
        return panes;
    m_instances.removeIf([&](const Instance& item) {
        return instances.contains(item.program->instanceId());
    });
    m_overrides.removeIf([&](const Override& item) {
        return instances.contains(item.instance);
    });
    return panes;
}
std::optional<quint32> ShaderControls::releaseGraph(const QString& owner, std::uint64_t graph)
{
    if (graph == 0)
        return std::nullopt;
    const auto panes = releaseIf([&](const Push& push) {
        return (owner.isEmpty() || push.owner == owner) && graphId(*push.program) == graph;
    });
    return panes.isEmpty() ? std::nullopt : std::optional<quint32>(panes.front());
}
bool ShaderControls::holdsGraph(std::uint64_t graph) const
{
    return graph != 0 && std::any_of(m_pushes.begin(), m_pushes.end(), [graph](const Push& push) {
               return graphId(*push.program) == graph;
           });
}
AfterglowRender::ShaderProgramPtr ShaderControls::graphProgram(const QString& owner, std::uint64_t graph,
                                                               quint32* pane) const
{
    const auto push = std::find_if(m_pushes.begin(), m_pushes.end(), [&](const Push& push) {
        return (owner.isEmpty() || push.owner == owner) && graph != 0 && graphId(*push.program) == graph;
    });
    if (push == m_pushes.end())
        return nullptr;
    if (pane)
        *pane = push->pane;
    return push->program;
}
QString ShaderControls::setGraphValues(const QString& owner, std::uint64_t graph, const QVariantMap& values)
{
    const auto push = std::find_if(m_pushes.begin(), m_pushes.end(), [&](const Push& push) {
        return push.owner == owner && graph != 0 && graphId(*push.program) == graph;
    });
    if (push == m_pushes.end())
        return QStringLiteral("The graph has ended");
    AfterglowRender::ShaderParameterValues packed;
    if (const QString error = validateGraphValues(push->parameters, values, packed); !error.isEmpty())
        return error;
    const QString id = push->program->instanceId();
    const quint32 pane = push->pane;
    const auto mine = std::find_if(m_overrides.begin(), m_overrides.end(), [&](const Override& item) {
        return item.owner == owner && item.instance == id && item.pane == pane;
    });
    if (mine == m_overrides.end() && m_overrides.size() >= 4096)
        return QStringLiteral("Too many shader overrides");
    // The visible values of a transition first, so that the others go on.
    advance();
    Override item = mine == m_overrides.end() ? Override{owner, pane, id, {}, {}} : *mine;
    if (mine != m_overrides.end())
        m_overrides.erase(mine);
    item.packed.merge(packed);
    // The new values hold at once, and the transition goes on for the others.
    // update() gives each override a transition of its own.
    if (item.transition) {
        item.transition->from.merge(packed);
        item.transition->target.merge(packed);
    }
    // Last: the newest write wins over the values of other owners.
    m_overrides.append(std::move(item));
    return {};
}
bool ShaderControls::updateGraph(const QString& owner, std::uint64_t graph,
                                 const AfterglowRender::ShaderProgramPtr& program, const QVariantList& parameters)
{
    const auto push = std::find_if(m_pushes.begin(), m_pushes.end(), [&](const Push& push) {
        return push.owner == owner && graph != 0 && graphId(*push.program) == graph;
    });
    if (push == m_pushes.end() || !program || graphId(*program) != graph
        || program->windowBackground() != push->program->windowBackground())
        return false;
    const QString id = push->program->instanceId();
    // The values that scripts and the user set keep their uniforms, in
    // the slots of the new spec.
    for (Override& item : m_overrides) {
        if (item.instance != id)
            continue;
        item.packed = moveGraphValues(item.packed, push->parameters, parameters);
        if (item.transition) {
            Transition& t = *item.transition;
            std::uint32_t discrete = t.discrete;
            t.from = moveGraphValues(t.from, push->parameters, parameters);
            t.target = moveGraphValues(t.target, push->parameters, parameters, &discrete);
            t.discrete = discrete;
        }
    }
    m_overrides.removeIf([&](const Override& item) {
        return item.instance == id && item.packed.paramMask == 0 && item.packed.colorMask == 0
            && (!item.transition || (item.transition->target.paramMask == 0 && item.transition->target.colorMask == 0));
    });
    push->program = program->instance(id);
    push->parameters = parameters;
    for (Instance& instance : m_instances)
        if (instance.program->instanceId() == id) {
            instance.program = push->program;
            instance.parameters = parameters;
        }
    return true;
}
std::uint64_t ShaderControls::graphId(const AfterglowRender::ShaderProgram& program)
{
    const AfterglowRender::GraphProgram* graph = program.graph();
    return graph && !graph->pack() ? graph->id() : 0;
}
int ShaderControls::graphsOn(quint32 pane) const
{
    return int(std::count_if(m_pushes.begin(), m_pushes.end(), [pane](const Push& push) {
        return push.pane == pane && graphId(*push.program) != 0;
    }));
}
std::vector<std::uint64_t> ShaderControls::graphs() const
{
    std::vector<std::uint64_t> result;
    for (const Push& push : m_pushes)
        if (const std::uint64_t graph = graphId(*push.program))
            result.push_back(graph);
    return result;
}
AfterglowRender::PaneShaderChains ShaderControls::paneChains(quint32 pane) const
{
    AfterglowRender::PaneShaderChains chains;
    for (const Push& push : m_pushes) {
        if (push.pane != pane)
            continue;
        auto& chain = push.chain == QLatin1String("background") ? chains.background
            : push.chain == QLatin1String("text")               ? chains.text
            : push.chain == QLatin1String("cursor")             ? chains.cursor
                                                                : chains.pane;
        chain.push_back(push.program);
    }
    return chains;
}
AfterglowRender::WindowGraphs ShaderControls::windowGraphs() const
{
    AfterglowRender::WindowGraphs graphs;
    for (const Push& push : m_pushes)
        if (push.pane == 0)
            (push.chain == QLatin1String("window") ? graphs.window : graphs.background).push_back(push.program);
    return graphs;
}
}
