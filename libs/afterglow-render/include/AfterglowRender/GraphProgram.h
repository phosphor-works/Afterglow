// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/ShaderProgram.h>
#include <AfterglowRender/afterglowrender_export.h>

#include <QByteArray>
#include <QSize>
#include <QString>
#include <QStringList>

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
// a pane's own chain (PostChain::setPaneChains), and keeps its targets in a
// GraphState that outlives the program.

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
    bool previous = false; ///< Kind::Target: the last frame of a feedback target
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

/// A fragment pass. It defines vec4 pTerminal(vec2 uv), as a pack does.
struct GraphPass
{
    QString name; ///< 1 to 32 characters: a-z, 0-9 and _
    QByteArray code;
    /// Only on the pass that writes "out": defines vec4 pVertex(vec2 uv),
    /// the clip position of the canvas quad.
    QByteArray quadVertex;
    std::map<QString, GraphInput> inputs; ///< by name: at most 8, channels in the order of the names
    QString output; ///< a target, or "out" for the result of the graph
    /// A second color target, which the pass writes through depthBuffer.
    /// Not on the pass that writes "out".
    QString auxOutput;
};

struct GraphSpec
{
    QString id; ///< for messages
    /// #include "name" resolves here, and nowhere else.
    std::map<QString, QByteArray> includes;
    /// #include <name> resolves here, after the terminal contract.
    QStringList includeDirs;
    std::map<QString, GraphUniform> uniforms;
    std::map<QString, GraphTarget> targets;
    std::vector<GraphPass> passes; ///< in the order they run; the last pass writes "out"
};

/// Where the state of a graph lives: the targets that it keeps from frame to
/// frame. One key covers script graphs and packs, on a pane chain and on the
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
} // namespace GraphLimits

/// The GLSL that a pass gives to the compiler, before the terminal contract
/// completes it (ShaderProgramSource).
struct GraphStage
{
    QByteArray code; ///< the pass code, its quoted includes resolved, after the multipass contract
    QByteArray vertexCode; ///< the quad vertex, resolved the same way
    QByteArray preamble; ///< the #define lines of the inputs and uniforms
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
        /// The compiled pass. Null for the last pass: that is the program
        /// that holds this graph.
        ShaderProgramPtr program;
        std::vector<Channel> channels; ///< iChannel0 onwards
        int output = -1; ///< into targets(), or -1 for "out"
        int aux = -1; ///< into targets(), or -1 for none
    };
    struct Target
    {
        QString name;
        GraphTarget settings;
    };

    /// Checks @p spec against the rules and limits of a graph, with no
    /// compile. Sets @p error to the first problem.
    static bool validate(const GraphSpec& spec, QString* error);
    /// The GLSL of pass @p index of a valid @p spec: its quoted includes from
    /// spec.includes, its channel and uniform names. Refuses a main(), a
    /// #version or an #extension of the pass's own.
    static std::optional<GraphStage> stage(const GraphSpec& spec, std::size_t index, QString* error);

    std::uint64_t id() const noexcept
    {
        return m_id;
    }
    const std::vector<Pass>& passes() const noexcept
    {
        return m_passes;
    }
    const std::vector<Target>& targets() const noexcept
    {
        return m_targets;
    }

private:
    friend class ShaderProgram;

    std::uint64_t m_id = 0;
    std::vector<Pass> m_passes;
    std::vector<Target> m_targets;
};

} // namespace AfterglowRender
