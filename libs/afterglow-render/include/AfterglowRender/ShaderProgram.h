// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/afterglowrender_export.h>

#include <PhosphorShaders/BaseUniforms.h>
#include <PhosphorShaders/CustomParamsKey.h>
#include <PhosphorShaders/ShaderParamPreamble.h>
#include <QImage>
#include <cstddef>
#include <vector>
#include <QByteArray>
#include <QHash>
#include <QString>
#include <QStringList>
#include <rhi/qshader.h>

#include <array>
#include <bit>
#include <cstdint>
#include <memory>

namespace AfterglowRender {

class GraphProgram;
struct GraphSpec;

/// The terminal tail of the uniform block (std140), after Phosphor's base
/// region. Mirrors data/shaders/shared/terminal_uniforms.glsl field for field;
/// that file documents each member.
struct alignas(16) TerminalUniformsTail
{
    float uCanvas[4];
    float uTargetSize[2];
    float uCellSize[2];
    float uTerminalRect[4];
    float uWindowSize[2];
    float uWindowMouse[2];
    float uCursorRect[4];
    float uPreviousCursorRect[4];
    float uCursorColor[4];
    float uPreviousCursorColor[4];
    std::int32_t uCursorState[4];
    float uEventAges[4]; ///< ages of the cursor move and the focus change, then the seed of each
    float uBackgroundColor[4];
    float uForegroundColor[4];
    float uThemeCursorColor[4];
    float uThemeCursorTextColor[4];
    float uSelectionBackgroundColor[4];
    float uSelectionForegroundColor[4];
    float uAudioLevels[4];
    float uScrollback[4];
    float uSignal[8][4]; ///< value, age, seed, 0
    float uPalette[256][4];
    float uOverlayTransition[4]; ///< progress, seed, unused, 1 in every pass of the overlay transition pack, its
                                 ///< buffer passes too
    float uGridRect[4]; ///< the pane's grid without its docks, window px; uTerminalRect outside a pane
};

/// Uniform block of terminal shaders (std140, binding 0): Phosphor's base
/// region, then the terminal tail.
struct alignas(16) TerminalUniforms
{
    PhosphorShaders::BaseUniforms base;
    TerminalUniformsTail terminal;
};

static_assert(offsetof(TerminalUniforms, terminal) == sizeof(PhosphorShaders::BaseUniforms));
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uTerminalRect) == 704);
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uCursorRect) == 736);
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uCursorState) == 800);
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uBackgroundColor) == 832);
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uAudioLevels) == 928);
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uSignal) == 960);
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uPalette) == 1088);
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uOverlayTransition) == 5184);
static_assert(offsetof(TerminalUniforms, terminal) + offsetof(TerminalUniformsTail, uGridRect) == 5200);
static_assert(sizeof(TerminalUniforms) == 5216);

