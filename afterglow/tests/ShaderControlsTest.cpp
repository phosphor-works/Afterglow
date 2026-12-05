// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shaders/ShaderControls.h"
#include <AfterglowRender/GraphProgram.h>
#include <AfterglowRender/ShaderProgram.h>
#include <QCoreApplication>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QSaveFile>
#include <QElapsedTimer>
#include <QThread>
#include <QSet>
#include <gtest/gtest.h>
#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <tuple>
#include <sys/stat.h>
using namespace Afterglow;
using namespace AfterglowRender;

class ShaderControlsTest : public ::testing::Test
{
protected:
    ShaderLibrary library;
    ShaderControls controls{library};
    ShaderChains chains;
    void SetUp() override
    {
        ShaderLibrary::Refs refs;
        refs.background = {QStringLiteral("bloom"), QStringLiteral("bloom")};
        refs.window = {QStringLiteral("bloom")};
        chains = library.build(refs, {{QStringLiteral("bloom"), QVariantMap{{QStringLiteral("strength"), 0.4}}}});
        ASSERT_EQ(chains.background.size(), 2);
        ASSERT_EQ(chains.window.size(), 1);
        controls.rebuild(chains);
    }
    QString id(int index = 0)
    {
        return controls.describe(7).at(index).toMap().value(QStringLiteral("instance")).toString();
    }
    double strength(quint32 pane = 7, int index = 0)
    {
        return controls.describe(pane)
            .at(index)
            .toMap()
            .value(QStringLiteral("values"))
            .toMap()
            .value(QStringLiteral("strength"))
            .toDouble();
    }
    QString update(QString owner, QList<quint32> panes, QVariantMap values, int index = 0,
                   QString scope = QStringLiteral("pane"))
    {
        return controls.update(owner, panes, id(index), scope, values);
    }
};

namespace {
/// The base packs main() copied from data/: every bundled and example pack.
QSet<QString> copiedPacks;
}

TEST_F(ShaderControlsTest, EveryBundledAndExamplePackCompiles)
{
    const auto ids = library.packIds();
    // A pack whose metadata stops parsing drops out of packIds(); a count would miss it.
    ASSERT_FALSE(copiedPacks.isEmpty());
    for (const auto& pack : std::as_const(copiedPacks))
        EXPECT_TRUE(ids.contains(pack)) << pack.toStdString();
    for (const auto& pack : ids) {
        SCOPED_TRACE(pack.toStdString());
        ShaderLibrary::Refs refs;
        refs.background = {pack};
        const auto result = library.build(refs, {});
        ASSERT_EQ(result.background.size(), 1) << library.problems().join(QLatin1Char('\n')).toStdString();
        EXPECT_TRUE(result.background.front()->shader().isValid());
    }
}

namespace {
/// The graph of @p program in one line: each target with its scale, format,
/// filter, wrap, feedback and samples, then each pass with its kind, its
/// channels ("c" this frame, "p" the last frame), its uDepthBuffer, its
/// output and its auxiliary output.
std::string graphShape(const ShaderProgram& program)
{
    const GraphProgram* graph = program.graph();
    if (!graph)
        return "no graph";
    QStringList parts;
    for (const GraphProgram::Target& target : graph->targets()) {
        const GraphTarget& t = target.settings;
        parts << QStringLiteral("%1 %2 %3 %4 %5%6 x%7")
                     .arg(target.name)
                     .arg(double(t.scale))
                     .arg(t.format == GraphFormat::Rgba16f    ? QStringLiteral("rgba16f")
                              : t.format == GraphFormat::R32f ? QStringLiteral("r32f")
                                                              : QStringLiteral("rgba8"))
                     .arg(t.nearest ? QStringLiteral("nearest") : QStringLiteral("linear"))
                     .arg(t.wrap == ShaderWrap::Repeat       ? QStringLiteral("repeat")
                              : t.wrap == ShaderWrap::Mirror ? QStringLiteral("mirror")
                                                             : QStringLiteral("clamp"))
                     .arg(t.feedback ? QStringLiteral(" feedback") : QString())
                     .arg(t.samples);
    }
    const auto name = [&](int target) {
        return target < 0 ? QStringLiteral("out") : graph->targets()[std::size_t(target)].name;
    };
    const auto channel = [&](const GraphProgram::Channel& c) {
        if (c.source == GraphProgram::Channel::Source::Terminal)
            return QStringLiteral("terminal");
        return (c.source == GraphProgram::Channel::Source::Current ? QStringLiteral("c ") : QStringLiteral("p "))
            + name(c.target);
    };
    for (const GraphProgram::Pass& pass : graph->passes()) {
        QStringList channels;
        for (const GraphProgram::Channel& c : pass.channels)
            channels << channel(c);
        const bool mesh = pass.program && pass.program->meshPass();
        parts << QStringLiteral("%1 %2 [%3] depth %4 -> %5%6")
                     .arg(pass.name,
                          pass.compute ? QStringLiteral("compute")
                              : mesh   ? QStringLiteral("mesh")
                                       : QStringLiteral("fragment"))
                     .arg(channels.join(QStringLiteral(", ")))
                     .arg(pass.depth.target < 0 ? QStringLiteral("none") : channel(pass.depth))
                     .arg(name(pass.output))
                     .arg(pass.aux < 0 ? QString() : QStringLiteral(" + ") + name(pass.aux));
    }
    return parts.join(QStringLiteral("; ")).toStdString();
}
} // namespace

// The loader reads the graph key of each pack (SHADER-API.md, "Render
// graphs"). The packs of the repository with more than one pass declare these
// graphs. Each other pack has no graph key, and is one pass, its own shader.
TEST_F(ShaderControlsTest, EveryPackOfTheRepositoryBecomesItsExpectedGraph)
{
    const std::map<QString, std::string> expected{
        {QStringLiteral("phosphor-depths"),
         "glow 0.5 rgba16f linear clamp x1; glow fragment [] depth none -> glow; final fragment [c glow] depth none -> "
         "out"},
        {QStringLiteral("orrery"),
         "scene 0.5 rgba16f linear clamp x4; scene mesh [] depth none -> scene; final fragment [c scene] depth none -> "
         "out"},
        {QStringLiteral("mesh-reactor"),
         "scene 0.75 rgba16f linear clamp x2; scene mesh [] depth none -> scene; final fragment [c scene] depth none "
         "-> out"},
        {QStringLiteral("feedback-glow"),
         "glow 0.5 rgba16f linear clamp feedback x1; glow fragment [p glow] depth none -> glow; final fragment [c "
         "glow] depth none -> out"},
        {QStringLiteral("depth-trails"),
         "field 0.5 rgba16f linear mirror x1; field_depth 0.5 rgba16f linear mirror x1; trail 0.5 rgba16f linear clamp "
         "feedback x1; trail_depth 0.5 rgba16f linear clamp x1; field fragment [] depth none -> field + field_depth; "
         "trail fragment [c field, p trail] depth c field_depth -> trail + trail_depth; final fragment [c field, c "
         "trail] depth c trail_depth -> out"},
    };
    ASSERT_FALSE(copiedPacks.isEmpty());
    for (const auto& pack : std::as_const(copiedPacks)) {
        SCOPED_TRACE(pack.toStdString());
        ShaderLibrary::Refs refs;
        refs.background = {pack};
        const auto result = library.build(refs, {});
        ASSERT_EQ(result.background.size(), 1u) << library.problems().join(QLatin1Char('\n')).toStdString();
        const ShaderProgram& program = *result.background.front();
        ASSERT_TRUE(program.graph());
        EXPECT_TRUE(program.graph()->pack());
        const auto it = expected.find(pack);
        // A pack with no buffers is one pass, its own shader.
        EXPECT_EQ(graphShape(program),
                  it != expected.end() ? it->second : std::string("final fragment [] depth none -> out"));
        // graph.windowBackground, also on a graph with no passes of its own.
        EXPECT_EQ(program.windowBackground(),
                  pack == QLatin1String("mesh-reactor") || pack == QLatin1String("phosphor-lens"));
    }
    for (const auto& [pack, shape] : expected)
        EXPECT_TRUE(copiedPacks.contains(pack)) << pack.toStdString();
}

TEST_F(ShaderControlsTest, InstancesAreDistinctAndUpdatesNeverRecompile)
{
    EXPECT_NE(id(), id(1));
    const auto* program = chains.background[0].get();
    const auto shader = program->shader();
    ASSERT_TRUE(
        update(QStringLiteral("one"), {7, 8}, {{QStringLiteral("strength"), 1.2}}, 0, QStringLiteral("tab")).isEmpty());
    EXPECT_NEAR(strength(), 1.2, 0.0001);
    EXPECT_NEAR(strength(8), 1.2, 0.0001);
    EXPECT_NEAR(strength(9), 0.4, 0.0001);
    EXPECT_NEAR(strength(7, 1), 0.4, 0.0001);
    EXPECT_EQ(chains.background[0].get(), program);
    EXPECT_EQ(chains.background[0]->shader(), shader);
}
TEST_F(ShaderControlsTest, ConfiguredValuesApplyWithoutCompilingAgain)
{
    ShaderLibrary::Refs refs;
    refs.window = {QStringLiteral("feedback-glow")};
    const auto low =
        library.build(refs, {{QStringLiteral("feedback-glow"), QVariantMap{{QStringLiteral("strength"), 0.1}}}});
    const auto high =
        library.build(refs, {{QStringLiteral("feedback-glow"), QVariantMap{{QStringLiteral("strength"), 0.4}}}});
    const auto defaults = library.build(refs, {});
    ASSERT_EQ(low.window.size(), 1u);
    ASSERT_EQ(high.window.size(), 1u);
    ASSERT_EQ(defaults.window.size(), 1u);
    ASSERT_TRUE(low.window[0]->graph());
    ASSERT_EQ(low.window[0]->graph()->passes().size(), 2u);
    // One compile for the pack: each configuration is a copy that shares its graph.
    EXPECT_EQ(low.window[0]->graph(), high.window[0]->graph());
    EXPECT_EQ(low.window[0]->graph(), defaults.window[0]->graph());
    int slot = -1;
    for (const auto& parameter : library.parameters(QStringLiteral("feedback-glow")))
        if (parameter.toMap().value(QStringLiteral("id")) == QStringLiteral("strength"))
            slot = parameter.toMap().value(QStringLiteral("slot")).toInt();
    ASSERT_GE(slot, 0);
    EXPECT_FLOAT_EQ(low.window[0]->params()[std::size_t(slot)], 0.1f);
    EXPECT_FLOAT_EQ(high.window[0]->params()[std::size_t(slot)], 0.4f);
    EXPECT_FLOAT_EQ(defaults.window[0]->params()[std::size_t(slot)], 0.15f);
}

