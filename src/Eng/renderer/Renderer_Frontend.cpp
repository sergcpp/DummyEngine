#include "Renderer.h"

#include <cfloat>

#include <Ren/Context.h>
#include <Ren/utils/Utils.h>
#include <Sys/ThreadPool.h>
#include <Sys/Time_.h>

#include <optick/optick.h>
#include <vtune/ittnotify.h>
extern __itt_domain *__g_itt_domain;

#pragma warning(push)
#pragma warning(disable : 6262) // Function uses a lot of stack

namespace RendererInternal {
bool bbox_test(const float p[3], const float bbox_min[3], const float bbox_max[3]) {
    return p[0] > bbox_min[0] && p[0] < bbox_max[0] && p[1] > bbox_min[1] && p[1] < bbox_max[1] && p[2] > bbox_min[2] &&
           p[2] < bbox_max[2];
}

static const uint32_t bbox_indices[] = {0, 1, 2, 2, 1, 3, 0, 4, 5, 0, 5, 1, 0, 2, 4, 4, 2, 6,
                                        2, 3, 6, 6, 3, 7, 3, 1, 5, 3, 5, 7, 4, 6, 5, 5, 6, 7};

template <typename T> void RadixSort_LSB_Step(const unsigned shift, const T *begin, const T *end, T *begin1) {
    size_t count[0x100] = {};
    for (const T *p = begin; p != end; p++) {
        count[(p->key >> shift) & 0xFFu]++;
    }
    T *bucket[0x100], *q = begin1;
    for (int i = 0; i < 0x100; q += count[i++]) {
        bucket[i] = q;
    }
    for (const T *p = begin; p != end; p++) {
        *bucket[(p->key >> shift) & 0xFFu]++ = *p;
    }
}

template <typename T> void RadixSort_LSB(T *begin, T *end, T *begin1) {
    T *end1 = begin1 + (end - begin);

    for (unsigned shift = 0; shift < sizeof(T::key) * 8; shift += 8) {
        RadixSort_LSB_Step(shift, begin, end, begin1);

        std::swap(begin, begin1);
        std::swap(end, end1);
    }
}

static const Ren::Vec4f ClipFrustumPoints[] = {
    Ren::Vec4f{-1.0f, -1.0f, 0.0f, 1.0f}, Ren::Vec4f{1.0f, -1.0f, 0.0f, 1.0f},
    Ren::Vec4f{1.0f, 1.0f, 0.0f, 1.0f},   Ren::Vec4f{-1.0f, 1.0f, 0.0f, 1.0f},

    Ren::Vec4f{-1.0f, -1.0f, 1.0f, 1.0f}, Ren::Vec4f{1.0f, -1.0f, 1.0f, 1.0f},
    Ren::Vec4f{1.0f, 1.0f, 1.0f, 1.0f},   Ren::Vec4f{-1.0f, 1.0f, 1.0f, 1.0f}};

Ren::Vec3f FindSupport(const Ren::Vec3f &bbox_min, const Ren::Vec3f &bbox_max, const Ren::Vec3f &dir) {
    const Ren::Vec3f points[8] = {bbox_min,
                                  Ren::Vec3f{bbox_min[0], bbox_min[1], bbox_max[2]},
                                  Ren::Vec3f{bbox_min[0], bbox_max[1], bbox_min[2]},
                                  Ren::Vec3f{bbox_min[0], bbox_max[1], bbox_max[2]},
                                  Ren::Vec3f{bbox_max[0], bbox_min[1], bbox_min[2]},
                                  Ren::Vec3f{bbox_max[0], bbox_min[1], bbox_max[2]},
                                  Ren::Vec3f{bbox_max[0], bbox_max[1], bbox_min[2]},
                                  bbox_max};

    Ren::Vec3f ret = points[0];
    float max_dist = Ren::Dot(dir, points[0]);

    for (int i = 1; i < 8; ++i) {
        const float dist = Dot(dir, points[i]);
        if (dist > max_dist) {
            max_dist = dist;
            ret = points[i];
        }
    }

    return ret;
}

static const uint8_t SunShadowUpdatePattern[4] = {
    0b11111111, // update cascade 0 every frame
    0b11111111, // update cascade 1 every frame
    0b01010101, // update cascade 2 once in two frames
    0b00000010  // update cascade 3 once in eight frames
};

static const bool EnableSunCulling = true;

static const uint32_t SkipFrustumCheckBit = (1u << 31u);
static const uint32_t IndexBits = ~SkipFrustumCheckBit;

static Ren::Vec3f bvh_v3(const Phy::Vec3f &v) { return Ren::Vec3f{v[0], v[1], v[2]}; }

void __push_ellipsoids(const Eng::Drawable &dr, const Ren::Mat4f &world_from_object, Eng::DrawList &list);
uint32_t __push_skeletal_mesh(uint32_t skinned_buf_vtx_offset, const Eng::AnimState &as, const Ren::MeshMain &mesh_main,
                              const Ren::MeshCold &mesh_cold, Eng::DrawList &list);
uint32_t __record_texture(std::vector<Eng::TexEntry> &storage, Ren::ImageHandle tex, int prio, uint16_t distance);
void __record_textures(std::vector<Eng::TexEntry> &storage, const Ren::MaterialMain &mat, bool is_animated,
                       uint16_t distance);

extern const Ren::Vec2f PMJSamples64[64];

const Ren::Vec3f SpherePoints64[64] = {
    Ren::Vec3f{-0.606803f, -0.227542f, 0.012615f},  Ren::Vec3f{-0.481812f, 0.298798f, -0.395976f},
    Ren::Vec3f{0.618312f, 0.214611f, 0.536968f},    Ren::Vec3f{-0.128685f, -0.327433f, 0.625708f},
    Ren::Vec3f{0.192858f, 0.849842f, -0.004986f},   Ren::Vec3f{0.070345f, -0.317163f, -0.901680f},
    Ren::Vec3f{-0.723223f, 0.412361f, 0.417792f},   Ren::Vec3f{0.491434f, 0.814199f, -0.050345f},
    Ren::Vec3f{0.359948f, 0.623410f, 0.627263f},    Ren::Vec3f{-0.518696f, -0.024575f, -0.726868f},
    Ren::Vec3f{-0.355859f, -0.779985f, -0.176428f}, Ren::Vec3f{0.427738f, 0.293318f, -0.373164f},
    Ren::Vec3f{0.005584f, -0.386920f, 0.915436f},   Ren::Vec3f{-0.914031f, -0.349442f, -0.077900f},
    Ren::Vec3f{-0.837404f, -0.361165f, 0.123485f},  Ren::Vec3f{-0.084971f, 0.169547f, 0.743860f},
    Ren::Vec3f{-0.502519f, -0.736092f, -0.102331f}, Ren::Vec3f{0.125017f, 0.264481f, -0.395306f},
    Ren::Vec3f{-0.309269f, 0.544252f, 0.598931f},   Ren::Vec3f{0.808337f, -0.309583f, 0.358690f},
    Ren::Vec3f{0.342609f, 0.574856f, 0.731891f},    Ren::Vec3f{-0.369142f, -0.277635f, 0.828141f},
    Ren::Vec3f{-0.761370f, 0.056724f, 0.430617f},   Ren::Vec3f{0.853650f, 0.297862f, -0.028660f},
    Ren::Vec3f{0.381635f, 0.877480f, 0.003563f},    Ren::Vec3f{-0.246290f, -0.559757f, 0.070091f},
    Ren::Vec3f{0.886535f, -0.178696f, -0.029253f},  Ren::Vec3f{-0.681287f, -0.176401f, 0.594572f},
    Ren::Vec3f{0.329836f, 0.193350f, -0.804323f},   Ren::Vec3f{0.733830f, -0.614502f, -0.235493f},
    Ren::Vec3f{0.513047f, 0.397844f, -0.050859f},   Ren::Vec3f{-0.638537f, -0.675933f, 0.059907f},
    Ren::Vec3f{0.492650f, -0.559780f, -0.225643f},  Ren::Vec3f{-0.346062f, 0.800506f, -0.036251f},
    Ren::Vec3f{-0.773794f, 0.547312f, -0.317664f},  Ren::Vec3f{-0.384989f, 0.171319f, -0.665306f},
    Ren::Vec3f{0.888914f, 0.253291f, -0.366396f},   Ren::Vec3f{0.529483f, 0.763411f, 0.316835f},
    Ren::Vec3f{-0.489054f, -0.149932f, -0.695513f}, Ren::Vec3f{0.042801f, -0.753047f, -0.461133f},
    Ren::Vec3f{0.271533f, 0.127114f, -0.928428f},   Ren::Vec3f{-0.299383f, 0.295916f, 0.826113f},
    Ren::Vec3f{0.427705f, 0.481979f, -0.675161f},   Ren::Vec3f{-0.458008f, -0.077514f, 0.548899f},
    Ren::Vec3f{0.730487f, -0.049347f, -0.220412f},  Ren::Vec3f{-0.588273f, -0.689434f, -0.246883f},
    Ren::Vec3f{-0.071152f, -0.904943f, -0.322627f}, Ren::Vec3f{0.719448f, -0.309481f, 0.264545f},
    Ren::Vec3f{-0.808089f, -0.140940f, -0.487782f}, Ren::Vec3f{0.438911f, -0.625750f, -0.494734f},
    Ren::Vec3f{-0.029029f, 0.041587f, -0.754928f},  Ren::Vec3f{0.500826f, 0.211516f, -0.493555f},
    Ren::Vec3f{-0.585930f, 0.138124f, -0.437770f},  Ren::Vec3f{0.388122f, 0.465635f, 0.619553f},
    Ren::Vec3f{-0.054235f, 0.525500f, 0.688979f},   Ren::Vec3f{-0.160195f, 0.817185f, -0.261551f},
    Ren::Vec3f{0.590736f, 0.340311f, 0.465416f},    Ren::Vec3f{0.670968f, -0.408900f, -0.321072f},
    Ren::Vec3f{0.846575f, 0.457948f, -0.176896f},   Ren::Vec3f{-0.039317f, -0.845867f, 0.344816f},
    Ren::Vec3f{-0.188418f, 0.650853f, -0.722110f},  Ren::Vec3f{-0.049262f, -0.840064f, -0.054047f},
    Ren::Vec3f{0.302508f, 0.472284f, -0.806392f},   Ren::Vec3f{0.826094f, -0.222098f, -0.426678f}};

Ren::Vec4f JitterLightOffset(const Eng::eLightType type, const float radius, const Ren::Vec4f &u, const Ren::Vec4f &v,
                             const int sample_index) {
    const Ren::Vec2f sample = PMJSamples64[sample_index % 64];
    if (type == Eng::eLightType::Sphere) {
        const Ren::Vec3f rv = radius * SpherePoints64[sample_index % 64];
        return Ren::Vec4f{rv};
    } else if (type == Eng::eLightType::Rect) {
        return u * (2.0f * sample[0] - 1.0f) + v * (2.0f * sample[1] - 1.0f);
    } else if (type == Eng::eLightType::Disk) {
        Ren::Vec2f offset = 2.0f * sample - Ren::Vec2f(1.0f);
        if (offset[0] != 0.0f && offset[1] != 0.0f) {
            float theta, r;
            if (std::abs(offset[0]) > std::abs(offset[1])) {
                r = offset[0];
                theta = 0.25f * Ren::Pi<float>() * (offset[1] / offset[0]);
            } else {
                r = offset[1];
                theta = 0.5f * Ren::Pi<float>() - 0.25f * Ren::Pi<float>() * (offset[0] / offset[1]);
            }
            offset[0] = r * std::cos(theta);
            offset[1] = r * std::sin(theta);
        }
        return u * offset[0] + v * offset[1];
    } else if (type == Eng::eLightType::Line) {
        return u * (2.0f * sample[0] - 1.0f);
    }
    return Ren::Vec4f{0.0f};
}

__itt_string_handle *itt_gather_str = __itt_string_handle_create("GatherDrawables");
__itt_string_handle *itt_proc_occluders_str = __itt_string_handle_create("ProcessOccluders");
} // namespace RendererInternal

#define REN_UNINITIALIZE_X2(t)                                                                                         \
    t{Ren::Uninitialize}, t { Ren::Uninitialize }
#define REN_UNINITIALIZE_X4(t) REN_UNINITIALIZE_X2(t), REN_UNINITIALIZE_X2(t)
#define REN_UNINITIALIZE_X8(t) REN_UNINITIALIZE_X4(t), REN_UNINITIALIZE_X4(t)

#define BBOX_POINTS(min, max)                                                                                          \
    {(min)[0], (min)[1], (min)[2]}, {(max)[0], (min)[1], (min)[2]}, {(min)[0], (min)[1], (max)[2]},                    \
        {(max)[0], (min)[1], (max)[2]}, {(min)[0], (max)[1], (min)[2]}, {(max)[0], (max)[1], (min)[2]},                \
        {(min)[0], (max)[1], (max)[2]}, {                                                                              \
        (max)[0], (max)[1], (max)[2]                                                                                   \
    }

#define _CROSS(x, y)                                                                                                   \
    { (x)[1] * (y)[2] - (x)[2] * (y)[1], (x)[2] * (y)[0] - (x)[0] * (y)[2], (x)[0] * (y)[1] - (x)[1] * (y)[0] }