inline constexpr int MaxShaderBuffers = PhosphorShaders::kMaxBufferPasses;
inline constexpr int MaxShaderImages = PhosphorShaders::kMaxImageSlots;
enum class ShaderWrap {
    Clamp,
    Repeat,
    Mirror
};
/// The event ages a program reads (ShaderProgram::eventAges()): bit i is
/// kind i of PostChain's newest event times.
enum EventAge : unsigned {
    CursorAge = 1u << 0,
    FocusAge = 1u << 1,
    SignalAge = 1u << 2
};
inline constexpr int EventAgeKinds = 3;
/// The slot of PostChain's newest event times that holds this kind.
inline constexpr std::size_t eventAgeIndex(EventAge kind)
{
    return std::size_t(std::countr_zero(unsigned(kind)));
}
static_assert(eventAgeIndex(SignalAge) + 1 == std::size_t(EventAgeKinds), "EventAgeKinds counts every EventAge bit");
/// Triangle geometry. Empty vertices select procedural generation with gl_VertexIndex.
struct ShaderMeshVertex
{
    float position[3];
    float normal[3];
    float uv[2];
};
inline constexpr int MaxSceneObjects = 64;
/// The vertices of one draw of a mesh pass, its draws (instances), and the
/// vertices of all its draws together.
inline constexpr int MaxMeshVertices = 3 * 1024 * 1024;
inline constexpr int MaxMeshInstances = 4096;
inline constexpr qint64 MaxMeshDrawnVertices = 12 * 1024 * 1024;
/// One transform component of a scene object: a constant, or the value of a
/// scalar pack parameter, so scripts and transitions can move objects.
struct ShaderSceneValue
{
    float value = 0.0f;
    int slot = -1; ///< customParams lane (0..31), or -1 for the constant
    float resolve(const std::array<float, 32>& params) const
    {
        return slot >= 0 ? params[std::size_t(slot)] : value;
    }
};
/// A node of a mesh pass's object hierarchy. Its world transform is its
/// parent's world transform, then translate, rotate (degrees about X, then Y,
/// then Z, plus spin degrees per second) and scale. Objects without vertices
/// are pivots: they carry a transform for their children but draw nothing.
struct ShaderSceneObject
{
    int parent = -1; ///< an earlier object, or -1 for a root
    int firstVertex = 0; ///< into the pass's vertices
    int vertexCount = 0;
    std::array<ShaderSceneValue, 3> translate{};
    std::array<ShaderSceneValue, 3> rotate{};
    std::array<ShaderSceneValue, 3> scale{ShaderSceneValue{1.0f}, ShaderSceneValue{1.0f}, ShaderSceneValue{1.0f}};
    std::array<ShaderSceneValue, 3> spin{};
};
/// The scene block (std140, binding 18): mirrors terminal_scene.glsl.
struct alignas(16) TerminalSceneUniforms
{
    float uObjectMatrix[MaxSceneObjects][16];
    float uObjectNormalMatrix[MaxSceneObjects][16];
};
static_assert(sizeof(TerminalSceneUniforms) == 8192);
/// The pane block (std140, binding 19): mirrors terminal_panes.glsl.
struct alignas(16) TerminalPaneUniforms
{
    /// Cards, focused, highlighted (the card the overview closes onto while
    /// it closes), overview open.
    std::int32_t uPaneState[4]{0, -1, -1, 0};
    float uOverview[4]{0.0f, 0.0f, 1e6f,
                       1e6f}; ///< open amount, highlight position, ages since open/close and highlight move
    /// Tabs with cards, the current tab, the card that the highlight last
    /// left (-1 for none).
    std::int32_t uTabState[4]{0, 0, -1, 0};
    float uTabTransition[4]{1.0f, 1.0f, 1e6f, 0.0f}; ///< progress, direction, age, running
    float uClosedRect[4]{};
    float uClosed[4]{1.0f, 0.0f, 0.0f, 0.0f}; ///< closing progress, showing
    float uPaneArea[4]{}; ///< where each tab lays out its panes, window px
    float uOverviewArea[4]{}; ///< where the overview can draw its cards, window px
    /// Seeds in [0, 1) of the overview's open or close, the highlight's move,
    /// the tab switch and the closing pane (see eventSeed() in the app).
    float uPaneSeeds[4]{};
};
static_assert(sizeof(TerminalPaneUniforms) == 144);
// The std140 offsets of terminal_panes.glsl: a reorder that keeps the size fails here.
static_assert(offsetof(TerminalPaneUniforms, uOverview) == 16);
static_assert(offsetof(TerminalPaneUniforms, uTabState) == 32);
static_assert(offsetof(TerminalPaneUniforms, uTabTransition) == 48);
static_assert(offsetof(TerminalPaneUniforms, uClosedRect) == 64);
static_assert(offsetof(TerminalPaneUniforms, uClosed) == 80);
static_assert(offsetof(TerminalPaneUniforms, uPaneArea) == 96);
static_assert(offsetof(TerminalPaneUniforms, uOverviewArea) == 112);
static_assert(offsetof(TerminalPaneUniforms, uPaneSeeds) == 128);
/// One card of the pane cards buffer (std430, binding 22): mirrors
/// TerminalPaneCard in terminal_panes.glsl. The buffer has any number of them.
struct alignas(16) TerminalPaneCard
{
    float rect[4]{}; ///< the card's pane, window px
    float source[4]{}; ///< uv rectangle in the card's source
    std::int32_t tab[4]{}; ///< tab, source (0 input, 1 tab, 2 atlas), index in tab
    float life[4]{}; ///< opening progress, the edge it opened from, context progress, context
    float pulse[4]{}; ///< pulse progress, effect, palette colour; the context before the last change
    float seeds[4]{}; ///< seeds in [0, 1) of its opening, its last context change and its pulse; 0
};
static_assert(sizeof(TerminalPaneCard) == 96);
static_assert(offsetof(TerminalPaneCard, source) == 16);
static_assert(offsetof(TerminalPaneCard, tab) == 32);
static_assert(offsetof(TerminalPaneCard, life) == 48);
static_assert(offsetof(TerminalPaneCard, pulse) == 64);
static_assert(offsetof(TerminalPaneCard, seeds) == 80);
struct ShaderGeometry
{
    QByteArray vertexCode; ///< defines `vec4 pMesh()`, the Vulkan clip position, or its own main()
    QString directory; ///< resolves the vertex code's quoted includes
    std::vector<ShaderMeshVertex> vertices;
    int vertexCount = 0;
    int instances = 1;
    int samples = 1; ///< 1, 2, 4 or 8 samples per pixel
    /// With objects, each object with vertices is drawn once and
    /// gl_InstanceIndex is its index; `instances` must be 1.
    std::vector<ShaderSceneObject> objects;
};
/// What a terminal shader is built from: pack sources as written, which the
/// compiler completes with the terminal contract (terminal_lib.glsl and the
/// generated main()), expands and bakes. A stage that defines main() itself is
/// taken as complete and must include what it uses.
struct ShaderProgramSource
{
    QString id; ///< for messages
    QByteArray code; ///< the final pass: defines `vec4 pTerminal(vec2 uv)` or its own main()
    QByteArray vertexCode; ///< optional: defines `vec4 pVertex(vec2 uv)`, the canvas quad's clip position
    QString directory; ///< resolves quoted includes of code and vertexCode
    QStringList includeDirs; ///< searched for <...> includes after the terminal contract
    bool depthOutput = false; ///< internal compiled MRT pass
    /// Internal: a pass of a render graph. The tab image and the tab atlas
    /// are empty in it: they hold other panes.
    bool graphStage = false;
    /// Internal: the storage buffers that a graph stage declares, at the
    /// bindings from 23 (GraphProgram::stage()).
    int storageBuffers = 0;
    /// Internal: bit i, the graph stage writes the storage buffer at 23 + i.
    std::uint32_t storageWrites = 0;
    /// Internal: a compute pass of a render graph. The code defines
    /// pCompute(uvec3 id), and the stage runs in groups of localSize.
    bool computeStage = false;
    std::array<std::uint32_t, 3> localSize{64, 1, 1};
    /// Internal: a stage of a script graph. After the bake, the guard pass
    /// gives each loop the invocation's counter (graphLoopLimit()) and
    /// clamps each index into an array, so the stage cannot run without end
    /// or reach past a buffer.
    bool guarded = false;
    ShaderGeometry geometry; ///< internal compiled mesh pass
    bool highDynamicRange = false; ///< metadata `highDynamicRange`: keep values above 1 between passes
    float settleSeconds = 2.0f; ///< metadata `settleSeconds`: see ShaderProgram::settleSeconds()
    /// Metadata `overviewNavigation` "direction": see ShaderProgram::overviewByDirection().
    bool overviewByDirection = false;
    QByteArray parameterPreamble; ///< `#define p_<id> customParams[...]` lines
    std::array<float, 32> params{};
    std::array<float, 64> colors{};
    std::array<QImage, MaxShaderImages> images;
    std::array<QString, MaxShaderImages> imagePaths;
};

