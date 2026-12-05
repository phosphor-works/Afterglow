// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/ShaderProgram.h>
#include <AfterglowRender/afterglowrender_export.h>

#include <QByteArray>
#include <QSize>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <array>
#include <compare>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace AfterglowRender {

// A render graph: passes that a caller builds at run time, with targets of
// their own that keep their contents from frame to frame. The fields mirror
// the GraphSpec type of the script API. PostChain runs a graph as one step of
// a chain: a pane's own chain (PostChain::setPaneChains), or a chain of the
// window (PostChain::setChains). It keeps the targets and storage buffers in
// a GraphState that outlives the program.
//
// A shader pack is a graph too (GraphSpec::pack): the graph key of its
// metadata, or one pass when it has none (ShaderProgram::compile()). PostChain
// runs packs and script graphs on one path.

/// The pixel format of a graph target.
enum class GraphFormat : std::uint8_t {
    Rgba8,
    Rgba16f,
    R32f
};

struct GraphTarget
{
    /// A fixed size in pixels, 16 to 4096 on each side. Without it, the
    /// target follows the canvas at @c scale.
    std::optional<QSize> size;
    float scale = 1.0f; ///< 0.125 to 1 of the canvas, when size is absent
    GraphFormat format = GraphFormat::Rgba16f;
    bool nearest = false; ///< the filter of the inputs that read it: nearest, else linear
    ShaderWrap wrap = ShaderWrap::Clamp;
    /// Keeps the last frame, for inputs with previous. The target then has
    /// two textures.
    bool feedback = false;
    /// The samples of each pixel while a mesh pass draws it: 1, 2, 4 or 8.
    /// With more than 1, the pass draws into a multisampled texture, which
    /// resolves into the target. Only a mesh pass writes such a target.
    int samples = 1;
};

/// A storage buffer of a graph: bytes that its passes read as a std430 block,
/// and that its owner writes (PostChain::writeGraphBuffers()).
struct GraphBuffer
{
    std::uint32_t bytes = 0; ///< 16 to 33,554,432, a multiple of 16
    /// The members of the std430 block, such as "uint head; float values[];".
    QByteArray layout;
    /// The bytes from offset 0 that each step reads back to the CPU
    /// (PostChain::graphReadbacks()), 0 to 256.
    std::uint32_t readback = 0;
    /// clear = "frame": zeros before the first pass of each step, before the
    /// writes of that step. Without it the contents stay from step to step.
    bool clearEachFrame = false;
};

/// Bytes that go into a storage buffer before the passes of the next step.
struct GraphBufferWrite
{
    QString buffer;
    std::uint32_t offset = 0; ///< a multiple of 4
    QByteArray data; ///< written whole
};

/// Where a pass reads a texture. The pass sees it as in_<name>.
struct GraphInput
{
    enum class Kind : std::uint8_t {
        Terminal, ///< the chain input of this step (uTerminal)
        Target
    };
    Kind kind = Kind::Terminal;
    QString target; ///< Kind::Target: the name of the target
    /// Kind::Target: the last frame of a feedback target. In a pack, the
    /// last frame of a target with no feedback reads as zeros.
    bool previous = false;
    bool operator==(const GraphInput&) const = default;
};

struct GraphUniform
{
    enum class Type : std::uint8_t {
        Float,
        Int,
        Bool,
        Color
    };
    Type type = Type::Float;
    /// The default: the first value for a number, all four for a color
    /// (straight RGBA, 0 to 1).
    std::array<float, 4> value{};
    std::optional<float> min;
    std::optional<float> max;
    QString label; ///< the name in the shader controls
};