void Eng::Renderer::GatherDrawables(const SceneData &scene, const Ren::Camera &cam, const Ren::Camera &ext_cam,
                                    DrawList &list) {
    using namespace RendererInternal;
    using namespace Ren;

    OPTICK_EVENT();
    __itt_task_begin(__g_itt_domain, __itt_null, __itt_null, itt_gather_str);

    const uint64_t iteration_start = Sys::GetTimeUs();

    list.frame_index = frame_index_;
    list.accum_epoch = accum_epoch_;
    list.draw_cam = cam;
    list.ext_cam = ext_cam;
    list.env = EnvironmentWeak{scene.env, scene.origin};

    list.decals_atlas = &scene.decals_atlas;
    // list.probe_storage = &scene.probe_storage;

    // mask render settings with what renderer itself is capable of
    list.render_settings &= settings;

    if (list.render_settings.debug_freeze) {
        return;
    }

    list.lights.clear();
    list.decals.clear();
    list.probes.clear();
    list.ellipsoids.clear();
    list.portals.clear();

    list.instance_indices.clear();
    list.shadow_batches.clear();
    list.basic_batches.clear();
    list.custom_batches.clear();

    list.shadow_lists.count = 0;
    list.shadow_regions.count = 0;

    list.skin_transforms.clear();
    list.skin_regions.clear();
    list.shape_keys_data.count = 0;
    list.skin_vertices_count = 0;

    for (auto &rt : list.rt_geo_instances) {
        rt.count = 0;
    }
    for (auto &rt : list.rt_obj_instances) {
        rt.count = 0;
    }

    list.volume_to_update = int(frame_index_ % PROBE_VOLUMES_COUNT);
    if (scene.bvh.root() != Phy::BVH_NO_NODE) {
        const Phy::dyn_bvh_node_t &root_node = scene.bvh.nodes()[scene.bvh.root()];
        list.bbox_min = bvh_v3(root_node.bbox_min);
        list.bbox_max = bvh_v3(root_node.bbox_max);
    }

    list.visible_textures.clear();
    list.desired_textures.clear();

    list.world_origin = scene.origin;

    const Ren::StoragesRef &storages = ctx_.storages();

    const bool culling_enabled = list.render_settings.enable_culling;
    const bool lighting_enabled = list.render_settings.enable_lights;
    const bool decals_enabled = list.render_settings.enable_decals;
    const bool shadows_enabled = (list.render_settings.shadows_quality != eShadowsQuality::Off);
    const bool shadows_jitter_enabled = list.render_settings.enable_shadow_jitter;
    const bool rt_shadows_enabled = (list.render_settings.shadows_quality == eShadowsQuality::Raytraced);
    const bool volumetrics_enabled = (list.render_settings.vol_quality != eVolQuality::Off);

    if (!lighting_enabled) {
        list.env.sun_col = {};
    }

    const auto render_mask = Ren::Bitmask<Drawable::eVisibility>(list.draw_cam.render_mask());
    const auto gi_mask = Ren::Bitmask<AccStructure::eRayType>(AccStructure::eRayType::Camera) |
                         AccStructure::eRayType::Diffuse | AccStructure::eRayType::Specular |
                         AccStructure::eRayType::Refraction | AccStructure::eRayType::Shadow;

    int pipeline_index = int(eFwdPipeline::FrontfaceDraw);
    if (list.render_settings.debug_wireframe) {
        pipeline_index = int(eFwdPipeline::Wireframe);
    }

    if (!list.render_settings.enable_lightmap) {
        pipeline_index += int(eFwdPipeline::_Count);
    }

    const bool deferred_shading =
        list.render_settings.render_mode == eRenderMode::Deferred && !list.render_settings.debug_wireframe;

    litem_to_lsource_.clear();
    ditem_to_decal_.count = 0;
    decals_boxes_.count = 0;

    if (proc_objects_capacity_ < scene.objects.size()) {
        proc_objects_capacity_ = 1;
        while (proc_objects_capacity_ < scene.objects.size()) {
            proc_objects_capacity_ *= 2;
        }
        proc_objects_ = std::make_unique<ProcessedObjData[]>(proc_objects_capacity_);
    }
    memset(proc_objects_.get(), 0xff, sizeof(ProcessedObjData) * scene.objects.size());

    Ren::Frustum rt_z_frustums[ITEM_GRID_RES_Z];
    list.ext_cam.ExtractSubFrustums(1, 1, ITEM_GRID_RES_Z, rt_z_frustums);

    // retrieve pointers to components for fast access
    const auto *transforms = (Transform *)scene.comp_store[CompTransform]->SequentialData();
    const auto *drawables = (Drawable *)scene.comp_store[CompDrawable]->SequentialData();
    const auto *occluders = (Occluder *)scene.comp_store[CompOccluder]->SequentialData();
    // const auto *lightmaps = (Lightmap *)scene.comp_store[CompLightmap]->SequentialData();
    const auto *lights_src = (LightSource *)scene.comp_store[CompLightSource]->SequentialData();
    const auto *decals = (Decal *)scene.comp_store[CompDecal]->SequentialData();
    const auto *probes = (LightProbe *)scene.comp_store[CompProbe]->SequentialData();
    const auto *anims = (AnimState *)scene.comp_store[CompAnimState]->SequentialData();
    const auto *acc_structs = (AccStructure *)scene.comp_store[CompAccStructure]->SequentialData();

    const uint32_t skinned_buf_vtx_offset = skinned_buf1_vtx_.offset / 16;

    const Mat4f &view_from_world = list.draw_cam.view_matrix(), &clip_from_view = list.draw_cam.proj_matrix();

    swCullCtxResize(&cull_ctx_, SW_CULL_SUBTILE_X * (ctx_.w() / SW_CULL_SUBTILE_X), 4 * (ctx_.h() / 4),
                    list.draw_cam.near());
    swCullCtxClear(&cull_ctx_);

    const Mat4f view_from_identity = view_from_world *Mat4f{1.0f},
                clip_from_identity = clip_from_view * view_from_identity;

    uint32_t stack[MAX_STACK_SIZE];
    uint32_t stack_size = 0;

    /**********************************************************************************/
    /*                                OCCLUDERS PROCESSING                            */
    /**********************************************************************************/

    const uint64_t occluders_start = Sys::GetTimeUs();

    OPTICK_PUSH("OCCLUDERS");
    __itt_task_begin(__g_itt_domain, __itt_null, __itt_null, itt_proc_occluders_str);

    const Mat4f &cull_view_from_world = view_from_world, &cull_clip_from_view = list.draw_cam.proj_matrix();

    const auto bvh_nodes = scene.bvh.nodes();
    if (scene.bvh.root() != Phy::BVH_NO_NODE) {
        // Rasterize occluder meshes
        stack[stack_size++] = scene.bvh.root();

        while (stack_size && culling_enabled) {
            const uint32_t cur = stack[--stack_size] & IndexBits;
            uint32_t skip_frustum_check = (stack[stack_size] & SkipFrustumCheckBit);
            const Phy::dyn_bvh_node_t *n = &bvh_nodes[cur];

            if (!skip_frustum_check) {
                const eVisResult res = list.draw_cam.CheckFrustumVisibility(bvh_v3(n->bbox_min), bvh_v3(n->bbox_max));
                if (res == eVisResult::Invisible) {
                    continue;
                } else if (res == eVisResult::FullyVisible) {
                    skip_frustum_check = SkipFrustumCheckBit;
                }
            }

            if (!Phy::bvh_is_leaf(*n)) {
                assert(stack_size + 2 <= MAX_STACK_SIZE);
                stack[stack_size++] = skip_frustum_check | Phy::bvh_left_child(*n);
                stack[stack_size++] = skip_frustum_check | Phy::bvh_right_child(*n);
            } else {
                const SceneObject &obj = scene.objects[Phy::bvh_prim_id(*n)];

                const uint32_t occluder_flags = CompTransformBit | CompOccluderBit;
                if ((obj.comp_mask & occluder_flags) == occluder_flags) {
                    const Transform &tr = transforms[obj.components[CompTransform]];

                    // Node has slightly enlarged bounds, so we need to check object's bounding box here
                    if (!skip_frustum_check &&
                        list.draw_cam.CheckFrustumVisibility(tr.bbox_min_ws, tr.bbox_max_ws) == eVisResult::Invisible) {
                        continue;
                    }

                    const Mat4f view_from_object = cull_view_from_world * tr.world_from_object,
                                clip_from_object = cull_clip_from_view * view_from_object;

                    const Occluder &occ = occluders[obj.components[CompOccluder]];
                    const auto &[mesh_main, mesh_cold] = storages.meshes[occ.mesh];

                    SWcull_surf surf[64];
                    int surf_count = 0;

                    for (const auto &grp : mesh_cold.groups) {
                        SWcull_surf *_surf = &surf[surf_count++];

                        _surf->type = SW_OCCLUDER;
                        _surf->prim_type = SW_TRIANGLES;
                        _surf->index_type = SW_UNSIGNED_INT;
                        _surf->attribs = mesh_cold.attribs.data();
                        _surf->indices = ((const uint8_t *)mesh_cold.indices.data() + grp.byte_offset);
                        _surf->stride = 13 * sizeof(float);

                        _surf->count = SWuint(grp.num_indices);
                        _surf->xform = ValuePtr(clip_from_object);
                    }

                    swCullCtxSubmitCullSurfs(&cull_ctx_, surf, surf_count);
                }
            }
        }
    }

    OPTICK_POP();
    __itt_task_end(__g_itt_domain);

    /**********************************************************************************/
    /*                        MESHES/LIGHTS/DECALS/PROBES GATHERING                   */
    /**********************************************************************************/

    OPTICK_PUSH("MAIN GATHERING");

    const uint64_t main_gather_start = Sys::GetTimeUs();

    if (scene.bvh.root() != Phy::BVH_NO_NODE) {
        Ren::Frustum z_frustums[ITEM_GRID_RES_Z];
        list.draw_cam.ExtractSubFrustums(1, 1, ITEM_GRID_RES_Z, z_frustums);

        std::future<void> futures[2 * ITEM_GRID_RES_Z];

        const uint64_t CompMask =
            (CompDrawableBit | CompAccStructureBit | CompDecalBit | CompLightSourceBit | CompProbeBit);
        for (auto it = temp_visible_objects_.begin(); it != temp_visible_objects_.end(); ++it) {
            it->val.objects.clear();
            it->val.count = 0;
        }
        for (auto it = scene.object_counts.cbegin(); it != scene.object_counts.cend(); ++it) {
            VisObjStorage &s = temp_visible_objects_[it->key & CompMask];
            s.objects.resize(s.objects.size() + it->val);
        }
        for (int i = 0; i < ITEM_GRID_RES_Z; ++i) {
            futures[i] = threads_.Enqueue(GatherObjectsForZSlice_Job, std::ref(z_frustums[i]), std::ref(scene),
                                          list.draw_cam.world_position(), clip_from_identity, CompMask, &cull_ctx_,
                                          0b00000001, proc_objects_.get(), std::ref(temp_visible_objects_));
        }

        const uint64_t RTCompMask = (CompAccStructureBit | CompLightSourceBit);
        for (auto it = temp_rt_visible_objects_.begin(); it != temp_rt_visible_objects_.end(); ++it) {
            it->val.objects.clear();
            it->val.count = 0;
        }
        for (auto it = scene.object_counts.cbegin(); it != scene.object_counts.cend(); ++it) {
            VisObjStorage &s = temp_rt_visible_objects_[it->key & RTCompMask];
            s.objects.resize(s.objects.size() + it->val);
        }
        for (int i = 0; i < ITEM_GRID_RES_Z; ++i) {
            futures[ITEM_GRID_RES_Z + i] = threads_.Enqueue(
                GatherObjectsForZSlice_Job, std::ref(rt_z_frustums[i]), std::ref(scene), list.draw_cam.world_position(),
                Ren::Mat4f{}, RTCompMask, nullptr, 0b00000010, proc_objects_.get(), std::ref(temp_rt_visible_objects_));
        }

        /////

        for (int i = 0; i < ITEM_GRID_RES_Z; ++i) {
            futures[i].wait();
        }

        for (auto it = temp_visible_objects_.begin(); it != temp_visible_objects_.end(); ++it) {
            if (it->key & CompDrawableBit) {
                for (const VisObj i : Ren::Span<VisObj>{it->val.objects.data(), it->val.count.load()}) {
                    const SceneObject &obj = scene.objects[i.index];

                    const Transform &tr = transforms[obj.components[CompTransform]];
                    const Drawable &dr = drawables[obj.components[CompDrawable]];
                    if (!bool(dr.vis_mask & render_mask)) {
                        continue;
                    }
                    const auto &[mesh_main, mesh_cold] = storages.meshes[dr.mesh];

                    const float cam_dist = Distance(cam.world_position(), 0.5f * (tr.bbox_min_ws + tr.bbox_max_ws));
                    const auto cam_dist_u8 = uint8_t(std::min(255 * cam_dist / 500.0f, 255.0f));
                    const uint16_t cam_dist_u16 = uint16_t(0xffffu * (cam_dist / 500.0f));

                    uint32_t base_vertex = mesh_main.attribs_buf1.sub.offset / 16;

                    if (obj.comp_mask & CompAnimStateBit) {
                        const AnimState &as = anims[obj.components[CompAnimState]];
                        base_vertex = __push_skeletal_mesh(skinned_buf_vtx_offset, as, mesh_main, mesh_cold, list);
                    }
                    proc_objects_[i.index].base_vertex = base_vertex;

                    __push_ellipsoids(dr, tr.world_from_object, list);

                    const uint32_t indices_start = mesh_main.indices_buf.sub.offset;
                    const Ren::Span<const Ren::tri_group_t> groups = mesh_cold.groups;
                    for (int j = 0; j < int(groups.size()); ++j) {
                        const Ren::tri_group_t &grp = groups[j];

                        const MaterialHandle front_mat =
                            (j >= dr.material_override.size()) ? grp.front_mat : dr.material_override[j][0];
                        const Ren::MaterialMain &front_main = storages.materials[front_mat].first;

                        __record_textures(list.visible_textures, front_main, (obj.comp_mask & CompAnimStateBit),
                                          cam_dist_u16);

                        if (!deferred_shading || (front_main.flags & eMatFlags::CustomShaded)) {
                            custom_draw_batch_t &fwd_batch = list.custom_batches.emplace_back();

                            fwd_batch.alpha_blend_bit = (front_main.flags & eMatFlags::AlphaBlend) ? 1 : 0;
                            fwd_batch.pipe_id = front_main.pipelines[pipeline_index].index;
                            fwd_batch.alpha_test_bit = (front_main.flags & eMatFlags::AlphaTest) ? 1 : 0;
                            fwd_batch.depth_write_bit = (front_main.flags & eMatFlags::DepthWrite) ? 1 : 0;
                            fwd_batch.two_sided_bit = (front_main.flags & eMatFlags::TwoSided) ? 1 : 0;
                            if (!ctx_.capabilities.bindless_texture) {
                                fwd_batch.mat_id = front_mat.index;
                            } else {
                                fwd_batch.mat_id = 0;
                            }
                            fwd_batch.cam_dist = (front_main.flags & eMatFlags::AlphaBlend) ? uint32_t(cam_dist_u8) : 0;
                            fwd_batch.indices_offset = (indices_start + grp.byte_offset) / sizeof(uint32_t);
                            fwd_batch.base_vertex = base_vertex;
                            fwd_batch.indices_count = grp.num_indices;
                            fwd_batch.instance_index = i.index;
                            fwd_batch.material_index = int32_t(front_mat.index);
                            fwd_batch.instance_count = 1;
                        }

                        { // detph fill and gbuffer draw (in deferred mode)
                            list.basic_batches.reserve(list.basic_batches.size() + 3);
                            basic_draw_batch_t &base_batch = list.basic_batches.emplace_back();

                            base_batch.type_bits = basic_draw_batch_t::TypeSimple;
                            if (obj.comp_mask & CompAnimStateBit) {
                                base_batch.type_bits = basic_draw_batch_t::TypeSkinned;
                            } else if (obj.comp_mask & CompVegStateBit) {
                                base_batch.type_bits = basic_draw_batch_t::TypeVege;
                            }

                            base_batch.alpha_blend_bit = (front_main.flags & eMatFlags::AlphaBlend) ? 1 : 0;
                            base_batch.alpha_test_bit = (front_main.flags & eMatFlags::AlphaTest) ? 1 : 0;
                            base_batch.moving_bit = (obj.last_change_mask & CompTransformBit) ? 1 : 0;
                            base_batch.two_sided_bit = (front_main.flags & eMatFlags::TwoSided) ? 1 : 0;
                            base_batch.indices_offset = (indices_start + grp.byte_offset) / sizeof(uint32_t);
                            base_batch.base_vertex = base_vertex;
                            base_batch.indices_count = grp.num_indices;
                            base_batch.instance_index = i.index;
                            base_batch.material_index = int32_t(front_mat.index);
                            base_batch.instance_count = 1;

                            if (front_main.flags & eMatFlags::Emissive) {
                                basic_draw_batch_t &emissive_batch = list.basic_batches.emplace_back(base_batch);
                                emissive_batch.emissive_bit = 1;
                            }

                            const MaterialHandle back_mat =
                                (j >= dr.material_override.size()) ? grp.back_mat : dr.material_override[j][1];
                            if (front_mat != back_mat) {
                                const Ren::MaterialMain &back_main = storages.materials[back_mat].first;
                                __record_textures(list.visible_textures, back_main, (obj.comp_mask & CompAnimStateBit),
                                                  cam_dist_u16);

                                basic_draw_batch_t &back_batch = list.basic_batches.emplace_back(base_batch);
                                back_batch.back_sided_bit = 1;
                                back_batch.alpha_test_bit = (back_main.flags & eMatFlags::AlphaTest) ? 1 : 0;
                                back_batch.material_index = int32_t(back_mat.index);
                            }
                        }
                    }
                }
            }
            if (volumetrics_enabled && (it->key & CompAccStructureBit)) {
                for (const VisObj i : Ren::Span<VisObj>{it->val.objects.data(), it->val.count.load()}) {
                    const SceneObject &obj = scene.objects[i.index];

                    const Transform &tr = transforms[obj.components[CompTransform]];
                    const AccStructure &acc = acc_structs[obj.components[CompAccStructure]];
                    if (!(acc.vis_mask & AccStructure::eRayType::Volume)) {
                        continue;
                    }
                    const auto &[mesh_main, mesh_cold] = storages.meshes[acc.mesh];
                    if (mesh_cold.blas && list.rt_obj_instances[2].count < MAX_RT_OBJ_INSTANCES_TOTAL) {
                        const Mat4f world_from_object_trans = Transpose(tr.world_from_object);

                        rt_obj_instance_t &new_instance =
                            list.rt_obj_instances[2].data[list.rt_obj_instances[2].count++];
                        memcpy(new_instance.xform, ValuePtr(world_from_object_trans), 12 * sizeof(float));
                        memcpy(new_instance.bbox_min_ws, ValuePtr(tr.bbox_min_ws), 3 * sizeof(float));
                        new_instance.geo_index = list.rt_geo_instances[2].count;
                        new_instance.geo_count = 0;
                        new_instance.mask = uint8_t(acc.vis_mask);
                        memcpy(new_instance.bbox_max_ws, ValuePtr(tr.bbox_max_ws), 3 * sizeof(float));
                        new_instance.blas = mesh_cold.blas;

                        const uint32_t indices_start = mesh_main.indices_buf.sub.offset;
                        const Ren::Span<const Ren::tri_group_t> groups = mesh_cold.groups;
                        for (int j = 0; j < int(groups.size()); ++j) {
                            const Ren::tri_group_t &grp = groups[j];

                            const Ren::MaterialHandle vol_mat =
                                (j >= acc.material_override.size()) ? grp.vol_mat : acc.material_override[j][2];
                            if (!vol_mat) {
                                continue;
                            }

                            rt_geo_instance_t &geo = list.rt_geo_instances[2].data[list.rt_geo_instances[2].count++];
                            geo.indices_start = (indices_start + grp.byte_offset) / sizeof(uint32_t);
                            geo.vertices_start = mesh_main.attribs_buf1.sub.offset / 16;
                            geo.material_index = vol_mat.index;
                            geo.flags = 0;

                            ++new_instance.geo_count;
                        }
                        if (!new_instance.geo_count) {
                            --list.rt_obj_instances[2].count;
                        }
                    }
                }
            }
            if (lighting_enabled && (it->key & CompLightSourceBit) && litem_to_lsource_.size() < MAX_LIGHTS_TOTAL) {
                for (const VisObj i : Ren::Span<VisObj>{it->val.objects.data(), it->val.count.load()}) {
                    const SceneObject &obj = scene.objects[i.index];

                    const Transform &tr = transforms[obj.components[CompTransform]];
                    const LightSource &light = lights_src[obj.components[CompLightSource]];

                    if (light.power > 0.0f) {
                        auto pos = Vec4f{light.offset[0], light.offset[1], light.offset[2], 1.0f};
                        pos = tr.world_from_object * pos;
                        pos /= pos[3];

                        auto dir = Vec4f{-light.dir[0], -light.dir[1], -light.dir[2], 0.0f};
                        dir = tr.world_from_object * dir;

                        const auto u = tr.world_from_object *Vec4f{0.5f * light.width, 0.0f, 0.0f, 0.0f};
                        const auto v = tr.world_from_object *Vec4f{0.0f, 0.0f, 0.5f * light.height, 0.0f};

                        litem_to_lsource_.emplace_back(obj.components[CompLightSource]);
                        proc_objects_[i.index].li_index = int32_t(list.lights.size());
                        light_item_t &ls = list.lights.emplace_back();

                        if (!(light.flags & eLightFlags::SkyPortal)) {
                            ls.col[0] = light.power * light.col[0] / light.area;
                            ls.col[1] = light.power * light.col[1] / light.area;
                            ls.col[2] = light.power * light.col[2] / light.area;
                        } else {
                            ls.col[0] = Ren::Pi<float>() * scene.env.env_col[0];
                            ls.col[1] = Ren::Pi<float>() * scene.env.env_col[1];
                            ls.col[2] = Ren::Pi<float>() * scene.env.env_col[2];
                            list.portals.emplace_back(uint32_t(list.lights.size() - 1));
                        }
                        ls.type_and_flags = uint32_t(light.type);
                        ls.type_and_flags |= (light.flags & eLightFlags::SkyPortal) ? LIGHT_PORTAL_BIT : 0;
                        ls.type_and_flags |= (light.flags & eLightFlags::AffectDiffuse) ? LIGHT_DIFFUSE_BIT : 0;
                        ls.type_and_flags |= (light.flags & eLightFlags::AffectSpecular) ? LIGHT_SPECULAR_BIT : 0;
                        ls.type_and_flags |= (light.flags & eLightFlags::AffectVolume) ? LIGHT_VOLUME_BIT : 0;
                        memcpy(ls.pos, &pos[0], 3 * sizeof(float));
                        ls.radius = light._radius;
                        memcpy(ls.dir, &dir[0], 3 * sizeof(float));
                        ls.spot = light.spot_angle;
                        memcpy(ls.u, ValuePtr(u), 3 * sizeof(float));
                        ls.shadowreg_index = -1;
                        memcpy(ls.v, ValuePtr(v), 3 * sizeof(float));
                        ls.blend = light.spot_blend;
                        if (shadows_jitter_enabled) {
                            pos += JitterLightOffset(light.type, ls.radius, u, v, list.frame_index);
                        }
                        memcpy(ls.shadow_pos, &pos[0], 3 * sizeof(float));
                    }
                }
            }
            if (decals_enabled && (it->key & CompDecalBit) && ditem_to_decal_.count < MAX_DECALS_TOTAL) {
                for (const VisObj i : Ren::Span<VisObj>{it->val.objects.data(), it->val.count.load()}) {
                    const SceneObject &obj = scene.objects[i.index];

                    const Transform &tr = transforms[obj.components[CompTransform]];
                    const Decal &decal = decals[obj.components[CompDecal]];

                    const Mat4f &_view_from_object = decal.view, &_clip_from_view = decal.proj;

                    const Mat4f _view_from_world = _view_from_object * tr.object_from_world,
                                clip_from_world = _clip_from_view * _view_from_world;

                    const Mat4f world_from_clip = Inverse(clip_from_world);

                    Vec3f bbox_min = Vec3f{std::numeric_limits<float>::max()},
                          bbox_max = Vec3f{std::numeric_limits<float>::lowest()};

                    for (int k = 0; k < 8; k++) {
                        Vec4f p = world_from_clip * ClipFrustumPoints[k];
                        p /= p[3];

                        bbox_min = Min(bbox_min, Vec3f{p});
                        bbox_max = Max(bbox_max, Vec3f{p});
                    }

                    ditem_to_decal_.data[ditem_to_decal_.count++] = &decal;
                    decals_boxes_.data[decals_boxes_.count++] = {bbox_min, bbox_max};

                    const Mat4f clip_from_world_transposed = Transpose(clip_from_world);

                    decal_item_t &de = list.decals.emplace_back();
                    memcpy(&de.mat[0][0], &clip_from_world_transposed[0][0], 12 * sizeof(float));
                    memcpy(&de.mask[0], &decal.mask[0], 4 * sizeof(float));
                    memcpy(&de.diff[0], &decal.diff[0], 4 * sizeof(float));
                    memcpy(&de.norm[0], &decal.norm[0], 4 * sizeof(float));
                    memcpy(&de.spec[0], &decal.spec[0], 4 * sizeof(float));
                }
            }
            if ((it->key & CompProbeBit) && list.probes.size() < MAX_PROBES_TOTAL) {
                for (const VisObj i : Ren::Span<VisObj>{it->val.objects.data(), it->val.count.load()}) {
                    const SceneObject &obj = scene.objects[i.index];

                    const Transform &tr = transforms[obj.components[CompTransform]];
                    const LightProbe &probe = probes[obj.components[CompProbe]];

                    auto pos = Vec4f{probe.offset[0], probe.offset[1], probe.offset[2], 1.0f};
                    pos = tr.world_from_object * pos;
                    pos /= pos[3];

                    probe_item_t &pr = list.probes.emplace_back();
                    pr.layer = float(probe.layer_index);
                    pr.radius = probe.radius;
                    memcpy(&pr.position[0], &pos[0], 3 * sizeof(float));
                    for (int k = 0; k < 4; k++) {
                        pr.sh_coeffs[0][k] = probe.sh_coeffs[k][0];
                        pr.sh_coeffs[1][k] = probe.sh_coeffs[k][1];
                        pr.sh_coeffs[2][k] = probe.sh_coeffs[k][2];
                    }
                }
            }
        }

        for (int i = ITEM_GRID_RES_Z; i < 2 * ITEM_GRID_RES_Z; ++i) {
            futures[i].wait();
        }

        VisObjStorage &rt_objects = temp_rt_visible_objects_[CompAccStructureBit];
        if (rt_objects.count > MAX_RT_OBJ_INSTANCES_GI) {
            OPTICK_EVENT("SORT RT INSTANCES");

            std::partial_sort(rt_objects.objects.data(), rt_objects.objects.data() + MAX_RT_OBJ_INSTANCES_GI,
                              rt_objects.objects.data() + rt_objects.count.load(),
                              [&](const VisObj lhs, const VisObj rhs) {
                                  const SceneObject &lhs_obj = scene.objects[lhs.index];
                                  const SceneObject &rhs_obj = scene.objects[rhs.index];

                                  const float lhs_area = acc_structs[lhs_obj.components[CompAccStructure]].surf_area;
                                  const float rhs_area = acc_structs[rhs_obj.components[CompAccStructure]].surf_area;

                                  return (lhs_area * lhs_area) / lhs.dist2 > (rhs_area * rhs_area) / rhs.dist2;
                              });
        }

        rt_objects.objects.resize(std::min(rt_objects.count.load(), MAX_RT_OBJ_INSTANCES_GI));

        for (const VisObj i : Ren::Span<VisObj>{rt_objects.objects.data(), rt_objects.objects.size()}) {
            const SceneObject &obj = scene.objects[i.index];

            const Transform &tr = transforms[obj.components[CompTransform]];
            const AccStructure &acc = acc_structs[obj.components[CompAccStructure]];
            if (!(acc.vis_mask & gi_mask)) {
                continue;
            }
            const auto &[mesh_main, mesh_cold] = storages.meshes[acc.mesh];

            rt_obj_instance_t &new_instance = list.rt_obj_instances[0].data[list.rt_obj_instances[0].count++];
            memcpy(new_instance.xform, ValuePtr(Transpose(tr.world_from_object)), 12 * sizeof(float));
            memcpy(new_instance.bbox_min_ws, ValuePtr(tr.bbox_min_ws), 3 * sizeof(float));
            new_instance.geo_index = list.rt_geo_instances[0].count;
            new_instance.geo_count = 0;
            new_instance.mask = uint8_t(acc.vis_mask);
            memcpy(new_instance.bbox_max_ws, ValuePtr(tr.bbox_max_ws), 3 * sizeof(float));
            new_instance.blas = mesh_cold.blas;

            const uint32_t indices_start = mesh_main.indices_buf.sub.offset;
            const Ren::Span<const Ren::tri_group_t> groups = mesh_cold.groups;
            for (int j = 0; j < int(groups.size()); ++j) {
                const Ren::tri_group_t &grp = groups[j];

                const Ren::MaterialHandle front_mat =
                    (j >= acc.material_override.size()) ? grp.front_mat : acc.material_override[j][0];
                const Ren::MaterialMain &front_main = storages.materials[front_mat].first;

                const Ren::MaterialHandle back_mat =
                    (j >= acc.material_override.size()) ? grp.back_mat : acc.material_override[j][1];
                const Ren::MaterialMain &back_main = storages.materials[back_mat].first;

                rt_geo_instance_t &geo = list.rt_geo_instances[0].data[list.rt_geo_instances[0].count++];
                geo.indices_start = (indices_start + grp.byte_offset) / sizeof(uint32_t);
                geo.vertices_start = mesh_main.attribs_buf1.sub.offset / 16;
                assert(front_mat.index < 0xffff && back_mat.index < 0xffff);
                geo.material_index = front_mat.index;
                if (!(front_main.flags & Ren::eMatFlags::AlphaTest) &&
                    !(front_main.flags & Ren::eMatFlags::AlphaBlend)) {
                    geo.material_index |= MATERIAL_SOLID_BIT;
                }
                geo.material_index |= (back_mat.index << 16);
                if (!(back_main.flags & Ren::eMatFlags::AlphaTest) && !(back_main.flags & Ren::eMatFlags::AlphaBlend)) {
                    geo.material_index |= (MATERIAL_SOLID_BIT << 16);
                }
                geo.flags = 0;

                ++new_instance.geo_count;
            }
        }

        if (lighting_enabled) {
            VisObjStorage &rt_lights = temp_rt_visible_objects_[CompLightSourceBit];
            for (const VisObj i : Ren::Span<VisObj>{rt_lights.objects.data(), rt_lights.count.load()}) {
                const SceneObject &obj = scene.objects[i.index];

                const Transform &tr = transforms[obj.components[CompTransform]];
                const LightSource &light = lights_src[obj.components[CompLightSource]];

                if (proc_objects_[i.index].li_index != -1) {
                    continue;
                }

                if (light.power > 0.0f) {
                    auto pos = Vec4f{light.offset[0], light.offset[1], light.offset[2], 1.0f};
                    pos = tr.world_from_object * pos;
                    pos /= pos[3];

                    auto dir = Vec4f{-light.dir[0], -light.dir[1], -light.dir[2], 0.0f};
                    dir = tr.world_from_object * dir;

                    const auto u = tr.world_from_object *Vec4f{0.5f * light.width, 0.0f, 0.0f, 0.0f};
                    const auto v = tr.world_from_object *Vec4f{0.0f, 0.0f, 0.5f * light.height, 0.0f};

                    litem_to_lsource_.emplace_back(obj.components[CompLightSource]);
                    light_item_t &ls = list.lights.emplace_back();

                    if (!(light.flags & eLightFlags::SkyPortal)) {
                        ls.col[0] = light.power * light.col[0] / light.area;
                        ls.col[1] = light.power * light.col[1] / light.area;
                        ls.col[2] = light.power * light.col[2] / light.area;
                    } else {
                        ls.col[0] = Ren::Pi<float>() * scene.env.env_col[0];
                        ls.col[1] = Ren::Pi<float>() * scene.env.env_col[1];
                        ls.col[2] = Ren::Pi<float>() * scene.env.env_col[2];
                        list.portals.emplace_back(uint32_t(list.lights.size() - 1));
                    }
                    ls.type_and_flags = uint32_t(light.type);
                    ls.type_and_flags |= (light.flags & eLightFlags::SkyPortal) ? LIGHT_PORTAL_BIT : 0;
                    ls.type_and_flags |= (light.flags & eLightFlags::AffectDiffuse) ? LIGHT_DIFFUSE_BIT : 0;
                    ls.type_and_flags |= (light.flags & eLightFlags::AffectSpecular) ? LIGHT_SPECULAR_BIT : 0;
                    ls.type_and_flags |= (light.flags & eLightFlags::AffectVolume) ? LIGHT_VOLUME_BIT : 0;
                    memcpy(ls.pos, &pos[0], 3 * sizeof(float));
                    ls.radius = light._radius;
                    memcpy(ls.dir, &dir[0], 3 * sizeof(float));
                    ls.spot = light.spot_angle;
                    memcpy(ls.u, ValuePtr(u), 3 * sizeof(float));
                    ls.shadowreg_index = -1;
                    memcpy(ls.v, ValuePtr(v), 3 * sizeof(float));
                    ls.blend = light.spot_blend;
                    if (shadows_jitter_enabled) {
                        pos += JitterLightOffset(light.type, ls.radius, u, v, list.frame_index);
                    }
                    memcpy(ls.shadow_pos, &pos[0], 3 * sizeof(float));
                }
            }
        }
    }

    OPTICK_POP();

    /**********************************************************************************/
    /*                                SHADOWMAP GATHERING                             */
    /**********************************************************************************/

    OPTICK_PUSH("SHADOW GATHERING");
    const uint64_t shadow_gather_start = Sys::GetTimeUs();

    if (lighting_enabled && scene.bvh.root() != Phy::BVH_NO_NODE && shadows_enabled &&
        Length2(list.env.sun_dir) > 0.9f && Length2(list.env.sun_col) > FLT_EPSILON && list.env.sun_dir[1] < 0.0f) {
        const Phy::dyn_bvh_node_t &root_node = scene.bvh.nodes()[scene.bvh.root()];
        const Ren::Vec3f root_min = bvh_v3(root_node.bbox_min), root_max = bvh_v3(root_node.bbox_max);
        // Reserve space for sun shadow
        int sun_shadow_pos[2] = {0, 0};
        int sun_shadow_res[2];
        if (shadow_splitter_.FindNode(sun_shadow_pos, sun_shadow_res) == -1 || sun_shadow_res[0] != SUN_SHADOW_RES ||
            sun_shadow_res[1] != SUN_SHADOW_RES) {
            shadow_splitter_.Clear();

            sun_shadow_res[0] = SUN_SHADOW_RES;
            sun_shadow_res[1] = SUN_SHADOW_RES;

            const int id = shadow_splitter_.Allocate(sun_shadow_res, sun_shadow_pos);
            assert(id != -1 && sun_shadow_pos[0] == 0 && sun_shadow_pos[1] == 0);
        }

        // Planes, that define shadow map splits
        const float far_planes[] = {float(SHADOWMAP_CASCADE0_DIST), float(SHADOWMAP_CASCADE1_DIST),
                                    float(SHADOWMAP_CASCADE2_DIST)};
        const float near_planes[] = {list.draw_cam.near(), 0.9f * far_planes[0], 0.9f * far_planes[1]};

        // Reserved positions for sun shadowmap
        const int OneCascadeRes = SUN_SHADOW_RES / 2;
        const int map_positions[][2] = {{0, 0}, {OneCascadeRes, 0}, {0, OneCascadeRes}, {OneCascadeRes, OneCascadeRes}};

        // Choose up vector for shadow camera
        const Vec3f &light_dir = -list.env.sun_dir;
        auto cam_up = Vec3f{1.0f, 0.0f, 0.0f};
        if (fabsf(light_dir[1]) < 0.999f) {
            cam_up = Vec3f{0.0f, 1.0f, 0.0f};
        }

        // Calculate side vector of shadow camera
        const Vec3f cam_side = Normalize(Cross(light_dir, cam_up));
        cam_up = Cross(cam_side, light_dir);

        const float max_dist = Distance(root_min, root_max);
        const Vec3f view_dir = list.draw_cam.view_dir();

        // Gather drawables for each cascade
        for (int casc = 0; casc < 4; ++casc) {
            Mat4f tmp_cam_world_from_clip;
            Vec3f bounding_center;
            float bounding_radius;
            if (casc == 3) {
                bounding_center = 0.5f * (root_min + root_max);
                bounding_radius = 0.5f * max_dist;
            } else {
                Camera temp_cam = list.draw_cam;
                temp_cam.Perspective(Ren::eZRange::OneToZero, list.draw_cam.angle(), list.draw_cam.aspect(),
                                     Ren::Vec2f{near_planes[casc], far_planes[casc]});
                temp_cam.UpdatePlanes();

                const Mat4f &tmp_cam_view_from_world = temp_cam.view_matrix(),
                            &tmp_cam_clip_from_view = temp_cam.proj_matrix();

                const Mat4f tmp_cam_clip_from_world = tmp_cam_clip_from_view * tmp_cam_view_from_world;
                tmp_cam_world_from_clip = Inverse(tmp_cam_clip_from_world);

                bounding_radius = temp_cam.GetBoundingSphere(bounding_center);
                if (casc == 0 && bounding_radius > 0.5f * max_dist) {
                    // scene is very small, just use the whole bounds
                    bounding_center = 0.5f * (root_min + root_max);
                    bounding_radius = 0.5f * max_dist;
                }
            }
            float object_dim_thres = 0.0f;

            Vec3f cam_target = bounding_center;

            { // Snap camera movement to shadow map pixels
                const float move_step = (2 * bounding_radius) / (0.5f * SUN_SHADOW_RES);
                //                      |_shadow map extent_|   |_res of one cascade_|

                // Project target on shadow cam view matrix
                float _dot_f = Dot(cam_target, light_dir), _dot_s = Dot(cam_target, cam_side),
                      _dot_u = Dot(cam_target, cam_up);

                // Snap coordinates to pixels
                _dot_f = std::round(_dot_f / move_step) * move_step;
                _dot_s = std::round(_dot_s / move_step) * move_step;
                _dot_u = std::round(_dot_u / move_step) * move_step;

                // Update target coordinates in world space
                cam_target = _dot_f * light_dir + _dot_s * cam_side + _dot_u * cam_up;

                // Set object size requirenment
                object_dim_thres = 2.0f * move_step;
            }

            const Vec3f cam_support1 = FindSupport(root_min, root_max, light_dir);
            const Vec3f cam_center = cam_target + fabsf(Dot(cam_support1 - cam_target, light_dir)) * light_dir;
            const float cam_extents = Distance(cam_center, cam_target) + bounding_radius;

            list.sun_shadow_bounds[casc] = bounding_radius;

            Camera shadow_cam;
            shadow_cam.SetupView(cam_center, cam_target, cam_up);
            shadow_cam.Orthographic(Ren::eZRange::OneToZero, -bounding_radius, bounding_radius, bounding_radius,
                                    -bounding_radius, Ren::Vec2f{0.0f, cam_extents});
            shadow_cam.UpdatePlanes();

            const Mat4f sh_clip_from_world = shadow_cam.proj_matrix() * shadow_cam.view_matrix();

            shadow_list_t &sh_list = list.shadow_lists.data[list.shadow_lists.count++];

            sh_list.shadow_map_pos[0] = map_positions[casc][0];
            sh_list.shadow_map_pos[1] = map_positions[casc][1];
            sh_list.shadow_map_size[0] = OneCascadeRes;
            sh_list.shadow_map_size[1] = OneCascadeRes;
            sh_list.shadow_batch_start = uint32_t(list.shadow_batches.size());
            sh_list.shadow_batch_count = 0;
            sh_list.cam_near = shadow_cam.near();
            sh_list.cam_far = shadow_cam.far();
            sh_list.bias[0] = -scene.env.sun_shadow_bias[0];
            sh_list.bias[1] = -scene.env.sun_shadow_bias[1];
            sh_list.dirty = false;

            Frustum sh_clip_frustum;
            if (casc == 3) {
                sh_clip_frustum = shadow_cam.frustum();

                sh_list.scissor_test_pos[0] = sh_list.shadow_map_pos[0];
                sh_list.scissor_test_pos[1] = sh_list.shadow_map_pos[1];
                sh_list.scissor_test_size[0] = sh_list.shadow_map_size[0];
                sh_list.scissor_test_size[1] = sh_list.shadow_map_size[1];
            } else {
                Vec4f frustum_points[8] = {REN_UNINITIALIZE_X8(Vec4f)};

                for (int k = 0; k < 8; k++) {
                    frustum_points[k] = tmp_cam_world_from_clip * ClipFrustumPoints[k];
                    frustum_points[k] /= frustum_points[k][3];
                }

                Vec2f fr_points_proj[8] = {REN_UNINITIALIZE_X8(Vec2f)};

                for (int k = 0; k < 8; k++) {
                    Vec4f projected_p = sh_clip_from_world * frustum_points[k];
                    projected_p /= projected_p[3];

                    fr_points_proj[k] = Vec2f{projected_p};
                }

                Vec2i frustum_edges[] = {Vec2i{0, 1}, Vec2i{1, 2}, Vec2i{2, 3}, Vec2i{3, 0}, Vec2i{4, 5}, Vec2i{5, 6},
                                         Vec2i{6, 7}, Vec2i{7, 4}, Vec2i{0, 4}, Vec2i{1, 5}, Vec2i{2, 6}, Vec2i{3, 7}};

                int silhouette_edges[12], silhouette_edges_count = 0;

                for (int i = 0; i < 12; i++) {
                    const int k1 = frustum_edges[i][0], k2 = frustum_edges[i][1];

                    int last_sign = 0;
                    bool is_silhouette = true;

                    for (int k = 0; k < 8; k++) {
                        if (k == k1 || k == k2) {
                            continue;
                        }

                        const float d = (fr_points_proj[k][0] - fr_points_proj[k1][0]) *
                                            (fr_points_proj[k2][1] - fr_points_proj[k1][1]) -
                                        (fr_points_proj[k][1] - fr_points_proj[k1][1]) *
                                            (fr_points_proj[k2][0] - fr_points_proj[k1][0]);

                        const int sign = (d > 0.0f) ? 1 : -1;

                        if (last_sign && sign != last_sign) {
                            is_silhouette = false;
                            break;
                        }

                        last_sign = sign;
                    }

                    if (is_silhouette) {
                        silhouette_edges[silhouette_edges_count++] = i;
                        if (last_sign == 1) {
                            std::swap(frustum_edges[i][0], frustum_edges[i][1]);
                        }

                        const float x_diff0 = (fr_points_proj[k1][0] - fr_points_proj[k2][0]);
                        const bool is_vertical0 = std::abs(x_diff0) < FLT_EPSILON;
                        const float slope0 =
                                        is_vertical0 ? 0.0f : (fr_points_proj[k1][1] - fr_points_proj[k2][1]) / x_diff0,
                                    b0 = is_vertical0 ? fr_points_proj[k1][0]
                                                      : (fr_points_proj[k1][1] - slope0 * fr_points_proj[k1][0]);

                        // Check if it is a duplicate
                        for (int k = 0; k < silhouette_edges_count - 1; k++) {
                            const int j = silhouette_edges[k];

                            const float x_diff1 =
                                (fr_points_proj[frustum_edges[j][0]][0] - fr_points_proj[frustum_edges[j][1]][0]);
                            const bool is_vertical1 = std::abs(x_diff1) < FLT_EPSILON;
                            const float slope1 = is_vertical1 ? 0.0f
                                                              : (fr_points_proj[frustum_edges[j][0]][1] -
                                                                 fr_points_proj[frustum_edges[j][1]][1]) /
                                                                    x_diff1,
                                        b1 = is_vertical1 ? fr_points_proj[frustum_edges[j][0]][0]
                                                          : fr_points_proj[frustum_edges[j][0]][1] -
                                                                slope1 * fr_points_proj[frustum_edges[j][0]][0];

                            if (is_vertical1 == is_vertical0 && std::abs(slope1 - slope0) < 0.001f &&
                                std::abs(b1 - b0) < 0.001f) {
                                silhouette_edges_count--;
                                break;
                            }
                        }
                    }
                }

                assert(silhouette_edges_count <= 6);

                sh_clip_frustum.planes_count = silhouette_edges_count;
                sh_list.view_frustum_outline_count = 2 * silhouette_edges_count;

                auto scissor_min = Vec2i{SHADOWMAP_WIDTH}, scissor_max = Vec2i{0};

                for (int i = 0; i < silhouette_edges_count; i++) {
                    const Vec2i edge = frustum_edges[silhouette_edges[i]];

                    const auto p1 = Vec3f{frustum_points[edge[0]]}, p2 = Vec3f{frustum_points[edge[1]]};

                    // Extrude edge in direction of light
                    const Vec3f p3 = p2 + light_dir;

                    // Construct clipping plane
                    sh_clip_frustum.planes[i] = Plane{p1, p2, p3};

                    // Store projected points for debugging
                    sh_list.view_frustum_outline[2 * i + 0] = fr_points_proj[edge[0]];
                    sh_list.view_frustum_outline[2 * i + 1] = fr_points_proj[edge[1]];

                    // Find region for scissor test
                    const auto p1i = Vec2i{
                        sh_list.shadow_map_pos[0] + int((0.5f * sh_list.view_frustum_outline[2 * i + 0][0] + 0.5f) *
                                                        float(sh_list.shadow_map_size[0])),
                        sh_list.shadow_map_pos[1] + int((0.5f * sh_list.view_frustum_outline[2 * i + 0][1] + 0.5f) *
                                                        float(sh_list.shadow_map_size[1]))};

                    const auto p2i = Vec2i{
                        sh_list.shadow_map_pos[0] + int((0.5f * sh_list.view_frustum_outline[2 * i + 1][0] + 0.5f) *
                                                        float(sh_list.shadow_map_size[0])),
                        sh_list.shadow_map_pos[1] + int((0.5f * sh_list.view_frustum_outline[2 * i + 1][1] + 0.5f) *
                                                        float(sh_list.shadow_map_size[1]))};

                    const auto scissor_margin = Vec2i{2}; // shadow uses 5x5 filter

                    scissor_min = Min(scissor_min, Min(p1i - scissor_margin, p2i - scissor_margin));
                    scissor_max = Max(scissor_max, Max(p1i + scissor_margin, p2i + scissor_margin));
                }

                scissor_min = Max(scissor_min, Vec2i{0});
                scissor_max = Min(
                    scissor_max, Vec2i{map_positions[casc][0] + OneCascadeRes, map_positions[casc][1] + OneCascadeRes});

                sh_list.scissor_test_pos[0] = scissor_min[0];
                sh_list.scissor_test_pos[1] = scissor_min[1];
                sh_list.scissor_test_size[0] = scissor_max[0] - scissor_min[0];
                sh_list.scissor_test_size[1] = scissor_max[1] - scissor_min[1];

                // add near and far planes
                sh_clip_frustum.planes[sh_clip_frustum.planes_count++] = shadow_cam.frustum_plane(eCamPlane::Near);
                sh_clip_frustum.planes[sh_clip_frustum.planes_count++] = shadow_cam.frustum_plane(eCamPlane::Far);
            }

            shadow_map_region_t &reg = list.shadow_regions.data[list.shadow_regions.count++];

            reg.transform = Vec4f{float(sh_list.shadow_map_pos[0]) / SHADOWMAP_WIDTH,
                                  float(sh_list.shadow_map_pos[1]) / SHADOWMAP_HEIGHT,
                                  float(sh_list.shadow_map_size[0]) / SHADOWMAP_WIDTH,
                                  float(sh_list.shadow_map_size[1]) / SHADOWMAP_HEIGHT};

            const float cached_dist = Distance(list.draw_cam.world_position(), sun_shadow_cache_[casc].view_pos),
                        cached_dir_dist = Distance(view_dir, sun_shadow_cache_[casc].view_dir);

            // discard cached cascade if view change was significant
            sun_shadow_cache_[casc].valid &= (cached_dist < 1.0f && cached_dir_dist < 0.1f);

            const uint8_t pattern_bit = (1u << uint8_t(frame_index_ % 8));
            bool should_update = rt_shadows_enabled || (pattern_bit & SunShadowUpdatePattern[casc]) != 0;

            if (EnableSunCulling && casc != 0 && casc != 3 && should_update) {
                // Check if cascade is visible to main camera

                const float p_min[2] = {-1.0f, -1.0f};
                const float p_max[2] = {1.0f, 1.0f};
                const float dist = near_planes[casc];

                should_update &= swCullCtxTestRect(&cull_ctx_, p_min, p_max, dist) != 0;
            }

            if (sun_shadow_cache_[casc].valid && !should_update) {
                // keep this cascade unchanged
                reg.clip_from_world = sun_shadow_cache_[casc].clip_from_world;
                if (sun_shadow_cache_[casc].world_origin != scene.origin) {
                    const Ren::Vec3f origin_diff = Ren::Vec3f(scene.origin - sun_shadow_cache_[casc].world_origin);
                    reg.clip_from_world = Ren::Translate(reg.clip_from_world, origin_diff);
                }
                continue;
            } else {
                reg.clip_from_world = sh_clip_from_world;

                sun_shadow_cache_[casc].valid = true;
                sun_shadow_cache_[casc].view_pos = list.draw_cam.world_position();
                sun_shadow_cache_[casc].view_dir = view_dir;
                sun_shadow_cache_[casc].clip_from_world = sh_clip_from_world;
                sun_shadow_cache_[casc].world_origin = scene.origin;
            }

            const int ZSliceCount = (casc + 1) * 6;
            Ren::Frustum z_frustums[24];

            const float z_beg = -sh_clip_frustum.planes[sh_clip_frustum.planes_count - 2].d;
            const float z_end = sh_clip_frustum.planes[sh_clip_frustum.planes_count - 1].d;

            for (int i = 0; i < ZSliceCount; ++i) {
                z_frustums[i] = sh_clip_frustum;

                const float k_near = float(i) / ZSliceCount;
                const float k_far = float(i + 1) / ZSliceCount;

                z_frustums[i].planes[sh_clip_frustum.planes_count - 2].d = -(z_beg + k_near * (z_end - z_beg));
                z_frustums[i].planes[sh_clip_frustum.planes_count - 1].d = z_beg + k_far * (z_end - z_beg);
            }

            std::future<void> futures[24];

            uint64_t CompMask = CompDrawableBit;
            if (rt_shadows_enabled) {
                CompMask |= CompAccStructureBit;
            }
            for (auto it = temp_visible_objects_.begin(); it != temp_visible_objects_.end(); ++it) {
                it->val.objects.clear();
                it->val.count = 0;
            }
            for (auto it = scene.object_counts.cbegin(); it != scene.object_counts.cend(); ++it) {
                VisObjStorage &s = temp_visible_objects_[it->key & CompMask];
                s.objects.resize(s.objects.size() + it->val);
            }
            for (int i = 0; i < ZSliceCount; ++i) {
                futures[i] =
                    threads_.Enqueue(GatherObjectsForZSlice_Job, std::ref(z_frustums[i]), std::ref(scene),
                                     shadow_cam.world_position(), Ren::Mat4f{}, CompMask, nullptr, (0b00000100 << casc),
                                     proc_objects_.get(), std::ref(temp_visible_objects_));
            }

            for (int i = 0; i < ZSliceCount; ++i) {
                futures[i].wait();
            }

            /////

            for (auto it = temp_visible_objects_.begin(); it != temp_visible_objects_.end(); ++it) {
                for (const VisObj i : Ren::Span<VisObj>{it->val.objects.data(), it->val.count.load()}) {
                    const SceneObject &obj = scene.objects[i.index];

                    const Transform &tr = transforms[obj.components[CompTransform]];
                    const Drawable &dr = drawables[obj.components[CompDrawable]];
                    if ((dr.vis_mask & Drawable::eVisibility::Shadow) == 0) {
                        continue;
                    }

                    if ((tr.bbox_max_ws[0] - tr.bbox_min_ws[0]) < object_dim_thres &&
                        (tr.bbox_max_ws[1] - tr.bbox_min_ws[1]) < object_dim_thres &&
                        (tr.bbox_max_ws[2] - tr.bbox_min_ws[2]) < object_dim_thres) {
                        continue;
                    }

                    const auto &[mesh_main, mesh_cold] = storages.meshes[dr.mesh];

                    if (proc_objects_[i.index].base_vertex == 0xffffffff) {
                        proc_objects_[i.index].base_vertex = mesh_main.attribs_buf1.sub.offset / 16;

                        if (obj.comp_mask & CompAnimStateBit) {
                            const AnimState &as = anims[obj.components[CompAnimState]];
                            proc_objects_[i.index].base_vertex =
                                __push_skeletal_mesh(skinned_buf_vtx_offset, as, mesh_main, mesh_cold, list);
                        }
                    }

                    if (casc != 3 && proc_objects_[i.index].rt_sh_index == -1 &&
                        (obj.comp_mask & CompAccStructureBit)) {
                        proc_objects_[i.index].rt_sh_index = list.rt_obj_instances[1].count;

                        const AccStructure &acc = acc_structs[obj.components[CompAccStructure]];
                        const auto &[acc_mesh_main, acc_mesh_cold] = storages.meshes[acc.mesh];

                        if (acc_mesh_cold.blas && list.rt_obj_instances[1].count < MAX_RT_OBJ_INSTANCES_TOTAL) {
                            const Mat4f world_from_object_trans = Transpose(tr.world_from_object);

                            rt_obj_instance_t &new_instance =
                                list.rt_obj_instances[1].data[list.rt_obj_instances[1].count++];
                            memcpy(new_instance.xform, ValuePtr(world_from_object_trans), 12 * sizeof(float));
                            memcpy(new_instance.bbox_min_ws, ValuePtr(tr.bbox_min_ws), 3 * sizeof(float));
                            new_instance.geo_index = list.rt_geo_instances[1].count;
                            new_instance.geo_count = 0;
                            new_instance.mask = uint8_t(acc.vis_mask);
                            memcpy(new_instance.bbox_max_ws, ValuePtr(tr.bbox_max_ws), 3 * sizeof(float));
                            new_instance.blas = acc_mesh_cold.blas;

                            const uint32_t indices_start = acc_mesh_main.indices_buf.sub.offset;
                            const Ren::Span<const Ren::tri_group_t> groups = acc_mesh_cold.groups;
                            for (int j = 0; j < int(groups.size()); ++j) {
                                const Ren::tri_group_t &grp = groups[j];

                                const Ren::MaterialHandle front_mat =
                                    (j >= acc.material_override.size()) ? grp.front_mat : acc.material_override[j][0];
                                const Ren::MaterialMain &front_main = storages.materials[front_mat].first;

                                const Ren::MaterialHandle back_mat =
                                    (j >= acc.material_override.size()) ? grp.back_mat : acc.material_override[j][1];
                                const Ren::MaterialMain &back_main = storages.materials[back_mat].first;

                                const Ren::Bitmask<Ren::eMatFlags> mat_flags = front_main.flags;
                                if (mat_flags & Ren::eMatFlags::AlphaBlend) {
                                    // Include only opaque surfaces
                                    continue;
                                }

                                rt_geo_instance_t &geo =
                                    list.rt_geo_instances[1].data[list.rt_geo_instances[1].count++];
                                geo.indices_start = (indices_start + grp.byte_offset) / sizeof(uint32_t);
                                geo.vertices_start = acc_mesh_main.attribs_buf1.sub.offset / 16;
                                assert(front_mat.index < 0xffff && back_mat.index < 0xffff);
                                geo.material_index = front_mat.index;
                                if (!(front_main.flags & Ren::eMatFlags::AlphaTest) &&
                                    !(front_main.flags & Ren::eMatFlags::AlphaBlend)) {
                                    geo.material_index |= MATERIAL_SOLID_BIT;
                                }
                                geo.material_index |= (back_mat.index << 16);
                                if (!(back_main.flags & Ren::eMatFlags::AlphaTest) &&
                                    !(back_main.flags & Ren::eMatFlags::AlphaBlend)) {
                                    geo.material_index |= (MATERIAL_SOLID_BIT << 16);
                                }
                                geo.flags = 0;

                                ++new_instance.geo_count;
                            }
                            if (!new_instance.geo_count) {
                                --list.rt_obj_instances[1].count;
                            }
                        }
                    }

                    const Ren::Span<const Ren::tri_group_t> groups = mesh_cold.groups;
                    for (int j = 0; j < int(groups.size()); ++j) {
                        const Ren::tri_group_t &grp = groups[j];

                        const MaterialHandle front_mat =
                            (j >= dr.material_override.size()) ? grp.front_mat : dr.material_override[j][0];
                        const MaterialMain &front_main = storages.materials[front_mat].first;

                        if ((front_main.flags & eMatFlags::AlphaTest) && front_main.textures.size() > 4 &&
                            front_main.textures[4]) {
                            // assume only the fourth texture gives transparency
                            __record_texture(list.visible_textures, front_main.textures[4], 0, 0xffffu);
                        }

                        list.basic_batches.reserve(list.shadow_batches.size() + 2);
                        basic_draw_batch_t &batch = list.shadow_batches.emplace_back();

                        batch.type_bits = basic_draw_batch_t::TypeSimple;
                        // we do not care if it is skinned
                        if (obj.comp_mask & CompVegStateBit) {
                            batch.type_bits = basic_draw_batch_t::TypeVege;
                        }

                        const MaterialHandle back_mat =
                            (j >= dr.material_override.size()) ? grp.back_mat : dr.material_override[j][1];
                        const MaterialMain &back_main = storages.materials[back_mat].first;

                        const bool simple_twosided =
                            (front_main.flags & eMatFlags::TwoSided) ||
                            (!(front_main.flags & eMatFlags::AlphaTest) && !(back_main.flags & eMatFlags::AlphaTest));

                        batch.alpha_blend_bit = (front_main.flags & eMatFlags::AlphaBlend) ? 1 : 0;
                        batch.alpha_test_bit = (front_main.flags & eMatFlags::AlphaTest) ? 1 : 0;
                        batch.moving_bit = 0;
                        batch.two_sided_bit = simple_twosided ? 1 : 0;
                        batch.indices_offset = (mesh_main.indices_buf.sub.offset + grp.byte_offset) / sizeof(uint32_t);
                        batch.base_vertex = proc_objects_[i.index].base_vertex;
                        batch.indices_count = grp.num_indices;
                        batch.instance_index = i.index;
                        batch.material_index =
                            ((front_main.flags & eMatFlags::AlphaBlend) || (front_main.flags & eMatFlags::AlphaTest) ||
                             (batch.type_bits == basic_draw_batch_t::TypeVege))
                                ? int32_t(front_mat.index)
                                : 0;
                        batch.instance_count = 1;

                        if (!simple_twosided && front_mat != back_mat) {
                            if ((back_main.flags & eMatFlags::AlphaTest) && back_main.textures.size() > 4 &&
                                back_main.textures[4]) {
                                // assume only the fourth texture gives transparency
                                __record_texture(list.visible_textures, back_main.textures[4], 0, 0xffffu);
                            }

                            basic_draw_batch_t &back_batch = list.shadow_batches.emplace_back(batch);
                            back_batch.back_sided_bit = 1;
                            back_batch.alpha_blend_bit = (back_main.flags & eMatFlags::AlphaBlend) ? 1 : 0;
                            back_batch.alpha_test_bit = (back_main.flags & eMatFlags::AlphaTest) ? 1 : 0;
                            back_batch.material_index = int32_t(back_mat.index);
                        }
                    }
                }
            }

            sh_list.shadow_batch_count = uint32_t(list.shadow_batches.size()) - sh_list.shadow_batch_start;
            sh_list.dirty = true;
        }
    }

    { // Setup clouds shadow projection
        const Ren::Vec3f &light_dir =
            (-list.env.sun_dir[1] > -0.025) ? -list.env.sun_dir : -Ren::Vec3f{0.707f, 0.707f, 0.0f};
        auto cam_up = Ren::Vec3f{1.0f, 0.0f, 0.0f};
        if (fabsf(light_dir[1]) < 0.999f) {
            cam_up = Ren::Vec3f{0.0f, 1.0f, 0.0f};
        }

        const Ren::Vec3f cam_target = Ren::Vec3f{0.0f, list.env.atmosphere.viewpoint_height, 0.0f};
        const Ren::Vec3f cam_center = cam_target + 50000.0f * light_dir;

        const Ren::Vec3f cam_side = Normalize(Cross(light_dir, cam_up));
        cam_up = Cross(cam_side, light_dir);

        const float BoundingRadius = 64000.0f;

        Ren::Camera shadow_cam;
        shadow_cam.SetupView(cam_center, cam_target, cam_up);
        shadow_cam.Orthographic(Ren::eZRange::OneToZero, -BoundingRadius, BoundingRadius, BoundingRadius,
                                -BoundingRadius, Ren::Vec2f{0.0f, 50000.0f});
        shadow_cam.UpdatePlanes();

        list.cloud_sh_clip_from_world = shadow_cam.proj_matrix() * shadow_cam.view_matrix();
        list.cloud_sh_world_from_clip = Inverse(list.cloud_sh_clip_from_world);
    }

    const Vec3f cam_pos = cam.world_position();

    for (int i = 0; i < int(list.lights.size()) && shadows_enabled; i++) {
        light_item_t &l = list.lights[i];
        const uint32_t lsource_index = litem_to_lsource_[i];
        const LightSource *ls = &lights_src[lsource_index];

        if (!(ls->flags & eLightFlags::CastShadow)) {
            continue;
        }

        auto light_center = Vec3f{l.pos[0], l.pos[1], l.pos[2]};
        const float distance = Distance(light_center, cam_pos);
        if (shadows_jitter_enabled) {
            light_center = Vec3f{l.shadow_pos[0], l.shadow_pos[1], l.shadow_pos[2]};
        }

        const int ShadowResolutions[][2] = {{512, 512}, {256, 256}, {128, 128}, {64, 64}};

        SmallVector<ShadReg *, 6> regions;
        if (ls->type == eLightType::Sphere || ls->type == eLightType::Line) {
            regions.resize(6, nullptr);
        } else if (ls->type == eLightType::Rect || ls->type == eLightType::Disk) {
            regions.resize(5, nullptr);
        } else {
            regions.resize(1, nullptr);
        }
        bool all_initialized = true;

        // Find already allocated regions
        for (int r = 0; r < int(regions.size()); ++r) {
            // choose resolution based on distance
            int res_index = std::min(int(distance * 0.02f), 4);
            if (!shadows_jitter_enabled && ls->radius > 0.5f) {
                // make large light softer
                res_index = std::min(res_index + 1, 4);
            }
            if (!shadows_jitter_enabled && (ls->flags & eLightFlags::SkyPortal)) {
                // make portal light softer
                res_index = std::min(res_index + 1, 4);
            }

            for (int j = 0; j < int(allocated_shadow_regions_.count); j++) {
                ShadReg &reg = allocated_shadow_regions_.data[j];
                if (reg.ls_index == lsource_index && reg.reg_index == r) {
                    if (reg.size[0] != ShadowResolutions[res_index][0] ||
                        reg.size[1] != ShadowResolutions[res_index][1]) {
                        // free and reallocate region
                        shadow_splitter_.Free(reg.pos);
                        reg = allocated_shadow_regions_.data[--allocated_shadow_regions_.count];
                    } else {
                        regions[r] = &reg;
                    }
                    break;
                }
            }

            // Try to allocate best resolution possible
            // TODO: make all regions use the same resolution
            for (; res_index < 4 && !regions[r]; res_index++) {
                int alloc_res[2] = {ShadowResolutions[res_index][0], ShadowResolutions[res_index][1]};
                if (r < 4 && (ls->type == eLightType::Rect || ls->type == eLightType::Disk)) {
                    // allocate half of a region
                    alloc_res[1] /= 2;
                }
                int pos[2];
                int node = shadow_splitter_.Allocate(alloc_res, pos);
                if (node == -1 && allocated_shadow_regions_.count) {
                    ShadReg *oldest = &allocated_shadow_regions_.data[0];
                    for (int j = 0; j < int(allocated_shadow_regions_.count); j++) {
                        if (allocated_shadow_regions_.data[j].last_visible < oldest->last_visible) {
                            oldest = &allocated_shadow_regions_.data[j];
                        }
                    }
                    if ((scene.update_counter - oldest->last_visible) > 10) {
                        // kick out one of old cached regions
                        shadow_splitter_.Free(oldest->pos);
                        *oldest = allocated_shadow_regions_.data[--allocated_shadow_regions_.count];
                        // try again to insert
                        node = shadow_splitter_.Allocate(alloc_res, pos);
                    }
                }
                if (node != -1) {
                    regions[r] = &allocated_shadow_regions_.data[allocated_shadow_regions_.count++];
                    regions[r]->ls_index = lsource_index;
                    regions[r]->reg_index = r;
                    regions[r]->pos[0] = pos[0];
                    regions[r]->pos[1] = pos[1];
                    regions[r]->size[0] = ShadowResolutions[res_index][0];
                    regions[r]->size[1] = ShadowResolutions[res_index][1];
                    regions[r]->last_update = regions[r]->last_visible = 0xffffffff;
                }
            }

            all_initialized &= (regions[r] != nullptr);
        }

        if (all_initialized) {
            const auto light_dir = Vec3f{-l.dir[0], -l.dir[1], -l.dir[2]};
            const auto light_side = Vec3f{l.u[0], l.u[1], l.u[2]};
            const auto light_up = Vec3f{l.v[0], l.v[1], l.v[2]};

            float light_angle = 100.0f;
            // if (ls->type == eLightType::Point) {
            //     light_angle = 2.0f * std::acos(l.spot) * 180.0f / Pi<float>();
            // }

            l.shadowreg_index = int(list.shadow_regions.count);

            for (int k = 0; k < int(regions.size()); ++k) {
                ShadReg *region = regions[k];

                Vec3f _light_dir, _light_up;
                if (k == 0 || k == 1) {
                    _light_dir = (k == 0) ? light_up : -light_up;
                    _light_up = -light_dir;
                } else if (k == 2 || k == 3) {
                    _light_dir = (k == 2) ? light_side : -light_side;
                    _light_up = -light_dir;
                } else if (k == 4 || k == 5) {
                    _light_dir = (k == 4) ? light_dir : -light_dir;
                    _light_up = light_up;
                }

                Camera shadow_cam;
                shadow_cam.SetupView(light_center, light_center + _light_dir, _light_up);
                shadow_cam.Perspective(Ren::eZRange::OneToZero, light_angle, 1.0f,
                                       Ren::Vec2f{ls->cull_offset, ls->cull_radius});
                shadow_cam.UpdatePlanes();

                if (k < 4 && (ls->type == eLightType::Rect || ls->type == eLightType::Disk)) {
                    // cut top half of a frustum
                    Ren::Plane plane;
                    plane.n = _light_up;
                    plane.d = Dot(plane.n, light_center);
                    shadow_cam.set_frustum_plane(Ren::eCamPlane::Top, plane);
                }

                // TODO: Check visibility of shadow frustum itself

                shadow_list_t &sh_list = list.shadow_lists.data[list.shadow_lists.count++];

                sh_list.shadow_map_pos[0] = sh_list.scissor_test_pos[0] = region->pos[0];
                sh_list.shadow_map_pos[1] = sh_list.scissor_test_pos[1] = region->pos[1];
                sh_list.shadow_map_size[0] = sh_list.scissor_test_size[0] = region->size[0];
                sh_list.shadow_map_size[1] = sh_list.scissor_test_size[1] = region->size[1];
                if (k < 4 && (ls->type == eLightType::Rect || ls->type == eLightType::Disk)) {
                    // set to half of a region
                    sh_list.scissor_test_size[1] /= 2;
                }
                sh_list.shadow_batch_start = uint32_t(list.shadow_batches.size());
                sh_list.shadow_batch_count = 0;
                sh_list.view_frustum_outline_count = 0;
                sh_list.bias[0] = -ls->shadow_bias[0];
                sh_list.bias[1] = -ls->shadow_bias[1];

                bool light_sees_dynamic_objects = false;

                float near_clip = ls->cull_radius, far_clip = 0.0f;

                const uint32_t SkipCheckBit = (1u << 31u);
                const uint32_t IndexBits = ~SkipCheckBit;

                stack_size = 0;
                stack[stack_size++] = scene.bvh.root();

                while (stack_size) {
                    const uint32_t cur = stack[--stack_size] & IndexBits;
                    uint32_t skip_check = stack[stack_size] & SkipCheckBit;
                    const Phy::dyn_bvh_node_t *n = &bvh_nodes[cur];

                    const eVisResult res = shadow_cam.CheckFrustumVisibility(bvh_v3(n->bbox_min), bvh_v3(n->bbox_max));
                    if (res == eVisResult::Invisible) {
                        continue;
                    } else if (res == eVisResult::FullyVisible) {
                        skip_check = SkipCheckBit;
                    }

                    if (!Phy::bvh_is_leaf(*n)) {
                        assert(stack_size + 2 <= MAX_STACK_SIZE);
                        stack[stack_size++] = skip_check | Phy::bvh_left_child(*n);
                        stack[stack_size++] = skip_check | Phy::bvh_right_child(*n);
                    } else {
                        const uint32_t node_obj_index = Phy::bvh_prim_id(*n);
                        const auto &obj = scene.objects[node_obj_index];

                        const uint32_t drawable_flags = CompDrawableBit | CompTransformBit;
                        if ((obj.comp_mask & drawable_flags) == drawable_flags) {
                            const Transform &tr = transforms[obj.components[CompTransform]];

                            if (!skip_check && shadow_cam.CheckFrustumVisibility(tr.bbox_min_ws, tr.bbox_max_ws) ==
                                                   eVisResult::Invisible) {
                                continue;
                            }

                            const Drawable &dr = drawables[obj.components[CompDrawable]];
                            if ((dr.vis_mask & Drawable::eVisibility::Shadow) == 0) {
                                continue;
                            }

                            const float max_extent = 0.5f * Distance(tr.bbox_min, tr.bbox_max);
                            const float dist = Distance(light_center, 0.5f * (tr.bbox_min_ws + tr.bbox_max_ws));
                            near_clip = std::min(near_clip, dist - max_extent);
                            far_clip = std::max(far_clip, dist + max_extent);

                            const auto &[mesh_main, mesh_cold] = storages.meshes[dr.mesh];

                            if (proc_objects_[node_obj_index].base_vertex == 0xffffffff) {
                                proc_objects_[node_obj_index].base_vertex = mesh_main.attribs_buf1.sub.offset / 16;

                                if (obj.comp_mask & CompAnimStateBit) {
                                    const AnimState &as = anims[obj.components[CompAnimState]];
                                    proc_objects_[node_obj_index].base_vertex =
                                        __push_skeletal_mesh(skinned_buf_vtx_offset, as, mesh_main, mesh_cold, list);
                                }
                            }

                            const Ren::Span<const Ren::tri_group_t> groups = mesh_cold.groups;
                            for (int j = 0; j < int(groups.size()); ++j) {
                                const Ren::tri_group_t &grp = groups[j];

                                const MaterialHandle &front_mat =
                                    (j >= dr.material_override.size()) ? grp.front_mat : dr.material_override[j][0];
                                const MaterialMain &front_main = storages.materials[front_mat].first;

                                if ((front_main.flags & eMatFlags::AlphaTest) && front_main.textures.size() > 4 &&
                                    front_main.textures[4]) {
                                    // assume only the fourth texture gives transparency
                                    __record_texture(list.visible_textures, front_main.textures[4], 0, 0xffffu);
                                }

                                list.basic_batches.reserve(list.shadow_batches.size() + 2);
                                basic_draw_batch_t &batch = list.shadow_batches.emplace_back();

                                batch.type_bits = basic_draw_batch_t::TypeSimple;
                                // we do not care if it is skinned
                                if (obj.comp_mask & CompVegStateBit) {
                                    batch.type_bits = basic_draw_batch_t::TypeVege;
                                }

                                const MaterialHandle back_mat =
                                    (j >= dr.material_override.size()) ? grp.back_mat : dr.material_override[j][1];
                                const MaterialMain &back_main = storages.materials[back_mat].first;

                                const bool simple_twosided = (front_main.flags & eMatFlags::TwoSided) ||
                                                             (!(front_main.flags & eMatFlags::AlphaTest) &&
                                                              !(back_main.flags & eMatFlags::AlphaTest));

                                batch.alpha_blend_bit = (front_main.flags & eMatFlags::AlphaBlend) ? 1 : 0;
                                batch.alpha_test_bit = (front_main.flags & eMatFlags::AlphaTest) ? 1 : 0;
                                batch.moving_bit = 0;
                                batch.two_sided_bit = simple_twosided ? 1 : 0;
                                batch.indices_offset =
                                    (mesh_main.indices_buf.sub.offset + grp.byte_offset) / sizeof(uint32_t);
                                batch.base_vertex = proc_objects_[node_obj_index].base_vertex;
                                batch.indices_count = grp.num_indices;
                                batch.instance_index = node_obj_index;
                                batch.material_index = ((front_main.flags & eMatFlags::AlphaBlend) ||
                                                        (front_main.flags & eMatFlags::AlphaTest) ||
                                                        (batch.type_bits == basic_draw_batch_t::TypeVege))
                                                           ? uint32_t(front_mat.index)
                                                           : 0;
                                batch.instance_count = 1;

                                if (!simple_twosided && front_mat != back_mat) {
                                    if ((back_main.flags & eMatFlags::AlphaTest) && back_main.textures.size() > 4 &&
                                        back_main.textures[4]) {
                                        // assume only the fourth texture gives transparency
                                        __record_texture(list.visible_textures, back_main.textures[4], 0, 0xffffu);
                                    }

                                    basic_draw_batch_t &back_batch = list.shadow_batches.emplace_back(batch);
                                    back_batch.back_sided_bit = 1;
                                    back_batch.alpha_blend_bit = (back_main.flags & eMatFlags::AlphaBlend) ? 1 : 0;
                                    back_batch.alpha_test_bit = (back_main.flags & eMatFlags::AlphaTest) ? 1 : 0;
                                    back_batch.material_index = int32_t(back_mat.index);
                                }
                            }
                        }

                        if ((obj.last_change_mask & CompTransformBit) || (obj.comp_mask & CompVegStateBit)) {
                            light_sees_dynamic_objects = true;
                        }
                    }
                }

                shadow_cam.Perspective(
                    Ren::eZRange::OneToZero, light_angle, 1.0f,
                    Ren::Vec2f{std::max(ls->cull_offset, near_clip), std::min(ls->cull_radius, far_clip)});

                sh_list.cam_near = region->cam_near = shadow_cam.near();
                sh_list.cam_far = region->cam_far = shadow_cam.far();

                shadow_map_region_t &reg = list.shadow_regions.data[list.shadow_regions.count++];
                reg.transform = Vec4f{float(sh_list.shadow_map_pos[0]) / SHADOWMAP_WIDTH,
                                      float(sh_list.shadow_map_pos[1]) / SHADOWMAP_HEIGHT,
                                      float(sh_list.shadow_map_size[0]) / SHADOWMAP_WIDTH,
                                      float(sh_list.shadow_map_size[1]) / SHADOWMAP_HEIGHT};
                reg.clip_from_world = shadow_cam.proj_matrix() * shadow_cam.view_matrix();

                if (!light_sees_dynamic_objects && region->last_update != 0xffffffff &&
                    (scene.update_counter - region->last_update > 2) && !shadows_jitter_enabled) {
                    // nothing has changed within the last two frames, discard added batches
                    list.shadow_batches.resize(sh_list.shadow_batch_start);
                    sh_list.shadow_batch_count = 0;
                    sh_list.dirty = false;
                } else {
                    if (light_sees_dynamic_objects || region->last_update == 0xffffffff || shadows_jitter_enabled) {
                        region->last_update = scene.update_counter;
                    }
                    sh_list.shadow_batch_count = uint32_t(list.shadow_batches.size()) - sh_list.shadow_batch_start;
                    sh_list.dirty = true;
                }

                region->last_visible = scene.update_counter;
            }
        }
    }

    if (shadows_enabled && list.render_settings.debug_shadows) {
        list.cached_shadow_regions.count = 0;
        for (int i = 0; i < int(allocated_shadow_regions_.count); i++) {
            const ShadReg &r = allocated_shadow_regions_.data[i];
            if (r.last_visible != scene.update_counter) {
                list.cached_shadow_regions.data[list.cached_shadow_regions.count++] = r;
            }
        }
    }

    OPTICK_POP();

    /***********************************************************************************/
    /*                                OPTIMIZING DRAW LISTS                            */
    /***********************************************************************************/

    OPTICK_PUSH("OPTIMIZING");
    const uint64_t drawables_sort_start = Sys::GetTimeUs();

    { // Sort drawables to optimize state switches
        temp_sort_spans_64_[0].resize(list.basic_batches.size());
        temp_sort_spans_64_[1].resize(list.basic_batches.size());
        list.basic_batch_indices.resize(list.basic_batches.size());
        uint32_t spans_count = 0;

        // compress batches into spans with indentical key values (makes sorting faster)
        for (uint32_t start = 0, end = 1; end <= uint32_t(list.basic_batches.size()); end++) {
            if (end == list.basic_batches.size() ||
                (list.basic_batches[start].sort_key != list.basic_batches[end].sort_key)) {
                temp_sort_spans_64_[0][spans_count].key = list.basic_batches[start].sort_key;
                temp_sort_spans_64_[0][spans_count].base = start;
                temp_sort_spans_64_[0][spans_count++].count = end - start;
                start = end;
            }
        }

        RadixSort_LSB<sort_span_64_t>(temp_sort_spans_64_[0].data(), temp_sort_spans_64_[0].data() + spans_count,
                                      temp_sort_spans_64_[1].data());

        // decompress sorted spans
        size_t counter = 0;
        for (uint32_t i = 0; i < spans_count; i++) {
            for (uint32_t j = 0; j < temp_sort_spans_64_[0][i].count; j++) {
                list.basic_batch_indices[counter++] = temp_sort_spans_64_[0][i].base + j;
            }
        }

        list.alpha_blend_start_index = -1;
        list.emissive_start_index = -1;

        // Merge similar batches
        for (uint32_t start = 0, end = 1; end <= uint32_t(list.basic_batch_indices.size()); end++) {
            if (end == list.basic_batch_indices.size() ||
                list.basic_batches[list.basic_batch_indices[start]].sort_key !=
                    list.basic_batches[list.basic_batch_indices[end]].sort_key) {

                basic_draw_batch_t &b1 = list.basic_batches[list.basic_batch_indices[start]];
                b1.instance_start = uint32_t(list.instance_indices.size());
                for (uint32_t j = 0; j < b1.instance_count; ++j) {
                    list.instance_indices.emplace_back(b1.instance_index, b1.material_index);
                }

                for (uint32_t i = start + 1; i < end; i++) {
                    basic_draw_batch_t &b2 = list.basic_batches[list.basic_batch_indices[i]];
                    b2.instance_start = uint32_t(list.instance_indices.size());
                    for (uint32_t j = 0; j < b2.instance_count; ++j) {
                        list.instance_indices.emplace_back(b2.instance_index, b2.material_index);
                    }

                    if (b1.base_vertex == b2.base_vertex) {
                        b1.instance_count += b2.instance_count;
                        b2.instance_count = 0;
                    }
                }

                if (list.alpha_blend_start_index == -1 && b1.alpha_blend_bit) {
                    list.alpha_blend_start_index = int(start);
                }
                if (list.emissive_start_index == -1 && b1.emissive_bit) {
                    list.emissive_start_index = int(start);
                }

                start = end;
            }
        }
    }

    temp_sort_spans_64_[0].resize(list.custom_batches.size());
    temp_sort_spans_64_[1].resize(list.custom_batches.size());
    list.custom_batch_indices.resize(list.custom_batches.size());
    uint32_t _spans_count = 0;

    // compress batches into spans with indentical key values (makes sorting faster)
    for (uint32_t start = 0, end = 1; end <= uint32_t(list.custom_batches.size()); end++) {
        if (end == list.custom_batches.size() ||
            (list.custom_batches[start].sort_key != list.custom_batches[end].sort_key)) {
            temp_sort_spans_64_[0][_spans_count].key = list.custom_batches[start].sort_key;
            temp_sort_spans_64_[0][_spans_count].base = start;
            temp_sort_spans_64_[0][_spans_count++].count = end - start;
            start = end;
        }
    }

    RadixSort_LSB<sort_span_64_t>(temp_sort_spans_64_[0].data(), temp_sort_spans_64_[0].data() + _spans_count,
                                  temp_sort_spans_64_[1].data());

    // decompress sorted spans
    size_t counter = 0;
    for (uint32_t i = 0; i < _spans_count; i++) {
        for (uint32_t j = 0; j < temp_sort_spans_64_[0][i].count; j++) {
            list.custom_batch_indices[counter++] = temp_sort_spans_64_[0][i].base + j;
        }
    }

    // Merge similar batches
    for (uint32_t start = 0, end = 1; end <= uint32_t(list.custom_batch_indices.size()); end++) {
        if (end == list.custom_batch_indices.size() ||
            list.custom_batches[list.custom_batch_indices[start]].sort_key !=
                list.custom_batches[list.custom_batch_indices[end]].sort_key) {

            custom_draw_batch_t &b1 = list.custom_batches[list.custom_batch_indices[start]];
            b1.instance_start = uint32_t(list.instance_indices.size());
            for (uint32_t j = 0; j < b1.instance_count; ++j) {
                list.instance_indices.emplace_back(b1.instance_index, b1.material_index);
            }
            for (uint32_t i = start + 1; i < end; i++) {
                custom_draw_batch_t &b2 = list.custom_batches[list.custom_batch_indices[i]];
                b2.instance_start = uint32_t(list.instance_indices.size());
                for (uint32_t j = 0; j < b2.instance_count; ++j) {
                    list.instance_indices.emplace_back(b2.instance_index, b2.material_index);
                }

                if (b1.base_vertex == b2.base_vertex) {
                    b1.instance_count += b2.instance_count;
                    b2.instance_count = 0;
                }
            }

            start = end;
        }
    }

    list.shadow_batch_indices.resize(list.shadow_batches.size());

    uint32_t sh_batch_indices_counter = 0;

    for (int i = 0; i < int(list.shadow_lists.count); i++) {
        shadow_list_t &sh_list = list.shadow_lists.data[i];

        const uint32_t shadow_batch_end = sh_list.shadow_batch_start + sh_list.shadow_batch_count;

        temp_sort_spans_64_[0].resize(sh_list.shadow_batch_count);
        temp_sort_spans_64_[1].resize(sh_list.shadow_batch_count);
        uint32_t spans_count = 0;

        // compress batches into spans with indentical key values (makes sorting faster)
        for (uint32_t start = sh_list.shadow_batch_start, end = sh_list.shadow_batch_start + 1; end <= shadow_batch_end;
             end++) {
            if (end == shadow_batch_end || (list.shadow_batches[start].sort_key != list.shadow_batches[end].sort_key)) {
                temp_sort_spans_64_[0][spans_count].key = list.shadow_batches[start].sort_key;
                temp_sort_spans_64_[0][spans_count].base = start;
                temp_sort_spans_64_[0][spans_count++].count = end - start;
                start = end;
            }
        }

        RadixSort_LSB<sort_span_64_t>(temp_sort_spans_64_[0].data(), temp_sort_spans_64_[0].data() + spans_count,
                                      temp_sort_spans_64_[1].data());

        // decompress sorted spans
        for (uint32_t j = 0; j < spans_count; j++) {
            for (uint32_t k = 0; k < temp_sort_spans_64_[0][j].count; k++) {
                list.shadow_batch_indices[sh_batch_indices_counter++] = temp_sort_spans_64_[0][j].base + k;
            }
        }
        assert(sh_batch_indices_counter == shadow_batch_end);

        sh_list.alpha_blend_start_index = -1;

        // Merge similar batches
        for (uint32_t start = sh_list.shadow_batch_start, end = sh_list.shadow_batch_start + 1; end <= shadow_batch_end;
             end++) {
            if (end == shadow_batch_end || list.shadow_batches[list.shadow_batch_indices[start]].sort_key !=
                                               list.shadow_batches[list.shadow_batch_indices[end]].sort_key) {

                basic_draw_batch_t &b1 = list.shadow_batches[list.shadow_batch_indices[start]];
                b1.instance_start = uint32_t(list.instance_indices.size());
                for (uint32_t j = 0; j < b1.instance_count; ++j) {
                    list.instance_indices.emplace_back(b1.instance_index, b1.material_index);
                }

                for (uint32_t ii = start + 1; ii < end; ii++) {
                    basic_draw_batch_t &b2 = list.shadow_batches[list.shadow_batch_indices[ii]];
                    b2.instance_start = uint32_t(list.instance_indices.size());
                    for (uint32_t jj = 0; jj < b2.instance_count; ++jj) {
                        list.instance_indices.emplace_back(b2.instance_index, b2.material_index);
                    }

                    if (b1.base_vertex == b2.base_vertex) {
                        b1.instance_count += b2.instance_count;
                        b2.instance_count = 0;
                    }
                }

                if (sh_list.alpha_blend_start_index == -1 && b1.alpha_blend_bit) {
                    sh_list.alpha_blend_start_index = int(start);
                }

                start = end;
            }
        }
    }

    /*{ // sort feedback array
        temp_sort_spans_32_[0].count = tex_feedback_.count;
        temp_sort_spans_32_[1].count = tex_feedback_.count;
        uint32_t spans_count = 0;

        const uint32_t tex_feedback_end = tex_feedback_.count;
        for (uint32_t start = 0, end = 1; end <= tex_feedback_end; end++) {
            if (end == tex_feedback_end || (tex_feedback_.data[start].sort_key !=
                                            tex_feedback_.data[end].sort_key)) {
                temp_sort_spans_32_[0].data[spans_count].key =
                    tex_feedback_.data[start].sort_key;
                temp_sort_spans_32_[0].data[spans_count].base = start;
                temp_sort_spans_32_[0].data[spans_count++].count = end - start;
                start = end;
            }
        }

        RadixSort_LSB<sort_span_32_t>(temp_sort_spans_32_[0].data,
                                  temp_sort_spans_32_[0].data + spans_count,
                                  temp_sort_spans_32_[1].data);

        // decompress sorted spans
        tex_feedback_sorted_.count = 0;
        for (uint32_t i = 0; i < spans_count; i++) {
            for (uint32_t j = 0; j < temp_sort_spans_32_[0].data[i].count; j++) {
                tex_feedback_sorted_.data[tex_feedback_sorted_.count++] =
                    tex_feedback_.data[temp_sort_spans_32_[0].data[i].base + j];
            }
        }
    }*/

    std::sort(list.desired_textures.data(), list.desired_textures.data() + list.desired_textures.size(),
              [](const TexEntry &t1, const TexEntry &t2) { return t1.sort_key < t2.sort_key; });

    OPTICK_POP();

    /**********************************************************************************/
    /*                                ASSIGNING TO CLUSTERS                           */
    /**********************************************************************************/

    OPTICK_PUSH("ASSIGNING");
    const uint64_t items_assignment_start = Sys::GetTimeUs();

    if (!list.lights.empty() || !list.decals.empty() || !list.probes.empty()) {
        { // main frustum
            list.draw_cam.ExtractSubFrustums(ITEM_GRID_RES_X, ITEM_GRID_RES_Y, ITEM_GRID_RES_Z,
                                             temp_sub_frustums_.data);

            std::future<void> futures[ITEM_GRID_RES_Z];
            std::atomic_uint items_count = {};

            for (int i = 0; i < ITEM_GRID_RES_Z; i++) {
                futures[i] = threads_.Enqueue(ClusterItemsForZSlice_Job, i, temp_sub_frustums_.data, decals_boxes_.data,
                                              lights_src, litem_to_lsource_, std::ref(list), list.cells.data,
                                              list.items.data, std::ref(items_count));
            }

            for (std::future<void> &fut : futures) {
                fut.wait();
            }

            list.items.count = std::min(items_count.load(), MAX_ITEMS_TOTAL);
        }
        { // rt frustum
            list.ext_cam.ExtractSubFrustums(ITEM_GRID_RES_X, ITEM_GRID_RES_Y, ITEM_GRID_RES_Z, temp_sub_frustums_.data);

            std::future<void> futures[ITEM_GRID_RES_Z];
            std::atomic_uint items_count = {};

            for (int i = 0; i < ITEM_GRID_RES_Z; i++) {
                futures[i] = threads_.Enqueue(ClusterItemsForZSlice_Job, i, temp_sub_frustums_.data, decals_boxes_.data,
                                              lights_src, litem_to_lsource_, std::ref(list), list.rt_cells.data,
                                              list.rt_items.data, std::ref(items_count));
            }

            for (std::future<void> &fut : futures) {
                fut.wait();
            }

            list.rt_items.count = std::min(items_count.load(), MAX_ITEMS_TOTAL);
        }
    } else {
        cell_data_t _dummy = {};
        std::fill(list.cells.data, list.cells.data + ITEM_CELLS_COUNT, _dummy);
        list.items.count = 0;
        std::fill(list.rt_cells.data, list.rt_cells.data + ITEM_CELLS_COUNT, _dummy);
        list.rt_items.count = 0;
    }

    if (list.render_settings.enable_culling && list.render_settings.debug_culling) {
        list.depth_w = cull_ctx_.w;
        list.depth_h = cull_ctx_.h;

        temp_depth.resize(size_t(list.depth_w) * list.depth_h);
        swCullCtxDebugDepth(&cull_ctx_, temp_depth.data());

        list.depth_pixels.resize(4ull * list.depth_w * list.depth_h);
        const float *_depth_pixels_f32 = temp_depth.data();
        uint8_t *_depth_pixels_u8 = list.depth_pixels.data();

        for (int x = 0; x < list.depth_w; x++) {
            for (int y = 0; y < list.depth_h; y++) {
                const float z = _depth_pixels_f32[(list.depth_h - y - 1) * list.depth_w + x];
                _depth_pixels_u8[4ul * (y * list.depth_w + x) + 0] = uint8_t(z * 255);
                _depth_pixels_u8[4ul * (y * list.depth_w + x) + 1] = uint8_t(z * 255);
                _depth_pixels_u8[4ul * (y * list.depth_w + x) + 2] = uint8_t(z * 255);
                _depth_pixels_u8[4ul * (y * list.depth_w + x) + 3] = 255;
            }
        }
    }

    uint64_t iteration_end = Sys::GetTimeUs();

    if (list.render_settings.enable_timers) {
        list.frontend_info.start_timepoint_us = iteration_start;
        list.frontend_info.end_timepoint_us = iteration_end;
        list.frontend_info.occluders_time_us = uint32_t(main_gather_start - occluders_start);
        list.frontend_info.main_gather_time_us = uint32_t(shadow_gather_start - main_gather_start);
        list.frontend_info.shadow_gather_time_us = uint32_t(drawables_sort_start - shadow_gather_start);
        list.frontend_info.drawables_sort_time_us = uint32_t(items_assignment_start - drawables_sort_start);
        list.frontend_info.items_assignment_time_us = uint32_t(iteration_end - items_assignment_start);
    }

    ++frame_index_;

    OPTICK_POP();
    __itt_task_end(__g_itt_domain);
}

