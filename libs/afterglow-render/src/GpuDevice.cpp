// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/GpuDevice.h>

#include <AfterglowRender/GraphProgram.h>

#include <QLoggingCategory>
#include <QVulkanFunctions>
#include <QVersionNumber>
#include <QWindow>
#include <rhi/qrhi.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <utility>

Q_LOGGING_CATEGORY(lcGpu, "afterglow.gpu", QtInfoMsg)

namespace AfterglowRender {

namespace {
const QVersionNumber VulkanApi(1, 2);
}

FontResources::FontResources() = default;
FontResources::~FontResources() = default;

bool GpuDevice::vulkanAvailable()
{
    QVulkanInstance instance;
    instance.setApiVersion(VulkanApi);
    if (!instance.create())
        return false;
    std::uint32_t count = 0;
    instance.functions()->vkEnumeratePhysicalDevices(instance.vkInstance(), &count, nullptr);
    return count > 0;
}

GpuDevice::GpuDevice(const FontSpec& fontSpec, QObject* parent)
    : QObject(parent)
    , m_fontSpec(fontSpec)
{
    m_vulkan.setApiVersion(VulkanApi);
    // QRhi can select Wayland surface color spaces that require instance
    // extensions. QVulkanInstance filters out extensions the loader lacks.
    m_vulkan.setExtensions(QRhiVulkanInitParams::preferredInstanceExtensions());
    if (qEnvironmentVariableIntValue("AFTERGLOW_VULKAN_VALIDATION")) {
        m_vulkan.setLayers({"VK_LAYER_KHRONOS_validation"});
    }
    if (!m_vulkan.create()) {
        throw std::runtime_error("failed to create the Vulkan instance");
    }
}

GpuDevice::~GpuDevice()
{
    // Every resource goes before the QRhi that made it.
    m_fonts.clear();
    m_imageTextures.clear();
    m_audioTexture.reset();
    m_imageSampler.reset();
    m_sampler.reset();
    releaseWakeMemory();
    m_rhi.reset();
}

void GpuDevice::createWakeMemory()
{
    // An integrated GPU's memory is the system's: the CPU waits for nothing.
    const auto* handles = static_cast<const QRhiVulkanNativeHandles*>(m_rhi->nativeHandles());
    if (!handles || !handles->dev || !handles->physDev)
        return;
    QVulkanFunctions* functions = m_vulkan.functions();
    VkPhysicalDeviceProperties properties{};
    functions->vkGetPhysicalDeviceProperties(handles->physDev, &properties);
    if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
        return;
    VkPhysicalDeviceMemoryProperties memory{};
    functions->vkGetPhysicalDeviceMemoryProperties(handles->physDev, &memory);
    // The memory that QRhi's dynamic buffers take on such a device.
    constexpr VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
        | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    std::uint32_t type = memory.memoryTypeCount;
    for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if ((memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
            type = i;
            break;
        }
    }
    if (type == memory.memoryTypeCount)
        return;
    QVulkanDeviceFunctions* device = m_vulkan.deviceFunctions(handles->dev);
    // The smallest allocation that a driver hands out is a page.
    constexpr VkDeviceSize size = 4096;
    const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, size, type};
    if (device->vkAllocateMemory(handles->dev, &info, nullptr, &m_wakeMemory) != VK_SUCCESS) {
        m_wakeMemory = VK_NULL_HANDLE;
        return;
    }
    void* mapped = nullptr;
    if (device->vkMapMemory(handles->dev, m_wakeMemory, 0, size, 0, &mapped) != VK_SUCCESS) {
        device->vkFreeMemory(handles->dev, m_wakeMemory, nullptr);
        m_wakeMemory = VK_NULL_HANDLE;
        return;
    }
    m_wakeWord = static_cast<volatile std::uint32_t*>(mapped);
}

