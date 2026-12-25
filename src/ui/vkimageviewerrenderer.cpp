#include "ui/vkimageviewerrenderer.h"
#include "config/appsettings.h"
#include "core/vulkancontext.h"
#include "core/vulkanutils.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <algorithm>
#include <cstring>
#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>

void VkImageViewerRenderer::setReconstructor(
    const std::shared_ptr<VkSnapshotReconstructor>& reconstructor) {
    std::lock_guard<std::mutex> lock(m_reconstructorMutex);

    if (m_activeReconstructor == reconstructor)
        return;

    m_activeReconstructor = reconstructor;

    setRenderState(RenderState::Empty, m_currentGeneration);
    m_textureView = VK_NULL_HANDLE;
    m_uboDirty = true;
}

void VkImageViewerRenderer::clear() {
    std::lock_guard<std::mutex> lock(m_reconstructorMutex);
    m_activeReconstructor = nullptr;
    setRenderState(RenderState::Empty, m_currentGeneration);
    m_sourceImage = QImage();
    // A deferred reconstruction belongs to a superseded selection.
    m_pendingReconstruction.reset();
    m_pendingGeneration = 0;
    m_textureView = VK_NULL_HANDLE;
    m_uboDirty = true;
}

VkImageViewerRenderer::~VkImageViewerRenderer() {
    shutdown();
}

void VkImageViewerRenderer::shutdown() {
    releaseResources();
    VulkanContext::instance().shutdown();
}

VkRenderPass VkImageViewerRenderer::itemRenderPass() const {
    auto *rpd = renderTarget()->renderPassDescriptor();
    auto *rpn = static_cast<const QRhiVulkanRenderPassNativeHandles *>(rpd->nativeHandles());
    return rpn->renderPass;
}

void VkImageViewerRenderer::initialize(QRhiCommandBuffer *cb) {
    Q_UNUSED(cb);
    m_rhi = rhi();
    if (!m_rhi || m_rhi->backend() != QRhi::Vulkan)
        return;
    const auto *hn = static_cast<const QRhiVulkanNativeHandles *>(m_rhi->nativeHandles());
    m_device = hn->dev;
    m_physDev = hn->physDev;
    m_instance = hn->inst;
    if (m_device == VK_NULL_HANDLE)
        return;
    ensureResources();
}

void VkImageViewerRenderer::synchronize(QQuickRhiItem *item) {
    Q_UNUSED(item);
}

bool VkImageViewerRenderer::ensureResources() {
    if (m_resourcesReady)
        return true;
    if (m_device == VK_NULL_HANDLE || m_instance == nullptr)
        return false;

    VulkanContext::instance().setUIDevice(m_device, m_physDev, m_instance);
    m_devFuncs = m_instance->deviceFunctions(m_device);

    VkRenderPass rp = itemRenderPass();
    if (rp == VK_NULL_HANDLE)
        return false;

    if (!createSamplers()) {
        releaseResources();
        return false;
    }
    VulkanContext::instance().createGraphicsPipeline(m_device, m_devFuncs, rp);
    const bool ok = createDescriptorPoolAndSet() && createUniformBuffer() && createVertexBuffer() &&
                    VulkanContext::instance().getGraphicsPipeline() != VK_NULL_HANDLE;
    if (!ok) {
        releaseResources();
        return false;
    }

    m_activeSampler = m_samplerLinear;
    if (m_textureView != VK_NULL_HANDLE)
        updateDescriptors(m_descriptorSet, m_uniformBuffer, m_samplerLinear, m_textureView);
    m_uboDirty = true;
    m_resourcesReady = true;

    if (m_pendingReconstruction) {
        reconstruct(*m_pendingReconstruction, m_pendingGeneration);
        m_pendingReconstruction.reset();
    }
    return true;
}

bool VkImageViewerRenderer::createSamplers() {
    VkDevice                dev = m_device;
    QVulkanDeviceFunctions *df = m_devFuncs;

    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = VK_FILTER_LINEAR;
    si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.anisotropyEnable = VK_FALSE;
    si.maxAnisotropy = 1.0f;
    si.minLod = 0.0f;
    si.maxLod = 100.0f;
    VkResult result = df->vkCreateSampler(dev, &si, nullptr, &m_samplerLinear);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkCreateSampler (linear) failed:" << result;
        return false;
    }

    // Nearest-neighbor sampler (sharp pixels when zoomed in)
    VkSamplerCreateInfo siNearest = si;
    siNearest.magFilter = VK_FILTER_NEAREST;
    siNearest.minFilter = VK_FILTER_NEAREST;
    siNearest.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    result = df->vkCreateSampler(dev, &siNearest, nullptr, &m_samplerNearest);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkCreateSampler (nearest) failed:" << result;
        VulkanUtils::destroyResource(
            df, dev, m_samplerLinear, &QVulkanDeviceFunctions::vkDestroySampler);
        return false;
    }
    return true;
}