void Eng::Renderer::GatherObjectsForZSlice_Job(const Ren::Frustum &frustum, const SceneData &scene,
                                               const Ren::Vec3f &cam_pos, const Ren::Mat4f &clip_from_identity,
                                               const uint64_t comp_mask, SWcull_ctx *cull_ctx, const uint8_t visit_mask,
                                               ProcessedObjData proc_objects[],
                                               Ren::HashMap32<uint32_t, VisObjStorage> &out_visible_objects2) {
    using namespace RendererInternal;
    using namespace Ren;

    OPTICK_EVENT();

    // retrieve pointers to components for fast access
    const auto *transforms = (Transform *)scene.comp_store[CompTransform]->SequentialData();

    const auto bvh_nodes = scene.bvh.nodes();

    uint32_t stack[MAX_STACK_SIZE];
    uint32_t stack_size = 0;

    // Gather meshes and lights, skip occluded and frustum culled
    stack_size = 0;
    stack[stack_size++] = scene.bvh.root();

    while (stack_size) {
        const uint32_t cur = stack[--stack_size] & IndexBits;
        uint32_t skip_frustum_check = stack[stack_size] & SkipFrustumCheckBit;
        const Phy::dyn_bvh_node_t *n = &bvh_nodes[cur];

        const float bbox_points[8][3] = {BBOX_POINTS(n->bbox_min, n->bbox_max)};
        eVisResult cam_visibility = eVisResult::PartiallyVisible;
        if (!skip_frustum_check) {
            cam_visibility = frustum.CheckVisibility(bbox_points);
            if (cam_visibility == eVisResult::FullyVisible) {
                skip_frustum_check = SkipFrustumCheckBit;
            }
        }

        if (cull_ctx && cam_visibility != eVisResult::Invisible) {
            // do not question visibility of the node in which we are inside
            if (cam_pos[0] < n->bbox_min[0] - 0.5f || cam_pos[1] < n->bbox_min[1] - 0.5f ||
                cam_pos[2] < n->bbox_min[2] - 0.5f || cam_pos[0] > n->bbox_max[0] + 0.5f ||
                cam_pos[1] > n->bbox_max[1] + 0.5f || cam_pos[2] > n->bbox_max[2] + 0.5f) {
                SWcull_surf surf;

                surf.type = SW_OCCLUDEE;
                surf.prim_type = SW_TRIANGLES;
                surf.index_type = SW_UNSIGNED_INT;
                surf.attribs = &bbox_points[0][0];
                surf.indices = &bbox_indices[0];
                surf.stride = 3 * sizeof(float);
                surf.count = 36;
                surf.xform = ValuePtr(clip_from_identity);

                swCullCtxSubmitCullSurfs(cull_ctx, &surf, 1);

                if (surf.visible == 0) {
                    cam_visibility = eVisResult::Invisible;
                }
            }
        }

        if (cam_visibility == eVisResult::Invisible) {
            continue;
        }

        if (!Phy::bvh_is_leaf(*n)) {
            assert(stack_size + 2 <= MAX_STACK_SIZE);
            stack[stack_size++] = skip_frustum_check | Phy::bvh_left_child(*n);
            stack[stack_size++] = skip_frustum_check | Phy::bvh_right_child(*n);
        } else {
            const uint32_t obj_index = Phy::bvh_prim_id(*n);
            const SceneObject &obj = scene.objects[obj_index];

            if (obj.comp_mask & comp_mask) {
                const Transform &tr = transforms[obj.components[CompTransform]];

                const float _bbox_points[8][3] = {BBOX_POINTS(tr.bbox_min_ws, tr.bbox_max_ws)};

                if (!skip_frustum_check) {
                    // Node has slightly enlarged bounds, so we need to check object's bounding box here
                    cam_visibility = frustum.CheckVisibility(_bbox_points);
                    if (cam_visibility == eVisResult::Invisible) {
                        continue;
                    }
                }

                if (cull_ctx && cam_visibility != eVisResult::Invisible) {
                    // do not question visibility of the object in which we are inside
                    if (cam_pos[0] < tr.bbox_min_ws[0] - 0.5f || cam_pos[1] < tr.bbox_min_ws[1] - 0.5f ||
                        cam_pos[2] < tr.bbox_min_ws[2] - 0.5f || cam_pos[0] > tr.bbox_max_ws[0] + 0.5f ||
                        cam_pos[1] > tr.bbox_max_ws[1] + 0.5f || cam_pos[2] > tr.bbox_max_ws[2] + 0.5f) {
                        SWcull_surf surf;

                        surf.type = SW_OCCLUDEE;
                        surf.prim_type = SW_TRIANGLES;
                        surf.index_type = SW_UNSIGNED_INT;
                        surf.attribs = &_bbox_points[0][0];
                        surf.indices = &bbox_indices[0];
                        surf.stride = 3 * sizeof(float);
                        surf.count = 36;
                        surf.xform = ValuePtr(clip_from_identity);

                        swCullCtxSubmitCullSurfs(cull_ctx, &surf, 1);

                        if (surf.visible == 0) {
                            cam_visibility = eVisResult::Invisible;
                        }
                    }
                }

                if (cam_visibility != eVisResult::Invisible) {
                    const uint8_t mask = proc_objects[obj_index].visited_mask.fetch_and(~visit_mask);
                    if (mask & visit_mask) {
                        VisObjStorage &s = out_visible_objects2[obj.comp_mask & comp_mask];
                        const uint32_t index2 = s.count.fetch_add(1);
                        s.objects[index2] = {obj_index, Distance2(cam_pos, 0.5f * (tr.bbox_max_ws + tr.bbox_min_ws))};
                    }
                }
            }
        }
    }
}

