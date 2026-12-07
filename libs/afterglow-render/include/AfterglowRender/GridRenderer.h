// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/LruCache.h>
#include <AfterglowRender/GraphTimePolicy.h>
#include <AfterglowRender/PostChain.h>
#include <AfterglowRender/ShaderProgram.h>
#include <AfterglowRender/afterglowrender_export.h>

#include <QElapsedTimer>
#include <QImage>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QColor>
#include <QSize>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace AfterglowVt {
enum class BidiMode : std::uint8_t;
}

class QRhiBuffer;
class QRhiGraphicsPipeline;
class QRhiRenderPassDescriptor;
class QRhiShaderResourceBindings;
class QRhiTexture;
class QRhiTextureRenderTarget;
class QRhiCommandBuffer;
class QRhiRenderTarget;
class QRhiResourceUpdateBatch;
class QRhiSwapChain;
class QWindow;
struct QRhiReadbackResult;
typedef struct hb_buffer_t hb_buffer_t;

namespace AfterglowVt {
struct ImageFrame;
using FramePtr = std::shared_ptr<const ImageFrame>;
}

namespace AfterglowRender {

class FontSet;
class GlyphCache;
class GpuDevice;
struct FontResources;
struct PaneSnapshot;

/// GPU instance record shared by every quad the grid draws.
struct Instance
{
    float x, y, w, h;
    float u0, v0, u1, v1;
    std::uint32_t color;
    std::uint32_t kind;
    std::uint32_t atlasPage = 0; ///< CPU draw batching; not a shader attribute
};

enum class InstanceKind : std::uint32_t {
    Solid = 0,
    GrayGlyph = 1,
    ColorGlyph = 2,
    Undercurl = 3,
    Dotted = 4,
    Dashed = 5,
    SubpixelGlyph = 6,
    /// Gray atlas coverage drawn as is, without the text gamma: shade
    /// characters are fixed densities, not antialiased edges.
    LinearGlyph = 7,
};

/// Turns pane snapshots into instances: background runs, shaped text,
/// decorations and the cursor.
class AFTERGLOWRENDER_EXPORT FrameBuilder
{
public:
    FrameBuilder();
    ~FrameBuilder();
    FrameBuilder(const FrameBuilder&) = delete;
    FrameBuilder& operator=(const FrameBuilder&) = delete;

    struct PaneParams
    {
        QRect rect; ///< whole pane, framebuffer pixels
        QPoint contentOrigin; ///< top-left of cell (0, 0)
        bool focused = false;
        bool cursorBlinkOn = true;
        int cursorBlinkOverride = -1; ///< -1 follows terminal mode, 0 steady, 1 blinking
        /// The visible phase of blinking text (SGR 5).
        bool textBlinkOn = true;
        /// Where the cursor is drawn, in pixels from cell (0, 0), while it
        /// glides between cells. Unset draws it at its cell.
        std::optional<QPointF> cursorPosition;
        /// Content shift upwards in pixels, for scrolling by part of a row.
        float scrollShift = 0;
        /// Opacity of the default background (window translucency).
        std::uint8_t backgroundAlpha = 255;
        /// Disabled when text cannot be composited directly onto an opaque background.
        bool allowSubpixel = true;
        /// A link under the pointer, underlined: cells of this snapshot link
        /// index, or a detected URL as a run of cells on one row.
        std::uint32_t hoveredLink = 0;
        int hoverRow = -1;
        int hoverColStart = 0;
        int hoverColEnd = -1; ///< inclusive
        /// Script signals for shaders (uSignal); unset when @c at is empty.
        /// @c seed is the seed in [0, 1) of the set that gave the value: the
        /// same in every pane that one set reached.
        struct Signal
        {
            float value = 0;
            std::optional<std::chrono::steady_clock::time_point> at;
            float seed = 0;
        };
        std::array<Signal, 8> signals{};
        ShaderParameterMap shaderParameters;
        /// Names the pane to WindowRenderer::paneContentPoint(); 0 is none.
        std::uint32_t id = 0;
        /// Highlighted in the pane overview, or the card it closes onto
        /// while it closes.
        bool highlighted = false;
        /// The pane that the overview's highlight last left, for a pack
        /// that fades the highlight from one pane to the next.
        bool highlightOrigin = false;
        /// How far a new split has opened (1 when open), and the edge it
        /// opened from: 0 none, 1 left, 2 top, 3 right, 4 bottom.
        float openProgress = 1.0f;
        int openEdge = 0;
        float openSeed = 0; ///< the seed in [0, 1) of the split that opened it
        /// Where its shell runs: 0 here, 1 remote, 2 elevated, 3 a container;
        /// where it ran before the last change, so a pack can blend from it;
        /// and how far the last change has run (1 when settled).
        int context = 0;
        int previousContext = 0;
        float contextProgress = 1.0f;
        float contextSeed = 0; ///< the seed in [0, 1) of the last change
        /// A script's pulse (afterglow.pulse): how far it has run (1 when
        /// done), which effect, and its palette colour.
        float pulseProgress = 1.0f;
        int pulseEffect = 0;
        int pulseColor = 0;
        float pulseSeed = 0; ///< the seed in [0, 1) of the pulse
    };