TEST_F(ShaderControlsTest, RejectsInvalidBatchWithoutPartialChanges)
{
    for (const QVariant& value :
         {QVariant(-1.), QVariant(3.), QVariant(QStringLiteral("1.2")), QVariant(true),
          QVariant(std::numeric_limits<double>::infinity()), QVariant(std::numeric_limits<double>::quiet_NaN())}) {
        EXPECT_FALSE(update(QStringLiteral("one"), {7, 8},
                            {{QStringLiteral("radius"), 12.}, {QStringLiteral("strength"), value}}, 0,
                            QStringLiteral("tab"))
                         .isEmpty());
        EXPECT_NEAR(strength(), 0.4, 0.0001);
        EXPECT_TRUE(controls.values(8).isEmpty());
    }
    EXPECT_FALSE(update(QStringLiteral("one"), {7}, {{QStringLiteral("unknown"), 1.}}).isEmpty());
    EXPECT_FALSE(
        update(QStringLiteral("one"), {7}, {{QStringLiteral("strength"), 1.}}, 0, QStringLiteral("bogus")).isEmpty());
    EXPECT_FALSE(update(QStringLiteral("one"), {}, {{QStringLiteral("strength"), 1.}}).isEmpty());
}
TEST_F(ShaderControlsTest, OwnerPrecedenceResetAndCleanup)
{
    ASSERT_TRUE(update(QStringLiteral("one"), {7}, {{QStringLiteral("strength"), 0.7}, {QStringLiteral("radius"), 10.}})
                    .isEmpty());
    ASSERT_TRUE(update(QStringLiteral("two"), {7}, {{QStringLiteral("strength"), 1.4}}).isEmpty());
    EXPECT_NEAR(strength(), 1.4, 0.0001);
    ASSERT_TRUE(update(QStringLiteral("two"), {7}, {}).isEmpty());
    EXPECT_NEAR(strength(), 0.7, 0.0001);
    controls.clearOwner(QStringLiteral("one"));
    EXPECT_NEAR(strength(), 0.4, 0.0001);
    ASSERT_TRUE(
        update(QStringLiteral("one"), {7, 8}, {{QStringLiteral("strength"), 0.7}}, 0, QStringLiteral("tab")).isEmpty());
    controls.removePane(7);
    EXPECT_NEAR(strength(), 0.4, 0.0001);
    EXPECT_NEAR(strength(8), 0.7, 0.0001);
}
TEST_F(ShaderControlsTest, WindowEffectsAreIndependentOfFocus)
{
    EXPECT_FALSE(update(QStringLiteral("one"), {7}, {{QStringLiteral("strength"), 1.}}, 2).isEmpty());
    ASSERT_TRUE(update(QStringLiteral("one"), {7, 8}, {{QStringLiteral("strength"), 1.}}, 2, QStringLiteral("window"))
                    .isEmpty());
    EXPECT_NEAR(strength(7, 2), 1., 0.0001);
    EXPECT_NEAR(strength(9, 2), 1., 0.0001);
    EXPECT_NEAR(strength(9, 0), 0.4, 0.0001);
    controls.removePane(7);
    EXPECT_NEAR(strength(8, 2), 1., 0.0001);
}
TEST_F(ShaderControlsTest, RebuildExpiresIdsAndOverrides)
{
    const auto old = id();
    ASSERT_TRUE(update(QStringLiteral("one"), {7}, {{QStringLiteral("strength"), 1.}}).isEmpty());
    controls.rebuild(chains);
    EXPECT_NE(id(), old);
    EXPECT_FALSE(
        controls.update(QStringLiteral("one"), {7}, old, QStringLiteral("pane"), {{QStringLiteral("strength"), 1.}})
            .isEmpty());
    EXPECT_NEAR(strength(), 0.4, 0.0001);
}
TEST_F(ShaderControlsTest, SparseUniformPackingPreservesOtherSlots)
{
    ShaderParameterValues packed;
    ASSERT_TRUE(library
                    .validateParameters(QStringLiteral("bloom"),
                                        {{QStringLiteral("radius"), 12.}, {QStringLiteral("strength"), 0.8}}, packed)
                    .isEmpty());
    PhosphorShaders::BaseUniforms uniforms{};
    uniforms.customParams[7][3] = 19;
    uniforms.customColors[15][3] = 0.7;
    packed.apply(uniforms);
    EXPECT_FLOAT_EQ(uniforms.customParams[0][0], 12);
    EXPECT_FLOAT_EQ(uniforms.customParams[0][1], 0.8);
    EXPECT_FLOAT_EQ(uniforms.customParams[7][3], 19);
    EXPECT_FLOAT_EQ(uniforms.customColors[15][3], 0.7);
}
TEST_F(ShaderControlsTest, ColorsBooleansAndIntegersUseTypedValidation)
{
    ShaderParameterValues packed;
    EXPECT_TRUE(library
                    .validateParameters(QStringLiteral("types"),
                                        {{QStringLiteral("count"), 4.},
                                         {QStringLiteral("enabled"), true},
                                         {QStringLiteral("tint"), QStringLiteral("#80402010")}},
                                        packed)
                    .isEmpty());
    EXPECT_EQ(packed.paramMask, 3u);
    EXPECT_EQ(packed.colorMask, 1u);
    EXPECT_FLOAT_EQ(packed.params[0], 4.);
    EXPECT_FLOAT_EQ(packed.params[1], 1.);
    EXPECT_NEAR(packed.colors[3], 128. / 255., 0.0001);
    for (const auto& bad : {QVariantMap{{QStringLiteral("count"), 4.5}}, QVariantMap{{QStringLiteral("count"), 1e20}},
                            QVariantMap{{QStringLiteral("enabled"), 1.}},
                            QVariantMap{{QStringLiteral("tint"), QStringLiteral("invalid")}}})
        EXPECT_FALSE(library.validateParameters(QStringLiteral("types"), bad, packed).isEmpty());
    EXPECT_FLOAT_EQ(packed.params[0], 4.); // invalid requests leave packed output intact
}
TEST_F(ShaderControlsTest, PresetsReusePhosphorStoreAndSurviveRestart)
{
    QVariantMap values, result;
    EXPECT_TRUE(library.presetParameters(QStringLiteral("types"), QStringLiteral("One"), values).isEmpty());
    EXPECT_EQ(values.value(QStringLiteral("count")).toInt(), 1);
    ASSERT_TRUE(library
                    .savePreset(QStringLiteral("types"), QStringLiteral("Test saved scene"),
                                {{QStringLiteral("count"), 5},
                                 {QStringLiteral("enabled"), true},
                                 {QStringLiteral("tint"), QStringLiteral("#ff7700")}},
                                result)
                    .isEmpty());
    const auto savedId = result.value(QStringLiteral("id")).toString();
    ShaderLibrary restarted;
    EXPECT_TRUE(restarted.presetParameters(QStringLiteral("types"), savedId, values).isEmpty());
    EXPECT_EQ(values.value(QStringLiteral("count")).toInt(), 5);
    EXPECT_TRUE(values.value(QStringLiteral("enabled")).toBool());
    EXPECT_TRUE(restarted.presetParameters(QStringLiteral("types"), QStringLiteral("@defaults"), values).isEmpty());
    EXPECT_EQ(values.value(QStringLiteral("count")).toInt(), 2);
    EXPECT_FALSE(
        restarted.presetParameters(QStringLiteral("types"), QStringLiteral("does-not-exist"), values).isEmpty());
    EXPECT_FALSE(library.savePreset(QStringLiteral("types"), QStringLiteral(""), {{QStringLiteral("count"), 5}}, result)
                     .isEmpty());
    EXPECT_FALSE(
        library.savePreset(QStringLiteral("types"), QStringLiteral("Invalid"), {{QStringLiteral("count"), 99}}, result)
            .isEmpty());
}
class ShaderClock : public PhosphorAnimation::IMotionClock
{
public:
    std::chrono::nanoseconds time{};
    std::chrono::nanoseconds now() const override
    {
        return time;
    }
    qreal refreshRate() const override
    {
        return 60;
    }
    void requestFrame() override
    {
    }
    const void* epochIdentity() const override
    {
        return steadyClockEpoch();
    }
    void step(int ms)
    {
        time += std::chrono::milliseconds(ms);
    }
};
TEST_F(ShaderControlsTest, TransitionsRetargetFromVisibleValueAndStopOnCleanup)
{
    ShaderClock clock;
    controls.setClock(&clock);
    const QVariantMap transition{{QStringLiteral("duration_ms"), 1000.},
                                 {QStringLiteral("curve"), QStringLiteral("linear")}};
    ASSERT_TRUE(controls
                    .update(QStringLiteral("one"), {7, 8}, id(), QStringLiteral("tab"),
                            {{QStringLiteral("strength"), 1.4}}, transition)
                    .isEmpty());
    EXPECT_NEAR(strength(), 0.4, 0.001);
    clock.step(500);
    EXPECT_TRUE(controls.advance());
    EXPECT_NEAR(strength(), 0.9, 0.001);
    EXPECT_NEAR(strength(8), 0.9, 0.001);
    ASSERT_TRUE(controls
                    .update(QStringLiteral("one"), {7}, id(), QStringLiteral("pane"),
                            {{QStringLiteral("strength"), 0.4}}, transition)
                    .isEmpty());
    EXPECT_NEAR(strength(), 0.9, 0.001);
    clock.step(500);
    controls.advance();
    EXPECT_NEAR(strength(), 0.65, 0.001);
    EXPECT_NEAR(strength(8), 1.4, 0.001);
    controls.clearOwner(QStringLiteral("one"));
    EXPECT_FALSE(controls.advance());
    EXPECT_NEAR(strength(), 0.4, 0.001);
}
TEST_F(ShaderControlsTest, InvalidTransitionsAreAtomicAndSpringHasBoundedLifetime)
{
    ShaderClock clock;
    controls.setClock(&clock);
    for (const QVariantMap& bad :
         {QVariantMap{{QStringLiteral("duration_ms"), -1.}},
          QVariantMap{{QStringLiteral("duration_ms"), QStringLiteral("100")}},
          QVariantMap{{QStringLiteral("duration_ms"), 60001.}},
          QVariantMap{{QStringLiteral("curve"), QStringLiteral("missing")}}, QVariantMap{{QStringLiteral("typo"), 1}}})
        EXPECT_FALSE(controls
                         .update(QStringLiteral("one"), {7}, id(), QStringLiteral("pane"),
                                 {{QStringLiteral("strength"), 1.4}}, bad)
                         .isEmpty());
    EXPECT_NEAR(strength(), 0.4, 0.001);
    ASSERT_TRUE(
        controls
            .update(QStringLiteral("one"), {7}, id(), QStringLiteral("pane"), {{QStringLiteral("strength"), 1.4}},
                    {{QStringLiteral("duration_ms"), 300.}, {QStringLiteral("curve"), QStringLiteral("spring")}})
            .isEmpty());
    for (int i = 0; i < 40; ++i) {
        clock.step(10);
        controls.advance();
    }
    EXPECT_FALSE(controls.advance());
    EXPECT_NEAR(strength(), 1.4, 0.001);
}
TEST_F(ShaderControlsTest, APushRunsOnItsPaneOnlyAndOutlivesARebuild)
{
    QString error;
    const auto program = library.loadForPane(QStringLiteral("bloom"), {{QStringLiteral("strength"), 0.3}},
                                             {{QStringLiteral("strength"), 0.9}}, error);
    ASSERT_TRUE(program) << error.toStdString();
    QString instance;
    ASSERT_TRUE(controls.push(QStringLiteral("one"), 0, 7, QStringLiteral("text"), program, instance).isEmpty());
    EXPECT_TRUE(instance.startsWith(QLatin1String("push:")));
    // Pane 7 lists it after the configured instances, with the pushed values. Pane 8 does not.
    const auto listed = controls.describe(7);
    ASSERT_EQ(listed.size(), 4);
    const auto pushed = listed.last().toMap();
    EXPECT_EQ(pushed.value(QStringLiteral("instance")), instance);
    EXPECT_EQ(pushed.value(QStringLiteral("layer")), QStringLiteral("text"));
    EXPECT_NEAR(pushed.value(QStringLiteral("values")).toMap().value(QStringLiteral("strength")).toDouble(), 0.9,
                0.001);
    EXPECT_EQ(controls.describe(8).size(), 3);
    EXPECT_EQ(controls.paneChains(7).text.size(), 1u);
    EXPECT_EQ(controls.paneChains(7).text.front()->instanceId(), instance);
    EXPECT_TRUE(controls.paneChains(8).empty());
    // A tab scope reaches only the push's own pane. Another pane alone is refused.
    ASSERT_TRUE(
        controls
            .update(QStringLiteral("one"), {7, 8}, instance, QStringLiteral("tab"), {{QStringLiteral("strength"), 1.2}})
            .isEmpty());
    EXPECT_NEAR(strength(7, 3), 1.2, 0.001);
    EXPECT_FALSE(controls.values(8).contains(instance));
    EXPECT_FALSE(
        controls
            .update(QStringLiteral("one"), {8}, instance, QStringLiteral("pane"), {{QStringLiteral("strength"), 1.2}})
            .isEmpty());
    // A rebuild retires the overrides and the configured IDs, not the push.
    controls.rebuild(chains);
    ASSERT_EQ(controls.describe(7).size(), 4);
    EXPECT_EQ(controls.describe(7).last().toMap().value(QStringLiteral("instance")), instance);
    EXPECT_NEAR(strength(7, 3), 0.9, 0.001);
    EXPECT_EQ(controls.paneChains(7).text.size(), 1u);
}
TEST_F(ShaderControlsTest, PushesGoWithTheirOwnerRunAndPane)
{
    QString error;
    const auto program = library.loadForPane(QStringLiteral("bloom"), {}, {}, error);
    ASSERT_TRUE(program) << error.toStdString();
    QString a, b, c, d;
    ASSERT_TRUE(controls.push(QStringLiteral("one"), 5, 7, QStringLiteral("text"), program, a).isEmpty());
    ASSERT_TRUE(controls.push(QStringLiteral("one"), 6, 7, QStringLiteral("pane"), program, b).isEmpty());
    ASSERT_TRUE(controls.push(QStringLiteral("two"), 5, 8, QStringLiteral("background"), program, c).isEmpty());
    ASSERT_TRUE(controls.push(QStringLiteral("two"), 0, 9, QStringLiteral("cursor"), program, d).isEmpty());
    EXPECT_EQ(controls.paneChains(7).pane.size(), 1u);
    EXPECT_EQ(controls.paneChains(8).background.size(), 1u);
    EXPECT_EQ(controls.paneChains(9).cursor.size(), 1u);
    // Only the owner releases its push, once.
    EXPECT_EQ(controls.release(QStringLiteral("two"), a), std::nullopt);
    EXPECT_EQ(controls.release(QStringLiteral("one"), a), 7u);
    EXPECT_EQ(controls.release(QStringLiteral("one"), a), std::nullopt);
    EXPECT_TRUE(controls.paneChains(7).text.empty());
    // The end of a run releases the pushes of that run of that owner.
    EXPECT_TRUE(controls.releaseRun(QStringLiteral("one"), 0).isEmpty());
    EXPECT_EQ(controls.releaseRun(QStringLiteral("one"), 5), QList<quint32>{});
    EXPECT_EQ(controls.releaseRun(QStringLiteral("one"), 6), QList<quint32>{7});
    EXPECT_TRUE(controls.paneChains(7).empty());
    // An unload releases the owner's pushes. A closed pane releases its own.
    EXPECT_TRUE(controls.removePane(9));
    EXPECT_FALSE(controls.removePane(9));
    EXPECT_EQ(controls.clearOwner(QStringLiteral("two")), QList<quint32>{8});
    EXPECT_TRUE(controls.paneChains(8).empty());
    EXPECT_EQ(controls.describe(8).size(), 3);
}
TEST_F(ShaderControlsTest, APushIsRefusedPastItsLimitsAndForAPackThatDoesNotLoad)
{
    QString error;
    EXPECT_FALSE(library.loadForPane(QStringLiteral("no-such-pack"), {}, {}, error));
    EXPECT_TRUE(error.contains(QStringLiteral("no-such-pack"))) << error.toStdString();
    error.clear();
    EXPECT_FALSE(library.loadForPane(QStringLiteral("bloom"), {}, {{QStringLiteral("strength"), 1e9}}, error));
    EXPECT_FALSE(error.isEmpty());
    error.clear();
    EXPECT_FALSE(library.loadForPane(QStringLiteral("bloom"), {}, {{QStringLiteral("typo"), 1}}, error));
    EXPECT_FALSE(error.isEmpty());
    error.clear();
    const auto program = library.loadForPane(QStringLiteral("bloom"), {}, {}, error);
    ASSERT_TRUE(program) << error.toStdString();
    QString instance;
    EXPECT_FALSE(controls.push(QStringLiteral("one"), 0, 7, QStringLiteral("window"), program, instance).isEmpty());
    for (int i = 0; i < ShaderControls::MaxPushesPerPane; ++i)
        ASSERT_TRUE(controls.push(QStringLiteral("one"), 0, 7, QStringLiteral("text"), program, instance).isEmpty());
    EXPECT_FALSE(controls.push(QStringLiteral("one"), 0, 7, QStringLiteral("text"), program, instance).isEmpty());
    EXPECT_TRUE(controls.push(QStringLiteral("one"), 0, 8, QStringLiteral("text"), program, instance).isEmpty());
    EXPECT_EQ(controls.paneChains(7).text.size(), std::size_t(ShaderControls::MaxPushesPerPane));
}
TEST_F(ShaderControlsTest, AScriptGraphIsAPushWithItsOwnUniformsAndTellsWhenItGoes)
{
    using namespace AfterglowRender;
    // A graph as ScriptHost gives it: compiled, with its uniforms as parameters (graphParameters()).
    const auto graph = [](std::uint64_t id) {
        GraphSpec spec;
        spec.id = QStringLiteral("graph:%1").arg(id);
        GraphUniform glow;
        glow.type = GraphUniform::Type::Float;
        glow.value[0] = 0.5f;
        glow.min = 0.0f;
        glow.max = 1.0f;
        spec.uniforms[QStringLiteral("glow")] = glow;
        GraphPass pass;
        pass.name = QStringLiteral("show");
        pass.output = QStringLiteral("out");
        pass.inputs[QStringLiteral("text")] = GraphInput{};
        pass.code = "vec4 pTerminal(vec2 uv){ return texture(in_text, uv); }";
        spec.passes.push_back(pass);
        QString error;
        const ShaderProgramPtr program = ShaderProgram::compileGraph(spec, id, &error);
        EXPECT_TRUE(program) << error.toStdString();
        return program;
    };
    const QVariantList parameters{QVariantMap{{QStringLiteral("id"), QStringLiteral("glow")},
                                              {QStringLiteral("name"), QStringLiteral("glow")},
                                              {QStringLiteral("type"), QStringLiteral("float")},
                                              {QStringLiteral("default"), 0.5},
                                              {QStringLiteral("slot"), 0},
                                              {QStringLiteral("supported"), true},
                                              {QStringLiteral("unit"), QString()},
                                              {QStringLiteral("min"), 0.0},
                                              {QStringLiteral("max"), 1.0}}};
    const ShaderProgramPtr first = graph(41);
    ASSERT_TRUE(first);
    EXPECT_EQ(ShaderControls::graphId(*first), 41u);
    QString instance;
    ASSERT_TRUE(
        controls.push(QStringLiteral("one"), 5, 7, QStringLiteral("text"), first, instance, parameters).isEmpty());
    const auto listed = controls.describe(7).last().toMap();
    EXPECT_EQ(listed.value(QStringLiteral("kind")), QStringLiteral("graph"));
    EXPECT_EQ(listed.value(QStringLiteral("graph")).toULongLong(), 41u);
    EXPECT_EQ(listed.value(QStringLiteral("parameters")).toList(), parameters);
    EXPECT_NEAR(listed.value(QStringLiteral("values")).toMap().value(QStringLiteral("glow")).toDouble(), 0.5, 0.001);
    EXPECT_EQ(controls.describe(7).first().toMap().value(QStringLiteral("kind")), QStringLiteral("pack"));
    // shader_parameters checks the graph's own uniforms: the library has no pack of that name.
    EXPECT_TRUE(
        controls.update(QStringLiteral("one"), {7}, instance, QStringLiteral("pane"), {{QStringLiteral("glow"), 0.75}})
            .isEmpty());
    EXPECT_NEAR(controls.describe(7)
                    .last()
                    .toMap()
                    .value(QStringLiteral("values"))
                    .toMap()
                    .value(QStringLiteral("glow"))
                    .toDouble(),
                0.75, 0.001);
    EXPECT_FALSE(
        controls.update(QStringLiteral("one"), {7}, instance, QStringLiteral("pane"), {{QStringLiteral("glow"), 2.0}})
            .isEmpty());
    EXPECT_FALSE(
        controls.update(QStringLiteral("one"), {7}, instance, QStringLiteral("pane"), {{QStringLiteral("typo"), 0.1}})
            .isEmpty());
    // A rebuild keeps the graph and its uniforms.
    controls.rebuild(chains);
    EXPECT_EQ(controls.describe(7).last().toMap().value(QStringLiteral("parameters")).toList(), parameters);
    EXPECT_TRUE(controls.takeEndedGraphs().empty());

    // Each way that a push goes tells which graphs went.
    for (std::uint64_t id = 42; id < 42 + ShaderControls::MaxGraphsPerPane - 1; ++id)
        ASSERT_TRUE(controls.push(QStringLiteral("two"), 0, 7, QStringLiteral("pane"), graph(id), instance, parameters)
                        .isEmpty());
    EXPECT_EQ(controls.graphsOn(7), ShaderControls::MaxGraphsPerPane);
    EXPECT_FALSE(
        controls.push(QStringLiteral("two"), 0, 7, QStringLiteral("pane"), graph(50), instance, parameters).isEmpty());
    EXPECT_TRUE(
        controls.push(QStringLiteral("two"), 0, 8, QStringLiteral("pane"), graph(51), instance, parameters).isEmpty());
    EXPECT_EQ(controls.graphs(), (std::vector<std::uint64_t>{41, 42, 43, 44, 51}));
    // Only the owner releases its graph, or the window (no owner).
    EXPECT_EQ(controls.releaseGraph(QStringLiteral("one"), 42), std::nullopt);
    EXPECT_EQ(controls.releaseGraph(QStringLiteral("two"), 42), 7u);
    EXPECT_EQ(controls.releaseGraph({}, 43), 7u);
    EXPECT_EQ(controls.takeEndedGraphs(), (std::vector<std::uint64_t>{42, 43}));
    EXPECT_EQ(controls.releaseRun(QStringLiteral("one"), 5), QList<quint32>{7});
    EXPECT_EQ(controls.takeEndedGraphs(), std::vector<std::uint64_t>{41});
    EXPECT_TRUE(controls.removePane(8));
    EXPECT_EQ(controls.takeEndedGraphs(), std::vector<std::uint64_t>{51});
    EXPECT_EQ(controls.clearOwner(QStringLiteral("two")), QList<quint32>{7});
    EXPECT_EQ(controls.takeEndedGraphs(), std::vector<std::uint64_t>{44});
    EXPECT_TRUE(controls.graphs().empty());
}
TEST_F(ShaderControlsTest, AGraphUpdateKeepsTheInstanceAndTheValuesOfUniformsWithTheSameNameAndType)
{
    using namespace AfterglowRender;
    struct Uniform
    {
        const char* name;
        GraphUniform::Type type;
        float max;
    };
    // A graph as ScriptHost gives it, with its uniforms as parameters in
    // the slots of compileGraph(): numbers and colors each in the order of
    // their names.
    const auto graph = [](const std::vector<Uniform>& uniforms, QVariantList& parameters) {
        GraphSpec spec;
        spec.id = QStringLiteral("graph:61");
        int numbers = 0, colors = 0;
        parameters.clear();
        for (const Uniform& u : uniforms) {
            GraphUniform uniform;
            uniform.type = u.type;
            const bool color = u.type == GraphUniform::Type::Color;
            if (!color) {
                uniform.min = 0.0f;
                uniform.max = u.max;
            }
            spec.uniforms[QString::fromLatin1(u.name)] = uniform;
            const QString type = color              ? QStringLiteral("color")
                : u.type == GraphUniform::Type::Int ? QStringLiteral("int")
                                                    : QStringLiteral("float");
            QVariantMap p{{QStringLiteral("id"), QString::fromLatin1(u.name)},
                          {QStringLiteral("name"), QString::fromLatin1(u.name)},
                          {QStringLiteral("type"), type},
                          {QStringLiteral("default"), color ? QVariant(QStringLiteral("#00000000")) : QVariant(0.0)},
                          {QStringLiteral("slot"), color ? colors++ : numbers++},
                          {QStringLiteral("supported"), true},
                          {QStringLiteral("unit"), QString()}};
            if (!color) {
                p.insert(QStringLiteral("min"), 0.0);
                p.insert(QStringLiteral("max"), double(u.max));
            }
            parameters.append(p);
        }
        GraphPass pass;
        pass.name = QStringLiteral("show");
        pass.output = QStringLiteral("out");
        pass.inputs[QStringLiteral("text")] = GraphInput{};
        pass.code = "vec4 pTerminal(vec2 uv){ return texture(in_text, uv); }";
        spec.passes.push_back(pass);
        QString error;
        const ShaderProgramPtr program = ShaderProgram::compileGraph(spec, 61, &error);
        EXPECT_TRUE(program) << error.toStdString();
        return program;
    };
    const auto value = [this](const char* name) {
        return controls.describe(7)
            .last()
            .toMap()
            .value(QStringLiteral("values"))
            .toMap()
            .value(QString::fromLatin1(name));
    };
    QVariantList before;
    const ShaderProgramPtr first = graph({{"glow", GraphUniform::Type::Float, 1.0f},
                                          {"level", GraphUniform::Type::Int, 10.0f},
                                          {"tint", GraphUniform::Type::Color, 0.0f}},
                                         before);
    ASSERT_TRUE(first);
    QString instance;
    ASSERT_TRUE(controls.push(QStringLiteral("one"), 0, 7, QStringLiteral("text"), first, instance, before).isEmpty());
    ASSERT_TRUE(controls
                    .update(QStringLiteral("one"), {7}, instance, QStringLiteral("pane"),
                            {{QStringLiteral("glow"), 0.75},
                             {QStringLiteral("level"), 7},
                             {QStringLiteral("tint"), QStringLiteral("#ff0000")}})
                    .isEmpty());
    quint32 pane = 99;
    const ShaderProgramPtr held = controls.graphProgram(QStringLiteral("one"), 61, &pane);
    ASSERT_TRUE(held);
    EXPECT_EQ(held->graph(), first->graph());
    EXPECT_EQ(held->instanceId(), instance);
    EXPECT_EQ(pane, 7u);
    EXPECT_FALSE(controls.graphProgram(QStringLiteral("two"), 61));

    // The new spec has a uniform before glow, so glow moves to slot 1 with a
    // smaller range. level is a float now: its value goes. tint stays.
    QVariantList after;
    const ShaderProgramPtr second = graph({{"aaa", GraphUniform::Type::Float, 1.0f},
                                           {"glow", GraphUniform::Type::Float, 0.5f},
                                           {"level", GraphUniform::Type::Float, 10.0f},
                                           {"tint", GraphUniform::Type::Color, 0.0f}},
                                          after);
    ASSERT_TRUE(second);
    // Only the owner updates its graph.
    EXPECT_FALSE(controls.updateGraph(QStringLiteral("two"), 61, second, after));
    EXPECT_FALSE(controls.updateGraph(QStringLiteral("one"), 62, second, after));
    ASSERT_TRUE(controls.updateGraph(QStringLiteral("one"), 61, second, after));
    const QVariantMap listed = controls.describe(7).last().toMap();
    EXPECT_EQ(listed.value(QStringLiteral("instance")), instance);
    EXPECT_EQ(listed.value(QStringLiteral("parameters")).toList(), after);
    EXPECT_EQ(controls.graphProgram(QStringLiteral("one"), 61)->graph(), second->graph());
    EXPECT_NEAR(value("aaa").toDouble(), 0.0, 0.001);
    EXPECT_NEAR(value("glow").toDouble(), 0.5, 0.001);
    EXPECT_NEAR(value("level").toDouble(), 0.0, 0.001);
    EXPECT_EQ(value("tint").toString().toLower(), QStringLiteral("#ffff0000"));
    // The values that the renderer gets are in the new slots.
    const ShaderParameterValues packed = controls.values(7).value(instance);
    EXPECT_EQ(packed.paramMask, 1u << 1);
    EXPECT_NEAR(packed.params[1], 0.5f, 0.001f);
    EXPECT_EQ(packed.colorMask, 1u);
    // The push keeps its place: a release by the owner still finds it, and
    // a rebuild keeps the new parameters.
    controls.rebuild(chains);
    EXPECT_EQ(controls.describe(7).last().toMap().value(QStringLiteral("parameters")).toList(), after);
    EXPECT_EQ(controls.releaseGraph(QStringLiteral("one"), 61), 7u);
    EXPECT_EQ(controls.takeEndedGraphs(), std::vector<std::uint64_t>{61});
    EXPECT_FALSE(controls.updateGraph(QStringLiteral("one"), 61, second, after));
}
TEST_F(ShaderControlsTest, GraphFrameValuesMergeAndTheNewestWriteWins)
{
    using namespace AfterglowRender;
    GraphSpec spec;
    spec.id = QStringLiteral("graph:61");
    GraphUniform glow;
    glow.min = 0.0f;
    glow.max = 1.0f;
    GraphUniform level = glow;
    level.type = GraphUniform::Type::Int;
    level.max = 10.0f;
    spec.uniforms[QStringLiteral("glow")] = glow;
    spec.uniforms[QStringLiteral("level")] = level;
    GraphPass pass;
    pass.name = QStringLiteral("show");
    pass.output = QStringLiteral("out");
    pass.inputs[QStringLiteral("text")] = GraphInput{};
    pass.code = "vec4 pTerminal(vec2 uv){ return texture(in_text, uv); }";
    spec.passes.push_back(pass);
    QString error;
    const ShaderProgramPtr program = ShaderProgram::compileGraph(spec, 61, &error);
    ASSERT_TRUE(program) << error.toStdString();
    const auto parameter = [](const char* id, const char* type, int slot, double max) {
        return QVariantMap{{QStringLiteral("id"), QString::fromLatin1(id)},
                           {QStringLiteral("name"), QString::fromLatin1(id)},
                           {QStringLiteral("type"), QString::fromLatin1(type)},
                           {QStringLiteral("default"), 0.0},
                           {QStringLiteral("slot"), slot},
                           {QStringLiteral("supported"), true},
                           {QStringLiteral("unit"), QString()},
                           {QStringLiteral("min"), 0.0},
                           {QStringLiteral("max"), max}};
    };
    const QVariantList parameters{parameter("glow", "float", 0, 1.0), parameter("level", "int", 1, 10.0)};
    QString instance;
    ASSERT_TRUE(
        controls.push(QStringLiteral("one"), 0, 7, QStringLiteral("text"), program, instance, parameters).isEmpty());
    const auto value = [this, &instance](int slot) {
        const ShaderParameterValues packed = controls.values(7).value(instance);
        return (packed.paramMask & (1u << slot)) ? double(packed.params[std::size_t(slot)]) : -1.0;
    };
    // The user sets glow with shader_parameters. The script sets level, and glow stays.
    ASSERT_TRUE(
        controls.update(QStringLiteral("user"), {7}, instance, QStringLiteral("pane"), {{QStringLiteral("glow"), 0.75}})
            .isEmpty());
    ASSERT_TRUE(controls.setGraphValues(QStringLiteral("one"), 61, {{QStringLiteral("level"), 3}}).isEmpty());
    EXPECT_NEAR(value(0), 0.75, 0.001);
    EXPECT_NEAR(value(1), 3.0, 0.001);
    // A later graph_frame wins over the older value of the user, and keeps its own level.
    ASSERT_TRUE(controls.setGraphValues(QStringLiteral("one"), 61, {{QStringLiteral("glow"), 0.25}}).isEmpty());
    EXPECT_NEAR(value(0), 0.25, 0.001);
    EXPECT_NEAR(value(1), 3.0, 0.001);
    // A newer write of the user wins again.
    ASSERT_TRUE(
        controls.update(QStringLiteral("user"), {7}, instance, QStringLiteral("pane"), {{QStringLiteral("glow"), 0.5}})
            .isEmpty());
    EXPECT_NEAR(value(0), 0.5, 0.001);
    // A value that the spec refuses changes nothing, also of the values beside it.
    EXPECT_FALSE(
        controls
            .setGraphValues(QStringLiteral("one"), 61, {{QStringLiteral("level"), 4}, {QStringLiteral("glow"), 2.0}})
            .isEmpty());
    EXPECT_FALSE(controls.setGraphValues(QStringLiteral("one"), 61, {{QStringLiteral("nope"), 1}}).isEmpty());
    EXPECT_NEAR(value(0), 0.5, 0.001);
    EXPECT_NEAR(value(1), 3.0, 0.001);
    // Only the owner of the graph sets its values this way.
    EXPECT_EQ(controls.setGraphValues(QStringLiteral("two"), 61, {{QStringLiteral("level"), 1}}),
              QStringLiteral("The graph has ended"));
    EXPECT_NEAR(value(1), 3.0, 0.001);
}
TEST_F(ShaderControlsTest, AWindowGraphBelongsToTheWindowAndNotToItsPane)
{
    using namespace AfterglowRender;
    // A window graph as ScriptHost gives it: on the window chain, or a
    // window background (GraphSpec::windowBackground) on the background chain.
    const auto graph = [](std::uint64_t id, bool background) {
        GraphSpec spec;
        spec.id = QStringLiteral("graph:%1").arg(id);
        spec.windowBackground = background;
        GraphUniform glow;
        glow.type = GraphUniform::Type::Float;
        glow.value[0] = 0.5f;
        spec.uniforms[QStringLiteral("glow")] = glow;
        GraphPass pass;
        pass.name = QStringLiteral("show");
        pass.output = QStringLiteral("out");
        pass.inputs[QStringLiteral("text")] = GraphInput{};
        pass.code = "vec4 pTerminal(vec2 uv){ return texture(in_text, uv) * u_glow; }";
        spec.passes.push_back(pass);
        QString error;
        const ShaderProgramPtr program = ShaderProgram::compileGraph(spec, id, &error);
        EXPECT_TRUE(program) << error.toStdString();
        return program;
    };
    const QVariantList parameters{QVariantMap{{QStringLiteral("id"), QStringLiteral("glow")},
                                              {QStringLiteral("name"), QStringLiteral("glow")},
                                              {QStringLiteral("type"), QStringLiteral("float")},
                                              {QStringLiteral("default"), 0.5},
                                              {QStringLiteral("slot"), 0},
                                              {QStringLiteral("supported"), true},
                                              {QStringLiteral("unit"), QString()}}};
    QString window, background, instance;
    ASSERT_TRUE(
        controls.push(QStringLiteral("one"), 5, 7, QStringLiteral("window"), graph(61, false), window, parameters)
            .isEmpty());
    ASSERT_TRUE(
        controls
            .push(QStringLiteral("one"), 0, 7, QStringLiteral("background"), graph(62, true), background, parameters)
            .isEmpty());
    // The window runs them in the order they came, and no pane does.
    const WindowGraphs graphs = controls.windowGraphs();
    ASSERT_EQ(graphs.window.size(), 1u);
    ASSERT_EQ(graphs.background.size(), 1u);
    EXPECT_EQ(ShaderControls::graphId(*graphs.window.front()), 61u);
    EXPECT_EQ(ShaderControls::graphId(*graphs.background.front()), 62u);
    EXPECT_TRUE(controls.paneChains(7).empty());
    EXPECT_EQ(controls.graphsOn(7), 0);
    EXPECT_TRUE(controls.holdsGraph(61));
    EXPECT_FALSE(controls.holdsGraph(70));
    // Every pane of the window lists them.
    for (const quint32 pane : {7u, 8u}) {
        const auto listed = controls.describe(pane);
        ASSERT_GE(listed.size(), 2);
        EXPECT_EQ(listed[listed.size() - 2].toMap().value(QStringLiteral("graph")).toULongLong(), 61u);
        EXPECT_EQ(listed[listed.size() - 2].toMap().value(QStringLiteral("layer")), QStringLiteral("window"));
        EXPECT_EQ(listed.last().toMap().value(QStringLiteral("graph")).toULongLong(), 62u);
        EXPECT_EQ(listed.last().toMap().value(QStringLiteral("layer")), QStringLiteral("background"));
    }
    // shader_parameters on a window graph needs the window scope, as for window chain packs.
    for (const QString& id : {window, background}) {
        EXPECT_FALSE(
            controls.update(QStringLiteral("one"), {7}, id, QStringLiteral("pane"), {{QStringLiteral("glow"), 0.75}})
                .isEmpty());
        EXPECT_TRUE(
            controls.update(QStringLiteral("one"), {7}, id, QStringLiteral("window"), {{QStringLiteral("glow"), 0.75}})
                .isEmpty());
        EXPECT_NEAR(controls.values(8).value(id).params[0], 0.75, 0.001);
    }
    // The window graphs do not count toward the pushes of the pane that named them.
    QString error;
    const auto pack = library.loadForPane(QStringLiteral("bloom"), {}, {}, error);
    ASSERT_TRUE(pack) << error.toStdString();
    for (int i = 0; i < ShaderControls::MaxPushesPerPane; ++i)
        ASSERT_TRUE(controls.push(QStringLiteral("two"), 0, 7, QStringLiteral("text"), pack, instance).isEmpty());
    // 4 window graphs at most, on the window chain and as window backgrounds together.
    ASSERT_TRUE(
        controls.push(QStringLiteral("one"), 0, 8, QStringLiteral("window"), graph(63, false), instance, parameters)
            .isEmpty());
    ASSERT_TRUE(
        controls.push(QStringLiteral("one"), 0, 8, QStringLiteral("background"), graph(64, true), instance, parameters)
            .isEmpty());
    EXPECT_EQ(controls.graphsOn(0), ShaderControls::MaxWindowGraphs);
    error =
        controls.push(QStringLiteral("one"), 0, 8, QStringLiteral("window"), graph(65, false), instance, parameters);
    EXPECT_EQ(error, QStringLiteral("A window runs at most 4 render graphs"));
    // A window background goes only in the background chain, and only a graph goes in the window chain.
    EXPECT_FALSE(
        controls.push(QStringLiteral("one"), 0, 8, QStringLiteral("text"), graph(66, true), instance, parameters)
            .isEmpty());
    EXPECT_FALSE(controls.push(QStringLiteral("one"), 0, 8, QStringLiteral("window"), pack, instance).isEmpty());
    // A closed pane, also the one that named them, leaves them.
    EXPECT_TRUE(controls.removePane(7));
    EXPECT_FALSE(controls.removePane(8));
    std::vector<std::uint64_t> ended = controls.takeEndedGraphs();
    EXPECT_TRUE(ended.empty());
    EXPECT_EQ(controls.windowGraphs().window.size(), 2u);
    // The end of its run, a release and the unload of the owner end them, on pane 0.
    EXPECT_EQ(controls.releaseRun(QStringLiteral("one"), 5), QList<quint32>{0});
    EXPECT_EQ(controls.takeEndedGraphs(), std::vector<std::uint64_t>{61});
    EXPECT_EQ(controls.releaseGraph(QStringLiteral("one"), 62), 0u);
    EXPECT_EQ(controls.release(QStringLiteral("one"), background), std::nullopt);
    EXPECT_EQ(controls.takeEndedGraphs(), std::vector<std::uint64_t>{62});
    EXPECT_EQ(controls.clearOwner(QStringLiteral("one")), QList<quint32>{0});
    EXPECT_EQ(controls.takeEndedGraphs(), (std::vector<std::uint64_t>{63, 64}));
    EXPECT_TRUE(controls.windowGraphs().empty());
}
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir config;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    // The developer's ~/.local/share/phosphor-works/shaders/terminal and the system's stay out.
    qputenv("XDG_DATA_HOME", config.filePath(QStringLiteral("data-home")).toUtf8());
    qputenv("XDG_DATA_DIRS", config.filePath(QStringLiteral("data-dirs")).toUtf8());
    // The bundled packs, and the packs of the example scenes.
    const QStringList roots{QStringLiteral(AFTERGLOW_SHADER_DATA_DIR), QStringLiteral(AFTERGLOW_EXAMPLES_DIR)};
    const QStringList packages{QStringLiteral(AFTERGLOW_SHADER_DATA_DIR "/packages/"),
                               QStringLiteral(AFTERGLOW_EXAMPLES_DIR "/packages/")};
    const QString shared = config.filePath(QStringLiteral("phosphor-works/afterglow/shaders/shared"));
    if (!QDir().mkpath(shared))
        return 1;
    for (const QString& root : roots) {
        QDirIterator packs(root, {QStringLiteral("metadata.json")}, QDir::Files, QDirIterator::Subdirectories);
        while (packs.hasNext()) {
            const QFileInfo metadata(packs.next());
            // Package packs load only through their package, as "<package>.<pack>".
            if (std::any_of(packages.begin(), packages.end(), [&](const QString& package) {
                    return metadata.absoluteFilePath().startsWith(package);
                }))
                continue;
            const QDir source = metadata.dir();
            copiedPacks.insert(source.dirName());
            const QString target =
                config.filePath(QStringLiteral("phosphor-works/afterglow/shaders/") + source.dirName());
            if (!QDir().mkpath(target))
                return 1;
            QDirIterator files(source.absolutePath(), QDir::Files, QDirIterator::Subdirectories);
            while (files.hasNext()) {
                const QString from = files.next();
                const QString to = target + QLatin1Char('/') + source.relativeFilePath(from);
                if (!QDir().mkpath(QFileInfo(to).absolutePath()) || !QFile::copy(from, to))
                    return 1;
            }
        }
        QDirIterator includes(root, {QStringLiteral("*.glsl")}, QDir::Files, QDirIterator::Subdirectories);
        while (includes.hasNext()) {
            const QString from = includes.next();
            if (QFileInfo(from).dir().dirName() == QLatin1String("shared")
                && !QFile::copy(from, shared + QLatin1Char('/') + QFileInfo(from).fileName()))
                return 1;
        }
    }
    const auto path = config.filePath(QStringLiteral("phosphor-works/afterglow/shaders/types"));
    QDir().mkpath(path);
    QFile metadata(path + QStringLiteral("/metadata.json"));
    if (!metadata.open(QIODevice::WriteOnly))
        return 1;
    metadata.write(
        R"({"id":"types","name":"Types","fragmentShader":"effect.frag","presets":{"One":{"count":1}},"parameters":[
        {"id":"count","name":"Count","type":"int","default":2,"min":1,"max":8},
        {"id":"enabled","name":"Enabled","type":"bool","default":false},
        {"id":"tint","name":"Tint","type":"color","default":"#ffffff"},
        {"id":"photo","name":"Photo","type":"image","default":"red.png"}]})");
    metadata.close();
    QFile shader(path + QStringLiteral("/effect.frag"));
    if (!shader.open(QIODevice::WriteOnly))
        return 1;
    shader.write("vec4 pTerminal(vec2 uv) { return vec4(1.0); }");
    shader.close();
    QImage red(2, 2, QImage::Format_RGBA8888);
    red.fill(Qt::red);
    QImage blue(2, 2, QImage::Format_RGBA8888);
    blue.fill(Qt::blue);
    if (!red.save(path + QStringLiteral("/red.png")) || !blue.save(path + QStringLiteral("/blue.png")))
        return 1;
    const auto passes = config.filePath(QStringLiteral("phosphor-works/afterglow/shaders/passes"));
    QDir().mkpath(passes);
    QFile multi(passes + QStringLiteral("/metadata.json"));
    if (!multi.open(QIODevice::WriteOnly))
        return 1;
    multi.write(
        R"({"id":"passes","name":"Passes","fragmentShader":"effect.frag","graph":{"targets":{)"
        R"("a":{"wrap":"repeat","filter":"nearest","feedback":true},"b":{"wrap":"mirror","feedback":true}},"passes":[)"
        R"({"name":"a","kind":"fragment","fragmentShader":"a.frag","inputs":{"a":{"kind":"target","name":"a","previous":true}},"output":"a"},)"
        R"({"name":"b","kind":"fragment","fragmentShader":"b.frag","inputs":{"b":{"kind":"target","name":"b","previous":true}},"output":"b"},)"
        R"({"name":"final","kind":"fragment","inputs":{"a":{"kind":"target","name":"a"}},"output":"out"}]}})");
    multi.close();
    for (const auto& name : {QStringLiteral("effect.frag"), QStringLiteral("a.frag"), QStringLiteral("b.frag")}) {
        QFile f(passes + QLatin1Char('/') + name);
        if (!f.open(QIODevice::WriteOnly))
            return 1;
        f.write("#include <terminal_multipass.glsl>\nvec4 pTerminal(vec2 uv){return texture(iChannel0,uv);}");
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

TEST_F(ShaderControlsTest, ImagesLoadTransactionallyAndTransitionAtCompletion)
{
    ShaderLibrary::Refs refs;
    refs.background = {QStringLiteral("types")};
    auto images = library.build(refs, {});
    ASSERT_EQ(images.background.size(), 1u);
    controls.rebuild(images);
    ShaderClock clock;
    controls.setClock(&clock);
    const auto instance = controls.describe(7).front().toMap()[QStringLiteral("instance")].toString();
    ShaderParameterValues packed;
    ASSERT_TRUE(library
                    .validateParameters(QStringLiteral("types"),
                                        {{QStringLiteral("photo"), QStringLiteral("blue.png")}}, packed)
                    .isEmpty());
    ASSERT_EQ(packed.imageMask, 1);
    EXPECT_EQ(packed.images[0].pixelColor(0, 0), QColor(Qt::blue));
    EXPECT_FALSE(library
                     .validateParameters(QStringLiteral("types"),
                                         {{QStringLiteral("photo"), QStringLiteral("missing.png")}}, packed)
                     .isEmpty());
    EXPECT_EQ(packed.images[0].pixelColor(0, 0), QColor(Qt::blue));
    ASSERT_TRUE(controls
                    .update(QStringLiteral("test"), {7}, instance, QStringLiteral("pane"),
                            {{QStringLiteral("photo"), QStringLiteral("blue.png")}},
                            {{QStringLiteral("duration_ms"), 1000.}})
                    .isEmpty());
    clock.step(500);
    controls.advance();
    EXPECT_EQ(controls.values(7)[instance].images[0].pixelColor(0, 0), QColor(Qt::red));
    clock.step(600);
    controls.advance();
    EXPECT_EQ(controls.values(7)[instance].images[0].pixelColor(0, 0), QColor(Qt::blue));
    QVariantMap saved, values;
    ASSERT_TRUE(library
                    .savePreset(QStringLiteral("types"), QStringLiteral("Image scene"),
                                {{QStringLiteral("photo"), QStringLiteral("blue.png")}}, saved)
                    .isEmpty());
    EXPECT_TRUE(
        library.presetParameters(QStringLiteral("types"), saved[QStringLiteral("id")].toString(), values).isEmpty());
    EXPECT_EQ(values[QStringLiteral("photo")].toString(), QStringLiteral("blue.png"));
}
TEST_F(ShaderControlsTest, GraphTargetsKeepTheirSamplerModes)
{
    ShaderLibrary::Refs refs;
    refs.background = {QStringLiteral("passes")};
    const auto result = library.build(refs, {});
    ASSERT_EQ(result.background.size(), 1u);
    const auto& program = *result.background.front();
    ASSERT_TRUE(program.graph());
    const auto& targets = program.graph()->targets();
    ASSERT_EQ(targets.size(), 2u);
    EXPECT_EQ(targets[0].settings.wrap, ShaderWrap::Repeat);
    EXPECT_EQ(targets[1].settings.wrap, ShaderWrap::Mirror);
    EXPECT_TRUE(targets[0].settings.nearest);
    EXPECT_FALSE(targets[1].settings.nearest);
}

TEST_F(ShaderControlsTest, DecodedImageBudgetRejectsWholeUpdate)
{
    // Inside the pack: scripts reach only the pack's own files.
    QImage image(4096, 1024, QImage::Format_RGBA8888);
    image.fill(Qt::green);
    const QString path =
        qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/types/large.png");
    ASSERT_TRUE(image.save(path));
    ShaderLibrary::Refs refs;
    refs.background = {QStringLiteral("types")};
    auto chain = library.build(refs, {});
    ASSERT_EQ(chain.background.size(), 1u);
    controls.rebuild(chain);
    const auto instance = controls.describe(7).front().toMap()[QStringLiteral("instance")].toString();
    // Distinct decodes stay retained under different owners. Including the
    // configured tiny default, the sixteenth 16-MiB image exceeds the budget.
    for (int i = 0; i < 15; ++i)
        ASSERT_TRUE(
            controls
                .update(QString::number(i), {7}, instance, QStringLiteral("pane"), {{QStringLiteral("photo"), path}})
                .isEmpty());
    const auto previous = controls.values(7)[instance].images[0].cacheKey();
    EXPECT_FALSE(controls
                     .update(QStringLiteral("overflow"), {7}, instance, QStringLiteral("pane"),
                             {{QStringLiteral("photo"), path}})
                     .isEmpty());
    EXPECT_EQ(controls.values(7)[instance].images[0].cacheKey(), previous);
    EXPECT_TRUE(controls.update(QStringLiteral("0"), {7}, instance, QStringLiteral("pane"), {}).isEmpty());
    EXPECT_TRUE(controls
                    .update(QStringLiteral("overflow"), {7}, instance, QStringLiteral("pane"),
                            {{QStringLiteral("photo"), path}})
                    .isEmpty());
    for (int i = 0; i < 15; ++i)
        controls.clearOwner(QString::number(i));
    controls.clearOwner(QStringLiteral("overflow"));
    ASSERT_TRUE(QFile::remove(path));
}

TEST_F(ShaderControlsTest, ScriptImagesStayInsideThePack)
{
    QTemporaryDir outside;
    QImage image(2, 2, QImage::Format_RGBA8888);
    image.fill(Qt::green);
    const QString path = outside.filePath(QStringLiteral("private.png"));
    ASSERT_TRUE(image.save(path));
    ShaderParameterValues packed;
    EXPECT_FALSE(
        library.validateParameters(QStringLiteral("types"), {{QStringLiteral("photo"), path}}, packed).isEmpty());
    EXPECT_FALSE(library
                     .validateParameters(QStringLiteral("types"),
                                         {{QStringLiteral("photo"), QStringLiteral("../bloom/../types/../../x.png")}},
                                         packed)
                     .isEmpty());
    EXPECT_FALSE(library
                     .validateParameters(QStringLiteral("types"),
                                         {{QStringLiteral("photo"), QStringLiteral("~/private.png")}}, packed)
                     .isEmpty());
    // An absolute path inside the pack is still the pack's file.
    const QString inside =
        qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/types/blue.png");
    EXPECT_TRUE(
        library.validateParameters(QStringLiteral("types"), {{QStringLiteral("photo"), inside}}, packed).isEmpty());
    // The user's own config may still name any image.
    ShaderLibrary::Refs refs;
    refs.background = {QStringLiteral("types")};
    const auto configured =
        library.build(refs, {{QStringLiteral("types"), QVariantMap{{QStringLiteral("photo"), path}}}});
    ASSERT_EQ(configured.background.size(), 1u);
    EXPECT_EQ(configured.background.front()->images()[0].pixelColor(0, 0), QColor(Qt::green));
}

TEST_F(ShaderControlsTest, ConfiguredImageRescuesAPackWhoseDefaultImageFails)
{
    const auto dir =
        qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/missing-default");
    ASSERT_TRUE(QDir().mkpath(dir));
    QFile metadata(dir + QStringLiteral("/metadata.json"));
    ASSERT_TRUE(metadata.open(QIODevice::WriteOnly));
    // The float takes scalar slot 0 and the image image slot 0: only the image
    // owns the image slot whose default failed.
    metadata.write(R"({"id":"missing-default","name":"Missing","fragmentShader":"effect.frag","parameters":[
        {"id":"count","name":"Count","type":"float","default":1},
        {"id":"photo","name":"Photo","type":"image","default":"missing.png"}]})");
    metadata.close();
    QFile shader(dir + QStringLiteral("/effect.frag"));
    ASSERT_TRUE(shader.open(QIODevice::WriteOnly));
    shader.write("vec4 pTerminal(vec2 uv) { return vec4(1.0); }");
    shader.close();
    const QString blue =
        qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/types/blue.png");
    // A library made after the pack exists, so its index holds the pack.
    ShaderLibrary fresh;
    ShaderLibrary::Refs refs;
    refs.background = {QStringLiteral("missing-default")};
    // The pack's own image is missing: without a configured one it fails, and says so.
    EXPECT_TRUE(fresh.build(refs, {}).background.empty());
    ASSERT_EQ(fresh.problems().size(), 1);
    EXPECT_TRUE(fresh.problems().front().startsWith(QStringLiteral("shader missing-default: ")))
        << fresh.problems().front().toStdString();
    // The config names an image for that slot, and the pack draws with it.
    const auto configured =
        fresh.build(refs, {{QStringLiteral("missing-default"), QVariantMap{{QStringLiteral("photo"), blue}}}});
    ASSERT_EQ(configured.background.size(), 1u);
    EXPECT_EQ(configured.background.front()->images()[0].pixelColor(0, 0), QColor(Qt::blue));
    EXPECT_TRUE(fresh.problems().isEmpty());
    // A value that is not a path does not fall back to the pack's default,
    // which would then be read as the user's own trusted path.
    EXPECT_TRUE(fresh.build(refs, {{QStringLiteral("missing-default"), QVariantMap{{QStringLiteral("photo"), 5}}}})
                    .background.empty());
    EXPECT_EQ(fresh.problems().filter(QStringLiteral("not an image path")).size(), 1);
    // A configured image that fails too still fails the pack.
    EXPECT_TRUE(fresh
                    .build(refs,
                           {{QStringLiteral("missing-default"),
                             QVariantMap{{QStringLiteral("photo"), dir + QStringLiteral("/absent.png")}}}})
                    .background.empty());
    EXPECT_TRUE(QDir(dir).removeRecursively());
}