/// A pass of a graph. A fragment pass defines vec4 pTerminal(vec2 uv), as a
/// pack does. A mesh pass defines vec4 pMesh() in vertex, the clip position
/// of each vertex, and pTerminal in code, as a mesh pass of a pack does. A
/// compute pass defines void pCompute(uvec3 id), which runs one time for each
/// invocation.
struct GraphPass
{
    enum class Kind : std::uint8_t {
        Fragment,
        Compute,
        Mesh
    };
    QString name; ///< 1 to 32 characters: a-z, 0-9 and _
    Kind kind = Kind::Fragment;
    QByteArray code;
    /// Only on the pass that writes "out": defines vec4 pVertex(vec2 uv),
    /// the clip position of the canvas quad.
    QByteArray quadVertex;
    std::map<QString, GraphInput> inputs; ///< by name: at most 8, channels in the order of the names
    QString output; ///< fragment: a target, or "out" for the result of the graph. Compute: none
    /// A second color target, which the pass writes through depthBuffer.
    /// Not on the pass that writes "out".
    QString auxOutput;
    /// The storage buffers that the pass reads, as the readonly block
    /// <name>. With writes, they take the bindings from 23 in the order of
    /// their names.
    QStringList reads;
    /// Compute only: the storage buffers that the pass reads and writes, as
    /// the block <name> without readonly.
    QStringList writes;
    /// Compute only: the invocations on each axis. The dispatch rounds up to
    /// whole groups, and main() returns at once for the invocations past these.
    std::array<std::uint32_t, 3> invocations{};
    /// Compute only: the invocations of one group (local_size_x, y and z).
    std::array<std::uint32_t, 3> localSize{64, 1, 1};
    /// Mesh only: the vertex stage, which defines vec4 pMesh(). It reads the
    /// buffers of reads, as the fragment stage does.
    QByteArray vertex;
    /// Mesh only: the vertices of one draw, a multiple of 3. With imported
    /// vertices, 0 or their count.
    int vertexCount = 0;
    /// Mesh only: the draws of the mesh, as gl_InstanceIndex. 1 with objects.
    int instances = 1;
    /// Mesh only: imported vertices (ShaderProgram::loadObj()), which the
    /// vertex stage reads as meshPosition, meshNormal and meshUV. Empty: the
    /// stage makes its vertices from gl_VertexIndex.
    std::vector<ShaderMeshVertex> vertices;
    /// Mesh only: the objects of the mesh, each a range of the imported
    /// vertices with a transform in the scene block (terminal_scene.glsl).
    std::vector<ShaderSceneObject> objects;
    /// A pack only: the directory where the quoted includes of code and
    /// quadVertex resolve, and the directory of those of vertex. A script
    /// graph takes its quoted includes from GraphSpec::includes.
    QString directory;
    QString vertexDirectory;
    /// A pack only: the target that the pass reads as uDepthBuffer
    /// (terminal_multipass.glsl), an auxiliary output. Without it the pass
    /// reads zeros there.
    std::optional<GraphInput> depth;
};

struct GraphSpec
{
    QString id; ///< for messages
    /// In a background chain of the window: one graph for the whole window.
    /// Its passes before the last run one time in each frame on the window
    /// canvas, and its last pass draws each visible pane in window
    /// coordinates, as a windowBackground pack does.
    bool windowBackground = false;
    /// #include "name" resolves here, and nowhere else.
    std::map<QString, QByteArray> includes;
    /// #include <name> resolves here, after the terminal contract.
    QStringList includeDirs;
    std::map<QString, GraphUniform> uniforms;
    std::map<QString, GraphTarget> targets;
    std::map<QString, GraphBuffer> buffers;
    std::vector<GraphPass> passes; ///< in the order they run; the last pass writes "out"
    /// A shader pack, not a script graph. Its passes are files of the pack:
    /// they can define their own main() and #version, and they resolve
    /// their quoted includes in GraphPass::directory. They have no GraphPass
    /// block and no multipass include of their own (a compute pass has the
    /// block). The tab image and the tab atlas are not empty in them. The
    /// pack limits apply in place of the graph limits: no GLSL size limit,
    /// two targets for each pack buffer (GraphLimits::PackTargets), and in
    /// PostChain the buffer budget of the window in place of the memory limit
    /// of the process.
    bool pack = false;
};

