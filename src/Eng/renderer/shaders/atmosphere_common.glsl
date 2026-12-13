#ifndef ATMOSPHERE_COMMON_GLSL
#define ATMOSPHERE_COMMON_GLSL

#ifndef ENABLE_RAY_JITTER
    #define ENABLE_RAY_JITTER 1
#endif
#ifndef ENABLE_SUN_DISK
    #define ENABLE_SUN_DISK 1
#endif
#ifndef ENABLE_CLOUDS_CURL
    #define ENABLE_CLOUDS_CURL 1
#endif

#ifndef ENABLE_SHADOW_MAP
    #define ENABLE_SHADOW_MAP 1
#endif
#ifndef ENABLE_SHADOW_RAY
    #define ENABLE_SHADOW_RAY 1
#endif
#ifndef IS_DAY_TIME
    #define IS_DAY_TIME 1
#endif

#include "moments_common.glsl"

layout (binding = BIND_UB_SHARED_DATA_BUF, std140) uniform SharedDataBlock {
    shared_data_t g_shrd_data;
};

float _SRGBToLinear(float col) {
    float ret;
    if (col > 0.04045) {
        ret = pow((col + 0.055) / 1.055, 2.4);
    } else {
        ret = col / 12.92;
    }
    return ret;
}

vec2 RadialWarp(const vec2 p, const float gamma) {
    const float r = length(p);
    if (r < 1e-6) {
        return p;
    }
    return p * (pow(r, gamma) / r);
}

vec2 SphereIntersection(vec3 ray_start, const vec3 ray_dir, const vec3 sphere_center, const float sphere_radius) {
    ray_start -= sphere_center;
    const float a = dot(ray_dir, ray_dir);
    const float b = 2.0 * dot(ray_start, ray_dir);
    const float c = dot(ray_start, ray_start) - (sphere_radius * sphere_radius);
    float d = b * b - 4 * a * c;
    if (d < 0) {
        return vec2(-1);
    } else {
        d = sqrt(d);
        return vec2(-b - d, -b + d) / (2 * a);
    }
}

vec2 PlanetIntersection(const vec3 ray_start, const vec3 ray_dir) {
    const vec3 planet_center = vec3(0, -g_shrd_data.atmosphere.planet_radius, 0);
    return SphereIntersection(ray_start, ray_dir, planet_center, g_shrd_data.atmosphere.planet_radius);
}

vec2 AtmosphereIntersection(const vec3 ray_start, const vec3 ray_dir) {
    const vec3 planet_center = vec3(0, -g_shrd_data.atmosphere.planet_radius, 0);
    return SphereIntersection(ray_start, ray_dir, planet_center, g_shrd_data.atmosphere.planet_radius + g_shrd_data.atmosphere.atmosphere_height);
}

vec4 CloudsIntersection(const vec3 ray_start, const vec3 ray_dir) {
    const vec3 planet_center = vec3(0, -g_shrd_data.atmosphere.planet_radius, 0);
    const vec2 beg =
        SphereIntersection(ray_start, ray_dir, planet_center, g_shrd_data.atmosphere.planet_radius + g_shrd_data.atmosphere.clouds_height_beg);
    const vec2 end =
        SphereIntersection(ray_start, ray_dir, planet_center, g_shrd_data.atmosphere.planet_radius + g_shrd_data.atmosphere.clouds_height_end);
    return vec4(beg.x, beg.y, end.x, end.y);
}

vec2 MoonIntersection(const vec3 ray_start, const vec3 ray_dir) {
    const vec3 planet_center = g_shrd_data.atmosphere.moon_dir.xyz * g_shrd_data.atmosphere.moon_distance;
    return SphereIntersection(ray_start, ray_dir, planet_center, g_shrd_data.atmosphere.moon_radius);
}

// Lambert moon lit by the sun; normalized so a full moon overhead yields albedo * sun_irradiance * 2*r^2/(3*d^2)
vec3 MoonIrradiance(const vec3 light_dir, const vec3 moon_dir, const vec3 sun_irradiance) {
    if (g_shrd_data.atmosphere.moon_radius <= 0.0) {
        return vec3(0.0);
    }

    // Phase angle: angle at the moon between the directions to the sun and to earth
    const float cos_alpha = clamp(-dot(light_dir, moon_dir), -1.0, 1.0);
    const float alpha = acos(cos_alpha);

    // Lambert sphere phase law, normalized to 1.0 at full moon
    const float lunar_phase = (sin(alpha) + (M_PI - alpha) * cos_alpha) / M_PI;

    const float r = g_shrd_data.atmosphere.moon_radius / g_shrd_data.atmosphere.moon_distance;
    const float scale = (2.0 / 3.0) * r * r * lunar_phase;

    return sun_irradiance * g_shrd_data.atmosphere.moon_albedo.rgb * scale;
}

// Phase functions
float PhaseRayleigh(const float costh) { return 3 * (1 + costh * costh) / (16 * M_PI); }
float PhaseMie(const float costh, float g) {
    g = min(g, 0.9381);
    float k = 1.55 * g - 0.55 * g * g * g;
    float kcosth = k * costh;
    return (1 - k * k) / ((4 * M_PI) * (1 - kcosth) * (1 - kcosth));
}

const float WrenningePhaseScale = 0.9;
const vec2 CloudPhaseParameters = vec2(-0.2, 0.8);

float HenyeyGreenstein(const float mu, const float g) {
    return (1.0 - g * g) / (pow(1.0 + g * g - 2.0 * g * mu, 1.5) * 4.0 * M_PI);
}