TEST_F(ShaderControlsTest, ConfiguredValuesThatApplyNowhereAreProblems)
{
    ShaderLibrary::Refs refs;
    refs.background = {QStringLiteral("types")};
    const QVariantMap wrong{{QStringLiteral("cuont"), 3},
                            {QStringLiteral("count"), 99},
                            {QStringLiteral("tint"), QStringLiteral("not a colour")},
                            {QStringLiteral("enabled"), true}};
    // The pack still draws, with its defaults where the values were wrong.
    ASSERT_EQ(library.build(refs, {{QStringLiteral("types"), wrong}}).background.size(), 1u);
    const QStringList problems = library.problems();
    EXPECT_EQ(problems.filter(QStringLiteral("Shaders.params.types.cuont: the pack has no such parameter")).size(), 1);
    EXPECT_EQ(problems.filter(QStringLiteral("Shaders.params.types.count: the pack does not accept")).size(), 1);
    EXPECT_EQ(problems.filter(QStringLiteral("Shaders.params.types.tint: the pack does not accept")).size(), 1);
    EXPECT_TRUE(problems.filter(QStringLiteral("types.enabled")).isEmpty());
    // The program is cached by its values: the same config reports them again.
    library.build(refs, {{QStringLiteral("types"), wrong}});
    EXPECT_EQ(library.problems(), problems);
    library.build(refs, {{QStringLiteral("types"), QVariantMap{{QStringLiteral("count"), 3}}}});
    EXPECT_TRUE(library.problems().isEmpty()) << library.problems().join(QLatin1Char('\n')).toStdString();
    // A JSON number is a double: a whole one is an int.
    library.build(refs, {{QStringLiteral("types"), QVariantMap{{QStringLiteral("count"), 3.0}}}});
    EXPECT_TRUE(library.problems().isEmpty()) << library.problems().join(QLatin1Char('\n')).toStdString();
    // The same rule as for scripts and D-Bus: Phosphor alone would accept these.
    const QVariantMap loose{{QStringLiteral("enabled"), 1}, {QStringLiteral("count"), QStringLiteral("3")}};
    ASSERT_EQ(library.build(refs, {{QStringLiteral("types"), loose}}).background.size(), 1u);
    EXPECT_EQ(library.problems().filter(QStringLiteral("the pack does not accept")).size(), 2)
        << library.problems().join(QLatin1Char('\n')).toStdString();
    for (const QVariant& fraction : {QVariant(1.6), QVariant(QStringLiteral("nan"))}) {
        library.build(refs, {{QStringLiteral("types"), QVariantMap{{QStringLiteral("count"), fraction}}}});
        EXPECT_EQ(library.problems().filter(QStringLiteral("types.count: the pack does not accept")).size(), 1)
            << fraction.toString().toStdString();
    }
    // A pack that fails on its images lists only that, not the values it never used.
    QVariantMap broken = wrong;
    broken.insert(QStringLiteral("photo"), 5);
    EXPECT_TRUE(library.build(refs, {{QStringLiteral("types"), broken}}).background.empty());
    EXPECT_EQ(library.problems().filter(QStringLiteral("not an image path")).size(), 1);
    EXPECT_TRUE(library.problems().filter(QStringLiteral("Shaders.params.types.")).isEmpty())
        << library.problems().join(QLatin1Char('\n')).toStdString();
}

