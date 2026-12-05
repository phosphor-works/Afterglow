// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/FontSet.h>
#include <AfterglowRender/GlyphCache.h>
#include <AfterglowRender/GraphMemory.h>
#include <AfterglowRender/GraphProgram.h>
#include <AfterglowRender/GraphTimePolicy.h>
#include <AfterglowRender/afterglowrender_export.h>

#include <AfterglowVt/Graphics.h>

#include <QObject>
#include <QVulkanInstance>

#include <array>
#include <chrono>
#include <span>
#include <map>
#include <memory>
#include <unordered_map>

class QRhi;
class QRhiResourceUpdateBatch;
class QRhiTexture;
class QRhiSampler;
class QWindow;

namespace AfterglowRender {

/// Fonts, glyph cache and atlas textures for one device pixel ratio.
struct FontResources
{
    FontResources();
    ~FontResources();

    std::unique_ptr<FontSet> fonts;
    GlyphCache glyphs;
    std::vector<std::unique_ptr<QRhiTexture>> grayTextures, colorTextures;
    /// Changes whenever a texture object is replaced; bindings must be rebuilt.
    /// Unique across all FontResources, so a reused address never aliases.
    std::uint64_t textureGeneration = 0;
    /// When a window last asked for these resources.
    std::chrono::steady_clock::time_point lastUsed;
};

/// The single GPU context of the application: one Vulkan instance, one QRhi
/// device, and the font and glyph resources every window and pane shares.
/// Construct after QGuiApplication, destroy after every window.
class AFTERGLOWRENDER_EXPORT GpuDevice : public QObject
{
    Q_OBJECT

public:
    explicit GpuDevice(const FontSpec& fontSpec, QObject* parent = nullptr);
    ~GpuDevice() override;

    /// Whether the machine has Vulkan: an instance of the API version this
    /// device asks for can be made, and it lists a physical device. The
    /// device's own API version is not checked. A caller that could not make
    /// a device uses it to tell a machine without Vulkan (a test skips) from
    /// a device that failed (a test fails). Call it after QGuiApplication:
    /// QVulkanInstance needs the platform plugin.
    static bool vulkanAvailable();

    QVulkanInstance* vulkanInstance() noexcept
    {
        return &m_vulkan;
    }
    /// The shared device, created on first use. @p window picks a queue that
    /// can present to it.
    QRhi* rhi(QWindow* window);
    QRhi* rhi() const noexcept
    {
        return m_rhi.get();
    }
    QRhiSampler* atlasSampler() const noexcept
    {
        return m_sampler.get();
    }
    /// Starts to wake the memory of a discrete GPU for a frame that is on
    /// its way. A frame writes its vertices to video memory (QRhi's dynamic
    /// buffers), and after some idle time the first write of the CPU there
    /// waits until that memory is awake, about 0.3 ms on a Radeon RX 9070.
    /// This one write goes as soon as a frame is asked for, so that the
    /// wake overlaps the frame's preparation. It is a write only: a read
    /// would wait for the wake. Nothing when the device has no such memory.
    void wakeMemory() noexcept
    {
        if (m_wakeWord)
            *m_wakeWord = ++m_wakeCount;
    }
    /// Whether wakeMemory() writes: a discrete GPU with host-visible video memory.
    bool wakesMemory() const noexcept
    {
        return m_wakeWord != nullptr;
    }

    /// The resources for @p devicePixelRatio at @p sizePoints, the size of
    /// fontSpec() when 0, made on first use: a window with a font size of
    /// its own asks for its size. A set no window has asked for in
    /// FontResourcesUnusedFor is freed by pruneUnused(); a window compares
    /// FontSet::identity(), not the address, to see that it changed.
    FontResources& fontResources(double devicePixelRatio, float sizePoints = 0);
    static constexpr std::chrono::seconds FontResourcesUnusedFor{30};
    /// Creates or grows the atlas textures and records pending glyph uploads.
    void prepareAtlases(FontResources& res, QRhiResourceUpdateBatch* updates);

    /// Texture for an image frame, uploaded on first use and shared by every
    /// window. @p serial receives an id that changes if the texture is replaced.
    /// Null when the frame is larger than the GPU allows, the texture cannot
    /// be made, or the frame has no whole RGBA data (an indexed frame that the
    /// snapshot did not colour): the image is not drawn.
    QRhiTexture* imageTexture(const AfterglowVt::FramePtr& frame, QRhiResourceUpdateBatch* updates,
                              std::uint64_t& serial);
    QRhiSampler* imageSampler() const noexcept
    {
        return m_imageSampler.get();
    }
    /// Releases textures of frames nobody references any more, and font
    /// resources no window uses. Call once per frame.
    void pruneUnused();

