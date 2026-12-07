// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/RenderFrame.h>

#include <AfterglowRender/GpuDevice.h>
#include <AfterglowRender/PostChain.h>
#include <AfterglowRender/Snapshot.h>
#include <PhosphorShaders/BaseUniforms.h>

#include "GraphReadback.h"
#include "ShaderBindings.h"

#include <QFile>
#include <QLoggingCategory>
#include <rhi/qrhi.h>
#include <rhi/qshaderdescription.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

Q_LOGGING_CATEGORY(lcRender, "afterglow.render", QtInfoMsg)

namespace AfterglowRender {

namespace {

int meshSamples(const ShaderProgram& program, QRhi* rhi)
{
    const int requested = program.geometry().samples;
    return program.meshPass() && rhi->supportedSampleCounts().contains(requested) ? requested : 1;
}

std::uint32_t usedBindings(const QShaderDescription& description)
{
    std::uint32_t mask = 0;
    const auto add = [&](int binding) {
        if (binding >= 0 && binding < 32)
            mask |= 1u << binding;
    };
    for (const QShaderDescription::UniformBlock& block : description.uniformBlocks())
        add(block.binding);
    for (const QShaderDescription::InOutVariable& sampler : description.combinedImageSamplers())
        add(sampler.binding);
    for (const QShaderDescription::StorageBlock& block : description.storageBlocks())
        add(block.binding);
    return mask;
}

struct BindingStages
{
    std::uint32_t vertex = 0;
    std::uint32_t fragment = 0;
    bool compute = false;

    QRhiShaderResourceBinding::StageFlags forBinding(int binding) const noexcept
    {
        if (compute)
            return QRhiShaderResourceBinding::ComputeStage;
        const std::uint32_t bit = binding >= 0 && binding < 32 ? (1u << binding) : 0u;
        const bool v = (vertex & bit) != 0;
        const bool f = (fragment & bit) != 0;
        if (v && f)
            return QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
        if (v)
            return QRhiShaderResourceBinding::VertexStage;
        return QRhiShaderResourceBinding::FragmentStage;
    }
};

/// Exact stage visibility for each binding of @p program. Default passes use
/// post.vert, which reads no descriptors. Setting FragmentStage | VertexStage
/// unconditionally hits a Qt 6.12 QRhiVulkan barrier bug that emits only
/// VERTEX_SHADER_BIT for sampled textures and drops FRAGMENT_SHADER_BIT.
BindingStages bindingStagesFor(const ShaderProgram* program)
{
    if (program && program->computeStage())
        return {0, 0, true};
    if (!program || !program->vertexShader().isValid())
        return {0, 0, false};
    return {usedBindings(program->vertexShader().description()), usedBindings(program->shader().description()), false};
}

void setRgb(float* out, std::uint32_t rgba)
{
    out[0] = float(rgba & 0xFF) / 255.0f;
    out[1] = float((rgba >> 8) & 0xFF) / 255.0f;
    out[2] = float((rgba >> 16) & 0xFF) / 255.0f;
    out[3] = 1.0f;
}

void setColor(float* out, const QColor& c)
{
    out[0] = float(c.redF());
    out[1] = float(c.greenF());
    out[2] = float(c.blueF());
    out[3] = float(c.alphaF());
}

/// A rectangle in canvas coordinates, as (x, y, width, height).
void setRect(float* out, const QRectF& c, const QRect& canvas)
{
    out[0] = float(c.x() - canvas.x());
    out[1] = float(c.y() - canvas.y());
    out[2] = float(c.width());
    out[3] = float(c.height());
}

/// uGridRect: @p grid in window pixels, as uTerminalRect.
void setGridRect(TerminalUniformsTail& terminal, const QRect& grid)
{
    terminal.uGridRect[0] = float(grid.x());
    terminal.uGridRect[1] = float(grid.y());
    terminal.uGridRect[2] = float(grid.width());
    terminal.uGridRect[3] = float(grid.height());
}

/// Seconds since @p when on the shader clock, in double until the result;
/// events that never happened (stamped -1e6) read as 1e6.
float age(double now, double when)
{
    return float(std::clamp(now - when, 0.0, 1e6));
}

/// Shrinks the window-sized tab image into an atlas tile: each tile pixel
/// averages a 3x3 grid across the source pixels it covers.
const ShaderProgram& shrinkProgram()
{
    static const std::shared_ptr<ShaderProgram> program = [] {
        ShaderProgramSource source;
        source.id = QStringLiteral("overview-shrink");
        source.code =
            "vec4 pTerminal(vec2 uv) {\n"
            "    vec2 tilePixel = 1.0 / iResolution;\n"
            "    vec4 sum = vec4(0.0);\n"
            "    for (int y = -1; y <= 1; ++y)\n"
            "        for (int x = -1; x <= 1; ++x) sum += terminalTexel(uv + vec2(x, y) * tilePixel / 3.0);\n"
            "    return sum / 9.0;\n"
            "}\n";
        QString error;
        auto compiled = ShaderProgram::compile(source, &error);
        if (!compiled)
            throw std::runtime_error("overview shrink shader failed: " + error.toStdString());
        return compiled;
    }();
    return *program;
}
static_assert(PhosphorShaders::Bindings::kUserTextureCount == MaxShaderImages);

/// Image @p i of @p program, or the region's override for it.
const QImage& imageFor(const ShaderProgram& program, const ShaderParameterValues* overrides, int i)
{
    if (overrides && (overrides->imageMask & (1u << i)))
        return overrides->images[std::size_t(i)];
    return program.images()[std::size_t(i)];
}

struct CompositeUniforms
{
    float framebufferSize[2];
    std::int32_t cursorBelowText;
    std::int32_t pad;
};

} // namespace

/// One target of a graph. A feedback target has two textures: the side that
/// the last frame wrote, which inputs read as previous, and the side that
/// this frame writes. Other targets have one.
struct PostChain::GraphTargetState
{
    GraphTarget settings;
    QSize size;
    std::unique_ptr<QRhiTexture> textures[2];
    std::unique_ptr<QRhiSampler> sampler;
    int read = 0; ///< the side that the last write left
    int previous = 0; ///< the side that holds the last frame, from the start of this frame's step
};

/// The attachments of a mesh pass of a graph: its depth buffer, and its
/// multisampled textures when its target has samples. They take the size of
/// the pass's output target, and keep nothing from frame to frame.
struct PostChain::GraphMeshState
{
    QSize size;
    int samples = 1;
    int color = -1; ///< the format of the output target (QRhiTexture::Format)
    int aux = -1; ///< the format of the auxiliary target, or -1
    std::unique_ptr<QRhiRenderBuffer> depth;
    std::unique_ptr<QRhiTexture> multisampleColor;
    std::unique_ptr<QRhiTexture> multisampleAux;
};

/// One storage buffer of a graph.
struct PostChain::GraphStorageState
{
    GraphBuffer settings;
    std::unique_ptr<QRhiBuffer> buffer;
};

/// What a graph keeps from frame to frame, apart from its program: a new
/// program for the same graph finds its targets and buffers here
/// (GraphStateKey).
struct PostChain::GraphState
{
    explicit GraphState(GraphMemory& memory)
        : memory(memory)
    {
    }
    ~GraphState()
    {
        memory.release(reserved);
    }
    GraphState(const GraphState&) = delete;
    GraphState& operator=(const GraphState&) = delete;

    GraphMemory& memory; ///< the limit of the process (GpuDevice::graphMemory())
    std::uint64_t reserved = 0; ///< what the targets and buffers hold of it
    std::map<QString, GraphTargetState> targets; ///< by name: the textures before the targets that use them
    std::map<QString, GraphStorageState> buffers; ///< by name
    std::map<QString, GraphMeshState> meshes; ///< by the name of the mesh pass
    /// The render targets of the passes, by the textures that they write and
    /// the depth buffer of a mesh pass.
    std::map<std::tuple<QRhiTexture*, QRhiTexture*, QRhiRenderBuffer*>, std::unique_ptr<QRhiTextureRenderTarget>>
        renderTargets;
    std::vector<std::shared_ptr<GraphReadback>> readbacks; ///< in flight
    std::map<QString, QByteArray> readbackData; ///< the newest data of each buffer
    /// Changes when the contents of the buffers go, so that a readback from
    /// before gives nothing.
    std::uint64_t generation = 0;
    std::uint64_t stepped = 0; ///< the frame (m_frame) that last ran the passes
    int frame = 0; ///< the steps so far: iFrame of its passes
    int step = 0; ///< frame at the start of the newest step: uGraphFrame.x of its passes
    double made = -1; ///< the shader time of the first step: uGraphTime.x
    double stepTime = 0; ///< the shader time of the newest step
    bool ranSinceTaken = false; ///< a step ran since takeGraphFrame()
    bool suspended = false; ///< the last step did not fit the memory limit
    bool refused = false; ///< a pass reads more storage buffers than the device has: logged once
    bool computeRefused = false; ///< a compute pass that the device cannot run now: logged once

    // A pack (Owner::Pack) keeps the rules of pack buffers: its state is the
    // state of one program at one step of a chain, it starts again from zeros
    // when its region changes or the clock goes back, and its targets fit the
    // buffer budget of the window, smaller or blocked.
    const ShaderProgram* program = nullptr; ///< the program of the step
    std::vector<HistoryRegion> identity; ///< the region of the last step
    double time = 0; ///< the shader time of the last step
    std::uint64_t used = 0; ///< the frame (m_frame) that last ran or drew it
    /// The budget of one pass of a pack: the size that its targets want, the
    /// size that they have, and what they hold of PostChain::m_bufferBytes.
    struct PackPass
    {
        QSize wanted;
        QSize size;
        bool blocked = false; ///< no room: 1x1 targets of zeros, and the pass does not run
        /// What the budget log last said about this pass, so that a moving
        /// rectangle logs only a change of outcome.
        enum class Logged {
            None,
            Shrunk,
            Blocked
        } logged = Logged::None;
        std::uint64_t bytes = 0;
    };
    std::map<QString, PackPass> packPasses; ///< by the name of the pass