float CloudPhaseFunction(const float mu) {
    return mix(HenyeyGreenstein(mu, CloudPhaseParameters.x),
               HenyeyGreenstein(mu, CloudPhaseParameters.y), 0.7);
}

vec3 PhaseWrenninge(float mu) {
    vec3 phase = vec3(0.0);
    // Wrenninge multiscatter approximation
    phase.x = CloudPhaseFunction(mu);
    phase.y = CloudPhaseFunction(mu * WrenningePhaseScale);
    phase.z = CloudPhaseFunction(mu * WrenningePhaseScale * WrenningePhaseScale);
    return phase;
}

// dl is the density sampled along the light ray for the given sample position.
// dC is the low lod sample of density at the given sample position.
float GetLightEnergy(const float dl, const float dC, const vec3 phase_probability) {
    // Wrenninge multi scatter approximation
    const vec3 exp_scale = vec3(SKY_CLOUD_EXP_SCALE_R, SKY_CLOUD_EXP_SCALE_G, SKY_CLOUD_EXP_SCALE_B);
    const vec3 total_scale = vec3(SKY_CLOUD_GAIN_R, SKY_CLOUD_GAIN_G, SKY_CLOUD_GAIN_B);
    const vec3 intensity_curve = exp(-dl * exp_scale);
    return dot(total_scale * phase_probability, intensity_curve);
}

// Atmosphere
float AtmosphereHeight(const vec3 position_ws, out vec3 up_vector) {
    const vec3 planet_center = vec3(0, -g_shrd_data.atmosphere.planet_radius, 0);
    up_vector = (position_ws - planet_center);
    const float height = length(up_vector);
    up_vector /= height;
    return height - g_shrd_data.atmosphere.planet_radius;
}

vec3 AtmosphereDensity(const float h) {
    const float density_rayleigh = exp(-max(0.0, h / g_shrd_data.atmosphere.rayleigh_height));
    const float density_mie = exp(-max(0.0, h / g_shrd_data.atmosphere.mie_height));
    const float density_ozone = max(0.0, 1.0 - abs(h - g_shrd_data.atmosphere.ozone_height_center) / g_shrd_data.atmosphere.ozone_half_width);
    return g_shrd_data.atmosphere.atmosphere_density * vec3(density_rayleigh, density_mie, density_ozone);
}

struct atmosphere_medium_t {
    vec3 scattering;
    vec3 absorption;
    vec3 extinction;

    vec3 scattering_mie;
    vec3 absorption_mie;
    vec3 extinction_mie;

    vec3 scattering_ray;
    vec3 absorption_ray;
    vec3 extinction_ray;

    vec3 scattering_ozo;
    vec3 absorption_ozo;
    vec3 extinction_ozo;
};

atmosphere_medium_t SampleAtmosphereMedium(const float h) {
    const vec3 local_density = AtmosphereDensity(h);

    atmosphere_medium_t s;

    s.scattering_mie = local_density.y * g_shrd_data.atmosphere.mie_scattering.xyz;
    s.absorption_mie = local_density.y * g_shrd_data.atmosphere.mie_absorption.xyz;
    s.extinction_mie = local_density.y * g_shrd_data.atmosphere.mie_extinction.xyz;

    s.scattering_ray = local_density.x * g_shrd_data.atmosphere.rayleigh_scattering.xyz;
    s.absorption_ray = vec3(0.0);
    s.extinction_ray = s.scattering_ray + s.absorption_ray;

    s.scattering_ozo = vec3(0.0);
    s.absorption_ozo = local_density.z * g_shrd_data.atmosphere.ozone_absorption.xyz;
    s.extinction_ozo = s.scattering_ozo + s.absorption_ozo;

    s.scattering = s.scattering_mie + s.scattering_ray + s.scattering_ozo;
    s.absorption = s.absorption_mie + s.absorption_ray + s.absorption_ozo;
    s.extinction = s.extinction_mie + s.extinction_ray + s.extinction_ozo;

    return s;
}

void UvToLutTransmittanceParams(const vec3 uv, out float view_height, out float view_zenith_cos_angle) {
    const float top_radius = g_shrd_data.atmosphere.planet_radius + g_shrd_data.atmosphere.atmosphere_height;

    const float x_mu = uv.x, x_r = uv.y;

    const float H = sqrt(top_radius * top_radius - g_shrd_data.atmosphere.planet_radius * g_shrd_data.atmosphere.planet_radius);
    const float rho = H * x_r;
    view_height = sqrt(rho * rho + g_shrd_data.atmosphere.planet_radius * g_shrd_data.atmosphere.planet_radius);

    const float d_min = top_radius - view_height;
    const float d_max = rho + H;
    const float d = d_min + x_mu * (d_max - d_min);
    view_zenith_cos_angle = d == 0.0 ? 1.0 : (H * H - rho * rho - d * d) / (2.0 * view_height * d);
    view_zenith_cos_angle = clamp(view_zenith_cos_angle, -1.0, 1.0);
}

vec2 LutTransmittanceParamsToUv(const float view_height, const float view_zenith_cos_angle) {
    const float top_radius = g_shrd_data.atmosphere.planet_radius + g_shrd_data.atmosphere.atmosphere_height;

    const float H = sqrt(max(0.0, top_radius * top_radius - g_shrd_data.atmosphere.planet_radius * g_shrd_data.atmosphere.planet_radius));
    const float rho = sqrt(max(0.0, view_height * view_height - g_shrd_data.atmosphere.planet_radius * g_shrd_data.atmosphere.planet_radius));

    const float discriminant =
        view_height * view_height * (view_zenith_cos_angle * view_zenith_cos_angle - 1.0) + top_radius * top_radius;
    const float d =
        max(0.0, (-view_height * view_zenith_cos_angle + sqrt(discriminant))); // Distance to atmosphere boundary

    const float d_min = top_radius - view_height;
    const float d_max = rho + H;
    const float x_mu = (d - d_min) / (d_max - d_min);
    const float x_r = rho / H;

    return vec2(x_mu, x_r);
}

