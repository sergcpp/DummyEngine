#ifndef SKY_PT_COMMON_GLSL
#define SKY_PT_COMMON_GLSL

#include "skydome_interface.h"
#include "atmosphere_common.glsl"
#include "pmj_common.glsl"

//
// Brute-force volumetric PT ground truth for the realtime sky
//

#ifndef PT_MIN_SCATTER_EVENTS
    #define PT_MIN_SCATTER_EVENTS 4
#endif
#ifndef PT_MAX_SCATTER_EVENTS
    #define PT_MAX_SCATTER_EVENTS 128
#endif

// Safety cap for free-path / shadow-ray tracking
#ifndef PT_MAX_TRACK_STEPS
    #define PT_MAX_TRACK_STEPS 131072
#endif

// Scatter-chain roulette
#ifndef PT_ROULETTE_P
    #define PT_ROULETTE_P 0.5
#endif
#ifndef PT_ROULETTE_PROP
    #define PT_ROULETTE_PROP 1
#endif
#ifndef PT_ROULETTE_KAPPA
    #define PT_ROULETTE_KAPPA 2.0
#endif
#ifndef PT_ROULETTE_P_MIN
    #define PT_ROULETTE_P_MIN 0.05
#endif

// Sun-shadow transmittance: 1 = ratio estimator, 0 = delta tracking
#ifndef PT_TR_RATIO
    #define PT_TR_RATIO 1
#endif

#ifndef PT_CLOUDS
    #define PT_CLOUDS 1
#endif

// Cloud sigma_t per unit density: GetCloudsDensity's units are read as LWC in g/m3 (max 3.0 = dense
// cumulus core), so microphysics sigma = 0.75*LWC/r_eff_um makes EXT = 0.75/r_eff. 0.1 ~ 7.5 um.
#ifndef PT_CLOUD_EXTINCTION
    #define PT_CLOUD_EXTINCTION 0.1
#endif

#ifndef PT_GROUND_CLOUD_SHADOW
    #define PT_GROUND_CLOUD_SHADOW 0
#endif

const int PT_EVENT_ATMOSPHERE_TOP = 0;
const int PT_EVENT_PLANET = 1;
const int PT_EVENT_MEDIUM = 2;

layout(binding = MOON_TEX_SLOT) uniform sampler2D g_moon_tex;
layout(binding = PMJ_BUF_SLOT) uniform usamplerBuffer g_pmj_samples;
#if PT_CLOUDS
layout(binding = WEATHER_TEX_SLOT) uniform sampler2D g_weather_tex;
layout(binding = CURL_TEX_SLOT) uniform sampler2D g_curl_tex;
layout(binding = NOISE3D_TEX_SLOT) uniform sampler3D g_noise3d_tex;
#endif

struct pt_rng_t {
    uint sample_index;
    uint seed;   // pixel only: a frame term picks another block per frame and breaks the net
    uint pos;    // 2*dim + component, consumed in order
    vec2 pair;   // current dim slot's 2D point
};

pt_rng_t PT_InitRng(const uvec2 pixel, const uint frame_index) {
    pt_rng_t r;
    r.sample_index = frame_index & uint(RAND_SAMPLES_COUNT - 1);
    r.seed = hash(pixel.x + 0x9e3779b9u * pixel.y);
    r.pos = 0u;
    r.pair = vec2(0.0);
    return r;
}

float PT_Rand(inout pt_rng_t r) {
    if ((r.pos & 1u) == 0u) {
        const uint slot = r.pos >> 1u;
        const uint seed = hash_combine(r.seed, slot / uint(RAND_DIMS_COUNT));
        r.pair = get_scrambled_2d_rand(g_pmj_samples, slot & uint(RAND_DIMS_COUNT - 1), seed, r.sample_index);
    }
    const float v = (r.pos & 1u) == 0u ? r.pair.x : r.pair.y;
    ++r.pos;
    return v;
}

float PT_MediumMajorant() {
    const vec3 sigma_t = g_shrd_data.atmosphere.atmosphere_density *
                         (g_shrd_data.atmosphere.rayleigh_scattering.xyz + g_shrd_data.atmosphere.mie_extinction.xyz +
                          g_shrd_data.atmosphere.ozone_absorption.xyz);
    return max3(sigma_t.x, sigma_t.y, sigma_t.z);
}

#if PT_CLOUDS
bool PT_CloudsEnabled() {
    return g_shrd_data.atmosphere.clouds_density > 0.0;
}