/// Sparse per-instance overrides: parameters and colours are applied while
/// packing frame uniforms, images when PostChain binds the textures.
struct ShaderParameterValues
{
    std::array<float, 32> params{};
    std::array<float, 64> colors{};
    std::array<QImage, MaxShaderImages> images;
    std::array<QString, MaxShaderImages> imagePaths;
    std::uint8_t imageMask = 0;
    std::uint32_t paramMask = 0;
    std::uint16_t colorMask = 0;
    void merge(const ShaderParameterValues& other)
    {
        for (int i = 0; i < 32; ++i)
            if (other.paramMask & (std::uint32_t(1) << i))
                params[i] = other.params[i];
        for (int i = 0; i < 16; ++i)
            if (other.colorMask & (1u << i))
                for (int c = 0; c < 4; ++c)
                    colors[i * 4 + c] = other.colors[i * 4 + c];
        for (int i = 0; i < MaxShaderImages; ++i)
            if (other.imageMask & (1u << i)) {
                images[i] = other.images[i];
                imagePaths[i] = other.imagePaths[i];
            }
        imageMask |= other.imageMask;
        paramMask |= other.paramMask;
        colorMask |= other.colorMask;
    }
    void apply(PhosphorShaders::BaseUniforms& u) const
    {
        for (int i = 0; i < 32; ++i)
            if (paramMask & (std::uint32_t(1) << i))
                u.customParams[i / 4][i % 4] = params[i];
        for (int i = 0; i < 16; ++i)
            if (colorMask & (1u << i))
                for (int c = 0; c < 4; ++c)
                    u.customColors[i][c] = colors[i * 4 + c];
    }
};
using ShaderParameterMap = QHash<QString, ShaderParameterValues>;