    /// Where each layer's instances start, relative to the pane's first:
    /// backgrounds (the default background first), then text and
    /// decorations, then the cursor (a block cursor and the extra cursors of
    /// its shape group), then from cursorOtherStart the extra cursors of the
    /// other shape group.
    struct Ranges
    {
        std::size_t textStart = 0;
        std::size_t cursorStart = 0;
        std::size_t cursorOtherStart = 0;
        /// A block cursor goes under the text; other shapes go over it.
        bool cursorBelowText = false;
    };

    /// What the last build of a pane made of each of its rows, so that the
    /// next build copies a row whose cells did not change
    /// (PaneSnapshot::rowStamp()) instead of making it again. Clear it when
    /// the fonts or the glyph cache change: the copies name their glyphs.
    struct RowCache
    {
        struct Row
        {
            std::uint64_t stamp = 0; ///< the row's rowStamp(), or 0: build it again
            bool blinks = false; ///< has blinking text, drawn with hideBlinking
            bool hideBlinking = false;
            bool links = false; ///< has links, drawn with hoveredLink
            std::uint32_t hoveredLink = 0;
            bool hoverRow = false; ///< was the hover row, drawn with hoverStart and hoverEnd
            int hoverStart = 0, hoverEnd = -1;
            /// Its backgrounds, text and decorations: where they start in
            /// the last build, and how many instances.
            std::array<std::uint32_t, 3> start{};
            std::array<std::uint32_t, 3> count{};
        };
        std::vector<Row> rows;
        /// What every row's instances depend on besides the row.
        struct Context
        {
            float ox = 0, oy = 0;
            int cols = 0;
            int cellWidth = 0, cellHeight = 0, baseline = 0;
            float dpr = 1;
            bool allowSubpixel = true;
            std::uint8_t backgroundAlpha = 255;
            bool operator==(const Context&) const = default;
        } context;
    };

    /// Lets buildPane() copy rows from the pane's last build.
    struct Reuse
    {
        RowCache& rows;
        const std::vector<Instance>& previous; ///< the instances of the last build, which @c rows describes
        /// Set by buildPane(): the instances before it are the same as in
        /// @c previous, at the same places.
        std::size_t firstChanged = 0;
        /// Set by buildPane(): the rows that it copied, and the rows that it made.
        std::size_t rowsKept = 0;
        std::size_t rowsBuilt = 0;
    };

    /// Appends the pane's instances. Atlas pages grow with the visible working
    /// set; allocation failures throw before a partial frame can be submitted.
    /// A glyph the atlas cannot hold is left out. With @p reuse, a row that
    /// did not change since the last build is copied from that build.
    void buildPane(const PaneSnapshot& snap, const PaneParams& params, FontSet& fonts, GlyphCache& glyphs,
                   std::vector<Instance>& out, Ranges& ranges, Reuse* reuse = nullptr);

    void clearShapeCache()
    {
        m_shapeCache.clear();
    }
    /// Starts a frame: the shapes that this frame uses stay cached, also
    /// when they need more than the limit of the cache.
    void startFrame()
    {
        m_shapeCache.newGeneration();
    }
    /// The limit of the shape cache, which counts the bytes of its keys and
    /// glyphs, and what it holds now.
    static constexpr std::size_t DefaultShapeCacheBytes = std::size_t(2) << 20;
    void setShapeCacheLimit(std::size_t bytes)
    {
        m_shapeCache.setLimit(bytes);
    }
    std::size_t shapeCacheBytes() const
    {
        return m_shapeCache.bytes();
    }
    std::size_t shapeCacheEntries() const
    {
        return m_shapeCache.size();
    }

private:
    struct ShapedGlyph
    {
        std::uint32_t glyphId;
        std::uint32_t cluster;
        float xOffset; ///< from the start of its cluster
        float yOffset;
        float penX; ///< from the start of the run, offset included
    };
    struct ShapeKey
    {
        int face;
        int slot;
        bool rtl;
        std::uint32_t script;
        std::u32string text;
        /// ShapeKeyHash of the fields above, set once for each lookup: the
        /// cache hashes a key again when it removes it.
        std::size_t hash = 0;
        bool operator==(const ShapeKey&) const = default;
    };
    struct ShapeKeyHash
    {
        std::size_t operator()(const ShapeKey& k) const noexcept;
    };

    const std::vector<ShapedGlyph>& shape(FontSet& fonts, int face, int slot, const std::u32string& text,
                                          bool rtl = false, std::uint32_t script = 0);