TEST_F(ShaderControlsTest, AMissingPackIsOneShortProblem)
{
    ShaderLibrary::Refs refs;
    refs.background = {QStringLiteral("no-such-pack")};
    EXPECT_TRUE(library.build(refs, {}).background.empty());
    // The list of every pack stays in the log, out of the notice.
    EXPECT_EQ(library.problems(),
              QStringList{QStringLiteral("shader no-such-pack: no shader pack named \"no-such-pack\"")});
}

TEST_F(ShaderControlsTest, PresetsStoreImagesRelativeToThePack)
{
    const QString inside =
        qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/types/blue.png");
    QVariantMap saved, values;
    ASSERT_TRUE(library
                    .savePreset(QStringLiteral("types"), QStringLiteral("Absolute image"),
                                {{QStringLiteral("photo"), inside}}, saved)
                    .isEmpty());
    ASSERT_TRUE(
        library.presetParameters(QStringLiteral("types"), saved[QStringLiteral("id")].toString(), values).isEmpty());
    EXPECT_EQ(values[QStringLiteral("photo")].toString(), QStringLiteral("blue.png"));
}

TEST_F(ShaderControlsTest, ConfiguredImageBudgetRecoversAfterRemovingOtherPacks)
{
    const auto base = qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/");
    QImage image(4096, 1024, QImage::Format_RGBA8888);
    image.fill(Qt::green);
    ShaderLibrary::Refs refs;
    for (int i = 0; i < 17; ++i) {
        const auto name = QStringLiteral("budget-%1").arg(i);
        const auto dir = base + name;
        ASSERT_TRUE(QDir().mkpath(dir));
        QFile metadata(dir + QStringLiteral("/metadata.json"));
        ASSERT_TRUE(metadata.open(QIODevice::WriteOnly));
        metadata.write(
            (QStringLiteral(
                 R"({"id":"%1","name":"Budget","fragmentShader":"effect.frag","parameters":[{"id":"photo","name":"Photo","type":"image","default":"image.png"}]})")
                 .arg(name))
                .toUtf8());
        metadata.close();
        QFile shader(dir + QStringLiteral("/effect.frag"));
        ASSERT_TRUE(shader.open(QIODevice::WriteOnly));
        shader.write("vec4 pTerminal(vec2 uv){return vec4(1.0);}");
        shader.close();
        ASSERT_TRUE(image.save(dir + QStringLiteral("/image.png")));
        refs.background.push_back(name);
    }
    {
        ShaderLibrary bounded;
        auto full = bounded.build(refs, {});
        EXPECT_EQ(full.background.size(), 16u);
        // Another window builds the same chains: the pack over the budget is
        // not decoded and compiled again only to be dropped.
        static int budgetWarnings = 0;
        budgetWarnings = 0;
        const auto previous = qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& message) {
            if (message.contains(QStringLiteral("decoded-image budget")))
                ++budgetWarnings;
        });
        EXPECT_EQ(bounded.build(refs, {}).background.size(), 16u);
        qInstallMessageHandler(previous);
        EXPECT_EQ(budgetWarnings, 0);
        full = {};
        refs.background = {QStringLiteral("budget-16")};
        auto recovered = bounded.build(refs, {});
        ASSERT_EQ(recovered.background.size(), 1u);
        EXPECT_EQ(recovered.background.front()->images()[0].pixelColor(0, 0), QColor(Qt::green));
    }
    for (int i = 0; i < 17; ++i)
        EXPECT_TRUE(QDir(base + QStringLiteral("budget-%1").arg(i)).removeRecursively());
}