    /// Takes the readbacks that completed: the newest data of each buffer,
    /// when it comes from the current generation. Readbacks complete in
    /// the order that they were made.
    void collectReadbacks()
    {
        std::erase_if(readbacks, [this](const std::shared_ptr<GraphReadback>& readback) {
            if (!readback->done)
                return false;
            if (readback->generation == generation && buffers.contains(readback->buffer))
                readbackData[readback->buffer] = std::move(readback->result.data);
            return true;
        });
    }
    /// The contents of the buffers go: readbacks in flight give nothing.
    void forgetReadbacks()
    {
        ++generation;
        readbacks.clear();
        readbackData.clear();
    }
};

PostChain::PostChain(GpuDevice& device)
    : m_device(device)
{
    QFile f(QStringLiteral(":/afterglow/shaders/post.vert.qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        throw std::runtime_error("missing post.vert.qsb");
    }
    m_vertex = QShader::fromSerialized(f.readAll());
    QFile composite(QStringLiteral(":/afterglow/shaders/layers.frag.qsb"));
    if (!composite.open(QIODevice::ReadOnly)) {
        throw std::runtime_error("missing layers.frag.qsb");
    }
    m_compositeShader = QShader::fromSerialized(composite.readAll());
    QFile clear(QStringLiteral(":/afterglow/shaders/graph_clear.comp.qsb"));
    if (!clear.open(QIODevice::ReadOnly)) {
        throw std::runtime_error("missing graph_clear.comp.qsb");
    }
    m_clearShader = QShader::fromSerialized(clear.readAll());
    QFile resolve(QStringLiteral(":/afterglow/shaders/mesh_resolve.frag.qsb"));
    if (!resolve.open(QIODevice::ReadOnly)) {
        throw std::runtime_error("missing mesh_resolve.frag.qsb");
    }
    m_resolveShader = QShader::fromSerialized(resolve.readAll());
}

/// One overview card pick: the point that waits for its frame, the readback
/// in flight, and the result that the host has not taken. The readback lives
/// on the heap: Qt holds its address until a frame completes it, also after a
/// finish() that failed, so its completion callback touches only itself.
struct PostChain::Pick
{
    struct Request
    {
        std::uint64_t serial = 0;
        QPointF point;
    };
    struct Readback
    {
        QRhiReadbackResult result;
        bool done = false;
    };
    std::uint64_t nextSerial = 0;
    std::uint64_t generation = 0; ///< bumped on chain/device reset to discard stale readbacks
    std::optional<Request> wanted; ///< asked for, not drawn yet
    std::uint64_t serial = 0; ///< serial of the readback in flight
    std::uint64_t readbackGeneration = 0;
    QPointF point; ///< the point of the readback in flight
    int canary = 0; ///< 1..255 in blue channel: detects readbacks taken before the GPU wrote
    int attempts = 0; ///< retries for the current request after a missing canary
    std::unique_ptr<Readback> readback;
    bool reading = false;
    bool broken = false; ///< no target could be made
    std::optional<OverviewCardPick> ready;
    std::unique_ptr<QRhiTexture> texture;
    std::unique_ptr<QRhiTextureRenderTarget> target;
    std::unique_ptr<QRhiRenderPassDescriptor> pass; ///< before the targets that use it
};

PostChain::~PostChain()
{
    // A readback still in flight finishes here, or is left to Qt when that
    // fails (a lost device): its result and done flag outlive this object then.
    if (m_pick && m_pick->reading && m_pick->readback) {
        QRhi* rhi = m_device.rhi();
        if (rhi && !rhi->isRecordingFrame())
            rhi->finish();
        if (!m_pick->readback->done)
            (void)m_pick->readback.release();
    }
    release();
}

bool PostChain::animated() const noexcept
{
    // An age-only program has played out once its youngest age passes the
    // settle time: the window goes idle until the next event renders a frame.
    auto settling = [this](const ShaderProgram& p) {
        for (int kind = 0; kind < EventAgeKinds; ++kind)
            if ((p.eventAges() & (1u << kind)) && m_eventClock - m_eventTimes[std::size_t(kind)] < p.settleSeconds())
                return true;
        return false;
    };
    for (const auto* chain :
         {&m_chains.background, &m_chains.text, &m_chains.cursor, &m_chains.pane, &m_chains.window}) {
        for (const ShaderProgramPtr& p : *chain) {
            if (p->animated() || settling(*p)) {
                return true;
            }
        }
    }
    return anyPaneChain([&](const ShaderProgram& p) {
        return p.animated() || settling(p);
    });
}

bool PostChain::showing(const std::vector<ShaderProgramPtr>& chain) const noexcept
{
    return &chain == eventChain();
}

const std::vector<ShaderProgramPtr>* PostChain::eventChain() const noexcept
{
    if (m_overviewShowing && !m_chains.overview.empty())
        return &m_chains.overview;
    if (m_transitionShowing && !m_chains.tabTransition.empty())
        return &m_chains.tabTransition;
    if (m_paneEffectsShowing && !m_chains.paneEffects.empty())
        return &m_chains.paneEffects;
    return nullptr;
}

bool PostChain::audioReactive() const
{
    const auto audio = [](const ShaderProgram& p) {
        return p.requiresAudio();
    };
    if (m_chains.anyAlwaysOn(audio) || anyPaneChain(audio))
        return true;
    // Pane effects run under the overview and a tab switch too (record()).
    for (const auto* chain : {&m_chains.overview, &m_chains.tabTransition, &m_chains.paneEffects}) {
        const bool runs = chain == &m_chains.paneEffects ? m_paneEffectsShowing : showing(*chain);
        if (runs && ShaderChains::anyIn(*chain, [](const ShaderProgram& p) {
                return p.requiresAudio();
            }))
            return true;
    }
    return overlayTransitionShowing() && ShaderChains::anyIn(m_chains.overlayTransition, [](const ShaderProgram& p) {
               return p.requiresAudio();
           });
}

bool PostChain::highDynamicRange() const
{
    return anyRunning([](const ShaderProgram& p) {
               return p.requiresHdr();
           })
        || (m_paneEffectsShowing && ShaderChains::anyIn(m_chains.paneEffects, [](const ShaderProgram& p) {
                return p.requiresHdr();
            }));
}

bool PostChain::textHistory() const
{
    return anyRunning([](const ShaderProgram& p) {
               return p.readsPreviousText();
           })
        || (m_paneEffectsShowing && ShaderChains::anyIn(m_chains.paneEffects, [](const ShaderProgram& p) {
                return p.readsPreviousText();
            }));
}

bool PostChain::sliceLayered() const noexcept
{
    return !m_chains.background.empty() || !m_chains.text.empty() || !m_chains.cursor.empty()
        || !m_windowGraphs.background.empty()
        || std::any_of(m_paneChains.begin(), m_paneChains.end(), [](const auto& item) {
               return !item.second.background.empty() || !item.second.text.empty() || !item.second.cursor.empty();
           });
}

bool PostChain::hasSliceShaders() const noexcept
{
    return sliceLayered() || !m_chains.pane.empty() || !m_chains.window.empty() || !m_paneChains.empty()
        || !m_windowGraphs.window.empty();
}

bool PostChain::layered() const
{
    return sliceLayered() || textHistory();
}

void PostChain::setChains(ShaderChains chains)
{
    // A change of texture format (HDR) is seen and handled by prepare().
    m_pipelines.clear();
    m_computePipelines.clear();
    m_bindings.clear(); // they bind textures released below
    forgetPackStates(nullptr);
    m_meshVertices.clear();
    m_localTextures.clear();
    m_parameterTextures.clear();
    m_emptyTexture.reset();
    m_bufferBytes = 0;
    m_regionBudgetWarned = m_imageBudgetWarned = false;
    m_chains = std::move(chains);
    m_historyValid = false;
    m_hostHistoryRegions.clear();
    // New packs draw the overview: their card tests are new too.
    m_pickPipelines.clear();
    m_failedPickPrograms.clear();
    if (m_pick) {
        ++m_pick->generation;
        m_pick->broken = false;
        m_pick->wanted.reset();
        m_pick->ready.reset();
    }
}

void PostChain::setPaneChains(std::uint32_t pane, PaneShaderChains chains)
{
    std::vector<ShaderProgramPtr> leaving;
    if (const auto it = m_paneChains.find(pane); it != m_paneChains.end()) {
        for (const auto PaneShaderChains::* chain : {&PaneShaderChains::background, &PaneShaderChains::text,
                                                     &PaneShaderChains::cursor, &PaneShaderChains::pane})
            for (const ShaderProgramPtr& program : it->second.*chain)
                if (!chains.any([&](const ShaderProgram& p) {
                        return &p == program.get();
                    }))
                    leaving.push_back(program);
    }
    if (chains.empty())
        m_paneChains.erase(pane);
    else
        m_paneChains[pane] = std::move(chains);
    // Held here until their state is gone, so that no new program takes an
    // address that the maps still name.
    for (const ShaderProgramPtr& program : leaving)
        forgetProgram(*program);
}

void PostChain::setWindowGraphs(WindowGraphs graphs)
{
    std::vector<ShaderProgramPtr> leaving;
    for (const auto WindowGraphs::* list : {&WindowGraphs::window, &WindowGraphs::background})
        for (const ShaderProgramPtr& program : m_windowGraphs.*list)
            if (!graphs.any([&](const ShaderProgram& p) {
                    return &p == program.get();
                }))
                leaving.push_back(program);
    m_windowGraphs = std::move(graphs);
    // Held here until their state is gone, as in setPaneChains().
    for (const ShaderProgramPtr& program : leaving)
        forgetProgram(*program);
}

void PostChain::forgetProgram(const ShaderProgram& program)
{
    // A program that a chain still holds keeps its state.
    const auto held = [&](const ShaderProgram* p) {
        const auto same = [p](const ShaderProgram& other) {
            return &other == p;
        };
        return m_chains.any(same) || anyPaneChain(same);
    };
    if (held(&program))
        return;
    // Bindings of this frame can name the states' textures: none is recorded between frames.
    m_bindings.clear();
    forgetPackStates(&program);
    std::erase_if(m_pipelines, [&](const auto& item) {
        return item.first.first == &program;
    });
    m_computePipelines.erase(&program);
    // The passes of a graph go with the last program that ends it: the
    // copies of a pack (instance(), withValues()) share them. The targets
    // of a script graph stay: they are the graph's, not the program's
    // (endGraph()). Those of a pack went above with its program.
    if (const GraphProgram* graph = program.graph()) {
        const auto ends = [graph](const ShaderProgram& other) {
            return other.graph() == graph;
        };
        if (m_chains.any(ends) || anyPaneChain(ends))
            return;
        for (const GraphProgram::Pass& pass : graph->passes()) {
            if (!pass.program)
                continue;
            std::erase_if(m_pipelines, [&](const auto& item) {
                return item.first.first == pass.program.get();
            });
            m_computePipelines.erase(pass.program.get());
            m_meshVertices.erase(pass.program.get());
        }
    }
}

void PostChain::forgetPackStates(const ShaderProgram* program)
{
    // Bindings of this frame can name the targets' textures.
    m_bindings.clear();
    for (auto it = m_graphs.begin(); it != m_graphs.end();) {
        if (it->first.owner == GraphStateKey::Owner::Pack && (!program || it->second->program == program)) {
            for (const auto& [name, pass] : it->second->packPasses)
                m_bufferBytes -= pass.bytes;
            it = m_graphs.erase(it);
        } else {
            ++it;
        }
    }
    if (program) {
        std::erase_if(m_bufferInstances, [&](const auto& instance) {
            return std::get<0>(instance) == program;
        });
    } else {
        // The imported vertices of the shared mesh buffers counted too.
        m_bufferInstances.clear();
        m_bufferBytes = 0;
    }
}

void PostChain::endGraph(std::uint64_t graph)
{
    // Bindings of this frame can name the targets' textures.
    m_bindings.clear();
    std::erase_if(m_graphs, [graph](const auto& item) {
        return item.first.owner == GraphStateKey::Owner::Script && item.first.id == graph;
    });
    std::erase(m_graphResets, graph);
    m_graphWrites.erase(graph);
    std::erase_if(m_graphMemoryChanges, [graph](const GraphMemoryChange& change) {
        return change.graph == graph;
    });
    m_stoppedGraphs.erase(graph);
}

std::vector<std::uint64_t> PostChain::takeGraphResets()
{
    return std::exchange(m_graphResets, {});
}

void PostChain::writeGraphBuffers(std::uint64_t graph, std::vector<GraphBufferWrite> writes, std::uint64_t serial)
{
    std::uint64_t bytes = 0;
    for (const GraphBufferWrite& write : writes)
        bytes += std::uint64_t(write.data.size());
    m_graphWrites[graph].push_back({{serial, bytes}, std::move(writes)});
}

std::vector<PostChain::GraphWriteBatch> PostChain::graphWritesWaiting(std::uint64_t graph) const
{
    std::vector<GraphWriteBatch> batches;
    if (const auto waiting = m_graphWrites.find(graph); waiting != m_graphWrites.end())
        for (const WaitingWrites& item : waiting->second)
            batches.push_back(item.batch);
    return batches;
}

bool PostChain::dropGraphWrites(std::uint64_t graph, std::uint64_t serial)
{
    const auto waiting = m_graphWrites.find(graph);
    if (waiting == m_graphWrites.end())
        return false;
    const auto dropped = std::erase_if(waiting->second, [serial](const WaitingWrites& item) {
        return item.batch.serial == serial;
    });
    if (waiting->second.empty())
        m_graphWrites.erase(waiting);
    return dropped != 0;
}

std::optional<PostChain::GraphFrame> PostChain::takeGraphFrame(std::uint64_t graph)
{
    for (auto& [key, state] : m_graphs) {
        if (key.owner != GraphStateKey::Owner::Script || key.id != graph)
            continue;
        return GraphFrame{std::exchange(state->ranSinceTaken, false), state->frame, state->stepTime};
    }
    return std::nullopt;
}

std::map<QString, QByteArray> PostChain::graphReadbacks(std::uint64_t graph)
{
    std::map<QString, QByteArray> result;
    for (auto& [key, state] : m_graphs) {
        if (key.owner != GraphStateKey::Owner::Script || key.id != graph)
            continue;
        state->collectReadbacks();
        for (const auto& [name, data] : state->readbackData)
            result[name] = data;
    }
    return result;
}

std::vector<PostChain::GraphMemoryChange> PostChain::takeGraphMemoryChanges()
{
    return std::exchange(m_graphMemoryChanges, {});
}

std::vector<std::uint64_t> PostChain::takeGraphsRan()
{
    const std::set<std::uint64_t> ran = std::exchange(m_graphsRan, {});
    return {ran.begin(), ran.end()};
}

std::vector<std::uint64_t> PostChain::scriptGraphs() const
{
    std::set<std::uint64_t> graphs;
    for (const auto& [key, state] : m_graphs)
        if (key.owner == GraphStateKey::Owner::Script)
            graphs.insert(key.id);
    return {graphs.begin(), graphs.end()};
}

QRhiBuffer* PostChain::layoutStorage()
{
    if (!m_layoutStorage) {
        m_layoutStorage.reset(m_device.rhi()->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, 16));
        if (!m_layoutStorage->create())
            throw std::runtime_error("graph layout buffer failed");
    }
    return m_layoutStorage.get();
}

void PostChain::releaseTabImages()
{
    m_tabImageTarget.reset();
    m_tabAtlasTarget.reset();
    m_tabAtlasClearTarget.reset();
    m_tabImage.reset();
    m_tabAtlas.reset();
}

void PostChain::releaseTextures()
{
    m_bindings.clear(); // they bind the targets of packs
    forgetPackStates(nullptr);
    m_meshVertices.clear();
    m_parameterTextures.clear();
    releaseTargets();
}

void PostChain::releaseTargets()
{
    // Bindings and copies refer to the textures; targets go before them.
    m_bindings.clear();
    m_compositeBindings.clear();
    m_localTextures.clear();
    releaseTabImages();
    m_historyTarget.reset();
    m_previousText.reset();
    m_historyRegions.clear();
    m_historyValid = false;
    m_hostHistoryTarget.reset();
    m_hostHistory.reset();
    m_hostHistoryRegions.clear();
    for (auto& t : m_layerTargets)
        t.reset();
    for (auto& target : m_windowTargets)
        target.reset();
    m_gridTarget.reset();
    for (auto& t : m_targets)
        t.reset();
    for (auto& t : m_textures)
        t.reset();
    m_size = QSize();
}

void PostChain::releaseIdle()
{
    releaseTextures();
}

void PostChain::forgetPass(const QRhiRenderPassDescriptor* pass)
{
    std::erase_if(m_pipelines, [pass](const auto& item) {
        return item.first.second == pass;
    });
    m_resolvePipelines.erase(pass);
}

void PostChain::release()
{
    releaseTextures();
    m_pipelines.clear();
    m_computePipelines.clear();
    m_clearPipeline.reset();
    m_clearLayout.reset();
    m_resolvePipelines.clear();
    m_resolveLayout.reset();
    m_pickPipelines.clear();
    if (m_pick) {
        // A readback in flight keeps its texture: the pick target is one pixel,
        // and Qt finishes the readback at a later frame's begin.
        ++m_pick->generation;
        m_pick->broken = false;
        m_pick->wanted.reset();
        m_pick->ready.reset();
        if (!m_pick->reading) {
            m_pick->target.reset();
            m_pick->pass.reset();
            m_pick->texture.reset();
        }
    }
    m_composite.reset();
    m_compositeLayout.reset();
    // A graph keeps its program and its place, and loses the contents of its
    // targets and buffers: it starts again from zeros, and its owner hears
    // of it. Readbacks in flight finish into their own objects.
    for (auto& [key, state] : m_graphs) {
        if (state->targets.empty() && state->buffers.empty() && state->meshes.empty())
            continue;
        state->renderTargets.clear();
        state->meshes.clear();
        state->targets.clear();
        state->buffers.clear();
        state->forgetReadbacks();
        state->memory.release(std::exchange(state->reserved, 0));
        state->stepped = 0;
        if (key.owner == GraphStateKey::Owner::Script
            && std::find(m_graphResets.begin(), m_graphResets.end(), key.id) == m_graphResets.end())
            m_graphResets.push_back(key.id);
    }
    m_graphPasses.clear();
    m_layoutStorage.reset();
    m_emptyTexture.reset();
    m_ubos.clear();
    m_sceneUbos.clear();
    m_graphPassUbos.clear();
    m_panesUbo.reset();
    m_paneCards.reset();
    m_paneCardsShown.clear();
    m_compositeUbos.clear();
    m_gridPass.reset();
    m_renderPass.reset();
    m_sampler.reset();
    m_format = -1;
    ++m_passGeneration;
}

QRhiTextureRenderTarget* PostChain::prepare(const QSize& size)
{
    QRhi* rhi = m_device.rhi();
    ++m_frame;
    m_nextUbo = 0;
    m_nextCompositeUbo = 0;
    m_bindings.clear();
    m_tabAtlasCleared = false;
    std::erase_if(m_localTextures, [this](const auto& item) {
        return item.second.used + 1 < m_frame;
    });
    std::erase_if(m_parameterTextures, [this](const auto& item) {
        return item.second.used + 1 < m_frame;
    });
    // The state of a pack goes after a frame that did not use it, as the
    // buffers of a pack went. A script graph keeps its state until it ends.
    bool expired = false;
    for (auto it = m_graphs.begin(); it != m_graphs.end();) {
        if (it->first.owner == GraphStateKey::Owner::Pack && it->second->used + 1 < m_frame) {
            for (const auto& [name, pass] : it->second->packPasses)
                m_bufferBytes -= pass.bytes;
            it = m_graphs.erase(it);
            expired = true;
        } else
            ++it;
    }
    if (expired) {
        // Pipelines stay: the descriptors they were made for are shared and live on.
        m_bufferInstances.clear();
        for (const auto& [key, state] : m_graphs) {
            if (key.owner == GraphStateKey::Owner::Pack
                && std::any_of(state->packPasses.begin(), state->packPasses.end(), [](const auto& item) {
                       return !item.second.blocked;
                   }))
                m_bufferInstances.emplace(state->program, int(key.id >> 32), int(std::uint32_t(key.id)));
        }
    }
    const bool resized = size != m_size;
    const auto format = highDynamicRange() ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8;
    if (int(format) != m_format) {
        // An HDR event chain starts or ends. The window textures, their
        // render-pass descriptors and the pipelines made for those change
        // format. Shader buffers keep their own formats and passes, so an
        // always-on feedback pack goes on from where it was.
        releaseTargets();
        forgetPass(m_renderPass.get());
        forgetPass(m_gridPass.get());
        m_composite.reset();
        m_compositeLayout.reset();
        m_renderPass.reset();
        m_gridPass.reset();
        m_format = int(format);
    }
    // The tab image (overview cards, the tab a switch leaves, a closing pane,
    // the panes under fading overlays) lives while frames use it, and goes
    // after one that did not.
    if (!std::exchange(m_tabImageUsed, false) || resized)
        releaseTabImages();
    // The host history lives until the frame after the last fade, as the tab image does.
    if (m_hostHistory && m_hostHistoryFrame + 1 < m_frame) {
        m_hostHistoryTarget.reset();
        m_hostHistory.reset();
        m_hostHistoryRegions.clear();
    }
    // Layer textures come and go with the layer chains.
    const bool layersReady = layered() == bool(m_textures[FirstLayerTexture]);
    const bool historyReady = textHistory() == bool(m_previousText);
    if (!resized && m_textures[0] && layersReady && historyReady) {
        return m_gridTarget.get();
    }
    // New textures and targets. The render-pass descriptors hold no size, so
    // they and the pipelines made for them stay. Shader buffers are sized to
    // the window: a new size makes them again, new layers or a new format do not.
    if (resized)
        releaseTextures();
    else
        releaseTargets();
    if (!m_sampler) {
        m_sampler.reset(rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                        QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
        if (!m_sampler->create())
            throw std::runtime_error("shader sampler allocation failed");
    }
    for (int i = 0; i < 2; ++i) {
        m_textures[i].reset(
            rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        if (!m_textures[i]->create())
            throw std::runtime_error("shader texture allocation failed");
        // Pane passes only redraw pane regions; the rest is the copied input.
        m_targets[i].reset(
            rhi->newTextureRenderTarget({m_textures[i].get()}, QRhiTextureRenderTarget::PreserveColorContents));
        if (!m_renderPass) {
            m_renderPass.reset(m_targets[i]->newCompatibleRenderPassDescriptor());
        }
        m_targets[i]->setRenderPassDescriptor(m_renderPass.get());
        if (!m_targets[i]->create())
            throw std::runtime_error("shader target allocation failed");
    }
    m_gridTarget.reset(rhi->newTextureRenderTarget({m_textures[0].get()}));
    if (!m_gridPass) {
        m_gridPass.reset(m_gridTarget->newCompatibleRenderPassDescriptor());
        ++m_passGeneration;
    }
    m_gridTarget->setRenderPassDescriptor(m_gridPass.get());
    if (!m_gridTarget->create())
        throw std::runtime_error("grid target allocation failed");
    // Vulkan load operations belong to the render-pass descriptor. Reuse the
    // clearing grid descriptor, not the preserving pane-pass descriptor.
    for (int i = 0; i < 2; ++i) {
        m_windowTargets[i].reset(rhi->newTextureRenderTarget({m_textures[i].get()}));
        m_windowTargets[i]->setRenderPassDescriptor(m_gridPass.get());
        if (!m_windowTargets[i]->create())
            throw std::runtime_error("window shader target allocation failed");
    }
    if (layered()) {
        // Cleared like the grid target, so the grid's pipelines draw into them.
        for (int i = 0; i <= LayerCount; ++i) {
            auto& tex = m_textures[FirstLayerTexture + i];
            tex.reset(rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
            if (!tex->create())
                throw std::runtime_error("layer texture allocation failed");
            m_layerTargets[i].reset(rhi->newTextureRenderTarget({tex.get()}));
            m_layerTargets[i]->setRenderPassDescriptor(m_gridPass.get());
            if (!m_layerTargets[i]->create())
                throw std::runtime_error("layer target allocation failed");
        }
    }
    if (textHistory()) {
        m_previousText.reset(
            rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        if (!m_previousText->create())
            throw std::runtime_error("text history allocation failed");
        m_historyTarget.reset(rhi->newTextureRenderTarget({m_previousText.get()}));
        m_historyTarget->setRenderPassDescriptor(m_gridPass.get());
        if (!m_historyTarget->create())
            throw std::runtime_error("text history target allocation failed");
    }
    m_size = size;
    return m_gridTarget.get();
}

QRhiBuffer* PostChain::uniformBuffer(int index)
{
    while (int(m_ubos.size()) <= index) {
        std::unique_ptr<QRhiBuffer> b(
            m_device.rhi()->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(TerminalUniforms)));
        if (!b->create())
            throw std::runtime_error("shader uniform buffer allocation failed");
        m_ubos.push_back(std::move(b));
    }
    return m_ubos[std::size_t(index)].get();
}

QRhiBuffer* PostChain::panesBuffer()
{
    if (!m_panesUbo) {
        m_panesUbo.reset(
            m_device.rhi()->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(TerminalPaneUniforms)));
        if (!m_panesUbo->create())
            throw std::runtime_error("pane uniform buffer allocation failed");
    }
    return m_panesUbo.get();
}

QRhiBuffer* PostChain::paneCardsBuffer()
{
    if (!m_paneCards) {
        // A storage buffer cannot be Dynamic: uploadPanes() stages the cards
        // that changed.
        m_paneCards.reset(m_device.rhi()->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                                    quint32(sizeof(TerminalPaneCard)) * quint32(m_paneCardCapacity)));
        if (!m_paneCards->create())
            throw std::runtime_error("pane card buffer allocation failed");
        m_paneCardsShown.clear();
    }
    return m_paneCards.get();
}

void PostChain::uploadPanes(QRhiResourceUpdateBatch* updates, const TerminalPaneUniforms& panes,
                            const std::vector<TerminalPaneCard>& cards)
{
    updates->updateDynamicBuffer(panesBuffer(), 0, sizeof panes, &panes);
    if (int(cards.size()) > m_paneCardCapacity) {
        // Grow by doubling, so a window that gains panes one at a time
        // makes a new buffer a few times only. Bindings made with the old
        // buffer pick up the new one.
        m_paneCardCapacity = int(std::bit_ceil(cards.size()));
        if (m_paneCards) {
            m_paneCards->setSize(quint32(sizeof(TerminalPaneCard)) * quint32(m_paneCardCapacity));
            if (!m_paneCards->create())
                throw std::runtime_error("pane card buffer allocation failed");
            m_paneCardsShown.clear();
        }
    }
    QRhiBuffer* buffer = paneCardsBuffer();
    // The cards past the last one are zeros, as a card that is not there.
    const auto at = [&cards](std::size_t i) {
        return i < cards.size() ? cards[i] : TerminalPaneCard{};
    };
    const std::size_t capacity = std::size_t(m_paneCardCapacity);
    std::size_t first = 0, end = capacity;
    if (m_paneCardsShown.size() == capacity) {
        const auto same = [&](std::size_t i) {
            const TerminalPaneCard card = at(i);
            return std::memcmp(&card, &m_paneCardsShown[i], sizeof card) == 0;
        };
        while (first < capacity && same(first))
            ++first;
        while (end > first && same(end - 1))
            --end;
    } else {
        m_paneCardsShown.assign(capacity, TerminalPaneCard{});
    }
    if (first == end)
        return;
    for (std::size_t i = first; i < end; ++i)
        m_paneCardsShown[i] = at(i);
    updates->uploadStaticBuffer(buffer, quint32(first * sizeof(TerminalPaneCard)),
                                quint32((end - first) * sizeof(TerminalPaneCard)), &m_paneCardsShown[first]);
}

QRhiTextureRenderTarget* PostChain::tabImageTarget()
{
    m_tabImageUsed = true;
    if (!m_tabImageTarget) {
        QRhi* rhi = m_device.rhi();
        m_tabImage.reset(rhi->newTexture(QRhiTexture::Format(m_format), m_size, 1, QRhiTexture::RenderTarget));
        if (!m_tabImage->create())
            throw std::runtime_error("overview tab allocation failed");
        m_tabImageTarget.reset(rhi->newTextureRenderTarget({m_tabImage.get()}));
        m_tabImageTarget->setRenderPassDescriptor(m_gridPass.get());
        if (!m_tabImageTarget->create())
            throw std::runtime_error("overview tab target failed");
    }
    return m_tabImageTarget.get();
}

void PostChain::shrinkTabToAtlas(RenderFrame& frame, const QRect& tile)
{
    if (!m_tabImage || tile.isEmpty())
        return;
    QRhi* rhi = m_device.rhi();
    if (!m_tabAtlas) {
        // Only overview cards use the atlas, so only they allocate it.
        m_tabAtlas.reset(rhi->newTexture(QRhiTexture::Format(m_format), m_size, 1, QRhiTexture::RenderTarget));
        if (!m_tabAtlas->create())
            throw std::runtime_error("overview atlas allocation failed");
        m_tabAtlasTarget.reset(
            rhi->newTextureRenderTarget({m_tabAtlas.get()}, QRhiTextureRenderTarget::PreserveColorContents));
        m_tabAtlasTarget->setRenderPassDescriptor(m_renderPass.get());
        m_tabAtlasClearTarget.reset(rhi->newTextureRenderTarget({m_tabAtlas.get()}));
        m_tabAtlasClearTarget->setRenderPassDescriptor(m_gridPass.get());
        if (!m_tabAtlasTarget->create() || !m_tabAtlasClearTarget->create())
            throw std::runtime_error("overview atlas target failed");
    }
    // The frame's first tile clears the atlas, so the parts no tile covers
    // (division remainders, bilinear taps at card edges) read transparent.
    const bool clear = !std::exchange(m_tabAtlasCleared, true);
    auto* cb = frame.commands();
    const ShaderProgram& program = shrinkProgram();
    const int ubo = m_nextUbo++;
    TerminalUniforms u{};
    u.base.iResolution[0] = float(tile.width());
    u.base.iResolution[1] = float(tile.height());
    u.terminal.uCanvas[0] = float(tile.x());
    u.terminal.uCanvas[1] = float(tile.y());
    u.terminal.uCanvas[2] = float(tile.width());
    u.terminal.uCanvas[3] = float(tile.height());
    u.terminal.uTargetSize[0] = float(m_size.width());
    u.terminal.uTargetSize[1] = float(m_size.height());
    QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
    updates->updateDynamicBuffer(uniformBuffer(ubo), 0, sizeof u, &u);
    auto* resources = bindings(ubo, 0, nullptr, &program, nullptr, nullptr, m_tabImage.get());
    QRhiRenderPassDescriptor* pass = clear ? m_gridPass.get() : m_renderPass.get();
    frame.beginPass(clear ? m_tabAtlasClearTarget.get() : m_tabAtlasTarget.get(), Qt::transparent, {1.0f, 0}, updates);
    cb->setGraphicsPipeline(pipeline(program, pass));
    cb->setViewport({0, 0, float(m_size.width()), float(m_size.height())});
    cb->setScissor(scissorFor(tile, m_size));
    cb->setShaderResources(resources);
    cb->draw(3);
    frame.endPass();
}

QRhiBuffer* PostChain::graphPassBuffer(int index)
{
    while (int(m_graphPassUbos.size()) <= index) {
        std::unique_ptr<QRhiBuffer> b(
            m_device.rhi()->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(GraphPassUniforms)));
        if (!b->create())
            throw std::runtime_error("graph pass buffer allocation failed");
        m_graphPassUbos.push_back(std::move(b));
    }
    return m_graphPassUbos[std::size_t(index)].get();
}

QRhiBuffer* PostChain::sceneBuffer(int index)
{
    while (int(m_sceneUbos.size()) <= index) {
        std::unique_ptr<QRhiBuffer> b(
            m_device.rhi()->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(TerminalSceneUniforms)));
        if (!b->create())
            throw std::runtime_error("shader scene buffer allocation failed");
        m_sceneUbos.push_back(std::move(b));
    }
    return m_sceneUbos[std::size_t(index)].get();
}