    const FontSpec& fontSpec() const noexcept
    {
        return m_fontSpec;
    }
    /// Bumped on every font change; face indices from before are invalid.
    std::uint64_t fontEpoch() const noexcept
    {
        return m_fontEpoch;
    }
    /// Rebuilds the fonts when @p spec differs in more than the gamma, which is
    /// only a shader input: then windows just render again. Emits
    /// fontsChanged() only for a change.
    void setFontSpec(const FontSpec& spec);
    void adjustFontSize(float deltaPoints);

    /// The GPU memory of the render graphs of every window: their targets,
    /// and their storage buffers with the staging copies of Qt
    /// (GraphProgram::memory()). One limit for the process.
    GraphMemory& graphMemory() noexcept
    {
        return m_graphMemory;
    }
    /// The storage buffers that one graph pass may read on this device: its
    /// count for each stage, less the pane cards, at most 4
    /// (GraphLimits::StoragePerPass). 0 before the device exists.
    int graphStoragePerPass() const noexcept
    {
        return m_graphCaps.storagePerPass;
    }
    /// What graphs can have on this device: the storage count above, and the
    /// compute limits (QRhi::resourceLimit()). compute is false before the
    /// device exists, on a device without compute, and while
    /// setGraphCompute() turns it off.
    GraphCaps graphCaps() const noexcept
    {
        GraphCaps caps = m_graphCaps;
        caps.compute = caps.compute && m_graphCompute;
        return caps;
    }
    /// Shaders.compute: false keeps every graph with a compute pass from
    /// running, for a GPU or a driver whose compute is slow or broken.
    void setGraphCompute(bool on) noexcept
    {
        m_graphCompute = on;
    }
    /// The GPU time that the script graphs of each window may take
    /// (Scripts.graphGpuBudget and Scripts.graphGpuFrameLimit).
    const GraphTimeLimits& graphTimeLimits() const noexcept
    {
        return m_graphTimeLimits;
    }
    void setGraphTimeLimits(const GraphTimeLimits& limits) noexcept
    {
        m_graphTimeLimits = limits;
    }

    /// Mono, low-to-high logarithmic spectrum (50 Hz–10 kHz), 64 bars.
    static constexpr int AudioBars = 64;
    void setAudioSpectrum(std::span<const float> spectrum);
    void prepareAudio(QRhiResourceUpdateBatch* updates);
    QRhiTexture* audioTexture() const noexcept
    {
        return m_audioTexture.get();
    }
    const std::array<float, 4>& audioLevels() const noexcept
    {
        return m_audioLevels;
    }
    int audioSpectrumSize() const noexcept
    {
        return m_audioSize;
    }

Q_SIGNALS:
    void audioChanged();
    void fontsChanged();

private:
    void createWakeMemory();
    void readGraphLimits();
    void releaseWakeMemory();

    GraphMemory m_graphMemory;
    /// The limits of the device: none until it exists.
    GraphCaps m_graphCaps{.storagePerPass = 0, .compute = false};
    bool m_graphCompute = true;
    GraphTimeLimits m_graphTimeLimits;
    VkDeviceMemory m_wakeMemory = VK_NULL_HANDLE;
    volatile std::uint32_t* m_wakeWord = nullptr;
    std::uint32_t m_wakeCount = 0;
    std::array<float, AudioBars> m_audioSpectrum{};
    std::array<float, 4> m_audioLevels{};
    int m_audioSize = 0;
    bool m_audioDirty = true;
    std::unique_ptr<QRhiTexture> m_audioTexture;
    FontSpec m_fontSpec;
    QVulkanInstance m_vulkan;
    std::unique_ptr<QRhi> m_rhi;
    std::unique_ptr<QRhiSampler> m_sampler;
    std::unique_ptr<QRhiSampler> m_imageSampler;

    struct ImageTexture
    {
        std::weak_ptr<const AfterglowVt::ImageFrame> frame;
        std::unique_ptr<QRhiTexture> texture;
        std::uint64_t serial = 0;
    };
    std::unordered_map<const AfterglowVt::ImageFrame*, ImageTexture> m_imageTextures;
    bool m_imageLimitWarned = false;
    bool m_imageFormatWarned = false;
    // Keyed by dpr * 100 and points * 100.
    std::map<std::pair<int, int>, std::unique_ptr<FontResources>> m_fonts;
    std::uint64_t m_textureSerial = 0;
    std::uint64_t m_fontEpoch = 1;
};

} // namespace AfterglowRender