void GpuDevice::readGraphLimits()
{
    m_graphCaps.compute = m_rhi->isFeatureSupported(QRhi::Compute);
    if (m_graphCaps.compute) {
        const auto limit = [this](QRhi::ResourceLimit which, std::uint32_t most) {
            return std::uint32_t(std::clamp<int>(m_rhi->resourceLimit(which), 0, int(most)));
        };
        m_graphCaps.localSize = limit(QRhi::MaxThreadsPerThreadGroup, GraphLimits::LocalSize);
        m_graphCaps.localSizeAxes = {limit(QRhi::MaxThreadGroupX, GraphLimits::LocalSize),
                                     limit(QRhi::MaxThreadGroupY, GraphLimits::LocalSize),
                                     limit(QRhi::MaxThreadGroupZ, GraphLimits::LocalSize)};
        m_graphCaps.groups = limit(QRhi::MaxThreadGroupsPerDimension, GraphLimits::Groups);
    }
    // QRhi gives no count of storage buffers for each stage: Vulkan's is at
    // least 4, and every pass of a graph binds the pane cards beside its own.
    const auto* handles = static_cast<const QRhiVulkanNativeHandles*>(m_rhi->nativeHandles());
    if (!handles || !handles->physDev)
        return;
    VkPhysicalDeviceProperties properties{};
    m_vulkan.functions()->vkGetPhysicalDeviceProperties(handles->physDev, &properties);
    const std::uint32_t perStage = properties.limits.maxPerStageDescriptorStorageBuffers;
    m_graphCaps.storagePerPass =
        perStage > 0 ? int(std::min<std::uint32_t>(perStage - 1, GraphLimits::StoragePerPass)) : 0;
}

void GpuDevice::releaseWakeMemory()
{
    if (!m_wakeMemory)
        return;
    const auto* handles = static_cast<const QRhiVulkanNativeHandles*>(m_rhi->nativeHandles());
    QVulkanDeviceFunctions* device = m_vulkan.deviceFunctions(handles->dev);
    device->vkUnmapMemory(handles->dev, m_wakeMemory);
    device->vkFreeMemory(handles->dev, m_wakeMemory, nullptr);
    m_wakeMemory = VK_NULL_HANDLE;
    m_wakeWord = nullptr;
}

void GpuDevice::setAudioSpectrum(std::span<const float> spectrum)
{
    std::array<float, AudioBars> next{};
    const int size = spectrum.size() == AudioBars ? AudioBars : 0;
    for (int i = 0; i < size; ++i) {
        next[i] = std::isfinite(spectrum[i]) ? std::clamp(spectrum[i], 0.0f, 1.0f) : 0.0f;
    }
    if (next == m_audioSpectrum && size == m_audioSize) {
        return;
    }
    m_audioSpectrum = next;
    m_audioSize = size;
    // RMS bands preserve narrow transients without a single-bin peak flicker.
    const auto rms = [&next](int begin, int end) {
        float energy = 0;
        for (int i = begin; i < end; ++i) {
            energy += next[i] * next[i];
        }
        return std::sqrt(energy / float(end - begin));
    };
    m_audioLevels = {rms(0, 20), rms(20, 48), rms(48, 64), rms(0, 64)};
    m_audioDirty = true;
    Q_EMIT audioChanged();
}

void GpuDevice::prepareAudio(QRhiResourceUpdateBatch* updates)
{
    if (!m_audioTexture) {
        m_audioTexture.reset(m_rhi->newTexture(QRhiTexture::R32F, QSize(AudioBars, 1)));
        if (!m_audioTexture->create()) {
            throw std::runtime_error("failed to create the audio spectrum texture");
        }
        m_audioDirty = true;
    }
    if (m_audioDirty) {
        const QByteArray bytes(reinterpret_cast<const char*>(m_audioSpectrum.data()), sizeof(m_audioSpectrum));
        updates->uploadTexture(m_audioTexture.get(),
                               QRhiTextureUploadDescription(
                                   {QRhiTextureUploadEntry(0, 0, QRhiTextureSubresourceUploadDescription(bytes))}));
        m_audioDirty = false;
    }
}