float PT_CloudExtinction(const vec3 position) {
    if (!PT_CloudsEnabled()) {
        return 0.0;
    }
    float local_height, height_fraction;
    vec3 up_vector;
    return PT_CLOUD_EXTINCTION *
           GetCloudsDensity(g_weather_tex, g_curl_tex, g_noise3d_tex, position, local_height, height_fraction, up_vector);
}
#endif // PT_CLOUDS

float PT_SampleLocalExtinction(const vec3 position, const vec3 mask, const bool clouds,
                               out atmosphere_medium_t out_medium, out float out_cloud_sigma) {
    vec3 up_vector;
    const float local_height = AtmosphereHeight(position, up_vector);
    out_medium = SampleAtmosphereMedium(local_height);
    out_cloud_sigma = 0.0;
#if PT_CLOUDS
    if (clouds) {
        out_cloud_sigma = PT_CloudExtinction(position);
    }
#endif
    return dot(out_medium.extinction, mask) + out_cloud_sigma;
}

float PT_LocalExtinction(const vec3 position, const vec3 mask, const bool clouds) {
    atmosphere_medium_t medium;
    float cloud_sigma;
    return PT_SampleLocalExtinction(position, mask, clouds, medium, cloud_sigma);
}

#if PT_CLOUDS
float PT_NextCloudBoundary(const vec4 ci, const float t_cur) {
    if (!PT_CloudsEnabled()) {
        return 1e30;
    }
    float t = 1e30;
    if (ci.x > t_cur) {
        t = min(t, ci.x);
    }
    if (ci.y > t_cur) {
        t = min(t, ci.y);
    }
    if (ci.z > t_cur) {
        t = min(t, ci.z);
    }
    if (ci.w > t_cur) {
        t = min(t, ci.w);
    }
    return t;
}

bool PT_InCloud(const vec3 position) {
    if (!PT_CloudsEnabled()) {
        return false;
    }
    vec3 up_vector;
    const float h = AtmosphereHeight(position, up_vector);
    return h >= g_shrd_data.atmosphere.clouds_height_beg && h <= g_shrd_data.atmosphere.clouds_height_end;
}

// Global cloud majorant from GetCloudsDensity's 3.0 ceiling.
float PT_CloudMajorant() {
    return 3.0 * PT_CLOUD_EXTINCTION;
}
#endif // PT_CLOUDS

int PT_TrackFreePath(const vec3 ray_start, const vec3 ray_dir, const float majorant, const vec3 mask,
                     inout pt_rng_t rng, out float out_t, out atmosphere_medium_t out_medium,
                     out float out_cloud_sigma) {
    out_t = 0.0;

    const vec2 atm_intersection = AtmosphereIntersection(ray_start, ray_dir);
    if (atm_intersection.y <= 0.0) {
        return PT_EVENT_ATMOSPHERE_TOP;
    }

    float t_max = atm_intersection.y;
    int boundary = PT_EVENT_ATMOSPHERE_TOP;

    const vec2 planet_intersection = PlanetIntersection(ray_start, ray_dir);
    if (planet_intersection.x > 0.0 && planet_intersection.x < t_max) {
        t_max = planet_intersection.x;
        boundary = PT_EVENT_PLANET;
    }

#if PT_CLOUDS
    const vec4 clouds_intersection = CloudsIntersection(ray_start, ray_dir);
    float seg_end = min(t_max, PT_NextCloudBoundary(clouds_intersection, 0.0));
    float seg_majorant = majorant + (PT_InCloud(ray_start + 0.5 * seg_end * ray_dir) ? PT_CloudMajorant() : 0.0);
#else
    const float seg_majorant = majorant;
#endif

    float t = 0.0;
    for (int i = 0; i < PT_MAX_TRACK_STEPS; ++i) {
#if PT_CLOUDS
        const float step = -log(max(1e-6, PT_Rand(rng))) / seg_majorant;
        if (t + step >= seg_end) {
            t = seg_end;
            if (t >= t_max) {
                out_t = t_max;
                return boundary;
            }
            seg_end = min(t_max, PT_NextCloudBoundary(clouds_intersection, t));
            seg_majorant = majorant + (PT_InCloud(ray_start + 0.5 * (t + seg_end) * ray_dir) ? PT_CloudMajorant() : 0.0);
            continue;
        }
        t += step;
#else
        t += -log(max(1e-6, PT_Rand(rng))) / majorant;
        if (t >= t_max) {
            out_t = t_max;
            return boundary;
        }
#endif
        const vec3 position = ray_start + t * ray_dir;
        atmosphere_medium_t sampled_medium;
        float sampled_sigma;
        const float sigma_t = PT_SampleLocalExtinction(position, mask, true, sampled_medium, sampled_sigma);
        if (PT_Rand(rng) * seg_majorant < sigma_t) {
            out_t = t;
            out_medium = sampled_medium;
            out_cloud_sigma = sampled_sigma;
            return PT_EVENT_MEDIUM;
        }
    }

    out_t = t_max;
    return boundary;
}

