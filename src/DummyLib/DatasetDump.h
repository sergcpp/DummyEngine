#pragma once

#include <string>
#include <vector>

#include <Ray/Types.h>

/**
  @file DatasetDump.h
*/

/// Float EXR output for the training dataset: the oidn denoiser planes from the path tracer and the
/// per-frame realtime buffers for the temporal-upscaler (see unet_training_plan.md)
namespace Dataset {
/// Typed pixel source, as returned by Ray::RendererBase::get_raw_pixels_ref / get_aux_pixels_ref or by
/// an Eng frame-texture readback. Typed on purpose: `pitch` counts pixels, so a float offset cannot be
/// mistaken for a row stride
struct image_source_t {
    const Ray::color_rgba_t *px = nullptr;
    int pitch = 0; ///< Row stride in *pixels* (the Ray / Eng convention)
    int w = 0, h = 0;
};

/// Writes an fp32, uncompressed EXR with 1..4 channels ("R" / "G","R" / "B","G","R" / "A","B","G","R"), taken
/// from the leading channels of `src`. File scanline 0 is row 0 of `src` unless `flip_y`.
bool WriteEXR(std::string &out_error, const std::string &path, const image_source_t &src, int channels,
              bool flip_y = false);

/// Builds `<dir>/<tag>/f<frame>_<N>spp.<feature>.exr`, or `..._ref.<feature>.exr` for `is_target`.
/// The loaders take the sorted-last name of a group as the training target, so the highest sample
/// count must use the "_ref" suffix ('r' sorts after digits).
std::string FeaturePath(const std::string &dir, const std::string &tag, int frame, int samples, bool is_target,
                        const char *feature, const char *unit = "spp");

/// Pixel statistics of one dumped plane, logged after every frame: black or empty buffers are the
/// most likely way to catch a broken export before a training run starts on it. min/mean/max cover the
/// leading color channels; the alpha channel of 4-channel planes gets its own fields (a depth or
/// variance alpha must not pollute the color-channel sanity numbers).
struct stats_t {
    float min = 0.0f, mean = 0.0f, max = 0.0f;
    int invalid = 0; ///< Non-finite channel values
    float amin = 0.0f, amean = 0.0f, amax = 0.0f; ///< Set when the plane carries an alpha channel
};

/// One dumped channel group of a frame. `feature` is the file-name part (`hdr`, `alb`, `nrm`, `dep`,
/// `vel`), `channels` how many of the source's RGBA channels it uses (PT dumps: `hdr` 4 with
/// alpha = split-stream variance, `nrm` 4 with alpha = primary hit depth).
struct plane_t {
    image_source_t src;
    const char *feature = "";
    int channels = 3;
    bool flip_y = false;  ///< Source rows are bottom-up (the GL backend reads textures back flipped)
};

/// Frame identity + the settings and camera pose recorded into `f<frame>.json`. The path-tracer and
/// realtime fields are both optional: `renderer` says which set a dump was produced with.
struct frame_desc_t {
    std::string dir, tag, scene;
    std::vector<int> levels; ///< Ascending sample/frame counts; the last one is the training target
    int frame = 0;
    int level = 0;           ///< Index into `levels` being dumped
    int spp = 0;             ///< Sample count of this level, used for the file name
    int accumulated = 0;     ///< Samples actually accumulated in `planes`
    int width = 0, height = 0;
    float exposure = 0.0f;   ///< EV applied by the renderer (Ray camera exposure)
    bool spatial_cache = false;
    float cam_origin[3] = {}, cam_fwd[3] = {}, cam_up[3] = {};
    float fov = 0.0f, sensor_height = 0.0f, fstop = 0.0f, focus_distance = 0.0f;

    enum class renderer_e { PathTracer, Realtime };
    renderer_e renderer = renderer_e::PathTracer;

    // Realtime (Eng) capture: the render/display resolution pair, the sub-pixel jitter that frame was
    // rendered with and the clip range the depth planes were written with. Captured velocity is in
    // render-res texels/frame with +y pointing at later image rows, z = view-space Z delta.
    struct realtime_t {
        int render_w = 0, render_h = 0;
        int display_w = 0, display_h = 0;
        float res_scale = 1.0f;
        float jitter[2] = {};  ///< Projection offset in render-res pixels
        int taa_mode = 0;
        float near_z = 0.0f, far_z = 0.0f;
    } realtime;
};

/// Writes one EXR per entry of `planes` (`f<frame>_<level>.<feature>.exr`) + `f<frame>.json`,
/// creating the output directory; `out_stats` is resized to match `planes`
bool WriteFrame(std::string &out_error, const frame_desc_t &desc, const std::vector<plane_t> &planes,
                std::vector<stats_t> &out_stats);

/// fp32 image, interleaved RGBA with pitch == w - exactly the layout the UNet kernels consume
struct image_t {
    std::vector<Ray::color_rgba_t> px;
    int w = 0, h = 0;
    bool has_alpha = false;  ///< the file carried an "A" channel (else the alpha slot stays 1)

    [[nodiscard]] bool empty() const { return px.empty(); }
};

/// Loads an EXR (any channel count/pixel type) into RGBA: the "R","G","B" planes are matched **by name**
/// (so files that order them differently or carry extra Z channels still land in the right color
/// slots), missing channels stay 0. "A" loads into the alpha slot when present, else alpha is 1.
/// HALF channels are widened to float on load.
bool ReadEXR(std::string &out_error, const std::string &path, image_t &out);

/// Writes R,G,B fp32 uncompressed: the trainer's debug/output counterpart of WriteEXR
bool SaveEXR(std::string &out_error, const std::string &path, const image_t &img);
} // namespace Dataset