/// Where the state of a graph lives: the targets and the storage buffers that
/// it keeps from frame to frame. One key covers script graphs and packs, on a pane chain and on the
/// window chain.
struct GraphStateKey
{
    enum class Owner : std::uint8_t {
        Script,
        Pack
    };
    enum class Scope : std::uint8_t {
        Pane,
        Window,
        WindowBackground
    };
    Owner owner = Owner::Script;
    Scope scope = Scope::Pane;
    std::uint64_t id = 0; ///< Script: the graph ID. Pack: the program instance in its chain (chain, step)
    std::uint32_t pane = 0; ///< Scope::Pane: the pane ID. 0 for the two window scopes
    std::uint64_t region = 0; ///< a pack on a pane chain: PaneSnapshot::identity. 0 otherwise
    auto operator<=>(const GraphStateKey&) const = default;
};

/// The limits of a graph spec.
namespace GraphLimits {
inline constexpr int Passes = 16;
inline constexpr int Targets = 8;
/// The targets of a pack: a color and an auxiliary target for each buffer.
inline constexpr int PackTargets = 2 * MaxShaderBuffers;
inline constexpr int Inputs = MaxShaderBuffers;
inline constexpr int Includes = 16;
inline constexpr int NumberUniforms = 32; ///< the parameter slots of a pack: customParams
inline constexpr int ColorUniforms = 16; ///< customColors
inline constexpr int NameLength = 32;
inline constexpr int IncludeNameLength = 64;
inline constexpr qsizetype StageBytes = 64 * 1024; ///< each pass, quad vertex and include
inline constexpr qsizetype GraphBytes = 256 * 1024; ///< all of them together, and each expanded stage
inline constexpr int MinimumTargetSide = 16;
inline constexpr int MaximumTargetSide = 4096;
inline constexpr float MinimumScale = 0.125f;
inline constexpr int Buffers = 8;
/// The storage buffers that one pass reads: bindings 23 to 26. A device with
/// fewer storage buffers for each stage allows fewer
/// (GpuDevice::graphStoragePerPass()).
inline constexpr int StoragePerPass = 4;
inline constexpr std::uint32_t MinimumBufferBytes = 16;
inline constexpr std::uint32_t MaximumBufferBytes = 32 * 1024 * 1024;
inline constexpr std::uint32_t BufferAlignment = 16; ///< of the size of a buffer
inline constexpr std::uint32_t WriteAlignment = 4; ///< of the offset of a write
inline constexpr std::uint32_t Readback = 256;
/// The invocations of one compute group, at most: the product of a local
/// size. A device with a lower limit allows fewer (GraphCaps).
inline constexpr std::uint32_t LocalSize = 1024;
/// The groups of one dispatch on each axis, at most.
inline constexpr std::uint32_t Groups = 65535;
inline constexpr std::uint64_t PassInvocations = 16'777'216; ///< of one compute pass
inline constexpr std::uint64_t GraphInvocations = 67'108'864; ///< of all compute passes of a graph
/// The vertices of one draw of a mesh pass, the draws, and the vertices of
/// all draws together: the limits of mesh passes in packs.
inline constexpr int MeshVertices = MaxMeshVertices;
inline constexpr int MeshInstances = MaxMeshInstances;
inline constexpr qint64 MeshDrawnVertices = MaxMeshDrawnVertices;
/// The copies that Qt keeps of a storage buffer for its writes, one for each
/// frame in flight. Each copy is as large as the buffer, so the memory limit
/// counts a buffer 1 + StagingCopies times.
inline constexpr int StagingCopies = 2;
} // namespace GraphLimits