void Eng::Renderer::ClusterItemsForZSlice_Job(const int slice, const Ren::Frustum *sub_frustums,
                                              const BBox *decals_boxes, const LightSource *const light_sources,
                                              Ren::Span<const uint32_t> litem_to_lsource, const DrawList &list,
                                              cell_data_t out_cells[], item_data_t out_items[],
                                              std::atomic_uint &items_count) {
    using namespace RendererInternal;
    using namespace Ren;

    OPTICK_EVENT();

    const float epsilon = 0.001f;

    const int frustums_per_slice = ITEM_GRID_RES_X * ITEM_GRID_RES_Y;
    const int base_index = slice * frustums_per_slice;
    const Frustum *first_sf = &sub_frustums[base_index];

    // Reset cells information for slice
    for (int s = 0; s < frustums_per_slice; s++) {
        out_cells[base_index + s] = {};
    }

    // Gather to local list first
    item_data_t local_items[ITEM_GRID_RES_X * ITEM_GRID_RES_Y][MAX_ITEMS_PER_CELL];

    for (int j = 0; j < int(list.lights.size()); j++) {
        const light_item_t &l = list.lights[j];
        const LightSource *ls = &light_sources[litem_to_lsource[j]];
        // const float radius = ls->radius;
        const float cull_radius = ls->cull_radius;
        // const float cap_radius = ls->cap_radius;

        eVisResult visible_to_slice = eVisResult::FullyVisible;

        // Check if light is inside of a whole z-slice
        for (int k = int(eCamPlane::Near); k <= int(eCamPlane::Far); k++) {
            const float *p_n = ValuePtr(first_sf->planes[k].n);
            const float p_d = first_sf->planes[k].d;

            const float dist = p_n[0] * l.pos[0] + p_n[1] * l.pos[1] + p_n[2] * l.pos[2] + p_d;
            if (dist < -cull_radius) {
                visible_to_slice = eVisResult::Invisible;
            } else if (l.spot > epsilon) {
                /*const float dn[3] = _CROSS(l.dir, p_n);
                const float m[3] = _CROSS(l.dir, dn);

                const float Q[3] = {l.pos[0] - cull_radius * l.dir[0] - cap_radius * m[0],
                                    l.pos[1] - cull_radius * l.dir[1] - cap_radius * m[1],
                                    l.pos[2] - cull_radius * l.dir[2] - cap_radius * m[2]};

                if (dist < -radius && p_n[0] * Q[0] + p_n[1] * Q[1] + p_n[2] * Q[2] + p_d < -epsilon) {
                    visible_to_slice = eVisResult::Invisible;
                }*/
            }
        }

        // Skip light for whole slice
        if (visible_to_slice == eVisResult::Invisible) {
            continue;
        }

        for (int row_offset = 0; row_offset < frustums_per_slice; row_offset += ITEM_GRID_RES_X) {
            const Frustum *first_line_sf = first_sf + row_offset;

            eVisResult visible_to_line = eVisResult::FullyVisible;

            // Check if light is inside of grid line
            for (int k = int(eCamPlane::Top); k <= int(eCamPlane::Bottom); k++) {
                const float *p_n = ValuePtr(first_line_sf->planes[k].n);
                const float p_d = first_line_sf->planes[k].d;

                const float dist = p_n[0] * l.pos[0] + p_n[1] * l.pos[1] + p_n[2] * l.pos[2] + p_d;
                if (dist < -cull_radius) {
                    visible_to_line = eVisResult::Invisible;
                } else if (l.spot > epsilon) {
                    /*const float dn[3] = _CROSS(l.dir, p_n);
                    const float m[3] = _CROSS(l.dir, dn);

                    const float Q[3] = {l.pos[0] - cull_radius * l.dir[0] - cap_radius * m[0],
                                        l.pos[1] - cull_radius * l.dir[1] - cap_radius * m[1],
                                        l.pos[2] - cull_radius * l.dir[2] - cap_radius * m[2]};

                    const float val = p_n[0] * Q[0] + p_n[1] * Q[1] + p_n[2] * Q[2] + p_d;

                    if (dist < -radius && val < -epsilon) {
                        visible_to_line = eVisResult::Invisible;
                    }*/
                }
            }

            // Skip light for whole line
            if (visible_to_line == eVisResult::Invisible) {
                continue;
            }

            for (int col_offset = 0; col_offset < ITEM_GRID_RES_X; col_offset++) {
                const Frustum *sf = first_line_sf + col_offset;

                eVisResult res = eVisResult::FullyVisible;

                // Can skip near, far, top and bottom plane check
                for (int k = int(eCamPlane::Left); k <= int(eCamPlane::Right); k++) {
                    const float *p_n = ValuePtr(sf->planes[k].n);
                    const float p_d = sf->planes[k].d;

                    const float dist = p_n[0] * l.pos[0] + p_n[1] * l.pos[1] + p_n[2] * l.pos[2] + p_d;
                    if (dist < -cull_radius) {
                        res = eVisResult::Invisible;
                    } else if (l.spot > epsilon) {
                        /*const float dn[3] = _CROSS(l.dir, p_n);
                        const float m[3] = _CROSS(l.dir, dn);

                        const float Q[3] = {l.pos[0] - cull_radius * l.dir[0] - cap_radius * m[0],
                                            l.pos[1] - cull_radius * l.dir[1] - cap_radius * m[1],
                                            l.pos[2] - cull_radius * l.dir[2] - cap_radius * m[2]};

                        if (dist < -radius && p_n[0] * Q[0] + p_n[1] * Q[1] + p_n[2] * Q[2] + p_d < -epsilon) {
                            res = eVisResult::Invisible;
                        }*/
                    }
                }

                if (res != eVisResult::Invisible) {
                    const int index = base_index + row_offset + col_offset;
                    cell_data_t &cell = out_cells[index];
                    if (cell.light_count < MAX_LIGHTS_PER_CELL) {
                        local_items[row_offset + col_offset][cell.light_count].light_index = uint16_t(j);
                        cell.light_count++;
                    }
                }
            }
        }
    }

    for (int j = 0; j < int(list.decals.size()); j++) {
        // const decal_item_t &de = list.decals[j];

        const float bbox_points[8][3] = {BBOX_POINTS(decals_boxes[j].bmin, decals_boxes[j].bmax)};

        eVisResult visible_to_slice = eVisResult::FullyVisible;

        // Check if decal is inside of a whole slice
        for (int k = int(eCamPlane::Near); k <= int(eCamPlane::Far); k++) {
            int in_count = 8;

            for (int i = 0; i < 8; i++) { // NOLINT
                const float dist = first_sf->planes[k].n[0] * bbox_points[i][0] +
                                   first_sf->planes[k].n[1] * bbox_points[i][1] +
                                   first_sf->planes[k].n[2] * bbox_points[i][2] + first_sf->planes[k].d;
                if (dist < 0.0f) {
                    in_count--;
                }
            }

            if (in_count == 0) {
                visible_to_slice = eVisResult::Invisible;
                break;
            }
        }

        // Skip decal for whole slice
        if (visible_to_slice == eVisResult::Invisible) {
            continue;
        }

        for (int row_offset = 0; row_offset < frustums_per_slice; row_offset += ITEM_GRID_RES_X) {
            const Frustum *first_line_sf = first_sf + row_offset;

            eVisResult visible_to_line = eVisResult::FullyVisible;

            // Check if decal is inside of grid line
            for (int k = int(eCamPlane::Top); k <= int(eCamPlane::Bottom); k++) {
                int in_count = 8;

                for (int i = 0; i < 8; i++) { // NOLINT
                    const float dist = first_line_sf->planes[k].n[0] * bbox_points[i][0] +
                                       first_line_sf->planes[k].n[1] * bbox_points[i][1] +
                                       first_line_sf->planes[k].n[2] * bbox_points[i][2] + first_line_sf->planes[k].d;
                    if (dist < 0.0f) {
                        in_count--;
                    }
                }

                if (in_count == 0) {
                    visible_to_line = eVisResult::Invisible;
                    break;
                }
            }

            // Skip decal for whole line
            if (visible_to_line == eVisResult::Invisible) {
                continue;
            }

            for (int col_offset = 0; col_offset < ITEM_GRID_RES_X; col_offset++) {
                const Frustum *sf = first_line_sf + col_offset;

                eVisResult res = eVisResult::FullyVisible;

                // Can skip near, far, top and bottom plane check
                for (int k = int(eCamPlane::Left); k <= int(eCamPlane::Right); k++) {
                    int in_count = 8;

                    for (int i = 0; i < 8; i++) { // NOLINT
                        const float dist = sf->planes[k].n[0] * bbox_points[i][0] +
                                           sf->planes[k].n[1] * bbox_points[i][1] +
                                           sf->planes[k].n[2] * bbox_points[i][2] + sf->planes[k].d;
                        if (dist < 0.0f) {
                            in_count--;
                        }
                    }

                    if (in_count == 0) {
                        res = eVisResult::Invisible;
                        break;
                    }
                }

                if (res != eVisResult::Invisible) {
                    const int index = base_index + row_offset + col_offset;
                    cell_data_t &cell = out_cells[index];
                    if (cell.decal_count < MAX_DECALS_PER_CELL) {
                        local_items[row_offset + col_offset][cell.decal_count].decal_index = uint16_t(j);
                        cell.decal_count++;
                    }
                }
            }
        }
    }

    for (int j = 0; j < int(list.probes.size()); j++) {
        const probe_item_t &p = list.probes[j];
        const float *p_pos = &p.position[0];

        eVisResult visible_to_slice = eVisResult::FullyVisible;

        // Check if probe is inside of a whole slice
        for (int k = int(eCamPlane::Near); k <= int(eCamPlane::Far); k++) {
            float dist = first_sf->planes[k].n[0] * p_pos[0] + first_sf->planes[k].n[1] * p_pos[1] +
                         first_sf->planes[k].n[2] * p_pos[2] + first_sf->planes[k].d;
            if (dist < -p.radius) {
                visible_to_slice = eVisResult::Invisible;
            }
        }

        // Skip probe for whole slice
        if (visible_to_slice == eVisResult::Invisible) {
            continue;
        }

        for (int row_offset = 0; row_offset < frustums_per_slice; row_offset += ITEM_GRID_RES_X) {
            const Frustum *first_line_sf = first_sf + row_offset;

            eVisResult visible_to_line = eVisResult::FullyVisible;

            // Check if probe is inside of grid line
            for (int k = int(eCamPlane::Top); k <= int(eCamPlane::Bottom); k++) {
                float dist = first_line_sf->planes[k].n[0] * p_pos[0] + first_line_sf->planes[k].n[1] * p_pos[1] +
                             first_line_sf->planes[k].n[2] * p_pos[2] + first_line_sf->planes[k].d;
                if (dist < -p.radius) {
                    visible_to_line = eVisResult::Invisible;
                }
            }

            // Skip probe for whole line
            if (visible_to_line == eVisResult::Invisible) {
                continue;
            }

            for (int col_offset = 0; col_offset < ITEM_GRID_RES_X; col_offset++) {
                const Frustum *sf = first_line_sf + col_offset;

                eVisResult res = eVisResult::FullyVisible;

                // Can skip near, far, top and bottom plane check
                for (int k = int(eCamPlane::Left); k <= int(eCamPlane::Right); k++) {
                    const float dist = sf->planes[k].n[0] * p_pos[0] + sf->planes[k].n[1] * p_pos[1] +
                                       sf->planes[k].n[2] * p_pos[2] + sf->planes[k].d;

                    if (dist < -p.radius) {
                        res = eVisResult::Invisible;
                    }
                }

                if (res != eVisResult::Invisible) {
                    const int index = base_index + row_offset + col_offset;
                    cell_data_t &cell = out_cells[index];
                    if (cell.probe_count < MAX_PROBES_PER_CELL) {
                        local_items[row_offset + col_offset][cell.probe_count].probe_index = uint16_t(j);
                        cell.probe_count++;
                    }
                }
            }
        }
    }

    const float EllipsoidInfluence = 3.0f;

    for (int j = 0; j < int(list.ellipsoids.size()); j++) {
        const ellipse_item_t &e = list.ellipsoids[j];
        const float *p_pos = &e.position[0];

        eVisResult visible_to_slice = eVisResult::FullyVisible;

        // Check if ellipsoid is inside of a whole slice
        for (int k = int(eCamPlane::Near); k <= int(eCamPlane::Far); k++) {
            const float dist = first_sf->planes[k].n[0] * p_pos[0] + first_sf->planes[k].n[1] * p_pos[1] +
                               first_sf->planes[k].n[2] * p_pos[2] + first_sf->planes[k].d;
            if (dist < -EllipsoidInfluence) {
                visible_to_slice = eVisResult::Invisible;
            }
        }

        // Skip ellipsoid for whole slice
        if (visible_to_slice == eVisResult::Invisible) {
            continue;
        }

        for (int row_offset = 0; row_offset < frustums_per_slice; row_offset += ITEM_GRID_RES_X) {
            const Frustum *first_line_sf = first_sf + row_offset;

            eVisResult visible_to_line = eVisResult::FullyVisible;

            // Check if ellipsoid is inside of grid line
            for (int k = int(eCamPlane::Top); k <= int(eCamPlane::Bottom); k++) {
                float dist = first_line_sf->planes[k].n[0] * p_pos[0] + first_line_sf->planes[k].n[1] * p_pos[1] +
                             first_line_sf->planes[k].n[2] * p_pos[2] + first_line_sf->planes[k].d;
                if (dist < -EllipsoidInfluence) {
                    visible_to_line = eVisResult::Invisible;
                }
            }

            // Skip ellipsoid for whole line
            if (visible_to_line == eVisResult::Invisible) {
                continue;
            }

            for (int col_offset = 0; col_offset < ITEM_GRID_RES_X; col_offset++) {
                const Frustum *sf = first_line_sf + col_offset;

                eVisResult res = eVisResult::FullyVisible;

                // Can skip near, far, top and bottom plane check
                for (int k = int(eCamPlane::Left); k <= int(eCamPlane::Right); k++) {
                    const float dist = sf->planes[k].n[0] * p_pos[0] + sf->planes[k].n[1] * p_pos[1] +
                                       sf->planes[k].n[2] * p_pos[2] + sf->planes[k].d;

                    if (dist < -EllipsoidInfluence) {
                        res = eVisResult::Invisible;
                    }
                }

                if (res != eVisResult::Invisible) {
                    const int index = base_index + row_offset + col_offset;
                    cell_data_t &cell = out_cells[index];
                    if (cell.ellips_count < MAX_ELLIPSES_PER_CELL) {
                        local_items[row_offset + col_offset][cell.ellips_count].ellips_index = uint16_t(j);
                        cell.ellips_count++;
                    }
                }
            }
        }
    }

    // Pack gathered local item data to total list
    for (int s = 0; s < frustums_per_slice; s++) {
        cell_data_t &cell = out_cells[base_index + s];

        const int local_items_count =
            int(std::max(cell.light_count, std::max(cell.decal_count, std::max(cell.probe_count, cell.ellips_count))));

        if (local_items_count) {
            cell.item_offset = items_count.fetch_add(local_items_count);
            if (cell.item_offset > MAX_ITEMS_TOTAL) {
                cell.item_offset = 0;
                cell.light_count = cell.decal_count = cell.probe_count = cell.ellips_count = 0;
            } else {
                const int free_items_left = MAX_ITEMS_TOTAL - cell.item_offset;

                cell.light_count = std::min(int(cell.light_count), free_items_left);
                cell.decal_count = std::min(int(cell.decal_count), free_items_left);
                cell.probe_count = std::min(int(cell.probe_count), free_items_left);
                cell.ellips_count = std::min(int(cell.ellips_count), free_items_left);

                memcpy(&out_items[cell.item_offset], &local_items[s][0], local_items_count * sizeof(item_data_t));
            }
        }
    }
}