float PT_TrackedSunTransmittance(const vec3 position, const vec3 sun_dir, const vec3 mask, const float majorant,
                                 inout pt_rng_t rng, const bool clouds) {
#if PT_CLOUDS
    const bool clouds_on = clouds && PT_CloudsEnabled();
#else
    const bool clouds_on = false;
#endif
    const vec2 atm_intersection = AtmosphereIntersection(position, sun_dir);
    if (atm_intersection.y <= 0.0) {
        return 1.0;
    }
    if (PlanetIntersection(position, sun_dir).x > 0.0) {
        return 0.0;
    }

    float t = 0.0, transmittance = 1.0;
    const float t_max = atm_intersection.y;
#if PT_CLOUDS
    const vec4 clouds_intersection = CloudsIntersection(position, sun_dir);
    float seg_end = min(t_max, clouds_on ? PT_NextCloudBoundary(clouds_intersection, 0.0) : t_max);
    float seg_majorant = majorant + (clouds_on && PT_InCloud(position + 0.5 * seg_end * sun_dir) ? PT_CloudMajorant() : 0.0);
#else
    const float seg_majorant = majorant;
#endif
    for (int i = 0; i < PT_MAX_TRACK_STEPS; ++i) {
#if PT_CLOUDS
        const float step = -log(max(1e-6, PT_Rand(rng))) / seg_majorant;
        if (t + step >= seg_end) {
            t = seg_end;
            if (t >= t_max) {
                break;
            }
            seg_end = min(t_max, clouds_on ? PT_NextCloudBoundary(clouds_intersection, t) : t_max);
            seg_majorant = majorant + (clouds_on && PT_InCloud(position + 0.5 * (t + seg_end) * sun_dir) ? PT_CloudMajorant() : 0.0);
            continue;
        }
        t += step;
#else
        t += -log(max(1e-6, PT_Rand(rng))) / majorant;
        if (t >= t_max) {
            break;
        }
#endif
        const float sigma_t = PT_LocalExtinction(position + t * sun_dir, mask, clouds_on);
#if PT_TR_RATIO
        transmittance *= max(0.0, 1.0 - sigma_t / seg_majorant);
        if (transmittance < 1e-4) {
            return 0.0;
        }
#else
        if (PT_Rand(rng) * seg_majorant < sigma_t) {
            return 0.0;
        }
#endif
    }
    return transmittance;
}

// PhaseMie's internal k is 1.55g - 0.55g^3; the continuation sampler below needs the same k.
float PT_MieK() {
    const float g = min(SKY_MIE_G, 0.9381);
    return 1.55 * g - 0.55 * g * g * g;
}

// Phase of the local scattering mixture (Rayleigh + Mie weighted by their scattering coefficients)
float PT_EvalPhaseMix(const float scattering_ray, const float scattering_mie, const float costh,
                      const float cloud_sigma) {
    float total = scattering_ray + scattering_mie;
    float phase = scattering_ray * PhaseRayleigh(costh) + scattering_mie * PhaseMie(costh, SKY_MIE_G);
#if PT_CLOUDS
    // Cloud phase is wavelength independent (scalar density), so it enters unmasked.
    total += cloud_sigma;
    phase += cloud_sigma * CloudPhaseFunction(costh);
#endif
    if (total <= 0.0) {
        return 1.0 / (4.0 * M_PI);
    }
    return phase / total;
}

float PT_EvalPhase(const atmosphere_medium_t medium, const vec3 mask, const float costh, const float cloud_sigma) {
    return PT_EvalPhaseMix(dot(medium.scattering_ray, mask), dot(medium.scattering_mie, mask), costh, cloud_sigma);
}

// Wavelength mask: one channel per path, output weighted by 3 (spectral tracking trick)
vec3 PT_SampleWavelengthMask(inout pt_rng_t rng) {
    const float u = PT_Rand(rng);
    if (u < 1.0 / 3.0) {
        return vec3(1.0, 0.0, 0.0);
    } else if (u < 2.0 / 3.0) {
        return vec3(0.0, 1.0, 0.0);
    }
    return vec3(0.0, 0.0, 1.0);
}