    std::uint64_t m_shapeFont = 0;
    LruCache<ShapeKey, std::vector<ShapedGlyph>, ShapeKeyHash> m_shapeCache{DefaultShapeCacheBytes};
    ShapeKey m_lookup; ///< reused for lookups, so a cache hit copies no text
    std::u32string m_runText;
    std::vector<int> m_runColumns;
    std::vector<int> m_columns;
    std::vector<std::uint32_t> m_clusters;
    /// buildPane(): for each row, the row of the last build that it copies
    /// (-1: it builds the row), and the last build's rows as they were.
    std::vector<int> m_keepRows;
    std::vector<RowCache::Row> m_lastRows;
    std::vector<std::pair<std::uint64_t, int>> m_stampIndex;
    hb_buffer_t* m_hbBuffer = nullptr;
};

/// One window's swapchain and pipelines on the shared GpuDevice. Without
/// shaders all panes of the window are drawn in one render pass; with them
/// the grid (or each layer) goes to offscreen textures that PostChain runs
/// its passes over.
class AFTERGLOWRENDER_EXPORT WindowRenderer
{
public:
    struct Pane
    {
        const PaneSnapshot* snapshot = nullptr;
        FrameBuilder::PaneParams params;
        /// A script's area docked at an edge of the pane: drawn over the
        /// pane after its grid, inside params.rect, in the pane's opacity.
        struct Dock
        {
            const PaneSnapshot* snapshot = nullptr;
            QRect rect; ///< framebuffer pixels; cell (0,0) is its top left
        };
        /// Part of the pane: its chains, card, tab image and closing frame
        /// show them too.
        std::vector<Dock> docks = {};
        /// A program run over the pane (an overlay), with a terminal of its
        /// own: its grid takes the place of the pane's, under the pane's
        /// docks and through the pane's chains, card and tab image. A popup
        /// takes a part of the pane's grid instead, over the pane, which
        /// still shows around it. It fades in by @c progress: 0 shows the
        /// pane, 1 the overlay. Between, the overlay transition chain blends
        /// the two; without that chain the overlay shows from halfway.
        struct Overlay
        {
            const PaneSnapshot* snapshot = nullptr;
            float progress = 1;
            float seed = 0; ///< the seed in [0, 1) of the fade (uOverlayTransition.y)
            /// It runs and has the pane's keyboard. One that ended fades out
            /// on its last frame, and the pane has its keyboard again.
            bool running = true;
            /// The overlay's own grid state, as in FrameBuilder::PaneParams.
            /// The rest (rectangle, focus, opacity, chain inputs, effects) is
            /// the pane's. For a popup, its rectangle is its own, and while it
            /// runs, so is the cursor of the chain inputs.
            std::optional<QPointF> cursorPosition;
            float scrollShift = 0;
            std::uint32_t hoveredLink = 0;
            int hoverRow = -1;
            int hoverColStart = 0;
            int hoverColEnd = -1; ///< inclusive
            /// A box over the pane, at Popup::rect. The pane is drawn first,
            /// with an unfocused cursor while the popup runs, then the border,
            /// then the popup's grid, then the dim around them.
            struct Popup
            {
                /// The popup's grid, in framebuffer pixels; cell (0,0) is
                /// its top left. The border goes around it.
                QRect rect;
                /// A line one cell wide around the grid, with @c title
                /// (UTF-8) in its top edge, on the grid's default background.
                bool border = false;
                std::string title;
                bool roundedCorners = true; ///< else square
                /// The order of the title, as Terminal.bidi orders a pane's
                /// text: logical when off, else visual with that direction.
                AfterglowVt::BidiMode bidi{}; ///< Off
                std::uint32_t borderColor = 0; ///< packRgba
                std::uint32_t titleColor = 0;
                /// The opacity of a black layer over the pane around the popup.
                float dim = 0;
            };
            std::optional<Popup> popup = {};
        };
        std::optional<Overlay> overlay = {};
        /// Read for a window's dock only (setDocks): how much of it shows,
        /// from 0 to 1. Below 1 the dock is drawn whole into a texture of its
        /// own first, then mixed by it with what the window has under it. At
        /// 0 it is not drawn.
        float opacity = 1;
    };

    /// @p window may be null for a renderer that only renders to images;
    /// then setDevicePixelRatio() chooses the font scale.
    WindowRenderer(GpuDevice& device, QWindow* window);
    void setDevicePixelRatio(qreal dpr)
    {
        m_devicePixelRatio = dpr;
    }
    /// The font size of this window in points, or 0 for the size of the
    /// device's FontSpec. fonts() gives the resources of this size.
    void setFontPoints(float points)
    {
        m_fontPoints = points;
    }
    float fontPoints() const noexcept
    {
        return m_fontPoints;
    }
    ~WindowRenderer();

    WindowRenderer(const WindowRenderer&) = delete;
    WindowRenderer& operator=(const WindowRenderer&) = delete;

    /// Lets the compositor blend the window with what is behind it (the
    /// swapchain carries premultiplied alpha). Recreates the swapchain.
    void setTranslucent(bool translucent);

    /// Creates or resizes the swapchain for the window's current size.
    /// Returns false while the window has no usable surface.
    bool ensureSwapChain();
    void releaseSwapChain();
    QSize pixelSize() const;

    /// Optional diagnostic sampling. GPU time is asynchronous, in seconds;
    /// zero means unavailable. It need not describe the most recent frame.
    void setGpuTimingEnabled(bool enabled)
    {
        m_gpuTimingEnabled = enabled;
        m_completedGpuSeconds = 0;
    }
    double completedGpuSeconds() const
    {
        return m_completedGpuSeconds;
    }
    std::uint64_t submittedFrames() const
    {
        return m_submittedFrames;
    }

    FontResources& fonts();