// Removed helper methods: createShaderModules, createDescriptorLayout, createPipelineLayout,
// createPipeline as they are now managed by VulkanContext.

bool VkImageViewerRenderer::createDescriptorPoolAndSet() {
    VkDevice                dev = m_device;
    QVulkanDeviceFunctions *df = m_devFuncs;

    VkDescriptorPoolSize poolSizes[2]{};
    poolSizes[0] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1};
    poolSizes[1] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};

    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = poolSizes;
    dpci.maxSets = 1;
    if (df->vkCreateDescriptorPool(dev, &dpci, nullptr, &m_descriptorPool) != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkCreateDescriptorPool failed";
        return false;
    }

    VkDescriptorSetAllocateInfo dsa{};
    dsa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsa.descriptorPool = m_descriptorPool;
    dsa.descriptorSetCount = 1;
    VkDescriptorSetLayout layout = VulkanContext::instance().getGraphicsDescriptorSetLayout();
    dsa.pSetLayouts = &layout;
    VkResult result = df->vkAllocateDescriptorSets(dev, &dsa, &m_descriptorSet);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkAllocateDescriptorSets failed:" << result;
        VulkanUtils::destroyResource(
            df, dev, m_descriptorPool, &QVulkanDeviceFunctions::vkDestroyDescriptorPool);
        return false;
    }
    return true;
}

bool VkImageViewerRenderer::createUniformBuffer() {
    VkDevice                dev = m_device;
    QVulkanDeviceFunctions *df = m_devFuncs;

    VkDeviceSize bufSize = sizeof(UniformBufferObject);

    auto cleanupOnError = [this, df, dev]() {
        if (m_uniformMapped) {
            df->vkUnmapMemory(dev, m_uniformMemory);
            m_uniformMapped = nullptr;
        }
        VulkanUtils::freeMemory(df, dev, m_uniformMemory);
        VulkanUtils::destroyResource(
            df, dev, m_uniformBuffer, &QVulkanDeviceFunctions::vkDestroyBuffer);
    };

    auto alloc = VulkanUtils::createBuffer(m_instance,
                                           df,
                                           dev,
                                           m_physDev,
                                           bufSize,
                                           VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (alloc.buffer == VK_NULL_HANDLE) {
        qCritical() << "[VkImageViewer] Failed to create uniform buffer";
        return false;
    }
    m_uniformBuffer = alloc.buffer;
    m_uniformMemory = alloc.memory;

    VkResult result = df->vkMapMemory(dev, m_uniformMemory, 0, VK_WHOLE_SIZE, 0, &m_uniformMapped);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkMapMemory (UBO) failed:" << result;
        cleanupOnError();
        return false;
    }
    return true;
}

bool VkImageViewerRenderer::createVertexBuffer() {
    VkDevice                dev = m_device;
    QVulkanDeviceFunctions *df = m_devFuncs;

    static const float quadVertices[] = {
        //   x,    y,   u,   v
        -1.0f, -1.0f, 0.0f, 0.0f, // bottom-left
        1.0f,  -1.0f, 1.0f, 0.0f, // bottom-right
        -1.0f, 1.0f,  0.0f, 1.0f, // top-left
        1.0f,  -1.0f, 1.0f, 0.0f, // bottom-right
        1.0f,  1.0f,  1.0f, 1.0f, // top-right
        -1.0f, 1.0f,  0.0f, 1.0f, // top-left
    };
    VkDeviceSize vbSize = sizeof(quadVertices);

    auto cleanupOnError = [this, df, dev]() {
        VulkanUtils::freeMemory(df, dev, m_vertexMemory);
        VulkanUtils::destroyResource(
            df, dev, m_vertexBuffer, &QVulkanDeviceFunctions::vkDestroyBuffer);
    };

    VkBufferCreateInfo vbci{};
    vbci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    vbci.size = vbSize;
    vbci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    vbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = df->vkCreateBuffer(dev, &vbci, nullptr, &m_vertexBuffer);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkCreateBuffer (vertex) failed:" << result;
        return false;
    }

    VkMemoryRequirements vbMemReq;
    df->vkGetBufferMemoryRequirements(dev, m_vertexBuffer, &vbMemReq);

    VkMemoryAllocateInfo vbMai{};
    vbMai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    vbMai.allocationSize = vbMemReq.size;
    vbMai.memoryTypeIndex = VulkanUtils::findMemoryType(m_instance,
                                                        m_physDev,
                                                        vbMemReq.memoryTypeBits,
                                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    result = df->vkAllocateMemory(dev, &vbMai, nullptr, &m_vertexMemory);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkAllocateMemory (vertex) failed:" << result;
        cleanupOnError();
        return false;
    }
    result = df->vkBindBufferMemory(dev, m_vertexBuffer, m_vertexMemory, 0);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkBindBufferMemory (vertex) failed:" << result;
        cleanupOnError();
        return false;
    }

    void *vbData = nullptr;
    result = df->vkMapMemory(dev, m_vertexMemory, 0, vbSize, 0, &vbData);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkMapMemory (vertex) failed:" << result;
        cleanupOnError();
        return false;
    }
    std::memcpy(vbData, quadVertices, vbSize);
    df->vkUnmapMemory(dev, m_vertexMemory);
    return true;
}

