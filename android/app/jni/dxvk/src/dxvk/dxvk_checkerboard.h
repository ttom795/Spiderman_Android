#pragma once

#include "../dxvk/dxvk_device.h"
#include "../dxvk/dxvk_context.h"

namespace dxvk {

  /**
   * \brief Checkerboard (alternate-row) reconstruction (port add-on)
   *
   * The D3D9 layer renders back-buffer sized targets at half height, with 3D
   * draws shifted so alternate frames cover the even and odd screen rows
   * (d3d9.checkerboard). weave() builds the full-height frame from this frame
   * and the previous one (dxvk_cb_weave.comp); the result is what gets
   * presented (and what frame generation interpolates).
   */
  class DxvkCheckerboard : public RcObject {

  public:

    DxvkCheckerboard(const Rc<DxvkDevice>& device);
    ~DxvkCheckerboard();

    /**
     * \brief Weaves \p curImage (half height, row set \p parity) with the
     * previous frame into the full-height output, then keeps \p curImage as
     * the previous frame. Returns the output (sampled view).
     */
    Rc<DxvkImageView> weave(
            DxvkContext*        ctx,
      const Rc<DxvkImageView>&  curView,
            uint32_t            parity);

    /**
     * \brief Creates the images for a back buffer like \p srcInfo (call on the
     * recording thread before weave is emitted) and returns the output view.
     */
    Rc<DxvkImageView> prepare(const DxvkImageCreateInfo& srcInfo) {
      ensureImages(srcInfo);
      return m_outSampled;
    }

    const Rc<DxvkImage>& outImage() const { return m_outImage; }

  private:

    enum Bind : uint32_t { BCur = 0, BPrev = 1, BOut = 2 };

    Rc<DxvkDevice>    m_device;
    Rc<DxvkShader>    m_cs;
    Rc<DxvkSampler>   m_sampler;

    Rc<DxvkImage>     m_prevImage[2];
    Rc<DxvkImageView> m_prevView[2];
    uint32_t          m_prevIdx = 0;     // which m_prevImage holds last frame
    bool              m_hasPrev = false;

    Rc<DxvkImage>     m_outImage;
    Rc<DxvkImageView> m_outStore;
    Rc<DxvkImageView> m_outSampled;

    VkExtent3D        m_extent = { 0, 0, 0 };
    VkFormat          m_format = VK_FORMAT_UNDEFINED;

    void ensureImages(const DxvkImageCreateInfo& srcInfo);

  };

}