/// A compiled terminal post-processing shader (SPIR-V for Vulkan).
class AFTERGLOWRENDER_EXPORT ShaderProgram
{
public:
    /// Compiles the pack @p source with one pass: its code, which writes
    /// "out". Returns nullptr and sets @p error on failure. The source may
    /// not carry mesh geometry or a depth output: those belong to an earlier
    /// pass of a graph.
    static std::shared_ptr<ShaderProgram> compile(const ShaderProgramSource& source, QString* error);
    /// Compiles the pack @p source with the passes of @p graph, the graph
    /// key of its metadata (GraphSpec::pack). The passes come from the
    /// graph: the code, vertexCode and directory of @p source are not read.
    /// The source gives the rest: the id, the include directories, the
    /// parameters, the images and the flags.
    static std::shared_ptr<ShaderProgram> compile(const ShaderProgramSource& source, const GraphSpec& graph,
                                                  QString* error);
    /// Compiles the passes of @p spec, a render graph with the ID @p graph.
    /// Returns the pass that writes "out", which holds the others (graph()),
    /// or nullptr with @p error set. PostChain runs it as a step of a pane's
    /// own chain.
    static std::shared_ptr<ShaderProgram> compileGraph(const GraphSpec& spec, std::uint64_t graph, QString* error);
    /// Copies the input through unchanged; ends a chain that has no window shader.
    static std::shared_ptr<ShaderProgram> passthrough();

    /// Where `#include <terminal_*.glsl>` resolves: the contract built into
    /// this library, searched before any other include directory.
    static QString contractDirectory();
    /// Keeps each pack stage that compile() bakes in @p directory, named by a hash
    /// of its expanded source and the Qt version, and takes a stage from there
    /// instead of baking it again. The baker (glslang) keeps about 20 MB of
    /// tables in the process after its first bake, so a window whose packs
    /// are all in the cache never pays for them. Empty, the default: every
    /// stage bakes. The cache keeps the MaxBakeCacheEntries stages that were
    /// used last.
    static void setBakeCache(const QString& directory);
    static QString bakeCache();
    static constexpr int MaxBakeCacheEntries = 256;
    /// Keeps the stages of script graphs (ShaderProgramSource::guarded) in
    /// @p directory, apart from the stages of packs, and at most @p entries
    /// of them (the setting Scripts.graphCacheEntries). A script that makes
    /// many variants then does not push the stages of packs out of their
    /// cache. Empty, or 0 entries: every script stage bakes. The cache of
    /// packs never holds a script stage.
    static void setScriptBakeCache(const QString& directory, int entries = DefaultScriptBakeCacheEntries);
    static QString scriptBakeCache();
    static constexpr int DefaultScriptBakeCacheEntries = 256;
    /// The stages that were baked, not taken from the cache, in this process.
    static std::uint64_t bakeCount();
    /// The loop iterations that one invocation of a script graph stage runs
    /// in all its loops together (the setting Scripts.graphLoopLimit). Each
    /// loop ends when the invocation reaches it. It applies to the stages
    /// that bake after the call: a stage keeps the limit that it baked with.
    static void setGraphLoopLimit(std::uint32_t limit);
    static std::uint32_t graphLoopLimit();
    static constexpr std::uint32_t DefaultGraphLoopLimit = 4096;
    /// Read triangulated OBJ faces (v/vt/vn, negative indices supported).
    static bool loadObj(const QByteArray& data, ShaderGeometry& geometry, QString* error);
    /// The world and normal matrices of @p objects at @p time seconds, with
    /// @p params as the parameter values. Objects past MaxSceneObjects are ignored.
    static void sceneMatrices(const std::vector<ShaderSceneObject>& objects, const std::array<float, 32>& params,
                              double time, TerminalSceneUniforms& out);