void VkImageViewerRenderer::cleanupOldTexture() {
    VkDevice dev = m_device;
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_textureView, &QVulkanDeviceFunctions::vkDestroyImageView);
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_textureImage, &QVulkanDeviceFunctions::vkDestroyImage);
    VulkanUtils::freeMemory(m_devFuncs, dev, m_textureMemory);
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_stagingBuffer, &QVulkanDeviceFunctions::vkDestroyBuffer);
    VulkanUtils::freeMemory(m_devFuncs, dev, m_stagingMemory);

    m_textureView = VK_NULL_HANDLE;
    m_textureImage = VK_NULL_HANDLE;
    m_textureMemory = VK_NULL_HANDLE;
    m_stagingBuffer = VK_NULL_HANDLE;
    m_stagingMemory = VK_NULL_HANDLE;
    m_currentTextureWidth = 0;
    m_currentTextureHeight = 0;
}

void VkImageViewerRenderer::retireOldTexture() {
    if (m_textureImage == VK_NULL_HANDLE)
        return;

    // A previously-retired texture that was not yet destroyed must have been
    // superseded by at least one full frame; flush it before retiring the next.
    destroyRetiredTexture();

    m_retiredImage = m_textureImage;
    m_retiredMemory = m_textureMemory;
    m_retiredView = m_textureView;
    m_textureImage = VK_NULL_HANDLE;
    m_textureMemory = VK_NULL_HANDLE;
    m_textureView = VK_NULL_HANDLE;
    m_currentTextureWidth = 0;
    m_currentTextureHeight = 0;
}

void VkImageViewerRenderer::destroyRetiredTexture() {
    if (!m_devFuncs)
        return;
    VulkanUtils::destroyResource(
        m_devFuncs, m_device, m_retiredView, &QVulkanDeviceFunctions::vkDestroyImageView);
    VulkanUtils::destroyResource(
        m_devFuncs, m_device, m_retiredImage, &QVulkanDeviceFunctions::vkDestroyImage);
    VulkanUtils::freeMemory(m_devFuncs, m_device, m_retiredMemory);
    m_retiredView = VK_NULL_HANDLE;
    m_retiredImage = VK_NULL_HANDLE;
    m_retiredMemory = VK_NULL_HANDLE;
}

void VkImageViewerRenderer::recordMipChainGeneration(VkCommandBuffer cmd,
                                                     int             mipLevels,
                                                     int             width,
                                                     int             height) {
    QVulkanDeviceFunctions *df = m_devFuncs;

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.image = m_textureImage;

    int curW = width;
    int curH = height;
    for (int i = 0; i < mipLevels - 1; ++i) {
        int nextW = std::max(1, curW >> 1);
        int nextH = std::max(1, curH >> 1);

        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, static_cast<uint32_t>(i), 1, 0, 1};
        df->vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0,
                                 0,
                                 nullptr,
                                 0,
                                 nullptr,
                                 1,
                                 &barrier);

        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, static_cast<uint32_t>(i), 0, 1};
        blit.srcOffsets[1] = {curW, curH, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, static_cast<uint32_t>(i + 1), 0, 1};
        blit.dstOffsets[1] = {nextW, nextH, 1};
        df->vkCmdBlitImage(cmd,
                           m_textureImage,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           m_textureImage,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1,
                           &blit,
                           VK_FILTER_LINEAR);

        curW = nextW;
        curH = nextH;
    }
}

void VkImageViewerRenderer::createViewAndUpdateDescriptors(int mipLevels) {
    VkDevice                dev = m_device;
    QVulkanDeviceFunctions *df = m_devFuncs;

    VkImageViewCreateInfo vii{};
    vii.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vii.image = m_textureImage;
    vii.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vii.format = VK_FORMAT_B8G8R8A8_UNORM;
    vii.components = {VK_COMPONENT_SWIZZLE_IDENTITY,
                      VK_COMPONENT_SWIZZLE_IDENTITY,
                      VK_COMPONENT_SWIZZLE_IDENTITY,
                      VK_COMPONENT_SWIZZLE_IDENTITY};
    vii.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, static_cast<uint32_t>(mipLevels), 0, 1};

    VkResult result = df->vkCreateImageView(dev, &vii, nullptr, &m_textureView);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkCreateImageView failed:" << result;
        return;
    }
    VkSampler sampler = (m_activeSampler != VK_NULL_HANDLE) ? m_activeSampler : m_samplerLinear;
    updateDescriptors(m_descriptorSet, m_uniformBuffer, sampler, m_textureView);
}

