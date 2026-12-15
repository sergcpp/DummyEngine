#pragma once

#include "../Renderer_Structs.h"
#include "../framegraph/FgNode.h"

namespace Eng {
class PrimDraw;
struct view_state_t;
class ShaderLoader;

class ExSkydomeCube final : public FgExecutor {
  public:
    struct Args {
        FgBufROHandle shared_data;
        FgImgROHandle transmittance_lut;
        FgImgROHandle multiscatter_lut;
        FgImgROHandle moon;
        FgImgROHandle weather;
        FgImgROHandle cirrus;
        FgImgROHandle curl;
        FgImgROHandle noise3d;
        FgImgROHandle tcbn;

        FgImgROHandle clouds_shadow_b0;
        FgImgROHandle clouds_shadow_b1234;

        FgImgRWHandle color;
    };

    ExSkydomeCube(PrimDraw &prim_draw, const view_state_t *view_state, const Args *args)
        : prim_draw_(prim_draw), view_state_(view_state), args_(args) {}

    void Execute(const FgContext &fg) override;

  private:
    PrimDraw &prim_draw_;
    bool initialized_ = false;
    uint32_t generation_ = 0xffffffff, generation_in_progress_ = 0xffffffff;
    int last_updated_faceq_ = 23;

    // temp data (valid only between Setup and Execute calls)
    const view_state_t *view_state_ = nullptr;
    const Args *args_ = nullptr;

    // lazily initialized data
    Ren::ProgramHandle prog_skydome_phys_[2];
    Ren::PipelineHandle pi_skydome_downsample_;

    void LazyInit(const FgContext &fg);
};

class ExSkydomeScreen final : public FgExecutor {
  public:
    struct Args {
        eSkyQuality sky_quality = eSkyQuality::Medium;

        // xyz: background color multiplier, w: background map rotation (cubemap background draw)
        Ren::Vec4f back_col_rot;

        FgBufROHandle shared_data;
        FgBufROHandle pmj_samples;
        FgImgROHandle env;
        struct {
            FgImgROHandle transmittance_lut;
            FgImgROHandle multiscatter_lut;
            FgImgROHandle moon;
            FgImgROHandle weather;
            FgImgROHandle cirrus;
            FgImgROHandle curl;
            FgImgROHandle noise3d;
            FgImgROHandle tcbn;

            FgImgROHandle clouds_shadow_b0;
            FgImgROHandle clouds_shadow_b1234;
        } phys;

        FgImgROHandle depth_ro;
        FgImgRWHandle depth_rw;
        FgImgRWHandle color;
    };

    ExSkydomeScreen(PrimDraw &prim_draw, const view_state_t *view_state, const Args *args)
        : prim_draw_(prim_draw), view_state_(view_state), args_(args) {}

    void Execute(const FgContext &fg) override;

    static bool is_night_time(const Ren::Vec3f &sun_dir);
    static Ren::Vec2u sample_pos(int frame_index);

  private:
    PrimDraw &prim_draw_;
    bool initialized_ = false;

    // temp data (valid only between Setup and Execute calls)
    const view_state_t *view_state_ = nullptr;
    const Args *args_ = nullptr;

    // lazily initialized data
    Ren::ProgramHandle prog_skydome_simple_, prog_skydome_phys_[2][2];
    // Path-traced validation programs: day/night permutations, ratio-tracked sun transmittance
    Ren::ProgramHandle prog_skydome_pt_[2];

    void LazyInit(const FgContext &fg);
};
} // namespace Eng