    const auto& images() const noexcept
    {
        return m_images;
    }
    const auto& imagePaths() const noexcept
    {
        return m_imagePaths;
    }
    const QShader& vertexShader() const noexcept
    {
        return m_vertexShader;
    }
    bool depthOutput() const noexcept
    {
        return m_depthOutput;
    }
    const ShaderGeometry& geometry() const noexcept
    {
        return m_geometry;
    }
    bool meshPass() const noexcept
    {
        return !m_geometry.vertexCode.isEmpty();
    }
    int vertexCount() const noexcept
    {
        return meshPass() ? m_geometry.vertexCount : m_vertexShader.isValid() ? 6 : 3;
    }
    const QShader& shader() const noexcept
    {
        return m_shader;
    }
    /// The pack's pointer map (pPointerMap) as its own stage, which writes
    /// the map's result for each position of the canvas. Invalid when the
    /// pack defines none. See PointerMaps.
    const QShader& pointerShader() const noexcept
    {
        return m_pointerShader;
    }
    bool hasPointerMap() const noexcept
    {
        return m_pointerShader.isValid();
    }
    /// The pack's overview card test (pOverviewCard) as its own stage: the
    /// card that it draws at a window pixel. Invalid when the pack defines
    /// none. See PostChain's overview pick.
    const QShader& overviewCardShader() const noexcept
    {
        return m_overviewCardShader;
    }
    bool hasOverviewCard() const noexcept
    {
        return m_overviewCardShader.isValid();
    }
    const QString& id() const noexcept
    {
        return m_id;
    }
    /// The render graph that this program ends: a script graph, or the
    /// graph of a pack (GraphProgram::pack()). Null only for a pass of a
    /// graph.
    const GraphProgram* graph() const noexcept
    {
        return m_graph.get();
    }
    /// A pass of a render graph (ShaderProgramSource::graphStage).
    bool graphStage() const noexcept
    {
        return m_graphStage;
    }
    /// The storage buffers of a graph stage, at the bindings from 23: the
    /// layout of its pipeline has them.
    int storageBuffers() const noexcept
    {
        return m_storageBuffers;
    }
    /// Bit i: the stage writes the storage buffer at 23 + i, which it binds
    /// for load and store.
    std::uint32_t storageWrites() const noexcept
    {
        return m_storageWrites;
    }
    /// A compute pass of a graph: shader() is its compute stage.
    bool computeStage() const noexcept
    {
        return m_computeStage;
    }
    const QString& instanceId() const noexcept
    {
        return m_instanceId;
    }
    std::shared_ptr<const ShaderProgram> instance(const QString& id) const
    {
        auto copy = std::make_shared<ShaderProgram>(*this);
        copy->m_instanceId = id;
        return copy;
    }
    /// A copy that draws with @p values over its own parameter values: the
    /// configured values of a pack, without compiling it again. Its graph
    /// and shaders are this program's.
    std::shared_ptr<const ShaderProgram> withValues(const ShaderParameterValues& values) const
    {
        auto copy = std::make_shared<ShaderProgram>(*this);
        ShaderParameterValues merged;
        merged.params = m_params;
        merged.colors = m_colors;
        merged.images = m_images;
        merged.imagePaths = m_imagePaths;
        merged.merge(values);
        copy->m_params = merged.params;
        copy->m_colors = merged.colors;
        copy->m_images = merged.images;
        copy->m_imagePaths = merged.imagePaths;
        return copy;
    }
    /// The window must keep rendering frames while the shader is active. Any
    /// of these makes a program animated: iTime, iTimeDelta, iTimeHi, iFrame
    /// or iDate in the author's code (comments aside); the helpers timeAngle,
    /// timeCycle and timeSeconds; including terminal_history.glsl; a graph
    /// target with feedback; a scene object that spins. Event ages are not:
    /// see eventAges().
    bool animated() const noexcept
    {
        return m_animated;
    }
    /// The event ages the author's code reads (EventAge bits): cursorAge or
    /// uEventAges, focusAge or uEventAges, signalAge or uSignal. A program
    /// that is not animated() but reads ages renders every frame only while
    /// the youngest of those ages is below settleSeconds(), so the window
    /// goes idle once the effect has played out. signalValue() alone reads no
    /// age: a signal change asks for one frame.
    unsigned eventAges() const noexcept
    {
        return m_eventAges;
    }
    /// Metadata `settleSeconds` (2 by default): how long after an event an
    /// age-only program still moves.
    float settleSeconds() const noexcept
    {
        return m_settleSeconds;
    }
    bool readsScrollback() const noexcept
    {
        return m_readsScrollback;
    }
    /// Reads the pointer (iMouse or uWindowMouse): the window renders when it moves.
    bool readsMouse() const noexcept
    {
        return m_readsMouse;
    }
    /// Includes terminal_history.glsl.
    bool readsPreviousText() const noexcept
    {
        return m_readsPreviousText;
    }
    /// Metadata `highDynamicRange`: retain highlights above 1 between passes.
    bool requiresHdr() const noexcept
    {
        return m_requiresHdr;
    }
    /// Includes terminal_audio.glsl: capture system playback while visible.
    bool requiresAudio() const noexcept
    {
        return m_requiresAudio;
    }
    /// Render a background once for the window, then clip it to the visible panes.
    bool windowBackground() const noexcept
    {
        return m_windowBackground;
    }
    /// An overview pack that draws each tab as a picture of its layout, the
    /// tabs in a grid (flat_overview.glsl): the arrow keys of the overview
    /// then go to the pane in their direction. Without it they step through
    /// the cards in order, as round a ring.
    bool overviewByDirection() const noexcept
    {
        return m_overviewByDirection;
    }
    const std::array<float, 32>& params() const noexcept
    {
        return m_params;
    }
    const std::array<float, 64>& colors() const noexcept
    {
        return m_colors;
    }

private:
    static std::shared_ptr<ShaderProgram> compileStage(const ShaderProgramSource& source, QString* error,
                                                       bool bufferPass);
    /// compileGraph() of a script graph, or of the pack @p pack (its
    /// parameters, images and flags), when it is not null.
    static std::shared_ptr<ShaderProgram> compileGraph(const GraphSpec& spec, std::uint64_t graph,
                                                       const ShaderProgramSource* pack, QString* error);
    std::array<QImage, MaxShaderImages> m_images;
    std::array<QString, MaxShaderImages> m_imagePaths;
    QShader m_shader;
    QShader m_pointerShader;
    QShader m_overviewCardShader;
    QShader m_vertexShader;
    bool m_depthOutput = false;
    bool m_graphStage = false;
    int m_storageBuffers = 0;
    std::uint32_t m_storageWrites = 0;
    bool m_computeStage = false;
    std::shared_ptr<const GraphProgram> m_graph;
    ShaderGeometry m_geometry;
    QString m_id;
    QString m_instanceId;
    bool m_animated = false;
    unsigned m_eventAges = 0;
    float m_settleSeconds = 2.0f;
    bool m_readsPreviousText = false;
    bool m_readsScrollback = false;
    bool m_readsMouse = false;
    bool m_requiresHdr = false;
    bool m_requiresAudio = false;
    bool m_windowBackground = false;
    bool m_overviewByDirection = false;
    std::array<float, 32> m_params{};
    std::array<float, 64> m_colors{};
};

using ShaderProgramPtr = std::shared_ptr<const ShaderProgram>;

} // namespace AfterglowRender