void VkImageViewerRenderer::releaseResources() {
    VkDevice dev = m_device;

    // Texture
    destroyRetiredTexture();
    cleanupOldTexture();

    // Uniform buffer
    if (m_uniformMapped) {
        m_devFuncs->vkUnmapMemory(dev, m_uniformMemory);
        m_uniformMapped = nullptr;
    }
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_uniformBuffer, &QVulkanDeviceFunctions::vkDestroyBuffer);
    VulkanUtils::freeMemory(m_devFuncs, dev, m_uniformMemory);

    // Vertex buffer
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_vertexBuffer, &QVulkanDeviceFunctions::vkDestroyBuffer);
    VulkanUtils::freeMemory(m_devFuncs, dev, m_vertexMemory);

    // Upload/prepare command buffer + fence
    if (m_prepareFence) {
        m_devFuncs->vkWaitForFences(
            dev, 1, &m_prepareFence, VK_TRUE, VulkanContext::FENCE_TIMEOUT_NS);
    }
    const auto uiHandles = VulkanContext::instance().getUIHandles();
    if (m_prepareCmd && uiHandles.commandPool) {
        m_devFuncs->vkFreeCommandBuffers(dev, uiHandles.commandPool, 1, &m_prepareCmd);
        m_prepareCmd = VK_NULL_HANDLE;
    }
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_prepareFence, &QVulkanDeviceFunctions::vkDestroyFence);
    m_prepareFence = VK_NULL_HANDLE;

    // Descriptors
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_descriptorPool, &QVulkanDeviceFunctions::vkDestroyDescriptorPool);

    // Persistent resources
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_samplerLinear, &QVulkanDeviceFunctions::vkDestroySampler);
    VulkanUtils::destroyResource(
        m_devFuncs, dev, m_samplerNearest, &QVulkanDeviceFunctions::vkDestroySampler);

    m_resourcesReady = false;

    // Cleanup reconstructor resources
    std::lock_guard<std::mutex> lock(m_reconstructorMutex);
    if (m_activeReconstructor) {
        m_activeReconstructor->cleanup();
        m_activeReconstructor.reset();
    }
}

void VkImageViewerRenderer::updateUniformBuffer() {
    if (!m_uniformMapped)
        return;

    float vpW = m_params.viewportWidth;
    float vpH = m_params.viewportHeight;

    if (vpW == 0 || vpH == 0)
        return;

    float imgAspect = (m_params.imageWidth > 0 && m_params.imageHeight > 0)
                          ? m_params.imageWidth / m_params.imageHeight
                          : 1.0f;
    float scaleX = vpW / (imgAspect * vpH);
    float fit = std::min(scaleX, 1.0f);
    float fitImgW = fit * imgAspect * vpH;
    float fitImgH = fit * vpH;
    float originX = (vpW - fitImgW) * 0.5f;
    float originY = (vpH - fitImgH) * 0.5f;
    float fitScale = (m_params.imageWidth > 0) ? fitImgW / m_params.imageWidth : 1.0f;

    auto *ubo = static_cast<UniformBufferObject *>(m_uniformMapped);
    ubo->uViewport[0] = vpW;
    ubo->uViewport[1] = vpH;
    ubo->uFitImgSize[0] = fitImgW;
    ubo->uFitImgSize[1] = fitImgH;
    ubo->uFitImgOrigin[0] = originX;
    ubo->uFitImgOrigin[1] = originY;
    ubo->uPanOffset[0] = m_params.panX;
    ubo->uPanOffset[1] = m_params.panY;
    ubo->uFitScale = fitScale;
    ubo->uZoomLevel = m_params.zoom;
    ubo->uGrayscale = m_params.grayscale ? VK_TRUE : VK_FALSE;
    ubo->uMirror = m_params.mirror ? VK_TRUE : VK_FALSE;
}

void VkImageViewerRenderer::updateDescriptors(VkDescriptorSet dstSet,
                                              VkBuffer        ubo,
                                              VkSampler       samp,
                                              VkImageView     texView) {
    VkDescriptorBufferInfo bufInfo{};
    bufInfo.buffer = ubo;
    bufInfo.offset = 0;
    bufInfo.range = VK_WHOLE_SIZE;

    VkDescriptorImageInfo imgInfo{};
    imgInfo.sampler = samp;
    imgInfo.imageView = texView;
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writes[2];
    memset(writes, 0, sizeof(writes));

    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = dstSet;
    writes[0].dstBinding = 0;
    writes[0].dstArrayElement = 0;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[0].descriptorCount = 1;
    writes[0].pBufferInfo = &bufInfo;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = dstSet;
    writes[1].dstBinding = 1;
    writes[1].dstArrayElement = 0;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].descriptorCount = 1;
    writes[1].pImageInfo = &imgInfo;

    m_devFuncs->vkUpdateDescriptorSets(m_device, 2, writes, 0, nullptr);
}