/// What the device gives to graphs: GpuDevice::graphCaps() reads it. The
/// defaults are the limits of the API.
struct GraphCaps
{
    /// The storage buffers that one pass may read and write.
    int storagePerPass = GraphLimits::StoragePerPass;
    /// Compute passes can run: the device has compute, and Shaders.compute is on.
    bool compute = true;
    /// The invocations of one group, at most, and on each axis.
    std::uint32_t localSize = GraphLimits::LocalSize;
    std::array<std::uint32_t, 3> localSizeAxes{GraphLimits::LocalSize, GraphLimits::LocalSize, 64};
    /// The groups of one dispatch on each axis, at most.
    std::uint32_t groups = GraphLimits::Groups;
};

/// The std140 block GraphPass at binding 27, which every stage of a graph
/// declares. Mirrors GraphProgram::stage() member for member.
struct GraphPassUniforms
{
    /// Compute: the invocations of the pass. Fragment: the pixel size of what
    /// the pass draws, and 1. .w: 0.
    std::uint32_t uInvocations[4]{};
    /// .x: the steps of the graph before this one (0 at the first step, and
    /// after a reset). .y: the index of the pass. .zw: 0.
    std::uint32_t uGraphFrame[4]{};
    /// .x: the shader time when the graph was made on this canvas, in seconds
    /// of the full clock (timeSeconds()). .y: the seconds since then. .zw: 0.
    float uGraphTime[4]{};
};
static_assert(sizeof(GraphPassUniforms) == 48, "the GraphPass block of GraphProgram::stage()");

/// The GLSL that a pass gives to the compiler, before the terminal contract
/// completes it (ShaderProgramSource).
struct GraphStage
{
    QByteArray code; ///< the pass code, its quoted includes resolved, after the multipass contract
    QByteArray vertexCode; ///< the quad vertex, resolved the same way
    QByteArray preamble; ///< the #define lines of the inputs and uniforms
};

/// What a new program of a graph does not keep (GraphProgram::reset()): the
/// targets and the storage buffers that start as zeros, by name.
struct GraphReset
{
    std::vector<QString> targets;
    std::vector<QString> buffers;
    bool operator==(const GraphReset&) const = default;
};

/// The compiled passes of a graph. ShaderProgram::compileGraph() makes one:
/// the program that it returns is the pass that writes "out", and holds
/// this object (ShaderProgram::graph()). A new spec for the same graph makes
/// a new GraphProgram with the same id, and PostChain keeps the state.
class AFTERGLOWRENDER_EXPORT GraphProgram
{
public:
    /// The texture behind one channel (iChannelN) of a pass.
    struct Channel
    {
        enum class Source : std::uint8_t {
            Terminal,
            Current, ///< the target as the earlier pass that writes it left it this frame
            Previous ///< the target as the last frame left it
        };
        Source source = Source::Terminal;
        int target = -1; ///< into targets()
    };
    struct Pass
    {
        QString name;
        bool compute = false;
        std::array<std::uint32_t, 3> invocations{}; ///< compute: the invocations on each axis
        std::array<std::uint32_t, 3> localSize{}; ///< compute: the invocations of one group
        std::array<std::uint32_t, 3> groups{}; ///< compute: the groups of its dispatch
        /// The compiled pass. Null for the last pass: that is the program
        /// that holds this graph.
        ShaderProgramPtr program;
        std::vector<Channel> channels; ///< iChannel0 onwards
        /// A pack: the target behind uDepthBuffer, or target -1 for zeros.
        Channel depth{Channel::Source::Previous, -1};
        int output = -1; ///< into targets(), or -1 for "out"
        int aux = -1; ///< into targets(), or -1 for none
        /// Into buffers(): the storage buffers that the pass reads or
        /// writes, at the bindings from 23 in this order.
        std::vector<int> buffers;
        /// Bit i: the pass writes buffers[i].
        std::uint32_t writes = 0;
    };
    struct Target
    {
        QString name;
        GraphTarget settings;
    };
    struct Buffer
    {
        QString name;
        GraphBuffer settings;
    };

