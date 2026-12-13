#pragma once

#include <Ren/ImageParams.h>

#include "../capture.h"
#include "../framegraph/FgNode.h"

namespace Eng {
struct view_state_t;
struct DrawList;

/// Copies the frame's internal buffers into host-visible readback buffers and turns the copies that
/// were queued in the previous backend frames into FrameCapture::Latest().
class ExCaptureFrame final : public FgExecutor {
  public:
    struct Source {
        FgImgROHandle image;
        FgBufRWHandle readback;
        FrameCapture::Plane plane;
        Ren::eFormat format;
        int bytes_per_px;
        int w = 0, h = 0, pitch = 0;
    };

    struct Args {
        Source src[FrameCapture::PLANE_COUNT];
        int count = 0;
    };

    ExCaptureFrame(const DrawList **p_list, view_state_t *view_state, FrameCapture *capture, const Args *args);

    void Execute(const FgContext &fg) override;

  private:
    const DrawList **p_list_ = nullptr;
    view_state_t *view_state_ = nullptr;
    FrameCapture *capture_ = nullptr;
    const Args *args_ = nullptr;
};
} // namespace Eng