void RendererInternal::__push_ellipsoids(const Eng::Drawable &dr, const Ren::Mat4f &world_from_object,
                                         Eng::DrawList &list) {
    /*if (list.ellipsoids.size() + dr.ellipsoids_count > Eng::MAX_ELLIPSES_TOTAL) {
        return;
    }

    const Ren::Skeleton *skel = dr.mesh->skel();

    for (int i = 0; i < dr.ellipsoids_count; i++) {
        const Eng::Drawable::Ellipsoid &e = dr.ellipsoids[i];
        Eng::ellipse_item_t &ei = list.ellipsoids.emplace_back();

        auto pos = Ren::Vec4f{e.offset[0], e.offset[1], e.offset[2], 1.0f},
             axis = Ren::Vec4f{-e.axis[0], -e.axis[1], -e.axis[2], 0.0f};

        if (e.bone_index != -1 && skel->bones_count) {
            const Ren::Mat4f _world_from_object = world_from_object * skel->bones[e.bone_index].cur_comb_matrix;

            pos = _world_from_object * pos;
            axis = _world_from_object * axis;
        } else {
            pos = world_from_object * pos;
            axis = world_from_object * axis;
        }

        int perp = 0;
        if (std::abs(axis[1]) <= std::abs(axis[0]) && std::abs(axis[1]) <= std::abs(axis[2])) {
            perp = 1;
        } else if (std::abs(axis[2]) <= std::abs(axis[0]) && std::abs(axis[2]) <= std::abs(axis[1])) {
            perp = 2;
        }

        memcpy(&ei.position[0], &pos[0], 3 * sizeof(float));
        ei.radius = e.radius;
        memcpy(&ei.axis[0], &axis[0], 3 * sizeof(float));
        ei.perp = perp;
    }*/
}

