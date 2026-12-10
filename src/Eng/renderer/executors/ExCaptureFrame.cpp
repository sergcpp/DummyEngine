#include "ExCaptureFrame.h"

#include <cmath>
#include <cstring>

#include <Ren/Context.h>

#include "../Renderer_DrawList.h"
#include "../Renderer_Structs.h"
#include "../framegraph/FgBuilder.h"

namespace {
float BitsToFloat(const uint32_t bits) {
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float HalfToFloat(const uint16_t half) {
    const uint32_t sign = uint32_t(half >> 15) << 31;
    uint32_t exp = (half >> 10) & 0x1Fu;
    uint32_t mantissa = half & 0x3FFu;

    if (exp == 0) {
        if (mantissa == 0)
            return BitsToFloat(sign);
        exp = 127u - 15u + 1u;
        while ((mantissa & 0x400u) == 0) {
            mantissa <<= 1;
            --exp;
        }
        mantissa &= 0x3FFu;
        return BitsToFloat(sign | (exp << 23) | (mantissa << 13));
    }
    if (exp == 31u)
        return BitsToFloat(sign | 0x7F800000u | (mantissa << 13));
    return BitsToFloat(sign | ((exp + 127u - 15u) << 23) | (mantissa << 13));
}

// Inverse of PackUnitVector()/UnpackUnitVector() in shaders/_common.glsl
void OctDecode(const float u, const float v, float *out) {
    const float tx = 2.0f * u - 1.0f;
    const float ty = 2.0f * v - 1.0f;

    float nx = tx, ny = ty, nz = 1.0f - std::abs(tx) - std::abs(ty);
    const float a = std::min(std::max(-nz, 0.0f), 1.0f);
    nx += nx >= 0.0f ? -a : a;
    ny += ny >= 0.0f ? -a : a;

    const float inv_len = 1.0f / std::sqrt(nx * nx + ny * ny + nz * nz);
    out[0] = nx * inv_len;
    out[1] = ny * inv_len;
    out[2] = nz * inv_len;
}

size_t FrameBytes(const Eng::ExCaptureFrame::Source &src) {
    return size_t(src.pitch) * size_t(src.h) * size_t(src.bytes_per_px);
}

void DecodePlane(float *const dst, const uint8_t *const src, const Eng::ExCaptureFrame::Source &desc) {
    const size_t pixels = size_t(desc.w) * size_t(desc.h);

    switch (desc.format) {
    case Ren::eFormat::RGBA16F:
        for (size_t p = 0; p < pixels; ++p) {
            const uint16_t *const px = reinterpret_cast<const uint16_t *>(src) + p * 4;
            for (int c = 0; c < 4; ++c)
                dst[p * 4 + c] = HalfToFloat(px[c]);
        }
        break;

    case Ren::eFormat::RGBA8:
        for (size_t p = 0; p < pixels; ++p) {
            for (int c = 0; c < 4; ++c)
                dst[p * 4 + c] = src[p * 4 + c] * (1.0f / 255.0f);
        }
        break;

    case Ren::eFormat::R32F:
        for (size_t p = 0; p < pixels; ++p) {
            const float *const px = reinterpret_cast<const float *>(src) + p;
            dst[p * 4 + 0] = px[0];
            dst[p * 4 + 1] = dst[p * 4 + 2] = dst[p * 4 + 3] = 0.0f;
        }
        break;

    case Ren::eFormat::R32UI: {
        // G-buffer normal: 12+12 oct-packed bits, 8 roughness bits, world space
        const bool packed_normal = desc.plane == Eng::FrameCapture::PLANE_NORMAL;
        for (size_t p = 0; p < pixels; ++p) {
            const uint32_t bits = reinterpret_cast<const uint32_t *>(src)[p];
            if (packed_normal) {
                float normal[3];
                OctDecode(float((bits >> 20) & 0xFFFu) / 4095.0f, float((bits >> 8) & 0xFFFu) / 4095.0f, normal);
                dst[p * 4 + 0] = normal[0];
                dst[p * 4 + 1] = normal[1];
                dst[p * 4 + 2] = normal[2];
                dst[p * 4 + 3] = float(bits & 0xFFu) / 255.0f;
            } else {
                dst[p * 4 + 0] = BitsToFloat(bits);
                dst[p * 4 + 1] = dst[p * 4 + 2] = dst[p * 4 + 3] = 0.0f;
            }
        }
        break;
    }

    default:
        break;
    }
}
} // namespace

Eng::ExCaptureFrame::ExCaptureFrame(const DrawList **p_list, view_state_t *view_state, FrameCapture *capture,
                                   const Args *args)
    : p_list_(p_list), view_state_(view_state), capture_(capture), args_(args) {}

void Eng::ExCaptureFrame::Execute(const FgContext &fg) {
    const int slot = fg.backend_frame();

    // Harvest the copies queued Ren::MaxFramesInFlight frames ago: the application-side wait for
    // this frame's fence already retired them, so the mapped memory holds their result
    FrameCapture::Frame frame;
    const FrameCapture::Meta &landed = capture_->MetaAt(slot);
    if (landed.engine_frame >= 0) {
        frame.engine_frame = landed.engine_frame;
        frame.jitter[0] = landed.jitter[0];
        frame.jitter[1] = landed.jitter[1];

        for (int i = 0; i < args_->count; ++i) {
            const Source &src = args_->src[i];

            const Ren::BufferRWHandle buf = fg.AccessRWBuffer(src.readback);
            const uint8_t *const mapped = fg.ren_ctx().MapBuffer(buf);
            if (mapped) {
                std::vector<float> &staging = capture_->Staging(src.plane);
                staging.resize(size_t(src.pitch) * size_t(src.h) * 4);

                frame.width = src.w;
                frame.height = src.h;
                frame.pitch = src.pitch;

                DecodePlane(staging.data(), mapped + size_t(slot) * FrameBytes(src), src);

#if defined(REN_GL_BACKEND)
                if (src.plane == FrameCapture::PLANE_VELOCITY) {
                    // fillz stores motion in GL's y-up NDC; the capture convention follows image rows
                    for (size_t p = 0; p * 4 < staging.size(); ++p)
                        staging[p * 4 + 1] = -staging[p * 4 + 1];
                }
#endif
                frame.plane[src.plane] = staging.data();
            }
            fg.ren_ctx().UnmapBuffer(buf);
        }
    }
    capture_->Store(std::move(frame));

    // Record what the copy of this frame contains, then queue it
    FrameCapture::Meta meta;
    meta.engine_frame = view_state_->frame_index;
    if (p_list_ && *p_list_) {
        const Ren::Vec2f px_offset = (*p_list_)->draw_cam.px_offset();
        meta.jitter[0] = px_offset[0] * float(view_state_->ren_res[0]);
        meta.jitter[1] = px_offset[1] * float(view_state_->ren_res[1]);
    }
    capture_->RecordMeta(slot, meta);

    for (int i = 0; i < args_->count; ++i) {
        const Source &src = args_->src[i];

        const Ren::ImageROHandle img = fg.AccessROImage(src.image);
        const Ren::BufferRWHandle buf = fg.AccessRWBuffer(src.readback);

        fg.ren_ctx().CmdCopyImageToBuffer(img, buf, fg.cmd_buf(), uint32_t(uint64_t(slot) * FrameBytes(src)));
    }
}
