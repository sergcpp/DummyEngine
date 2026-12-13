#pragma once

#include <optional>
#include <string_view>

#include <Eng/ViewerBase.h>

#if defined(__ANDROID__)
const char ASSETS_BASE_PATH[] = "assets";
#else
const char ASSETS_BASE_PATH[] = "assets_pc";
#endif

class ILog;

namespace Eng {
struct assets_context_t;
struct asset_output_t;
class CmdlineUI;
class SceneManager;
class PhysicsManager;
class DebugFrameUI;
} // namespace Eng

namespace Ray {
class ILog;
};

namespace Ren {
template <typename T, size_t Alignment> class aligned_allocator;
template <typename T, typename Allocator> class SmallVectorImpl;
} // namespace Ren

namespace Sys {
class ThreadWorker;
}

class Dictionary;
class FontStorage;

enum class eGfxPreset { Medium, High, Ultra };

struct AppParams {
    std::string scene_name = "scenes/mat_test.json";
    std::string device_name;
    std::string ref_name;
    std::vector<double> psnr{0.0};
    bool novsync = false;
    bool nohwrt = false;
    bool nosubgroup = false;
    bool pt = false;
    bool pt_denoise = true;
    bool pt_cpu = false;
    bool postprocess = true;
    bool fog = true;
    bool freeze_sky = false;
    bool noshow = false;
    int pt_max_samples = 128;
    int pt_max_diff_depth = 4;
    int pt_max_spec_depth = 8;
    int pt_max_refr_depth = 8;
    int pt_max_transp_depth = 8;
    int pt_max_total_depth = 8;
    float pt_clamp_direct = 0.0f;
    float pt_clamp_indirect = 0.0f;
    std::optional<float> exposure;
    std::optional<int> cam_path;
    /// Denoiser training dataset output (see unet_training_plan.md): empty dump_dir disables it
    std::string dump_dir;
    std::string dump_tag;                      ///< Dataset subdirectory, defaults to the scene name
    std::vector<int> dump_spp;                 ///< Sample counts to dump; the highest one is the target
    bool dump_rt = false;                      ///< Capture the realtime renderer instead of the path tracer
    int dump_frames = 0;                       ///< Realtime take length in frames, 0 = full accumulation
    eGfxPreset gfx_preset = eGfxPreset::High;
    // Startup console commands (--cmd), applied after the preset/scene settings
    std::vector<std::string> commands;
    float res_scale = 1.5f;
    int tex_budget = 2048;
    float sun_dir[3] = {};
#ifndef NDEBUG
    int validation_level = 1;
#else
    int validation_level = 0;
#endif
};

class Viewer : public Eng::ViewerBase {
    ILog *log_ = nullptr;
    std::unique_ptr<FontStorage> font_storage_;
    std::unique_ptr<Eng::CmdlineUI> cmdline_ui_;
    std::unique_ptr<Eng::DebugFrameUI> debug_ui_;
    std::unique_ptr<Dictionary> dictionary_;

  public:
    AppParams app_params = {};

    Viewer(int w, int h, const AppParams &app_params, ILog *log);
    ~Viewer();

    FontStorage *font_storage() { return font_storage_.get(); }
    Eng::CmdlineUI *cmdline_ui() { return cmdline_ui_.get(); }
    Eng::DebugFrameUI *debug_ui() { return debug_ui_.get(); }
    Dictionary *dictionary() { return dictionary_.get(); }
    Ray::ILog *ray_log();

    void Frame() override;

    static void PrepareAssets(std::string_view platform = "all");
    static bool
    HConvTEIToDict(Eng::assets_context_t &ctx, const char *in_file, const char *out_file,
                   Ren::SmallVectorImpl<std::string, Ren::aligned_allocator<std::string, alignof(std::string)>> &,
                   Ren::SmallVectorImpl<Eng::asset_output_t, Ren::aligned_allocator<Eng::asset_output_t, 8>> &);
};