int VkImageViewerRenderer::createTexture(int width, int height) {
    VkDevice                dev = m_device;
    QVulkanDeviceFunctions *df = m_devFuncs;

    // Delay destruction of the old texture (a prior frame's draw may still sample
    // it), but its upload staging buffer is no longer needed.
    retireOldTexture();
    VulkanUtils::destroyResource(
        df, dev, m_stagingBuffer, &QVulkanDeviceFunctions::vkDestroyBuffer);
    VulkanUtils::freeMemory(df, dev, m_stagingMemory);
    m_stagingBuffer = VK_NULL_HANDLE;
    m_stagingMemory = VK_NULL_HANDLE;

    int maxDim = std::max(width, height);
    int mipLevels = 0;
    while ((1u << mipLevels) <= static_cast<unsigned>(maxDim)) {
        mipLevels++;
    }
    mipLevels = std::max(1, mipLevels);

    if (width <= 1 || height <= 1)
        mipLevels = 1;

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1};
    ici.mipLevels = static_cast<uint32_t>(mipLevels);
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkResult result = df->vkCreateImage(dev, &ici, nullptr, &m_textureImage);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkCreateImage failed:" << result;
        return 0;
    }

    VkMemoryRequirements memReq;
    df->vkGetImageMemoryRequirements(dev, m_textureImage, &memReq);

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = memReq.size;
    mai.memoryTypeIndex = VulkanUtils::findMemoryType(
        m_instance, m_physDev, memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    result = df->vkAllocateMemory(dev, &mai, nullptr, &m_textureMemory);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkAllocateMemory (texture) failed:" << result;
        return 0;
    }
    result = df->vkBindImageMemory(dev, m_textureImage, m_textureMemory, 0);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkBindImageMemory failed:" << result;
        return 0;
    }

    createViewAndUpdateDescriptors(mipLevels);
    m_currentTextureWidth = width;
    m_currentTextureHeight = height;
    return mipLevels;
}

bool VkImageViewerRenderer::createAndUploadTexture(VkCommandBuffer cmd, const QImage& image) {
    VkDevice                dev = m_device;
    QVulkanDeviceFunctions *df = m_devFuncs;

    int mipLevels = createTexture(image.width(), image.height());
    if (mipLevels == 0)
        return false;

    // On error, clean up any resources created so far.
    auto cleanupOnError = [this, df, dev]() {
        VulkanUtils::destroyResource(
            df, dev, m_textureView, &QVulkanDeviceFunctions::vkDestroyImageView);
        VulkanUtils::destroyResource(
            df, dev, m_stagingBuffer, &QVulkanDeviceFunctions::vkDestroyBuffer);
        VulkanUtils::freeMemory(df, dev, m_stagingMemory);
        VulkanUtils::destroyResource(
            df, dev, m_textureImage, &QVulkanDeviceFunctions::vkDestroyImage);
        VulkanUtils::freeMemory(df, dev, m_textureMemory);
    };

    // Create staging buffer and upload image data
    VkDeviceSize imageSize = static_cast<VkDeviceSize>(image.width()) * image.height() * 4;

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = imageSize;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = df->vkCreateBuffer(dev, &bci, nullptr, &m_stagingBuffer);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkCreateBuffer (staging) failed:" << result;
        cleanupOnError();
        return false;
    }

    VkMemoryRequirements bufMemReq;
    df->vkGetBufferMemoryRequirements(dev, m_stagingBuffer, &bufMemReq);

    VkMemoryAllocateInfo bufMai{};
    bufMai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    bufMai.allocationSize = bufMemReq.size;
    bufMai.memoryTypeIndex = VulkanUtils::findMemoryType(m_instance,
                                                         m_physDev,
                                                         bufMemReq.memoryTypeBits,
                                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    result = df->vkAllocateMemory(dev, &bufMai, nullptr, &m_stagingMemory);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkAllocateMemory (staging) failed:" << result;
        cleanupOnError();
        return false;
    }
    result = df->vkBindBufferMemory(dev, m_stagingBuffer, m_stagingMemory, 0);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkBindBufferMemory failed:" << result;
        cleanupOnError();
        return false;
    }

    // Copy image pixels into staging buffer
    void *data = nullptr;
    result = df->vkMapMemory(dev, m_stagingMemory, 0, imageSize, 0, &data);
    if (result != VK_SUCCESS) {
        qCritical() << "[VkImageViewer] vkMapMemory failed:" << result;
        cleanupOnError();
        return false;
    }

    uint   rowBytes = image.width() * 4;
    uchar *dstRow = static_cast<uchar *>(data);
    for (int y = 0; y < image.height(); ++y) {
        std::memcpy(dstRow, image.constScanLine(y), rowBytes);
        dstRow += rowBytes;
    }
    df->vkUnmapMemory(dev, m_stagingMemory);

    // Transition image
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.image = m_textureImage;
    barrier.subresourceRange = {
        VK_IMAGE_ASPECT_COLOR_BIT, 0, static_cast<uint32_t>(mipLevels), 0, 1};
    df->vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_HOST_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0,
                             0,
                             nullptr,
                             0,
                             nullptr,
                             1,
                             &barrier);

    // Transfer image from staging buffer to texture
    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {
        static_cast<uint32_t>(image.width()), static_cast<uint32_t>(image.height()), 1};
    df->vkCmdCopyBufferToImage(
        cmd, m_stagingBuffer, m_textureImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    // Generate mip levels via blit
    recordMipChainGeneration(cmd, mipLevels, image.width(), image.height());

    if (mipLevels > 1) {
        // Levels used as blit sources
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.subresourceRange = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0, static_cast<uint32_t>(mipLevels - 1), 0, 1};
        df->vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0,
                                 0,
                                 nullptr,
                                 0,
                                 nullptr,
                                 1,
                                 &barrier);

        // Last level (only a destination)
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.subresourceRange = {
            VK_IMAGE_ASPECT_COLOR_BIT, static_cast<uint32_t>(mipLevels - 1), 1, 0, 1};
        df->vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0,
                                 0,
                                 nullptr,
                                 0,
                                 nullptr,
                                 1,
                                 &barrier);
    } else {
        // No mipmaps needed
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        df->vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0,
                                 0,
                                 nullptr,
                                 0,
                                 nullptr,
                                 1,
                                 &barrier);
    }
    return true;
}