    /// Post-processing shaders: over each layer, each pane and the whole window.
    void setShaderChains(ShaderChains chains);
    /// The packs that pane @p pane (PaneParams::id) runs after the window's
    /// layer and pane chains (PostChain::setPaneChains). Empty chains remove
    /// them. The other panes keep their buffers and text history.
    void setPaneChains(std::uint32_t pane, PaneShaderChains chains);
    /// The render graphs of scripts that the whole window runs
    /// (PostChain::setWindowGraphs()), in place of the ones it ran.
    void setWindowGraphs(WindowGraphs graphs);
    /// Ends script graph @p graph: the targets that it keeps go
    /// (PostChain::endGraph()).
    void endGraph(std::uint64_t graph);
    /// The script graphs whose targets went with the GPU resources of the
    /// window since the last call (PostChain::takeGraphResets()).
    std::vector<std::uint64_t> takeGraphResets();
    /// Queues @p writes for the storage buffers of script graph @p graph
    /// (PostChain::writeGraphBuffers()). Nothing when no graph runs here.
    void writeGraphBuffers(std::uint64_t graph, std::vector<GraphBufferWrite> writes, std::uint64_t serial = 0);
    /// The batches of writes that wait for script graph @p graph
    /// (PostChain::graphWritesWaiting()).
    std::vector<PostChain::GraphWriteBatch> graphWritesWaiting(std::uint64_t graph) const;
    /// Drops a batch of writes that waits (PostChain::dropGraphWrites()).
    bool dropGraphWrites(std::uint64_t graph, std::uint64_t serial);
    /// What script graph @p graph did since the last call
    /// (PostChain::takeGraphFrame()).
    std::optional<PostChain::GraphFrame> takeGraphFrame(std::uint64_t graph);
    /// The newest readback of each buffer of script graph @p graph
    /// (PostChain::graphReadbacks()).
    std::map<QString, QByteArray> graphReadbacks(std::uint64_t graph);
    /// The script graphs that stopped or started again for the memory limit
    /// since the last call (PostChain::takeGraphMemoryChanges()).
    std::vector<PostChain::GraphMemoryChange> takeGraphMemoryChanges();
    /// The script graphs that the GPU time policy suspended or ended since
    /// the last call, in order (GraphTimePolicy, GpuDevice::graphTimeLimits()).
    /// A suspended graph keeps its state and shows its input until
    /// resumeGraph(). An ended graph lost its state here, and does not run
    /// again: its owner ends it (endGraph()).
    std::vector<GraphTimePolicy::Change> takeGraphTimeChanges();
    /// Starts script graph @p graph again after a suspension for GPU time.
    void resumeGraph(std::uint64_t graph);
    /// Whether the GPU time policy stops script graph @p graph here.
    bool graphStopped(std::uint64_t graph) const
    {
        return m_graphTime.stopped(graph);
    }
    /// After a frame failed with a lost device: the script graphs that ran in
    /// the frames in flight then, which possibly hung the GPU, in order of
    /// ID. Given one time; nothing before a lost device.
    std::vector<std::uint64_t> takeDeviceLostGraphs();
    /// The host keeps scheduling frames while this is true: an always-on
    /// shader animates, the scrollback count eases, the overview or a tab
    /// transition shows, or a pane effect moves. An overlay's fade is the
    /// host's own animation: it schedules those frames itself.
    bool animating() const;
    /// Another tab's panes, for the overview or the tab a switch leaves.
    struct OverviewTab
    {
        int index = 0;
        std::vector<Pane> panes; ///< laid out in the window, like the current tab's
        /// Solid rectangles drawn over the panes, as render() takes them for
        /// the current tab (split dividers, focus dimming).
        std::vector<std::pair<QRect, std::uint32_t>> overlays;
        /// The index in @c panes of the tab's active pane, or -1 for the first.
        /// Used for window shaders when no pane has keyboard focus or the highlight.
        int focusedPane = -1;
    };
    /// The pane overview for terminal_panes.glsl, eased by the host. The
    /// overview chain runs while it is open and until it has closed.
    struct Overview
    {
        bool open = false;
        float amount = 0; ///< 0 the flat window, 1 open
        float position = 0; ///< the highlight, as a fractional pane index
        std::optional<std::chrono::steady_clock::time_point> changedAt; ///< opened or closed
        std::optional<std::chrono::steady_clock::time_point> movedAt; ///< the highlight moved
        int currentTab = 0; ///< the index of the tab render() draws
        /// Other tabs, each drawn in turn into the shared tab image and shrunk
        /// into a tile of the atlas; the highlighted pane's tab keeps the full
        /// image.
        std::vector<OverviewTab> otherTabs;
        /// Where each tab lays out its panes, in px (terminal_panes.glsl's
        /// paneArea()). Empty for the whole window.
        QRect paneArea;
        /// Where the overview can draw its cards, in px: the window less the
        /// tab bar, the docks that stay over the overview and the strip of
        /// the bottom badges (overviewArea()). Empty for the whole window.
        QRect cardArea;
        float changeSeed = 0; ///< the seed in [0, 1) of the open or close
        float moveSeed = 0; ///< the seed in [0, 1) of the highlight's move
    };
    void setOverview(Overview overview);
    /// Areas that scripts dock at the window's edges, drawn like panes in
    /// the last pass: after every shader chain and before the chrome. No
    /// shader chain (layer, pane, window, overview, tab transition or pane
    /// effects) takes them. They are for the next render() or
    /// renderToImage() only, which forgets them: the snapshots must stay
    /// valid until it returns, and a frame without its own setDocks() draws
    /// no docks. A window dock has no docks of its own: its Pane::docks are
    /// not drawn. A dock with Pane::opacity below 1 fades as one layer.
    void setDocks(std::vector<Pane> docks)
    {
        m_docks = std::move(docks);
    }
    /// Open, or still closing.
    bool overviewShowing() const;
    /// A tab switch: the tab being left is drawn at full resolution into
    /// uTabImage while the tab transition chain runs over the new tab.
    struct TabTransition
    {
        bool active = false;
        float progress = 1; ///< 0 the tab being left, 1 the new tab
        float direction = 1; ///< 1 toward a tab on the right, -1 toward one on the left
        std::optional<std::chrono::steady_clock::time_point> startedAt;
        OverviewTab from;
        float seed = 0; ///< the seed in [0, 1) of the switch
    };
    void setTabTransition(TabTransition transition);
    bool transitionShowing() const
    {
        return m_transition.active && !overviewShowing();
    }
    /// Panes opening and closing: the pane effects chain runs while @c active.
    /// A closed pane's last frame is drawn into uTabImage at its old place.
    struct PaneEffects
    {
        bool active = false;
        bool moving = false; ///< something animates; a static mark needs no new frames
        std::optional<Pane> closing;
        float closingProgress = 1; ///< 0 just closed, 1 gone
        float closingSeed = 0; ///< the seed in [0, 1) of the close
    };
    void setPaneEffects(PaneEffects effects);
    bool paneEffectsShowing() const
    {
        return m_effects.active && !overviewShowing() && !transitionShowing();
    }
    /// Synthetic combined rows for developer previews. Unset sums only the rendered panes.
    void setScrollbackLinesOverride(std::optional<std::uint64_t> lines)
    {
        m_scrollbackLinesOverride = lines;
    }
    /// The pointer, in framebuffer pixels, for shaders' iMouse.
    void setMousePosition(const QPointF& px)
    {
        m_mouse = px;
    }

