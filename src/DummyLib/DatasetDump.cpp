#include "DatasetDump.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <algorithm>
#include <string>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

// Only TU that instantiates tinyexr (own unity group in DummyLib's CMakeLists). miniz isn't vendored,
// and stb's deflate/inflate is already linked, so TINYEXR_USE_STB_ZLIB covers ZIP-capable builds.
#define TINYEXR_IMPLEMENTATION
#define TINYEXR_USE_MINIZ 0
#define TINYEXR_USE_STB_ZLIB 1
#include <tinyexr/tinyexr.h>

namespace Dataset {
namespace {
// The dataset files are ordinary single-part scanline images (fp32 channels, no compression), written
// and read through tinyexr. ZIP is deliberately not used: uncompressed bytes need no predictor, so
// the files are openable by any EXR loader, not just this one.

// Exact source pixels recorded with each plane and re-read from the written file: averages are
// permutation-invariant, so they cannot prove the row layout
constexpr int PROBE_COUNT = 5;
struct probe_t {
    int x, y;
    float v[4];
};

std::vector<probe_t> CollectProbes(const image_source_t &src, const int channels, const bool flip_y) {
    const int xs[PROBE_COUNT] = { 0, src.w - 1, 0, src.w - 1, src.w / 2 };
    const int ys[PROBE_COUNT] = { 0, 0, src.h - 1, src.h - 1, src.h / 2 };

    std::vector<probe_t> probes;
    for (int i = 0; i < PROBE_COUNT; ++i) {
        // probe coordinates are file coordinates: file scanline y holds source row flip_y ? h-1-y : y
        const int src_y = flip_y ? src.h - 1 - ys[i] : ys[i];
        const float *const pixel = src.px[size_t(src.pitch) * src_y + xs[i]].v;
        probe_t probe{ xs[i], ys[i], {} };
        bool finite = true;
        for (int c = 0; c < channels; ++c) {
            probe.v[c] = pixel[c];
            finite = finite && std::isfinite(probe.v[c]);
        }
        if (finite) {  // "nan" in the JSON would break every reader of the metadata
            probes.push_back(probe);
        }
    }
    return probes;
}

// fp32 values survive the file bit-exactly, so probes only need a round-trip-relative tolerance
bool ProbeMatches(const float a, const float b) {
    if (!std::isfinite(a) || !std::isfinite(b)) {
        return std::isnan(a) == std::isnan(b) && std::isinf(a) == std::isinf(b);
    }
    return std::fabs(a - b) <= 1e-6f * std::max(1.0f, std::fabs(b));
}

// Reads the file back through the same loader the trainer uses and checks the probes landed at the
// coordinates they were taken from: catches row-stride, channel-order, flip and window mistakes that
// the per-plane statistics are blind to
bool VerifyPlane(std::string &out_error, const std::string &path, const image_source_t &src, const int channels,
                 const std::vector<probe_t> &probes) {
    image_t back;
    if (!ReadEXR(out_error, path, back)) {
        return false;
    }
    if (back.w != src.w || back.h != src.h) {
        out_error = path + ": read back " + std::to_string(back.w) + "x" + std::to_string(back.h) + ", expected "
                    + std::to_string(src.w) + "x" + std::to_string(src.h);
        return false;
    }
    for (const probe_t &probe : probes) {
        const Ray::color_rgba_t &px = back.px[size_t(probe.y) * back.w + probe.x];
        for (int c = 0; c < channels; ++c) {
            if (!ProbeMatches(probe.v[c], px.v[c])) {
                out_error = path + ": pixel (" + std::to_string(probe.x) + "," + std::to_string(probe.y) + ") ch"
                            + std::to_string(c) + " is " + std::to_string(px.v[c]) + ", expected "
                            + std::to_string(probe.v[c]);
                return false;
            }
        }
    }
    return true;
}

// A scanline block stores each channel's row contiguously in *alphabetical* channel order, and
// OpenEXR writers sort the chlist attribute the same way (real files read B,G,R), so emit that order:
// a reader that maps planes by index instead of name then still lands on the right color
struct exr_channel_t {
    const char *name;
    int src;  // component of the interleaved RGBA source
};
constexpr exr_channel_t ALL_CHANNELS[4] = { { "A", 3 }, { "B", 2 }, { "G", 1 }, { "R", 0 } };

struct exr_header_t : EXRHeader {
    exr_header_t() {
        InitEXRHeader(this);
    }
    ~exr_header_t() {
        FreeEXRHeader(this);
    }
};

struct exr_image_t : EXRImage {
    exr_image_t() {
        InitEXRImage(this);
    }
    ~exr_image_t() {
        FreeEXRImage(this);
    }
};

// Reports tinyexr's message (which the caller must release) and returns false
bool TinyEXRError(std::string &out_error, const int res, const char *tinyexr_error, const std::string &path) {
    if (res == TINYEXR_SUCCESS) {
        return true;
    }
    out_error = tinyexr_error ? tinyexr_error : "unknown tinyexr error";
    if (tinyexr_error) {
        FreeEXRErrorMessage(tinyexr_error);
    }
    out_error += " (" + path + ")";
    return false;
}
} // namespace

bool WriteEXR(std::string &out_error, const std::string &path, const image_source_t &src, const int channels,
              const bool flip_y) {
    if (!src.px || src.w <= 0 || src.h <= 0 || src.pitch < src.w || channels < 1 || channels > 4) {
        out_error = "invalid image source";
        return false;
    }

    exr_header_t header;
    exr_image_t image;

    // the last `channels` entries of ALL_CHANNELS: 1 -> "R", 2 -> "G","R", 3 -> "B","G","R",
    // 4 -> "A","B","G","R"
    const exr_channel_t *const chans = ALL_CHANNELS + (4 - channels);
    header.num_channels = channels;
    // InitEXRHeader + malloc leaves the 31-byte channel names uninitialized: garbage after the name
    // would be read as part of the channel list
    header.channels = static_cast<EXRChannelInfo *>(calloc(channels, sizeof(EXRChannelInfo)));
    header.pixel_types = static_cast<int *>(malloc(sizeof(int) * channels));
    header.requested_pixel_types = static_cast<int *>(malloc(sizeof(int) * channels));
    image.num_channels = channels;
    image.width = src.w;
    image.height = src.h;
    // calloc: num_channels is already set, so a failing allocation below runs the EXR destructor over
    // this array and any uninitialized pointer would be freed
    image.images = static_cast<unsigned char **>(calloc(channels, sizeof(unsigned char *)));

    bool ok = header.channels && header.pixel_types && header.requested_pixel_types && image.images;
    for (int c = 0; c < channels && ok; ++c) {
        snprintf(header.channels[c].name, sizeof(header.channels[c].name), "%s", chans[c].name);
        header.channels[c].pixel_type = TINYEXR_PIXELTYPE_FLOAT;
        header.channels[c].x_sampling = 1;
        header.channels[c].y_sampling = 1;
        header.channels[c].p_linear = 1;
        header.pixel_types[c] = TINYEXR_PIXELTYPE_FLOAT;
        header.requested_pixel_types[c] = TINYEXR_PIXELTYPE_FLOAT;
        image.images[c] = static_cast<unsigned char *>(malloc(sizeof(float) * size_t(src.w) * size_t(src.h)));
        ok = image.images[c] != nullptr;
    }
    if (!ok) {
        out_error = "out of memory";
        return false;
    }

    // dataWindow/displayWindow come from the image dimensions; the scalars below would otherwise be
    // written as the InitEXRHeader zeroes
    header.compression_type = TINYEXR_COMPRESSIONTYPE_NONE;
    header.line_order = 0 /* INCREASING_Y */;
    header.pixel_aspect_ratio = 1.0f;
    header.screen_window_center[0] = header.screen_window_center[1] = 0.0f;
    header.screen_window_width = 1.0f;

    // de-interleaved RGBA -> one fp32 plane per channel, in the alphabetical channel order above
    for (int y = 0; y < src.h; ++y) {
        const Ray::color_rgba_t *const src_row = src.px + size_t(src.pitch) * (flip_y ? (src.h - 1 - y) : y);
        for (int x = 0; x < src.w; ++x) {
            for (int c = 0; c < channels; ++c) {
                reinterpret_cast<float *>(image.images[c])[size_t(y) * src.w + x] = src_row[x].v[chans[c].src];
            }
        }
    }

    const char *tinyexr_error = nullptr;
    const int res = SaveEXRImageToFile(&image, &header, path.c_str(), &tinyexr_error);
    return TinyEXRError(out_error, res, tinyexr_error, path);
}

std::string FeaturePath(const std::string &dir, const std::string &tag, const int frame, const int samples,
                        const bool is_target, const char *feature, const char *unit) {
    char name[64];
    if (is_target) {
        snprintf(name, sizeof(name), "f%04d_ref.%s.exr", frame, feature);
    } else {
        snprintf(name, sizeof(name), "f%04d_%d%s.%s.exr", frame, samples, unit, feature);
    }
    return dir + "/" + tag + "/" + name;
}

namespace {
stats_t ComputeStats(const image_source_t &src, const int channels) {
    stats_t stats;
    const int color_channels = std::min(channels, 3);
    std::vector<double> sum(size_t(color_channels), 0.0);
    double asum = 0.0;

    stats.min = stats.max = src.px[0].v[0];
    stats.amin = stats.amax = channels >= 4 ? src.px[0].v[3] : 0.0f;

    for (int y = 0; y < src.h; ++y) {
        const Ray::color_rgba_t *const row = src.px + size_t(src.pitch) * y;
        for (int x = 0; x < src.w; ++x) {
            for (int c = 0; c < channels; ++c) {
                const float v = row[x].v[c];
                if (!std::isfinite(v)) {
                    ++stats.invalid;
                    continue;
                }
                if (c < color_channels) {
                    sum[size_t(c)] += v;
                    stats.min = std::min(stats.min, v);
                    stats.max = std::max(stats.max, v);
                } else {  // alpha: kept out of the color-channel sanity numbers on purpose
                    asum += v;
                    stats.amin = std::min(stats.amin, v);
                    stats.amax = std::max(stats.amax, v);
                }
            }
        }
    }

    double total = 0.0;
    for (const double s : sum) {
        total += s;
    }
    if (const size_t samples = size_t(src.w) * size_t(src.h) * size_t(color_channels); samples > 0) {
        stats.mean = float(total / double(samples));
        if (channels >= 4) {
            stats.amean = float(asum / double(size_t(src.w) * size_t(src.h)));
        }
    }
    return stats;
}

const char *RendererName(const frame_desc_t::renderer_e renderer) {
    return renderer == frame_desc_t::renderer_e::Realtime ? "realtime" : "path_tracer";
}

// Probe pixels of one dumped plane, keyed by feature so the file's geometry can be re-checked from
// outside the writer (see exr_check.py). Coordinates are file scanline coordinates.
struct plane_probes_t {
    std::string feature;
    int channels = 3;
    std::vector<probe_t> probes;
};

bool WriteMetadata(std::string &out_error, const frame_desc_t &desc, const std::vector<plane_probes_t> &plane_probes) {
    char file_name[16];
    snprintf(file_name, sizeof(file_name), "f%04d.json", desc.frame);
    const std::string path = desc.dir + "/" + desc.tag + "/" + file_name;

    std::string levels;
    for (size_t i = 0; i < desc.levels.size(); ++i) {
        levels += (i ? ", " : "") + std::to_string(desc.levels[i]);
    }

    std::ostringstream json;
    json.setf(std::ios::showpoint);
    json.precision(9);  // 6 default digits would round a 5-digit radiance to the hundreds
    json << "{\n"
         << "  \"scene\": \"" << desc.scene << "\",\n"
         << "  \"renderer\": \"" << RendererName(desc.renderer) << "\",\n"
         << "  \"frame\": " << desc.frame << ",\n"
         << "  \"width\": " << desc.width << ",\n"
         << "  \"height\": " << desc.height << ",\n"
         << "  \"levels\": [" << levels << "],\n"
         << "  \"level\": " << desc.level << ",\n"
         << "  \"samples\": " << desc.spp << ",\n"
         << "  \"accumulated\": " << desc.accumulated << ",\n"
         << "  \"target\": " << (size_t(desc.level) + 1 == desc.levels.size() ? "true" : "false") << ",\n"
         << "  \"exposure_ev\": " << desc.exposure << ",\n";

    if (desc.renderer == frame_desc_t::renderer_e::PathTracer) {
        json << "  \"spp\": " << desc.spp << ",\n"
             << "  \"spatial_cache\": " << (desc.spatial_cache ? "true" : "false") << ",\n"
             << "  \"plane_alpha\": \"4ch planes: hdr A = split-stream accumulation variance max(r,g,b) "
                "(reversible-tonemap space, 0.5*(p1-p2)^2), nrm A = primary hit distance (linear, 0 = miss)\",\n";
    } else {
        const auto &rt = desc.realtime;
        json << "  \"render_size\": [" << rt.render_w << ", " << rt.render_h << "],\n"
             << "  \"display_size\": [" << rt.display_w << ", " << rt.display_h << "],\n"
             << "  \"res_scale\": " << rt.res_scale << ",\n"
             << "  \"taa_mode\": " << rt.taa_mode << ",\n"
             << "  \"jitter_px\": [" << rt.jitter[0] << ", " << rt.jitter[1] << "],\n"
             << "  \"depth\": \"dilated NDC reversed Z, 1 = near\",\n"
             << "  \"velocity\": \"render-res texels/frame, +y = next image row, z = view-Z delta\",\n"
             << "  \"clip_range\": [" << rt.near_z << ", " << rt.far_z << "],\n";
    }

    json << "  \"planes\": [\n";
    for (size_t i = 0; i < plane_probes.size(); ++i) {
        const plane_probes_t &pp = plane_probes[i];
        json << "    { \"feature\": \"" << pp.feature << "\", \"channels\": " << pp.channels << ", \"probes\": [";
        for (size_t p = 0; p < pp.probes.size(); ++p) {
            const probe_t &probe = pp.probes[p];
            json << (p ? ", " : "") << "[" << probe.x << ", " << probe.y;
            for (int c = 0; c < pp.channels; ++c) {
                json << ", " << probe.v[c];
            }
            json << "]";
        }
        json << "] }" << (i + 1 < plane_probes.size() ? "," : "") << "\n";
    }
    json << "  ],\n";

    json << "  \"camera\": {\n"
         << "    \"origin\": [" << desc.cam_origin[0] << ", " << desc.cam_origin[1] << ", " << desc.cam_origin[2]
         << "],\n"
         << "    \"fwd\": [" << desc.cam_fwd[0] << ", " << desc.cam_fwd[1] << ", " << desc.cam_fwd[2] << "],\n"
         << "    \"up\": [" << desc.cam_up[0] << ", " << desc.cam_up[1] << ", " << desc.cam_up[2] << "],\n"
         << "    \"fov\": " << desc.fov << ",\n"
         << "    \"sensor_height\": " << desc.sensor_height << ",\n"
         << "    \"fstop\": " << desc.fstop << ",\n"
         << "    \"focus_distance\": " << desc.focus_distance << "\n"
         << "  }\n}\n";

    const std::string body = json.str();

    std::ofstream out_file(path, std::ios::binary);
    if (!out_file.good()) {
        out_error = "cannot open " + path;
        return false;
    }
    out_file.write(body.data(), std::streamsize(body.size()));
    out_file.close();

    if (!out_file.good()) {
        out_error = "write failed: " + path;
        return false;
    }
    return true;
}
} // namespace

bool WriteFrame(std::string &out_error, const frame_desc_t &desc, const std::vector<plane_t> &planes,
                std::vector<stats_t> &out_stats) {
    if (desc.levels.empty() || desc.level < 0 || size_t(desc.level) >= desc.levels.size()) {
        out_error = "invalid dump level";
        return false;
    }
    if (desc.width <= 0 || desc.height <= 0) {
        out_error = "invalid frame size";
        return false;
    }
    if (planes.empty()) {
        out_error = "no planes to dump";
        return false;
    }

    const std::string out_dir = desc.dir + "/" + desc.tag;
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    if (ec) {
        out_error = "cannot create " + out_dir + ": " + ec.message();
        return false;
    }

    const bool is_target = size_t(desc.level) + 1 == desc.levels.size();
    // "16spp" for accumulation steps, "8f" for rendered frames; the target is always "_ref"
    const char *const unit = desc.renderer == frame_desc_t::renderer_e::Realtime ? "f" : "spp";

    out_stats.clear();
    out_stats.reserve(planes.size());

    std::vector<plane_probes_t> plane_probes;
    plane_probes.reserve(planes.size());

    for (const plane_t &plane : planes) {
        if (!plane.src.px) {
            out_error = std::string("renderer returned no ") + plane.feature + " buffer";
            return false;
        }
        if (plane.src.pitch < plane.src.w || plane.channels < 1 || plane.channels > 4) {
            out_error = std::string("bad buffer layout for ") + plane.feature;
            return false;
        }

        const std::string path = FeaturePath(desc.dir, desc.tag, desc.frame, desc.spp, is_target, plane.feature, unit);
        if (!WriteEXR(out_error, path, plane.src, plane.channels, plane.flip_y)) {
            out_error += " (" + path + ")";
            return false;
        }
        plane_probes.push_back({ plane.feature, plane.channels, CollectProbes(plane.src, plane.channels, plane.flip_y) });
        if (!VerifyPlane(out_error, path, plane.src, plane.channels, plane_probes.back().probes)) {
            return false;
        }
        out_stats.push_back(ComputeStats(plane.src, plane.channels));
    }

    if (!WriteMetadata(out_error, desc, plane_probes)) {
        return false;
    }
    return true;
}

bool ReadEXR(std::string &out_error, const std::string &path, image_t &out) {
    exr_header_t header;
    exr_image_t image;

    EXRVersion version;
    const char *tinyexr_error = nullptr;
    if (!TinyEXRError(out_error, ParseEXRVersionFromFile(&version, path.c_str()), nullptr, path)) {
        return false;
    }
    if (!TinyEXRError(out_error, ParseEXRHeaderFromFile(&header, &version, path.c_str(), &tinyexr_error), tinyexr_error,
                      path)) {
        return false;
    }

    // half-channel files written by other tools are widened, so the trainer always sees fp32
    for (int c = 0; c < header.num_channels; ++c) {
        header.requested_pixel_types[c] = TINYEXR_PIXELTYPE_FLOAT;
    }
    if (!TinyEXRError(out_error, LoadEXRImageFromFile(&image, &header, path.c_str(), &tinyexr_error), tinyexr_error,
                      path)) {
        return false;
    }

    // Channels are looked up by name instead of index: writers store them alphabetically (B,G,R) and
    // foreign files can carry extra ones (Z)
    constexpr const char *const LOOKUP_NAMES[4] = { "R", "G", "B", "A" };
    int chan_of[4] = { -1, -1, -1, -1 };
    for (int c = 0; c < header.num_channels; ++c) {
        for (int i = 0; i < 4; ++i) {
            if (chan_of[i] < 0 && strcmp(header.channels[c].name, LOOKUP_NAMES[i]) == 0) {
                chan_of[i] = c;
            }
        }
    }
    if (chan_of[0] < 0) {
        out_error = "no \"R\" channel in " + path;
        return false;
    }
    out.has_alpha = chan_of[3] >= 0;  // 4-ch dumps (hdr alpha = variance) vs older 3-ch sets

    out.w = image.width;
    out.h = image.height;
    out.px.assign(size_t(out.w) * size_t(out.h), Ray::color_rgba_t{});

    for (int i = 0; i < 4; ++i) {
        const int c = chan_of[i];
        if (c < 0) {
            if (i == 3) {  // files without an alpha channel read as opaque
                for (Ray::color_rgba_t &px : out.px) {
                    px.v[3] = 1.0f;
                }
            }
            continue;
        }
        if (header.pixel_types[c] != TINYEXR_PIXELTYPE_FLOAT) {
            out_error = std::string(LOOKUP_NAMES[i]) + " channel of " + path + " is not fp32";
            return false;
        }
        const float *const plane = reinterpret_cast<const float *>(image.images[c]);
        for (size_t p = 0; p < out.px.size(); ++p) {
            out.px[p].v[i] = plane[p];
            if (i < 3) {
                out.px[p].v[3] = 1.0f;
            }
        }
    }
    return true;
}

bool SaveEXR(std::string &out_error, const std::string &path, const image_t &img) {
    if (img.px.empty() || img.w <= 0 || img.h <= 0) {
        out_error = "empty image";
        return false;
    }
    image_source_t src;
    src.px = img.px.data();
    src.pitch = img.w;
    src.w = img.w;
    src.h = img.h;
    return WriteEXR(out_error, path, src, 3, false);
}
} // namespace Dataset

#undef TINYEXR_IMPLEMENTATION
#undef TINYEXR_USE_MINIZ
#undef TINYEXR_USE_STB_ZLIB