// https://www.shadertoy.com/view/NtsBzB
vec3 stars_hash(vec3 p) {
    p = vec3(dot(p, vec3(127.1, 311.7, 74.7)), dot(p, vec3(269.5, 183.3, 246.1)), dot(p, vec3(113.5, 271.9, 124.6)));
    p = sin(p);
    return -1.0 + 2.0 * fract(p * 43758.5453123);
}

float stars_noise(const vec3 p) {
    const vec3 i = floor(p), f = fract(p);
    const vec3 u = f * f * (3.0 - 2.0 * f);
    return mix(
        mix(
            mix(dot(stars_hash(i + vec3(0.0, 0.0, 0.0)), f - vec3(0.0, 0.0, 0.0)),
                dot(stars_hash(i + vec3(1.0, 0.0, 0.0)), f - vec3(1.0, 0.0, 0.0)), u.x),
            mix(dot(stars_hash(i + vec3(0.0, 1.0, 0.0)), f - vec3(0.0, 1.0, 0.0)),
                dot(stars_hash(i + vec3(1.0, 1.0, 0.0)), f - vec3(1.0, 1.0, 0.0)), u.x),
            u.y),
        mix(
            mix(dot(stars_hash(i + vec3(0.0, 0.0, 1.0)), f - vec3(0.0, 0.0, 1.0)),
                dot(stars_hash(i + vec3(1.0, 0.0, 1.0)), f - vec3(1.0, 0.0, 1.0)), u.x),
            mix(dot(stars_hash(i + vec3(0.0, 1.0, 1.0)), f - vec3(0.0, 1.0, 1.0)),
                dot(stars_hash(i + vec3(1.0, 1.0, 1.0)), f - vec3(1.0, 1.0, 1.0)), u.x),
            u.y),
        u.z);
}

float remap(const float value, const float original_min) {
    return saturate((value - original_min) / (1.000001 - original_min));
}

// GPU PRO 7 - Real-time Volumetric Cloudscapes
// https://www.guerrilla-games.com/read/the-real-time-volumetric-cloudscapes-of-horizon-zero-dawn
// https://github.com/sebh/TileableVolumeNoise
float remap(float value, float original_min, float original_max, float new_min, float new_max) {
    return new_min +
           (saturate((value - original_min) / (0.0000001 + original_max - original_min)) * (new_max - new_min));
}

// Taken from https://github.com/armory3d/armory_ci/blob/master/build_untitled/compiled/Shaders/world_pass.frag.glsl
float GetDensityHeightGradientForPoint(float height, float cloud_type) {
    const vec4 stratusGrad = vec4(0.02, 0.05, 0.09, 0.11);
    const vec4 stratocumulusGrad = vec4(0.02, 0.2, 0.48, 0.625);
    const vec4 cumulusGrad = vec4(0.01, 0.0625, 0.78, 1.0);
    float stratus = 1.0 - saturate(cloud_type * 2.0);
    float stratocumulus = 1.0 - abs(cloud_type - 0.5) * 2.0;
    float cumulus = saturate(cloud_type - 0.5) * 2.0;
    vec4 cloudGradient = stratusGrad * stratus + stratocumulusGrad * stratocumulus + cumulusGrad * cumulus;
    return smoothstep(cloudGradient.x, cloudGradient.y, height) -
           smoothstep(cloudGradient.z, cloudGradient.w, height);
}

#ifndef CLOUDS_EDGE_SHARPNESS
    #define CLOUDS_EDGE_SHARPNESS 0.92
#endif

float GetCloudsDensity(sampler2D weather_tex, sampler2D curl_tex, sampler3D noise3d_tex, vec3 local_position, out float out_local_height, out float out_height_fraction, out vec3 out_up_vector) {
    out_local_height = AtmosphereHeight(local_position, out_up_vector);
    out_height_fraction =
        (out_local_height - g_shrd_data.atmosphere.clouds_height_beg) / (g_shrd_data.atmosphere.clouds_height_end - g_shrd_data.atmosphere.clouds_height_beg);

    // Out of the shell band the density is provably 0 (gradient zeroes below the base, explicit
    // test above it), so do not pay for the weather fetch to discard it later.
    if (out_height_fraction < 0.0 || out_height_fraction > 1.0) {
        return 0.0;
    }

    const vec2 weather_uv = SKY_CLOUDS_OFFSET_SCALE * vec2(local_position.x + g_shrd_data.atmosphere.clouds_offset_x,
                                                           local_position.z + g_shrd_data.atmosphere.clouds_offset_z);
    const vec3 weather_sample = textureLod(weather_tex, weather_uv, 0.0).xyz;

    float cloud_coverage = mix(weather_sample.z, weather_sample.y, g_shrd_data.atmosphere.clouds_variety);
    cloud_coverage = remap(cloud_coverage, saturate(1.0 - g_shrd_data.atmosphere.clouds_density + 0.5 * out_height_fraction));

    const float cloud_type = weather_sample.x;
    cloud_coverage *= GetDensityHeightGradientForPoint(out_height_fraction, cloud_type);

    if (out_height_fraction > 1.0 || cloud_coverage < 0.01) {
        return 0.0;
    }

    local_position /= 1.5 * (g_shrd_data.atmosphere.clouds_height_end - g_shrd_data.atmosphere.clouds_height_beg);

#if ENABLE_CLOUDS_CURL
    const vec3 curl_read0 = textureLod(curl_tex, 8.0 * local_position.xz, 0.0).xyz;
    local_position += curl_read0 * out_height_fraction * 0.25;

    const vec3 curl_read1 = textureLod(curl_tex, 16.0 * local_position.yx, 0.0).yzx;
    local_position += curl_read1 * (1.0 - out_height_fraction) * 0.05;
#endif // ENABLE_CLOUDS_CURL

    // Additional micromovement
    local_position.xz += vec2(g_shrd_data.atmosphere.clouds_flutter_x, g_shrd_data.atmosphere.clouds_flutter_z);

    const float noise_read = textureLod(noise3d_tex, local_position, 0.0).x;
    const float edge_min = 0.6 * noise_read;
    const float edge_width = max((1.0 - edge_min) * (1.0 - CLOUDS_EDGE_SHARPNESS), 1e-4);
    return 3.0 * mix(max(0.0, 1.0 - cloud_type * 2.0), 1.0, out_height_fraction) *
           saturate((cloud_coverage - edge_min) / edge_width);
}