TEST(ShaderGeometryPacks, LoadsImportedMeshesAndRejectsInvalidMetadata)
{
    const auto base = qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/");
    const auto write = [](const QString& path, const QByteArray& bytes) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };
    // The keys of the mesh pass, after its vertexShader and fragmentShader.
    const std::vector<std::pair<QByteArray, bool>> cases{
        {R"("mesh":"mesh.obj","instances":2)", true},
        {R"("vertexCount":3)", true},
        {R"("vertexCount":3.5)", false},
        {R"("vertexCount":3,"instances":0)", false},
        {R"("mesh":"mesh.obj","vertexCount":3)", false},
        {R"("mesh":"../mesh-outside.obj")", false},
        {R"("mesh":"escape.obj")", false},
        {R"("vertexCount":3,"typo":true)", false},
        {R"("instances":2)", false},
        {R"("vertexCount":3,"invocations":[1,1,1])", false},
        {R"("objects":[{"id":"pivot","spin":[0,"$angle",0]},
            {"id":"body","parent":"pivot","mesh":"mesh.obj","translate":[1,0,0],"scale":2}])",
         true},
        {R"("objects":[{"id":"body","parent":"missing","mesh":"mesh.obj"}])", false},
        {R"("objects":[{"id":"a","mesh":"mesh.obj"},{"id":"a","mesh":"mesh.obj"}])", false},
        {R"("objects":[{"id":"a","mesh":"mesh.obj","rotate":[0,"$unknown",0]}])", false},
        {R"("objects":[{"id":"a","mesh":"mesh.obj","scale":[1,2]}])", false},
        {R"("instances":2,"objects":[{"id":"a","mesh":"mesh.obj"}])", false},
        {R"("objects":[{"id":"pivot"}])", false},
        {R"("objects":[{"id":"a","mesh":"escape.obj"}])", false},
    };
    ASSERT_TRUE(write(base + QStringLiteral("mesh-outside.obj"), "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n"));
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const auto name = QStringLiteral("geometry-test-%1").arg(i);
        const auto dir = base + name;
        ASSERT_TRUE(QDir().mkpath(dir));
        ASSERT_TRUE(
            write(dir + QStringLiteral("/metadata.json"),
                  "{\"id\":\"" + name.toUtf8() + "\",\"name\":\"" + name.toUtf8()
                      + "\",\"fragmentShader\":\"effect.frag\","
                        "\"parameters\":[{\"id\":\"angle\",\"name\":\"Angle\",\"type\":\"float\",\"default\":0,\"min\":"
                        "0,\"max\":360}],"
                        "\"graph\":{\"targets\":{\"scene\":{}},\"passes\":[{\"name\":\"scene\",\"kind\":\"mesh\","
                        "\"vertexShader\":\"mesh.vert\",\"fragmentShader\":\"effect.frag\",\"output\":\"scene\","
                      + cases[i].first + "},{\"name\":\"final\",\"kind\":\"fragment\",\"output\":\"out\"}]}}"));
        ASSERT_TRUE(write(dir + QStringLiteral("/effect.frag"), "vec4 pTerminal(vec2 uv){return vec4(1);}"));
        ASSERT_TRUE(write(dir + QStringLiteral("/mesh.vert"), "vec4 pMesh(){return vec4(0,0,0,1);}"));
        ASSERT_TRUE(write(dir + QStringLiteral("/mesh.obj"), "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n"));
        ASSERT_TRUE(QFile::link(base + QStringLiteral("mesh-outside.obj"), dir + QStringLiteral("/escape.obj")));
        ShaderLibrary library;
        ShaderLibrary::Refs refs;
        refs.background = {name};
        const auto chains = library.build(refs, {});
        EXPECT_EQ(chains.background.size(), cases[i].second ? 1u : 0u) << i;
        if (i == 0 && !chains.background.empty()) {
            const auto& mesh = chains.background[0]->graph()->passes()[0].program->geometry();
            EXPECT_EQ(mesh.vertices.size(), 3u);
            EXPECT_EQ(mesh.instances, 2);
        }
        if (i == 10 && !chains.background.empty()) {
            const auto& scene = chains.background[0]->graph()->passes()[0].program->geometry();
            ASSERT_EQ(scene.objects.size(), 2u);
            EXPECT_EQ(scene.objects[0].vertexCount, 0);
            EXPECT_EQ(scene.objects[0].spin[1].slot, 0);
            EXPECT_EQ(scene.objects[1].parent, 0);
            EXPECT_EQ(scene.objects[1].vertexCount, 3);
            EXPECT_FLOAT_EQ(scene.objects[1].scale[2].value, 2);
            EXPECT_TRUE(chains.background[0]->animated());
        }
        // Do not expose intentionally invalid fixtures to the bundled-pack test.
        ASSERT_TRUE(QDir(dir).removeRecursively());
    }
}