bool PostChain::fitsInputBudget(std::uint64_t bytes)
{
    if (bytes > BufferBudget)
        return false;
    auto resident = [this] {
        std::uint64_t total = 0;
        for (const auto& [key, entry] : m_localTextures)
            total += entry.bytes;
        for (const auto& [key, entry] : m_parameterTextures)
            total += entry.bytes;
        return total;
    };
    if (resident() <= BufferBudget - bytes)
        return true;
    // Copies of rectangles that moved since the last frame are never read
    // again. Everything bound this frame is stamped with m_frame and stays.
    std::erase_if(m_localTextures, [this](const auto& item) {
        return item.second.texture && item.second.used < m_frame;
    });
    std::erase_if(m_parameterTextures, [this](const auto& item) {
        return item.second.texture && item.second.used < m_frame;
    });
    return resident() <= BufferBudget - bytes;
}

QRhiTexture* PostChain::localTexture(QRhiTexture* source, const QRect& rect, QRhiResourceUpdateBatch* updates)
{
    if (rect == QRect(QPoint(), source->pixelSize()))
        return source;
    if (rect.isEmpty() || !QRect(QPoint(), source->pixelSize()).contains(rect))
        throw std::runtime_error("shader region outside source texture");
    const auto key = std::make_tuple(source, rect.x(), rect.y(), rect.width(), rect.height());
    auto& cache = m_localTextures[key];
    cache.used = m_frame;
    if (!cache.texture) {
        const auto bytes =
            std::uint64_t(rect.width()) * rect.height() * (source->format() == QRhiTexture::RGBA16F ? 8 : 4);
        if (!fitsInputBudget(bytes)) {
            m_localTextures.erase(key);
            if (!std::exchange(m_regionBudgetWarned, true))
                qCWarning(lcRender, "Shader input texture budget exceeded (256 MiB); using transparent input");
            return parameterTexture({}, updates);
        }
        cache.bytes = bytes;
        cache.texture.reset(m_device.rhi()->newTexture(source->format(), rect.size()));
        if (!cache.texture->create())
            throw std::runtime_error("shader region allocation failed");
    }
    QRhiTextureCopyDescription copy;
    copy.setSourceTopLeft(rect.topLeft());
    copy.setPixelSize(rect.size());
    updates->copyTexture(cache.texture.get(), source, copy);
    return cache.texture.get();
}

QRhiTexture* PostChain::parameterTexture(const QImage& image, QRhiResourceUpdateBatch* updates)
{
    if (image.isNull()) {
        if (!m_emptyTexture) {
            m_emptyTexture.reset(m_device.rhi()->newTexture(QRhiTexture::RGBA8, QSize(1, 1)));
            if (!m_emptyTexture->create())
                throw std::runtime_error("shader empty texture allocation failed");
            QImage empty(1, 1, QImage::Format_RGBA8888);
            empty.fill(Qt::transparent);
            updates->uploadTexture(m_emptyTexture.get(), empty);
        }
        return m_emptyTexture.get();
    }
    const auto key = image.cacheKey();
    auto& cache = m_parameterTextures[key];
    cache.used = m_frame;
    if (!cache.texture) {
        QImage pixels = image;
        const auto bytes = std::uint64_t(pixels.width()) * pixels.height() * 4;
        const int limit = m_device.rhi()->resourceLimit(QRhi::TextureSizeMax);
        if (pixels.width() > limit || pixels.height() > limit || !fitsInputBudget(bytes)) {
            m_parameterTextures.erase(key);
            if (!std::exchange(m_imageBudgetWarned, true))
                qCWarning(lcRender,
                          "Shader image exceeds GPU size or shared 256 MiB input budget; using transparent image");
            return parameterTexture({}, updates);
        }
        cache.bytes = bytes;
        pixels = pixels.convertToFormat(QImage::Format_RGBA8888);
        if (pixels.isNull())
            throw std::runtime_error("shader image conversion failed");
        cache.texture.reset(m_device.rhi()->newTexture(QRhiTexture::RGBA8, pixels.size()));
        if (!cache.texture->create())
            throw std::runtime_error("shader image allocation failed");
        updates->uploadTexture(cache.texture.get(), pixels);
    }
    return cache.texture.get();
}

std::unique_ptr<QRhiShaderResourceBindings> PostChain::layoutBindings(const ShaderProgram* program)
{
    std::unique_ptr<QRhiShaderResourceBindings> slot(m_device.rhi()->newShaderResourceBindings());
    const BindingStages stages = bindingStagesFor(program);
    namespace B = PhosphorShaders::Bindings;
    std::vector<QRhiShaderResourceBinding>& entries = m_bindingEntries;
    entries.clear();
    entries.insert(
        entries.end(),
        {
            QRhiShaderResourceBinding::uniformBuffer(B::kUniformBlock, stages.forBinding(B::kUniformBlock), nullptr),
            QRhiShaderResourceBinding::sampledTexture(B::kConsumer, stages.forBinding(B::kConsumer), nullptr, nullptr),
            QRhiShaderResourceBinding::sampledTexture(B::kAudioSpectrum, stages.forBinding(B::kAudioSpectrum), nullptr,
                                                      nullptr),
            QRhiShaderResourceBinding::sampledTexture(Bindings::PreviousText, stages.forBinding(Bindings::PreviousText),
                                                      nullptr, nullptr),
            QRhiShaderResourceBinding::uniformBuffer(Bindings::Scene, stages.forBinding(Bindings::Scene), nullptr),
            QRhiShaderResourceBinding::uniformBuffer(Bindings::Panes, stages.forBinding(Bindings::Panes), nullptr),
            QRhiShaderResourceBinding::bufferLoad(Bindings::PaneCards, stages.forBinding(Bindings::PaneCards), nullptr),
            QRhiShaderResourceBinding::sampledTexture(Bindings::TabImage, stages.forBinding(Bindings::TabImage),
                                                      nullptr, nullptr),
            QRhiShaderResourceBinding::sampledTexture(Bindings::TabAtlas, stages.forBinding(Bindings::TabAtlas),
                                                      nullptr, nullptr),
        });
    for (int i = 0; i < MaxShaderBuffers; ++i) {
        const int b = B::kChannelBase + i;
        entries.push_back(QRhiShaderResourceBinding::sampledTexture(b, stages.forBinding(b), nullptr, nullptr));
    }
    for (int i = 0; i < MaxShaderImages; ++i) {
        const int b = B::kUserTextureBase + i;
        entries.push_back(QRhiShaderResourceBinding::sampledTexture(b, stages.forBinding(b), nullptr, nullptr));
    }
    entries.push_back(
        QRhiShaderResourceBinding::sampledTexture(B::kDepth, stages.forBinding(B::kDepth), nullptr, nullptr));
    for (int i = 0; i < (program ? program->storageBuffers() : 0); ++i) {
        const int b = Bindings::GraphBuffers + i;
        entries.push_back(program->storageWrites() & (1u << i)
                              ? QRhiShaderResourceBinding::bufferLoadStore(b, stages.forBinding(b), nullptr)
                              : QRhiShaderResourceBinding::bufferLoad(b, stages.forBinding(b), nullptr));
    }
    if (program && program->graphStage())
        entries.push_back(QRhiShaderResourceBinding::uniformBuffer(Bindings::GraphPass,
                                                                   stages.forBinding(Bindings::GraphPass), nullptr));
    slot->setBindings(entries.begin(), entries.end());
    if (!slot->create())
        throw std::runtime_error("shader layout bindings failed");
    return slot;
}

QRhiShaderResourceBindings* PostChain::bindings(int ubo, int texture, const ShaderRegionState* region,
                                                const ShaderProgram* program, const BufferInputs* buffers,
                                                QRhiResourceUpdateBatch* updates, QRhiTexture* source,
                                                const ShaderProgram* values)
{
    // The images and their overrides are the step's program's: a pass of a
    // graph has none of its own.
    if (!values)
        values = program;
    auto slot = std::unique_ptr<QRhiShaderResourceBindings>(m_device.rhi()->newShaderResourceBindings());
    const BindingStages stages = bindingStagesFor(program);
    auto* input = source ? source : m_textures[texture].get();
    if (region)
        input = localTexture(input, region->rect, updates);
    // Only a program that includes terminal_history.glsl samples the previous
    // text; the others get the input there and no second copy.
    auto* history = input;
    // The renderer creates the spectrum texture only in a frame where an audio
    // program runs (audioReactive()); an idle event chain with audio must not
    // bind it before that.
    QRhiTexture* audio = audioReactive() ? m_device.audioTexture() : nullptr;
    // The history holds the frame's own panes' text: under a fading overlay
    // that is the overlay's, so the pane under it reads its own. Offscreen tab
    // slices keep no text history of their own and never read the current tab's.
    if (m_previousText && program && program->readsPreviousText()) {
        history = !region          ? m_previousText.get()
            : region->offscreenTab ? (updates ? parameterTexture({}, updates) : input)
            : !region->overlayHost ? localTexture(m_previousText.get(), region->rect, updates)
            : m_hostHistory        ? localTexture(m_hostHistory.get(), region->rect, updates)
            : updates              ? parameterTexture({}, updates)
                                   : input;
    }
    // The tab image and the atlas hold other panes: a graph reads only its
    // own pane, and an offscreen slice is what fills them, so both are empty.
    QRhiTexture* tabImage = m_tabImage && !source ? m_tabImage.get() : input;
    QRhiTexture* tabAtlas = m_tabAtlas && !source ? m_tabAtlas.get() : input;
    if (((program && program->graphStage()) || (region && region->offscreenTab)) && updates)
        tabImage = tabAtlas = parameterTexture({}, updates);
    // Phosphor's binding table (PhosphorShaders::Bindings), with the canvas in
    // the consumer slot and the previous text in the first free one.
    namespace B = PhosphorShaders::Bindings;
    std::vector<QRhiShaderResourceBinding>& entries = m_bindingEntries;
    entries.clear();
    entries.insert(
        entries.end(),
        {
            QRhiShaderResourceBinding::uniformBuffer(B::kUniformBlock, stages.forBinding(B::kUniformBlock),
                                                     uniformBuffer(ubo)),
            QRhiShaderResourceBinding::sampledTexture(B::kConsumer, stages.forBinding(B::kConsumer), input,
                                                      m_sampler.get()),
            QRhiShaderResourceBinding::sampledTexture(B::kAudioSpectrum, stages.forBinding(B::kAudioSpectrum),
                                                      audio ? audio : input, m_device.atlasSampler()),
            QRhiShaderResourceBinding::sampledTexture(Bindings::PreviousText, stages.forBinding(Bindings::PreviousText),
                                                      history, m_sampler.get()),
            QRhiShaderResourceBinding::uniformBuffer(Bindings::Scene, stages.forBinding(Bindings::Scene),
                                                     sceneBuffer(ubo)),
            QRhiShaderResourceBinding::uniformBuffer(Bindings::Panes, stages.forBinding(Bindings::Panes),
                                                     panesBuffer()),
            QRhiShaderResourceBinding::bufferLoad(Bindings::PaneCards, stages.forBinding(Bindings::PaneCards),
                                                  paneCardsBuffer()),
            // The shrink pass (an explicit source) renders into the atlas, so it binds neither.
            QRhiShaderResourceBinding::sampledTexture(Bindings::TabImage, stages.forBinding(Bindings::TabImage),
                                                      tabImage, m_sampler.get()),
            QRhiShaderResourceBinding::sampledTexture(Bindings::TabAtlas, stages.forBinding(Bindings::TabAtlas),
                                                      tabAtlas, m_sampler.get()),
        });
    for (int i = 0; i < MaxShaderBuffers; ++i) {
        QRhiTexture* channel = buffers && buffers->textures[i] ? buffers->textures[i] : input;
        // The last frame of a pack target with no feedback: zeros.
        if (buffers && (buffers->emptyChannels & (1u << i)) && updates)
            channel = parameterTexture({}, updates);
        const int b = B::kChannelBase + i;
        entries.push_back(QRhiShaderResourceBinding::sampledTexture(
            b, stages.forBinding(b), channel,
            buffers && buffers->samplers[i] ? buffers->samplers[i] : m_sampler.get()));
    }
    const ShaderParameterValues* overrides = nullptr;
    if (values && region) {
        if (auto it = region->shaderParameters.constFind(values->instanceId()); it != region->shaderParameters.cend())
            overrides = &*it;
    }
    for (int i = 0; i < MaxShaderImages; ++i) {
        QRhiTexture* image = input;
        if (updates)
            image = parameterTexture(values ? imageFor(*values, overrides, i) : QImage(), updates);
        const int b = B::kUserTextureBase + i;
        entries.push_back(QRhiShaderResourceBinding::sampledTexture(b, stages.forBinding(b), image, m_sampler.get()));
    }
    entries.push_back(QRhiShaderResourceBinding::sampledTexture(
        B::kDepth, stages.forBinding(B::kDepth),
        buffers && buffers->depth ? buffers->depth : (updates ? parameterTexture({}, updates) : input),
        m_sampler.get()));
    // The storage buffers that a graph pass declares, for load and store
    // where a compute pass writes them. The layout of its pipeline has the
    // same count (pipeline(), computePipeline()).
    for (int i = 0; i < (program ? program->storageBuffers() : 0); ++i) {
        QRhiBuffer* storage =
            buffers && buffers->storage[std::size_t(i)] ? buffers->storage[std::size_t(i)] : layoutStorage();
        const int b = Bindings::GraphBuffers + i;
        entries.push_back(program->storageWrites() & (1u << i)
                              ? QRhiShaderResourceBinding::bufferLoadStore(b, stages.forBinding(b), storage)
                              : QRhiShaderResourceBinding::bufferLoad(b, stages.forBinding(b), storage));
    }
    // The GraphPass block of every stage of a graph, in the pass's own buffer.
    if (program && program->graphStage()) {
        QRhiBuffer* block = graphPassBuffer(ubo);
        if (buffers && updates)
            updates->updateDynamicBuffer(block, 0, sizeof(GraphPassUniforms), &buffers->graphPass);
        entries.push_back(QRhiShaderResourceBinding::uniformBuffer(Bindings::GraphPass,
                                                                   stages.forBinding(Bindings::GraphPass), block));
    }
    slot->setBindings(entries.begin(), entries.end());
    if (!slot->create())
        throw std::runtime_error("shader sampler bindings failed");
    auto* result = slot.get();
    m_bindings.push_back(std::move(slot));
    return result;
}

