#pragma once

#include "../dxvk/dxvk_device.h"
#include "../dxvk/dxvk_context.h"

namespace dxvk {

  /**
   * \brief Frame generation (experimental)
   *
   * Port add-on: builds interpolated frames between two consecutive rendered
   * frames (optical-flow warp + blend) so they can be presented in-between the
   * real ones, raising the presented frame rate. Two compute passes: a coarse
   * per-block optical flow (dxvk_fg_flow) then a warp/blend (dxvk_fg_interp).
   * Off by default (dxvk.frameGeneration = 0); driven by D3D9SwapChainEx.
   */
  class DxvkFrameGen : public RcObject {

  public:

    DxvkFrameGen(const Rc<DxvkDevice>& device);
    ~DxvkFrameGen();

    /** True once a previous frame has been captured (storePrev called). */
    bool hasPrev() const { return m_hasPrev; }

    /** Drop the stored previous frame (on a scene cut / swap-chain resize). */
    void reset() { m_hasPrev = false; }

    /**
     * \brief Builds one interpolated frame.
     *
     * Interpolates between the stored previous frame (phase 0) and \p curView
     * (phase 1) at phase \p t in (0,1). Returns a sampled view of the generated
     * image, ready to hand to the swap-chain blitter, or nullptr if no previous
     * frame is available yet.
     */
    /** Interpolation algorithm selector for generate(). */
    enum Algo : int32_t { AlgoCrossfade = 0, AlgoMci = 1 };

    Rc<DxvkImageView> generate(
            DxvkContext*        ctx,
      const Rc<DxvkImageView>&  curView,
            float               t,
            int32_t             algo);

    /**
     * \brief Captures \p curImage as the previous frame for next time.
     * Call once per real presented frame.
     */
    void storePrev(
            DxvkContext*        ctx,
      const Rc<DxvkImage>&      curImage);

  private:

    enum FlowBind : uint32_t { FlowCur = 0, FlowPrev = 1, FlowOut = 2 };
    enum LkBind : uint32_t { LkCur = 0, LkPrev = 1, LkSeed = 2, LkOut = 3 };
    enum InterpBind : uint32_t { InCur = 0, InPrev = 1, InFlow = 2, InOut = 3 };
    enum BlendBind  : uint32_t { BlCur = 0, BlPrev = 1, BlOut = 2 };

    // Coarse flow texture resolution: one seed vector per BlockSize x BlockSize
    // pixels. The LK pass then refines this to a per-pixel dense field.
    static constexpr uint32_t BlockSize   = 16;    // kept large: more context disambiguates
                                                   // repetitive textures (finer vectors come
                                                   // from the two-stage search, not tiny blocks)
    static constexpr int32_t  SearchRadius = 24;   // px, previous-frame search window
    static constexpr float    MaxShiftPx   = 28.f; // clamp on warp magnitude (tightened from 64)
    static constexpr int32_t  LkIters      = 4;    // dense refine iterations (trimmed 6->4 for cost)
    static constexpr uint32_t MotionDiv    = 2;    // LK/dense field runs at 1/MotionDiv res (cost);
                                                   // interp upsamples it bilinearly

    Rc<DxvkDevice>    m_device;

    Rc<DxvkShader>    m_csFlow;
    Rc<DxvkShader>    m_csLk;
    Rc<DxvkShader>    m_csInterp;
    Rc<DxvkShader>    m_csBlend;
    Rc<DxvkSampler>   m_sampler;

    Rc<DxvkImage>     m_prevImage;
    Rc<DxvkImageView> m_prevView;     // sampled

    Rc<DxvkImage>     m_flowImage;
    Rc<DxvkImageView> m_flowStore;    // storage (coarse flow write)
    Rc<DxvkImageView> m_flowSampled;  // sampled (LK seed read)

    Rc<DxvkImage>     m_denseImage;   // full-res per-pixel motion field
    Rc<DxvkImageView> m_denseStore;   // storage (LK write)
    Rc<DxvkImageView> m_denseSampled; // sampled (interp read)

    Rc<DxvkImage>     m_outImage;
    Rc<DxvkImageView> m_outStore;     // storage (interp write)
    Rc<DxvkImageView> m_outSampled;   // sampled (present read)

    VkExtent3D        m_extent = { 0, 0, 0 };
    VkFormat          m_format = VK_FORMAT_UNDEFINED;
    bool              m_hasPrev = false;

    void createShaders();
    void createSampler();
    void ensureImages(const DxvkImageCreateInfo& srcInfo);

  };

}
