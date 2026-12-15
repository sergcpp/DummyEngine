#version 430 core

#include "_fs_common.glsl"
#include "skydome_interface.h"

layout (binding = BIND_UB_SHARED_DATA_BUF, std140) uniform SharedDataBlock {
    shared_data_t g_shrd_data;
};

LAYOUT_PARAMS uniform UniformParams {
    Params g_params;
};

layout(binding = ENV_TEX_SLOT) uniform samplerCube g_env_tex;

layout(location = 0) in vec3 g_vtx_pos;

layout(location = LOC_OUT_COLOR) out vec4 g_out_color;

void main() {
    const vec3 view_dir_ws = normalize(g_vtx_pos);

    const vec3 rotated_dir = rotate_xz(view_dir_ws, g_params.back_col_rot.w);
    vec3 out_color = g_params.back_col_rot.xyz * texture(g_env_tex, rotated_dir).xyz;

    // sun disk is missing from cubemap, add it here
    if (g_shrd_data.sun_dir.w > 0.0 && view_dir_ws.y > -0.01) {
        const float costh = dot(view_dir_ws, g_shrd_data.sun_dir.xyz);
        const float cos_theta = g_shrd_data.sun_col.w;
        const float sun_disk = smoothstep(cos_theta - SKY_SUN_BLEND_VAL, cos_theta + SKY_SUN_BLEND_VAL, costh);
        out_color += sun_disk * g_shrd_data.sun_col.xyz;
    }

    g_out_color = vec4(compress_hdr(out_color, g_shrd_data.cam_pos_and_exp.w), 1.0);
}