uint32_t RendererInternal::__push_skeletal_mesh(const uint32_t skinned_buf_vtx_offset, const Eng::AnimState &as,
                                                const Ren::MeshMain &mesh_main, const Ren::MeshCold &mesh_cold,
                                                Eng::DrawList &list) {
    const auto palette_start = uint16_t(list.skin_transforms.size() / 2);
    list.skin_transforms.resize(list.skin_transforms.size() + 2 * mesh_cold.skel.bones.size());
    Eng::skin_transform_t *out_matr_palette = &list.skin_transforms[2 * palette_start];

    for (int i = 0; i < int(mesh_cold.skel.bones.size()); i++) {
        const Ren::Mat4f matr_curr_trans = Transpose(as.matr_palette_curr[i]);
        memcpy(out_matr_palette[2 * i + 0].matr, ValuePtr(matr_curr_trans), 12 * sizeof(float));

        const Ren::Mat4f matr_prev_trans = Transpose(as.matr_palette_prev[i]);
        memcpy(out_matr_palette[2 * i + 1].matr, ValuePtr(matr_prev_trans), 12 * sizeof(float));
    }

    const Ren::BufferRange &sk_attribs = mesh_main.sk_attribs_buf;
    const Ren::BufferRange &sk_deltas = mesh_main.sk_deltas_buf;

    const uint32_t vertex_beg = sk_attribs.sub.offset / 48, vertex_cnt = uint32_t(mesh_cold.attribs.size() / 21);
    const uint32_t deltas_offset = sk_deltas.sub.offset / 24;

    const uint32_t curr_out_offset = skinned_buf_vtx_offset + list.skin_vertices_count;

    Eng::skin_region_t &sr = list.skin_regions.emplace_back();
    sr.in_vtx_offset = vertex_beg;
    sr.out_vtx_offset = curr_out_offset;
    sr.delta_offset = deltas_offset;
    sr.xform_offset = palette_start;
    // shape key data for current frame
    sr.shape_key_offset_curr = list.shape_keys_data.count;
    memcpy(&list.shape_keys_data.data[list.shape_keys_data.count], &as.shape_palette_curr[0],
           as.shape_palette_count_curr * sizeof(Eng::shape_key_data_t));
    list.shape_keys_data.count += as.shape_palette_count_curr;
    sr.shape_key_count_curr = as.shape_palette_count_curr;
    // shape key data from previous frame
    sr.shape_key_offset_prev = list.shape_keys_data.count;
    memcpy(&list.shape_keys_data.data[list.shape_keys_data.count], &as.shape_palette_prev[0],
           as.shape_palette_count_prev * sizeof(Eng::shape_key_data_t));
    list.shape_keys_data.count += as.shape_palette_count_prev;
    sr.shape_key_count_prev = as.shape_palette_count_prev;
    sr.vertex_count = vertex_cnt;
    if (!mesh_cold.skel.shapes.empty()) {
        sr.shape_keyed_vertex_count = mesh_cold.skel.shapes[0].delta_count;
    } else {
        sr.shape_keyed_vertex_count = 0;
    }

    list.skin_vertices_count += vertex_cnt;

    assert(list.skin_vertices_count <= Eng::MAX_SKIN_VERTICES_TOTAL);
    return curr_out_offset;
}