QRhi* GpuDevice::rhi(QWindow* window)
{
    if (m_rhi) {
        return m_rhi.get();
    }
    QRhiVulkanInitParams params;
    params.inst = &m_vulkan;
    params.window = window;
    m_rhi.reset(QRhi::create(QRhi::Vulkan, &params, QRhi::EnableTimestamps));
    if (!m_rhi) {
        throw std::runtime_error("failed to create the Vulkan device");
    }
    qCInfo(lcGpu) << "Vulkan device:" << m_rhi->driverInfo().deviceName;
    createWakeMemory();
    readGraphLimits();

    m_sampler.reset(m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                      QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!m_sampler->create())
        throw std::runtime_error("failed to create the atlas sampler");
    m_imageSampler.reset(m_rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                           QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!m_imageSampler->create())
        throw std::runtime_error("failed to create the image sampler");
    return m_rhi.get();
}

QRhiTexture* GpuDevice::imageTexture(const AfterglowVt::FramePtr& frame, QRhiResourceUpdateBatch* updates,
                                     std::uint64_t& serial)
{
    auto it = m_imageTextures.find(frame.get());
    // The address alone could belong to a freed frame: check it is the same one.
    if (it != m_imageTextures.end() && it->second.frame.lock() == frame) {
        serial = it->second.serial;
        return it->second.texture.get();
    }
    if (it != m_imageTextures.end()) {
        m_imageTextures.erase(it);
    }
    // Only whole RGBA frames reach the GPU: the snapshot colours indexed ones.
    if (frame->indexed() || frame->width == 0 || frame->height == 0
        || frame->rgba.size() != std::size_t(frame->width) * frame->height * 4) {
        if (!std::exchange(m_imageFormatWarned, true))
            qCWarning(lcGpu) << "An image frame of" << frame->width << "x" << frame->height
                             << "pixels has no whole RGBA data; it is not drawn";
        return nullptr;
    }
    const QSize size(int(frame->width), int(frame->height));
    const int limit = m_rhi->resourceLimit(QRhi::TextureSizeMax);
    std::unique_ptr<QRhiTexture> created;
    if (size.width() <= limit && size.height() <= limit) {
        created.reset(m_rhi->newTexture(QRhiTexture::RGBA8, size));
        if (!created->create())
            created.reset();
    }
    if (!created) {
        if (!std::exchange(m_imageLimitWarned, true))
            qCWarning(lcGpu) << "An image of" << size << "does not fit on the GPU (limit" << limit
                             << "pixels); it is not drawn";
        return nullptr;
    }
    QRhiTexture* tex = created.get();
    const QImage img(frame->rgba.data(), size.width(), size.height(), size.width() * 4, QImage::Format_RGBA8888);
    updates->uploadTexture(tex, img);
    ImageTexture entry{frame, std::move(created), ++m_textureSerial};
    serial = entry.serial;
    m_imageTextures.emplace(frame.get(), std::move(entry));
    return tex;
}

void GpuDevice::pruneUnused()
{
    // Font sets for a pixel ratio no window uses any more (a window moved to
    // another screen, a scale that changed).
    const auto now = std::chrono::steady_clock::now();
    for (auto it = m_fonts.begin(); it != m_fonts.end();) {
        if (now - it->second->lastUsed > FontResourcesUnusedFor) {
            it = m_fonts.erase(it);
        } else {
            ++it;
        }
    }
    // QRhi defers the native release until in-flight frames are done with it.
    for (auto it = m_imageTextures.begin(); it != m_imageTextures.end();) {
        if (it->second.frame.expired()) {
            it = m_imageTextures.erase(it);
        } else {
            ++it;
        }
    }
}