float TraceCloudShadow(sampler2D weather_tex, sampler2D curl_tex, sampler3D noise3d_tex, sampler2D moments_b0, sampler2D moments_b1234, const float rand_offset, vec3 ray_start, const vec3 ray_dir) {
    float absorbance = 0.0;

    const vec4 clouds_intersection = CloudsIntersection(ray_start, ray_dir);
#if ENABLE_SHADOW_RAY
    if (clouds_intersection.w > 0) {
        const int SampleCount = 4;
        const float StepSize = 16.0;

        float ray_time = rand_offset * StepSize;
        float density = 0.0;
        for (int i = 0; i < SampleCount; ++i) {
            const vec3 pos = ray_start + ray_time * ray_dir;

            float local_height, height_fraction;
            vec3 up_vector;
            density += GetCloudsDensity(weather_tex, curl_tex, noise3d_tex, pos, local_height, height_fraction, up_vector);
            ray_time += StepSize;
        }

        absorbance = SKY_CLOUD_EXTINCTION * density * StepSize;
    }
    const float SHADOW_OFFSET = 64.0;
    const float MOMENTS_BIAS = 0.075;
#else // ENABLE_SHADOW_RAY
    const float SHADOW_OFFSET = 0.0;
    const float MOMENTS_BIAS = 0.15;
#endif // ENABLE_SHADOW_RAY

#if ENABLE_SHADOW_MAP
    if (clouds_intersection.w > 0) {
        // Moments axis runs from the deck bottom; the near ray covered the first 64 units
        // above the sample, so the resolve takes the complement above them.
        vec3 shadow_uvs = (g_shrd_data.cloud_sh_clip_from_world * vec4(ray_start, 1.0)).xyz;
        shadow_uvs.xy = RadialWarp(shadow_uvs.xy, 0.5);
        shadow_uvs.xy = 0.5 * shadow_uvs.xy + 0.5;
    #if defined(VULKAN)
        shadow_uvs.y = 1.0 - shadow_uvs.y;
    #endif // VULKAN

        pow_moments4_t moments;
        moments.b0 = textureLod(moments_b0, shadow_uvs.xy, 0.0).x;
        moments.b1234 = textureLod(moments_b1234, shadow_uvs.xy, 0.0);

        const float trust_factor = max(1.0 - sqr(1.0 - ray_dir.y), 0.75); // floor: the collapse under-shadows the grazing dark tail
        // beg.y is the bottom-sphere hit behind the sample: -beg.y = slant distance from the deck
        // bottom along the light ray = the sample's coordinate on the captured axis.
        const float axis_h = max(-clouds_intersection.y, 0.001);
        const float shadow_moments = moments.b0 - ResolveAbsorbance(axis_h + SHADOW_OFFSET, moments, MOMENTS_BIAS, 0.25).x;
        absorbance += trust_factor * shadow_moments;
    }
#endif // ENABLE_SHADOW_MAP

    return absorbance;
}

float TraceCloudShadowBelow(sampler2D moments_b0, sampler2D moments_b1234, vec3 ray_start, const vec3 ray_dir) {
    float absorbance = 0.0;

#if ENABLE_SHADOW_MAP
    const vec4 clouds_intersection = CloudsIntersection(ray_start, ray_dir);
    if (clouds_intersection.w > 0) {
        vec3 shadow_uvs = (g_shrd_data.cloud_sh_clip_from_world * vec4(ray_start, 1.0)).xyz;
        shadow_uvs.xy = RadialWarp(shadow_uvs.xy, 0.5);
        shadow_uvs.xy = 0.5 * shadow_uvs.xy + 0.5;
    #if defined(VULKAN)
        shadow_uvs.y = 1.0 - shadow_uvs.y;
    #endif // VULKAN

        // Use total absorbance (assume we are always below the clouds)
        const float trust_factor = 1.0 - sqr(1.0 - ray_dir.y);
        absorbance = trust_factor * textureLod(moments_b0, shadow_uvs.xy, 0.0).x;
    }
#endif // ENABLE_SHADOW_MAP

    return absorbance;
}