vec3 PT_SampleUniformSphere(inout pt_rng_t rng) {
    const float z = 1.0 - 2.0 * PT_Rand(rng);
    const float phi = 2.0 * M_PI * PT_Rand(rng);
    const float r = sqrt(max(0.0, 1.0 - z * z));
    return vec3(r * cos(phi), r * sin(phi), z);
}

float PT_RandSlot(inout pt_rng_t r) {
    if ((r.pos & 1u) != 0u) {
        ++r.pos;
    }
    return PT_Rand(r);
}

vec3 PT_PerpAxis(const vec3 axis) {
    const vec3 a = abs(axis);
    if (a.x <= a.y && a.x <= a.z) {
        return normalize(cross(axis, vec3(1.0, 0.0, 0.0)));
    } else if (a.y <= a.z) {
        return normalize(cross(axis, vec3(0.0, 1.0, 0.0)));
    }
    return normalize(cross(axis, vec3(0.0, 0.0, 1.0)));
}

// HG(g) inverse CDF, PBRT form. The cloud's dual-lobe phase is mix(HG(-0.2), HG(0.8), 0.7), so
// drawing a lobe with those weights makes pdf == CloudPhaseFunction and the phase cancels out
float PT_SampleHenyeyGreenstein(const float g, const float xi) {
    if (abs(g) < 1e-4) {
        return 2.0 * xi - 1.0;
    }
    const float b = (1.0 - g * g) / (1.0 - g + 2.0 * g * xi);
    return (1.0 + g * g - b * b) / (2.0 * g);
}

vec3 PT_SamplePhaseDirectionMix(const float scattering_ray, const float scattering_mie, const vec3 in_dir,
                                const float cloud_sigma, inout pt_rng_t rng) {
    float total = scattering_ray + scattering_mie;
#if PT_CLOUDS
    total += cloud_sigma;
#endif
    if (total <= 0.0) {
        return PT_SampleUniformSphere(rng);
    }

    const float xi = PT_RandSlot(rng);
    const float pick = PT_RandSlot(rng) * total;
    float costh;
    if (pick < scattering_ray) {
        // Rayleigh p(costh) = 3*(1+costh^2)/8, Cardano inverse CDF.
        const float q = 4.0 * xi - 2.0;
        const float d = sqrt(q * q + 1.0);
        costh = sign(q + d) * pow(abs(q + d), 1.0 / 3.0) + sign(q - d) * pow(abs(q - d), 1.0 / 3.0);
    } else if (pick < scattering_ray + scattering_mie) {
        // PhaseMie lobe (1-k^2)/(4*PI*(1-k*costh)^2) has a linear-fractional inverse CDF.
        const float k = PT_MieK();
        costh = (2.0 * xi - 1.0 + k) / (2.0 * k * xi + 1.0 - k);
    } else {
#if PT_CLOUDS
        const float lobe = PT_RandSlot(rng);
        const float g = lobe < 0.3 ? CloudPhaseParameters.x : CloudPhaseParameters.y;
        costh = PT_SampleHenyeyGreenstein(g, xi);
#else
        costh = 2.0 * xi - 1.0;
#endif
    }

    const vec3 t1 = PT_PerpAxis(in_dir);
    const vec3 t2 = cross(in_dir, t1);
    const float sin_theta = sqrt(max(0.0, 1.0 - costh * costh));
    const float phi = 2.0 * M_PI * PT_RandSlot(rng);
    return normalize(costh * in_dir + sin_theta * (cos(phi) * t1 + sin(phi) * t2));
}

vec3 PT_SamplePhaseDirection(const atmosphere_medium_t medium, const vec3 mask, const vec3 in_dir,
                             const float cloud_sigma, inout pt_rng_t rng) {
    return PT_SamplePhaseDirectionMix(dot(medium.scattering_ray, mask), dot(medium.scattering_mie, mask), in_dir,
                                      cloud_sigma, rng);
}

vec3 PT_SunDisk(const vec3 ray_dir) {
    if (g_shrd_data.sun_dir.w <= 0.0) {
        return vec3(0.0);
    }
    const float costh = dot(ray_dir, g_shrd_data.sun_dir.xyz);
    const float cos_theta = g_shrd_data.sun_col_point.w;
    const float sun_disk = smoothstep(cos_theta - SKY_SUN_BLEND_VAL, cos_theta + SKY_SUN_BLEND_VAL, costh);
    return sun_disk * g_shrd_data.sun_col_point.xyz / (M_PI * g_shrd_data.sun_dir.w * g_shrd_data.sun_dir.w);
}