    /// What render() did with the frame.
    enum class FrameResult {
        Presented,
        /// The swapchain was out of date and nothing was presented. The
        /// swapchain is made again on the next frame, which the host must
        /// schedule: output that arrives later may never ask for it.
        Retry,
        /// Nothing was presented and the next frame would fail the same way
        /// (no swapchain, a lost device, a GPU error). Nothing in Afterglow
        /// recovers a lost device, so the host must not retry in a loop. The
        /// failure is logged once until a frame presents again.
        Failed,
    };
    /// Renders one frame. @p overlays are solid rectangles (split dividers,
    /// focus dimming) drawn over the panes' cells; with shader chains they
    /// go into the grid target, so the pane and window chains process them.
    /// @p overlayTexture, if given, is a premultiplied full-window texture
    /// (the chrome) drawn over everything, after the chains; @p overlaySerial
    /// changes whenever that texture object is replaced.
    FrameResult render(const std::vector<Pane>& panes, const std::vector<std::pair<QRect, std::uint32_t>>& overlays,
                       std::uint32_t clearColor, QRhiTexture* overlayTexture = nullptr,
                       std::uint64_t overlaySerial = 0);

    /// Shader time (iTime) for the following frames instead of the wall
    /// clock, for reproducible renders; unset returns to the clock. Event
    /// ages (signals, the overview, tab switches) still come from their
    /// steady_clock stamps.
    void setClockOverride(std::optional<double> seconds)
    {
        m_clockOverride = seconds;
    }
    /// iDate (year, month, day, seconds since midnight) instead of the
    /// wall clock's date, for reproducible renders; unset returns to it.
    void setDateOverride(std::optional<std::array<float, 4>> date)
    {
        m_dateOverride = date;
    }
    /// The seed of each event that the renderer itself sees (a cursor move,
    /// a focus change) instead of a random value, for reproducible renders;
    /// unset returns to random seeds. The host gives the seeds of the other
    /// events.
    void setSeedOverride(std::optional<float> seed)
    {
        m_seedOverride = seed;
    }
    /// Where the content shown at @p windowPixel (device pixels) comes from,
    /// through the pointer maps (pPointerMap) of the window chain, last pack
    /// first, as the frames drew them: on the window's canvas, with the
    /// window region's parameter values. A frame evaluates a map that is
    /// new to it and reads it back without a wait, so a map takes effect a
    /// few frames after its pack, canvas size or values change. Until the
    /// first frame, the point comes back. Touches no GPU state: call it at
    /// any time.
    QPointF windowContentPoint(const QPointF& windowPixel);
    /// The same through the pane chain of the pane that frames drew with
    /// FrameBuilder::PaneParams::id @p pane, at the rectangle and with the
    /// values they drew it with. A pane that no frame drew gives the point back.
    QPointF paneContentPoint(const QPointF& windowPixel, std::uint32_t pane);
    /// Some pack of the pane or window chain has a pointer map.
    bool hasPointerMaps() const;
    /// Some pack of the overview chain defines pOverviewCard: it says which
    /// card it draws at a window pixel, so the mouse finds the cards of any
    /// layout. False when none does.
    bool hasOverviewCardMap() const;
    /// Some pack of the overview chain animates continuously (reads time/frame).
    bool overviewAnimated() const;
    /// An overview card pick is queued or being read back.
    bool overviewCardPickPending() const;
    /// A card that the overview pack draws, found at a window pixel.
    struct OverviewCardPick
    {
        std::uint64_t serial = 0; ///< matches the token returned by requestOverviewCard()
        QPointF point; ///< the window pixel (device pixels) that was asked for
        int card = -1; ///< the card there, or -1 for none
    };
    /// Asks the overview pack for the card at @p windowPixel (device pixels):
    /// one pixel, drawn by the next frame and read back without a wait. One
    /// pick runs at a time; a request made meanwhile waits for it. Returns the
    /// request's serial so the caller can distinguish fresh picks from stale
    /// ones at the same pixel.
    std::uint64_t requestOverviewCard(const QPointF& windowPixel);
    /// The pick that arrived, once. Its serial tells whether it is still the
    /// request the host is waiting for.
    std::optional<OverviewCardPick> takeOverviewCard();
    /// Changes when the maps that windowContentPoint() and
    /// paneContentPoint() use change, so what is under the pointer can be
    /// looked for again.
    std::uint64_t pointerMapSerial() const;
    /// Changes each time the texture that the fading window docks are drawn
    /// into is made (Pane::opacity). For the tests: a texture that stays
    /// over an overview cycle shows no change.
    std::uint64_t dockFadeGeneration() const
    {
        return m_dockFadeGeneration;
    }
    using CaptureDone = std::function<void(QImage)>;
    /// Reads back the next frame that render() presents, as the window shows
    /// it: shader packs and chrome included. @p done gets the image in device
    /// pixels (see readbackImage()), or a null image when that frame fails.
    /// It runs inside render(), after the frame ends, and must not call
    /// render(). A frame that must be drawn again (FrameResult::Retry) and a
    /// render() with no swapchain keep the capture for a later frame. The
    /// capture is dropped with no call by cancelCapture(), when render()
    /// throws and when the renderer is destroyed. Returns its ticket.
    std::uint64_t captureNextFrame(CaptureDone done);
    /// Forgets a capture that has not run: its frame reads nothing back.
    void cancelCapture(std::uint64_t ticket);
    /// The image of @p readback in device pixels, which takes its bytes.
    /// 8-bit RGBA and BGRA keep them, premultiplied. 10-bit and float formats
    /// become 8-bit ARGB, read as SDR values: no swapchain here is HDR.
    /// @p yUp flips the rows of a framebuffer with its origin at the bottom.
    /// @p opaque sets alpha to 1, as a surface without alpha shows the
    /// colours (premultiplied, so as they are). Another format gives a null
    /// image.
    static QImage readbackImage(QRhiReadbackResult& readback, bool yUp, bool opaque);