QRhiGraphicsPipeline* PostChain::pipeline(const ShaderProgram& program, QRhiRenderPassDescriptor* pass)
{
    GraphicsPipeline& entry = m_pipelines[{&program, pass}];
    if (entry.pipeline) {
        return entry.pipeline.get();
    }
    auto layout = layoutBindings(&program);
    std::unique_ptr<QRhiGraphicsPipeline> slot(m_device.rhi()->newGraphicsPipeline());
    slot->setTopology(QRhiGraphicsPipeline::Triangles);
    slot->setFlags(QRhiGraphicsPipeline::UsesScissor);
    slot->setShaderStages(
        {{QRhiShaderStage::Vertex, program.vertexShader().isValid() ? program.vertexShader() : m_vertex},
         {QRhiShaderStage::Fragment, program.shader()}});
    QRhiVertexInputLayout vertexLayout;
    if (program.meshPass()) {
        slot->setSampleCount(meshSamples(program, m_device.rhi()));
        slot->setDepthTest(true);
        slot->setDepthWrite(true);
        slot->setDepthOp(QRhiGraphicsPipeline::Less);
        if (!program.geometry().vertices.empty()) {
            vertexLayout.setBindings({{sizeof(ShaderMeshVertex)}});
            vertexLayout.setAttributes({{0, 0, QRhiVertexInputAttribute::Float3, offsetof(ShaderMeshVertex, position)},
                                        {0, 1, QRhiVertexInputAttribute::Float3, offsetof(ShaderMeshVertex, normal)},
                                        {0, 2, QRhiVertexInputAttribute::Float2, offsetof(ShaderMeshVertex, uv)}});
        }
    }
    slot->setVertexInputLayout(vertexLayout);
    if (program.depthOutput()) {
        const QRhiGraphicsPipeline::TargetBlend blends[2]{};
        slot->setTargetBlends(std::begin(blends), std::end(blends));
    }
    // The program gives the layout its storage buffers and per-binding stages.
    slot->setShaderResourceBindings(layout.get());
    slot->setRenderPassDescriptor(pass);
    if (!slot->create()) {
        throw std::runtime_error("failed to create the pipeline for shader " + program.id().toStdString());
    }
    entry.layout = std::move(layout);
    entry.pipeline = std::move(slot);
    return entry.pipeline.get();
}

QRhiComputePipeline* PostChain::computePipeline(const ShaderProgram& program)
{
    ComputePipeline& entry = m_computePipelines[&program];
    if (entry.pipeline)
        return entry.pipeline.get();
    auto layout = layoutBindings(&program);
    std::unique_ptr<QRhiComputePipeline> slot(m_device.rhi()->newComputePipeline());
    slot->setShaderStage({QRhiShaderStage::Compute, program.shader()});
    // The program gives the layout its storage buffers and their access.
    slot->setShaderResourceBindings(layout.get());
    if (!slot->create())
        throw std::runtime_error("failed to create the compute pipeline for shader " + program.id().toStdString());
    entry.layout = std::move(layout);
    entry.pipeline = std::move(slot);
    return entry.pipeline.get();
}

void PostChain::clearGraphBuffer(RenderFrame& frame, QRhiBuffer* buffer, std::uint32_t bytes)
{
    QRhi* rhi = m_device.rhi();
    const auto makeBindings = [&](QRhiBuffer* target) {
        std::unique_ptr<QRhiShaderResourceBindings> slot(rhi->newShaderResourceBindings());
        slot->setBindings({QRhiShaderResourceBinding::bufferStore(0, QRhiShaderResourceBinding::ComputeStage, target)});
        if (!slot->create())
            throw std::runtime_error("graph clear bindings failed");
        return slot;
    };
    if (!m_clearPipeline) {
        auto layout = makeBindings(nullptr);
        std::unique_ptr<QRhiComputePipeline> pipeline(rhi->newComputePipeline());
        pipeline->setShaderStage({QRhiShaderStage::Compute, m_clearShader});
        pipeline->setShaderResourceBindings(layout.get());
        if (!pipeline->create())
            throw std::runtime_error("graph clear pipeline failed");
        m_clearLayout = std::move(layout);
        m_clearPipeline = std::move(pipeline);
    }
    // One invocation for each 4-byte word, in groups of 256 (graph_clear.comp):
    // 32,768 groups for the largest buffer.
    constexpr std::uint32_t Group = 256;
    auto* cb = frame.commands();
    auto resources = makeBindings(buffer);
    QRhiShaderResourceBindings* bound = resources.get();
    m_bindings.push_back(std::move(resources));
    frame.beginComputePass();
    cb->setComputePipeline(m_clearPipeline.get());
    cb->setShaderResources(bound);
    cb->dispatch(int((bytes / 4 + Group - 1) / Group), 1, 1);
    frame.endComputePass();
}

QRhiGraphicsPipeline* PostChain::resolvePipeline(QRhiRenderPassDescriptor* pass)
{
    std::unique_ptr<QRhiGraphicsPipeline>& slot = m_resolvePipelines[pass];
    if (slot)
        return slot.get();
    QRhi* rhi = m_device.rhi();
    if (!m_resolveLayout) {
        m_resolveLayout.reset(rhi->newShaderResourceBindings());
        m_resolveLayout->setBindings(
            {QRhiShaderResourceBinding::sampledTexture(0, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr)});
        if (!m_resolveLayout->create())
            throw std::runtime_error("mesh resolve layout bindings failed");
    }
    std::unique_ptr<QRhiGraphicsPipeline> pipeline(rhi->newGraphicsPipeline());
    pipeline->setTopology(QRhiGraphicsPipeline::Triangles);
    pipeline->setFlags(QRhiGraphicsPipeline::UsesScissor);
    pipeline->setShaderStages({{QRhiShaderStage::Vertex, m_vertex}, {QRhiShaderStage::Fragment, m_resolveShader}});
    pipeline->setVertexInputLayout({});
    pipeline->setShaderResourceBindings(m_resolveLayout.get());
    pipeline->setRenderPassDescriptor(pass);
    if (!pipeline->create())
        throw std::runtime_error("failed to create the mesh resolve pipeline");
    slot = std::move(pipeline);
    return slot.get();
}

void PostChain::resolveMultisample(RenderFrame& frame, QRhiTexture* source, QRhiTextureRenderTarget* target, QSize size)
{
    QRhi* rhi = m_device.rhi();
    std::unique_ptr<QRhiShaderResourceBindings> resources(rhi->newShaderResourceBindings());
    resources->setBindings({QRhiShaderResourceBinding::sampledTexture(0, QRhiShaderResourceBinding::FragmentStage,
                                                                      source, m_device.atlasSampler())});
    if (!resources->create())
        throw std::runtime_error("mesh resolve bindings failed");
    QRhiShaderResourceBindings* bound = resources.get();
    m_bindings.push_back(std::move(resources));
    auto* cb = frame.commands();
    frame.beginPass(target, Qt::transparent, {1.0f, 0});
    cb->setGraphicsPipeline(resolvePipeline(target->renderPassDescriptor()));
    cb->setViewport({0, 0, float(size.width()), float(size.height())});
    cb->setScissor(scissorFor(QRect(QPoint(), size), size));
    cb->setShaderResources(bound);
    cb->draw(3);
    frame.endPass();
}

QRhiGraphicsPipeline* PostChain::pickPipeline(const ShaderProgram& program)
{
    GraphicsPipeline& entry = m_pickPipelines[&program];
    if (entry.pipeline)
        return entry.pipeline.get();
    if (!m_pick || !m_pick->pass || m_failedPickPrograms.contains(&program))
        return nullptr;
    auto layout = layoutBindings(nullptr);
    std::unique_ptr<QRhiGraphicsPipeline> slot(m_device.rhi()->newGraphicsPipeline());
    slot->setTopology(QRhiGraphicsPipeline::Triangles);
    slot->setFlags(QRhiGraphicsPipeline::UsesScissor);
    slot->setShaderStages(
        {{QRhiShaderStage::Vertex, m_vertex}, {QRhiShaderStage::Fragment, program.overviewCardShader()}});
    slot->setVertexInputLayout({});
    slot->setShaderResourceBindings(layout.get());
    // Write only red and green (the card number): blue holds the pass's canary from the
    // clear color so collectOverviewCardPick() can verify the GPU wrote it.
    QRhiGraphicsPipeline::TargetBlend blend;
    blend.colorWrite = QRhiGraphicsPipeline::R | QRhiGraphicsPipeline::G;
    slot->setTargetBlends({blend});
    slot->setRenderPassDescriptor(m_pick->pass.get());
    if (!slot->create()) {
        qCWarning(lcRender) << "The overview card test of" << program.id() << "cannot be drawn";
        m_failedPickPrograms.insert(&program);
        return nullptr;
    }
    entry.layout = std::move(layout);
    entry.pipeline = std::move(slot);
    return entry.pipeline.get();
}

bool PostChain::hasOverviewCard() const
{
    if (m_pick && m_pick->broken)
        return false;
    return std::any_of(m_chains.overview.begin(), m_chains.overview.end(), [this](const ShaderProgramPtr& p) {
        return p && p->hasOverviewCard() && !m_failedPickPrograms.contains(p.get());
    });
}

bool PostChain::overviewAnimated() const noexcept
{
    return std::any_of(m_chains.overview.begin(), m_chains.overview.end(), [](const ShaderProgramPtr& p) {
        return p && p->animated();
    });
}

std::uint64_t PostChain::requestOverviewCard(const QPointF& windowPixel)
{
    if (!m_pick)
        m_pick = std::make_unique<Pick>();
    const std::uint64_t serial = ++m_pick->nextSerial;
    m_pick->wanted = Pick::Request{serial, windowPixel};
    return serial;
}

std::optional<PostChain::OverviewCardPick> PostChain::takeOverviewCard()
{
    if (!m_pick)
        return std::nullopt;
    return std::exchange(m_pick->ready, std::nullopt);
}

bool PostChain::overviewCardPickPending() const
{
    return m_pick && (m_pick->reading || m_pick->wanted.has_value());
}

void PostChain::collectOverviewCardPick()
{
    if (!m_pick || !m_pick->reading || !m_pick->readback || !m_pick->readback->done)
        return;
    m_pick->reading = false;
    const QByteArray data = std::move(m_pick->readback->result.data);
    m_pick->readback.reset();
    if (m_pick->readbackGeneration != m_pick->generation)
        return;
    // The clear color wrote m_pick->canary into blue; a missing canary means
    // the readback completed before our pass ran (e.g. another window's frame).
    const bool valid = data.size() >= 4 && static_cast<unsigned char>(data.at(2)) == m_pick->canary;
    if (!valid) {
        if (!m_pick->wanted && m_pick->attempts < 3) {
            ++m_pick->attempts;
            m_pick->wanted = Pick::Request{m_pick->serial, m_pick->point};
        }
        return;
    }
    // The stage writes the card, plus one, into red (the low 8 bits) and
    // green (the high 8 bits), and 0 for none: up to 65535 cards fit, and
    // every device can draw into RGBA8.
    const int value = int(static_cast<unsigned char>(data.at(0))) | int(static_cast<unsigned char>(data.at(1))) << 8;
    OverviewCardPick pick;
    pick.serial = m_pick->serial;
    pick.point = m_pick->point;
    pick.card = value != 0 ? value - 1 : -1;
    m_pick->ready = pick;
}

void PostChain::recordOverviewCardPick(RenderFrame& frame, const ShaderRegionState& window, const ShaderFrameTime& time)
{
    if (!m_pick)
        return;
    // A readback completes when a later frame begins: take it first, so the
    // host sees it after this frame.
    collectOverviewCardPick();
    if (m_pick->broken || !m_pick->wanted || m_pick->reading)
        return;
    QRhi* rhi = m_device.rhi();
    if (!rhi)
        return;
    if (!m_pick->texture) {
        // One pixel: the pack's card test reads the pointer and the inputs
        // that fill() writes, never a pane texture. RGBA8: the stage divides
        // the card number by 255, and every device draws into it.
        m_pick->texture.reset(rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1), 1,
                                              QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        // The texture first: the target's compatible descriptor takes its
        // format from it.
        if (!m_pick->texture->create()) {
            qCWarning(lcRender) << "The overview cards cannot be picked: no target";
            m_pick->broken = true;
            m_pick->wanted.reset();
            return;
        }
        m_pick->target.reset(rhi->newTextureRenderTarget({m_pick->texture.get()}));
        m_pick->pass.reset(m_pick->target->newCompatibleRenderPassDescriptor());
        m_pick->target->setRenderPassDescriptor(m_pick->pass.get());
        if (!m_pick->target->create()) {
            qCWarning(lcRender) << "The overview cards cannot be picked: no target";
            m_pick->broken = true;
            m_pick->wanted.reset();
            return;
        }
    }
    // Every overview pack that defines pOverviewCard draws in chain order,
    // discarding when it returns 0: the last pack that draws a card at the
    // pointer wins, matching painter's order.
    struct Draw
    {
        const ShaderProgram* program = nullptr;
        QRhiGraphicsPipeline* pipeline = nullptr;
        QRhiShaderResourceBindings* resources = nullptr;
    };
    std::vector<Draw> draws;
    for (const ShaderProgramPtr& p : m_chains.overview) {
        if (!p || !p->hasOverviewCard() || m_failedPickPrograms.contains(p.get()))
            continue;
        if (QRhiGraphicsPipeline* pipe = pickPipeline(*p))
            draws.push_back({p.get(), pipe, nullptr});
    }
    if (draws.empty()) {
        m_pick->wanted.reset();
        return;
    }
    QRhiResourceUpdateBatch* updates = rhi->nextResourceUpdateBatch();
    QRhiResourceUpdateBatch* read = updates ? rhi->nextResourceUpdateBatch() : nullptr;
    if (!read) {
        // The batch pool is spent this frame: the pick waits for the next.
        if (updates)
            updates->release();
        return;
    }
    // The pick stands where the window chain's region is, with the pointer at
    // the point that was asked for: each pack's own inputs and parameters, in
    // its own uniform buffer so the frame's earlier passes are not overwritten.
    ShaderRegionState region = window;
    region.mouse = m_pick->wanted->point;
    for (Draw& draw : draws) {
        const int ubo = m_nextUbo++;
        TerminalUniforms u;
        fill(u, region, time, *draw.program);
        updates->updateDynamicBuffer(uniformBuffer(ubo), 0, sizeof u, &u);
        // The pick pipeline uses m_vertex and overviewCardShader() with layoutBindings(nullptr).
        // Pass draw.program only as values so its images and overrides match that layout.
        draw.resources = bindings(ubo, 0, nullptr, nullptr, nullptr, updates, nullptr, draw.program);
    }
    m_pick->canary = (m_pick->canary % 255) + 1;
    auto* cb = frame.commands();
    frame.beginPass(m_pick->target.get(), QColor(0, 0, m_pick->canary, 255), {1.0f, 0}, updates);
    cb->setViewport({0, 0, 1, 1});
    cb->setScissor(QRhiScissor(0, 0, 1, 1));
    for (const Draw& draw : draws) {
        cb->setGraphicsPipeline(draw.pipeline);
        cb->setShaderResources(draw.resources);
        cb->draw(3);
    }
    const Pick::Request request = *m_pick->wanted;
    m_pick->wanted.reset();
    if (request.serial != m_pick->serial)
        m_pick->attempts = 0;
    m_pick->serial = request.serial;
    m_pick->readbackGeneration = m_pick->generation;
    m_pick->point = request.point;
    m_pick->readback = std::make_unique<Pick::Readback>();
    m_pick->readback->result.completed = [raw = m_pick->readback.get()] {
        raw->done = true;
    };
    read->readBackTexture(QRhiReadbackDescription(m_pick->texture.get()), &m_pick->readback->result);
    frame.endPass(read);
    m_pick->reading = true;
}

