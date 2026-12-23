#include "dxvk_checkerboard.h"

#include <dxvk_cb_weave.h>

namespace dxvk {

  struct CbWeaveArgs {
    int32_t halfW, halfH;   // ivec2 halfSize (half height)
    int32_t parity;
    int32_t hasPrev;
  };

  static uint32_t cbCeilDiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }


  DxvkCheckerboard::DxvkCheckerboard(const Rc<DxvkDevice>& device)
  : m_device(device) {
    DxvkSamplerCreateInfo info;
    info.magFilter      = VK_FILTER_NEAREST;
    info.minFilter      = VK_FILTER_NEAREST;
    info.mipmapMode     = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.mipmapLodBias  = 0.0f;
    info.mipmapLodMin   = 0.0f;
    info.mipmapLodMax   = 0.0f;
    info.useAnisotropy  = VK_FALSE;
    info.maxAnisotropy  = 1.0f;
    info.addressModeU   = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV   = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeW   = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.compareToDepth = VK_FALSE;
    info.compareOp      = VK_COMPARE_OP_ALWAYS;
    info.borderColor    = VkClearColorValue();
    info.usePixelCoord  = VK_FALSE;
    m_sampler = m_device->createSampler(info);

    const std::array<DxvkResourceSlot, 3> slots = {{
      { BCur,  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { BPrev, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { BOut,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_WRITE_BIT },
    }};

    m_cs = m_device->createShader(
      VK_SHADER_STAGE_COMPUTE_BIT,
      slots.size(), slots.data(),
      { 0u, 0u, 0u, (uint32_t)sizeof(CbWeaveArgs) },
      SpirvCodeBuffer(dxvk_cb_weave));
  }


  DxvkCheckerboard::~DxvkCheckerboard() {

  }


  void DxvkCheckerboard::ensureImages(const DxvkImageCreateInfo& srcInfo) {
    if (m_extent.width  == srcInfo.extent.width
     && m_extent.height == srcInfo.extent.height
     && m_format        == srcInfo.format
     && m_outImage != nullptr)
      return;

    m_extent  = srcInfo.extent;
    m_format  = srcInfo.format;
    m_hasPrev = false;

    auto makeImage = [&] (VkFormat fmt, VkExtent3D ext, VkImageUsageFlags usage) {
      DxvkImageCreateInfo info;
      info.type        = VK_IMAGE_TYPE_2D;
      info.format      = fmt;
      info.flags       = 0;
      info.sampleCount = VK_SAMPLE_COUNT_1_BIT;
      info.extent      = ext;
      info.numLayers   = 1;
      info.mipLevels   = 1;
      info.usage       = usage;
      info.stages      = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                       | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                       | VK_PIPELINE_STAGE_TRANSFER_BIT;
      info.access      = VK_ACCESS_SHADER_READ_BIT
                       | VK_ACCESS_SHADER_WRITE_BIT
                       | VK_ACCESS_TRANSFER_READ_BIT
                       | VK_ACCESS_TRANSFER_WRITE_BIT;
      info.tiling      = VK_IMAGE_TILING_OPTIMAL;
      info.layout      = VK_IMAGE_LAYOUT_GENERAL;
      return m_device->createImage(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    };

    auto makeView = [&] (const Rc<DxvkImage>& img, VkFormat fmt, VkImageUsageFlags usage) {
      DxvkImageViewCreateInfo vi;
      vi.type      = VK_IMAGE_VIEW_TYPE_2D;
      vi.format    = fmt;
      vi.usage     = usage;
      vi.aspect    = VK_IMAGE_ASPECT_COLOR_BIT;
      vi.minLevel  = 0;
      vi.numLevels = 1;
      vi.minLayer  = 0;
      vi.numLayers = 1;
      return m_device->createImageView(img, vi);
    };

    // Previous frames (ping-pong, so this frame's copy never overwrites the
    // image the weave is still reading): half height, the back buffer's format.
    for (uint32_t i = 0; i < 2; i++) {
      m_prevImage[i] = makeImage(m_format, m_extent,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
      m_prevView[i]  = makeView(m_prevImage[i], m_format, VK_IMAGE_USAGE_SAMPLED_BIT);
    }

    // Output: full height. Also a copy source (frame generation keeps it).
    VkExtent3D outExt = { m_extent.width, m_extent.height * 2, 1 };
    m_outImage   = makeImage(VK_FORMAT_R8G8B8A8_UNORM, outExt,
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    m_outStore   = makeView(m_outImage, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT);
    m_outSampled = makeView(m_outImage, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);
  }


  Rc<DxvkImageView> DxvkCheckerboard::weave(
          DxvkContext*        ctx,
    const Rc<DxvkImageView>&  curView,
          uint32_t            parity) {
    ensureImages(curView->imageInfo());

    const uint32_t W = m_extent.width;
    const uint32_t H = m_extent.height;

    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, m_cs);
    ctx->bindResourceSampler(BCur,  m_sampler);
    ctx->bindResourceSampler(BPrev, m_sampler);
    ctx->bindResourceView(BCur,  curView, nullptr);
    ctx->bindResourceView(BPrev, m_prevView[m_prevIdx], nullptr);
    ctx->bindResourceView(BOut,  m_outStore, nullptr);

    CbWeaveArgs a;
    a.halfW   = int32_t(W);
    a.halfH   = int32_t(H);
    a.parity  = int32_t(parity & 1u);
    a.hasPrev = m_hasPrev ? 1 : 0;
    ctx->pushConstants(0, sizeof(a), &a);
    ctx->dispatch(cbCeilDiv(W, 8), cbCeilDiv(H * 2, 8), 1);

    // Keep this frame for next time, in the other slot.
    VkImageSubresourceLayers sub;
    sub.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    sub.mipLevel       = 0;
    sub.baseArrayLayer = 0;
    sub.layerCount     = 1;

    uint32_t next = m_prevIdx ^ 1u;
    ctx->copyImage(
      m_prevImage[next], sub, VkOffset3D { 0, 0, 0 },
      curView->image(),  sub, VkOffset3D { 0, 0, 0 },
      m_extent);
    m_prevIdx = next;
    m_hasPrev = true;

    return m_outSampled;
  }

}