    /// What the last frame built and sent to the GPU: the rows of panes
    /// that it copied from their last build and the rows that it made, and
    /// of its grid instances, how many it uploaded.
    struct FrameStats
    {
        std::size_t rowsKept = 0;
        std::size_t rowsBuilt = 0;
        std::size_t instances = 0;
        std::size_t instancesUploaded = 0;
    };
    const FrameStats& lastFrameStats() const noexcept
    {
        return m_stats;
    }

    /// Renders the panes into an image instead of the window, through the
    /// same passes and post-processing. For tests and visual checks.
    QImage renderToImage(const QSize& size, const std::vector<Pane>& panes,
                         const std::vector<std::pair<QRect, std::uint32_t>>& overlays, std::uint32_t clearColor);

private:
    struct Capture
    {
        std::uint64_t ticket = 0;
        CaptureDone done;
    };
    std::vector<Capture> m_captures;
    std::uint64_t m_lastCapture = 0;
    bool m_readbackFailureLogged = false;
    bool m_gpuTimingEnabled = false;
    bool m_frameFailureLogged = false;
    double m_completedGpuSeconds = 0;
    /// The script graphs that ran in the frame of each frame slot that the
    /// GPU has not completed, and when it was recorded: the GPU time of the
    /// slot's next beginFrame is theirs.
    struct GraphFrame
    {
        bool recorded = false;
        double at = 0;
        std::vector<std::uint64_t> graphs;
    };
    std::array<GraphFrame, 3> m_graphFrames;
    std::array<GraphFrame, 3> m_offscreenGraphFrames; ///< of renderToImage(), which has slots of its own
    GraphTimePolicy m_graphTime;
    std::vector<GraphTimePolicy::Change> m_graphTimeChanges;
    std::vector<std::uint64_t> m_deviceLostGraphs;
    bool m_deviceLost = false;
    /// At the begin of a frame in @p slot of @p frames: counts the frame
    /// that the slot held before, with @p gpuSeconds, its GPU time.
    void beginGraphFrame(std::array<GraphFrame, 3>& frames, int slot, double gpuSeconds);
    /// Counts a completed frame for the GPU time policy, and applies what it
    /// decides.
    void countGraphFrame(const GraphFrame& frame, double gpuSeconds);
    /// The script graphs that the frame records ran, stamped now.
    GraphFrame takeGraphFrame();
    std::uint64_t m_submittedFrames = 0;

    struct PipelineSet
    {
        std::unique_ptr<QRhiGraphicsPipeline> grid;
        std::unique_ptr<QRhiGraphicsPipeline> fill; ///< grid without blending, for pane backgrounds
        std::unique_ptr<QRhiGraphicsPipeline> image;
        std::unique_ptr<QRhiGraphicsPipeline> subpixel;
        /// image, but a mix by the blend constant's alpha: the docks that fade
        std::unique_ptr<QRhiGraphicsPipeline> crossfade;
    };
    /// Where a frame goes: the swapchain or an offscreen texture.
    struct Target
    {
        QSize size;
        std::function<QRhiCommandBuffer*()> begin;
        std::function<QRhiRenderTarget*()> renderTarget; ///< valid after begin
        QRhiRenderPassDescriptor* renderPass = nullptr;
        PipelineSet* pipelines = nullptr;
        /// Recorded at the end of the last pass (an image readback).
        std::function<QRhiResourceUpdateBatch*()> finalUpdates;
        std::function<void()> end;
    };
    void renderTo(const Target& target, const std::vector<Pane>& panes, const std::vector<Pane>& docks,
                  const std::vector<std::pair<QRect, std::uint32_t>>& overlays, std::uint32_t clearColor,
                  QRhiTexture* overlayTexture, std::uint64_t overlaySerial);
    void initResources(FontResources& res);
    void ensureBindings(FontResources& res);
    enum class GridBlend {
        None,
        Premultiplied,
        Subpixel
    };
    QRhiShaderResourceBindings* gridLayout();
    QRhiShaderResourceBindings* imageLayout();
    std::unique_ptr<QRhiGraphicsPipeline> makeGridPipeline(QRhiRenderPassDescriptor* pass, GridBlend blend);
    /// With @p crossfade, a premultiplied texel that the instance's alpha
    /// scaled replaces that part of what is under it: the blend constant's
    /// alpha, which must be the instance's.
    std::unique_ptr<QRhiGraphicsPipeline> makeImagePipeline(QRhiRenderPassDescriptor* pass, bool crossfade = false);