namespace {
/// Writes the pack @p name to the user's shader directory: @p metadata with
/// the id and name in front, and @p files. Builds it on the background chain,
/// and gives the program, or null with the problems of the build in @p problems.
AfterglowRender::ShaderProgramPtr buildPack(const QString& name, const QByteArray& metadata,
                                            const std::map<QString, QByteArray>& files, QString& problems)
{
    const QString dir =
        qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/") + name;
    QDir(dir).removeRecursively();
    QDir().mkpath(dir);
    const auto write = [](const QString& path, const QByteArray& bytes) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };
    bool written = write(dir + QStringLiteral("/metadata.json"),
                         "{\"id\":\"" + name.toUtf8() + "\",\"name\":\"" + name.toUtf8() + "\"," + metadata + "}");
    for (const auto& [file, bytes] : files)
        written = written && write(dir + QLatin1Char('/') + file, bytes);
    EXPECT_TRUE(written);
    ShaderLibrary library;
    ShaderLibrary::Refs refs;
    refs.background = {name};
    const auto chains = library.build(refs, {});
    problems = library.problems().join(QLatin1Char('\n'));
    QDir(dir).removeRecursively();
    return chains.background.empty() ? nullptr : chains.background.front();
}

const QByteArray PlainStage = "vec4 pTerminal(vec2 uv){return vec4(1);}";
} // namespace

// Afterglow refuses each shape key of the old metadata, and the message
// names the field of the graph key that replaces it.
TEST(ShaderGraphPacks, EachOldShapeKeyIsRefusedWithItsReplacement)
{
    const std::vector<std::pair<QByteArray, QString>> keys{
        {R"("multipass":true)", QStringLiteral("graph.passes")},
        {R"("bufferShader":"buffer.frag")", QStringLiteral("graph.passes[].fragmentShader")},
        {R"("bufferShaders":["buffer.frag"])", QStringLiteral("graph.passes[].fragmentShader")},
        {R"("bufferFeedback":true)", QStringLiteral("graph.targets.<name>.feedback")},
        {R"("bufferScale":0.5)", QStringLiteral("graph.targets.<name>.scale")},
        {R"("halfFloatBuffers":false)", QStringLiteral("graph.targets.<name>.format")},
        {R"("bufferWrap":"repeat")", QStringLiteral("graph.targets.<name>.wrap")},
        {R"("bufferWraps":["repeat"])", QStringLiteral("graph.targets.<name>.wrap")},
        {R"("bufferFilter":"nearest")", QStringLiteral("graph.targets.<name>.filter")},
        {R"("bufferFilters":["nearest"])", QStringLiteral("graph.targets.<name>.filter")},
        {R"("depthBuffer":true)", QStringLiteral("graph.passes[].auxOutput")},
        {R"("vertexShader":"effect.vert")", QStringLiteral("graph.passes[].quadVertexShader")},
        {R"("geometryPasses":[null])", QStringLiteral("graph.passes[] of kind \"mesh\"")},
        {R"("windowBackground":true)", QStringLiteral("graph.windowBackground")},
    };
    for (const auto& [key, replacement] : keys) {
        SCOPED_TRACE(key.toStdString());
        QString problems;
        const auto program = buildPack(QStringLiteral("old-key"), "\"fragmentShader\":\"effect.frag\"," + key,
                                       {{QStringLiteral("effect.frag"), PlainStage},
                                        {QStringLiteral("buffer.frag"), PlainStage},
                                        {QStringLiteral("effect.vert"), "vec4 pVertex(vec2 uv){return vec4(uv,0,1);}"}},
                                       problems);
        EXPECT_FALSE(program);
        const QString name = QString::fromUtf8(key.mid(1, key.indexOf('"', 1) - 1));
        EXPECT_TRUE(problems.contains(QStringLiteral("metadata key %1 is gone: use %2").arg(name, replacement)))
            << problems.toStdString();
    }
}

// The fields of a script graph that a pack takes from elsewhere, and the keys
// that no graph has, are refused with a message.
TEST(ShaderGraphPacks, TheGraphKeyRefusesWhatAPackCannotHave)
{
    const std::vector<std::pair<QByteArray, const char*>> cases{
        {R"({"chain":"text"})", "graph.chain is not for packs"},
        {R"({"uniforms":{}})", "graph.uniforms is not for packs"},
        {R"({"includes":{}})", "graph.includes is not for packs"},
        {R"({"frameRate":30})", "graph.frameRate is not for packs"},
        {R"({"typo":1})", "Unknown graph setting: typo"},
        {R"({"buffers":{"data":{"bytes":16,"layout":"uint a[];","readback":16}}})", "readback is for script graphs"},
        {R"({"targets":{"a":{"format":"rgb8"}}})", "format is"},
        {R"({"passes":[{"name":"final","kind":"fragment","fragmentShader":"other.frag","output":"out"}]})",
         "uses the top-level fragmentShader"},
        {R"({"passes":[{"name":"a","kind":"fragment","output":"a"},{"name":"final","kind":"fragment","output":"out"}]})",
         "a fragment pass needs fragmentShader"},
        {R"({"passes":[{"name":"a","kind":"compute","fragmentShader":"other.frag"},{"name":"final","kind":"fragment","output":"out"}]})",
         "a compute pass has no fragmentShader"},
        {R"({"passes":[{"name":"final","kind":"fragment","inputs":{"x":{"kind":"target"}},"output":"out"}]})",
         "An input is"},
        {R"({"passes":[]})", "1 to 16 passes"},
    };
    for (const auto& [graph, words] : cases) {
        SCOPED_TRACE(graph.toStdString());
        QString problems;
        const auto program = buildPack(
            QStringLiteral("graph-refused"), "\"fragmentShader\":\"effect.frag\",\"graph\":" + graph,
            {{QStringLiteral("effect.frag"), PlainStage}, {QStringLiteral("other.frag"), PlainStage}}, problems);
        EXPECT_FALSE(program);
        EXPECT_TRUE(problems.contains(QLatin1String(words))) << problems.toStdString();
    }
}

// A pack graph with a compute pass and a storage buffer loads and bakes. Its
// parameters are its uniforms: p_<id>, and u_<id> as in a script graph.
TEST(ShaderGraphPacks, APackGraphWithAComputePassLoadsAndBakes)
{
    QString problems;
    const auto program = buildPack(
        QStringLiteral("graph-compute"),
        R"("fragmentShader":"effect.frag","parameters":[{"id":"gain","name":"Gain","type":"float","default":0.5,"min":0,"max":1}],)"
        R"("graph":{"buffers":{"hits":{"bytes":64,"layout":"uint count[];","clear":"frame"}},"passes":[)"
        R"({"name":"count","kind":"compute","computeShader":"count.comp","invocations":[16,1,1],"localSize":[16,1,1],"writes":["hits"]},)"
        R"({"name":"final","kind":"fragment","reads":["hits"],"output":"out"}]})",
        {{QStringLiteral("effect.frag"),
          "vec4 pTerminal(vec2 uv){return vec4(float(hits.count[0]) * u_gain * p_gain);}"},
         {QStringLiteral("count.comp"), "void pCompute(uvec3 id){ atomicAdd(hits.count[0], 1u); }"}},
        problems);
    ASSERT_TRUE(program) << problems.toStdString();
    const GraphProgram* graph = program->graph();
    ASSERT_TRUE(graph);
    EXPECT_TRUE(graph->pack());
    ASSERT_EQ(graph->passes().size(), 2u);
    EXPECT_TRUE(graph->passes()[0].compute);
    EXPECT_EQ(graph->passes()[0].groups, (std::array<std::uint32_t, 3>{1, 1, 1}));
    ASSERT_EQ(graph->buffers().size(), 1u);
    EXPECT_TRUE(graph->buffers()[0].settings.clearEachFrame);
    EXPECT_TRUE(graph->hasCompute());
}

