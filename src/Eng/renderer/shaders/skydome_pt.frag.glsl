#version 430 core

#pragma multi_compile _ NIGHT_TIME
#pragma multi_compile _ SUBSAMPLE

#ifndef SUBSAMPLE
#pragma dont_compile
#endif

#include "_fs_common.glsl"

#ifdef NIGHT_TIME
    #define IS_DAY_TIME 0
#else
    #define IS_DAY_TIME 1
#endif

#include "sky_pt_common.glsl"

LAYOUT_PARAMS uniform UniformParams {
    Params g_params;
};

layout(location = 0) in vec3 g_vtx_pos;

layout(location = LOC_OUT_COLOR) out vec4 g_out_color;

void main() {
#ifdef SUBSAMPLE
    // Mirrors skydome_phys@SUBSAMPLE: trace the rotating sub-position of this 4x4 block. No depth
    // test: the accumulation must hold valid sky under geometry so disocclusion starts from data.
    const uvec2 sub = 4u * uvec2(gl_FragCoord.xy) + g_params.sample_coord.xy;
    if (sub.x >= g_params.img_size.x || sub.y >= g_params.img_size.y) {
        g_out_color = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    const vec2 norm_uvs = (vec2(sub) + 0.5) * g_shrd_data.fren_res.zw;
    const vec3 view_dir_ws = normalize(TransformFromClipSpace(g_shrd_data.world_from_clip_no_translation,
                                                              vec4(2.0 * norm_uvs - 1.0, 0.0, 1.0)));
    // RNG seed = the fullres pixel this sample is meant for, so a pixel accumulates exactly the
    // sample sequence the fullres pass would trace at it (directions and streams), just amortized.
    const uvec2 seed = sub;
#else
    const vec3 view_dir_ws = normalize(g_vtx_pos);
    const uvec2 seed = uvec2(gl_FragCoord.xy);
#endif
    const vec3 ray_start = vec3(0.0, g_shrd_data.atmosphere.viewpoint_height, 0.0);

    pt_rng_t rng = PT_InitRng(seed, g_params.frame_index);
    const vec3 radiance = PT_Integrate(ray_start, view_dir_ws, PT_MediumMajorant(), rng);

    g_out_color = vec4(compress_hdr(g_shrd_data.env_col.xyz * radiance, g_shrd_data.cam_pos_and_exp.w), 1.0);
}