vec3 IntegrateScatteringMain(const vec3 ray_start, const vec3 ray_dir, float ray_length, const float rand_offset, const int sample_count,
                             sampler2D transmittance_lut, sampler2D multiscatter_lut, const bool use_clouds_shadow, sampler2D moments_b0, sampler2D moments_b1234, inout vec3 inout_transmittance) {
    const vec2 atm_intersection = AtmosphereIntersection(ray_start, ray_dir);
    ray_length = min(ray_length, atm_intersection.y);
    const vec2 planet_intersection = PlanetIntersection(ray_start, ray_dir);
    if (planet_intersection.x > 0) {
        ray_length = min(ray_length, planet_intersection.x);
    }

    const float costh = dot(ray_dir, g_shrd_data.sun_dir.xyz);
    const float phase_r = PhaseRayleigh(costh), phase_m = PhaseMie(costh, SKY_MIE_G);

    const float moon_costh = dot(ray_dir, g_shrd_data.atmosphere.moon_dir.xyz);
    const float moon_phase_r = PhaseRayleigh(moon_costh), moon_phase_m = PhaseMie(moon_costh, SKY_MIE_G);

    const vec3 moon_irradiance = MoonIrradiance(g_shrd_data.sun_dir.xyz, g_shrd_data.atmosphere.moon_dir.xyz, g_shrd_data.sun_col_point.xyz);

    vec3 radiance = vec3(0.0), multiscat_as_1 = vec3(0.0);

    const float step_size = ray_length / float(sample_count);
    float ray_time = rand_offset * step_size;
    for (int i = 0; i < sample_count; ++i) {
        const vec3 local_position = ray_start + ray_time * ray_dir;
        vec3 up_vector;
        const float local_height = AtmosphereHeight(local_position, up_vector);
        const atmosphere_medium_t medium = SampleAtmosphereMedium(local_height);
        const vec3 optical_depth = medium.extinction * step_size;
        const vec3 local_transmittance = exp(-optical_depth);

        vec3 S = vec3(0.0);

#if IS_DAY_TIME
        { // sun light contribution
            const float view_zenith_cos_angle = dot(g_shrd_data.sun_dir.xyz, up_vector);
            const vec2 uv = LutTransmittanceParamsToUv(local_height + g_shrd_data.atmosphere.planet_radius, view_zenith_cos_angle);
            const vec3 light_transmittance = textureLod(transmittance_lut, uv, 0.0).xyz;

            const vec2 planet_intersection = PlanetIntersection(local_position, g_shrd_data.sun_dir.xyz);
            float planet_shadow = float(planet_intersection.x < 0.0);
            // Shadow whenever the sample point sits under the layer: a shallow view ray can pass under
            // the shell while its sun ray still goes through it, and then got no shadow at all.
            const bool shadow_here = use_clouds_shadow || local_height < g_shrd_data.atmosphere.clouds_height_beg;
            if (shadow_here && planet_shadow > 0.0) {
                const float mask = saturate(-0.2 - dot(ray_dir, g_shrd_data.sun_dir.xyz));
                planet_shadow *= mix(exp(-TraceCloudShadowBelow(moments_b0, moments_b1234, local_position, g_shrd_data.sun_dir.xyz)), 1.0, mask);
            }

            vec2 uv2 = saturate(vec2(view_zenith_cos_angle * 0.5 + 0.5, local_height / g_shrd_data.atmosphere.atmosphere_height));
            uv2 = vec2(from_unit_to_sub_uvs(uv2.x, SKY_MULTISCATTER_LUT_RES), from_unit_to_sub_uvs(uv2.y, SKY_MULTISCATTER_LUT_RES));
            const vec3 multiscattered_lum = textureLod(multiscatter_lut, uv2, 0.0).xyz;

            const vec3 phase_times_scattering = medium.scattering_ray * phase_r + medium.scattering_mie * phase_m;
            S += (planet_shadow * light_transmittance * phase_times_scattering + multiscattered_lum * medium.scattering) * g_shrd_data.sun_col_point.xyz;
        }
#else
        if (g_shrd_data.atmosphere.moon_radius > 0.0) {
            // moon reflection contribution
            const float view_zenith_cos_angle = dot(g_shrd_data.atmosphere.moon_dir.xyz, up_vector);
            const vec2 uv = LutTransmittanceParamsToUv(local_height + g_shrd_data.atmosphere.planet_radius, view_zenith_cos_angle);
            const vec3 light_transmittance = textureLod(transmittance_lut, uv, 0.0).xyz;

            float cloud_shadow = 1.0;
            if (use_clouds_shadow || local_height < g_shrd_data.atmosphere.clouds_height_beg) {
                cloud_shadow = exp(-TraceCloudShadowBelow(moments_b0, moments_b1234, local_position, g_shrd_data.atmosphere.moon_dir.xyz));
            }

            vec2 uv2 = saturate(vec2(view_zenith_cos_angle * 0.5 + 0.5, local_height / g_shrd_data.atmosphere.atmosphere_height));
            uv2 = vec2(from_unit_to_sub_uvs(uv2.x, SKY_MULTISCATTER_LUT_RES), from_unit_to_sub_uvs(uv2.y, SKY_MULTISCATTER_LUT_RES));
            const vec3 multiscattered_lum = textureLod(multiscatter_lut, uv2, 0.0).xyz;

            const vec3 phase_times_scattering = medium.scattering_ray * moon_phase_r + medium.scattering_mie * moon_phase_m;
            S += moon_irradiance * (cloud_shadow * light_transmittance * phase_times_scattering + multiscattered_lum * medium.scattering);
        }
#endif

        // 1 is the integration of luminance over the 4pi of a sphere, and assuming an isotropic phase function
        // of 1.0/(4*PI)
        const vec3 MS = medium.scattering * 1.0;
        const vec3 MS_int = (MS - MS * local_transmittance) / medium.extinction;
        multiscat_as_1 += inout_transmittance * MS_int;

        const vec3 S_int = (S - S * local_transmittance) / medium.extinction;
        radiance += inout_transmittance * S_int;

        inout_transmittance *= local_transmittance;

        ray_time += step_size;
    }

    //
    // Ground 'floor'
    //
    if (planet_intersection.x > 0.0) {
        const vec3 local_position = ray_start + ray_dir * planet_intersection.x;
        vec3 up_vector;
        const float local_height = AtmosphereHeight(local_position, up_vector);

        const float view_zenith_cos_angle = dot(g_shrd_data.sun_dir.xyz, up_vector);
        const vec2 uv = LutTransmittanceParamsToUv(local_height + g_shrd_data.atmosphere.planet_radius, view_zenith_cos_angle);
        const vec3 light_transmittance = textureLod(transmittance_lut, uv, 0.0).xyz;

        // NOTE: the floor is deliberately lit by the unobstructed sun LUT - clouds shade the sky but
        // not the floor. The PT integrator matches that choice, see PT_GROUND_CLOUD_SHADOW.
        radiance += g_shrd_data.atmosphere.ground_albedo.xyz * saturate(dot(up_vector, g_shrd_data.sun_dir.xyz)) *
                    inout_transmittance * light_transmittance * g_shrd_data.sun_col_point.xyz;
    }

    return radiance;
}