void VkImageViewerRenderer::setImage(const QImage& img, uint32_t generation) {
    if (img.isNull())
        return;

    if (!setRenderState(RenderState::Loading, generation))
        return;

    // A plain image upload supersedes any deferred snapshot reconstruction:
    // replaying it later would paint a snapshot the session no longer shows.
    m_pendingReconstruction.reset();
    m_pendingGeneration = 0;

    // Invalidate old texture view
    m_textureView = VK_NULL_HANDLE;

    // Convert to the BGRA format the renderer expects, skipping
    // the conversion if already correct.
    QImage rgba = img.format() == QImage::Format_ARGB32
                      ? QImage(img)
                      : img.convertToFormat(QImage::Format_ARGB32);

    // Store a persistent copy so the image can be re-uploaded after resources
    // are released
    m_sourceImage = std::move(rgba);
    m_uboDirty = true;
}

bool VkImageViewerRenderer::reconstruct(const ReconstructionSequence& seq, uint32_t generation) {
    // Defer reconstruction until the device is ready (e.g. during session restore)
    if (!m_device) {
        m_pendingReconstruction = seq;
        m_pendingGeneration = generation;
        return true; // We've deferred it, so it's "successful" in terms of request handling
    }

    if (!setRenderState(RenderState::Reconstructing, generation))
        return false;

    std::shared_ptr<VkSnapshotReconstructor> reconstructor;
    {
        std::lock_guard<std::mutex> lock(m_reconstructorMutex);
        reconstructor = m_activeReconstructor;
    }

    if (!reconstructor) {
        qWarning() << "[VkImageViewerRenderer] reconstruct: Null reconstructor";
        setRenderState(RenderState::Empty, m_currentGeneration);
        return false;
    }

    m_sourceImage = seq.base;
    m_uboDirty = true;

    return reconstructor->reconstruct(seq);
}