FontResources& GpuDevice::fontResources(double devicePixelRatio, float sizePoints)
{
    FontSpec spec = m_fontSpec;
    if (sizePoints > 0)
        spec.sizePoints = std::clamp(sizePoints, FontSpec::MinPoints, FontSpec::MaxPoints);
    const std::pair<int, int> key{int(std::lround(devicePixelRatio * 100.0)),
                                  int(std::lround(spec.sizePoints * 100.0f))};
    auto& slot = m_fonts[key];
    if (!slot) {
        // Stored only once the fonts loaded: a throw leaves no half-made entry.
        auto made = std::make_unique<FontResources>();
        made->fonts = std::make_unique<FontSet>(spec, devicePixelRatio);
        slot = std::move(made);
    }
    slot->lastUsed = std::chrono::steady_clock::now();
    return *slot;
}

void GpuDevice::prepareAtlases(FontResources& res, QRhiResourceUpdateBatch* updates)
{
    auto upload = [&](bool color) {
        auto& textures = color ? res.colorTextures : res.grayTextures;
        const auto count = color ? res.glyphs.colorPageCount() : res.glyphs.grayPageCount();
        while (textures.size() > count) {
            textures.pop_back();
            res.textureGeneration = ++m_textureSerial;
        }
        textures.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            auto& page = color ? res.glyphs.colorPage(i) : res.glyphs.grayPage(i);
            auto& texture = textures[i];
            const QSize size = page.image().size();
            if (!texture || texture->pixelSize() != size) {
                texture.reset(m_rhi->newTexture(color ? QRhiTexture::BGRA8 : QRhiTexture::R8, size));
                if (!texture->create())
                    throw std::runtime_error("glyph atlas GPU allocation failed");
                res.textureGeneration = ++m_textureSerial;
                page.markDirty(page.image().rect());
            }
            const std::vector<QRect> dirty = page.takeDirty();
            if (dirty.empty())
                continue;
            // One entry per new region, not their bounding box across shelves.
            // Each entry carries an image of its region only: QRhi reserves
            // staging memory for an entry's whole source image, so 32 entries
            // over a 4096 px colour page would ask for 2 GiB.
            std::vector<QRhiTextureUploadEntry> entries;
            entries.reserve(dirty.size());
            for (const QRect& rect : dirty) {
                QRhiTextureSubresourceUploadDescription sub(rect == page.image().rect() ? page.image()
                                                                                        : page.image().copy(rect));
                sub.setDestinationTopLeft(rect.topLeft());
                entries.emplace_back(0, 0, sub);
            }
            QRhiTextureUploadDescription description;
            description.setEntries(entries.begin(), entries.end());
            updates->uploadTexture(texture.get(), description);
        }
    };
    upload(false);
    upload(true);
}

void GpuDevice::setFontSpec(const FontSpec& spec)
{
    FontSpec sameGamma = spec;
    sameGamma.gamma = m_fontSpec.gamma;
    const bool gammaSame = spec.gamma == m_fontSpec.gamma || (std::isnan(spec.gamma) && std::isnan(m_fontSpec.gamma));
    if (sameGamma == m_fontSpec) {
        if (gammaSame)
            return;
        // Gamma is read per frame (the grid's uniforms): nothing to rebuild.
        m_fontSpec = spec;
        Q_EMIT fontsChanged();
        return;
    }
    m_fontSpec = spec;
    // Textures may still be referenced by in-flight frames; QRhi defers the
    // actual release until the GPU is done with them.
    m_fonts.clear();
    ++m_fontEpoch;
    Q_EMIT fontsChanged();
}

void GpuDevice::adjustFontSize(float deltaPoints)
{
    FontSpec spec = m_fontSpec;
    spec.sizePoints = std::clamp(spec.sizePoints + deltaPoints, FontSpec::MinPoints, FontSpec::MaxPoints);
    if (spec.sizePoints != m_fontSpec.sizePoints) {
        setFontSpec(spec);
    }
}

} // namespace AfterglowRender