    struct ImageDraw
    {
        /// Kitty z: below INT32_MIN/2 under non-default cell backgrounds,
        /// below 0 under the text, else over it.
        enum class Layer {
            UnderCells,
            BelowText,
            AboveText
        };
        std::uint32_t instance;
        AfterglowVt::FramePtr frame;
        Layer layer;
    };
    struct DrawRange
    {
        std::uint32_t first;
        std::uint32_t textStart;
        std::uint32_t cursorStart;
        std::uint32_t cursorOtherStart;
        std::uint32_t end;
        bool cursorBelowText;
        QRect scissor; ///< the whole pane: its default background fills it
        /// The pane less its docks: everything else it draws (cell
        /// backgrounds, text, cursors, images) stays in it. In a layer
        /// target nothing of a dock covers the pane's text there.
        QRect content;
        std::vector<ImageDraw> images;
        std::uint32_t overlayFirst = 0, overlayEnd = 0; ///< another tab's overlays
        /// The pane's docks, drawn after it, then a popup's border and grid.
        std::vector<DrawRange> docks = {};
        /// A popup over the pane, with its border: in a layer target the
        /// pane's text and cursors keep out of it.
        QRect popup = {};
        /// How many of @c docks, the last ones, are the popup's border and grid.
        std::size_t popupDocks = 0;
        /// The popup runs: its cursor is the one the pane's keyboard moves.
        bool popupRuns = false;
        /// A transparent instance over the pane, which clears @c popup in the
        /// text and cursor layers before the popup draws there. Only in a
        /// layered frame: drawRange does not read it.
        std::optional<std::uint32_t> popupClear = {};
        /// The black layer over the pane around a popup (an instance).
        std::optional<std::uint32_t> dim = {};
    };
    /// A popup's border as cells, kept by the popup's snapshot identity.
    struct PopupFrame
    {
        int cols = 0;
        int rows = 0;
        std::string title;
        bool roundedCorners = true;
        AfterglowVt::BidiMode bidi{};
        std::uint32_t borderColor = 0;
        std::uint32_t titleColor = 0;
        std::uint32_t background = 0;
        std::uint64_t seenFrame = 0;
        std::unique_ptr<PaneSnapshot> snapshot;
    };
    /// The border of @p popup as a grid of @p cols by @p rows cells, the
    /// border's own cells included.
    const PaneSnapshot& popupFrame(const Pane::Overlay& popup, int cols, int rows);
    std::unordered_map<std::uint64_t, PopupFrame> m_popupFrames;
    QRhiShaderResourceBindings* imageBindings(QRhiTexture* texture, std::uint64_t serial);
    /// The target of the docks that fade, made for @p size.
    QRhiTextureRenderTarget* dockFadeTarget(const QSize& size);
    void releaseDockFade();
    /// Frees the PostChain when it holds no chain and no graph.
    void releaseUnusedPost();

