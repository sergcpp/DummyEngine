#pragma once

#include <cstdint>
#include <vector>

#include <Ren/Common.h>

/**
  @file capture.h
*/

namespace Eng {
/// CPU-side copy of the renderer's internal per-frame buffers (HDR color, G-buffer, depth, motion
/// vectors), used to build training/analysis datasets. The GPU copies are queued by the CAPTURE
/// FRAME framegraph node and land one backend frame later, so a frame that is rendered in frame N
/// is readable by the application from frame N+1 on.
class FrameCapture {
  public:
    enum Plane {
        PLANE_COLOR = 0, ///< HDR color at render resolution, before the temporal resolve
        PLANE_ALBEDO,    ///< G-buffer base color
        PLANE_NORMAL,    ///< G-buffer world-space normal + roughness
        PLANE_DEPTH,     ///< Linear (dilated) depth at render resolution
        PLANE_VELOCITY,  ///< Motion vectors in ren_res texels/frame
        PLANE_COUNT
    };

    /// Decoded contents of one rendered frame. Every plane is RGBA float, `pitch` pixels per row.
    struct Frame {
        int engine_frame = -1; ///< `view_state_t::frame_index` the data was rendered in
        int width = 0, height = 0, pitch = 0;
        float jitter[2] = {};  ///< Sub-pixel projection offset in render-res pixels
        const float *plane[PLANE_COUNT] = {};

        bool valid() const { return engine_frame >= 0; }
    };

    /// Requests capture of the internal buffers matching `plane_mask` (FrameCapture::Plane bits).
    /// Changing the mask changes the framegraph, so the caller has to invalidate it.
    void Enable(const int plane_mask) {
        plane_mask_ = plane_mask;
        captured_ = 0;
        frame_ = Frame{};
        // Slots still hold the previous take's frame numbers; without this a stale slot would be
        // harvested as a valid (but empty) frame at the start of the next take
        for (Meta &m : meta_)
            m = Meta{};
    }
    void Disable() {
        plane_mask_ = 0;
        frame_ = Frame{};
    }

    static const char *PlaneName(const Plane plane) {
        switch (plane) {
        case PLANE_COLOR: return "color";
        case PLANE_ALBEDO: return "albedo";
        case PLANE_NORMAL: return "normal";
        case PLANE_DEPTH: return "depth";
        case PLANE_VELOCITY: return "velocity";
        default: return "unknown";
        }
    }

    [[nodiscard]] bool Enabled() const { return plane_mask_ != 0; }
    [[nodiscard]] int PlaneMask() const { return plane_mask_; }
    [[nodiscard]] int CapturedCount() const { return captured_; }

    /// Most recently landed frame; valid until the next one lands
    [[nodiscard]] const Frame &Latest() const { return frame_; }

    // Used by the capture executor: staging memory for the decoded planes and the per-slot copy
    // metadata (which engine frame went into which readback-buffer slot)
    struct Meta {
        int engine_frame = -1;
        float jitter[2] = {};
    };

    std::vector<float> &Staging(const Plane plane) { return staging_[plane]; }
    void RecordMeta(const int slot, const Meta &meta) { meta_[slot] = meta; }
    [[nodiscard]] const Meta &MetaAt(const int slot) const { return meta_[slot]; }

    void Store(Frame &&frame) {
        frame_ = std::move(frame);
        ++captured_;
    }

  private:
    int plane_mask_ = 0;
    int captured_ = 0;
    Frame frame_{};
    std::vector<float> staging_[PLANE_COUNT];
    Meta meta_[Ren::MaxFramesInFlight];
};
} // namespace Eng
