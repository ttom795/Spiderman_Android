#include "dxvk_framegen.h"

#include <dxvk_fg_flow.h>
#include <dxvk_fg_lk.h>
#include <dxvk_fg_interp.h>
#include <dxvk_fg_blend.h>

namespace dxvk {

  // Push-constant blocks, matching the GLSL layout(push_constant) in the shaders.
  struct FgFlowArgs {
    int32_t fullW, fullH;    // ivec2 fullSize
    int32_t flowW, flowH;    // ivec2 flowSize
    int32_t block;
    int32_t radius;
  };

  struct FgLkArgs {
    int32_t fullW, fullH;    // ivec2 fullSize  (motion is in these pixels)
    int32_t outW,  outH;     // ivec2 outSize   (dense-field / thread grid, may be < full)
    int32_t iters;
    float   maxShiftPx;
  };

  struct FgInterpArgs {
    int32_t fullW, fullH;    // ivec2 fullSize
    float   t;
    float   maxShiftPx;
  };

  struct FgBlendArgs {
    int32_t fullW, fullH;    // ivec2 fullSize
    float   t;               // blend phase 0..1
  };

  static uint32_t ceilDiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }


  DxvkFrameGen::DxvkFrameGen(const Rc<DxvkDevice>& device)
  : m_device(device) {
    this->createSampler();
    this->createShaders();
  }


  DxvkFrameGen::~DxvkFrameGen() {

  }


  void DxvkFrameGen::createSampler() {
    DxvkSamplerCreateInfo info;
    info.magFilter      = VK_FILTER_LINEAR;
    info.minFilter      = VK_FILTER_LINEAR;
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
    info.usePixelCoord  = VK_FALSE;   // normalized UV, as the shaders sample
    m_sampler = m_device->createSampler(info);
  }


  void DxvkFrameGen::createShaders() {
    const std::array<DxvkResourceSlot, 3> flowSlots = {{
      { FlowCur,  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { FlowPrev, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { FlowOut,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_WRITE_BIT },
    }};

    const std::array<DxvkResourceSlot, 4> interpSlots = {{
      { InCur,  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { InPrev, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { InFlow, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { InOut,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_WRITE_BIT },
    }};

    const std::array<DxvkResourceSlot, 4> lkSlots = {{
      { LkCur,  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { LkPrev, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { LkSeed, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { LkOut,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_WRITE_BIT },
    }};

    m_csFlow = m_device->createShader(
      VK_SHADER_STAGE_COMPUTE_BIT,
      flowSlots.size(), flowSlots.data(),
      { 0u, 0u, 0u, (uint32_t)sizeof(FgFlowArgs) },
      SpirvCodeBuffer(dxvk_fg_flow));

    m_csLk = m_device->createShader(
      VK_SHADER_STAGE_COMPUTE_BIT,
      lkSlots.size(), lkSlots.data(),
      { 0u, 0u, 0u, (uint32_t)sizeof(FgLkArgs) },
      SpirvCodeBuffer(dxvk_fg_lk));

    m_csInterp = m_device->createShader(
      VK_SHADER_STAGE_COMPUTE_BIT,
      interpSlots.size(), interpSlots.data(),
      { 0u, 0u, 0u, (uint32_t)sizeof(FgInterpArgs) },
      SpirvCodeBuffer(dxvk_fg_interp));

    const std::array<DxvkResourceSlot, 3> blendSlots = {{
      { BlCur,  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { BlPrev, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_READ_BIT  },
      { BlOut,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          VK_IMAGE_VIEW_TYPE_2D, VK_ACCESS_SHADER_WRITE_BIT },
    }};

    m_csBlend = m_device->createShader(
      VK_SHADER_STAGE_COMPUTE_BIT,
      blendSlots.size(), blendSlots.data(),
      { 0u, 0u, 0u, (uint32_t)sizeof(FgBlendArgs) },
      SpirvCodeBuffer(dxvk_fg_blend));
  }


  void DxvkFrameGen::ensureImages(const DxvkImageCreateInfo& srcInfo) {
    if (m_extent.width  == srcInfo.extent.width
     && m_extent.height == srcInfo.extent.height
     && m_format        == srcInfo.format
     && m_prevImage != nullptr)
      return;

    // Something changed (first use or a swap-chain resize): rebuild and drop the
    // stale previous frame so we never interpolate across a resolution change.
    m_extent  = srcInfo.extent;
    m_format  = srcInfo.format;
    m_hasPrev = false;

    const uint32_t W = srcInfo.extent.width;
    const uint32_t H = srcInfo.extent.height;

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

    // Previous frame: a copy target, sampled by both passes. Matches src format.
    m_prevImage = makeImage(m_format, { W, H, 1 },
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    m_prevView  = makeView(m_prevImage, m_format, VK_IMAGE_USAGE_SAMPLED_BIT);

    // Coarse flow: one RG16F seed vector per block; written by flow, sampled by LK.
    VkExtent3D flowExt = { ceilDiv(W, BlockSize), ceilDiv(H, BlockSize), 1 };
    m_flowImage   = makeImage(VK_FORMAT_R16G16_SFLOAT, flowExt,
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    m_flowStore   = makeView(m_flowImage, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
    m_flowSampled = makeView(m_flowImage, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT);

    // Dense flow: a per-pixel RG16F motion field at 1/MotionDiv resolution (the
    // LK refine is the costly pass, so it runs on a quarter of the pixels);
    // written by the LK refine pass (seeded by the coarse flow), sampled — and
    // bilinearly upsampled to full res — by interp. Motion stays in full-res px.
    VkExtent3D denseExt = { ceilDiv(W, MotionDiv), ceilDiv(H, MotionDiv), 1 };
    m_denseImage   = makeImage(VK_FORMAT_R16G16_SFLOAT, denseExt,
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    m_denseStore   = makeView(m_denseImage, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
    m_denseSampled = makeView(m_denseImage, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT);

    // Output: the interpolated frame; written by interp, sampled by the blitter.
    // RGBA8 (storage-capable) regardless of the src format; colours are logical.
    m_outImage    = makeImage(VK_FORMAT_R8G8B8A8_UNORM, { W, H, 1 },
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    m_outStore    = makeView(m_outImage, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT);
    m_outSampled  = makeView(m_outImage, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);
  }


  Rc<DxvkImageView> DxvkFrameGen::generate(
          DxvkContext*        ctx,
    const Rc<DxvkImageView>&  curView,
          float               t,
          int32_t             algo) {
    ensureImages(curView->imageInfo());
    if (!m_hasPrev)
      return nullptr;

    // === Frame-generation testbed =========================================
    // The middle frame is produced here from the previous frame (m_prevView,
    // phase 0) and the current one (curView, phase 1) at phase t in (0,1).
    // Pluggable: `algo` selects the interpolation. Both write into m_outStore.
    // ======================================================================
    const uint32_t W = m_extent.width;
    const uint32_t H = m_extent.height;

    if (algo == AlgoMci) {
      // --- Motion-compensated interpolation (MCI) -------------------------
      // The ffmpeg "minterpolate" technique, reimplemented on the GPU: estimate
      // motion between prev and cur, then warp both toward phase t and blend.
      // 3 passes: coarse per-block flow -> dense per-pixel LK refine -> warp.
      const uint32_t flowW = ceilDiv(W, BlockSize);
      const uint32_t flowH = ceilDiv(H, BlockSize);

      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, m_csFlow);
      ctx->bindResourceSampler(FlowCur,  m_sampler);
      ctx->bindResourceSampler(FlowPrev, m_sampler);
      ctx->bindResourceView(FlowCur,  curView,     nullptr);
      ctx->bindResourceView(FlowPrev, m_prevView,  nullptr);
      ctx->bindResourceView(FlowOut,  m_flowStore, nullptr);

      FgFlowArgs fa;
      fa.fullW = int32_t(W); fa.fullH = int32_t(H);
      fa.flowW = int32_t(flowW); fa.flowH = int32_t(flowH);
      fa.block = int32_t(BlockSize); fa.radius = SearchRadius;
      ctx->pushConstants(0, sizeof(fa), &fa);
      ctx->dispatch(ceilDiv(flowW, 8), ceilDiv(flowH, 8), 1);

      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, m_csLk);
      ctx->bindResourceSampler(LkCur,  m_sampler);
      ctx->bindResourceSampler(LkPrev, m_sampler);
      ctx->bindResourceSampler(LkSeed, m_sampler);
      ctx->bindResourceView(LkCur,  curView,       nullptr);
      ctx->bindResourceView(LkPrev, m_prevView,    nullptr);
      ctx->bindResourceView(LkSeed, m_flowSampled, nullptr);
      ctx->bindResourceView(LkOut,  m_denseStore,  nullptr);

      // LK runs on the 1/MotionDiv-res dense grid; motion stays in full-res px.
      const uint32_t denseW = ceilDiv(W, MotionDiv);
      const uint32_t denseH = ceilDiv(H, MotionDiv);
      FgLkArgs la;
      la.fullW = int32_t(W); la.fullH = int32_t(H);
      la.outW  = int32_t(denseW); la.outH = int32_t(denseH);
      la.iters = LkIters; la.maxShiftPx = MaxShiftPx;
      ctx->pushConstants(0, sizeof(la), &la);
      ctx->dispatch(ceilDiv(denseW, 8), ceilDiv(denseH, 8), 1);

      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, m_csInterp);
      ctx->bindResourceSampler(InCur,  m_sampler);
      ctx->bindResourceSampler(InPrev, m_sampler);
      ctx->bindResourceSampler(InFlow, m_sampler);
      ctx->bindResourceView(InCur,  curView,        nullptr);
      ctx->bindResourceView(InPrev, m_prevView,     nullptr);
      ctx->bindResourceView(InFlow, m_denseSampled, nullptr);
      ctx->bindResourceView(InOut,  m_outStore,     nullptr);

      FgInterpArgs ia;
      ia.fullW = int32_t(W); ia.fullH = int32_t(H);
      ia.t = t; ia.maxShiftPx = MaxShiftPx;
      ctx->pushConstants(0, sizeof(ia), &ia);
      ctx->dispatch(ceilDiv(W, 8), ceilDiv(H, 8), 1);
    } else {
      // --- Crossfade (baseline) -------------------------------------------
      // out = mix(prev, cur, t). No motion tracking, so moving things ghost.
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, m_csBlend);
      ctx->bindResourceSampler(BlCur,  m_sampler);
      ctx->bindResourceSampler(BlPrev, m_sampler);
      ctx->bindResourceView(BlCur,  curView,    nullptr);
      ctx->bindResourceView(BlPrev, m_prevView, nullptr);
      ctx->bindResourceView(BlOut,  m_outStore, nullptr);

      FgBlendArgs ba;
      ba.fullW = int32_t(W); ba.fullH = int32_t(H);
      ba.t = t;
      ctx->pushConstants(0, sizeof(ba), &ba);
      ctx->dispatch(ceilDiv(W, 8), ceilDiv(H, 8), 1);
    }

    // The swap-chain blitter samples m_outSampled next; DxvkContext inserts the
    // storage-write -> shader-read barrier when it binds the image for that draw.
    return m_outSampled;
  }


  void DxvkFrameGen::storePrev(
          DxvkContext*        ctx,
    const Rc<DxvkImage>&      curImage) {
    ensureImages(curImage->info());

    VkImageSubresourceLayers sub;
    sub.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    sub.mipLevel       = 0;
    sub.baseArrayLayer = 0;
    sub.layerCount     = 1;

    ctx->copyImage(
      m_prevImage, sub, VkOffset3D { 0, 0, 0 },
      curImage,    sub, VkOffset3D { 0, 0, 0 },
      m_extent);

    m_hasPrev = true;
  }

}