bool VkImageViewerRenderer::performUploads(
    VkCommandBuffer cmd, const std::shared_ptr<VkSnapshotReconstructor>& reconstructor) {
    if (m_state == RenderState::Empty || m_state == RenderState::Ready)
        return false;

    if (m_state == RenderState::Reconstructing) {
        if (!reconstructor) {
            qCritical() << "[VkImageViewerRenderer] Reconstruction pending but no "
                           "reconstructor active!";
            setRenderState(RenderState::Empty, m_currentGeneration);
            return false;
        }

        // Try to promote pending base buffer to active state buffer
        reconstructor->checkAndSwapBase();

        if (reconstructor->isUploadingBase()) {
            qDebug() << "[VkImageViewerRenderer] performUploads: Base image uploading, deferring";
            return false;
        }

        if (reconstructor->stateBuffer() == VK_NULL_HANDLE) {
            qDebug() << "[VkImageViewerRenderer] performUploads: State buffer not yet allocated, "
                        "deferring";
            return false;
        }

        const bool textureExists = m_textureImage != VK_NULL_HANDLE &&
                                   m_textureView != VK_NULL_HANDLE &&
                                   m_params.imageWidth == m_currentTextureWidth &&
                                   m_params.imageHeight == m_currentTextureHeight;
        // On reuse the previous frame's final transition left every mip level in
        // SHADER_READ_ONLY; a freshly created image is UNDEFINED.
        VkImageLayout oldLayout =
            textureExists ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        if (!textureExists) {
            if (createTexture(m_params.imageWidth, m_params.imageHeight) == 0) {
                qCritical()
                    << "[VkImageViewerRenderer] Failed to create texture for reconstruction";
                setRenderState(RenderState::Empty, m_currentGeneration);
                return false;
            }
        }

        // Global memory barrier to ensure compute writes are visible
        VkMemoryBarrier memBarrier{};
        memBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        memBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        memBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

        if (!reconstructor->waitForDeltas()) {
            qWarning() << "[VkImageViewerRenderer] Timeout waiting for deltas during upload";
            setRenderState(RenderState::Empty, m_currentGeneration);
            return false;
        }

        int maxDim = std::max(m_params.imageWidth, m_params.imageHeight);
        int mipLevels = 0;
        while ((1u << mipLevels) <= static_cast<unsigned>(maxDim)) {
            mipLevels++;
        }
        mipLevels = std::max(1, mipLevels);
        if (m_params.imageWidth <= 1 || m_params.imageHeight <= 1)
            mipLevels = 1;

        VkImageMemoryBarrier imgBarrier{};
        imgBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        imgBarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        imgBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        imgBarrier.oldLayout = oldLayout;
        imgBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        imgBarrier.image = m_textureImage;
        imgBarrier.subresourceRange = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0, static_cast<uint32_t>(mipLevels), 0, 1};

        m_devFuncs->vkCmdPipelineBarrier(cmd,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0,
                                         1,
                                         &memBarrier,
                                         0,
                                         nullptr,
                                         1,
                                         &imgBarrier);

        // Copy reconstructed buffer to image
        reconstructor->copyToVulkanImage(
            cmd, m_textureImage, m_params.imageWidth, m_params.imageHeight);

        // Regenerate mip chain from the updated level 0
        recordMipChainGeneration(cmd, mipLevels, m_params.imageWidth, m_params.imageHeight);

        // Final transition to SHADER_READ_ONLY_OPTIMAL
        if (mipLevels > 1) {
            imgBarrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            imgBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            imgBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            imgBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            imgBarrier.subresourceRange = {
                VK_IMAGE_ASPECT_COLOR_BIT, 0, static_cast<uint32_t>(mipLevels - 1), 0, 1};
            m_devFuncs->vkCmdPipelineBarrier(cmd,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                             0,
                                             0,
                                             nullptr,
                                             0,
                                             nullptr,
                                             1,
                                             &imgBarrier);

            imgBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            imgBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            imgBarrier.subresourceRange = {
                VK_IMAGE_ASPECT_COLOR_BIT, static_cast<uint32_t>(mipLevels - 1), 1, 0, 1};
            m_devFuncs->vkCmdPipelineBarrier(cmd,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                             0,
                                             0,
                                             nullptr,
                                             0,
                                             nullptr,
                                             1,
                                             &imgBarrier);
        } else {
            imgBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            imgBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            imgBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            imgBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            imgBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            m_devFuncs->vkCmdPipelineBarrier(cmd,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                             0,
                                             0,
                                             nullptr,
                                             0,
                                             nullptr,
                                             1,
                                             &imgBarrier);
        }
    } else if (m_state == RenderState::Loading) {
        if (!createAndUploadTexture(cmd, m_sourceImage)) {
            qCritical() << "[VkImageViewerRenderer] Regular upload failed (OOM?)";
            setRenderState(RenderState::Empty, m_currentGeneration);
            return false;
        }
    }

    if (m_textureView != VK_NULL_HANDLE) {
        qDebug() << "[VkImageViewerRender] Snapshot reconstructed";
        setRenderState(RenderState::Ready, m_currentGeneration);
        return true;
    }
    setRenderState(RenderState::Empty, m_currentGeneration);
    return false;
}

void VkImageViewerRenderer::ensurePrepareCmd() {
    if (m_prepareCmd != VK_NULL_HANDLE && m_prepareFence != VK_NULL_HANDLE)
        return;

    const auto ui = VulkanContext::instance().getUIHandles();
    if (!m_devFuncs || m_device == VK_NULL_HANDLE || ui.commandPool == VK_NULL_HANDLE) {
        qCritical() << "[VkImageViewerRenderer] No device or UI command pool for prepare CB";
        return;
    }

    if (m_prepareCmd == VK_NULL_HANDLE) {
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = ui.commandPool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (m_devFuncs->vkAllocateCommandBuffers(m_device, &ai, &m_prepareCmd) != VK_SUCCESS ||
            m_prepareCmd == VK_NULL_HANDLE) {
            qCritical() << "[VkImageViewerRenderer] Failed to allocate prepare command buffer";
            m_prepareCmd = VK_NULL_HANDLE;
            return;
        }
    }

    if (m_prepareFence == VK_NULL_HANDLE) {
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (m_devFuncs->vkCreateFence(m_device, &fi, nullptr, &m_prepareFence) != VK_SUCCESS ||
            m_prepareFence == VK_NULL_HANDLE) {
            qCritical() << "[VkImageViewerRenderer] Failed to create prepare fence";
            m_prepareFence = VK_NULL_HANDLE;
        }
    }
}