QRhiShaderResourceBindings* PostChain::compositeBindings(int ubo, int background, int text, int cursor, int other)
{
    while (int(m_compositeUbos.size()) <= ubo) {
        std::unique_ptr<QRhiBuffer> b(
            m_device.rhi()->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(CompositeUniforms)));
        if (!b->create())
            throw std::runtime_error("layer composite buffer allocation failed");
        m_compositeUbos.push_back(std::move(b));
    }
    auto& slot = m_compositeBindings[{ubo, background, text, cursor, other}];
    if (!slot) {
        const auto stage = QRhiShaderResourceBinding::FragmentStage;
        slot.reset(m_device.rhi()->newShaderResourceBindings());
        slot->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(0, stage, m_compositeUbos[std::size_t(ubo)].get()),
            QRhiShaderResourceBinding::sampledTexture(1, stage, m_textures[background].get(), m_sampler.get()),
            QRhiShaderResourceBinding::sampledTexture(2, stage, m_textures[text].get(), m_sampler.get()),
            QRhiShaderResourceBinding::sampledTexture(3, stage, m_textures[cursor].get(), m_sampler.get()),
            QRhiShaderResourceBinding::sampledTexture(4, stage, m_textures[other].get(), m_sampler.get()),
        });
        if (!slot->create())
            throw std::runtime_error("layer composite bindings failed");
    }
    return slot.get();
}

QRhiGraphicsPipeline* PostChain::compositePipeline()
{
    if (m_composite) {
        return m_composite.get();
    }
    QRhi* rhi = m_device.rhi();
    if (!m_compositeLayout) {
        const auto stage = QRhiShaderResourceBinding::FragmentStage;
        m_compositeLayout.reset(rhi->newShaderResourceBindings());
        m_compositeLayout->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(0, stage, nullptr),
            QRhiShaderResourceBinding::sampledTexture(1, stage, nullptr, nullptr),
            QRhiShaderResourceBinding::sampledTexture(2, stage, nullptr, nullptr),
            QRhiShaderResourceBinding::sampledTexture(3, stage, nullptr, nullptr),
            QRhiShaderResourceBinding::sampledTexture(4, stage, nullptr, nullptr),
        });
        if (!m_compositeLayout->create())
            throw std::runtime_error("layer composite layout bindings failed");
    }
    std::unique_ptr<QRhiGraphicsPipeline> pipeline(rhi->newGraphicsPipeline());
    pipeline->setTopology(QRhiGraphicsPipeline::Triangles);
    pipeline->setFlags(QRhiGraphicsPipeline::UsesScissor);
    pipeline->setShaderStages({{QRhiShaderStage::Vertex, m_vertex}, {QRhiShaderStage::Fragment, m_compositeShader}});
    pipeline->setVertexInputLayout({});
    pipeline->setShaderResourceBindings(m_compositeLayout.get());
    pipeline->setRenderPassDescriptor(m_gridPass.get());
    if (!pipeline->create()) {
        throw std::runtime_error("failed to create the layer composite pipeline");
    }
    m_composite = std::move(pipeline);
    return m_composite.get();
}

QRhiTextureRenderTarget* PostChain::layerTarget(Layer layer)
{
    const int i = int(layer);
    m_layerTexture[i] = FirstLayerTexture + i;
    return m_layerTargets[i].get();
}

void PostChain::fillScaled(TerminalUniforms& u, const ShaderRegionState& region, QSize size,
                           const ShaderFrameTime& time, const ShaderProgram& program, const BufferInputs* buffers) const
{
    const double sx = double(size.width()) / region.rect.width(), sy = double(size.height()) / region.rect.height();
    auto scaled = region;
    scaled.rect = QRect(QPoint(), size);
    scaled.cellSize = QSizeF(region.cellSize.width() * sx, region.cellSize.height() * sy);
    auto localCursor = [&](const QRectF& cursor) {
        return QRectF((cursor.x() - region.rect.x()) * sx, (cursor.y() - region.rect.y()) * sy, cursor.width() * sx,
                      cursor.height() * sy);
    };
    scaled.cursor = localCursor(region.cursor);
    scaled.previousCursor = localCursor(region.previousCursor);
    scaled.mouse = QPointF((region.mouse.x() - region.rect.x()) * sx, (region.mouse.y() - region.rect.y()) * sy);
    fill(u, scaled, time, program, buffers);
    // The canvas is the texture. Keep the original window rectangle
    // separately so mesh cameras can span splits.
    u.terminal.uTerminalRect[0] = region.rect.x();
    u.terminal.uTerminalRect[1] = region.rect.y();
    u.terminal.uTerminalRect[2] = region.rect.width();
    u.terminal.uTerminalRect[3] = region.rect.height();
    setGridRect(u.terminal, region.grid.isEmpty() ? region.rect : region.grid);
    u.terminal.uTargetSize[0] = size.width();
    u.terminal.uTargetSize[1] = size.height();
    const bool inWindow = QRectF(QPointF(), QSizeF(m_size)).contains(region.mouse);
    u.terminal.uWindowMouse[0] = inWindow ? float(region.mouse.x()) : -1.0f;
    u.terminal.uWindowMouse[1] = inWindow ? float(region.mouse.y()) : -1.0f;
}

QRhiRenderPassDescriptor* PostChain::graphPass(QRhiTextureRenderTarget* target, int color, int aux, int samples,
                                               bool depth)
{
    auto& pass = m_graphPasses[{color, aux, samples, depth}];
    if (!pass)
        pass.reset(target->newCompatibleRenderPassDescriptor());
    return pass.get();
}