uint32_t RendererInternal::__record_texture(std::vector<Eng::TexEntry> &storage, const Ren::ImageHandle tex,
                                            const int prio, const uint16_t distance) {
    auto entry = std::lower_bound(storage.begin(), storage.end(), tex.index,
                                  [](const Eng::TexEntry &t1, const uint32_t t2) { return t1.index < t2; });
    if (entry == storage.end() || entry->index != tex.index) {
        entry = storage.insert(entry, {tex.index});
    }

    entry->prio = prio;
    entry->cam_dist = std::min(entry->cam_dist, uint32_t(distance));

    return uint32_t(std::distance(storage.begin(), entry));
}

void RendererInternal::__record_textures(std::vector<Eng::TexEntry> &storage, const Ren::MaterialMain &mat,
                                         const bool is_animated, const uint16_t distance) {
    static const int TexPriorities[] = {0, 1, 2, 0, 4, 5, 6, 7};
    for (int i = 0; i < int(mat.textures.size()); ++i) {
        int prio = TexPriorities[i];
        if (!is_animated) {
            prio += 8;
        }
        prio = std::min(prio, 15);
        __record_texture(storage, mat.textures[i], prio, distance);
    }
}

#pragma warning(pop)

#undef BBOX_POINTS
#undef _CROSS

#undef REN_UNINITIALIZE_X2
#undef REN_UNINITIALIZE_X4
#undef REN_UNINITIALIZE_X8