namespace {
bool writeShaderFixture(const QString& path, const QByteArray& bytes, bool atomic = false)
{
    if (atomic) {
        QSaveFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
    }
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}
bool waitForShaderChange(const int& count, int previous, int timeout = 3000)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeout) {
        QCoreApplication::processEvents();
        if (count > previous)
            return true;
        QThread::msleep(5);
    }
    return false;
}
const QByteArray ShaderBody = "vec4 pTerminal(vec2 uv){return vec4(shade());}\n";
/// A pack in the user's shader directory whose effect.frag is @p fragment.
/// Returns the pack directory.
QString writePack(const QString& name, const QByteArray& fragment)
{
    const auto dir =
        qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders/") + name;
    if (!QDir().mkpath(dir)
        || !writeShaderFixture(dir + QStringLiteral("/metadata.json"),
                               "{\"id\":\"" + name.toUtf8() + "\",\"name\":\"" + name.toUtf8()
                                   + "\",\"fragmentShader\":\"effect.frag\"}")
        || !writeShaderFixture(dir + QStringLiteral("/effect.frag"), fragment))
        return {};
    return dir;
}
}

TEST(ShaderPackMetadata, SettleSecondsIsCheckedAndAgeOnlyPacksSettle)
{
    const std::vector<std::pair<QByteArray, bool>> cases{
        {"0.5", true}, {"600", true}, {"0", false}, {"-1", false}, {"601", false}, {"\"2\"", false}, {"true", false},
    };
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const auto name = QStringLiteral("settle-test-%1").arg(i);
        const auto dir =
            writePack(name, "vec4 pTerminal(vec2 uv){return terminalTexel(uv) * min(cursorAge(), 1.0);}\n");
        ASSERT_FALSE(dir.isEmpty());
        ASSERT_TRUE(writeShaderFixture(dir + QStringLiteral("/metadata.json"),
                                       "{\"id\":\"" + name.toUtf8() + "\",\"name\":\"" + name.toUtf8()
                                           + "\",\"fragmentShader\":\"effect.frag\",\"settleSeconds\":" + cases[i].first
                                           + "}"));
        ShaderLibrary library;
        ShaderLibrary::Refs refs;
        refs.background = {name};
        const auto chains = library.build(refs, {});
        EXPECT_EQ(chains.background.size(), cases[i].second ? 1u : 0u) << i;
        if (i == 0 && !chains.background.empty()) {
            EXPECT_FLOAT_EQ(chains.background[0]->settleSeconds(), 0.5f);
        }
        ASSERT_TRUE(QDir(dir).removeRecursively());
    }

    // The packs that only event ages move go idle after their settle time.
    ShaderLibrary library;
    const std::vector<std::tuple<QString, unsigned, float>> packs{
        {QStringLiteral("cursor-trail"), CursorAge, 2.0f},
        {QStringLiteral("phosphor-cursor"), CursorAge | SignalAge, 2.0f},
        {QStringLiteral("glasshouse-mullion"), FocusAge | SignalAge, 12.0f},
    };
    for (const auto& [pack, ages, settle] : packs) {
        SCOPED_TRACE(pack.toStdString());
        ShaderLibrary::Refs refs;
        refs.pane = {pack};
        const auto chains = library.build(refs, {});
        ASSERT_EQ(chains.pane.size(), 1u);
        EXPECT_FALSE(chains.pane[0]->animated());
        EXPECT_EQ(chains.pane[0]->eventAges(), ages);
        EXPECT_FLOAT_EQ(chains.pane[0]->settleSeconds(), settle);
    }
}

TEST(ShaderReload, MissingIncludeRecoversThroughNewParentDirectories)
{
    const auto dir = writePack(QStringLiteral("reload-missing"), "#include \"new/deeper/shade.glsl\"\n" + ShaderBody);
    ASSERT_FALSE(dir.isEmpty());
    const auto path = dir + QStringLiteral("/new/deeper/shade.glsl");
    ShaderLibrary library;
    ShaderLibrary::Refs refs;
    refs.window = {QStringLiteral("reload-missing")};
    int changes = 0;
    QObject::connect(&library, &ShaderLibrary::changed, &library, [&] {
        ++changes;
    });
    EXPECT_TRUE(library.build(refs, {}).window.empty());
    ASSERT_TRUE(QDir().mkpath(QFileInfo(path).absolutePath()));
    const int before = changes;
    ASSERT_TRUE(writeShaderFixture(path, "float shade(){return 1.;}\n"));
    ASSERT_TRUE(waitForShaderChange(changes, before));
    EXPECT_EQ(library.build(refs, {}).window.size(), 1u);
    ASSERT_TRUE(QDir(dir).removeRecursively());
}

TEST(ShaderReload, MissingNestedIncludesRecoverAndStayWatchedAfterAtomicReplacement)
{
    const auto dir = writePack(QStringLiteral("reload-nested"), "#include \"color.glsl\"\n" + ShaderBody);
    ASSERT_FALSE(dir.isEmpty());
    const auto include = dir + QStringLiteral("/color.glsl");
    const auto nested = dir + QStringLiteral("/nested/tint.glsl");
    ShaderLibrary library;
    ShaderLibrary::Refs refs;
    refs.window = {QStringLiteral("reload-nested")};
    int changes = 0;
    QObject::connect(&library, &ShaderLibrary::changed, &library, [&] {
        ++changes;
    });
    EXPECT_TRUE(library.build(refs, {}).window.empty());
    ASSERT_TRUE(writeShaderFixture(include, "#include \"nested/tint.glsl\"\n"));
    ASSERT_TRUE(waitForShaderChange(changes, 0));
    EXPECT_TRUE(library.build(refs, {}).window.empty());
    int before = changes;
    ASSERT_TRUE(QDir().mkpath(QFileInfo(nested).absolutePath()));
    ASSERT_TRUE(writeShaderFixture(nested, "float shade(){return 0.25;}\n"));
    ASSERT_TRUE(waitForShaderChange(changes, before));
    auto first = library.build(refs, {});
    ASSERT_EQ(first.window.size(), 1u);
    for (bool atomic : {false, true, false}) {
        before = changes;
        ASSERT_TRUE(writeShaderFixture(
            nested, atomic ? "float shade(){return 0.75;}\n" : "float shade(){return 0.5;}\n", atomic));
        ASSERT_TRUE(waitForShaderChange(changes, before));
        auto rebuilt = library.build(refs, {});
        ASSERT_EQ(rebuilt.window.size(), 1u);
        EXPECT_NE(rebuilt.window.front(), first.window.front());
        first = std::move(rebuilt);
    }
    // Dropping references retires the include watches. (The pack's own stage
    // stays with the registry, which reports edits to any pack.) With nothing
    // cached no edit could emit changed(), so the watched set is the check.
    EXPECT_TRUE(library.watchedPaths().contains(include));
    EXPECT_TRUE(library.watchedPaths().contains(nested));
    library.build({}, {});
    EXPECT_FALSE(library.watchedPaths().contains(include));
    EXPECT_FALSE(library.watchedPaths().contains(nested));
    ASSERT_TRUE(QDir(dir).removeRecursively());
}

// The include is reached through links outside the pack, which the registry
// does not watch: only the watch of the include follows them.
TEST(ShaderReload, AnIncludeThroughALinkThatIsRetargetedRebuilds)
{
    const auto dir = writePack(QStringLiteral("reload-linked"), "#include \"lib/color.glsl\"\n" + ShaderBody);
    ASSERT_FALSE(dir.isEmpty());
    QTemporaryDir outside;
    ASSERT_TRUE(outside.isValid());
    for (const char* name : {"a", "b"})
        ASSERT_TRUE(QDir().mkpath(outside.filePath(QString::fromLatin1(name))));
    // The two targets have the same size, modification time and change
    // time, in the milliseconds that the signature reads: only the target
    // that the signature resolves tells them apart. No call sets a change
    // time, so the times are set until the kernel gives both the same one.
    const QString targetA = outside.filePath(QStringLiteral("a/color.glsl"));
    const QString targetB = outside.filePath(QStringLiteral("b/color.glsl"));
    ASSERT_TRUE(writeShaderFixture(targetA, "float shade(){return 0.25;}\n"));
    ASSERT_TRUE(writeShaderFixture(targetB, "float shade(){return 0.50;}\n"));
    const auto changeTime = [](const QString& path) {
        return QFileInfo(path).metadataChangeTime().toMSecsSinceEpoch();
    };
    const timespec times[2] = {{1'600'000'000, 0}, {1'600'000'000, 0}};
    bool same = false;
    for (int attempt = 0; attempt < 1000 && !same; ++attempt) {
        ASSERT_EQ(::utimensat(AT_FDCWD, QFile::encodeName(targetA).constData(), times, 0), 0);
        ASSERT_EQ(::utimensat(AT_FDCWD, QFile::encodeName(targetB).constData(), times, 0), 0);
        same = changeTime(targetA) == changeTime(targetB);
    }
    ASSERT_TRUE(same);
    ASSERT_EQ(QFileInfo(targetA).size(), QFileInfo(targetB).size());
    ASSERT_EQ(QFileInfo(targetA).lastModified(), QFileInfo(targetB).lastModified());
    // lib -> OUTSIDE/current -> OUTSIDE/a
    const QString current = outside.filePath(QStringLiteral("current"));
    ASSERT_TRUE(QFile::link(outside.filePath(QStringLiteral("a")), current));
    ASSERT_TRUE(QFile::link(current, dir + QStringLiteral("/lib")));
    ShaderLibrary library;
    ShaderLibrary::Refs refs;
    refs.window = {QStringLiteral("reload-linked")};
    int changes = 0;
    QObject::connect(&library, &ShaderLibrary::changed, &library, [&] {
        ++changes;
    });
    auto first = library.build(refs, {});
    ASSERT_EQ(first.window.size(), 1u);
    const auto rebuilds = [&](const std::function<void()>& change) {
        const int before = changes;
        change();
        ASSERT_TRUE(waitForShaderChange(changes, before));
        auto rebuilt = library.build(refs, {});
        ASSERT_EQ(rebuilt.window.size(), 1u);
        EXPECT_NE(rebuilt.window.front(), first.window.front());
        first = std::move(rebuilt);
    };
    // The link retargeted as dotfile managers do it: a new one renamed over the old.
    rebuilds([&] {
        const QString next = current + QStringLiteral(".next");
        ASSERT_TRUE(QFile::link(outside.filePath(QStringLiteral("b")), next));
        ASSERT_EQ(::rename(QFile::encodeName(next).constData(), QFile::encodeName(current).constData()), 0);
    });
    // An edit of the new target, through the link.
    rebuilds([&] {
        ASSERT_TRUE(writeShaderFixture(targetB, "float shade(){return 1.0;}\n"));
    });
    ASSERT_TRUE(QDir(dir).removeRecursively());
}

TEST(ShaderReload, UnrelatedDirectoryWritesDoNotInvalidateCachedPrograms)
{
    const auto dir = writePack(QStringLiteral("reload-unrelated"),
                               "#include \"p_generated.glsl\"\nfloat shade(){return 1.;}\n" + ShaderBody);
    ASSERT_FALSE(dir.isEmpty());
    ShaderLibrary library;
    ShaderLibrary::Refs refs;
    refs.window = {QStringLiteral("reload-unrelated")};
    auto first = library.build(refs, {});
    ASSERT_EQ(first.window.size(), 1u);
    int changes = 0;
    QObject::connect(&library, &ShaderLibrary::changed, &library, [&] {
        ++changes;
    });
    ASSERT_TRUE(writeShaderFixture(dir + QStringLiteral("/p_generated.glsl"), "editor helper"));
    ASSERT_TRUE(writeShaderFixture(dir + QStringLiteral("/unrelated.txt"), "unrelated"));
    EXPECT_FALSE(waitForShaderChange(changes, 0, 500));
    EXPECT_EQ(library.build(refs, {}).window.front(), first.window.front());
    ASSERT_TRUE(QDir(dir).removeRecursively());
}

TEST(ShaderReload, OneEditRebuildsOnceAndOnlyItsPack)
{
    const auto edited = writePack(QStringLiteral("reload-edited"), "float shade(){return 1.;}\n" + ShaderBody);
    const auto other = writePack(QStringLiteral("reload-other"), "float shade(){return 1.;}\n" + ShaderBody);
    ASSERT_FALSE(edited.isEmpty());
    ASSERT_FALSE(other.isEmpty());
    ShaderLibrary library;
    ShaderLibrary::Refs refs;
    refs.window = {QStringLiteral("reload-edited"), QStringLiteral("reload-other")};
    const auto first = library.build(refs, {});
    ASSERT_EQ(first.window.size(), 2u);
    int changes = 0;
    // A window rebuilds on each signal, as TerminalWindow::applyShaders does.
    AfterglowRender::ShaderChains rebuilt;
    QObject::connect(&library, &ShaderLibrary::changed, &library, [&] {
        ++changes;
        rebuilt = library.build(refs, {});
    });
    ASSERT_TRUE(
        writeShaderFixture(edited + QStringLiteral("/effect.frag"), "float shade(){return 0.5;}\n" + ShaderBody));
    ASSERT_TRUE(waitForShaderChange(changes, 0));
    // The registry and the include watch both see the edit; only one rebuilds.
    EXPECT_FALSE(waitForShaderChange(changes, 1, 500));
    ASSERT_EQ(rebuilt.window.size(), 2u);
    EXPECT_NE(rebuilt.window[0], first.window[0]);
    EXPECT_EQ(rebuilt.window[1], first.window[1]);
    ASSERT_TRUE(QDir(edited).removeRecursively());
    ASSERT_TRUE(QDir(other).removeRecursively());
}