std::optional<PostChain::BufferInputs> PostChain::runGraph(RenderFrame& frame, const ShaderProgram& program, int input,
                                                           const ShaderRegionState& region, const ShaderFrameTime& time,
                                                           int& ubo, GraphStateKey::Scope scope, int chain,
                                                           int chainStep)
{
    // A program with no graph (the passthrough, a program made without
    // compile()) draws over the step's input, as a pack with one pass does.
    if (!program.graph())
        return BufferInputs();
    const GraphProgram& graph = *program.graph();
    const bool pack = graph.pack();
    // A pack with one pass and no buffers draws its program over the step's
    // input: it has no state, and no inputs.
    if (pack && graph.passes().size() == 1 && graph.buffers().empty())
        return BufferInputs();
    if (region.rect.isEmpty())
        return std::nullopt;
    const bool windowBackground = scope == GraphStateKey::Scope::WindowBackground;
    // The region of a pack's state: its pane's identity, its rectangle and
    // its colors. When it changes, the pack starts again from zeros.
    const std::uint64_t identitySnapshot = windowBackground || !region.snapshot ? 0 : region.snapshot->identity.value();
    const std::vector<HistoryRegion> identity{
        {identitySnapshot, region.rect, region.snapshot ? region.snapshot->defaultBg : 0,
         region.snapshot ? region.snapshot->defaultFg : 0, region.cellSize, region.backgroundOpacity, QRect()}};
    // A pane graph: one state on each pane that runs it, whatever chain it
    // is in, and whichever program of the graph runs. A window graph and a
    // window background: one state for the window, on the window canvas. A
    // pack: one state for each step of each chain (@p chain, @p chainStep),
    // and on a pane chain one for each pane region, as pack buffers had.
    // Offscreen tab slices share one offscreen window state (pane 1) for
    // multi-pass window packs so the current tab's state (pane 0) stays intact.
    const bool window = scope == GraphStateKey::Scope::Window;
    const bool pane = scope == GraphStateKey::Scope::Pane;
    const GraphStateKey key = pack
        ? GraphStateKey{GraphStateKey::Owner::Pack, scope,
                        std::uint64_t(std::uint32_t(chain)) << 32 | std::uint32_t(chainStep),
                        pane ? region.pane : (window && region.offscreenTab ? 1u : 0u), pane ? identitySnapshot : 0}
        : GraphStateKey{GraphStateKey::Owner::Script, scope, graph.id(), pane ? region.pane : 0, 0};
    // A script graph that the GPU time policy stopped shows its input. Its
    // state stays for the step that resumes it.
    if (!pack && m_stoppedGraphs.contains(graph.id()))
        return std::nullopt;
    std::unique_ptr<GraphState>& slot = m_graphs[key];
    // A pack's state belongs to its program: another program at the step
    // starts from zeros.
    if (slot && pack && slot->program != &program) {
        for (const auto& [name, pass] : slot->packPasses)
            m_bufferBytes -= pass.bytes;
        slot.reset();
    }
    if (!slot) {
        slot = std::make_unique<GraphState>(m_device.graphMemory());
        if (pack)
            slot->program = &program;
    }
    GraphState& state = *slot;
    state.used = m_frame;
    // More than 32 occurrences of packs with targets or storage buffers in
    // the window: the new ones get transparent targets, and do not run with
    // storage buffers.
    bool overflow = false;
    if (pack && (!graph.targets().empty() || !graph.buffers().empty())) {
        const auto instance = std::make_tuple(&program, chain, chainStep);
        overflow = !m_bufferInstances.contains(instance) && m_bufferInstances.size() >= 32;
        if (!overflow)
            m_bufferInstances.insert(instance);
    }
    // The owner checks the spec against the device (GraphProgram::validate()):
    // a pass that reads more buffers than the device binds has no pipeline.
    if (graph.storagePerPass() > m_device.graphStoragePerPass()) {
        if (!std::exchange(state.refused, true))
            qCWarning(lcRender) << "Graph" << graph.id() << "reads" << graph.storagePerPass()
                                << "storage buffers in one pass, and the device binds" << m_device.graphStoragePerPass()
                                << "for each pass: it does not run";
        return std::nullopt;
    }
    // The same for compute: the owner checks the spec against the caps of
    // the device. A graph with a compute pass does not run while
    // Shaders.compute is off, or on a device with smaller limits.
    if (graph.hasCompute()) {
        const GraphCaps caps = m_device.graphCaps();
        const bool runs =
            caps.compute
            && std::all_of(graph.passes().begin(), graph.passes().end(), [&](const GraphProgram::Pass& pass) {
                   if (!pass.compute)
                       return true;
                   std::uint64_t local = 1;
                   for (std::size_t axis = 0; axis < 3; ++axis) {
                       if (pass.localSize[axis] > caps.localSizeAxes[axis] || pass.groups[axis] > caps.groups)
                           return false;
                       local *= pass.localSize[axis];
                   }
                   return local <= caps.localSize;
               });
        if (!runs) {
            if (!std::exchange(state.computeRefused, true))
                qCWarning(lcRender) << "Graph" << graph.id()
                                    << "has a compute pass that the device cannot run now (Shaders.compute, or the "
                                       "limits of the device): it does not run";
            return std::nullopt;
        }
        state.computeRefused = false;
    }
    QRhi* rhi = m_device.rhi();
    const auto format = [](GraphFormat f) {
        return f == GraphFormat::Rgba8 ? QRhiTexture::RGBA8
            : f == GraphFormat::R32f   ? QRhiTexture::R32F
                                       : QRhiTexture::RGBA16F;
    };
    // Resolve multisampled mesh targets in a fragment pass rather than via
    // Vulkan render-pass resolve attachments: avoids RADV GFX12 compute-resolve
    // DCC corruption and transitions the MSAA texture to SHADER_READ_ONLY_OPTIMAL
    // so QRhi tracks cross-frame barriers cleanly.
    const bool shaderResolve = rhi->isFeatureSupported(QRhi::MultisampleTexture);
    // The render target that writes @p color, and @p aux beside it. A mesh
    // pass draws with its depth buffer, and into its multisampled textures
    // when its target has samples.
    const auto renderTarget = [&](GraphTargetState& color, int colorSide, GraphTargetState* aux, int auxSide,
                                  GraphMeshState* mesh) -> QRhiTextureRenderTarget* {
        const bool msaa = mesh && mesh->multisampleColor;
        QRhiTexture* colorTexture =
            msaa && shaderResolve ? mesh->multisampleColor.get() : color.textures[colorSide].get();
        QRhiTexture* auxTexture = !aux ? nullptr
            : msaa && shaderResolve    ? mesh->multisampleAux.get()
                                       : aux->textures[auxSide].get();
        QRhiRenderBuffer* depth = mesh ? mesh->depth.get() : nullptr;
        auto& target = state.renderTargets[{colorTexture, auxTexture, depth}];
        if (!target) {
            QRhiColorAttachment colorAttachment(colorTexture);
            QRhiColorAttachment auxAttachment(auxTexture);
            if (msaa && !shaderResolve) {
                colorAttachment = QRhiColorAttachment(mesh->multisampleColor.get());
                colorAttachment.setResolveTexture(colorTexture);
                if (auxTexture) {
                    auxAttachment = QRhiColorAttachment(mesh->multisampleAux.get());
                    auxAttachment.setResolveTexture(auxTexture);
                }
            }
            QRhiTextureRenderTargetDescription description;
            if (auxTexture)
                description.setColorAttachments({colorAttachment, auxAttachment});
            else
                description.setColorAttachments({colorAttachment});
            if (depth)
                description.setDepthStencilBuffer(depth);
            target.reset(rhi->newTextureRenderTarget(description));
            target->setRenderPassDescriptor(graphPass(target.get(), int(format(color.settings.format)),
                                                      aux ? int(format(aux->settings.format)) : -1,
                                                      mesh ? mesh->samples : 1, depth != nullptr));
            if (!target->create())
                throw std::runtime_error("graph target failed");
        }
        return target.get();
    };
    // The attachments of mesh pass @p pass, at the size of its output.
    const auto meshOf = [&](const GraphProgram::Pass& pass, const GraphTargetState& out,
                            const GraphTargetState* aux) -> GraphMeshState& {
        const int samples = meshSamples(*pass.program, rhi);
        const int color = int(format(out.settings.format));
        const int auxColor = aux ? int(format(aux->settings.format)) : -1;
        GraphMeshState& mesh = state.meshes[pass.name];
        if (mesh.depth && mesh.size == out.size && mesh.samples == samples && mesh.color == color
            && mesh.aux == auxColor)
            return mesh;
        // The render targets that name the old attachments go with them.
        if (QRhiRenderBuffer* old = mesh.depth.get())
            std::erase_if(state.renderTargets, [old](const auto& item) {
                return std::get<2>(item.first) == old;
            });
        mesh = GraphMeshState();
        mesh.size = out.size;
        mesh.samples = samples;
        mesh.color = color;
        mesh.aux = auxColor;
        mesh.depth.reset(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, out.size, samples));
        if (!mesh.depth->create())
            throw std::runtime_error("graph mesh depth allocation failed");
        if (samples > 1) {
            mesh.multisampleColor.reset(
                rhi->newTexture(QRhiTexture::Format(color), out.size, samples, QRhiTexture::RenderTarget));
            if (!mesh.multisampleColor->create())
                throw std::runtime_error("graph mesh multisample allocation failed");
            if (aux) {
                mesh.multisampleAux.reset(
                    rhi->newTexture(QRhiTexture::Format(auxColor), out.size, samples, QRhiTexture::RenderTarget));
                if (!mesh.multisampleAux->create())
                    throw std::runtime_error("graph mesh multisample allocation failed");
            }
        }
        return mesh;
    };
    // The uploads of this step: zeros into new buffers, then the writes
    // that wait. They go in before the first pass.
    QRhiResourceUpdateBatch* uploads = nullptr;
    const auto uploadBatch = [&] {
        if (!uploads)
            uploads = frame.stage(rhi->nextResourceUpdateBatch());
        return uploads;
    };
    // A window background or a script window graph steps once for the frame's
    // own window. Overlay hosts and offscreen slices draw first and read it as
    // the last frame left it, unless it has no step yet. Multi-pass window
    // packs step for each offscreen slice on their shared offscreen state.
    const bool ready = state.stepped != 0
        && std::all_of(graph.targets().begin(), graph.targets().end(),
                       [&](const GraphProgram::Target& target) {
                           return state.targets.contains(target.name);
                       })
        && std::all_of(graph.buffers().begin(), graph.buffers().end(), [&](const GraphProgram::Buffer& buffer) {
                           return state.buffers.contains(buffer.name);
                       });
    const bool sharedWindow = windowBackground || (!pack && window);
    const bool offscreenWindowPack = pack && window && region.offscreenTab;
    const bool step =
        (state.stepped != m_frame || offscreenWindowPack || (pack && !windowBackground && state.identity != identity))
        && !(windowBackground && region.overlayHost && ready) && !(sharedWindow && region.offscreenTab && ready);
    // The storage buffers that this program has and the state does not: they
    // start as zeros.
    const auto makeBuffers = [&] {
        for (const GraphProgram::Buffer& buffer : graph.buffers()) {
            GraphStorageState& b = state.buffers[buffer.name];
            if (b.buffer)
                continue;
            // Static: QRhi has no Dynamic storage buffer. Its writes go
            // through a staging copy for each frame in flight, which
            // GraphProgram::memory() counts.
            b.buffer.reset(
                rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, quint32(buffer.settings.bytes)));
            if (!b.buffer->create())
                throw std::runtime_error("graph buffer allocation failed");
            // Vulkan gives no contents: a new buffer starts as zeros.
            const QByteArray zeros(qsizetype(buffer.settings.bytes), '\0');
            uploadBatch()->uploadStaticBuffer(b.buffer.get(), 0, quint32(zeros.size()), zeros.constData());
        }
    };
    // A new texture for target @p settings at @p size. Feedback targets clear
    // their read side so inputs see zeros before a pass writes it. Non-feedback
    // targets clear only when requested (for example, a blocked pack pass whose
    // writer does not run), avoiding a back-to-back write hazard on frame 0.
    const auto makeTarget = [&](GraphTargetState& t, const GraphTarget& settings, QSize size, bool clear) {
        t = GraphTargetState();
        t.size = size;
        t.settings.format = settings.format;
        for (int side = 0; side < (settings.feedback ? 2 : 1); ++side) {
            t.textures[side].reset(rhi->newTexture(format(settings.format), t.size, 1, QRhiTexture::RenderTarget));
            if (!t.textures[side]->create())
                throw std::runtime_error("graph texture allocation failed");
        }
        if (settings.feedback || clear) {
            frame.beginPass(renderTarget(t, t.read, nullptr, 0, nullptr), Qt::transparent, {1.0f, 0});
            frame.endPass();
        }
    };
    if (step) {
        if (state.made < 0)
            state.made = time.time;
    }
    if (step && pack && !graph.buffers().empty()) {
        // The storage buffers of a pack count in the buffer budget of the
        // window too, each with its staging copies (GraphLimits::StagingCopies).
        // A buffer cannot be smaller, so a pack whose buffers do not fit does
        // not run. Their entry has a name that no pass has.
        GraphState::PackPass& storage = state.packPasses[QString()];
        if (storage.bytes == 0) {
            std::uint64_t bytes = 0;
            for (const GraphProgram::Buffer& buffer : graph.buffers())
                bytes += std::uint64_t(buffer.settings.bytes) * (1 + GraphLimits::StagingCopies);
            const auto logged = storage.logged;
            storage.blocked = overflow || m_bufferBytes + bytes > BufferBudget;
            storage.logged =
                storage.blocked ? GraphState::PackPass::Logged::Blocked : GraphState::PackPass::Logged::None;
            if (storage.blocked) {
                if (logged != storage.logged)
                    qCWarning(lcRender,
                              "Shader buffer budget exceeded for %s; its storage buffers do not fit, so it "
                              "does not run",
                              qPrintable(program.id()));
                return std::nullopt;
            }
            storage.bytes = bytes;
            m_bufferBytes += bytes;
        }
    }
    if (step && pack) {
        // The targets of each pass fit the buffer budget of the window
        // (BufferBudget), as pack buffers do: smaller, or blocked when a
        // side would be below MinimumBufferSide. A pass and its auxiliary
        // output count as one, with the attachments of a mesh.
        const QSize canvas = region.rect.size();
        const auto texel = [](const GraphTarget& target) -> std::uint64_t {
            return target.format == GraphFormat::Rgba16f ? 8 : 4;
        };
        std::set<QString> freshlyMade;
        for (const GraphProgram::Pass& pass : graph.passes()) {
            if (!pass.program || pass.compute)
                continue;
            const GraphProgram::Target& out = graph.targets()[std::size_t(pass.output)];
            const GraphProgram::Target* aux = pass.aux >= 0 ? &graph.targets()[std::size_t(pass.aux)] : nullptr;
            const ShaderProgram& passProgram = *pass.program;
            const QSize wanted = GraphProgram::targetSize(out.settings, canvas);
            const auto samples = std::uint64_t(meshSamples(passProgram, rhi));
            // The count of pack buffers, which had two sides with or without
            // feedback: the same count keeps the same sizes under the budget.
            const std::uint64_t pixelBytes = texel(out.settings) * (2 + (samples > 1 ? samples : 0)) * (aux ? 2 : 1)
                + (passProgram.meshPass() ? 8 * samples : 0);
            // Imported vertices are shared by every pane that draws the pass,
            // so they count once: only the first state to need them pays.
            const bool meshVertices = passProgram.meshPass() && !passProgram.geometry().vertices.empty();
            const std::uint64_t fixedBytes = meshVertices && !m_meshVertices.contains(&passProgram)
                ? passProgram.geometry().vertices.size() * sizeof(ShaderMeshVertex)
                : 0;
            const auto bytesFor = [&](QSize size) {
                return std::uint64_t(size.width()) * std::uint64_t(size.height()) * pixelBytes + fixedBytes;
            };
            // The size that fits in @p room bytes: both sides shrink by the
            // same factor, and a side below MinimumBufferSide blocks the pass.
            const auto fitted = [&](std::uint64_t room) {
                if (bytesFor(wanted) <= room)
                    return wanted;
                const double fit = room > fixedBytes
                    ? std::sqrt(double(room - fixedBytes) / double(bytesFor(wanted) - fixedBytes))
                    : 0.0;
                const QSize size(int(wanted.width() * fit), int(wanted.height() * fit));
                return std::min(size.width(), size.height()) < MinimumBufferSide ? QSize() : size;
            };
            GraphState::PackPass& budget = state.packPasses[pass.name];
            bool made = state.targets.contains(out.name) && (!aux || state.targets.contains(aux->name));
            // A pass that was shrunk or blocked to fit grows back once the
            // budget has room: to full size, or by at least an eighth per
            // side, so it does not make its targets again every frame for a
            // few pixels.
            bool canGrow = false;
            if (made && budget.wanted == wanted && budget.size != wanted && !overflow) {
                const QSize room = fitted(BufferBudget - m_bufferBytes + budget.bytes);
                canGrow = room == wanted
                    || (!room.isEmpty()
                        && (budget.blocked
                            || (room.width() >= budget.size.width() + budget.size.width() / 8
                                && room.height() >= budget.size.height() + budget.size.height() / 8)));
            }
            if (made && (budget.wanted != wanted || canGrow)) {
                m_bufferBytes -= std::exchange(budget.bytes, 0);
                made = false;
            }
            if (made)
                continue;
            // Render targets name the textures that go here.
            state.renderTargets.clear();
            const auto logged = budget.logged;
            budget.wanted = wanted;
            const QSize size = fitted(overflow ? 0 : BufferBudget - m_bufferBytes);
            budget.blocked = size.isEmpty();
            budget.size = budget.blocked ? QSize(1, 1) : size;
            // Log a change of outcome, not every new rectangle of an animation.
            budget.logged = budget.blocked ? GraphState::PackPass::Logged::Blocked
                : budget.size != wanted    ? GraphState::PackPass::Logged::Shrunk
                                           : GraphState::PackPass::Logged::None;
            if (budget.logged != logged && overflow) {
                qCWarning(lcRender,
                          "More than 32 buffer effect occurrences in this window; %s uses a transparent buffer",
                          qPrintable(program.id()));
            } else if (budget.logged != logged && budget.logged == GraphState::PackPass::Logged::Blocked) {
                qCWarning(lcRender, "Shader buffer budget exceeded for %s; using a transparent buffer",
                          qPrintable(program.id()));
            } else if (budget.logged != logged && budget.logged == GraphState::PackPass::Logged::Shrunk) {
                qCWarning(lcRender, "Shader buffer budget exceeded for %s; rendering it at %dx%d instead of %dx%d",
                          qPrintable(program.id()), budget.size.width(), budget.size.height(), wanted.width(),
                          wanted.height());
            }
            if (!budget.blocked) {
                budget.bytes = bytesFor(budget.size) - fixedBytes;
                m_bufferBytes += bytesFor(budget.size);
            }
            makeTarget(state.targets[out.name], out.settings, budget.size, budget.blocked);
            freshlyMade.insert(out.name);
            if (aux) {
                makeTarget(state.targets[aux->name], aux->settings, budget.size, budget.blocked);
                freshlyMade.insert(aux->name);
            }
        }
        makeBuffers();
        // A new region, a clock that goes back, a second offscreen slice in
        // the same frame, or the first step: feedback targets start at zeros.
        // Skip targets freshly cleared by makeTarget() above so we do not clear twice.
        if (state.frame == 0 || state.identity != identity || time.time < state.time
            || (offscreenWindowPack && state.stepped == m_frame)) {
            for (const GraphProgram::Target& target : graph.targets()) {
                GraphTargetState& t = state.targets.at(target.name);
                if (!target.settings.feedback || freshlyMade.contains(target.name))
                    continue;
                frame.beginPass(renderTarget(t, t.read, nullptr, 0, nullptr), Qt::transparent, {1.0f, 0});
                frame.endPass();
            }
            state.frame = 0;
        }
        state.identity = identity;
        state.time = time.time;
    } else if (step) {
        state.collectReadbacks();
        // The targets and buffers take the shape of this program. A target
        // with the same name, format and size keeps its contents, and so
        // does a buffer with the same name, size and layout. A canvas target
        // follows the canvas, and starts again from zeros when the canvas
        // changes.
        const QSize canvas = region.rect.size();
        const auto kept = [&](const GraphProgram::Target& target) {
            const auto it = state.targets.find(target.name);
            return it != state.targets.end() && it->second.size == GraphProgram::targetSize(target.settings, canvas)
                && it->second.settings.format == target.settings.format;
        };
        const auto keptBuffer = [&](const GraphProgram::Buffer& buffer) {
            const auto it = state.buffers.find(buffer.name);
            return it != state.buffers.end() && it->second.settings.bytes == buffer.settings.bytes
                && it->second.settings.layout == buffer.settings.layout;
        };
        const bool same = state.targets.size() == graph.targets().size()
            && std::all_of(graph.targets().begin(), graph.targets().end(),
                           [&](const GraphProgram::Target& target) {
                               return kept(target)
                                   && state.targets.at(target.name).settings.feedback == target.settings.feedback;
                           })
            && state.buffers.size() == graph.buffers().size()
            && std::all_of(graph.buffers().begin(), graph.buffers().end(), keptBuffer)
            && graph.memory(canvas) == state.reserved;
        if (!same) {
            // The new shape must fit the memory limit of the process, with
            // what this graph holds now counted as free. When it does not,
            // the graph keeps what it has and does not run: it does not
            // render smaller, so its data stays correct.
            const std::uint64_t needed = graph.memory(canvas);
            if (needed > state.reserved && !state.memory.reserve(needed - state.reserved)) {
                if (!std::exchange(state.suspended, true)) {
                    qCInfo(lcRender) << "Graph" << graph.id() << "needs" << needed
                                     << "bytes of GPU memory, past the limit of the graphs: it is suspended";
                    m_graphMemoryChanges.push_back({graph.id(), true});
                }
                return std::nullopt;
            }
            if (needed < state.reserved)
                state.memory.release(state.reserved - needed);
            state.reserved = needed;
            // Render targets name textures that can go below.
            state.renderTargets.clear();
            std::erase_if(state.targets, [&](const auto& item) {
                return std::none_of(graph.targets().begin(), graph.targets().end(), [&](const auto& target) {
                    return target.name == item.first;
                });
            });
            for (const GraphProgram::Target& target : graph.targets()) {
                GraphTargetState& t = state.targets[target.name];
                if (!kept(target)) {
                    makeTarget(t, target.settings, GraphProgram::targetSize(target.settings, canvas), false);
                    continue;
                }
                if (t.settings.feedback && !target.settings.feedback) {
                    // Feedback goes: the side with the last frame stays.
                    if (t.read == 1)
                        std::swap(t.textures[0], t.textures[1]);
                    t.textures[1].reset();
                    t.read = t.previous = 0;
                }
                // A new target, or one that gains feedback: its missing sides.
                for (int side = 0; side < (target.settings.feedback ? 2 : 1); ++side) {
                    if (t.textures[side])
                        continue;
                    t.textures[side].reset(
                        rhi->newTexture(format(target.settings.format), t.size, 1, QRhiTexture::RenderTarget));
                    if (!t.textures[side]->create())
                        throw std::runtime_error("graph texture allocation failed");
                    t.settings.format = target.settings.format;
                    // An input reads this side as the last frame before a
                    // pass writes it: it starts as zeros.
                    if (side == t.read) {
                        frame.beginPass(renderTarget(t, side, nullptr, 0, nullptr), Qt::transparent, {1.0f, 0});
                        frame.endPass();
                    }
                }
            }
            // A buffer that goes, or starts again, takes its readbacks with it.
            const bool buffersChange = std::any_of(state.buffers.begin(), state.buffers.end(), [&](const auto& item) {
                const GraphProgram::Buffer* buffer = graph.buffer(item.first);
                return !buffer || !keptBuffer(*buffer);
            });
            if (buffersChange)
                state.forgetReadbacks();
            std::erase_if(state.buffers, [&](const auto& item) {
                const GraphProgram::Buffer* buffer = graph.buffer(item.first);
                return !buffer || !keptBuffer(*buffer);
            });
            makeBuffers();
        }
        if (std::exchange(state.suspended, false))
            m_graphMemoryChanges.push_back({graph.id(), false});
    }
    if (step) {
        for (const GraphProgram::Target& target : graph.targets()) {
            GraphTargetState& t = state.targets.at(target.name);
            if (!t.sampler || t.settings.nearest != target.settings.nearest
                || t.settings.wrap != target.settings.wrap) {
                const auto filter = target.settings.nearest ? QRhiSampler::Nearest : QRhiSampler::Linear;
                const auto wrap = target.settings.wrap == ShaderWrap::Repeat ? QRhiSampler::Repeat
                    : target.settings.wrap == ShaderWrap::Mirror             ? QRhiSampler::Mirror
                                                                             : QRhiSampler::ClampToEdge;
                t.sampler.reset(rhi->newSampler(filter, filter, QRhiSampler::None, wrap, wrap));
                if (!t.sampler->create())
                    throw std::runtime_error("graph sampler failed");
            }
            t.settings = target.settings;
            t.previous = t.read;
        }
        for (const GraphProgram::Buffer& buffer : graph.buffers())
            state.buffers.at(buffer.name).settings = buffer.settings;
        // The attachments of the mesh passes that this program does not have.
        const auto removed = std::erase_if(state.meshes, [&](const auto& item) {
            return std::none_of(graph.passes().begin(), graph.passes().end(), [&](const GraphProgram::Pass& pass) {
                return pass.name == item.first && pass.program && pass.program->meshPass();
            });
        });
        if (removed)
            std::erase_if(state.renderTargets, [](const auto& item) {
                return std::get<2>(item.first) != nullptr;
            });
        // The writes that wait for this graph, in order.
        if (const auto waiting = pack ? m_graphWrites.end() : m_graphWrites.find(graph.id());
            waiting != m_graphWrites.end()) {
            for (const WaitingWrites& batch : waiting->second) {
                for (const GraphBufferWrite& write : batch.writes) {
                    const auto buffer = state.buffers.find(write.buffer);
                    if (buffer == state.buffers.end() || write.offset % GraphLimits::WriteAlignment
                        || std::uint64_t(write.offset) + std::uint64_t(write.data.size())
                            > buffer->second.settings.bytes) {
                        qCWarning(lcRender)
                            << "Graph" << graph.id() << "drops a write of" << write.data.size() << "bytes at"
                            << write.offset << "into" << write.buffer << ": its program has no such place";
                        continue;
                    }
                    if (!write.data.isEmpty())
                        uploadBatch()->uploadStaticBuffer(buffer->second.buffer.get(), write.offset,
                                                          quint32(write.data.size()), write.data.constData());
                }
            }
            m_graphWrites.erase(waiting);
        }
    }
    std::vector<GraphTargetState*> targets(graph.targets().size());
    for (std::size_t i = 0; i < targets.size(); ++i)
        targets[i] = &state.targets.at(graph.targets()[i].name);
    std::vector<GraphStorageState*> buffers(graph.buffers().size());
    for (std::size_t i = 0; i < buffers.size(); ++i)
        buffers[i] = &state.buffers.at(graph.buffers()[i].name);
    const auto inputsOf = [&](const GraphProgram::Pass& pass) {
        BufferInputs inputs;
        for (std::size_t channel = 0; channel < pass.channels.size(); ++channel) {
            const GraphProgram::Channel& source = pass.channels[channel];
            if (source.source == GraphProgram::Channel::Source::Terminal) {
                // The step's input: bindings() puts the region's copy there.
                inputs.sizes[channel] = region.rect.size();
                continue;
            }
            const GraphTargetState& t = *targets[std::size_t(source.target)];
            inputs.sizes[channel] = t.size;
            // The last frame of a target with no feedback, in a pack: zeros.
            if (source.source == GraphProgram::Channel::Source::Previous && !t.settings.feedback) {
                inputs.emptyChannels |= 1u << channel;
                continue;
            }
            const int side = source.source == GraphProgram::Channel::Source::Current ? t.read : t.previous;
            inputs.textures[channel] = t.textures[side].get();
            inputs.samplers[channel] = t.sampler.get();
        }
        // uDepthBuffer of a pack: zeros without a target, or for the last
        // frame of a target with no feedback.
        if (pass.depth.target >= 0) {
            const GraphTargetState& t = *targets[std::size_t(pass.depth.target)];
            const bool current = pass.depth.source == GraphProgram::Channel::Source::Current;
            if (current || t.settings.feedback)
                inputs.depth = t.textures[current ? t.read : t.previous].get();
        }
        for (std::size_t i = 0; i < pass.buffers.size(); ++i)
            inputs.storage[i] = buffers[std::size_t(pass.buffers[i])]->buffer.get();
        GraphPassUniforms& block = inputs.graphPass;
        if (pass.compute) {
            std::copy(pass.invocations.begin(), pass.invocations.end(), block.uInvocations);
        } else {
            const QSize size = pass.output >= 0 ? targets[std::size_t(pass.output)]->size : region.rect.size();
            block.uInvocations[0] = std::uint32_t(size.width());
            block.uInvocations[1] = std::uint32_t(size.height());
            block.uInvocations[2] = 1;
        }
        block.uGraphFrame[0] = std::uint32_t(state.step);
        block.uGraphFrame[1] = std::uint32_t(&pass - graph.passes().data());
        block.uGraphTime[0] = float(state.made);
        block.uGraphTime[1] = float(time.time - state.made);
        return inputs;
    };
    // The passes run one time in each frame: a pane that shows two times
    // (under a popup, or under an overlay that fades) draws its last pass
    // the second time from what the first time left.
    if (step) {
        state.stepped = m_frame;
        state.step = state.frame;
        state.stepTime = time.time;
        if (!pack) {
            m_graphsRan.insert(graph.id());
            state.ranSinceTaken = true;
        }
        auto* cb = frame.commands();
        // Zeros into the buffers with clear = "frame", before the uploads of
        // this step: those wait in the staged batch for the first pass.
        for (const GraphProgram::Buffer& buffer : graph.buffers())
            if (buffer.settings.clearEachFrame)
                clearGraphBuffer(frame, state.buffers.at(buffer.name).buffer.get(), buffer.settings.bytes);
        for (const GraphProgram::Pass& pass : graph.passes()) {
            if (!pass.program)
                break;
            // A pack pass with no room in the budget keeps its targets of zeros.
            if (const auto budget = state.packPasses.find(pass.name);
                budget != state.packPasses.end() && budget->second.blocked)
                continue;
            if (pass.compute) {
                // The canvas of a compute pass is the pane: iResolution and
                // uTerminalRect describe it.
                const BufferInputs inputs = inputsOf(pass);
                TerminalUniforms u;
                fillScaled(u, region, region.rect.size(), time, program, &inputs);
                u.base.iFrame = state.frame;
                QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
                updates->updateDynamicBuffer(uniformBuffer(ubo), 0, sizeof u, &u);
                QRhiShaderResourceBindings* resources =
                    bindings(ubo++, input, &region, pass.program.get(), &inputs, updates, nullptr, &program);
                // One QRhi pass for each compute pass. QRhi puts the barriers
                // between passes, from what each pass binds.
                frame.beginComputePass(updates);
                cb->setComputePipeline(computePipeline(*pass.program));
                cb->setShaderResources(resources);
                cb->dispatch(int(pass.groups[0]), int(pass.groups[1]), int(pass.groups[2]));
                frame.endComputePass();
                continue;
            }
            const ShaderProgram& passProgram = *pass.program;
            GraphTargetState& out = *targets[std::size_t(pass.output)];
            GraphTargetState* aux = pass.aux >= 0 ? targets[std::size_t(pass.aux)] : nullptr;
            const int outSide = out.settings.feedback ? 1 - out.previous : 0;
            const int auxSide = aux && aux->settings.feedback ? 1 - aux->previous : 0;
            GraphMeshState* mesh = passProgram.meshPass() ? &meshOf(pass, out, aux) : nullptr;
            QRhiTextureRenderTarget* target = renderTarget(out, outSide, aux, auxSide, mesh);
            const BufferInputs inputs = inputsOf(pass);
            TerminalUniforms u;
            fillScaled(u, region, out.size, time, program, &inputs);
            u.base.iFrame = state.frame;
            QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
            updates->updateDynamicBuffer(uniformBuffer(ubo), 0, sizeof u, &u);
            const ShaderGeometry& geometry = passProgram.geometry();
            // The objects of a mesh take their transforms from the graph's
            // uniforms, with the values that the region sets.
            if (!geometry.objects.empty()) {
                ShaderParameterValues values;
                values.params = program.params();
                if (const auto it = region.shaderParameters.constFind(program.instanceId());
                    it != region.shaderParameters.cend())
                    values.merge(*it);
                TerminalSceneUniforms scene{};
                ShaderProgram::sceneMatrices(geometry.objects, values.params, time.time, scene);
                updates->updateDynamicBuffer(sceneBuffer(ubo), 0, sizeof scene, &scene);
            }
            // Imported vertices: one buffer for the pass's program, shared by
            // every state that draws it, as for the mesh passes of packs.
            QRhiBuffer* vertices = nullptr;
            if (mesh && !geometry.vertices.empty()) {
                MeshVertices& shared = m_meshVertices[&passProgram];
                if (!shared.buffer) {
                    shared.buffer.reset(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer,
                                                       quint32(geometry.vertices.size() * sizeof(ShaderMeshVertex))));
                    if (!shared.buffer->create())
                        throw std::runtime_error("graph mesh vertex allocation failed");
                }
                if (!shared.uploaded) {
                    updates->uploadStaticBuffer(shared.buffer.get(), geometry.vertices.data());
                    shared.uploaded = true;
                }
                vertices = shared.buffer.get();
            }
            QRhiShaderResourceBindings* resources =
                bindings(ubo++, input, &region, pass.program.get(), &inputs, updates, nullptr, &program);
            frame.beginPass(target, Qt::transparent, {1.0f, 0}, updates);
            cb->setGraphicsPipeline(pipeline(passProgram, target->renderPassDescriptor()));
            cb->setViewport({0, 0, float(out.size.width()), float(out.size.height())});
            cb->setScissor(scissorFor(QRect(QPoint(), out.size), out.size));
            cb->setShaderResources(resources);
            if (vertices) {
                const QRhiCommandBuffer::VertexInput binding(vertices, 0);
                cb->setVertexInput(0, 1, &binding);
            }
            if (geometry.objects.empty()) {
                cb->draw(quint32(passProgram.vertexCount()), quint32(geometry.instances));
            } else {
                // One draw for each object with vertices: its first instance
                // is its index.
                for (std::size_t object = 0; object < geometry.objects.size(); ++object) {
                    const ShaderSceneObject& node = geometry.objects[object];
                    if (node.vertexCount > 0)
                        cb->draw(quint32(node.vertexCount), 1, quint32(node.firstVertex), quint32(object));
                }
            }
            frame.endPass();
            if (mesh && mesh->multisampleColor && shaderResolve) {
                resolveMultisample(frame, mesh->multisampleColor.get(), renderTarget(out, outSide, nullptr, 0, nullptr),
                                   out.size);
                if (aux && mesh->multisampleAux)
                    resolveMultisample(frame, mesh->multisampleAux.get(),
                                       renderTarget(*aux, auxSide, nullptr, 0, nullptr), aux->size);
            }
            out.read = outSide;
            if (aux)
                aux->read = auxSide;
        }
        // The readbacks come after the passes of the step. They complete in a
        // later frame (GraphState::collectReadbacks()).
        for (auto& [name, b] : state.buffers) {
            if (!b.settings.readback)
                continue;
            QRhiResourceUpdateBatch* read = frame.stage(rhi->nextResourceUpdateBatch());
            state.readbacks.push_back(
                GraphReadback::start(read, b.buffer.get(), b.settings.readback, name, state.generation));
        }
        if (state.frame < std::numeric_limits<int>::max())
            ++state.frame;
    }
    return inputsOf(graph.passes().back());
}