vec3 IntegrateScattering(uvec3 ucoord, vec3 ray_start, const vec3 ray_dir, float ray_length, sampler2D transmittance_lut, sampler2D multiscatter_lut,
                         sampler2D moon_tex, sampler2D weather_tex, sampler2D cirrus_tex, sampler2D curl_tex, sampler3D noise3d_tex, sampler2DArray tcbn_1d_tex,
                         sampler2D moments_b0, sampler2D moments_b1234, out vec3 total_transmittance) {
    const vec2 atm_intersection = AtmosphereIntersection(ray_start, ray_dir);
    ray_length = min(ray_length, atm_intersection.y);
    if (atm_intersection.x > 0) {
        // Advance ray to the atmosphere entry point
        ray_start += ray_dir * atm_intersection.x;
        ray_length -= atm_intersection.x;
    }

    const vec2 planet_intersection = PlanetIntersection(ray_start, ray_dir);
    if (planet_intersection.x > 0) {
        ray_length = min(ray_length, planet_intersection.x);
    }

    if (ray_length <= 0.0) {
        return vec3(0.0);
    }

    const vec2 moon_intersection = MoonIntersection(ray_start, ray_dir);
    vec3 moon_dir = g_shrd_data.atmosphere.moon_dir.xyz;
    const vec3 moon_point = moon_dir * g_shrd_data.atmosphere.moon_distance + 0.5 * g_shrd_data.sun_dir.xyz * g_shrd_data.atmosphere.moon_radius;
    moon_dir = normalize(moon_point);
    const vec3 moon_irradiance = MoonIrradiance(g_shrd_data.sun_dir.xyz, g_shrd_data.atmosphere.moon_dir.xyz, g_shrd_data.sun_col_point.xyz);

    const float costh = dot(ray_dir, g_shrd_data.sun_dir.xyz);
    const vec3 phase_w = PhaseWrenninge(costh);

    const float moon_costh = dot(ray_dir, moon_dir);
    const vec3 moon_phase_w = PhaseWrenninge(moon_costh);

    const float light_brightness = g_shrd_data.sun_col_point.x + g_shrd_data.sun_col_point.y + g_shrd_data.sun_col_point.z;

    vec3 total_radiance = vec3(0.0);
    total_transmittance = vec3(1.0);

    const vec4 clouds_intersection = CloudsIntersection(ray_start, ray_dir);

#if ENABLE_RAY_JITTER
    const float rand_offset_main = texelFetch(tcbn_1d_tex, ivec3((ucoord + 39 * 0) % uvec3(64, 64, 16)), 0).x;
    const float rand_offset_shadow = texelFetch(tcbn_1d_tex, ivec3((ucoord + 39 * 1) % uvec3(64, 64, 16)), 0).x;
#else
    const float rand_offset_main = 0.5;
    const float rand_offset_shadow = 0.5;
#endif

    //
    // Atmosphere before clouds
    //
    if (clouds_intersection.y > 0.0 && light_brightness > 0.0) {
        const float pre_atmosphere_ray_length = min(ray_length, clouds_intersection.y);

        total_radiance += IntegrateScatteringMain(ray_start, ray_dir, pre_atmosphere_ray_length, rand_offset_main, SKY_PRE_ATMOSPHERE_SAMPLE_COUNT,
                                                  transmittance_lut, multiscatter_lut, true /* use_clouds_shadow */, moments_b0, moments_b1234, total_transmittance);
    }

    //
    // Main clouds
    //
    if (planet_intersection.x < 0 && clouds_intersection.y > 0 && g_shrd_data.atmosphere.clouds_density > 0.0 &&
        light_brightness > 0.0 && ray_dir.y > SKY_CLOUDS_HORIZON_CUTOFF) {

        float clouds_ray_length = min(ray_length, clouds_intersection.w);
        vec3 clouds_ray_start = ray_start + ray_dir * clouds_intersection.y;
        clouds_ray_length -= clouds_intersection.y;

        if (clouds_ray_length > 0.0) {
            const float step_size = clouds_ray_length / float(SKY_CLOUDS_SAMPLE_COUNT);

            float ray_time = rand_offset_main * step_size;
            vec3 clouds = vec3(0.0);

            // NOTE: We assume transmittance is constant along the clouds range (~500m)
            vec3 light_transmittance = vec3(1.0), moon_transmittance = vec3(1.0), multiscattered_lum = vec3(0.0), moon_multiscattered_lum = vec3(0.0);
            {
                const vec3 local_position = clouds_ray_start + ray_time * ray_dir;

                vec3 up_vector;
                const float local_height = AtmosphereHeight(local_position, up_vector);
#if IS_DAY_TIME
                {
                    const float view_zenith_cos_angle = dot(g_shrd_data.sun_dir.xyz, up_vector);
                    const vec2 uv = LutTransmittanceParamsToUv(local_height + g_shrd_data.atmosphere.planet_radius, view_zenith_cos_angle);
                    light_transmittance = textureLod(transmittance_lut, uv, 0.0).xyz;

                    vec2 uv2 = saturate(vec2(view_zenith_cos_angle * 0.5 + 0.5, local_height / g_shrd_data.atmosphere.atmosphere_height));
                    uv2 = vec2(from_unit_to_sub_uvs(uv2.x, SKY_MULTISCATTER_LUT_RES),
                               from_unit_to_sub_uvs(uv2.y, SKY_MULTISCATTER_LUT_RES));
                    multiscattered_lum = textureLod(multiscatter_lut, uv2, 0.0).xyz;
                }
#else
                {
                    const float view_zenith_cos_angle = dot(moon_dir, up_vector);
                    const vec2 uv = LutTransmittanceParamsToUv(local_height + g_shrd_data.atmosphere.planet_radius, view_zenith_cos_angle);
                    moon_transmittance = textureLod(transmittance_lut, uv, 0.0).xyz;

                    vec2 uv2 = saturate(vec2(view_zenith_cos_angle * 0.5 + 0.5, local_height / g_shrd_data.atmosphere.atmosphere_height));
                    uv2 = vec2(from_unit_to_sub_uvs(uv2.x, SKY_MULTISCATTER_LUT_RES),
                               from_unit_to_sub_uvs(uv2.y, SKY_MULTISCATTER_LUT_RES));
                    moon_multiscattered_lum = textureLod(multiscatter_lut, uv2, 0.0).xyz;
                }
#endif
            }

            vec3 transmittance_before = total_transmittance;

            for (int i = 0; i < SKY_CLOUDS_SAMPLE_COUNT; ++i) {
                const vec3 local_position = clouds_ray_start + ray_time * ray_dir;

                float local_height, height_fraction;
                vec3 up_vector;
                const float local_density = GetCloudsDensity(weather_tex, curl_tex, noise3d_tex, local_position, local_height, height_fraction, up_vector);
                if (local_density > 0.0) {
                    const float local_transmittance = exp(-SKY_CLOUD_EXTINCTION * local_density * step_size);
                    const float ambient_visibility = (0.75 + 1.5 * max(0.0, height_fraction - 0.1));

#if IS_DAY_TIME
                    { // sun light contribution
                        const vec2 planet_intersection = PlanetIntersection(local_position, g_shrd_data.sun_dir.xyz);
                        const float planet_shadow = planet_intersection.x > 0 ? 0.0 : 1.0;
                        const float cloud_shadow = TraceCloudShadow(weather_tex, curl_tex, noise3d_tex, moments_b0, moments_b1234, rand_offset_shadow, local_position, g_shrd_data.sun_dir.xyz);
                        clouds += total_transmittance *
                                (planet_shadow * GetLightEnergy(cloud_shadow, local_density, phase_w) +
                                SKY_CLOUD_AMBIENT_GAIN * ambient_visibility * multiscattered_lum) *
                                (1.0 - local_transmittance) * light_transmittance * g_shrd_data.sun_col_point.xyz;
                    }
#else
                    if (g_shrd_data.atmosphere.moon_radius > 0.0) {
                        // moon reflection contribution
                        const float cloud_shadow = TraceCloudShadow(weather_tex, curl_tex, noise3d_tex, moments_b0, moments_b1234, rand_offset_shadow, local_position, moon_dir);
                        clouds += moon_irradiance * total_transmittance *
                                (GetLightEnergy(cloud_shadow, local_density, moon_phase_w) +
                                SKY_CLOUD_AMBIENT_GAIN * ambient_visibility * moon_multiscattered_lum) *
                                (1.0 - local_transmittance) * moon_transmittance;
                    }
#endif

                    total_transmittance *= local_transmittance;
                    if ((total_transmittance.x + total_transmittance.y + total_transmittance.z) < 0.01) {
                        break;
                    }
                }
                ray_time += step_size;
            }

            // NOTE: totally arbitrary cloud blending
            float cloud_blend = linstep(SKY_CLOUDS_HORIZON_CUTOFF + 0.25, SKY_CLOUDS_HORIZON_CUTOFF, ray_dir.y);
            cloud_blend = 1.0 - pow(cloud_blend, 5.0);

            total_radiance += cloud_blend * clouds;
            total_transmittance = mix(transmittance_before, total_transmittance, cloud_blend);
        }
    }

    //
    // Cirrus clouds
    //
    if (planet_intersection.x < 0 && clouds_intersection.y > 0 && g_shrd_data.atmosphere.cirrus_clouds_amount > 0.0 && light_brightness > 0.0) {
        vec2 cirrus_coords =
            3e-4 * vec2(g_shrd_data.atmosphere.clouds_offset_z, g_shrd_data.atmosphere.clouds_offset_x) + 0.8 * ray_dir.zx / (abs(ray_dir.y) + 0.02);
        cirrus_coords.y += 1.75;

        float noise_read = 1.0 - textureLod(noise3d_tex, fract(vec3(0.0, cirrus_coords.xy * 0.03)), 0.0).x;
        noise_read =
            saturate(noise_read - 1.0 + g_shrd_data.atmosphere.cirrus_clouds_amount * 0.6) / (g_shrd_data.atmosphere.cirrus_clouds_amount + 1e-9);

        float dC = 1.2 * smoothstep(0.0, 1.0, noise_read) * _SRGBToLinear(textureLod(cirrus_tex, fract(cirrus_coords * 0.5), 0.0).x);

        //
        cirrus_coords.x += 0.25;
        noise_read = 1.0 - textureLod(noise3d_tex, fract(vec3(0.7, cirrus_coords.xy * 0.02)), 0.0).x;
        noise_read =
            saturate(noise_read - 1.0 + g_shrd_data.atmosphere.cirrus_clouds_amount * 0.7) / (g_shrd_data.atmosphere.cirrus_clouds_amount + 1e-9);

        dC += 0.6 * smoothstep(0.0, 1.0, noise_read) * _SRGBToLinear(textureLod(cirrus_tex, fract(cirrus_coords * 0.25), 0.0).y);

        vec3 local_position = ray_start + ray_dir * g_shrd_data.atmosphere.cirrus_clouds_height;

        vec3 light_transmittance, moon_transmittance;
        {
            vec3 up_vector;
            const float local_height = AtmosphereHeight(local_position, up_vector);
            {
                const float view_zenith_cos_angle = dot(g_shrd_data.sun_dir.xyz, up_vector);
                const vec2 uv = LutTransmittanceParamsToUv(local_height + g_shrd_data.atmosphere.planet_radius, view_zenith_cos_angle);
                light_transmittance = textureLod(transmittance_lut, uv, 0.0).xyz;
            }
            {
                const float view_zenith_cos_angle = dot(moon_dir, up_vector);
                const vec2 uv = LutTransmittanceParamsToUv(local_height + g_shrd_data.atmosphere.planet_radius, view_zenith_cos_angle);
                moon_transmittance = textureLod(transmittance_lut, uv, 0.0).xyz;
            }
        }

#if IS_DAY_TIME
        total_radiance += total_transmittance * GetLightEnergy(0.002, dC, phase_w) * light_transmittance * dC * g_shrd_data.sun_col_point.xyz;
#else
        if (g_shrd_data.atmosphere.moon_radius > 0.0) {
            total_radiance += moon_irradiance * total_transmittance * GetLightEnergy(0.002, dC, moon_phase_w) *
                              moon_transmittance * dC;
        }
#endif
        total_transmittance *= exp(-dC * 0.002 * 1000.0);
    }

    if (total_transmittance.x + total_transmittance.y + total_transmittance.z < 0.001) {
        return total_radiance;
    }

    //
    // Main atmosphere
    //
    if (planet_intersection.x < 0 && light_brightness > 0.0) {
        float main_ray_length = ray_length;
        vec3 main_ray_start = ray_start + ray_dir * clouds_intersection.w;
        main_ray_length -= clouds_intersection.y;

        total_radiance += IntegrateScatteringMain(main_ray_start, ray_dir, main_ray_length, 0.5 /* no random offset*/, SKY_MAIN_ATMOSPHERE_SAMPLE_COUNT,
                                                  transmittance_lut, multiscatter_lut, false /* use_clouds_shadow */, moments_b0, moments_b1234, total_transmittance);
    }

#if ENABLE_SUN_DISK
    //
    // Sun disk (bake directional light into the texture)
    //
    if (g_shrd_data.sun_dir.w > 0.0 && planet_intersection.x < 0.0 && light_brightness > 0.0) {
        const float cos_theta = g_shrd_data.sun_col_point.w;
        const vec3 sun_disk = total_transmittance * smoothstep(cos_theta - SKY_SUN_BLEND_VAL, cos_theta + SKY_SUN_BLEND_VAL, costh);
        total_radiance += sun_disk * g_shrd_data.sun_col_point.xyz / (M_PI * g_shrd_data.sun_dir.w * g_shrd_data.sun_dir.w);
    }
#endif

    //
    // Stars
    //
    if (g_shrd_data.atmosphere.stars_brightness > 0.0 && planet_intersection.x < 0 && moon_intersection.x < 0) {
        total_radiance +=
            total_transmittance *
            (pow(saturate(stars_noise(ray_dir * 400.0)), SKY_STARS_THRESHOLD) * g_shrd_data.atmosphere.stars_brightness);
    }

    //
    // Moon
    //
    if (planet_intersection.x < 0 && moon_intersection.x > 0 && g_shrd_data.atmosphere.moon_radius > 0.0 && light_brightness > 0.0) {
        const vec3 moon_center = g_shrd_data.atmosphere.moon_dir.xyz * g_shrd_data.atmosphere.moon_distance;
        const vec3 moon_normal = normalize(ray_start + moon_intersection.x * ray_dir - moon_center);

        const float theta = acos(clamp(moon_normal.y, -1.0, 1.0)) / M_PI;

        float phi = atan(moon_normal.z, moon_normal.x);
        if (phi < 0) {
            phi += 2 * M_PI;
        }
        if (phi > 2 * M_PI) {
            phi -= 2 * M_PI;
        }

        const float u = fract(0.5 * phi / M_PI);

        const vec2 uvs = vec2(u, theta);
        const vec3 albedo = SRGBToLinear(YCoCg_to_RGB(textureLod(moon_tex, uvs, 0.0)));

        // Lambert reflection of the sunlight by the lunar surface (the texture is the albedo, scaled to absolute
        // reflectance): radiance = albedo * sun_irradiance * cos(incidence_angle) / PI
        const vec3 moon_surface_radiance = g_shrd_data.sun_col_point.xyz * (SKY_MOON_TEX_SCALE / M_PI);

        total_radiance += total_transmittance * saturate(dot(moon_normal, g_shrd_data.sun_dir.xyz)) * albedo * moon_surface_radiance;
    }

    return total_radiance;
}

#endif // ATMOSPHERE_COMMON_GLSL