    GpuDevice& m_device;
    QWindow* m_window;
    // Layout-only SRBs whose VkDescriptorSetLayouts outlive every PipelineSet.
    std::unique_ptr<QRhiShaderResourceBindings> m_gridLayout;
    std::unique_ptr<QRhiShaderResourceBindings> m_imageLayout;
    std::unique_ptr<QRhiSwapChain> m_swapChain;
    std::unique_ptr<QRhiRenderPassDescriptor> m_renderPass;
    PipelineSet m_swapPipelines;
    PipelineSet m_offscreenPipelines;
    std::unique_ptr<QRhiTexture> m_offscreenTexture;
    std::unique_ptr<QRhiTextureRenderTarget> m_offscreenTarget;
    std::unique_ptr<QRhiRenderPassDescriptor> m_offscreenPass;
    /// The window docks that fade (Pane::opacity), drawn whole into a
    /// transparent texture that the window pass blends. Kept while a dock
    /// shows less than whole, also while none shows: an overview that opens,
    /// stays open and closes makes it once.
    PipelineSet m_dockFadePipelines;
    std::unique_ptr<QRhiTexture> m_dockFadeTexture;
    std::unique_ptr<QRhiTextureRenderTarget> m_dockFadeTarget;
    std::unique_ptr<QRhiRenderPassDescriptor> m_dockFadePass;
    std::uint64_t m_dockFadeGeneration = 0; ///< a new one for each texture: its image binding
    qreal m_devicePixelRatio = 1.0;
    std::optional<double> m_clockOverride;
    std::optional<float> m_seedOverride; ///< setSeedOverride()
    /// A new event seed: PhosphorShaders::drawLegSeed(), or the override.
    float drawEventSeed() const;
    std::optional<std::array<float, 4>> m_dateOverride;
    std::optional<std::uint64_t> m_scrollbackLinesOverride;
    double m_easedScrollbackLines = 0;
    bool m_scrollbackInitialized = false;
    bool m_scrollbackSettling = false;
    Overview m_overview;
    std::vector<Pane> m_docks; ///< for the next frame only (setDocks)
    TabTransition m_transition;
    PaneEffects m_effects;
    PipelineSet m_postPipelines;
    std::optional<std::uint64_t> m_postPipelinePass; ///< PostChain::renderPassGeneration() they were made for
    std::unique_ptr<class PostChain> m_post;
    std::unique_ptr<class PointerMaps> m_pointerMaps;
    bool m_postWasActive = false;
    std::uint64_t m_lastPostFrame = 0; ///< m_frameCounter of the last frame with post-processing
    QPointF m_mouse;
    QElapsedTimer m_clock;
    double m_lastFrameTime = 0;
    int m_shaderFrame = 0;
    /// A pane's cursor and focus history for shaders. Cursor rectangles are
    /// in content pixels, before the scroll shift. Times are shader seconds;
    /// -1e6 means never, so a pane that first appears reads no recent change.
    struct CursorTrack
    {
        QRectF cursor;
        QRectF previous;
        QColor color;
        QColor previousColor;
        int style = 0;
        int previousStyle = 0;
        double changeTime = -1e6;
        float changeSeed = 0; ///< the seed of the last move
        bool focused = false;
        double focusTime = -1e6;
        float focusSeed = 0; ///< the seed of the last focus change
        std::uint64_t seenFrame = 0;
    };
    std::unordered_map<std::uint64_t, CursorTrack> m_cursorTracks; ///< by PaneSnapshot::identity
    std::vector<TerminalPaneCard> m_paneCards; ///< the cards of the last frame with shaders, kept for its allocation
    std::vector<std::unique_ptr<QRhiShaderResourceBindings>> m_pageBindings;
    std::unique_ptr<QRhiBuffer> m_uniforms;
    std::unique_ptr<QRhiBuffer> m_instances;
    struct ImageBinding
    {
        std::unique_ptr<QRhiShaderResourceBindings> srb;
        std::uint64_t lastUsed = 0;
    };
    std::unordered_map<std::uint64_t, ImageBinding> m_imageBindings; // by texture serial
    std::uint64_t m_frameCounter = 0;
    /// Textures for this frame's images, by frame.
    std::unordered_map<const AfterglowVt::ImageFrame*, std::pair<QRhiTexture*, std::uint64_t>> m_pendingImages;
    std::uint64_t m_boundTextureGeneration = 0;
    std::uint64_t m_fontEpoch = 0;
    float m_fontPoints = 0;
    bool m_hasSwapChain = false;
    bool m_translucent = false;

    FrameBuilder m_builder;
    std::vector<Instance> m_frame;
    /// The last m_frame, which the instance buffer holds when
    /// m_lastFrameHeld.
    std::vector<Instance> m_lastFrame;
    FrameStats m_stats;
    bool m_frameUploaded = false; ///< the instance buffer holds m_frame
    bool m_lastFrameHeld = false; ///< the instance buffer holds m_lastFrame
    /// The panes of m_frame drawn at the same place in m_lastFrame: where
    /// each starts, how many of its leading instances are the same as there,
    /// and how many it has.
    struct SameRange
    {
        std::uint32_t first = 0;
        std::uint32_t same = 0;
        std::uint32_t count = 0;
    };
    std::vector<SameRange> m_sameRanges;
    std::vector<DrawRange> m_ranges;
    std::vector<DrawRange> m_dockRanges;
    /// Of each window dock this frame: its opacity, and the instance of its
    /// quad in the dock fade texture when it fades. Kept to reuse their memory.
    std::vector<float> m_dockOpacity;
    std::vector<std::optional<std::uint32_t>> m_dockFadeQuads;

    /// Each pane's built instances, reused while nothing that shapes them changed.
    struct PaneCache
    {
        std::uint64_t snapshotVersion = 0;
        std::uint64_t fontEpoch = 0;
        std::uint64_t glyphEpoch = 0;
        std::uint64_t fontIdentity = 0; ///< FontSet::identity(): a new set can reuse an address
        QRect rect;
        QPoint origin;
        bool focused = false;
        bool blinkOn = false;
        int cursorBlinkOverride = -1;
        bool textBlinkOn = true;
        std::optional<QPointF> cursorPosition;
        float scrollShift = 0;
        std::uint8_t backgroundAlpha = 0;
        bool allowSubpixel = true;
        std::uint32_t hoveredLink = 0;
        int hoverRow = -1;
        int hoverColStart = 0;
        int hoverColEnd = -1;
        std::vector<Instance> instances;
        FrameBuilder::Ranges ranges;
        FrameBuilder::RowCache rows;
        std::uint64_t seenFrame = 0;
        /// The frame (m_frameCounter) that last drew the pane, and where its
        /// instances started in that frame's m_frame.
        std::uint64_t drawnFrame = 0;
        std::uint32_t drawnAt = 0;
    };
    std::unordered_map<std::uint64_t, PaneCache> m_paneCache; ///< by PaneSnapshot::identity
    std::unordered_map<std::uint64_t, PaneCache>
        m_hostPaneCache; ///< a pane drawn a second time in a frame: under a fading popup
    std::vector<Instance> m_scratch;
};

} // namespace AfterglowRender