std::vector<PostChain::BufferInputs> PostChain::runStep(RenderFrame& frame, const ShaderProgram& program, int scope,
                                                        int step, int input,
                                                        const std::vector<ShaderRegionState>& regions,
                                                        const ShaderFrameTime& time, int& ubo,
                                                        std::vector<const ShaderProgram*>& drawn)
{
    drawn.assign(regions.size(), &program);
    // The window chain (scope 4) has one region, the window. A window
    // background in the background layer (scope 0) runs on the window region
    // that runLayerChain() gives it. Every other step runs on each pane.
    const GraphStateKey::Scope graphScope = scope == 4 ? GraphStateKey::Scope::Window
        : scope == 0 && program.windowBackground()     ? GraphStateKey::Scope::WindowBackground
                                                       : GraphStateKey::Scope::Pane;
    std::vector<BufferInputs> inputs(regions.size());
    for (std::size_t i = 0; i < regions.size(); ++i) {
        if (auto graph = runGraph(frame, program, input, regions[i], time, ubo, graphScope, scope, step))
            inputs[i] = *graph;
        else
            drawn[i] = ShaderProgram::passthrough().get();
    }
    return inputs;
}

int PostChain::runLayerChain(RenderFrame& frame, const std::vector<ShaderProgramPtr>& chain, PaneChain paneChain,
                             int input, const std::vector<ShaderRegionState>& panes, const ShaderFrameTime& time,
                             int& ubo, int scope)
{
    auto* cb = frame.commands();
    QRhi* rhi = m_device.rhi();
    int current = input;
    int step = 0;
    const auto runOne = [&](const ShaderProgramPtr& program) {
        // A scene background owns one window-sized buffer set. Split animation
        // changes only the scissors, never its camera, targets or mesh draw count.
        std::vector<ShaderRegionState> sharedRegions;
        const bool shared = scope == 0 && program->windowBackground() && !panes.empty();
        if (shared) {
            auto focused = std::find_if(panes.begin(), panes.end(), [](const auto& pane) {
                return pane.focused;
            });
            auto window = focused == panes.end() ? panes.front() : *focused;
            window.rect = QRect(QPoint(), m_size);
            sharedRegions.push_back(std::move(window));
        }
        const auto& regions = shared ? sharedRegions : panes;
        std::vector<const ShaderProgram*> drawn;
        auto buffers = runStep(frame, *program, scope, step++, current, regions, time, ubo, drawn);
        // The layer textures not holding a layer: one is always free.
        int out = FirstLayerTexture;
        while (std::find(std::begin(m_layerTexture), std::end(m_layerTexture), out) != std::end(m_layerTexture)) {
            ++out;
        }
        QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
        const int firstUbo = ubo;
        for (std::size_t i = 0; i < regions.size(); ++i) {
            TerminalUniforms u;
            fill(u, regions[i], time, *drawn[i], &buffers[i]);
            updates->updateDynamicBuffer(uniformBuffer(ubo++), 0, sizeof u, &u);
        }
        std::vector<QRhiShaderResourceBindings*> resources;
        for (std::size_t i = 0; i < regions.size(); ++i)
            resources.push_back(bindings(firstUbo + int(i), current, &regions[i], drawn[i], &buffers[i], updates));
        // Outside the panes the layer stays transparent. A window background
        // draws its one region into each pane, in window coordinates.
        frame.beginPass(m_layerTargets[out - FirstLayerTexture].get(), Qt::transparent, {1.0f, 0}, updates);
        cb->setViewport({0, 0, float(m_size.width()), float(m_size.height())});
        for (std::size_t i = 0; i < panes.size(); ++i) {
            const std::size_t region = shared ? 0 : i;
            cb->setGraphicsPipeline(pipeline(*drawn[region], m_gridPass.get()));
            cb->setScissor(scissorFor(panes[i].rect, m_size));
            cb->setShaderResources(resources[region]);
            cb->draw(drawn[region]->vertexCount());
        }
        frame.endPass();
        for (int& t : m_layerTexture) {
            if (t == current) {
                t = out;
            }
        }
        current = out;
    };
    for (const ShaderProgramPtr& program : chain)
        runOne(program);
    current = runPaneSteps(frame, paneChain, current, panes, time, ubo, scope, chain.size(), true);
    // The window backgrounds of scripts come after the packs of the panes.
    // The state of a script graph is keyed by its ID, not by its step.
    if (scope == 0)
        for (const ShaderProgramPtr& program : m_windowGraphs.background)
            runOne(program);
    return current;
}

const ShaderProgram* PostChain::paneStep(const ShaderRegionState& region, PaneChain chain, std::size_t step) const
{
    if (!chain || region.pane == 0 || region.rect.isEmpty())
        return nullptr;
    const auto it = m_paneChains.find(region.pane);
    if (it == m_paneChains.end())
        return nullptr;
    const auto& programs = it->second.*chain;
    return step < programs.size() ? programs[step].get() : nullptr;
}

int PostChain::runPaneSteps(RenderFrame& frame, PaneChain chain, int current,
                            const std::vector<ShaderRegionState>& regions, const ShaderFrameTime& time, int& ubo,
                            int scope, std::size_t firstStep, bool layer)
{
    if (!chain || m_paneChains.empty())
        return current;
    auto* cb = frame.commands();
    QRhi* rhi = m_device.rhi();
    const ShaderProgram& through = *ShaderProgram::passthrough();
    for (std::size_t step = 0;; ++step) {
        std::vector<const ShaderProgram*> programs(regions.size());
        for (std::size_t i = 0; i < regions.size(); ++i)
            programs[i] = paneStep(regions[i], chain, step);
        if (std::all_of(programs.begin(), programs.end(), [](const ShaderProgram* p) {
                return p == nullptr;
            }))
            return current;
        // The passes of each region's program. The step counts on from the
        // window's chain, so that a pane's state never meets the window's.
        std::vector<BufferInputs> buffers(regions.size());
        for (std::size_t i = 0; i < regions.size(); ++i) {
            if (!programs[i])
                continue;
            if (auto inputs = runGraph(frame, *programs[i], current, regions[i], time, ubo, GraphStateKey::Scope::Pane,
                                       scope, int(firstStep + step)))
                buffers[i] = *inputs;
            else
                programs[i] = &through; // the graph cannot run: the step shows its input
        }
        int out = 0;
        if (layer) {
            out = FirstLayerTexture;
            while (std::find(std::begin(m_layerTexture), std::end(m_layerTexture), out) != std::end(m_layerTexture))
                ++out;
        } else {
            out = 1 - current;
        }
        QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
        if (!layer)
            updates->copyTexture(m_textures[out].get(), m_textures[current].get());
        // A layer's target clears: the regions with no program here draw
        // their pixels through. A pane target keeps the copy of its input.
        std::vector<const ShaderProgram*> drawn(regions.size());
        std::vector<QRhiShaderResourceBindings*> resources(regions.size());
        for (std::size_t i = 0; i < regions.size(); ++i) {
            drawn[i] = programs[i] ? programs[i] : layer && !regions[i].rect.isEmpty() ? &through : nullptr;
            if (!drawn[i])
                continue;
            TerminalUniforms u;
            fill(u, regions[i], time, *drawn[i], programs[i] ? &buffers[i] : nullptr);
            updates->updateDynamicBuffer(uniformBuffer(ubo), 0, sizeof u, &u);
            resources[i] =
                bindings(ubo++, current, &regions[i], drawn[i], programs[i] ? &buffers[i] : nullptr, updates);
        }
        if (layer)
            frame.beginPass(m_layerTargets[out - FirstLayerTexture].get(), Qt::transparent, {1.0f, 0}, updates);
        else
            frame.beginPass(m_targets[out].get(), Qt::black, {1.0f, 0}, updates);
        cb->setViewport({0, 0, float(m_size.width()), float(m_size.height())});
        for (std::size_t i = 0; i < regions.size(); ++i) {
            if (!drawn[i])
                continue;
            cb->setGraphicsPipeline(pipeline(*drawn[i], layer ? m_gridPass.get() : m_renderPass.get()));
            cb->setScissor(scissorFor(regions[i].rect, m_size));
            cb->setShaderResources(resources[i]);
            cb->draw(drawn[i]->vertexCount());
        }
        frame.endPass();
        if (layer) {
            for (int& t : m_layerTexture)
                if (t == current)
                    t = out;
        }
        current = out;
    }
}

