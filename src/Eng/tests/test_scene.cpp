#include "test_scene.h"

#include <chrono>
#include <cmath>

#include <stb/stb_image.h>
#include <stb/stb_image_write.h>
#if defined(REN_VK_BACKEND)
#include <Ren/Vk/VKCtx.h>
#elif defined(REN_GL_BACKEND)
#include <Ren/Gl/GLCtx.h>
#endif
#include <Snd/Context.h>
#include <Sys/AssetFile.h>
#include <Sys/Json.h>
#include <Sys/MemBuf.h>
#include <Sys/ScopeExit.h>
#include <Sys/ThreadPool.h>

#include "../renderer/Renderer.h"
#include "../scene/SceneManager.h"
#include "../utils/Random.h"
#include "../utils/ShaderLoader.h"

#include "test_common.h"

namespace RendererInternal {
extern const int TaaSampleCountStatic;
}

namespace {
const int LUT_DIMS = 48;
#include "__agx.inl"

std::mutex g_stbi_mutex;
} // namespace

extern std::string_view g_device_name;
extern int g_validation_level;
extern bool g_nohwrt, g_nosubgroup;

void run_image_test(TestContext &ren_ctx, Sys::ThreadPool &threads, std::string_view test_name,
                    const std::variant<Ren::Span<const double>, Ren::Span<const int>> &thresholds,
                    const eImgTest img_test, const float res_scale, const double max_flattening,
                    const double min_detail_ratio, const int max_fireflies) {
    const auto *min_psnr = std::get_if<Ren::Span<const double>>(&thresholds);
    const auto *fireflies_max = std::get_if<Ren::Span<const int>>(&thresholds);
    using namespace std::chrono;
    using namespace Eng;

    auto start_time = high_resolution_clock::now();

    const char *test_postfix = "";
    if (img_test == eImgTest::NoGI) {
        test_postfix = "_nogi";
    } else if (img_test == eImgTest::NoDiffGI) {
        test_postfix = "_nodiffgi";
    } else if (img_test == eImgTest::NoDiffGI_RTShadow) {
        test_postfix = "_nodiffgirt";
    } else if (img_test == eImgTest::MedDiffGI || img_test == eImgTest::MedDiffGI_Dynamic) {
        test_postfix = "_meddiffgi";
    } else if (img_test == eImgTest::MedDiffGI_RadCacheDbg) {
        test_postfix = "_radcachedbg";
    } else if (img_test == eImgTest::Full_Ultra || img_test == eImgTest::Full_Ultra_Dynamic) {
        test_postfix = "_ultra";
    }

    int ref_w = -1, ref_h = -1;
    { // Determine render resolution
        std::string ref_name =
            "assets_pc/references/" + std::string(test_name) + "/ref" + test_postfix + ".uncompressed.png";

        int ref_channels;
        uint8_t *ref_img = stbi_load(ref_name.c_str(), &ref_w, &ref_h, &ref_channels, 4);
        if (!ref_img) {
            ref_name = "assets_pc/references/" + std::string(test_name) + "/ref_0" + test_postfix + ".uncompressed.png";
            ref_img = stbi_load(ref_name.c_str(), &ref_w, &ref_h, &ref_channels, 4);
        }
        require_return(ref_img != nullptr);
        SCOPE_EXIT({ stbi_image_free(ref_img); })
    }
    require_return(ref_w != -1 && ref_h != -1);

    const Ren::ApiContext &api = ren_ctx.api();
#if defined(REN_VK_BACKEND)
    require_return(g_device_name.empty() ||
                   Ren::MatchDeviceNames(api.device_properties.deviceName, g_device_name.data()));
#endif
    ren_ctx.Resize(ref_w, ref_h, true /* novsync */);

    const bool skip_test = img_test != eImgTest::NoGI && !ren_ctx.capabilities.hwrt && !ren_ctx.capabilities.swrt;
    if (skip_test) {
        const std::string combined_test_name = std::string(test_name) + test_postfix;
        printf("Test %-36s ...skipped\n", combined_test_name.c_str());
        return;
    }

    { // Run test
        ShaderLoader shader_loader(ren_ctx);
        shader_loader.LoadPipelineCache("assets_pc/");

        Random rand(0);
        auto renderer = std::make_unique<Renderer>(ren_ctx, shader_loader, rand, threads);
        renderer->InitPipelines();

        renderer->settings.resolution_scale = res_scale;

        renderer->settings.enable_motion_blur =
            (img_test == eImgTest::MedDiffGI_Dynamic || img_test == eImgTest::Full_Dynamic ||
             img_test == eImgTest::Full_Ultra_Dynamic);
        renderer->settings.enable_bloom = false;
        renderer->settings.enable_shadow_jitter = true;
        renderer->settings.enable_aberration = false;
        renderer->settings.enable_purkinje = false;
        renderer->settings.enable_sharpen = false;
        renderer->settings.enable_dof = true;
        renderer->settings.taa_mode = eTAAMode::Static;
        renderer->settings.pixel_filter = ePixelFilter::Box;
        renderer->settings.gi_cache_update_mode = eGICacheUpdateMode::Full;

        if (img_test == eImgTest::NoGI) {
            renderer->settings.reflections_quality = eReflectionsQuality::Off;
            renderer->settings.gi_quality = eGIQuality::Off;
            renderer->settings.sky_quality = eSkyQuality::Medium;
        } else if (img_test == eImgTest::NoDiffGI) {
            renderer->settings.gi_quality = eGIQuality::Off;
            renderer->settings.sky_quality = eSkyQuality::Medium;
        } else if (img_test == eImgTest::NoDiffGI_RTShadow) {
            renderer->settings.shadows_quality = eShadowsQuality::Raytraced;
            renderer->settings.gi_quality = eGIQuality::Off;
            renderer->settings.sky_quality = eSkyQuality::Medium;
        } else if (img_test == eImgTest::MedDiffGI || img_test == eImgTest::MedDiffGI_Dynamic) {
            renderer->settings.gi_quality = eGIQuality::Medium;
            renderer->settings.sky_quality = eSkyQuality::Medium;
        } else if (img_test == eImgTest::MedDiffGI_RadCacheDbg) {
            renderer->settings.gi_quality = eGIQuality::Medium;
            renderer->settings.sky_quality = eSkyQuality::Medium;
            renderer->settings.debug_rad_cache = true;
        } else if (img_test == eImgTest::Full_Ultra || img_test == eImgTest::Full_Ultra_Dynamic) {
            renderer->settings.shadows_quality = eShadowsQuality::Raytraced;
            renderer->settings.reflections_quality = eReflectionsQuality::Raytraced_High;
            renderer->settings.ssao_quality = eSSAOQuality::Ultra;
            renderer->settings.gi_quality = eGIQuality::Ultra;
            renderer->settings.sky_quality = eSkyQuality::Ultra;
            renderer->settings.transparency_quality = eTransparencyQuality::Ultra;
            renderer->settings.vol_quality = eVolQuality::Ultra;
        }

        path_config_t paths;
        SceneManager scene_manager(ren_ctx, shader_loader, nullptr, threads, paths);

        using namespace std::placeholders;
        scene_manager.SetPipelineInitializer(std::bind(&Renderer::InitPipelinesForProgram, renderer.get(), _1, _2, _3));

        Sys::MultiPoolAllocator<char> alloc(32, 512);
        Sys::JsObjectP js_scene(alloc);

        { // Load scene data from file
            const std::string scene_name = "assets_pc/scenes/" + std::string(test_name) + ".json";
            Sys::AssetFile in_scene(scene_name);
            require_return(bool(in_scene));

            const size_t scene_size = in_scene.size();

            std::unique_ptr<uint8_t[]> scene_data(new uint8_t[scene_size]);
            in_scene.Read((char *)&scene_data[0], scene_size);

            Sys::MemBuf mem(&scene_data[0], scene_size);
            std::istream in_stream(&mem);

            require_return(js_scene.Read(in_stream));
        }

        Ren::Vec3d view_pos, view_dir;
        float view_fov = 45.0f, gamma = 1.0f;
        Ren::Vec2f exposure = Ren::Vec2f{0.0f, 0.0f};

        struct cam_frame_t {
            Ren::Vec3d pos, dir;
            std::optional<Ren::Vec2f> exposure;
            std::optional<float> focus_distance;
        };
        std::vector<cam_frame_t> cam_frames;

        if (const size_t camera_ndx = js_scene.IndexOf("camera"); camera_ndx < js_scene.Size()) {
            const Sys::JsObjectP &js_cam = js_scene[camera_ndx].second.as_obj();
            if (const size_t view_origin_ndx = js_cam.IndexOf("view_origin"); view_origin_ndx < js_cam.Size()) {
                const Sys::JsArrayP &js_orig = js_cam[view_origin_ndx].second.as_arr();
                view_pos[0] = js_orig.at(0).as_num().val;
                view_pos[1] = js_orig.at(1).as_num().val;
                view_pos[2] = js_orig.at(2).as_num().val;
            }
            if (const size_t view_dir_ndx = js_cam.IndexOf("view_dir"); view_dir_ndx < js_cam.Size()) {
                const Sys::JsArrayP &js_dir = js_cam[view_dir_ndx].second.as_arr();
                view_dir[0] = js_dir.at(0).as_num().val;
                view_dir[1] = js_dir.at(1).as_num().val;
                view_dir[2] = js_dir.at(2).as_num().val;
            }
            if (const size_t fov_ndx = js_cam.IndexOf("fov"); fov_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_fov = js_cam[fov_ndx].second.as_num();
                view_fov = float(js_fov.val);
            }
            if (const size_t fstop_ndx = js_cam.IndexOf("fstop"); fstop_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_fstop = js_cam[fstop_ndx].second.as_num();
                scene_manager.main_cam().fstop = float(js_fstop.val);
            }
            if (const size_t focus_dist_ndx = js_cam.IndexOf("focus_distance"); focus_dist_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_focus_dist = js_cam[focus_dist_ndx].second.as_num();
                scene_manager.main_cam().focus_distance = float(js_focus_dist.val);
            }
            if (const size_t sensor_height_ndx = js_cam.IndexOf("sensor_height"); sensor_height_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_sensor_height = js_cam[sensor_height_ndx].second.as_num();
                scene_manager.main_cam().sensor_height = float(js_sensor_height.val);
            }
            if (const size_t lens_blades_ndx = js_cam.IndexOf("lens_blades"); lens_blades_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_lens_blades = js_cam[lens_blades_ndx].second.as_num();
                scene_manager.main_cam().lens_blades = int(js_lens_blades.val);
            }
            if (const size_t lens_rotation_ndx = js_cam.IndexOf("lens_rotation"); lens_rotation_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_lens_rotation = js_cam[lens_rotation_ndx].second.as_num();
                scene_manager.main_cam().lens_rotation = float(js_lens_rotation.val);
            }
            if (const size_t lens_ratio_ndx = js_cam.IndexOf("lens_ratio"); lens_ratio_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_lens_ratio = js_cam[lens_ratio_ndx].second.as_num();
                scene_manager.main_cam().lens_ratio = float(js_lens_ratio.val);
            }
            renderer->settings.enable_dof = scene_manager.main_cam().fstop > 0.0f;
            if (const size_t gamma_ndx = js_cam.IndexOf("gamma"); gamma_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_gamma = js_cam[gamma_ndx].second.as_num();
                gamma = float(js_gamma.val);
            }
            if (const size_t min_exposure_ndx = js_cam.IndexOf("min_exposure"); min_exposure_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_min_exposure = js_cam[min_exposure_ndx].second.as_num();
                exposure[0] = float(js_min_exposure.val);
            }
            if (const size_t max_exposure_ndx = js_cam.IndexOf("max_exposure"); max_exposure_ndx < js_cam.Size()) {
                const Sys::JsNumber &js_max_exposure = js_cam[max_exposure_ndx].second.as_num();
                exposure[1] = float(js_max_exposure.val);
            }
            if (const size_t view_transform_ndx = js_cam.IndexOf("view_transform");
                view_transform_ndx < js_cam.Size()) {
                const Sys::JsStringP &js_view_transform = js_cam[view_transform_ndx].second.as_str();
                if (js_view_transform.val == "agx") {
                    renderer->settings.tonemap_mode = eTonemapMode::LUT;
                    renderer->SetTonemapLUT(LUT_DIMS, Ren::eFormat::RGB10_A2,
                                            Ren::Span<const uint8_t>(reinterpret_cast<const uint8_t *>(__agx),
                                                                     reinterpret_cast<const uint8_t *>(__agx) +
                                                                         4 * LUT_DIMS * LUT_DIMS * LUT_DIMS));
                }
            }

            if (const size_t paths_ndx = js_cam.IndexOf("paths"); paths_ndx < js_cam.Size()) {
                const Sys::JsArrayP &js_frames = js_cam[paths_ndx].second.as_arr().at(0).as_arr();
                for (const Sys::JsElementP &el : js_frames.elements) {
                    const Sys::JsObjectP &js_frame = el.as_obj();

                    const Sys::JsArrayP &js_frame_pos = js_frame.at("pos").as_arr();
                    const Sys::JsArrayP &js_frame_rot = js_frame.at("rot").as_arr();

                    auto rx = float(js_frame_rot.at(0).as_num().val);
                    auto ry = float(js_frame_rot.at(1).as_num().val);
                    auto rz = float(js_frame_rot.at(2).as_num().val);

                    rx *= Ren::Pi<float>() / 180;
                    ry *= Ren::Pi<float>() / 180;
                    rz *= Ren::Pi<float>() / 180;

                    Ren::Mat4f transform;
                    transform = Rotate(transform, float(rz), Ren::Vec3f{0, 0, 1});
                    transform = Rotate(transform, float(rx), Ren::Vec3f{1, 0, 0});
                    transform = Rotate(transform, float(ry), Ren::Vec3f{0, 1, 0});

                    auto view_vec = Ren::Vec4f{0, -1, 0, 0};
                    view_vec = transform * view_vec;

                    cam_frame_t &frame = cam_frames.emplace_back();
                    frame.pos[0] = js_frame_pos.at(0).as_num().val;
                    frame.pos[1] = js_frame_pos.at(1).as_num().val;
                    frame.pos[2] = js_frame_pos.at(2).as_num().val;
                    frame.dir = Ren::Vec3d(view_vec);

                    if (const size_t exp_index = js_frame.IndexOf("exposure"); exp_index < js_frame.Size()) {
                        frame.exposure = float(js_frame[exp_index].second.as_num().val);
                    }
                    if (const size_t focus_ndx = js_frame.IndexOf("focus_distance"); focus_ndx < js_frame.Size()) {
                        frame.focus_distance = float(js_frame[focus_ndx].second.as_num().val);
                    }
                }
            }
        }

        if (!cam_frames.empty()) {
            require_return(std::visit([](const auto &v) { return v.size(); }, thresholds) == cam_frames.size());
            // Switch to dynamic mode
            renderer->settings.taa_mode = eTAAMode::Dynamic;
            renderer->settings.enable_shadow_jitter = false;
            // Use the first frame for warmup
            view_pos = cam_frames[0].pos;
            view_dir = cam_frames[0].dir;
            if (cam_frames[0].focus_distance.has_value()) {
                scene_manager.main_cam().focus_distance = *cam_frames[0].focus_distance;
            }
        }

        scene_manager.LoadScene(js_scene);
        { // test serialization
            Sys::JsObjectP js_scene_out(alloc);
            if (js_scene.Has("camera")) {
                js_scene_out["camera"] = js_scene["camera"];
            }
            scene_manager.SaveScene(js_scene_out);
            require(js_scene_out.Equals(js_scene, 0.001));
        }
        scene_manager.SetupView(view_pos, view_pos + view_dir, Ren::Vec3f{0.0f, 1.0f, 0.0f}, view_fov, Ren::Vec2f{0.0f},
                                gamma, exposure, Ren::Vec2f{0.05f, 10000.0f});

        //
        // Create required staging buffers
        //
        const Ren::BufferHandle instance_indices_stage_buf =
            ren_ctx.CreateBuffer(Ren::String{"Instance Indices (Upload)"}, Ren::eBufType::Upload,
                                 InstanceIndicesBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle skin_transforms_stage_buf =
            ren_ctx.CreateBuffer(Ren::String{"Skin Transforms (Upload)"}, Ren::eBufType::Upload,
                                 SkinTransformsBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle shape_keys_stage_buf = ren_ctx.CreateBuffer(
            Ren::String{"Shape Keys (Stage)"}, Ren::eBufType::Upload, ShapeKeysBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle cells_stage_buf = ren_ctx.CreateBuffer(
            Ren::String{"Cells (Upload)"}, Ren::eBufType::Upload, CellsBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle rt_cells_stage_buf = ren_ctx.CreateBuffer(
            Ren::String{"RT Cells (Upload)"}, Ren::eBufType::Upload, CellsBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle items_stage_buf = ren_ctx.CreateBuffer(
            Ren::String{"Items (Upload)"}, Ren::eBufType::Upload, ItemsBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle rt_items_stage_buf = ren_ctx.CreateBuffer(
            Ren::String{"RT Items (Upload)"}, Ren::eBufType::Upload, ItemsBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle lights_stage_buf = ren_ctx.CreateBuffer(
            Ren::String{"Lights (Upload)"}, Ren::eBufType::Upload, LightsBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle decals_stage_buf = ren_ctx.CreateBuffer(
            Ren::String{"Decals (Upload)"}, Ren::eBufType::Upload, DecalsBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle rt_geo_instances_stage_buf =
            ren_ctx.CreateBuffer(Ren::String{"RT Geo Instances (Upload)"}, Ren::eBufType::Upload,
                                 RTGeoInstancesBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle rt_sh_geo_instances_stage_buf =
            ren_ctx.CreateBuffer(Ren::String{"RT Shadow Geo Instances (Upload)"}, Ren::eBufType::Upload,
                                 RTGeoInstancesBufChunkSize * Ren::MaxFramesInFlight);
        const Ren::BufferHandle rt_vol_geo_instances_stage_buf =
            ren_ctx.CreateBuffer(Ren::String{"RT Volume Geo Instances (Upload)"}, Ren::eBufType::Upload,
                                 RTGeoInstancesBufChunkSize * Ren::MaxFramesInFlight);
        Ren::BufferHandle rt_obj_instances_stage_buf, rt_sh_obj_instances_stage_buf, rt_vol_obj_instances_stage_buf,
            rt_tlas_nodes_stage_buf, rt_sh_tlas_nodes_stage_buf, rt_vol_tlas_nodes_stage_buf;
        if (ren_ctx.capabilities.hwrt) {
            rt_obj_instances_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"RT Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                     HWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
            rt_sh_obj_instances_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"RT Shadow Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                     HWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
            rt_vol_obj_instances_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"RT Volume Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                     HWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
        } else if (ren_ctx.capabilities.swrt) {
            rt_obj_instances_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"RT Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                     SWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
            rt_sh_obj_instances_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"RT Shadow Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                     SWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
            rt_vol_obj_instances_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"RT Volume Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                     SWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
            rt_tlas_nodes_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"SWRT TLAS Nodes (Upload)"}, Ren::eBufType::Upload,
                                     SWRTTLASNodesBufChunkSize * Ren::MaxFramesInFlight);
            rt_sh_tlas_nodes_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"SWRT Shadow TLAS Nodes (Upload)"}, Ren::eBufType::Upload,
                                     SWRTTLASNodesBufChunkSize * Ren::MaxFramesInFlight);
            rt_vol_tlas_nodes_stage_buf =
                ren_ctx.CreateBuffer(Ren::String{"SWRT Volume TLAS Nodes (Upload)"}, Ren::eBufType::Upload,
                                     SWRTTLASNodesBufChunkSize * Ren::MaxFramesInFlight);
        }

        const Ren::BufferHandle shared_data_stage_buf = ren_ctx.CreateBuffer(
            Ren::String{"Shared Data (Upload)"}, Ren::eBufType::Upload, SharedDataBlockSize * Ren::MaxFramesInFlight);

        SCOPE_EXIT({
            ren_ctx.ReleaseBuffer(instance_indices_stage_buf);
            ren_ctx.ReleaseBuffer(skin_transforms_stage_buf);
            ren_ctx.ReleaseBuffer(shape_keys_stage_buf);
            ren_ctx.ReleaseBuffer(cells_stage_buf);
            ren_ctx.ReleaseBuffer(rt_cells_stage_buf);
            ren_ctx.ReleaseBuffer(items_stage_buf);
            ren_ctx.ReleaseBuffer(rt_items_stage_buf);
            ren_ctx.ReleaseBuffer(lights_stage_buf);
            ren_ctx.ReleaseBuffer(decals_stage_buf);
            ren_ctx.ReleaseBuffer(rt_geo_instances_stage_buf);
            ren_ctx.ReleaseBuffer(rt_sh_geo_instances_stage_buf);
            ren_ctx.ReleaseBuffer(rt_vol_geo_instances_stage_buf);

            if (rt_obj_instances_stage_buf) {
                ren_ctx.ReleaseBuffer(rt_obj_instances_stage_buf);
            }
            if (rt_sh_obj_instances_stage_buf) {
                ren_ctx.ReleaseBuffer(rt_sh_obj_instances_stage_buf);
            }
            if (rt_vol_obj_instances_stage_buf) {
                ren_ctx.ReleaseBuffer(rt_vol_obj_instances_stage_buf);
            }

            ren_ctx.ReleaseBuffer(shared_data_stage_buf);

            if (rt_tlas_nodes_stage_buf) {
                ren_ctx.ReleaseBuffer(rt_tlas_nodes_stage_buf);
            }
            if (rt_sh_tlas_nodes_stage_buf) {
                ren_ctx.ReleaseBuffer(rt_sh_tlas_nodes_stage_buf);
            }
            if (rt_vol_tlas_nodes_stage_buf) {
                ren_ctx.ReleaseBuffer(rt_vol_tlas_nodes_stage_buf);
            }
        })

        //
        // Initialize draw list
        //
        DrawList draw_list;
        draw_list.Init(shared_data_stage_buf, instance_indices_stage_buf, skin_transforms_stage_buf,
                       shape_keys_stage_buf, cells_stage_buf, rt_cells_stage_buf, items_stage_buf, rt_items_stage_buf,
                       lights_stage_buf, decals_stage_buf, rt_geo_instances_stage_buf, rt_sh_geo_instances_stage_buf,
                       rt_vol_geo_instances_stage_buf, rt_obj_instances_stage_buf, rt_sh_obj_instances_stage_buf,
                       rt_vol_obj_instances_stage_buf, rt_tlas_nodes_stage_buf, rt_sh_tlas_nodes_stage_buf,
                       rt_vol_tlas_nodes_stage_buf);
        draw_list.render_settings = renderer->settings;

        renderer->PrepareDrawList(scene_manager.scene_data(), scene_manager.main_cam(), scene_manager.ext_cam(),
                                  draw_list);
        scene_manager.UpdateTexturePriorities(draw_list.visible_textures, draw_list.desired_textures);

        //
        // Render image
        //

        Ren::ImgParams params;
        params.w = ref_w;
        params.h = ref_h;
#if defined(REN_GL_BACKEND)
        params.format = Ren::eFormat::RGBA8_srgb;
#else
        params.format = Ren::eFormat::RGBA8;
#endif
        params.sampling.filter = Ren::eFilter::Bilinear;
        params.sampling.wrap = Ren::eWrap::ClampToEdge;
        params.usage = Ren::Bitmask(Ren::eImgUsage::RenderTarget) | Ren::eImgUsage::Transfer;

        Ren::ImageHandle render_result =
            ren_ctx.CreateImage(Ren::String{"Render Result"}, {}, params, ren_ctx.default_mem_allocs());

        auto begin_frame = [&ren_ctx]() {
            Ren::ApiContext &api = ren_ctx.api();

#if defined(REN_VK_BACKEND)
            api.vkWaitForFences(api.device, 1, &api.in_flight_fences[api.backend_frame], VK_TRUE, UINT64_MAX);
            api.vkResetFences(api.device, 1, &api.in_flight_fences[api.backend_frame]);

            ReadbackTimestampQueries(api, api.backend_frame);
            DestroyDeferredResources(api, api.backend_frame);

            const bool reset_result = ren_ctx.default_descr_alloc().Reset();
            require_fatal(reset_result);

            ///////////////////////////////////////////////////////////////

            VkCommandBufferBeginInfo begin_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

            api.vkBeginCommandBuffer(api.draw_cmd_buf[api.backend_frame], &begin_info);
            api.curr_cmd_buf = api.draw_cmd_buf[api.backend_frame];

            api.vkCmdResetQueryPool(api.draw_cmd_buf[api.backend_frame], api.query_pools[api.backend_frame], 0,
                                    Ren::MaxTimestampQueries);
#elif defined(REN_GL_BACKEND)
            // Make sure all operations have finished
            api.in_flight_fences[api.backend_frame].ClientWaitSync();
            api.in_flight_fences[api.backend_frame] = {};

            ReadbackTimestampQueries(api, api.backend_frame);
#endif
        };

        auto end_frame = [&ren_ctx]() {
            Ren::ApiContext &api = ren_ctx.api();

#if defined(REN_VK_BACKEND)
            api.vkEndCommandBuffer(api.draw_cmd_buf[api.backend_frame]);

            const int prev_frame = (api.backend_frame + Ren::MaxFramesInFlight - 1) % Ren::MaxFramesInFlight;

            //////////////////////////////////////////////////////////////////////////////////////////////////

            VkSubmitInfo submit_info = {VK_STRUCTURE_TYPE_SUBMIT_INFO};

            const VkSemaphore wait_semaphores[] = {api.render_finished_semaphores[prev_frame]};
            const VkPipelineStageFlags wait_stages[] = {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};

            if (api.render_finished_semaphore_is_set[prev_frame]) {
                submit_info.waitSemaphoreCount = 1;
                submit_info.pWaitSemaphores = wait_semaphores;
                submit_info.pWaitDstStageMask = wait_stages;
            }

            submit_info.commandBufferCount = 1;
            submit_info.pCommandBuffers = &api.draw_cmd_buf[api.backend_frame];

            submit_info.signalSemaphoreCount = 1;
            submit_info.pSignalSemaphores = &api.render_finished_semaphores[api.backend_frame];

            VkResult res =
                api.vkQueueSubmit(api.graphics_queue, 1, &submit_info, api.in_flight_fences[api.backend_frame]);
            require_fatal(res == VK_SUCCESS);

            api.render_finished_semaphore_is_set[api.backend_frame] = true;
            api.render_finished_semaphore_is_set[prev_frame] = false;

#elif defined(REN_GL_BACKEND)
            api.in_flight_fences[api.backend_frame] = Ren::MakeFence();
#endif
            api.backend_frame = (api.backend_frame + 1) % Ren::MaxFramesInFlight;
        };

        auto validate_frame = [&](const int frame_index = -1) {
            const Ren::BufferHandle readback_buf =
                ren_ctx.CreateBuffer(Ren::String{"Temp readback buf"}, Ren::eBufType::Readback, 4 * ref_w * ref_h);

            { // Download result
                Ren::CommandBuffer cmd_buf = ren_ctx.BegTempSingleTimeCommands();

                const Ren::TransitionInfo transitions[] = {{render_result, Ren::eResState::CopySrc},
                                                           {readback_buf, Ren::eResState::CopyDst}};
                TransitionResourceStates(api, ren_ctx.storages(), cmd_buf, Ren::AllStages, Ren::AllStages, transitions);

                const auto &[img_main, img_cold] = ren_ctx.storages().images[render_result];
                const auto &[buf_main, buf_cold] = ren_ctx.storages().buffers[readback_buf];

                Image_CmdCopyToBuffer(api, img_main, img_cold, buf_main, buf_cold, cmd_buf, 0);

                ren_ctx.InsertReadbackMemoryBarrier(cmd_buf);
                ren_ctx.EndTempSingleTimeCommands(cmd_buf);
            }

            std::unique_ptr<uint8_t[]> diff_data_u8(new uint8_t[ref_w * ref_h * 3]);

            const uint8_t *img_data = ren_ctx.MapBuffer(readback_buf);
            SCOPE_EXIT({
                ren_ctx.UnmapBuffer(readback_buf);
                ren_ctx.ReleaseBuffer(readback_buf, true /* immediately */);
            })

            double mse = 0.0;
            int fireflies_cnt = 0;

            // Firefly = pixel differing from reference by >32 in any channel
            const int diff_thres = 32;

            const bool flip_y =
#if defined(REN_GL_BACKEND)
                true;
#else
                false;
#endif

            const std::string index_str = (frame_index != -1 ? "_" + std::to_string(frame_index) : "");
            const std::string ref_name = "assets_pc/references/" + std::string(test_name) + "/ref" + index_str +
                                         test_postfix + ".uncompressed.png";

            int _ref_w, _ref_h, _ref_channels;
            uint8_t *ref_img = stbi_load(ref_name.c_str(), &_ref_w, &_ref_h, &_ref_channels, 4);
            SCOPE_EXIT({ stbi_image_free(ref_img); })

            require_return(ref_img != nullptr);
            assert(_ref_w == ref_w);
            assert(_ref_h == ref_h);

            for (int j = 0; j < ref_h; ++j) {
                const int y = flip_y ? (ref_h - j - 1) : j;
                for (int i = 0; i < ref_w; ++i) {
                    const uint8_t r = img_data[4 * (y * ref_w + i) + 0];
                    const uint8_t g = img_data[4 * (y * ref_w + i) + 1];
                    const uint8_t b = img_data[4 * (y * ref_w + i) + 2];

                    const uint8_t diff_r = std::abs(r - ref_img[4 * (j * ref_w + i) + 0]);
                    const uint8_t diff_g = std::abs(g - ref_img[4 * (j * ref_w + i) + 1]);
                    const uint8_t diff_b = std::abs(b - ref_img[4 * (j * ref_w + i) + 2]);

                    diff_data_u8[3 * (j * ref_w + i) + 0] = diff_r;
                    diff_data_u8[3 * (j * ref_w + i) + 1] = diff_g;
                    diff_data_u8[3 * (j * ref_w + i) + 2] = diff_b;

                    mse += diff_r * diff_r;
                    mse += diff_g * diff_g;
                    mse += diff_b * diff_b;

                    if (diff_r > diff_thres || diff_g > diff_thres || diff_b > diff_thres) {
                        ++fireflies_cnt;
                    }
                }
            }

            // Guards for temporal flattening of high-frequency detail, which lowers error against any reference
            // and therefore improves PSNR and the firefly count. Selected on reference extrema of either polarity.
            double flattening = 0.0;   // mean shift of extrema toward their surroundings, + = detail relaxed away
            double detail_ratio = 0.0; // local contrast energy of the render vs the reference over the same pixels
            if (max_flattening >= 0.0 || min_detail_ratio >= 0.0) {
                std::vector<float> ref_luma(size_t(ref_w) * ref_h), img_luma(size_t(ref_w) * ref_h);
                for (int j = 0; j < ref_h; ++j) {
                    const int y = flip_y ? (ref_h - 1 - j) : j;
                    for (int i = 0; i < ref_w; ++i) {
                        const uint8_t *pr = &ref_img[4 * (j * ref_w + i)];
                        const uint8_t *pi = &img_data[4 * (y * ref_w + i)];
                        ref_luma[size_t(j) * ref_w + i] = 0.299f * pr[0] + 0.587f * pr[1] + 0.114f * pr[2];
                        img_luma[size_t(j) * ref_w + i] = 0.299f * pi[0] + 0.587f * pi[1] + 0.114f * pi[2];
                    }
                }

                double sum_flat = 0.0, ref_energy = 0.0, img_energy = 0.0;
                int cnt = 0;
                for (int j = 0; j < ref_h; ++j) {
                    const int j0 = std::max(j - 1, 0), j1 = std::min(j + 1, ref_h - 1);
                    for (int i = 0; i < ref_w; ++i) {
                        const int i0 = std::max(i - 1, 0), i1 = std::min(i + 1, ref_w - 1);

                        float mean = 0.0f;
                        for (int jj = j0; jj <= j1; ++jj) {
                            for (int ii = i0; ii <= i1; ++ii) {
                                mean += ref_luma[size_t(jj) * ref_w + ii];
                            }
                        }
                        mean /= float((j1 - j0 + 1) * (i1 - i0 + 1));

                        const float c = ref_luma[size_t(j) * ref_w + i];
                        const float gx = 0.5f * (ref_luma[size_t(j) * ref_w + i1] - ref_luma[size_t(j) * ref_w + i0]);
                        const float gy = 0.5f * (ref_luma[size_t(j1) * ref_w + i] - ref_luma[size_t(j0) * ref_w + i]);

                        // Extrema of the local surround: dark pits and bright ridges alike
                        if (std::sqrt(gx * gx + gy * gy) <= 6.0f || std::abs(c - mean) <= 4.0f) {
                            continue;
                        }

                        // A: measured against the surround offset, so both polarities count positive when relaxed:
                        // a dark pit contributes its brightening, a bright ridge its darkening
                        const float shift = img_luma[size_t(j) * ref_w + i] - c;
                        sum_flat += (c > mean) ? -shift : shift;

                        // B: the same stencil on the render, compared as an energy ratio
                        const float rx = 0.5f * (img_luma[size_t(j) * ref_w + i1] - img_luma[size_t(j) * ref_w + i0]);
                        const float ry = 0.5f * (img_luma[size_t(j1) * ref_w + i] - img_luma[size_t(j0) * ref_w + i]);

                        ref_energy += std::sqrt(gx * gx + gy * gy);
                        img_energy += std::sqrt(rx * rx + ry * ry);
                        ++cnt;
                    }
                }

                flattening = cnt ? sum_flat / cnt : 0.0;
                detail_ratio = ref_energy > 0.0 ? img_energy / ref_energy : 1.0;
            }

            mse /= 3.0;
            mse /= (ref_w * ref_h);

            double psnr = -10.0 * std::log10(mse / (255.0 * 255.0));
            psnr = std::floor(psnr * 100.0) / 100.0;

            const double test_duration_ms =
                duration<double>(high_resolution_clock::now() - start_time).count() * 1000.0;

            const std::string combined_test_name = std::string(test_name) + index_str + test_postfix;
            if (fireflies_max) {
                printf("Test %-36s (Fireflies: %d/%d, Time: %.2fms)\n", combined_test_name.c_str(), fireflies_cnt,
                       (*fireflies_max)[std::max(frame_index, 0)], test_duration_ms);
                fflush(stdout);
                require(fireflies_cnt <= (*fireflies_max)[std::max(frame_index, 0)]);
            } else {
                // PSNR is the base check; Flattening / Detail / Fireflies are optional extra guards
                const double psnr_thres = (*min_psnr)[std::max(frame_index, 0)];
                printf("Test %-36s (PSNR: %.2f/%.2f dB", combined_test_name.c_str(), psnr, psnr_thres);
                if (max_flattening >= 0.0) {
                    printf(", Flattening: %+.2f/%.2f", flattening, max_flattening);
                }
                if (min_detail_ratio >= 0.0) {
                    printf(", Detail: %.3f/%.3f", detail_ratio, min_detail_ratio);
                }
                if (max_fireflies >= 0) {
                    printf(", Fireflies: %d/%d", fireflies_cnt, max_fireflies);
                }
                printf(", Time: %.2fms)\n", test_duration_ms);
                fflush(stdout);

                require(psnr >= psnr_thres);
                if (max_flattening >= 0.0) {
                    require(flattening <= max_flattening);
                }
                if (min_detail_ratio >= 0.0) {
                    require(detail_ratio >= min_detail_ratio);
                }
                if (max_fireflies >= 0) {
                    require(fireflies_cnt <= max_fireflies);
                }
            }

            const std::string out_name =
                "assets_pc/references/" + std::string(test_name) + "/out" + index_str + test_postfix + ".png";
            const std::string diff_name =
                "assets_pc/references/" + std::string(test_name) + "/diff" + index_str + test_postfix + ".png";

            stbi_flip_vertically_on_write(flip_y);
            stbi_write_png(out_name.c_str(), ref_w, ref_h, 4, img_data, 4 * ref_w);
            stbi_flip_vertically_on_write(false);
            stbi_write_png(diff_name.c_str(), ref_w, ref_h, 3, diff_data_u8.get(), 3 * ref_w);
        };

        // Make sure all textures are loaded
        bool finished = false;
        for (int i = 0; i < 100000 && !finished; ++i) {
            begin_frame();
            finished = scene_manager.Serve();
            end_frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require_fatal(finished);

        renderer->reset_accumulation();

        //
        // Warmup (fill diffuse/specular history buffers)
        //
        for (int i = 0; i < 64; ++i) {
            draw_list.Clear();
            renderer->PrepareDrawList(scene_manager.scene_data(), scene_manager.main_cam(), scene_manager.ext_cam(),
                                      draw_list);

            begin_frame();
            renderer->ExecuteDrawList(draw_list, scene_manager.persistent_data(), render_result);
            end_frame();
        }

        if (img_test != eImgTest::MedDiffGI_RadCacheDbg) {
            // RadCacheDbg keeps frame_index continuous: post-warmup reset would wrap the (fi - stamp) & 0xffff eviction
            // and wipe the warm cache
            renderer->reset_accumulation();
        }

        //
        // Main capture
        //
        if (cam_frames.empty()) {
            // Static accumulation
            for (int i = 0; i < RendererInternal::TaaSampleCountStatic; ++i) {
                draw_list.Clear();
                renderer->PrepareDrawList(scene_manager.scene_data(), scene_manager.main_cam(), scene_manager.ext_cam(),
                                          draw_list);

                begin_frame();
                renderer->ExecuteDrawList(draw_list, scene_manager.persistent_data(), render_result);
                end_frame();
            }
            validate_frame();
        } else {
            // Dynamic accumulation
            for (int i = 0; i < int(cam_frames.size()); ++i) {
                const auto &frame = cam_frames[i];

                scene_manager.SetupView(frame.pos, frame.pos + frame.dir, Ren::Vec3f{0.0f, 1.0f, 0.0f}, view_fov,
                                        Ren::Vec2f{0.0f}, gamma, frame.exposure.value_or(exposure),
                                        Ren::Vec2f{0.05f, 10000.0f});
                if (frame.focus_distance.has_value()) {
                    scene_manager.main_cam().focus_distance = *frame.focus_distance;
                }

                draw_list.Clear();
                renderer->PrepareDrawList(scene_manager.scene_data(), scene_manager.main_cam(), scene_manager.ext_cam(),
                                          draw_list);

                begin_frame();
                scene_manager.Serve(); // Flushes instance-buffer updates queued by world scrolling (production frame
                                       // loop does this)
                renderer->ExecuteDrawList(draw_list, scene_manager.persistent_data(), render_result);
                end_frame();

                validate_frame(i);
                start_time = high_resolution_clock::now();
            }
        }

        ren_ctx.ReleaseImage(render_result);

        shader_loader.WritePipelineCache("assets_pc/");
    }

    ren_ctx.WaitIdle();

#if defined(REN_VK_BACKEND)
    ReadbackTimestampQueries(api, api.backend_frame);
    DestroyDeferredResources(api, api.backend_frame);
#endif

    // TODO: Remove this!
    ren_ctx.ResetAllocators();
}

void test_empty_scene(Sys::ThreadPool &threads) {
    LogErr log;
    TestContext ren_ctx(512, 512, g_device_name, g_validation_level, g_nohwrt, g_nosubgroup, &log);
    run_image_test(ren_ctx, threads, "empty_scene", INFINITY, Full);
}

void test_scroll_scene(Sys::ThreadPool &threads) {
    LogErr log;
    // 1024x1024 == HASH_GRID_CACHE_ENTRIES_COUNT: the debug view is only the hash-table dump; the compiler-dependent
    // surface-lookup band region is empty
    TestContext ren_ctx(1024, 1024, g_device_name, g_validation_level, g_nohwrt, g_nosubgroup, &log);

    // Jump/settle frames at 4.25 km; the 34 km stop crosses the 2^15 m fold and the return trip folds back to zero
    // Per-frame caps ~2x the worst measured mismatch noise (HWRT 78-350 px, SWRT/cross-pipeline 177-473 px; bug
    // reproductions are 126k+)
    run_image_test(ren_ctx, threads, "scroll_scene_dyn",
                   std::vector<int>{450, 450, 600, 660,  660,  660,  660,  660,  715,  780, 830,
                                    830, 860, 860, 1000, 1000, 1000, 1000, 1000, 1000, 1000},
                   MedDiffGI_RadCacheDbg);
}