void VkImageViewerRenderer::submitAndWaitPrepare() {
    if (m_prepareCmd == VK_NULL_HANDLE || m_prepareFence == VK_NULL_HANDLE || !m_devFuncs)
        return;

    const auto ui = VulkanContext::instance().getUIHandles();
    if (ui.queue == VK_NULL_HANDLE) {
        qCritical() << "[VkImageViewerRenderer] No UI queue to submit prepare CB";
        setRenderState(RenderState::Empty, m_currentGeneration);
        return;
    }

    m_devFuncs->vkResetFences(m_device, 1, &m_prepareFence);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &m_prepareCmd;
    if (m_devFuncs->vkQueueSubmit(ui.queue, 1, &si, m_prepareFence) != VK_SUCCESS) {
        qCritical() << "[VkImageViewerRenderer] Failed to submit prepare command buffer";
        setRenderState(RenderState::Empty, m_currentGeneration);
        return;
    }

    if (m_devFuncs->vkWaitForFences(
            m_device, 1, &m_prepareFence, VK_TRUE, VulkanContext::FENCE_TIMEOUT_NS) != VK_SUCCESS) {
        qCritical() << "[VkImageViewerRenderer] Timeout waiting for prepare fence";
        setRenderState(RenderState::Empty, m_currentGeneration);
    }
}

void VkImageViewerRenderer::render(QRhiCommandBuffer *cb) {
    if (!ensureResources())
        return;
    if (VulkanContext::instance().getGraphicsPipeline() == VK_NULL_HANDLE)
        return;

    std::shared_ptr<VkSnapshotReconstructor> reconstructor;
    {
        std::lock_guard<std::mutex> lock(m_reconstructorMutex);
        reconstructor = m_activeReconstructor;
    }

    // A Loading state means setImage() queued a plain image upload (e.g. the
    // current disk image). A still-dirty reconstructor from the previous
    // snapshot selection must not resurrect its Reconstructing state here:
    // performUploads would copy the stale snapshot's state buffer instead of
    // uploading the new image, leaving the viewer showing a previous
    // snapshot while the session is already on the current image.
    if (m_state != RenderState::Loading && reconstructor &&
        (reconstructor->checkAndSwapBase() || reconstructor->isDirty())) {
        setRenderState(RenderState::Reconstructing, m_currentGeneration);
    }

    const QSize sz = colorTexture()->pixelSize();

    if (m_state == RenderState::Reconstructing || m_state == RenderState::Loading) {
        ensurePrepareCmd();
        if (m_prepareCmd != VK_NULL_HANDLE && m_devFuncs) {
            m_devFuncs->vkResetCommandBuffer(m_prepareCmd, 0);
            VkCommandBufferBeginInfo beginInfo{};
            beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            m_devFuncs->vkBeginCommandBuffer(m_prepareCmd, &beginInfo);
            const bool uploaded = performUploads(m_prepareCmd, reconstructor);
            m_devFuncs->vkEndCommandBuffer(m_prepareCmd);
            if (uploaded) {
                submitAndWaitPrepare();
                // The prepare fence signals only after the previous frame's draw
                // (which sampled the retired texture) has finished on the queue.
                destroyRetiredTexture();
            }
        }
    }

    cb->beginPass(renderTarget(),
                  AppSettings::backgroundColor(),
                  QRhiDepthStencilClearValue(1.0f, 0),
                  nullptr,
                  QRhiCommandBuffer::ExternalContent);
    cb->beginExternal();
    const auto *chn =
        static_cast<const QRhiVulkanCommandBufferNativeHandles *>(cb->nativeHandles());
    VkCommandBuffer cmd = chn->commandBuffer;

    updateUniformBuffer();

    if (m_state != RenderState::Ready || m_textureView == VK_NULL_HANDLE) {
        cb->endExternal();
        cb->endPass();
        return;
    }

    const float     currentZoom = m_params.zoom;
    const VkSampler activeSampler = (currentZoom >= 1.0f) ? m_samplerNearest : m_samplerLinear;
    if (activeSampler != m_activeSampler) {
        updateDescriptors(m_descriptorSet, m_uniformBuffer, activeSampler, m_textureView);
        m_activeSampler = activeSampler;
    }

    VkViewport vp{};
    vp.width = static_cast<float>(sz.width());
    vp.height = static_cast<float>(sz.height());
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    m_devFuncs->vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc{};
    sc.extent = {static_cast<uint32_t>(sz.width()), static_cast<uint32_t>(sz.height())};
    m_devFuncs->vkCmdSetScissor(cmd, 0, 1, &sc);

    m_devFuncs->vkCmdBindPipeline(
        cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, VulkanContext::instance().getGraphicsPipeline());
    m_devFuncs->vkCmdBindDescriptorSets(cmd,
                                        VK_PIPELINE_BIND_POINT_GRAPHICS,
                                        VulkanContext::instance().getGraphicsPipelineLayout(),
                                        0,
                                        1,
                                        &m_descriptorSet,
                                        0,
                                        nullptr);

    VkDeviceSize vbOffset = 0;
    m_devFuncs->vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vbOffset);
    m_devFuncs->vkCmdDraw(cmd, 6, 1, 0, 0);

    cb->endExternal();
    cb->endPass();
}