TEST(ShaderReload, OversizedStagesAreRefused)
{
    const auto dir = writePack(QStringLiteral("oversized"), ShaderBody + QByteArray(1100 * 1024, '\n'));
    ASSERT_FALSE(dir.isEmpty());
    ShaderLibrary library;
    ShaderLibrary::Refs refs;
    refs.window = {QStringLiteral("oversized")};
    EXPECT_TRUE(library.build(refs, {}).window.empty());
    ASSERT_TRUE(QDir(dir).removeRecursively());
}

TEST(ShaderLibraryPriority, UserPacksAndIncludesWinOverSystemOnes)
{
    // The system data directory exists only for this library.
    const QString system = qEnvironmentVariable("XDG_DATA_HOME") + QStringLiteral("/phosphor-works/shaders/terminal");
    const QString user = qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/phosphor-works/afterglow/shaders");
    auto pack = [](const QString& dir, const QByteArray& id, const QByteArray& parameter, const QByteArray& body) {
        return QDir().mkpath(dir)
            && writeShaderFixture(dir + QStringLiteral("/metadata.json"),
                                  "{\"id\":\"" + id + "\",\"name\":\"Priority\",\"fragmentShader\":\"effect.frag\",\"parameters\":"
                                  "[{\"id\":\"" + parameter + "\",\"name\":\"P\",\"type\":\"float\",\"default\":0}]}")
            && writeShaderFixture(dir + QStringLiteral("/effect.frag"), body);
    };
    const QByteArray body = "#include <priority-include.glsl>\n" + ShaderBody;
    ASSERT_TRUE(pack(system + QStringLiteral("/priority"), "priority-system", "system", body));
    ASSERT_TRUE(pack(user + QStringLiteral("/priority"), "priority-user", "user", body));
    ASSERT_TRUE(QDir().mkpath(system + QStringLiteral("/shared")));
    // The system include does not compile, so only the user's lets the pack load.
    ASSERT_TRUE(writeShaderFixture(system + QStringLiteral("/shared/priority-include.glsl"), "this is not GLSL\n"));
    ASSERT_TRUE(
        writeShaderFixture(user + QStringLiteral("/shared/priority-include.glsl"), "float shade(){return 1.;}\n"));
    {
        ShaderLibrary library;
        for (const QString& ref : {QStringLiteral("priority"), QStringLiteral("PRIORITY")}) {
            const auto parameters = library.parameters(ref);
            ASSERT_EQ(parameters.size(), 1) << ref.toStdString();
            EXPECT_EQ(parameters[0].toMap().value(QStringLiteral("id")).toString(), QStringLiteral("user"))
                << ref.toStdString();
        }
        ShaderLibrary::Refs refs;
        refs.window = {QStringLiteral("priority")};
        EXPECT_EQ(library.build(refs, {}).window.size(), 1u);
    }
    ASSERT_TRUE(QDir(system).removeRecursively());
    ASSERT_TRUE(QDir(user + QStringLiteral("/priority")).removeRecursively());
    ASSERT_TRUE(QFile::remove(user + QStringLiteral("/shared/priority-include.glsl")));
}

TEST(ShaderLibraryPackages, PackagePacksAnswerOnlyToTheirNamespacedId)
{
    ShaderLibrary library;
    const QString package = QStringLiteral(AFTERGLOW_EXAMPLES_DIR) + QStringLiteral("/packages/scripted-overview");
    auto build = [&](const QString& ref) {
        ShaderLibrary::Refs refs;
        refs.overview = ref;
        return library.build(refs, {}).overview.size();
    };
    EXPECT_EQ(build(QStringLiteral("scripted-overview.wall")), 0u);
    EXPECT_EQ(build(QStringLiteral("wall")), 0u);
    library.setPackageShaders({{QStringLiteral("scripted-overview"), package + QStringLiteral("/shaders")}});
    EXPECT_TRUE(library.packIds().contains(QStringLiteral("scripted-overview.wall")));
    EXPECT_EQ(build(QStringLiteral("scripted-overview.wall")), 1u);
    EXPECT_EQ(build(QStringLiteral("wall")), 0u);
    // Every lookup takes the namespaced id, and only it.
    const QString ref = QStringLiteral("scripted-overview.wall");
    EXPECT_FALSE(library.presets(ref).isEmpty());
    EXPECT_TRUE(library.presets(QStringLiteral("wall")).isEmpty());
    QVariantMap values;
    EXPECT_TRUE(library.presetParameters(ref, QStringLiteral("@defaults"), values).isEmpty());
    EXPECT_FALSE(library.presetParameters(QStringLiteral("wall"), QStringLiteral("@defaults"), values).isEmpty());
    EXPECT_FALSE(library.parameters(ref).isEmpty());
    EXPECT_TRUE(library.parameters(QStringLiteral("wall")).isEmpty());
    ShaderParameterValues packed;
    EXPECT_TRUE(library.validateParameters(ref, {}, packed).isEmpty());
    EXPECT_FALSE(library.validateParameters(QStringLiteral("wall"), {}, packed).isEmpty());
    EXPECT_EQ(build(QStringLiteral("phosphor-overview")), 1u);
    library.setPackageShaders({});
    EXPECT_EQ(build(QStringLiteral("scripted-overview.wall")), 0u);
}

// The bundled Agent Fleet package: its rim builds as a pane pack and its
// overview as the overview pack, each by its namespaced id. The overview
// draws the flat overview, so it defines the card test that the pointer
// uses to find a card.
TEST(ShaderLibraryPackages, TheAgentFleetPacksBuildByTheirPackageIds)
{
    ShaderLibrary library;
    library.setPackageShaders(
        {{QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_SHADER_DATA_DIR "/packages/agent-fleet/shaders")}});
    ShaderLibrary::Refs refs;
    refs.pane = {QStringLiteral("agent-fleet.rim")};
    refs.overview = QStringLiteral("agent-fleet.overview");
    const ShaderChains chains = library.build(refs, {});
    ASSERT_EQ(chains.pane.size(), 1u);
    EXPECT_TRUE(chains.pane.front()->shader().isValid());
    ASSERT_EQ(chains.overview.size(), 1u);
    EXPECT_TRUE(chains.overview.front()->shader().isValid());
    EXPECT_TRUE(chains.overview.front()->hasOverviewCard());
    library.setPackageShaders({});
}

// Shaders.overlayTransition fills its own chain, and only that one, with a
// bundled pack or with a package's pack by its namespaced id.
TEST(ShaderLibraryPackages, OverlayTransitionBuildsItsChainFromABundledOrPackagePack)
{
    ShaderLibrary library;
    const QString package = QStringLiteral(AFTERGLOW_EXAMPLES_DIR) + QStringLiteral("/packages/scripted-overview");
    auto build = [&](const QString& ref) {
        ShaderLibrary::Refs refs;
        refs.overlayTransition = ref;
        return library.build(refs, {});
    };
    const auto bundled = build(QStringLiteral("overlay-fade"));
    ASSERT_EQ(bundled.overlayTransition.size(), 1u);
    EXPECT_TRUE(bundled.overview.empty());
    EXPECT_TRUE(bundled.tabTransition.empty());
    EXPECT_TRUE(bundled.paneEffects.empty());
    EXPECT_TRUE(build(QString()).overlayTransition.empty());

    EXPECT_TRUE(build(QStringLiteral("scripted-overview.wall")).overlayTransition.empty());
    library.setPackageShaders({{QStringLiteral("scripted-overview"), package + QStringLiteral("/shaders")}});
    EXPECT_EQ(build(QStringLiteral("scripted-overview.wall")).overlayTransition.size(), 1u);
    EXPECT_TRUE(build(QStringLiteral("wall")).overlayTransition.empty());
    library.setPackageShaders({});
    EXPECT_TRUE(build(QStringLiteral("scripted-overview.wall")).overlayTransition.empty());
}

// A package's packs are checked when the package loads, but the library loads
// every pack in its shaders directory. A pack added or changed afterwards must
// still be in a directory that the loader takes and declare its namespaced id,
// and never shadows a bundled pack.
TEST(ShaderLibraryPackages, APackagePackWithAnotherIdIsLeftOut)
{
    const QString source =
        QStringLiteral(AFTERGLOW_EXAMPLES_DIR) + QStringLiteral("/packages/scripted-overview/shaders/wall");
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString wall = tmp.filePath(QStringLiteral("shaders/wall"));
    ASSERT_TRUE(QDir().mkpath(wall));
    ASSERT_TRUE(QFile::copy(source + QStringLiteral("/effect.frag"), wall + QStringLiteral("/effect.frag")));
    QFile metadata(source + QStringLiteral("/metadata.json"));
    ASSERT_TRUE(metadata.open(QIODevice::ReadOnly));
    const QByteArray original = metadata.readAll();
    ASSERT_TRUE(original.contains("\"scripted-overview.wall\""));
    const auto writeMetadata = [&](const QByteArray& bytes) {
        QFile out(wall + QStringLiteral("/metadata.json"));
        return out.open(QIODevice::WriteOnly | QIODevice::Truncate) && out.write(bytes) == bytes.size();
    };
    ShaderLibrary library;
    auto build = [&](const QString& ref) {
        ShaderLibrary::Refs refs;
        refs.overview = ref;
        return library.build(refs, {}).overview.size();
    };
    const QMap<QString, QString> packages{
        {QStringLiteral("scripted-overview"), tmp.filePath(QStringLiteral("shaders"))}};

    // It claims the id of the bundled Phosphor Overview pack.
    QByteArray claimed = original;
    claimed.replace("\"scripted-overview.wall\"", "\"phosphor-overview\"");
    ASSERT_TRUE(writeMetadata(claimed));
    library.setPackageShaders(packages);
    EXPECT_FALSE(library.packIds().contains(QStringLiteral("scripted-overview.wall")));
    EXPECT_EQ(build(QStringLiteral("scripted-overview.wall")), 0u);
    EXPECT_EQ(build(QStringLiteral("phosphor-overview")), 1u);

    // An id that no other pack declares: the registry keeps the pack, so only
    // the check of the id that it declares can leave it out.
    QByteArray unrelated = original;
    unrelated.replace("\"scripted-overview.wall\"", "\"unrelated-id\"");
    ASSERT_TRUE(writeMetadata(unrelated));
    library.setPackageShaders({});
    library.setPackageShaders(packages);
    EXPECT_FALSE(library.packIds().contains(QStringLiteral("scripted-overview.wall")));
    EXPECT_EQ(build(QStringLiteral("scripted-overview.wall")), 0u);
    EXPECT_EQ(build(QStringLiteral("unrelated-id")), 0u);

    // A directory that the package loader does not take as a pack, with the
    // id that its name would give it.
    const QString none = tmp.filePath(QStringLiteral("shaders/none"));
    ASSERT_TRUE(QDir().mkpath(none));
    ASSERT_TRUE(QFile::copy(source + QStringLiteral("/effect.frag"), none + QStringLiteral("/effect.frag")));
    QByteArray reserved = original;
    reserved.replace("\"scripted-overview.wall\"", "\"scripted-overview.none\"");
    QFile noneMetadata(none + QStringLiteral("/metadata.json"));
    ASSERT_TRUE(noneMetadata.open(QIODevice::WriteOnly) && noneMetadata.write(reserved) == reserved.size());
    noneMetadata.close();
    library.setPackageShaders({});
    library.setPackageShaders(packages);
    EXPECT_FALSE(library.packIds().contains(QStringLiteral("scripted-overview.none")));
    EXPECT_EQ(build(QStringLiteral("scripted-overview.none")), 0u);

    // With its own id back, it answers again.
    ASSERT_TRUE(writeMetadata(original));
    library.setPackageShaders({});
    library.setPackageShaders(packages);
    EXPECT_TRUE(library.packIds().contains(QStringLiteral("scripted-overview.wall")));
    EXPECT_EQ(build(QStringLiteral("scripted-overview.wall")), 1u);
}

// The library takes the user's packs and presets from the directory that it
// is given, which Application makes the directory of the config file.
TEST(ShaderLibraryDirectories, PacksAndPresetsComeFromTheGivenDirectory)
{
    QTemporaryDir elsewhere;
    ASSERT_TRUE(elsewhere.isValid());
    const QString pack = elsewhere.filePath(QStringLiteral("shaders/elsewhere-only"));
    ASSERT_TRUE(QDir().mkpath(pack));
    const QByteArray metadata = R"({"id":"elsewhere-only","name":"Elsewhere","fragmentShader":"effect.frag"})";
    const QByteArray source = "vec4 pTerminal(vec2 uv) { return vec4(1.0); }";
    for (const auto& [name, bytes] :
         {std::pair{QStringLiteral("/metadata.json"), metadata}, std::pair{QStringLiteral("/effect.frag"), source}}) {
        QFile file(pack + name);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(bytes), bytes.size());
    }
    ShaderLibrary usual;
    EXPECT_FALSE(usual.packIds().contains(QStringLiteral("elsewhere-only")));
    ShaderLibrary beside(elsewhere.path());
    EXPECT_TRUE(beside.packIds().contains(QStringLiteral("elsewhere-only")));
    ShaderLibrary::Refs refs;
    refs.background = {QStringLiteral("elsewhere-only")};
    EXPECT_EQ(beside.build(refs, {}).background.size(), 1u) << beside.problems().join(QLatin1Char('\n')).toStdString();
    // A saved preset goes beside the packs, not into ~/.config/phosphor-works/afterglow.
    QVariantMap saved;
    ASSERT_TRUE(beside.savePreset(QStringLiteral("elsewhere-only"), QStringLiteral("Mine"), {}, saved).isEmpty());
    const QDir presets(elsewhere.filePath(QStringLiteral("shader-presets/surface")));
    EXPECT_EQ(presets.entryList({QStringLiteral("*.json")}, QDir::Files).size(), 1);
    const QDir userPresets(qEnvironmentVariable("XDG_CONFIG_HOME")
                           + QStringLiteral("/afterglow/shader-presets/surface"));
    EXPECT_FALSE(userPresets.exists(saved.value(QStringLiteral("id")).toString() + QStringLiteral(".json")));
}