void PostChain::composite(RenderFrame& frame, const std::vector<ShaderRegionState>& panes,
                          const std::vector<bool>& cursorBelowText, const ShaderFrameTime& time, const QColor& clear,
                          bool otherCursors, CompositeMode mode)
{
    auto* cb = frame.commands();
    // The text history belongs to the current tab's panes. Overlay hosts keep
    // their own history, and offscreen tab slices leave both untouched.
    if (m_previousText && mode == CompositeMode::CurrentTab) {
        std::vector<HistoryRegion> regions = historyRegions(panes);
        // Never carry another tab's text, or text in its old position, into
        // newly exposed panes. Clock resets also start a fresh history.
        if (!m_historyValid || regions != m_historyRegions || time.time < m_historyTime) {
            frame.beginPass(m_historyTarget.get(), Qt::transparent, {1.0f, 0});
            frame.endPass();
            // A fade ended last frame: the panes that were under it take
            // their trails back from the host history, which still holds them.
            if (m_hostHistory && m_hostHistoryFrame + 1 == m_frame && time.time >= m_hostHistoryTime)
                copyHistoryRegions(frame, m_previousText.get(), m_hostHistory.get(), regions, m_hostHistoryRegions);
        }
        m_historyRegions = std::move(regions);
        m_historyTime = time.time;
    } else if (m_previousText && mode == CompositeMode::OverlayHosts && hostsReadHistory()) {
        std::vector<HistoryRegion> regions = historyRegions(panes);
        const bool goesOn = m_hostHistory && m_hostHistoryFrame + 1 == m_frame && regions == m_hostHistoryRegions
            && time.time >= m_hostHistoryTime;
        if (!goesOn) {
            QRhi* rhi = m_device.rhi();
            if (!m_hostHistory) {
                m_hostHistory.reset(rhi->newTexture(QRhiTexture::Format(m_format), m_size, 1,
                                                    QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
                if (!m_hostHistory->create())
                    throw std::runtime_error("overlay host history allocation failed");
                m_hostHistoryTarget.reset(rhi->newTextureRenderTarget({m_hostHistory.get()}));
                m_hostHistoryTarget->setRenderPassDescriptor(m_gridPass.get());
                if (!m_hostHistoryTarget->create())
                    throw std::runtime_error("overlay host history target failed");
            }
            frame.beginPass(m_hostHistoryTarget.get(), Qt::transparent, {1.0f, 0});
            frame.endPass();
            // A fade starts: each pane that showed last frame where it is now
            // takes its trails from the frame's history, which still holds them.
            if (m_historyValid && time.time >= m_historyTime)
                copyHistoryRegions(frame, m_hostHistory.get(), m_previousText.get(), regions, m_historyRegions);
        }
        m_hostHistoryRegions = std::move(regions);
        m_hostHistoryTime = time.time;
        m_hostHistoryFrame = m_frame;
    }
    int ubo = m_nextUbo;
    const int background = runLayerChain(frame, m_chains.background, &PaneShaderChains::background, m_layerTexture[0],
                                         panes, time, ubo, 0);
    const int text =
        runLayerChain(frame, m_chains.text, &PaneShaderChains::text, m_layerTexture[1], panes, time, ubo, 1);
    const int cursor =
        runLayerChain(frame, m_chains.cursor, &PaneShaderChains::cursor, m_layerTexture[2], panes, time, ubo, 2);
    const int other = otherCursors
        ? runLayerChain(frame, m_chains.cursor, &PaneShaderChains::cursor, m_layerTexture[3], panes, time, ubo, 5)
        : m_layerTexture[3];
    m_nextUbo = ubo;

    const std::size_t uboBase = std::size_t(m_nextCompositeUbo);
    m_nextCompositeUbo += int(panes.size());
    QRhiResourceUpdateBatch* updates = frame.stage(m_device.rhi()->nextResourceUpdateBatch());
    for (std::size_t i = 0; i < panes.size(); ++i) {
        compositeBindings(int(uboBase + i), background, text, cursor, other); // makes the buffer
        const CompositeUniforms u{{float(m_size.width()), float(m_size.height())},
                                  i < cursorBelowText.size() && cursorBelowText[i] ? 1 : 0,
                                  0};
        updates->updateDynamicBuffer(m_compositeUbos[uboBase + i].get(), 0, sizeof u, &u);
    }
    frame.beginPass(m_gridTarget.get(), clear, {1.0f, 0}, updates);
    cb->setGraphicsPipeline(compositePipeline());
    cb->setViewport({0, 0, float(m_size.width()), float(m_size.height())});
    for (std::size_t i = 0; i < panes.size(); ++i) {
        cb->setScissor(scissorFor(panes[i].rect, m_size));
        cb->setShaderResources(compositeBindings(int(uboBase + i), background, text, cursor, other));
        cb->draw(3);
    }
}

void PostChain::copyHistoryRegions(RenderFrame& frame, QRhiTexture* to, QRhiTexture* from,
                                   const std::vector<HistoryRegion>& regions, const std::vector<HistoryRegion>& held)
{
    QRhiResourceUpdateBatch* updates = m_device.rhi()->nextResourceUpdateBatch();
    for (const HistoryRegion& region : regions) {
        if (std::find(held.begin(), held.end(), region) == held.end())
            continue;
        const QRect rect = std::get<1>(region).intersected(QRect(QPoint(), m_size));
        if (rect.isEmpty())
            continue;
        QRhiTextureCopyDescription copy;
        copy.setSourceTopLeft(rect.topLeft());
        copy.setDestinationTopLeft(rect.topLeft());
        copy.setPixelSize(rect.size());
        updates->copyTexture(to, from, copy);
    }
    // Between passes: the layer chains that read @p to bind it next.
    frame.commands()->resourceUpdate(updates);
}

bool PostChain::hostsReadHistory() const
{
    // The chains that run over the panes under fading overlays.
    const auto reads = [](const ShaderProgram& p) {
        return p.readsPreviousText();
    };
    for (const auto* chain : {&m_chains.background, &m_chains.text, &m_chains.cursor, &m_chains.pane})
        if (ShaderChains::anyIn(*chain, reads))
            return true;
    return anyPaneChain(reads);
}

std::vector<PostChain::HistoryRegion> PostChain::historyRegions(const std::vector<ShaderRegionState>& panes)
{
    std::vector<HistoryRegion> regions;
    for (const auto& pane : panes) {
        regions.emplace_back(pane.snapshot ? pane.snapshot->identity.value() : 0, pane.rect,
                             pane.snapshot ? pane.snapshot->defaultBg : 0, pane.snapshot ? pane.snapshot->defaultFg : 0,
                             pane.cellSize, pane.backgroundOpacity, pane.popup);
    }
    return regions;
}

void PostChain::finishFrame(QRhiCommandBuffer* cb)
{
    if (m_previousText) {
        auto* updates = m_device.rhi()->nextResourceUpdateBatch();
        updates->copyTexture(m_previousText.get(), m_textures[m_layerTexture[int(Layer::Text)]].get());
        cb->resourceUpdate(updates);
        m_historyValid = true;
    }
}

void PostChain::fill(TerminalUniforms& u, const ShaderRegionState& s, const ShaderFrameTime& t,
                     const ShaderProgram& program, const BufferInputs* buffers) const
{
    std::memset(&u, 0, sizeof u);
    auto& base = u.base;
    auto& terminal = u.terminal;
    const QRect& r = s.rect;
    for (int i = 0; i < 4; ++i)
        base.qt_Matrix[i * 5] = 1.0f;
    base.qt_Opacity = 1.0f;
    const double wraps = std::floor(t.time / PhosphorShaders::kShaderTimeWrap);
    const double timeHi = wraps * PhosphorShaders::kShaderTimeWrap;
    base.iTimeHi = float(timeHi);
    base.iTime = float(t.time - timeHi);
    base.iTimeDelta = t.delta;
    base.iFrame = t.frame;
    base.iResolution[0] = float(r.width());
    base.iResolution[1] = float(r.height());
    const QPointF mouse = s.mouse - QPointF(r.topLeft());
    if (mouse.x() >= 0 && mouse.y() >= 0 && mouse.x() < r.width() && mouse.y() < r.height()) {
        base.iMouse[0] = float(mouse.x());
        base.iMouse[1] = float(mouse.y());
        base.iMouse[2] = float(mouse.x() / r.width());
        base.iMouse[3] = float(mouse.y() / r.height());
    } else {
        std::fill(std::begin(base.iMouse), std::end(base.iMouse), -1.0f);
    }
    std::copy(t.date.begin(), t.date.end(), base.iDate);
    std::memcpy(base.customParams, program.params().data(), sizeof base.customParams);
    std::memcpy(base.customColors, program.colors().data(), sizeof base.customColors);
    const ShaderParameterValues* overrides = nullptr;
    if (auto it = s.shaderParameters.constFind(program.instanceId()); it != s.shaderParameters.cend())
        overrides = &*it;
    if (overrides)
        overrides->apply(base);
    if (buffers) {
        for (int i = 0; i < PhosphorShaders::Bindings::kChannelResolutionSlots; ++i) {
            base.iChannelResolution[i][0] = float(buffers->sizes[std::size_t(i)].width());
            base.iChannelResolution[i][1] = float(buffers->sizes[std::size_t(i)].height());
        }
    }
    for (int i = 0; i < MaxShaderImages; ++i) {
        const QImage& image = imageFor(program, overrides, i);
        base.iTextureResolution[i][0] = float(image.width());
        base.iTextureResolution[i][1] = float(image.height());
    }
    if (program.requiresAudio()) {
        std::copy(m_device.audioLevels().begin(), m_device.audioLevels().end(), terminal.uAudioLevels);
        base.iAudioSpectrumSize = m_device.audioSpectrumSize();
    }

    terminal.uCanvas[0] = float(r.x());
    terminal.uCanvas[1] = float(r.y());
    terminal.uCanvas[2] = float(r.width());
    terminal.uCanvas[3] = float(r.height());
    terminal.uTargetSize[0] = float(m_size.width());
    terminal.uTargetSize[1] = float(m_size.height());
    terminal.uCellSize[0] = float(s.cellSize.width());
    terminal.uCellSize[1] = float(s.cellSize.height());
    std::copy(std::begin(terminal.uCanvas), std::end(terminal.uCanvas), terminal.uTerminalRect);
    setGridRect(terminal, s.grid.isEmpty() ? r : s.grid);
    terminal.uWindowSize[0] = float(m_size.width());
    terminal.uWindowSize[1] = float(m_size.height());
    const bool inWindow = QRectF(QPointF(), QSizeF(m_size)).contains(s.mouse);
    terminal.uWindowMouse[0] = inWindow ? float(s.mouse.x()) : -1.0f;
    terminal.uWindowMouse[1] = inWindow ? float(s.mouse.y()) : -1.0f;
    setRect(terminal.uCursorRect, s.cursor, r);
    setRect(terminal.uPreviousCursorRect, s.previousCursor, r);
    setColor(terminal.uCursorColor, s.cursorColor);
    setColor(terminal.uPreviousCursorColor, s.previousCursorColor);
    terminal.uCursorState[0] = s.cursorStyle;
    terminal.uCursorState[1] = s.previousCursorStyle;
    terminal.uCursorState[2] = s.cursorVisible ? 1 : 0;
    terminal.uCursorState[3] = s.focused ? 1 : 0;
    terminal.uEventAges[0] = age(t.time, s.cursorChangeTime);
    terminal.uEventAges[1] = age(t.time, s.focusChangeTime);
    terminal.uEventAges[2] = PhosphorShaders::clampLegSeed(s.cursorChangeSeed);
    terminal.uEventAges[3] = PhosphorShaders::clampLegSeed(s.focusChangeSeed);
    if (const PaneSnapshot* snap = s.snapshot) {
        for (int i = 0; i < 256; ++i) {
            setRgb(terminal.uPalette[i], snap->palette[std::size_t(i)]);
        }
        setRgb(terminal.uBackgroundColor, snap->defaultBg);
        setRgb(terminal.uForegroundColor, snap->defaultFg);
        setRgb(terminal.uThemeCursorColor, snap->cursorColor);
        setRgb(terminal.uThemeCursorTextColor, snap->cursorTextColor);
        setRgb(terminal.uSelectionForegroundColor, snap->selectionForegroundColor);
        setRgb(terminal.uSelectionBackgroundColor, snap->selectionBackgroundColor);
    }
    terminal.uBackgroundColor[3] = s.backgroundOpacity;
    std::copy(s.scrollback.begin(), s.scrollback.end(), terminal.uScrollback);
    for (std::size_t i = 0; i < s.signals.size(); ++i) {
        terminal.uSignal[i][0] = s.signals[i].value;
        terminal.uSignal[i][1] = age(t.time, s.signals[i].at);
        terminal.uSignal[i][2] = PhosphorShaders::clampLegSeed(s.signals[i].seed);
    }
    if (s.overlayTransition >= 0) {
        terminal.uOverlayTransition[0] = std::clamp(s.overlayTransition, 0.0f, 1.0f);
        terminal.uOverlayTransition[1] = PhosphorShaders::clampLegSeed(s.overlayTransitionSeed);
        terminal.uOverlayTransition[3] = 1.0f;
    }
}

int PostChain::runRegionChain(RenderFrame& frame, const std::vector<ShaderProgramPtr>& chain, int current,
                              const std::vector<ShaderRegionState>& regions, const ShaderFrameTime& time, int& ubo,
                              int scope, PaneChain paneChain)
{
    // Each step copies the input, then reshades every region.
    auto* cb = frame.commands();
    QRhi* rhi = m_device.rhi();
    const QSize px = m_size;
    int step = 0;
    for (const ShaderProgramPtr& program : chain) {
        std::vector<const ShaderProgram*> drawn;
        auto buffers = runStep(frame, *program, scope, step++, current, regions, time, ubo, drawn);
        const int out = 1 - current;
        QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
        updates->copyTexture(m_textures[out].get(), m_textures[current].get());
        const int firstUbo = ubo;
        for (std::size_t i = 0; i < regions.size(); ++i) {
            TerminalUniforms u;
            fill(u, regions[i], time, *drawn[i], &buffers[i]);
            updates->updateDynamicBuffer(uniformBuffer(ubo++), 0, sizeof u, &u);
        }
        std::vector<QRhiShaderResourceBindings*> resources;
        for (std::size_t i = 0; i < regions.size(); ++i)
            resources.push_back(bindings(firstUbo + int(i), current, &regions[i], drawn[i], &buffers[i], updates));
        frame.beginPass(m_targets[out].get(), Qt::black, {1.0f, 0}, updates);
        cb->setViewport({0, 0, float(px.width()), float(px.height())});
        for (std::size_t i = 0; i < regions.size(); ++i) {
            cb->setGraphicsPipeline(pipeline(*drawn[i], m_renderPass.get()));
            cb->setScissor(scissorFor(regions[i].rect, px));
            cb->setShaderResources(resources[i]);
            cb->draw(drawn[i]->vertexCount());
        }
        frame.endPass();
        current = out;
    }
    return runPaneSteps(frame, paneChain, current, regions, time, ubo, scope, chain.size(), false);
}

void PostChain::captureOverlayHosts(RenderFrame& frame, const std::vector<ShaderRegionState>& hosts,
                                    const ShaderFrameTime& time)
{
    if (hosts.empty())
        return;
    // The panes under the overlays get the pane shaders that they get with no
    // overlay, so the transition starts on exactly what showed. Their buffers
    // are their own, by snapshot, and go on from frame to frame.
    int ubo = m_nextUbo;
    const int current = runRegionChain(frame, m_chains.pane, 0, hosts, time, ubo, 3, &PaneShaderChains::pane);
    m_nextUbo = ubo;
    // Their text layer, as composite(hosts) left it, is their history for
    // the next frame of the fade: kept after their pane chain, which read
    // last frame's. The pane chain uses the first two textures only, so the
    // layer is still there; the frame's own panes draw their layers next.
    if (m_hostHistory && m_hostHistoryFrame == m_frame) {
        QRhiResourceUpdateBatch* keep = m_device.rhi()->nextResourceUpdateBatch();
        keep->copyTexture(m_hostHistory.get(), m_textures[m_layerTexture[int(Layer::Text)]].get());
        frame.commands()->resourceUpdate(keep);
    }
    tabImageTarget(); // makes the tab image for this frame
    // Recorded now, between passes: the frame's grid pass clears the grid texture next.
    QRhiResourceUpdateBatch* updates = m_device.rhi()->nextResourceUpdateBatch();
    updates->copyTexture(m_tabImage.get(), m_textures[current].get());
    frame.commands()->resourceUpdate(updates);
}

void PostChain::captureTabSlice(RenderFrame& frame, const std::vector<ShaderRegionState>& panes,
                                const ShaderRegionState& window, const ShaderFrameTime& time, const QColor& clear)
{
    auto* cb = frame.commands();
    QRhi* rhi = m_device.rhi();
    const QSize px = m_size;
    int current = 0;
    int ubo = m_nextUbo;
    if (!panes.empty())
        current = runRegionChain(frame, m_chains.pane, current, panes, time, ubo, 3, &PaneShaderChains::pane);
    if (!window.rect.isEmpty()) {
        std::vector<ShaderProgramPtr> steps = m_chains.window;
        steps.insert(steps.end(), m_windowGraphs.window.begin(), m_windowGraphs.window.end());
        for (std::size_t i = 0; i < steps.size(); ++i) {
            std::vector<const ShaderProgram*> drawn;
            auto buffers = runStep(frame, *steps[i], 4, int(i), current, {window}, time, ubo, drawn);
            const ShaderProgram& program = *drawn.front();
            const int out = 1 - current;
            QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
            TerminalUniforms u;
            fill(u, window, time, program, &buffers.front());
            updates->updateDynamicBuffer(uniformBuffer(ubo), 0, sizeof u, &u);
            auto* resources = bindings(ubo, current, &window, &program, &buffers.front(), updates);
            frame.beginPass(m_windowTargets[out].get(), clear, {1.0f, 0}, updates);
            cb->setGraphicsPipeline(pipeline(program, m_gridPass.get()));
            cb->setViewport({0, 0, float(px.width()), float(px.height())});
            cb->setScissor(scissorFor(QRect(QPoint(0, 0), px), px));
            cb->setShaderResources(resources);
            cb->draw(program.vertexCount());
            frame.endPass();
            ++ubo;
            current = out;
        }
    }
    m_nextUbo = ubo;
    tabImageTarget(); // makes the tab image for this frame
    // Recorded now, between passes: the next slice or the current tab clears the grid texture next.
    QRhiResourceUpdateBatch* updates = rhi->nextResourceUpdateBatch();
    updates->copyTexture(m_tabImage.get(), m_textures[current].get());
    cb->resourceUpdate(updates);
}

void PostChain::record(RenderFrame& frame, const std::vector<ShaderRegionState>& panes, const ShaderRegionState& window,
                       const ShaderFrameTime& time, QRhiRenderTarget* swapTarget, QRhiRenderPassDescriptor* swapPass,
                       const QColor& clear)
{
    m_eventClock = time.time;
    m_eventTimes.fill(-1e6);
    auto noteEvents = [this](const ShaderRegionState& state) {
        auto newest = [](double& kind, double at) {
            kind = std::max(kind, at);
        };
        newest(m_eventTimes[eventAgeIndex(CursorAge)], state.cursorChangeTime);
        newest(m_eventTimes[eventAgeIndex(FocusAge)], state.focusChangeTime);
        for (const auto& signal : state.signals)
            newest(m_eventTimes[eventAgeIndex(SignalAge)], signal.at);
    };
    for (const ShaderRegionState& state : panes)
        noteEvents(state);
    noteEvents(window);

    auto* cb = frame.commands();
    QRhi* rhi = m_device.rhi();
    const QSize px = m_size;
    int current = 0; // texture holding the latest image
    int ubo = m_nextUbo;

    current = runRegionChain(frame, m_chains.pane, current, panes, time, ubo, 3, &PaneShaderChains::pane);
    // With no visible pane, a window background of a script draws nowhere,
    // but its passes before the last still step one time in each frame on
    // the window canvas, so that its simulation goes on. The window gives
    // its inputs, and its terminal input is the grid with no pane.
    if (panes.empty())
        for (const ShaderProgramPtr& program : m_windowGraphs.background)
            static_cast<void>(
                runGraph(frame, *program, current, window, time, ubo, GraphStateKey::Scope::WindowBackground, 0, 0));
    // An overlay fading in or out: over its pane, between the pane shaders
    // that both images have and the window shaders over the result.
    if (overlayTransitionShowing() && !m_overlayTransitions.empty())
        current = runRegionChain(frame, m_chains.overlayTransition, current, m_overlayTransitions, time, ubo, 6);
    m_overlayTransitions.clear();

    // Window chain; the last step (or a passthrough) writes to the swapchain.
    // Pane effects (frames of panes away from here) run whenever they are
    // active, before the overview or a tab switch takes the window apart,
    // so those start and end on what the window showed.
    // The window graphs of scripts run after the configured window chain,
    // before the event chains: the overview and a tab switch receive the
    // window with them.
    std::vector<ShaderProgramPtr> steps = m_chains.window;
    steps.insert(steps.end(), m_windowGraphs.window.begin(), m_windowGraphs.window.end());
    if (m_paneEffectsShowing)
        steps.insert(steps.end(), m_chains.paneEffects.begin(), m_chains.paneEffects.end());
    if (const auto* event = eventChain(); event && event != &m_chains.paneEffects)
        steps.insert(steps.end(), event->begin(), event->end());
    if (steps.empty()) {
        steps.push_back(ShaderProgram::passthrough());
    }
    for (std::size_t i = 0; i < steps.size(); ++i) {
        std::vector<const ShaderProgram*> drawn;
        auto buffers = runStep(frame, *steps[i], 4, int(i), current, {window}, time, ubo, drawn);
        const ShaderProgram& program = *drawn.front();
        const bool last = i + 1 == steps.size();
        const int out = 1 - current;
        QRhiResourceUpdateBatch* updates = frame.stage(rhi->nextResourceUpdateBatch());
        TerminalUniforms u;
        fill(u, window, time, program, &buffers.front());
        updates->updateDynamicBuffer(uniformBuffer(ubo), 0, sizeof u, &u);
        auto* resources = bindings(ubo, current, &window, &program, &buffers.front(), updates);
        // A vertex stage that shrinks the quad shows the window's clear colour
        // around it, translucency included.
        frame.beginPass(last ? swapTarget : m_windowTargets[out].get(), clear, {1.0f, 0}, updates);
        cb->setGraphicsPipeline(pipeline(program, last ? swapPass : m_gridPass.get()));
        cb->setViewport({0, 0, float(px.width()), float(px.height())});
        cb->setScissor(scissorFor(QRect(QPoint(0, 0), px), px));
        cb->setShaderResources(resources);
        cb->draw(program.vertexCount());
        ++ubo;
        if (!last) {
            frame.endPass();
            current = out;
        }
    }
    // Save m_nextUbo so recordOverviewCardPick() allocates its own uniform
    // buffers after record() in the same frame; prepare() resets it.
    m_nextUbo = ubo;
}

} // namespace AfterglowRender