vec3 PT_MoonCenter() {
    return g_shrd_data.atmosphere.moon_dir.xyz * g_shrd_data.atmosphere.moon_distance;
}

vec3 PT_MoonSurfaceRadiance(const vec3 point_on_moon) {
    const vec3 normal = normalize(point_on_moon - PT_MoonCenter());
    const float cos_sun = saturate(dot(normal, g_shrd_data.sun_dir.xyz));
    if (cos_sun <= 0.0) {
        return vec3(0.0);
    }

    const float theta = acos(clamp(normal.y, -1.0, 1.0)) / M_PI;
    float phi = atan(normal.z, normal.x);
    if (phi < 0.0) {
        phi += 2.0 * M_PI;
    }
    const vec2 uvs = vec2(fract(0.5 * phi / M_PI), theta);

    const vec3 albedo = SRGBToLinear(YCoCg_to_RGB(textureLod(g_moon_tex, uvs, 0.0)));
    return albedo * (g_shrd_data.sun_col_point.xyz * (SKY_MOON_TEX_SCALE / M_PI)) * cos_sun;
}

float PT_MoonDirectFlux(const vec3 point, const vec3 mask, const float majorant, inout pt_rng_t rng,
                        out vec3 light_dir, const bool clouds) {
    const vec3 moon_center = PT_MoonCenter();
    const vec3 to_center = moon_center - point;
    light_dir = to_center / length(to_center);
    if (PlanetIntersection(point, light_dir).x > 0.0) {
        return 0.0;
    }
    const float transmittance = PT_TrackedSunTransmittance(point, light_dir, mask, majorant, rng, clouds);
    const float sin_rho = g_shrd_data.atmosphere.moon_radius / length(to_center);
    const float omega = 2.0 * M_PI * (1.0 - sqrt(max(0.0, 1.0 - sin_rho * sin_rho)));
    const vec3 sub_observer = moon_center - light_dir * g_shrd_data.atmosphere.moon_radius;
    return transmittance * omega * dot(PT_MoonSurfaceRadiance(sub_observer), mask);
}

vec3 PT_MoonNEE(const vec3 point, const vec3 in_dir, const atmosphere_medium_t medium, const vec3 mask,
                const float cloud_sigma, const float majorant, inout pt_rng_t rng) {
    vec3 light_dir;
    const float flux = PT_MoonDirectFlux(point, mask, majorant, rng, light_dir, true);
    if (flux <= 0.0) {
        return vec3(0.0);
    }
    const float phase = PT_EvalPhase(medium, mask, dot(in_dir, light_dir), cloud_sigma);
    return mask * (phase * flux);
}

vec3 PT_MoonDiskRadiance(const vec3 ray_start, const vec3 ray_dir) {
    if (g_shrd_data.atmosphere.moon_radius <= 0.0) {
        return vec3(0.0);
    }
    const vec3 moon_center = PT_MoonCenter();
    const vec3 to_center = moon_center - ray_start;
    const float dist = length(to_center);
    const float sin_rho = g_shrd_data.atmosphere.moon_radius / dist;
    if (dot(ray_dir, to_center / dist) < sqrt(max(0.0, 1.0 - sin_rho * sin_rho))) {
        return vec3(0.0);
    }
    return PT_MoonSurfaceRadiance(moon_center - to_center / dist * g_shrd_data.atmosphere.moon_radius);
}

vec3 PT_StarsRadiance(const vec3 ray_dir) {
    if (g_shrd_data.atmosphere.stars_brightness <= 0.0) {
        return vec3(0.0);
    }
    const float stars = pow(saturate(stars_noise(ray_dir * 400.0)), SKY_STARS_THRESHOLD);
    return vec3(stars * g_shrd_data.atmosphere.stars_brightness);
}