    /// Checks @p spec against the rules and limits of a graph, with no
    /// compile. Sets @p error to the first problem. @p storagePerPass is the
    /// most storage buffers that one pass may read: the device's count
    /// (GpuDevice::graphStoragePerPass()), or the limit of the API.
    static bool validate(const GraphSpec& spec, QString* error, int storagePerPass = GraphLimits::StoragePerPass);
    /// As validate() above, with the limits of a device (GpuDevice::graphCaps()).
    static bool validate(const GraphSpec& spec, QString* error, const GraphCaps& caps);
    /// The groups of a dispatch: @p invocations rounded up to whole groups
    /// of @p localSize on each axis.
    static std::array<std::uint32_t, 3> groups(const std::array<std::uint32_t, 3>& invocations,
                                               const std::array<std::uint32_t, 3>& localSize);
    /// Checks @p write against the buffers of @p spec: the buffer exists, the
    /// offset is a multiple of 4, and the data ends inside the buffer.
    static bool validateWrite(const GraphSpec& spec, const GraphBufferWrite& write, QString* error);
    /// The pixel size of @p target on a canvas of @p canvas pixels.
    static QSize targetSize(const GraphTarget& target, QSize canvas);
    /// The GLSL of pass @p index of a valid @p spec: its quoted includes from
    /// spec.includes, its channel and uniform names, its storage blocks and
    /// the GraphPass block. Refuses a main(), a #version or an #extension of
    /// the pass's own, and a compute pass without pCompute().
    static std::optional<GraphStage> stage(const GraphSpec& spec, std::size_t index, QString* error);

    std::uint64_t id() const noexcept
    {
        return m_id;
    }
    /// The graph of a shader pack (GraphSpec::pack).
    bool pack() const noexcept
    {
        return m_pack;
    }
    const std::vector<Pass>& passes() const noexcept
    {
        return m_passes;
    }
    const std::vector<Target>& targets() const noexcept
    {
        return m_targets;
    }
    const std::vector<Buffer>& buffers() const noexcept
    {
        return m_buffers;
    }
    /// The buffer called @p name, or null.
    const Buffer* buffer(const QString& name) const;
    /// The most storage buffers that one pass of the graph reads or writes.
    int storagePerPass() const noexcept
    {
        return m_storagePerPass;
    }
    /// The graph needs compute: a compute pass, or a buffer with clear =
    /// "frame", which a compute dispatch zeros.
    bool hasCompute() const noexcept
    {
        return std::any_of(m_passes.begin(), m_passes.end(),
                           [](const Pass& pass) {
                               return pass.compute;
                           })
            || std::any_of(m_buffers.begin(), m_buffers.end(), [](const Buffer& buffer) {
                   return buffer.settings.clearEachFrame;
               });
    }
    /// The GPU memory that the graph holds on a canvas of @p canvas pixels,
    /// for GraphMemory: each target (two textures with feedback), each
    /// storage buffer with its staging copies (GraphLimits::StagingCopies),
    /// and for each mesh pass its depth buffer, its multisampled textures and
    /// its imported vertices.
    std::uint64_t memory(QSize canvas) const;
    /// The targets and storage buffers of this program that start as zeros
    /// when a graph that ran @p before takes it on a canvas of @p canvas
    /// pixels: the shape rule of PostChain. A target keeps its contents when
    /// @p before has a target with its name, format and pixel size. Its
    /// filter, wrap, feedback and samples do not count. A buffer keeps its
    /// contents when @p before has a buffer with its name, byte count and
    /// layout. Its readback and clear do not count. The others are new or
    /// start again. Each list is in the order of the names.
    GraphReset reset(const GraphProgram& before, QSize canvas) const;

private:
    friend class ShaderProgram;

    std::uint64_t m_id = 0;
    bool m_pack = false;
    std::vector<Pass> m_passes;
    std::vector<Target> m_targets;
    std::vector<Buffer> m_buffers;
    int m_storagePerPass = 0;
};

} // namespace AfterglowRender
