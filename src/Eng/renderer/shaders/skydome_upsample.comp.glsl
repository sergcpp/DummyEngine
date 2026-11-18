#version 430 core

#pragma multi_compile _ ACCUM

#include "_cs_common.glsl"
#include "taa_common.glsl"
#include "skydome_interface.h"

layout (binding = BIND_UB_SHARED_DATA_BUF, std140) uniform SharedDataBlock {
    shared_data_t g_shrd_data;
};

LAYOUT_PARAMS uniform UniformParams {
    Params2 g_params;
};

layout(binding = ENV_TEX_SLOT) uniform samplerCube g_env_tex;
layout(binding = SKY_TEX_SLOT) uniform sampler2D g_sky_tex;
layout(binding = SKY_HIST_TEX_SLOT) uniform sampler2D g_sky_hist_tex;

layout(binding = OUT_IMG_SLOT, rgba16f) uniform image2D g_out_img;

layout (local_size_x = GRP_SIZE_X, local_size_y = GRP_SIZE_Y, local_size_z = 1) in;

#ifdef ACCUM
// SKY HIST alpha = accumulation state: 0 = nothing, 0.5 = display-only value (block splat on reset,
// shown but owned by no pixel of the block), >= 1 = number of own samples in the running mean.
const float SKY_ACCUM_SPLAT = 0.5;
// Cap = sky PT's PMJ period (RAND_SAMPLES_COUNT): the frame axis wraps at 256, past that a pixel
// only retraces the same samples.
const float SKY_ACCUM_MAX_SAMPLES = 256.0;
#endif

void main() {
    if (gl_GlobalInvocationID.x >= g_params.img_size.x || gl_GlobalInvocationID.y >= g_params.img_size.y) {
        return;
    }

    const ivec2 icoord = ivec2(gl_GlobalInvocationID.xy);
    const vec2 norm_uvs = (vec2(icoord) + 0.5) * g_shrd_data.fren_res.zw;

    const vec3 ray_origin_ss = vec3(norm_uvs, 0.0);

    vec2 unjitter = g_shrd_data.taa_info.xy;
#if defined(VULKAN)
    unjitter.y = -unjitter.y;
#endif

    const vec4 ray_origin_cs = vec4(2.0 * ray_origin_ss.xy - 1.0 - unjitter, ray_origin_ss.z, 1.0);
    const vec3 ray_origin_ws = TransformFromClipSpace(g_shrd_data.world_from_clip_no_translation, ray_origin_cs);

    const vec3 view_ray_ws = normalize(ray_origin_ws);

    // initial fallback color
    vec3 out_color = textureLod(g_env_tex, view_ray_ws, 0.0).xyz;
    // sun disk is missing from cubemap, add it here
    if (g_shrd_data.sun_dir.w > 0.0 && view_ray_ws.y > -0.01) {
        const float costh = dot(view_ray_ws, g_shrd_data.sun_dir.xyz);
        const float cos_theta = g_shrd_data.sun_col.w;
        const float sun_disk = smoothstep(cos_theta - SKY_SUN_BLEND_VAL, cos_theta + SKY_SUN_BLEND_VAL, costh);
        out_color += sun_disk * g_shrd_data.sun_col.xyz;
    }
    out_color = compress_hdr(out_color, g_shrd_data.cam_pos_and_exp.w);

#if !defined(ACCUM)
    vec4 prev_ray_origin_cs = g_shrd_data.prev_clip_from_world_no_translation * vec4(ray_origin_ws, 1.0);
    prev_ray_origin_cs /= prev_ray_origin_cs.w;
#if defined(VULKAN)
    prev_ray_origin_cs.y = -prev_ray_origin_cs.y;
#endif

    const vec2 hist_uvs = 0.5 * prev_ray_origin_cs.xy + 0.5;
    if (all(greaterThan(hist_uvs, vec2(0.0))) && all(lessThan(hist_uvs, vec2(1.0)))) {
        const vec4 history = SampleCatmulRom4x4_5Tap(g_sky_hist_tex, hist_uvs, vec4(vec2(g_params.img_size), g_params.texel_size));
        if (history.w > 0.0) {
            out_color = g_params.hist_weight * history.xyz;
        }
    }

    if (all(equal(icoord % 4, g_params.sample_coord))) {
        const vec4 new_sample = texelFetch(g_sky_tex, icoord / 4, 0);
        if (new_sample.w > 0.0) {
            out_color = new_sample.xyz;
        }
    }
    out_color = sanitize_fp16(out_color);
    imageStore(g_out_img, icoord, vec4(out_color, 1.0));
#else
    // PT accumulation: SKY HIST alpha = samples per fullres pixel, out = running mean of the block
    // samples landing on this pixel (the 4x4 sub-position pattern rotates over 16 frames).
    if (g_params.reset > 0.5) {
        // Reset (camera move): splat the freshest sample over the whole 4x4 block for display. Only the
        // pixel owning this frame's sub-position counts it; the rest borrow it for display only.
        const vec4 new_sample = texelFetch(g_sky_tex, icoord / 4, 0);
        if (new_sample.w > 0.0) {
            const float state = all(equal(icoord % 4, g_params.sample_coord)) ? 1.0 : SKY_ACCUM_SPLAT;
            imageStore(g_out_img, icoord, vec4(sanitize_fp16(new_sample.xyz), state));
            return;
        }
        imageStore(g_out_img, icoord, vec4(out_color, 0.0));
        return;
    }

    float samples = 0.0;
    bool displayable = false;
    vec4 prev_ray_origin_cs = g_shrd_data.prev_clip_from_world_no_translation * vec4(ray_origin_ws, 1.0);
    prev_ray_origin_cs /= prev_ray_origin_cs.w;
#if defined(VULKAN)
    prev_ray_origin_cs.y = -prev_ray_origin_cs.y;
#endif

    const vec2 hist_uvs = 0.5 * prev_ray_origin_cs.xy + 0.5;
    if (all(greaterThan(hist_uvs, vec2(0.0))) && all(lessThan(hist_uvs, vec2(1.0)))) {
        // The state is read exactly (texelFetch); the color goes through the same Catmull-Rom filter.
        const float hist_state = texelFetch(g_sky_hist_tex, ivec2(hist_uvs * vec2(g_params.img_size)), 0).w;
        if (hist_state > 0.0) {
            samples = hist_state >= 1.0 ? hist_state : 0.0;
            displayable = true;
            out_color = g_params.hist_weight * SampleCatmulRom4x4_5Tap(g_sky_hist_tex, hist_uvs, vec4(vec2(g_params.img_size), g_params.texel_size)).xyz;
        }
    }

    if (all(equal(icoord % 4, g_params.sample_coord))) {
        const vec4 new_sample = texelFetch(g_sky_tex, icoord / 4, 0);
        if (new_sample.w > 0.0) {
            samples = min(samples + 1.0, SKY_ACCUM_MAX_SAMPLES);
            out_color = (out_color * (samples - 1.0) + new_sample.xyz) / samples;
        }
    }
    out_color = sanitize_fp16(out_color);
    imageStore(g_out_img, icoord, vec4(out_color, samples > 0.0 ? samples : (displayable ? SKY_ACCUM_SPLAT : 0.0)));
#endif
}