float PT_GroundRadiance(const vec3 position, const vec3 mask, const float majorant, inout pt_rng_t rng) {
    vec3 up_vector;
    AtmosphereHeight(position, up_vector);
#if IS_DAY_TIME
    const float cos_sun = saturate(dot(up_vector, g_shrd_data.sun_dir.xyz));
    const float transmittance = PT_TrackedSunTransmittance(position, g_shrd_data.sun_dir.xyz, mask, majorant, rng,
                                                           PT_GROUND_CLOUD_SHADOW == 1);
    return dot(g_shrd_data.atmosphere.ground_albedo.xyz, mask) * cos_sun * transmittance *
           dot(g_shrd_data.sun_col_point.xyz, mask);
#else
    if (g_shrd_data.atmosphere.moon_radius <= 0.0) {
        return 0.0;
    }
    vec3 light_dir;
    const float flux = PT_MoonDirectFlux(position, mask, majorant, rng, light_dir, PT_GROUND_CLOUD_SHADOW == 1);
    return dot(g_shrd_data.atmosphere.ground_albedo.xyz, mask) * saturate(dot(up_vector, light_dir)) * flux;
#endif
}

vec3 PT_Integrate(const vec3 ray_start_in, const vec3 ray_dir, const float majorant, inout pt_rng_t rng) {
    if (majorant <= 0.0) {
        return vec3(0.0);
    }

    const vec3 mask = PT_SampleWavelengthMask(rng);
    const float mask_weight = 3.0;

    vec3 radiance = vec3(0.0);
    vec3 ray_start = ray_start_in;

    const vec2 atm_intersection = AtmosphereIntersection(ray_start, ray_dir);
    if (atm_intersection.y <= 0.0) {
        return vec3(0.0);
    }
    if (atm_intersection.x > 0.0) {
        ray_start += ray_dir * atm_intersection.x;
    }

    vec3 position = ray_start;
    vec3 dir = ray_dir;
    float weight = 1.0;

    for (int bounce = 0; bounce < PT_MAX_SCATTER_EVENTS; ++bounce) {
        float t;
        atmosphere_medium_t hit_medium;
        float hit_cloud_sigma = 0.0;
        const int event = PT_TrackFreePath(position, dir, majorant, mask, rng, t, hit_medium, hit_cloud_sigma);

        if (event == PT_EVENT_ATMOSPHERE_TOP) {
            if (bounce == 0) {
                const vec3 boundary = PT_SunDisk(dir) + PT_StarsRadiance(dir) +
                                      PT_MoonDiskRadiance(position, dir);
                radiance += mask * (mask_weight * weight * dot(boundary, mask));
            }
            break;
        }
        if (event == PT_EVENT_PLANET) {
            const float ground = PT_GroundRadiance(position + t * dir, mask, majorant, rng);
            radiance += mask * (mask_weight * weight * ground);
            break;
        }

        const vec3 hit = position + t * dir;
        const atmosphere_medium_t medium = hit_medium;
        const float cloud_sigma = hit_cloud_sigma;
        const float sigma_s = dot(medium.scattering, mask) + cloud_sigma;
        const float sigma_t = dot(medium.extinction, mask) + cloud_sigma;
        const float scatter_test = PT_Rand(rng) * sigma_t;
        if (sigma_s <= 0.0 || scatter_test >= sigma_s) {
            break;
        }
        const float scat_ray = dot(medium.scattering_ray, mask);
        const float scat_mie = dot(medium.scattering_mie, mask);

#if IS_DAY_TIME
        { // Sun NEE (directional, pdf 1, no MIS)
            const float phase = PT_EvalPhaseMix(scat_ray, scat_mie, dot(dir, g_shrd_data.sun_dir.xyz), cloud_sigma);
            const float transmittance = PT_TrackedSunTransmittance(hit, g_shrd_data.sun_dir.xyz, mask, majorant, rng, true);
            radiance += mask * (mask_weight * weight * transmittance * phase *
                                dot(g_shrd_data.sun_col_point.xyz, mask));
        }
#else
        if (g_shrd_data.atmosphere.moon_radius > 0.0) {
            radiance += mask_weight * weight * PT_MoonNEE(hit, dir, medium, mask, cloud_sigma, majorant, rng);
        }
#endif

        // Continue with a new direction
        if (bounce + 1 < PT_MAX_SCATTER_EVENTS) {
            if (bounce >= PT_MIN_SCATTER_EVENTS) {
#if PT_ROULETTE_PROP
                const float p = clamp(PT_ROULETTE_KAPPA * sigma_t / max(majorant, 1e-6),
                                      PT_ROULETTE_P_MIN, 1.0);
#else
                const float p = PT_ROULETTE_P;
#endif
                if (PT_Rand(rng) >= p) {
                    break;
                }
                weight /= p;
            }
            position = hit;
            dir = PT_SamplePhaseDirectionMix(scat_ray, scat_mie, dir, cloud_sigma, rng);
        }
    }

    return radiance;
}

#endif // SKY_PT_COMMON_GLSL
