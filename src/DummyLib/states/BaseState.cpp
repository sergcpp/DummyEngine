#include "BaseState.h"

#include <cctype>
#include <cmath>

#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <stdexcept>

#include <optick/optick.h>
#if !defined(RELEASE_FINAL) && !defined(__ANDROID__)
#include <vtune/ittnotify.h>
#endif

#include <stb/stb_image.h>
#include <stb/stb_image_write.h>

#include <Eng/Log.h>
#include <Eng/ViewerStateManager.h>
#include <Eng/renderer/Renderer.h>
#include <Eng/scene/PhysicsManager.h>
#include <Eng/scene/SceneManager.h>
#include <Eng/utils/Load.h>
#include <Eng/utils/Random.h>
#include <Eng/utils/ShaderLoader.h>
#include <Eng/widgets/CmdlineUI.h>
#include <Eng/widgets/DebugFrameUI.h>
#include <Gui/Image9Patch.h>
#include <Gui/Renderer.h>
#include <Ren/Context.h>
#include <Sys/AssetFile.h>
#include <Sys/Json.h>
#include <Sys/MemBuf.h>
#include <Sys/ScopeExit.h>
#include <Sys/ThreadPool.h>
#include <Sys/Time_.h>

#if defined(REN_VK_BACKEND)
#include <Ren/Vk/VKCtx.h>
#endif

#include "../DatasetDump.h"
#include "../Viewer.h"
#include "../widgets/FontStorage.h"

namespace Ray {
extern const int LUT_DIMS;
extern const uint32_t *transform_luts[];
} // namespace Ray

namespace RendererInternal {
extern const int TaaSampleCountStatic;
}

namespace {
/// Dataset subdirectory for a run: `--dump-tag`, else the scene file name without extension
std::string DumpTag(const AppParams &params) {
    std::string tag = params.dump_tag;
    if (tag.empty()) {
        tag = params.scene_name;
        const size_t slash = tag.find_last_of("/\\");
        if (slash != std::string::npos) {
            tag = tag.substr(slash + 1);
        }
        const size_t dot = tag.find_last_of('.');
        if (dot != std::string::npos) {
            tag = tag.substr(0, dot);
        }
    }
    return tag;
}
} // namespace

namespace BaseStateInternal {
const bool USE_TWO_THREADS = true;

// The physical sky model is lit by the sun which is disabled in a lot of scenes. These are the
// values used by the scenes that do have it (bistro, sponza)
const Ren::Vec3f PHYS_SKY_SUN_COL{144809.867f, 129443.618f, 127098.894f};
const float PHYS_SKY_SUN_ANGLE = 0.526f;

float ray_fstop_from_eng(const Ren::Camera &cam) { return 0.5f * cam.fstop * cam.sensor_height; }

Ren::eResState to_ren_state(const Ray::eGPUResState state) {
    switch (state) {
    case Ray::eGPUResState::RenderTarget:
        return Ren::eResState::RenderTarget;
    case Ray::eGPUResState::UnorderedAccess:
        return Ren::eResState::UnorderedAccess;
    case Ray::eGPUResState::DepthRead:
        return Ren::eResState::DepthRead;
    case Ray::eGPUResState::DepthWrite:
        return Ren::eResState::DepthWrite;
    case Ray::eGPUResState::ShaderResource:
        return Ren::eResState::ShaderResource;
    case Ray::eGPUResState::CopyDst:
        return Ren::eResState::CopyDst;
    case Ray::eGPUResState::CopySrc:
        return Ren::eResState::CopySrc;
    default:
        break;
    }
    assert(false);
    return Ren::eResState::Undefined;
}

Ray::eGPUResState to_ray_state(const Ren::eResState state) {
    switch (state) {
    case Ren::eResState::RenderTarget:
        return Ray::eGPUResState::RenderTarget;
    case Ren::eResState::UnorderedAccess:
        return Ray::eGPUResState::UnorderedAccess;
    case Ren::eResState::DepthRead:
        return Ray::eGPUResState::DepthRead;
    case Ren::eResState::DepthWrite:
        return Ray::eGPUResState::DepthWrite;
    case Ren::eResState::ShaderResource:
        return Ray::eGPUResState::ShaderResource;
    case Ren::eResState::CopyDst:
        return Ray::eGPUResState::CopyDst;
    case Ren::eResState::CopySrc:
        return Ray::eGPUResState::CopySrc;
    default:
        break;
    }
    assert(false);
    return Ray::eGPUResState(-1);
}

} // namespace BaseStateInternal

BaseState::BaseState(Viewer *viewer) : viewer_(viewer) {
    using namespace BaseStateInternal;

    // Gamepad bindings live here; keyboard movement stays event-driven in the
    // camera controllers (WASD is gated on a held mouse button there).
    // XInput thumbstick Y is positive-up (MS docs: negative = down/left).
    // Move scales are +1; look scales are -1 because the stick-look rotation
    // expressions mirror the grab-world mouse look (drag right -> look left),
    // while gamepad look must be FPS-style (stick right -> look right)
    actions_.BindGamepadAxis(Eng::eActionId::MoveForward, uint32_t(Eng::eGamepadAxis::LeftStickY), 1.0f);
    actions_.BindGamepadAxis(Eng::eActionId::MoveRight, uint32_t(Eng::eGamepadAxis::LeftStickX), 1.0f);
    actions_.BindGamepadAxis(Eng::eActionId::LookX, uint32_t(Eng::eGamepadAxis::RightStickX), -1.0f);
    actions_.BindGamepadAxis(Eng::eActionId::LookY, uint32_t(Eng::eGamepadAxis::RightStickY), -1.0f);
    actions_.BindKey(Eng::eActionId::ToggleCmdline, Eng::eKey::Grave);
    actions_.BindKey(Eng::eActionId::Quit, Eng::eKey::Escape);

    cmdline_ui_ = viewer->cmdline_ui();

    ren_ctx_ = viewer->ren_ctx();
    snd_ctx_ = viewer->snd_ctx();
    log_ = viewer->log();

    renderer_ = viewer->renderer();
    scene_manager_ = viewer->scene_manager();
    physics_manager_ = viewer->physics_manager();
    shader_loader_ = viewer->shader_loader();
    threads_ = viewer->threads();

    ui_renderer_ = viewer->ui_renderer();
    ui_root_ = viewer->ui_root();

    font_ = viewer->font_storage()->FindFont("main_font");

    debug_ui_ = viewer->debug_ui();

    random_ = viewer->random();

    // Prepare cam for probes updating
    temp_probe_cam_.Perspective(Ren::eZRange::OneToZero, 90.0f, 1.0f, Ren::Vec2f{0.1f, 10000.0f});
    temp_probe_cam_.set_render_mask(uint32_t(Eng::Drawable::eVisibility::Probes));

    //
    // Create required staging buffers
    //
    const Ren::BufferHandle instance_indices_stage =
        ren_ctx_->CreateBuffer(Ren::String{"Instance Indices (Upload)"}, Ren::eBufType::Upload,
                               Eng::InstanceIndicesBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(instance_indices_stage);
    const Ren::BufferHandle skin_transforms_stage =
        ren_ctx_->CreateBuffer(Ren::String{"Skin Transforms (Upload)"}, Ren::eBufType::Upload,
                               Eng::SkinTransformsBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(skin_transforms_stage);
    const Ren::BufferHandle shape_keys_stage = ren_ctx_->CreateBuffer(
        Ren::String{"Shape Keys (Upload)"}, Ren::eBufType::Upload, Eng::ShapeKeysBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(shape_keys_stage);
    const Ren::BufferHandle cells_stage = ren_ctx_->CreateBuffer(Ren::String{"Cells (Upload)"}, Ren::eBufType::Upload,
                                                                 Eng::CellsBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(cells_stage);
    const Ren::BufferHandle rt_cells_stage = ren_ctx_->CreateBuffer(
        Ren::String{"RT Cells (Upload)"}, Ren::eBufType::Upload, Eng::CellsBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(rt_cells_stage);
    const Ren::BufferHandle items_stage = ren_ctx_->CreateBuffer(Ren::String{"Items (Upload)"}, Ren::eBufType::Upload,
                                                                 Eng::ItemsBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(items_stage);
    const Ren::BufferHandle rt_items_stage = ren_ctx_->CreateBuffer(
        Ren::String{"RT Items (Upload)"}, Ren::eBufType::Upload, Eng::ItemsBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(rt_items_stage);
    const Ren::BufferHandle lights_stage = ren_ctx_->CreateBuffer(Ren::String{"Lights (Upload)"}, Ren::eBufType::Upload,
                                                                  Eng::LightsBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(lights_stage);
    const Ren::BufferHandle decals_stage = ren_ctx_->CreateBuffer(Ren::String{"Decals (Upload)"}, Ren::eBufType::Upload,
                                                                  Eng::DecalsBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(decals_stage);
    const Ren::BufferHandle rt_geo_instances_stage =
        ren_ctx_->CreateBuffer(Ren::String{"RT Geo Instances (Upload)"}, Ren::eBufType::Upload,
                               Eng::RTGeoInstancesBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(rt_geo_instances_stage);
    const Ren::BufferHandle rt_sh_geo_instances_stage =
        ren_ctx_->CreateBuffer(Ren::String{"RT Shadow Geo Instances (Upload)"}, Ren::eBufType::Upload,
                               Eng::RTGeoInstancesBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(rt_sh_geo_instances_stage);
    const Ren::BufferHandle rt_vol_geo_instances_stage =
        ren_ctx_->CreateBuffer(Ren::String{"RT Volume Geo Instances (Upload)"}, Ren::eBufType::Upload,
                               Eng::RTGeoInstancesBufChunkSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(rt_vol_geo_instances_stage);

    Ren::BufferHandle rt_obj_instances_stage, rt_sh_obj_instances_stage, rt_vol_obj_instances_stage,
        rt_tlas_nodes_stage, rt_sh_tlas_nodes_stage, rt_vol_tlas_nodes_stage;
    if (ren_ctx_->capabilities.hwrt) {
        rt_obj_instances_stage = ren_ctx_->CreateBuffer(Ren::String{"RT Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                                        Eng::HWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
        rt_sh_obj_instances_stage =
            ren_ctx_->CreateBuffer(Ren::String{"RT Shadow Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                   Eng::HWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
        rt_vol_obj_instances_stage =
            ren_ctx_->CreateBuffer(Ren::String{"RT Volume Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                   Eng::HWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
    } else if (ren_ctx_->capabilities.swrt) {
        rt_obj_instances_stage = ren_ctx_->CreateBuffer(Ren::String{"RT Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                                        Eng::SWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
        rt_sh_obj_instances_stage =
            ren_ctx_->CreateBuffer(Ren::String{"RT Shadow Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                   Eng::SWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
        rt_vol_obj_instances_stage =
            ren_ctx_->CreateBuffer(Ren::String{"RT Volume Obj Instances (Upload)"}, Ren::eBufType::Upload,
                                   Eng::SWRTObjInstancesBufChunkSize * Ren::MaxFramesInFlight);
        rt_tlas_nodes_stage = ren_ctx_->CreateBuffer(Ren::String{"SWRT TLAS Nodes (Upload)"}, Ren::eBufType::Upload,
                                                     Eng::SWRTTLASNodesBufChunkSize * Ren::MaxFramesInFlight);
        rt_sh_tlas_nodes_stage =
            ren_ctx_->CreateBuffer(Ren::String{"SWRT Shadow TLAS Nodes (Upload)"}, Ren::eBufType::Upload,
                                   Eng::SWRTTLASNodesBufChunkSize * Ren::MaxFramesInFlight);
        rt_vol_tlas_nodes_stage =
            ren_ctx_->CreateBuffer(Ren::String{"SWRT Volume TLAS Nodes (Upload)"}, Ren::eBufType::Upload,
                                   Eng::SWRTTLASNodesBufChunkSize * Ren::MaxFramesInFlight);
    }

    stage_buffers_.push_back(rt_obj_instances_stage);
    stage_buffers_.push_back(rt_sh_obj_instances_stage);
    stage_buffers_.push_back(rt_vol_obj_instances_stage);
    stage_buffers_.push_back(rt_tlas_nodes_stage);
    stage_buffers_.push_back(rt_sh_tlas_nodes_stage);
    stage_buffers_.push_back(rt_vol_tlas_nodes_stage);

    const Ren::BufferHandle shared_data_stage = ren_ctx_->CreateBuffer(
        Ren::String{"Shared Data (Upload)"}, Ren::eBufType::Upload, Eng::SharedDataBlockSize * Ren::MaxFramesInFlight);
    stage_buffers_.push_back(shared_data_stage);

    //
    // Initialize draw lists
    //
    for (int i = 0; i < 2; i++) {
        main_view_lists_[i].Init(shared_data_stage, instance_indices_stage, skin_transforms_stage, shape_keys_stage,
                                 cells_stage, rt_cells_stage, items_stage, rt_items_stage, lights_stage, decals_stage,
                                 rt_geo_instances_stage, rt_sh_geo_instances_stage, rt_vol_geo_instances_stage,
                                 rt_obj_instances_stage, rt_sh_obj_instances_stage, rt_vol_obj_instances_stage,
                                 rt_tlas_nodes_stage, rt_sh_tlas_nodes_stage, rt_vol_tlas_nodes_stage);
    }
}

BaseState::~BaseState() {
    for (const Ren::BufferHandle b : stage_buffers_) {
        if (b) {
            ren_ctx_->ReleaseBuffer(b);
        }
    }
}

void BaseState::Enter() {
    using namespace BaseStateInternal;

    renderer_->InitPipelines();

    if (USE_TWO_THREADS) {
        background_thread_ = std::thread(std::bind(&BaseState::BackgroundProc, this));
    }

    /*{ // Create temporary buffer to update probes
        FrameBuf::ColorAttachmentDesc desc;
        desc.format = Ren::eFormat::RawRGB16F;
        desc.filter = Ren::eFilter::NoFilter;
        desc.wrap = Ren::eWrap::ClampToEdge;

        const int res = scene_manager_->scene_data().probe_storage.res();
        temp_probe_buf_ = FrameBuf("Temp probe", *ren_ctx_, res, res, &desc, 1, {}, 1, ren_ctx_->log());
    }*/

    cmdline_ui_->RegisterCommand("r_wireframe", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_wireframe = !renderer_->settings.debug_wireframe;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_culling", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_culling = !renderer_->settings.enable_culling;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_lightmap", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_lightmap = !renderer_->settings.enable_lightmap;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_lights", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_lights = !renderer_->settings.enable_lights;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_decals", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_decals = !renderer_->settings.enable_decals;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_motionBlur", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_motion_blur = !renderer_->settings.enable_motion_blur;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_bloom", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_bloom = !renderer_->settings.enable_bloom;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_sharpen", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_sharpen = !renderer_->settings.enable_sharpen;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_dof", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_dof = !renderer_->settings.enable_dof;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_bvh_validate", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            scene_manager_->set_bvh_validate(args[1].num > 0.5);
        } else {
            scene_manager_->set_bvh_validate(!scene_manager_->bvh_validate());
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_bvh_rebuild", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            scene_manager_->set_bvh_rebuild_frac(float(args[1].num));
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_shadows", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            if (args[1].num > 1.5) {
                renderer_->settings.shadows_quality = Eng::eShadowsQuality::Raytraced;
            } else if (args[1].num > 0.5) {
                renderer_->settings.shadows_quality = Eng::eShadowsQuality::High;
            } else {
                renderer_->settings.shadows_quality = Eng::eShadowsQuality::Off;
            }
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_reflections", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            if (args[1].num > 2.5) {
                renderer_->settings.reflections_quality = Eng::eReflectionsQuality::Raytraced_High;
            } else if (args[1].num > 1.5) {
                renderer_->settings.reflections_quality = Eng::eReflectionsQuality::Raytraced_Normal;
            } else if (args[1].num > 0.5) {
                renderer_->settings.reflections_quality = Eng::eReflectionsQuality::High;
            } else {
                renderer_->settings.reflections_quality = Eng::eReflectionsQuality::Off;
            }
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_taa", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            if (args[1].num > 1.5) {
                renderer_->settings.taa_mode = Eng::eTAAMode::Static;
            } else if (args[1].num > 0.5) {
                renderer_->settings.taa_mode = Eng::eTAAMode::Dynamic;
            } else {
                renderer_->settings.taa_mode = Eng::eTAAMode::Off;
            }
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_locking", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_locking = !renderer_->settings.enable_locking;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_tonemap", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            if (args[1].num > 3.5) {
                renderer_->settings.tonemap_mode = Eng::eTonemapMode::LUT;
                renderer_->SetTonemapLUT(
                    Ray::LUT_DIMS, Ren::eFormat::RGB10_A2,
                    Ren::Span<const uint8_t>(reinterpret_cast<const uint8_t *>(
                                                 Ray::transform_luts[int(Ray::eViewTransform::Filmic_HighContrast)]),
                                             4 * Ray::LUT_DIMS * Ray::LUT_DIMS * Ray::LUT_DIMS));
            } else if (args[1].num > 2.5) {
                renderer_->settings.tonemap_mode = Eng::eTonemapMode::LUT;
                renderer_->SetTonemapLUT(
                    Ray::LUT_DIMS, Ren::eFormat::RGB10_A2,
                    Ren::Span<const uint8_t>(reinterpret_cast<const uint8_t *>(
                                                 Ray::transform_luts[int(Ray::eViewTransform::Filmic_MediumContrast)]),
                                             4 * Ray::LUT_DIMS * Ray::LUT_DIMS * Ray::LUT_DIMS));
            } else if (args[1].num > 1.5) {
                renderer_->settings.tonemap_mode = Eng::eTonemapMode::LUT;
                renderer_->SetTonemapLUT(
                    Ray::LUT_DIMS, Ren::eFormat::RGB10_A2,
                    Ren::Span<const uint8_t>(
                        reinterpret_cast<const uint8_t *>(Ray::transform_luts[int(Ray::eViewTransform::AgX)]),
                        reinterpret_cast<const uint8_t *>(Ray::transform_luts[int(Ray::eViewTransform::AgX)]) +
                            4 * Ray::LUT_DIMS * Ray::LUT_DIMS * Ray::LUT_DIMS));
            } else if (args[1].num > 0.5) {
                renderer_->settings.tonemap_mode = Eng::eTonemapMode::Standard;
            } else {
                renderer_->settings.tonemap_mode = Eng::eTonemapMode::Off;
            }
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_pt", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        use_pt_ = !use_pt_;
        if (use_pt_) {
            InitRenderer_PT();
            InitScene_PT();
            invalidate_view_ = true;
        } else {
            ray_scene_.reset();
            ray_renderer_.reset();
            ren_ctx_->ReleaseImage(pt_result_);
            pt_result_ = {};
            renderer_->reset_pre_exposure();
            ReloadSceneResources();
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_mode", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args[1].num > 0.5) {
            renderer_->settings.render_mode = Eng::eRenderMode::Forward;
        } else {
            renderer_->settings.render_mode = Eng::eRenderMode::Deferred;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_ssao", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args[1].num > 1.5) {
            renderer_->settings.ssao_quality = Eng::eSSAOQuality::Ultra;
        } else if (args[1].num > 0.5) {
            renderer_->settings.ssao_quality = Eng::eSSAOQuality::High;
        } else {
            renderer_->settings.ssao_quality = Eng::eSSAOQuality::Off;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_gi", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args[1].num > 2.5) {
            renderer_->settings.gi_quality = Eng::eGIQuality::Ultra;
        } else if (args[1].num > 1.5) {
            renderer_->settings.gi_quality = Eng::eGIQuality::High;
        } else if (args[1].num > 0.5) {
            renderer_->settings.gi_quality = Eng::eGIQuality::Medium;
        } else {
            renderer_->settings.gi_quality = Eng::eGIQuality::Off;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_sky", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args[1].num > 2.5) {
            renderer_->settings.sky_quality = Eng::eSkyQuality::Validation;
        } else if (args[1].num > 1.5) {
            renderer_->settings.sky_quality = Eng::eSkyQuality::Ultra;
        } else if (args[1].num > 0.5) {
            renderer_->settings.sky_quality = Eng::eSkyQuality::High;
        } else {
            renderer_->settings.sky_quality = Eng::eSkyQuality::Medium;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_oit", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args[1].num > 0.5) {
            renderer_->settings.transparency_quality = Eng::eTransparencyQuality::Ultra;
        } else {
            renderer_->settings.transparency_quality = Eng::eTransparencyQuality::High;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_volumetrics", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args[1].num > 1.5) {
            renderer_->settings.vol_quality = Eng::eVolQuality::Ultra;
        } else if (args[1].num > 0.5) {
            renderer_->settings.vol_quality = Eng::eVolQuality::High;
        } else {
            renderer_->settings.vol_quality = Eng::eVolQuality::Off;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_shadowJitter", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.enable_shadow_jitter = !renderer_->settings.enable_shadow_jitter;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_resScale", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.resolution_scale = float(args[1].num);
        return true;
    });

    cmdline_ui_->RegisterCommand("r_sunDir", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        sun_dir_[0] = float(args[1].num);
        sun_dir_[1] = float(args[2].num);
        sun_dir_[2] = float(args[3].num);
        return true;
    });

    cmdline_ui_->RegisterCommand("env", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() < 2) {
            const Eng::SceneData &scene_data = scene_manager_->scene_data();
            log_->Info("Current env map: %s",
                       scene_data.env.env_map_name.empty() ? "<none>" : scene_data.env.env_map_name.c_str());
            log_->Info("Current back map: %s",
                       scene_data.env.back_map_name.empty() ? "<env map>" : scene_data.env.back_map_name.c_str());
            log_->Info("Usage: env [phys|none|<env map name>]");

            std::error_code ec;
            for (const auto &entry :
                 std::filesystem::directory_iterator(std::string{scene_manager_->paths().textures_path} + "env", ec)) {
                if (entry.path().extension() == ".dds") {
                    log_->Info("\tenv/%s", entry.path().filename().string().c_str());
                }
            }
            return true;
        }

        std::string_view env_name = args[1].str;
        if (env_name == "phys" || env_name == "physical" || env_name == "sky") {
            env_name = "physical_sky";
        }

        // Env map image is referenced by draw lists, so the same synchronization as during
        // scene reload is required
        if (USE_TWO_THREADS) {
            std::unique_lock<std::mutex> lock(mtx_);
            while (notified_) {
                thr_done_.wait(lock);
            }
        }

        if (scene_manager_->SetEnvMap(env_name)) {
            Eng::SceneData &scene_data = scene_manager_->scene_data();
            if (scene_data.env.env_map_name == "physical_sky") {
                if (!(Length2(scene_data.env.sun_col) > FLT_EPSILON)) {
                    // Sky model has no light source without the sun
                    phys_sky_prev_sun_col_ = scene_data.env.sun_col;
                    phys_sky_prev_sun_angle_ = scene_data.env.sun_angle;
                    scene_data.env.sun_col = PHYS_SKY_SUN_COL;
                    scene_data.env.sun_angle = PHYS_SKY_SUN_ANGLE;
                    phys_sky_sun_replaced_ = true;

                    log_->Info("Sun was disabled in the scene, using (%f, %f, %f) with %f deg angular size."
                               " Use r_sunDir to move it.",
                               scene_data.env.sun_col[0], scene_data.env.sun_col[1], scene_data.env.sun_col[2],
                               scene_data.env.sun_angle);
                }
            } else if (phys_sky_sun_replaced_) {
                scene_data.env.sun_col = phys_sky_prev_sun_col_;
                scene_data.env.sun_angle = phys_sky_prev_sun_angle_;
                phys_sky_sun_replaced_ = false;
                log_->Info("Scene sun parameters restored");
            }

            main_view_lists_[0].Clear();
            main_view_lists_[1].Clear();

            renderer_->invalidate_framegraph();
            scene_manager_->ClearGICache(ren_ctx_->current_cmd_buf());

            if (use_pt_) {
                UpdateEnv_PT();
            }
            invalidate_view_ = true;

            log_->Info("Env map set to %s",
                       scene_data.env.env_map_name.empty() ? "<none>" : scene_data.env.env_map_name.c_str());
        }

        if (USE_TWO_THREADS) {
            notified_ = true;
            thr_notify_.notify_one();
        }
        return true;
    });

    /*cmdline_ui_->RegisterCommand("r_updateProbes", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        Eng::SceneData &scene_data = scene_manager_->scene_data();

        const int res = scene_data.probe_storage.res(), capacity = scene_data.probe_storage.capacity();
        const bool result =
            scene_data.probe_storage.Resize(ren_ctx_->api(), ren_ctx_->default_mem_allocs(),
                                            Ren::eFormat::RGBA8888, res, capacity, ren_ctx_->log());
        assert(result);

        update_all_probes_ = true;

        return true;
    });*/

    /*cmdline_ui_->RegisterCommand("r_cacheProbes", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        const Eng::SceneData &scene_data = scene_manager_->scene_data();

        const Eng::CompStorage *lprobes = scene_data.comp_store[Eng::CompProbe];
        Eng::SceneManager::WriteProbeCache("assets/textures/probes_cache", scene_data.name,
                                           scene_data.probe_storage, lprobes, ren_ctx_->log());

        // probe textures were written, convert them
        Viewer::PrepareAssets("pc");

        return true;
    });*/

    cmdline_ui_->RegisterCommand("map", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() != 2 || args[1].type != Eng::CmdlineUI::eArgType::String) {
            return false;
        }

        // TODO: refactor this
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s/scenes/%.*s", ASSETS_BASE_PATH, int(args[1].str.length()), args[1].str.data());
        LoadScene(buf);

        return true;
    });

    cmdline_ui_->RegisterCommand("save", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        Sys::MultiPoolAllocator<char> alloc(32, 512);
        Sys::JsObjectP out_scene(alloc);

        SaveScene(out_scene);

        { // Write output file
            std::string name_str;

            { // get scene file name
                const Eng::SceneData &scene_data = scene_manager_->scene_data();
                name_str = scene_data.name.c_str();
            }

            { // rotate backup files
                for (int i = 7; i > 0; i--) {
                    const std::string name1 = "assets/scenes/" + name_str + ".json" + std::to_string(i),
                                      name2 = "assets/scenes/" + name_str + ".json" + std::to_string(i + 1);
                    if (!std::ifstream(name1).good()) {
                        continue;
                    }

                    if (i == 7 && std::ifstream(name2).good()) {
                        const int ret = std::remove(name2.c_str());
                        if (ret) {
                            ren_ctx_->log()->Error("Failed to remove file %s", name2.c_str());
                            return false;
                        }
                    }

                    const int ret = std::rename(name1.c_str(), name2.c_str());
                    if (ret) {
                        ren_ctx_->log()->Error("Failed to rename file %s", name1.c_str());
                        return false;
                    }
                }
            }

            { // write scene file
                const std::string name1 = "assets/scenes/" + name_str + ".json",
                                  name2 = "assets/scenes/" + name_str + ".json1";

                const int ret = std::rename(name1.c_str(), name2.c_str());
                if (ret) {
                    ren_ctx_->log()->Error("Failed to rename file %s", name1.c_str());
                    return false;
                }

                std::ofstream out_file(name1, std::ios::binary);
                out_file.precision(std::numeric_limits<double>::max_digits10);
                out_scene.Write(out_file);
            }
        }

        // scene file was written, copy it to assets_pc folder
        Viewer::PrepareAssets("pc");

        return true;
    });

    cmdline_ui_->RegisterCommand("r_reloadTextures", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        scene_manager_->ForceTextureReload();
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showCull", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_culling = !renderer_->settings.debug_culling;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showShadows", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_shadows = !renderer_->settings.debug_shadows;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showLights", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_lights = !renderer_->settings.debug_lights;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showDecals", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_decals = !renderer_->settings.debug_decals;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showDeferred", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_deferred = !renderer_->settings.debug_deferred;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showSSAO", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_ssao = !renderer_->settings.debug_ssao;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showBVH", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_bvh = !renderer_->settings.debug_bvh;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showProbes", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            renderer_->settings.debug_probes = int8_t(args[1].num);
        } else {
            renderer_->settings.debug_probes = -1;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showOIT", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            renderer_->settings.debug_oit_layer = int8_t(args[1].num);
        } else {
            renderer_->settings.debug_oit_layer = -1;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showEllipsoids", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_ellipsoids = !renderer_->settings.debug_ellipsoids;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showRT", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            if (args[1].num > 1.5) {
                renderer_->settings.debug_rt = Eng::eDebugRT::Volume;
            } else if (args[1].num > 0.5) {
                renderer_->settings.debug_rt = Eng::eDebugRT::Shadow;
            } else {
                renderer_->settings.debug_rt = Eng::eDebugRT::Main;
            }
        } else {
            renderer_->settings.debug_rt = Eng::eDebugRT::Off;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showDenoise", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            if (args[1].num < 0.5) {
                renderer_->settings.debug_denoise = Eng::eDebugDenoise::Reflection;
            } else if (args[1].num < 1.5) {
                renderer_->settings.debug_denoise = Eng::eDebugDenoise::GI;
            } else if (args[1].num < 2.5) {
                renderer_->settings.debug_denoise = Eng::eDebugDenoise::Shadow;
            }
        } else {
            renderer_->settings.debug_denoise = Eng::eDebugDenoise::Off;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showMotion", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_motion = !renderer_->settings.debug_motion;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showDisocclusion", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_disocclusion = !renderer_->settings.debug_disocclusion;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showLocking", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_locking = !renderer_->settings.debug_locking;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showLumaHistory", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_luma_hist = !renderer_->settings.debug_luma_hist;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showAlbedo", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_albedo = !renderer_->settings.debug_albedo;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showDepth", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_depth = !renderer_->settings.debug_depth;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showNormals", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_normals = !renderer_->settings.debug_normals;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showRoughness", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_roughness = !renderer_->settings.debug_roughness;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showMetallic", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_metallic = !renderer_->settings.debug_metallic;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showRadCache", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_rad_cache = !renderer_->settings.debug_rad_cache;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showUI", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        ui_enabled_ = !ui_enabled_;
        return true;
    });

    cmdline_ui_->RegisterCommand("r_showFrame", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        if (args.size() > 1) {
            if (args[1].num > 0.5) {
                renderer_->settings.debug_frame = Eng::eDebugFrame::Full;
            } else {
                renderer_->settings.debug_frame = Eng::eDebugFrame::Simple;
            }
        } else {
            renderer_->settings.debug_frame = Eng::eDebugFrame::Off;
        }
        return true;
    });

    cmdline_ui_->RegisterCommand("r_freeze", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        renderer_->settings.debug_freeze = !renderer_->settings.debug_freeze;
        return true;
    });

    cmdline_ui_->RegisterCommand("gamepad_dump", [this](Ren::Span<const Eng::CmdlineUI::ArgData> args) -> bool {
        (void)args;
        Eng::GamepadManager *gpad = viewer_->gamepad_manager();
        const bool on = !gpad->dump_enabled();
        gpad->SetDump(on);
        log_->Info("Gamepad dump %s", on ? "enabled" : "disabled");
        return true;
    });

    // Initialize first draw list
    UpdateFrame(0);
}

bool BaseState::LoadScene(std::string_view name) {
    using namespace BaseStateInternal;

    // wait for backgroud thread iteration
    if (USE_TWO_THREADS) {
        std::unique_lock<std::mutex> lock(mtx_);
        while (notified_) {
            thr_done_.wait(lock);
        }
    }

    // clear outdated draw data
    main_view_lists_[0].Clear();
    main_view_lists_[1].Clear();

    Sys::MultiPoolAllocator<char> alloc(32, 512);
    Sys::JsObjectP js_scene(alloc), js_probe_cache(alloc);

    { // Load scene data from file
        std::string scene_file =
#if defined(__ANDROID__)
            "assets/";
#else
            "assets_pc/";
#endif
        scene_file += name;
        Sys::AssetFile in_scene(scene_file);
        if (!in_scene) {
            log_->Error("Can not open scene file %s", scene_file.c_str());
            return false;
        }

        const size_t scene_size = in_scene.size();

        std::unique_ptr<uint8_t[]> scene_data(new uint8_t[scene_size]);
        in_scene.Read((char *)&scene_data[0], scene_size);

        Sys::MemBuf mem(&scene_data[0], scene_size);
        std::istream in_stream(&mem);

        if (!js_scene.Read(in_stream)) {
            throw std::runtime_error("Cannot load scene!");
        }
    }

    OnPreloadScene(js_scene);

    try {
        Ren::Bitmask<Eng::eSceneLoadFlags> load_flags = Eng::SceneLoadAll;
        if (viewer_->app_params.pt) {
            load_flags &= ~Ren::Bitmask<Eng::eSceneLoadFlags>{Eng::eSceneLoadFlags::Textures};
            load_flags &= ~Ren::Bitmask<Eng::eSceneLoadFlags>{Eng::eSceneLoadFlags::LightTree};
        }
        scene_manager_->LoadScene(js_scene, load_flags);
    } catch (std::exception &e) {
        log_->Info("Error loading scene: %s", e.what());
    }

    OnPostloadScene(js_scene);

    orig_settings_ = renderer_->settings;
    if (!viewer_->app_params.ref_name.empty() || (DumpRequested() && !viewer_->app_params.dump_rt)) {
        // Set to lower settings for faster loading. Realtime datasets keep the preset quality: the
        // upscaler is supposed to learn from the same buffers the shipped pipeline produces
        renderer_->settings.reflections_quality = Eng::eReflectionsQuality::Off;
        renderer_->settings.gi_quality = Eng::eGIQuality::Off;
        renderer_->settings.gi_cache_update_mode = Eng::eGICacheUpdateMode::Off;
        renderer_->settings.shadows_quality = Eng::eShadowsQuality::High;
    }

    if (USE_TWO_THREADS) {
        notified_ = true;
        thr_notify_.notify_one();
    }

    return true;
}

void BaseState::OnPreloadScene(Sys::JsObjectP &js_scene) {
    if (!viewer_->app_params.ref_name.empty() || DumpRequested()) {
        // Increase texture streaming speed if we are capturing
        scene_manager_->StopTextureLoaderThread();
        scene_manager_->StartTextureLoaderThread(24 /* requests */, 16 /* mips */);
    }
}

void BaseState::OnPostloadScene(Sys::JsObjectP &js_scene) {
    // trigger probes update
    probes_dirty_ = false;

    if (!viewer_->app_params.ref_name.empty() || DumpRequested()) {
        Ren::ImgParams params;
        params.w = viewer_->width;
        params.h = viewer_->height;
#if defined(REN_GL_BACKEND)
        params.format = Ren::eFormat::RGBA8_srgb;
#else
        params.format = Ren::eFormat::RGBA8;
#endif
        params.sampling.filter = Ren::eFilter::Bilinear;
        params.sampling.wrap = Ren::eWrap::ClampToEdge;
        params.usage = Ren::Bitmask(Ren::eImgUsage::RenderTarget) | Ren::eImgUsage::Transfer;

        capture_result_ =
            ren_ctx_->CreateImage(Ren::String{"Capture Result"}, {}, params, ren_ctx_->default_mem_allocs());
        assert(capture_result_);
    }

    if (viewer_->app_params.gfx_preset == eGfxPreset::Medium) {
        renderer_->settings.gi_quality = Eng::eGIQuality::Medium;
        renderer_->settings.reflections_quality = Eng::eReflectionsQuality::Raytraced_Normal;
        renderer_->settings.shadows_quality = Eng::eShadowsQuality::High;
        renderer_->settings.sky_quality = Eng::eSkyQuality::Medium;
        renderer_->settings.vol_quality = Eng::eVolQuality::High;
    } else if (viewer_->app_params.gfx_preset == eGfxPreset::High) {
        renderer_->settings.gi_quality = Eng::eGIQuality::High;
        renderer_->settings.reflections_quality = Eng::eReflectionsQuality::Raytraced_Normal;
        renderer_->settings.shadows_quality = Eng::eShadowsQuality::High;
        renderer_->settings.sky_quality = Eng::eSkyQuality::High;
        renderer_->settings.transparency_quality = Eng::eTransparencyQuality::High;
        renderer_->settings.vol_quality = Eng::eVolQuality::High;
    } else if (viewer_->app_params.gfx_preset == eGfxPreset::Ultra) {
        renderer_->settings.ssao_quality = Eng::eSSAOQuality::Ultra;
        renderer_->settings.gi_quality = Eng::eGIQuality::Ultra;
        renderer_->settings.reflections_quality = Eng::eReflectionsQuality::Raytraced_High;
        renderer_->settings.shadows_quality = Eng::eShadowsQuality::Raytraced;
        renderer_->settings.sky_quality = Eng::eSkyQuality::Ultra;
        renderer_->settings.transparency_quality = Eng::eTransparencyQuality::Ultra;
        renderer_->settings.vol_quality = Eng::eVolQuality::Ultra;
    }

    renderer_->settings.resolution_scale = viewer_->app_params.res_scale;

    if (!viewer_->app_params.fog) {
        renderer_->settings.vol_quality = Eng::eVolQuality::Off;
    }

    sun_dir_ = scene_manager_->scene_data().env.sun_dir;
    phys_sky_sun_replaced_ = false;
    if (std::abs(viewer_->app_params.sun_dir[0]) > 0 || std::abs(viewer_->app_params.sun_dir[1]) > 0 ||
        std::abs(viewer_->app_params.sun_dir[2]) > 0) {
        sun_dir_[0] = viewer_->app_params.sun_dir[0];
        sun_dir_[1] = viewer_->app_params.sun_dir[1];
        sun_dir_[2] = viewer_->app_params.sun_dir[2];
    }

    scene_manager_->set_tex_memory_limit(size_t(viewer_->app_params.tex_budget) * 1024 * 1024);

    renderer_->settings.enable_bloom = viewer_->app_params.postprocess;
    renderer_->settings.enable_aberration = viewer_->app_params.postprocess;
    renderer_->settings.enable_purkinje = viewer_->app_params.postprocess;
    renderer_->settings.enable_sharpen = viewer_->app_params.postprocess;
    renderer_->settings.enable_dof = true;  // DOF is independent of postprocess; the camera fstop gates the effect

    // Late command-line overrides (same console commands the viewer accepts), e.g. "r_sky 3"
    for (const std::string &cmd : viewer_->app_params.commands) {
        if (!cmdline_ui_->ExecuteCommand(cmd)) {
            log_->Warning("Failed to execute startup command: %s", cmd.c_str());
        }
    }

    main_view_lists_[0].render_settings = main_view_lists_[1].render_settings = renderer_->settings;
}

void BaseState::SaveScene(Sys::JsObjectP &js_scene) { scene_manager_->SaveScene(js_scene); }

void BaseState::Exit() {
    using namespace BaseStateInternal;

    if (USE_TWO_THREADS) {
        if (background_thread_.joinable()) {
            shutdown_ = notified_ = true;
            thr_notify_.notify_all();
            background_thread_.join();
        }
    }

    ren_ctx_->ReleaseImage(capture_result_);
    ren_ctx_->ReleaseImage(pt_result_);

    shader_loader_->WritePipelineCache("assets_pc/");
}

void BaseState::UpdateAnim(const uint64_t dt_us) {
    OPTICK_EVENT("BaseState::UpdateAnim");
    cmdline_ui_->cursor_blink_us += dt_us;
    if (cmdline_ui_->cursor_blink_us > 1000000) {
        cmdline_ui_->cursor_blink_us = 0;
    }

    if (!viewer_->app_params.freeze_sky && !viewer_->app_params.pt) {
        // TODO: Use global wind direction
        Eng::SceneData &scene_data = scene_manager_->scene_data();
        scene_data.env.atmosphere.clouds_offset_x += float(dt_us * 0.000015);
        scene_data.env.atmosphere.clouds_offset_z += float(dt_us * 0.000015);
        scene_data.env.atmosphere.clouds_flutter_x += float(dt_us * 0.00000001);
        scene_data.env.atmosphere.clouds_flutter_z += float(dt_us * 0.00000001);
        ++scene_data.env.generation;

        float _unused;
        scene_data.env.atmosphere.clouds_offset_x =
            std::modf(scene_data.env.atmosphere.clouds_offset_x * Eng::SKY_CLOUDS_OFFSET_SCALE, &_unused) /
            Eng::SKY_CLOUDS_OFFSET_SCALE;
        scene_data.env.atmosphere.clouds_offset_z =
            std::modf(scene_data.env.atmosphere.clouds_offset_z * Eng::SKY_CLOUDS_OFFSET_SCALE, &_unused) /
            Eng::SKY_CLOUDS_OFFSET_SCALE;
        scene_data.env.atmosphere.clouds_flutter_x = std::modf(scene_data.env.atmosphere.clouds_flutter_x, &_unused);
        scene_data.env.atmosphere.clouds_flutter_z = std::modf(scene_data.env.atmosphere.clouds_flutter_z, &_unused);
    }
}

void BaseState::Draw() {
    using namespace BaseStateInternal;

    OPTICK_GPU_EVENT("Draw");

    cmdline_ui_->Serve();

    if (streaming_finished_) {
        if (viewer_->app_params.pt && !use_pt_) {
            InitRenderer_PT();
            InitScene_PT();
            use_pt_ = true;
            invalidate_view_ = true;
            viewer_->app_params.pt = false;
        }
        if ((!viewer_->app_params.ref_name.empty() || DumpRequested()) && capture_state_ == eCaptureState::None) {
            if (USE_TWO_THREADS) {
                std::unique_lock<std::mutex> lock(mtx_);
                while (notified_) {
                    thr_done_.wait(lock);
                }
            }
            main_view_lists_[0].Clear();
            main_view_lists_[1].Clear();
            renderer_->reset_accumulation();
            scene_manager_->ClearGICache(ren_ctx_->current_cmd_buf());
            capture_state_ = eCaptureState::UpdateGICache;
            renderer_->settings.gi_quality = Eng::eGIQuality::Medium;
            renderer_->settings.gi_cache_update_mode = Eng::eGICacheUpdateMode::Full;
            main_view_lists_[0].render_settings = main_view_lists_[1].render_settings = renderer_->settings;
            log_->Info("Starting capture!");

            notified_ = true;
            thr_notify_.notify_one();
        }
    }

    Ren::ImageHandle render_target;
    if (capture_state_ != eCaptureState::None) {
        if (use_pt_) {
            const int iteration = ray_reg_ctx_.empty() ? 0 : ray_reg_ctx_[0][0].iteration;
            if (DumpRequested()) {
                if (!DumpDatasetLevels(iteration)) {
                    viewer_->exit_status = -1;
                    viewer_->Quit();
                    return;
                }
                if (dump_level_ >= int(viewer_->app_params.dump_spp.size())) {
                    if (dump_frame_ < DumpFrameCount()) {
                        // Next camera-path frame: re-pose synchronously so the Clear_PT() in the
                        // view sync below restarts accumulation before the next dump check
                        PoseCamFrame(dump_frame_);
                        dump_level_ = 0;
                    } else {
                        log_->Info("Dataset dump finished (%i frame(s), %i samples)", dump_frame_, iteration);
                        viewer_->Quit();
                        return;
                    }
                }
                render_target = capture_result_;
            } else if (iteration < viewer_->app_params.pt_max_samples) {
                render_target = capture_result_;
                log_->Info("Capturing iteration #%i", iteration);
            } else {
                log_->Info("Capture finished! (%i samples)", iteration);
                viewer_->exit_status = WriteAndValidateCaptureResult(-1);
                viewer_->Quit();
                return;
            }
        } else {
            render_target = capture_result_;
            if (capture_state_ == eCaptureState::UpdateGICache) {
                log_->Info("UpdateGICache iteration #%i", renderer_->accumulated_frames());
                if (renderer_->accumulated_frames() >= 96) {
                    capture_state_ = eCaptureState::Warmup;
                    if (USE_TWO_THREADS) {
                        std::unique_lock<std::mutex> lock(mtx_);
                        while (notified_) {
                            thr_done_.wait(lock);
                        }
                    }
                    main_view_lists_[0].Clear();
                    main_view_lists_[1].Clear();
                    random_->Reset(0);
                    renderer_->settings = orig_settings_;
                    renderer_->settings.enable_motion_blur = false;
                    if (cam_frames_.empty()) {
                        renderer_->settings.taa_mode = Eng::eTAAMode::Static;
                        renderer_->settings.enable_shadow_jitter = true;
                    }
                    main_view_lists_[0].render_settings = main_view_lists_[1].render_settings = renderer_->settings;
                    renderer_->reset_accumulation();

                    notified_ = true;
                    thr_notify_.notify_one();
                }
            } else if (capture_state_ == eCaptureState::Warmup) {
                log_->Info("Warmup iteration #%i", renderer_->accumulated_frames());
                if (renderer_->accumulated_frames() >= 64) {
                    capture_state_ = eCaptureState::Started;
                    if (RealtimeDumpRequested()) {
                        renderer_->frame_capture().Enable((1 << int(Eng::FrameCapture::PLANE_COUNT)) - 1);
                        if (viewer_->app_params.exposure) {
                            renderer_->set_pre_exposure(std::exp2(viewer_->app_params.exposure.value()));
                        }
                        renderer_->invalidate_framegraph();
                    }
                    if (USE_TWO_THREADS) {
                        std::unique_lock<std::mutex> lock(mtx_);
                        while (notified_) {
                            thr_done_.wait(lock);
                        }
                    }
                    cam_frame_ = 0;
                    main_view_lists_[0].Clear();
                    main_view_lists_[1].Clear();
                    random_->Reset(0);
                    renderer_->reset_accumulation();

                    notified_ = true;
                    thr_notify_.notify_one();
                }
            } else if (capture_state_ == eCaptureState::Started) {
                if (!cam_frames_.empty() && cam_frame_ - 1 < int(cam_frames_.size())) {
                    log_->Info("Capturing dyn iteration #%i", cam_frame_);
                    if (cam_frame_ >= 1 && !RealtimeDumpRequested()) {
                        const int status = WriteAndValidateCaptureResult(cam_frame_ - 1);
                        if (status != 0) {
                            viewer_->exit_status = status;
                        }
                    }
                    ++cam_frame_;
                } else if (cam_frames_.empty() && renderer_->accumulated_frames() < RealtimeTakeFrames()) {
                    log_->Info("Capturing iteration #%i", renderer_->accumulated_frames());
                } else if (RealtimeDumpRequested() && rt_dump_written_ < RealtimeTakeFrames() &&
                           renderer_->accumulated_frames() < RealtimeTakeFrames() + 4) {
                    // The captured copies lag one rendered frame behind, so the take has to keep
                    // rendering until its last frame has been written out
                    log_->Info("Waiting for the last captured frame (%i/%i)", rt_dump_written_, RealtimeTakeFrames());
                } else {
                    cam_frame_ = -1;
                    log_->Info("Capture finished! (%i frames)", renderer_->accumulated_frames());
                    if (RealtimeDumpRequested()) {
                        log_->Info("Dataset rt dump finished (%i frame(s), tag %s)", rt_dump_written_,
                                   DumpTag(viewer_->app_params).c_str());
                    } else if (cam_frames_.empty()) {
                        viewer_->exit_status = WriteAndValidateCaptureResult(-1);
                    } else {
                        std::string provided_str;
                        for (const double val : viewer_->app_params.psnr) {
                            char temp[32];
                            snprintf(temp, sizeof(temp), "%.2f", val);

                            provided_str += temp;
                            provided_str += " ";
                        }
                        std::string captured_str, rounded_str, marked_str;
                        for (int i = 0; i < int(captured_psnr_.size()); ++i) {
                            const double val = captured_psnr_[i];
                            const double max_val =
                                std::min(std::floor(20 * val - 0.1) / 20.0, viewer_->app_params.psnr[i]);

                            char temp[32];
                            snprintf(temp, sizeof(temp), "%.2f", val);

                            captured_str += temp;
                            captured_str += " ";

                            snprintf(temp, sizeof(temp), "%.2f", max_val);

                            rounded_str += temp;
                            rounded_str += " ";

                            if (val < viewer_->app_params.psnr[i]) {
                                marked_str += "^^^^^";
                            } else {
                                marked_str += "     ";
                            }
                            marked_str += " ";
                        }
                        log_->Info("Final PSNRs(%s):", viewer_->app_params.scene_name.c_str());
                        log_->Info("%s", provided_str.c_str());
                        log_->Info("%s", marked_str.c_str());
                        log_->Info("%s", captured_str.c_str());
                        log_->Info("%s", rounded_str.c_str());
                    }
                    viewer_->Quit();
                    return;
                }
            }
        }
    }

    {
        int back_list;
        if (USE_TWO_THREADS) {
            std::unique_lock<std::mutex> lock(mtx_);
            while (notified_) {
                thr_done_.wait(lock);
            }

            streaming_finished_ = scene_manager_->Serve(16);
            renderer_->InitBackendInfo();

            if (use_pt_) {
                const Ren::Camera &cam = scene_manager_->main_cam();
                SetupView_PT(cam.world_position(), -cam.view_dir(), cam.up(), cam.angle());
                if (invalidate_view_) {
                    Clear_PT();
                    invalidate_view_ = false;
                }

                back_list = -1;
            } else {
                back_list = front_list_;
                front_list_ = (front_list_ + 1) % 2;

                if (invalidate_view_) {
                    // Restart accumulation on view invalidation in every TAA mode, but keep frame_index
                    // advancing: it rotates the probe volumes and all sampling streams.
                    renderer_->invalidate_accumulation();
                    invalidate_view_ = false;
                }
            }

            ren_ctx_->in_flight_frontend_frame[ren_ctx_->backend_frame()] = ren_ctx_->next_frontend_frame;
            ren_ctx_->next_frontend_frame = (ren_ctx_->next_frontend_frame + 1) % (Ren::MaxFramesInFlight + 1);
            for (int i = 0; i < Ren::MaxFramesInFlight; ++i) {
                assert(ren_ctx_->in_flight_frontend_frame[ren_ctx_->backend_frame()] != ren_ctx_->next_frontend_frame);
            }

            scene_manager_->scene_data().env.sun_dir = sun_dir_;
            if (!use_pt_ && Distance(prev_sun_dir_, sun_dir_) > FLT_EPSILON) {
                renderer_->invalidate_accumulation();
                if (std::signbit(sun_dir_[1]) != std::signbit(prev_sun_dir_[1])) {
                    log_->Info("Clearing GI cache...");
                    scene_manager_->ClearGICache(ren_ctx_->current_cmd_buf());
                }
                // Force full update
                scene_manager_->scene_data().env.generation = 0xfffffffe;
                prev_sun_dir_ = scene_manager_->scene_data().env.sun_dir;
            }

            notified_ = true;
            thr_notify_.notify_one();
        } else {
            streaming_finished_ = scene_manager_->Serve(16);
            renderer_->InitBackendInfo();

            scene_manager_->scene_data().env.sun_dir = sun_dir_;
            // scene_manager_->SetupView(view_origin_, (view_origin_ + view_dir_),
            // Ren::Vec3f{ 0, 1, 0 }, view_fov_);
            // Target frontend to current frame
            ren_ctx_->in_flight_frontend_frame[ren_ctx_->backend_frame()] = ren_ctx_->next_frontend_frame =
                ren_ctx_->backend_frame();
            // Gather drawables for list 0
            UpdateFrame(0);
            back_list = 0;
        }

        if (back_list != -1) {
            // Render current frame (from back list)
            /*if (main_view_lists_[back_list].frame_index != 0)*/ {
                renderer_->ExecuteDrawList(main_view_lists_[back_list], scene_manager_->persistent_data(),
                                           render_target, true);
            }
            if (RealtimeDumpRequested() && !DumpRealtimeFrames()) {
                viewer_->exit_status = -1;
                viewer_->Quit();
                return;
            }
        } else {
            Draw_PT(render_target);
        }
    }

    ui_renderer_->Draw(ren_ctx_->w(), ren_ctx_->h());
}

void BaseState::DrawUI(Gui::Renderer *r, Gui::BaseElement *root) {
    using namespace BaseStateInternal;

    OPTICK_EVENT();

    // const float font_height = font_->height(root);

    if (!use_pt_ && !use_lm_) {
        const int back_list = (front_list_ + 1) % 2;

        const bool debug_items = renderer_->settings.debug_lights || renderer_->settings.debug_decals;
        const Eng::frontend_info_t front_info = main_view_lists_[back_list].frontend_info;
        const Eng::backend_info_t &back_info = renderer_->backend_info();

        /*const uint64_t
            front_dur = front_info.end_timepoint_us - front_info.start_timepoint_us,
            back_dur = back_info.cpu_end_timepoint_us - back_info.cpu_start_timepoint_us;

        LOGI("Frontend: %04lld\tBackend(cpu): %04lld", (long long)front_dur, (long
        long)back_dur);*/

        Eng::items_info_t items_info;
        items_info.lights_count = uint32_t(main_view_lists_[back_list].lights.size());
        items_info.decals_count = uint32_t(main_view_lists_[back_list].decals.size());
        items_info.probes_count = uint32_t(main_view_lists_[back_list].probes.size());
        items_info.items_total = main_view_lists_[back_list].items.count;

        debug_ui_->UpdateInfo(front_info, back_info, items_info, debug_items);
    }

    ui_root_->Draw(r);
}

void BaseState::UpdateFixed(const uint64_t dt_us) {
    physics_manager_->Update(scene_manager_->scene_data(), float(dt_us * 0.000001));

    { // invalidate objects updated by physics manager
        Ren::Span<const uint32_t> updated_objects = physics_manager_->updated_objects();
        scene_manager_->InvalidateObjects(updated_objects, Eng::CompPhysicsBit);
    }
}

bool BaseState::HandleInput(const Eng::input_event_t &evt, const Gui::KeyState &keys_state) {
    using namespace Ren;
    using namespace BaseStateInternal;

    actions_.OnEvent(evt);
    actions_.Update();

    if (evt.type == Eng::eInputEvent::KeyDown || evt.type == Eng::eInputEvent::KeyUp) {
        if (uint32_t(evt.code) == uint32_t(Eng::eKey::Grave)) {
            suppress_grave_text_ = evt.type == Eng::eInputEvent::KeyDown;
        }
    }
    if (suppress_grave_text_ && evt.type == Eng::eInputEvent::TextInput) {
        actions_.EndFrame();
        return true;
    }

    const bool handled = ui_root_->HandleInput(evt, keys_state);
    if (handled) {
        actions_.EndFrame();
        return true;
    }

    if (actions_.JustPressed(Eng::eActionId::ToggleCmdline)) {
        cmdline_ui_->enabled = !cmdline_ui_->enabled;
    } else if (actions_.JustPressed(Eng::eActionId::Quit)) {
        viewer_->Quit();
    }

    actions_.EndFrame();
    return false;
}

void BaseState::BackgroundProc() {
    __itt_thread_set_name("Renderer Frontend Thread");
    OPTICK_FRAME("Renderer Frontend Thread");

    std::unique_lock<std::mutex> lock(mtx_);
    while (!shutdown_) {
        while (!notified_) {
            thr_notify_.wait(lock);
        }

        // Gather drawables for list 1
        if (!shutdown_) {
            UpdateFrame(front_list_);
        }

        notified_ = false;
        thr_done_.notify_one();
    }
}

void BaseState::UpdateFrame(const int list_index) {
    { // Update loop using fixed timestep
        OPTICK_EVENT("Update Loop");
        Eng::InputManager *input_manager = viewer_->input_manager();

        Eng::FrameInfo &fr = fr_info_;

        fr.cur_time_us = Sys::GetTimeUs();
        if (fr.cur_time_us < fr.prev_time_us) {
            fr.prev_time_us = 0;
        }
        fr.delta_time_us = fr.cur_time_us - fr.prev_time_us;
        if (fr.delta_time_us > 200000) {
            fr.delta_time_us = 200000;
        }
        fr.prev_time_us = fr.cur_time_us;
        fr.time_acc_us += fr.delta_time_us;

        uint64_t poll_time_point = fr.cur_time_us - fr.time_acc_us;

        while (fr.time_acc_us >= Eng::UPDATE_DELTA) {
            Eng::input_event_t evt;
            while (input_manager->PollEvent(poll_time_point, evt)) {
                this->HandleInput(evt, input_manager->keys());
            }

            this->UpdateFixed(Eng::UPDATE_DELTA);
            fr.time_acc_us -= Eng::UPDATE_DELTA;

            poll_time_point += Eng::UPDATE_DELTA;
        }

        fr.time_fract = double(fr.time_acc_us) / Eng::UPDATE_DELTA;
    }

    this->UpdateAnim(fr_info_.delta_time_us);

    // Update invalidated objects
    scene_manager_->UpdateObjects();

    if (!use_pt_ && !use_lm_) {
        OPTICK_EVENT("Prepare Frame");

        if (update_all_probes_) {
            if (probes_to_update_.empty()) {
                const int obj_count = int(scene_manager_->scene_data().objects.size());
                for (int i = 0; i < obj_count; i++) {
                    const Eng::SceneObject *obj = scene_manager_->GetObject(i);
                    if (obj->comp_mask & Eng::CompProbeBit) {
                        probes_to_update_.push_back(i);
                    }
                }
            }
            update_all_probes_ = false;
        }

        if (!probes_to_update_.empty() && !probe_to_render_ && !probe_to_update_sh_) {
            log_->Info("Updating probe");
            Eng::SceneObject *probe_obj = scene_manager_->GetObject(probes_to_update_.back());
            auto *probe = (Eng::LightProbe *)scene_manager_->scene_data().comp_store[Eng::CompProbe]->Get(
                probe_obj->components[Eng::CompProbe]);
            auto *probe_tr = (Eng::Transform *)scene_manager_->scene_data().comp_store[Eng::CompTransform]->Get(
                probe_obj->components[Eng::CompTransform]);

            auto pos = Ren::Vec4f{probe->offset, 1.0f};
            pos = probe_tr->world_from_object * pos;
            pos /= pos[3];

            static const Ren::Vec3f axises[] = {Ren::Vec3f{1, 0, 0},  Ren::Vec3f{-1, 0, 0}, Ren::Vec3f{0, 1, 0},
                                                Ren::Vec3f{0, -1, 0}, Ren::Vec3f{0, 0, 1},  Ren::Vec3f{0, 0, -1}};

            static const Ren::Vec3f ups[] = {Ren::Vec3f{0, -1, 0}, Ren::Vec3f{0, -1, 0}, Ren::Vec3f{0, 0, 1},
                                             Ren::Vec3f{0, 0, -1}, Ren::Vec3f{0, -1, 0}, Ren::Vec3f{0, -1, 0}};

            const auto center = Ren::Vec3f{pos[0], pos[1], pos[2]};

            for (int i = 0; i < 6; i++) {
                const Ren::Vec3f target = center + axises[i];
                temp_probe_cam_.SetupView(center, target, ups[i]);
                temp_probe_cam_.UpdatePlanes();

                temp_probe_lists_[i].render_settings.reflections_quality = Eng::eReflectionsQuality::Off;

                renderer_->PrepareDrawList(scene_manager_->scene_data(), temp_probe_cam_, temp_probe_cam_,
                                           temp_probe_lists_[i]);
            }

            probe_to_render_ = probe;
            probes_to_update_.pop_back();
        }

        auto &list = main_view_lists_[list_index];

        list.render_settings = renderer_->settings;

        renderer_->PrepareDrawList(scene_manager_->scene_data(), scene_manager_->main_cam(), scene_manager_->ext_cam(),
                                   list);

        scene_manager_->UpdateTexturePriorities(list.visible_textures, list.desired_textures);
    }

    if (ui_enabled_) {
        DrawUI(ui_renderer_, ui_root_);
    }
}

void BaseState::InitRenderer_PT() {
    if (!ray_renderer_) {
        { // Release GPU resources
            ren_ctx_->WaitIdle();
            scene_manager_->ReleaseEnvMap(true /* immediately */);
            scene_manager_->ReleaseGICache(true /* immediately */);
            scene_manager_->ReleaseLightTree(true /* immediately */);
            scene_manager_->ReleaseMeshBuffers(true /* immediately */);
            scene_manager_->Release_TLAS(true /* immediately */);
            scene_manager_->Release_BLASes(true /* immediately */);
            scene_manager_->ReleaseImages(true /* immediately */);
            scene_manager_->ReleaseMaterialsBuffer(true /* immediately */);
            scene_manager_->ReleaseInstanceBuffer(true /* immediately */);
        }

        Ray::settings_t s;
        s.w = ren_ctx_->w();
        s.h = ren_ctx_->h();
        s.use_spatial_cache = viewer_->app_params.ref_name.empty() && !DumpRequested();
        if (!viewer_->app_params.device_name.empty()) {
            s.preferred_device = viewer_->app_params.device_name.c_str();
        }
        s.use_hwrt = !viewer_->app_params.nohwrt;
        s.validation_level = viewer_->app_params.validation_level;
#if defined(REN_VK_BACKEND)
        const Ren::ApiContext &api = ren_ctx_->api();
        s.vk_device.instance = api.instance;
        s.vk_device.physical_device = api.physical_device;
        s.vk_device.device = api.device;
        s.vk_device.pipeline_cache = api.pipeline_cache;
        s.vk_functions = {
            api.vkGetInstanceProcAddr,
            api.vkGetDeviceProcAddr,
            api.vkGetPhysicalDeviceProperties,
            api.vkGetPhysicalDeviceMemoryProperties,
            (Ray::PFN_vkGetPhysicalDeviceFormatProperties)api.vkGetPhysicalDeviceFormatProperties,
            (Ray::PFN_vkGetPhysicalDeviceImageFormatProperties)api.vkGetPhysicalDeviceImageFormatProperties,
            api.vkGetPhysicalDeviceFeatures,
            api.vkGetPhysicalDeviceQueueFamilyProperties,
            (Ray::PFN_vkEnumerateDeviceExtensionProperties)api.vkEnumerateDeviceExtensionProperties,
            api.vkGetDeviceQueue,
            (Ray::PFN_vkCreateCommandPool)api.vkCreateCommandPool,
            api.vkDestroyCommandPool,
            (Ray::PFN_vkAllocateCommandBuffers)api.vkAllocateCommandBuffers,
            api.vkFreeCommandBuffers,
            (Ray::PFN_vkCreateFence)api.vkCreateFence,
            (Ray::PFN_vkResetFences)api.vkResetFences,
            api.vkDestroyFence,
            (Ray::PFN_vkGetFenceStatus)api.vkGetFenceStatus,
            (Ray::PFN_vkWaitForFences)api.vkWaitForFences,
            (Ray::PFN_vkCreateSemaphore)api.vkCreateSemaphore,
            api.vkDestroySemaphore,
            (Ray::PFN_vkCreateQueryPool)api.vkCreateQueryPool,
            api.vkDestroyQueryPool,
            (Ray::PFN_vkGetQueryPoolResults)api.vkGetQueryPoolResults,
            (Ray::PFN_vkCreateShaderModule)api.vkCreateShaderModule,
            api.vkDestroyShaderModule,
            (Ray::PFN_vkCreateDescriptorSetLayout)api.vkCreateDescriptorSetLayout,
            api.vkDestroyDescriptorSetLayout,
            (Ray::PFN_vkCreatePipelineLayout)api.vkCreatePipelineLayout,
            api.vkDestroyPipelineLayout,
            (Ray::PFN_vkCreateGraphicsPipelines)api.vkCreateGraphicsPipelines,
            (Ray::PFN_vkCreateComputePipelines)api.vkCreateComputePipelines,
            api.vkDestroyPipeline,
            (Ray::PFN_vkAllocateMemory)api.vkAllocateMemory,
            api.vkFreeMemory,
            (Ray::PFN_vkCreateBuffer)api.vkCreateBuffer,
            api.vkDestroyBuffer,
            (Ray::PFN_vkBindBufferMemory)api.vkBindBufferMemory,
            api.vkGetBufferMemoryRequirements,
            (Ray::PFN_vkCreateBufferView)api.vkCreateBufferView,
            api.vkDestroyBufferView,
            (Ray::PFN_vkMapMemory)api.vkMapMemory,
            api.vkUnmapMemory,
            (Ray::PFN_vkBeginCommandBuffer)api.vkBeginCommandBuffer,
            (Ray::PFN_vkEndCommandBuffer)api.vkEndCommandBuffer,
            (Ray::PFN_vkResetCommandBuffer)api.vkResetCommandBuffer,
            (Ray::PFN_vkQueueSubmit)api.vkQueueSubmit,
            (Ray::PFN_vkQueueWaitIdle)api.vkQueueWaitIdle,
            (Ray::PFN_vkCreateImage)api.vkCreateImage,
            api.vkDestroyImage,
            api.vkGetImageMemoryRequirements,
            (Ray::PFN_vkBindImageMemory)api.vkBindImageMemory,
            (Ray::PFN_vkCreateImageView)api.vkCreateImageView,
            api.vkDestroyImageView,
            (Ray::PFN_vkCreateSampler)api.vkCreateSampler,
            api.vkDestroySampler,
            (Ray::PFN_vkCreateDescriptorPool)api.vkCreateDescriptorPool,
            api.vkDestroyDescriptorPool,
            (Ray::PFN_vkResetDescriptorPool)api.vkResetDescriptorPool,
            (Ray::PFN_vkAllocateDescriptorSets)api.vkAllocateDescriptorSets,
            (Ray::PFN_vkFreeDescriptorSets)api.vkFreeDescriptorSets,
            api.vkUpdateDescriptorSets,
            api.vkCmdPipelineBarrier,
            (Ray::PFN_vkCmdBindPipeline)api.vkCmdBindPipeline,
            (Ray::PFN_vkCmdBindDescriptorSets)api.vkCmdBindDescriptorSets,
            api.vkCmdBindVertexBuffers,
            (Ray::PFN_vkCmdBindIndexBuffer)api.vkCmdBindIndexBuffer,
            (Ray::PFN_vkCmdCopyBufferToImage)api.vkCmdCopyBufferToImage,
            (Ray::PFN_vkCmdCopyImageToBuffer)api.vkCmdCopyImageToBuffer,
            api.vkCmdCopyBuffer,
            api.vkCmdFillBuffer,
            api.vkCmdUpdateBuffer,
            api.vkCmdPushConstants,
            (Ray::PFN_vkCmdBlitImage)api.vkCmdBlitImage,
            (Ray::PFN_vkCmdClearColorImage)api.vkCmdClearColorImage,
            (Ray::PFN_vkCmdCopyImage)api.vkCmdCopyImage,
            api.vkCmdDispatch,
            api.vkCmdDispatchIndirect,
            api.vkCmdResetQueryPool,
            (Ray::PFN_vkCmdWriteTimestamp)api.vkCmdWriteTimestamp};
#endif
        using namespace std::placeholders;
        auto parallel_for =
            std::bind(&Sys::ThreadPool::ParallelFor<Ray::ParallelForFunction>, viewer_->threads(), _1, _2, _3);

        // --pt-cpu: restrict backend selection to CPU implementations
        const Ray::Bitmask<Ray::eRendererType> cpu_types =
            Ray::Bitmask<Ray::eRendererType>{Ray::eRendererType::Reference} | Ray::eRendererType::SIMD_SSE41 |
            Ray::eRendererType::SIMD_AVX | Ray::eRendererType::SIMD_AVX2 | Ray::eRendererType::SIMD_NEON;
        ray_renderer_ = std::unique_ptr<Ray::RendererBase>(
            Ray::CreateRenderer(s, viewer_->ray_log(), parallel_for,
                                viewer_->app_params.pt_cpu ? cpu_types : Ray::DefaultEnabledRenderTypes));
        unet_props_ = ray_renderer_->InitUNetFilter(true /* alias_memory */, parallel_for);
    }
}

void BaseState::InitEnvironment_PT() {
    Eng::SceneData &scene_data = scene_manager_->scene_data();

    Ray::environment_desc_t env_desc;
    env_desc.env_col[0] = scene_data.env.env_col[0];
    env_desc.env_col[1] = scene_data.env.env_col[1];
    env_desc.env_col[2] = scene_data.env.env_col[2];
    env_desc.back_col[0] = scene_data.env.back_col[0];
    env_desc.back_col[1] = scene_data.env.back_col[1];
    env_desc.back_col[2] = scene_data.env.back_col[2];

    memcpy(&env_desc.atmosphere, &scene_data.env.atmosphere, sizeof(Ray::atmosphere_params_t));
    static_assert(sizeof(Ray::atmosphere_params_t) == sizeof(Eng::atmosphere_params_t));

    if (scene_data.env.sun_angle < 0.75f) {
        env_desc.envmap_resolution *= 2;
    }
    if (scene_data.env.sun_angle < 0.375f) {
        env_desc.envmap_resolution *= 2;
    }
    if (scene_data.env.sun_angle < 0.1875f) {
        env_desc.envmap_resolution *= 2;
    }

    const auto load_env_texture = [&](std::string_view map_name) -> Ray::TextureHandle {
        if (map_name == "physical_sky") {
            return Ray::PhysicalSkyTexture;
        }

        std::string map_path = "assets_pc/textures/";
        map_path += Eng::SceneManager::EnvMapFileName(map_name, "hdr");

        int width = 0, height = 0;
        std::vector<uint8_t> image_rgbe;
        try {
            image_rgbe = Eng::LoadHDR(map_path, width, height);
        } catch (const std::exception &ex) {
            log_->Error("Failed to load env map for path tracer: %s", ex.what());
        }

        if (image_rgbe.empty()) {
            return Ray::InvalidTextureHandle;
        }

        Ray::tex_desc_t tex_desc;
        tex_desc.w = width;
        tex_desc.h = height;
        tex_desc.data = image_rgbe;
        tex_desc.format = Ray::eTextureFormat::RGBA8888;
        tex_desc.is_srgb = false;
        tex_desc.force_no_compression = true;
        return ray_scene_->AddTexture(tex_desc);
    };

    if (!scene_data.env.env_map_name.empty()) {
        env_desc.env_map = load_env_texture(scene_data.env.env_map_name.c_str());
    }

    // Camera-view background map: falls back to the env map when not specified
    if (!scene_data.env.back_map_name.empty() && scene_data.env.back_map_name != "physical_sky") {
        env_desc.back_map = load_env_texture(scene_data.env.back_map_name.c_str());
    }
    if (env_desc.back_map == Ray::InvalidTextureHandle) {
        env_desc.back_map = env_desc.env_map;
    }

    env_desc.env_map_rotation = scene_data.env.env_map_rot;
    env_desc.back_map_rotation = scene_data.env.back_map_rot;

    ray_scene_->SetEnvironment(env_desc);
}

void BaseState::UpdateEnv_PT() {
    using namespace std::placeholders;
    auto parallel_for = std::bind(&Sys::ThreadPool::ParallelFor<Ray::ParallelForFunction>, threads_, _1, _2, _3);

    Eng::SceneData &scene_data = scene_manager_->scene_data();
    if (pt_sun_light_ != Ray::InvalidLightHandle) {
        ray_scene_->RemoveLight(pt_sun_light_);
        pt_sun_light_ = Ray::InvalidLightHandle;
    }
    if (Length2(scene_data.env.sun_col) > 0) {
        // Re-add sun light with the current parameters
        Ray::directional_light_desc_t sun_desc;
        memcpy(sun_desc.color, ValuePtr(scene_data.env.sun_col), 3 * sizeof(float));
        memcpy(sun_desc.direction, ValuePtr(scene_data.env.sun_dir), 3 * sizeof(float));
        sun_desc.angle = scene_data.env.sun_angle;
        pt_sun_light_ = ray_scene_->AddLight(sun_desc);
        prev_sun_dir_ = scene_data.env.sun_dir;
    }

    InitEnvironment_PT();
    // Rebuilds physical sky env map and env light tree
    ray_scene_->Finalize(parallel_for);

#if defined(REN_VK_BACKEND)
    if (ray_renderer_->type() == Ray::eRendererType::Vulkan) {
        ray_renderer_->set_command_buffer(
            Ray::GpuCommandBuffer{ren_ctx_->current_cmd_buf(), ren_ctx_->backend_frame()});
    }
#endif
    ray_renderer_->ResetSpatialCache(*ray_scene_, parallel_for);

    Clear_PT();
    invalidate_view_ = true;
}

void BaseState::InitScene_PT() {
    Eng::SceneData &scene_data = scene_manager_->scene_data();
    const Eng::render_settings_t &settings = renderer_->settings;

    const Ren::StoragesRef &storages = ren_ctx_->storages();

    const auto *transforms = (Eng::Transform *)scene_data.comp_store[Eng::CompTransform]->SequentialData();
    auto *drawables = (Eng::Drawable *)scene_data.comp_store[Eng::CompDrawable]->SequentialData();
    auto *acc_structs = (Eng::AccStructure *)scene_data.comp_store[Eng::CompAccStructure]->SequentialData();
    const auto *lights_src = (Eng::LightSource *)scene_data.comp_store[Eng::CompLightSource]->SequentialData();

    ray_scene_ = std::unique_ptr<Ray::SceneBase>(ray_renderer_->CreateScene());
    InitEnvironment_PT();
    { // Add main camera
        Ray::camera_desc_t cam_desc;
        cam_desc.type = Ray::eCamType::Persp;
        cam_desc.view_transform = Ray::eViewTransform::Standard;
        cam_desc.filter = Ray::ePixelFilter::Box;
        if (settings.pixel_filter == Eng::ePixelFilter::Gaussian) {
            cam_desc.filter = Ray::ePixelFilter::Gaussian;
        } else if (settings.pixel_filter == Eng::ePixelFilter::BlackmanHarris) {
            cam_desc.filter = Ray::ePixelFilter::BlackmanHarris;
        }
        cam_desc.filter_width = settings.pixel_filter_width;
        cam_desc.origin[0] = cam_desc.origin[1] = cam_desc.origin[2] = 0;
        cam_desc.fwd[0] = cam_desc.fwd[1] = 0;
        cam_desc.fwd[2] = -1;
        cam_desc.fov = scene_manager_->main_cam().angle();
        cam_desc.clip_start = scene_manager_->main_cam().near();
        cam_desc.clip_end = scene_manager_->main_cam().far();
        cam_desc.shift[0] = scene_manager_->main_cam().sensor_shift()[0];
        cam_desc.shift[1] = scene_manager_->main_cam().sensor_shift()[1];
        cam_desc.sensor_height = scene_manager_->main_cam().sensor_height;
        cam_desc.focus_distance = scene_manager_->main_cam().focus_distance;
        cam_desc.fstop = BaseStateInternal::ray_fstop_from_eng(scene_manager_->main_cam());
        cam_desc.lens_rotation = scene_manager_->main_cam().lens_rotation;
        cam_desc.lens_ratio = scene_manager_->main_cam().lens_ratio;
        cam_desc.lens_blades = scene_manager_->main_cam().lens_blades;

        cam_desc.max_diff_depth = viewer_->app_params.pt_max_diff_depth;
        cam_desc.max_spec_depth = viewer_->app_params.pt_max_spec_depth;
        cam_desc.max_refr_depth = viewer_->app_params.pt_max_refr_depth;
        cam_desc.max_transp_depth = viewer_->app_params.pt_max_transp_depth;
        cam_desc.max_total_depth = viewer_->app_params.pt_max_total_depth;

        cam_desc.clamp_direct = viewer_->app_params.pt_clamp_direct;
        cam_desc.clamp_indirect = viewer_->app_params.pt_clamp_indirect;

        ray_scene_->AddCamera(cam_desc);
    }
    if (Length2(scene_data.env.sun_col) > 0) {
        // Add sun light
        Ray::directional_light_desc_t sun_desc;
        memcpy(sun_desc.color, ValuePtr(scene_data.env.sun_col), 3 * sizeof(float));
        memcpy(sun_desc.direction, ValuePtr(scene_data.env.sun_dir), 3 * sizeof(float));
        sun_desc.angle = scene_data.env.sun_angle;
        pt_sun_light_ = ray_scene_->AddLight(sun_desc);
        prev_sun_dir_ = scene_data.env.sun_dir;
    }

    // Add default material
    Ray::principled_mat_desc_t default_mat_desc;
    default_mat_desc.base_color.color[0] = default_mat_desc.base_color.color[1] = default_mat_desc.base_color.color[2] =
        0.5f;
    [[maybe_unused]] const Ray::MaterialHandle default_mat = ray_scene_->AddMaterial(default_mat_desc);

    std::map<std::string, Ray::MeshHandle> loaded_meshes;
    std::map<std::string, Ray::MaterialHandle> loaded_materials;
    std::map<std::string, Ray::TextureHandle> loaded_textures;

    auto load_texture = [&](const Ren::ImageHandle handle, const bool is_srgb = false, const bool is_YCoCg = false,
                            const bool use_mips = true) {
        const auto &[img_main, img_cold] = ren_ctx_->storages().images[handle];
        if (img_cold.name == "default_basecolor.dds" || img_cold.name == "default_normalmap.dds" ||
            img_cold.name == "default_roughness.dds" || img_cold.name == "default_metallic.dds" ||
            img_cold.name == "default_opacity.dds") {
            return Ray::InvalidTextureHandle;
        }
        auto tex_it = loaded_textures.find(img_cold.name.c_str());
        if (tex_it == loaded_textures.end()) {
            const Ray::TextureHandle new_tex = LoadTexture_PT(img_cold.name.c_str(), is_srgb, is_YCoCg, use_mips);
            tex_it = loaded_textures.emplace(img_cold.name.c_str(), new_tex).first;
        }
        return tex_it->second;
    };

    for (const Eng::SceneObject &obj : scene_data.objects) {
        const uint32_t drawable_flags = Eng::CompDrawableBit | Eng::CompTransformBit;
        if ((obj.comp_mask & drawable_flags) == drawable_flags) {
            const Eng::Drawable &dr = drawables[obj.components[Eng::CompDrawable]];
            const auto &[mesh_main, mesh_cold] = storages.meshes[dr.mesh];
            assert(mesh_main.type == Ren::eMeshType::Simple);
            Ren::Span<const float> attribs = mesh_cold.attribs;
            assert((attribs.size() % 13) == 0);
            const int vtx_count = int(attribs.size() / 13);
            Ren::Span<const uint32_t> indices = mesh_cold.indices;
            const int ndx_count = int(indices.size());

            Ray::MeshHandle mesh_handle = Ray::InvalidMeshHandle;

            if (dr.material_override.empty()) {
                auto mesh_it = loaded_meshes.find(mesh_cold.name.c_str());
                if (mesh_it != loaded_meshes.end()) {
                    mesh_handle = mesh_it->second;
                }
            }

            if (mesh_handle == Ray::InvalidMeshHandle) {
                Ray::mesh_desc_t mesh_desc;
                mesh_desc.name = mesh_cold.name.c_str();
                mesh_desc.prim_type = Ray::ePrimType::TriangleList;
                mesh_desc.vtx_positions = {{attribs.data(), 13 * vtx_count}, 0, 13};
                mesh_desc.vtx_normals = {{attribs.data(), 13 * vtx_count}, 3, 13};
                mesh_desc.vtx_binormals = {{attribs.data(), 13 * vtx_count}, 6, 13};
                mesh_desc.vtx_uvs = {{attribs.data(), 13 * vtx_count}, 9, 13};
                mesh_desc.vtx_indices = {indices.data(), ndx_count};

                std::vector<Ray::mat_group_desc_t> mat_groups;

                const Ren::Span<const Ren::tri_group_t> groups = mesh_cold.groups;
                for (int j = 0; j < int(groups.size()); ++j) {
                    const Ren::tri_group_t &grp = groups[j];

                    const Ren::MaterialHandle front_mat =
                        (j >= dr.material_override.size()) ? grp.front_mat : dr.material_override[j][0];
                    const auto &[front_main, front_cold] = storages.materials[front_mat];

                    const char *mat_name = front_cold.name.c_str();

                    std::pair<Ray::MaterialHandle, Ray::MaterialHandle> mat_handles;

                    auto mat_it = loaded_materials.find(mat_name);
                    if (mat_it == loaded_materials.end()) {
                        Ray::principled_mat_desc_t mat_desc;
                        memcpy(mat_desc.base_color.color, ValuePtr(front_cold.params[0]), 3 * sizeof(float));
                        mat_desc.base_color.texture = load_texture(front_main.textures[0], true, true);
                        mat_desc.roughness.value = front_cold.params[0][3];
                        mat_desc.roughness.texture = load_texture(front_main.textures[2]);
                        mat_desc.specular.ior_level = {0.0f};
                        mat_desc.emission.importance_sample = true;
                        if (front_cold.params.size() > 1) {
                            mat_desc.sheen.weight = front_cold.params[1][0];
                            const Ren::Vec3f sheen_tint =
                                Mix(Ren::Vec3f(1.0f), Ren::Vec3f(front_cold.params[0]), front_cold.params[1][1]);
                            memcpy(mat_desc.sheen.tint.color, ValuePtr(sheen_tint), 3 * sizeof(float));
                            mat_desc.specular.ior_level.value = front_cold.params[1][2];
                            const Ren::Vec3f specular_tint =
                                Mix(Ren::Vec3f(1.0f), Ren::Vec3f(front_cold.params[0]), front_cold.params[1][3]);
                            memcpy(mat_desc.specular.tint.color, ValuePtr(specular_tint), 3 * sizeof(float));
                        }
                        if (front_cold.params.size() > 2) {
                            mat_desc.metallic.value = front_cold.params[2][0];
                            mat_desc.transmission.weight = front_cold.params[2][1];
                            mat_desc.coat.weight = front_cold.params[2][2];
                            mat_desc.coat.roughness = front_cold.params[2][3];
                        }
                        if (front_cold.params.size() > 3) {
                            mat_desc.alpha.value = 1 - front_cold.params[3][0];
                            if (mat_desc.transmission.weight > 0) {
                                mat_desc.ior = front_cold.params[3][1];
                            } else {
                                memcpy(mat_desc.emission.color.color, &front_cold.params[3][1], 3 * sizeof(float));
                            }
                        }
                        if (front_main.textures.size() > 3) {
                            mat_desc.metallic.texture = load_texture(front_main.textures[3]);
                        }
                        if (front_main.textures.size() > 4) {
                            mat_desc.alpha.texture = load_texture(front_main.textures[4]);
                        }
                        if (front_main.textures.size() > 5) {
                            mat_desc.emission.color.texture = load_texture(front_main.textures[5], true, true);
                        }
                        mat_desc.normal_map.texture = load_texture(front_main.textures[1], false, false, false);

                        const Ray::MaterialHandle new_mat = ray_scene_->AddMaterial(mat_desc);
                        mat_it = loaded_materials.emplace(mat_name, new_mat).first;
                    }
                    mat_handles = {mat_it->second, mat_it->second};

                    const Ren::MaterialHandle back_mat =
                        (j >= dr.material_override.size()) ? grp.back_mat : dr.material_override[j][1];
                    const auto &[back_main, back_cold] = storages.materials[back_mat];

                    if (front_mat != back_mat) {
                        Ray::principled_mat_desc_t mat_desc;
                        memcpy(mat_desc.base_color.color, ValuePtr(back_cold.params[0]), 3 * sizeof(float));
                        mat_desc.base_color.texture = load_texture(back_main.textures[0], true, true);
                        mat_desc.roughness.value = back_cold.params[0][3];
                        mat_desc.roughness.texture = load_texture(back_main.textures[2]);
                        mat_desc.specular.ior_level = {0.0f};
                        mat_desc.emission.importance_sample = true;
                        if (back_cold.params.size() > 1) {
                            mat_desc.sheen.weight = back_cold.params[1][0];
                            const Ren::Vec3f sheen_tint =
                                Mix(Ren::Vec3f(1.0f), Ren::Vec3f(back_cold.params[0]), back_cold.params[1][1]);
                            memcpy(mat_desc.sheen.tint.color, ValuePtr(sheen_tint), 3 * sizeof(float));
                            mat_desc.specular.ior_level.value = back_cold.params[1][2];
                            const Ren::Vec3f specular_tint =
                                Mix(Ren::Vec3f(1.0f), Ren::Vec3f(back_cold.params[0]), back_cold.params[1][3]);
                            memcpy(mat_desc.specular.tint.color, ValuePtr(specular_tint), 3 * sizeof(float));
                        }
                        if (back_cold.params.size() > 2) {
                            mat_desc.metallic.value = back_cold.params[2][0];
                            mat_desc.transmission.weight = back_cold.params[2][1];
                            mat_desc.coat.weight = back_cold.params[2][2];
                            mat_desc.coat.roughness = back_cold.params[2][3];
                        }
                        if (back_cold.params.size() > 3) {
                            mat_desc.alpha.value = 1 - back_cold.params[3][0];
                            if (mat_desc.transmission.weight > 0) {
                                mat_desc.ior = back_cold.params[3][1];
                            } else {
                                memcpy(mat_desc.emission.color.color, &front_cold.params[3][1], 3 * sizeof(float));
                            }
                        }
                        if (back_main.textures.size() > 3) {
                            mat_desc.metallic.texture = load_texture(back_main.textures[3]);
                        }
                        if (back_main.textures.size() > 4) {
                            mat_desc.alpha.texture = load_texture(back_main.textures[4]);
                        }
                        if (back_main.textures.size() > 5) {
                            mat_desc.emission.color.texture = load_texture(back_main.textures[5], true, true);
                        }
                        mat_desc.normal_map.texture = load_texture(back_main.textures[1]);

                        mat_handles.second = ray_scene_->AddMaterial(mat_desc);
                    }

                    mat_groups.emplace_back(mat_handles.first, mat_handles.second,
                                            size_t(grp.byte_offset / sizeof(uint32_t)), size_t(grp.num_indices));
                }
                mesh_desc.groups = mat_groups;

                mesh_handle = ray_scene_->AddMesh(mesh_desc);
                if (dr.material_override.empty()) {
                    loaded_meshes.emplace(mesh_cold.name.c_str(), mesh_handle);
                }
            }

            const Eng::Transform &tr = transforms[obj.components[Eng::CompTransform]];
            Ray::mesh_instance_desc_t mi;
            mi.xform = ValuePtr(tr.world_from_object);
            mi.mesh = mesh_handle;
            mi.camera_visibility = bool(dr.vis_mask & Eng::Drawable::eVisibility::Camera);
            mi.shadow_visibility = bool(dr.vis_mask & Eng::Drawable::eVisibility::Shadow);
            if ((obj.comp_mask & Eng::CompAccStructureBit) != 0) {
                const Eng::AccStructure &acc = acc_structs[obj.components[Eng::CompAccStructure]];
                mi.diffuse_visibility = bool(acc.vis_mask & Eng::AccStructure::eRayType::Diffuse);
                mi.specular_visibility = bool(acc.vis_mask & Eng::AccStructure::eRayType::Specular);
                mi.refraction_visibility = bool(acc.vis_mask & Eng::AccStructure::eRayType::Refraction);
            }
            [[maybe_unused]] const Ray::MeshInstanceHandle new_mi = ray_scene_->AddMeshInstance(mi);
        }

        const uint32_t lightsource_mask = Eng::CompLightSourceBit | Eng::CompTransformBit;
        if ((obj.comp_mask & lightsource_mask) == lightsource_mask) {
            const Eng::Transform &tr = transforms[obj.components[Eng::CompTransform]];
            const Eng::LightSource &ls = lights_src[obj.components[Eng::CompLightSource]];
            if (ls.power > 0) {
                if (ls.type == Eng::eLightType::Sphere) {
                    auto pos = Ren::Vec4f{ls.offset, 1.0f};
                    pos = tr.world_from_object * pos;
                    pos /= pos[3];

                    if (ls.spot_angle < Ren::Pi<float>()) {
                        auto dir = Ren::Vec4f{ls.dir, 0.0f};
                        dir = tr.world_from_object * dir;

                        Ray::spot_light_desc_t spot_light_desc;
                        memcpy(spot_light_desc.color, ValuePtr(0.25f * ls.power * ls.col / ls.area), 3 * sizeof(float));
                        memcpy(spot_light_desc.position, ValuePtr(pos), 3 * sizeof(float));
                        memcpy(spot_light_desc.direction, ValuePtr(dir), 3 * sizeof(float));
                        spot_light_desc.radius = ls.radius;
                        spot_light_desc.spot_size = ls.angle_deg;
                        spot_light_desc.spot_blend = ls.spot_blend;
                        spot_light_desc.diffuse_visibility = (ls.flags & Eng::eLightFlags::AffectDiffuse);
                        spot_light_desc.specular_visibility = (ls.flags & Eng::eLightFlags::AffectSpecular);
                        spot_light_desc.refraction_visibility = (ls.flags & Eng::eLightFlags::AffectRefraction);
                        [[maybe_unused]] const Ray::LightHandle new_light = ray_scene_->AddLight(spot_light_desc);
                    } else {
                        Ray::sphere_light_desc_t sphere_light_desc;
                        memcpy(sphere_light_desc.color, ValuePtr(0.25f * ls.power * ls.col / ls.area),
                               3 * sizeof(float));
                        memcpy(sphere_light_desc.position, ValuePtr(pos), 3 * sizeof(float));
                        sphere_light_desc.radius = ls.radius;
                        sphere_light_desc.diffuse_visibility = (ls.flags & Eng::eLightFlags::AffectDiffuse);
                        sphere_light_desc.specular_visibility = (ls.flags & Eng::eLightFlags::AffectSpecular);
                        sphere_light_desc.refraction_visibility = (ls.flags & Eng::eLightFlags::AffectRefraction);
                        [[maybe_unused]] const Ray::LightHandle new_light = ray_scene_->AddLight(sphere_light_desc);
                    }
                } else if (ls.type == Eng::eLightType::Rect) {
                    Ray::rect_light_desc_t rect_light_desc;
                    if (!(ls.flags & Eng::eLightFlags::SkyPortal)) {
                        memcpy(rect_light_desc.color, ValuePtr(0.25f * ls.power * ls.col / ls.area), 3 * sizeof(float));
                    }
                    rect_light_desc.width = ls.width;
                    rect_light_desc.height = ls.height;
                    rect_light_desc.spread_angle = ls.spread_deg;
                    rect_light_desc.sky_portal = (ls.flags & Eng::eLightFlags::SkyPortal);
                    rect_light_desc.diffuse_visibility = (ls.flags & Eng::eLightFlags::AffectDiffuse);
                    rect_light_desc.specular_visibility = (ls.flags & Eng::eLightFlags::AffectSpecular);
                    rect_light_desc.refraction_visibility = (ls.flags & Eng::eLightFlags::AffectRefraction);
                    [[maybe_unused]] const Ray::LightHandle new_light =
                        ray_scene_->AddLight(rect_light_desc, ValuePtr(tr.world_from_object));
                } else if (ls.type == Eng::eLightType::Disk) {
                    Ray::disk_light_desc_t disk_light_desc;
                    memcpy(disk_light_desc.color, ValuePtr(0.25f * ls.power * ls.col / ls.area), 3 * sizeof(float));
                    disk_light_desc.size_x = ls.width;
                    disk_light_desc.size_y = ls.height;
                    disk_light_desc.spread_angle = ls.spread_deg;
                    disk_light_desc.diffuse_visibility = (ls.flags & Eng::eLightFlags::AffectDiffuse);
                    disk_light_desc.specular_visibility = (ls.flags & Eng::eLightFlags::AffectSpecular);
                    disk_light_desc.refraction_visibility = (ls.flags & Eng::eLightFlags::AffectRefraction);
                    [[maybe_unused]] const Ray::LightHandle new_light =
                        ray_scene_->AddLight(disk_light_desc, ValuePtr(tr.world_from_object));
                } else if (ls.type == Eng::eLightType::Line) {
                    Ray::line_light_desc_t line_light_desc;
                    memcpy(line_light_desc.color, ValuePtr(0.25f * ls.power * ls.col / ls.area), 3 * sizeof(float));
                    line_light_desc.radius = ls.radius;
                    line_light_desc.height = ls.height;
                    line_light_desc.diffuse_visibility = (ls.flags & Eng::eLightFlags::AffectDiffuse);
                    line_light_desc.specular_visibility = (ls.flags & Eng::eLightFlags::AffectSpecular);
                    line_light_desc.refraction_visibility = (ls.flags & Eng::eLightFlags::AffectRefraction);
                    [[maybe_unused]] const Ray::LightHandle new_light =
                        ray_scene_->AddLight(line_light_desc, ValuePtr(tr.world_from_object));
                }
            }
        }
    }
    using namespace std::placeholders;
    ray_scene_->Finalize(std::bind(&Sys::ThreadPool::ParallelFor<Ray::ParallelForFunction>, threads_, _1, _2, _3));
}

Ray::TextureHandle BaseState::LoadTexture_PT(const std::string_view name, const bool is_srgb, const bool is_YCoCg,
                                             const bool use_mips) {
    const std::string tex_path = std::string("assets_pc/textures/") + std::string(name);
    std::ifstream in_file(tex_path, std::ios::binary);

    Ren::DDSHeader header = {};
    in_file.read((char *)&header, sizeof(Ren::DDSHeader));

    Ren::ImgParams temp_params;
    Ren::ParseDDSHeader(header, &temp_params);

    Ray::tex_desc_t tex_desc;
    switch (temp_params.format) {
    case Ren::eFormat::BC1:
        tex_desc.format = Ray::eTextureFormat::BC1;
        break;
    case Ren::eFormat::BC3:
        tex_desc.format = Ray::eTextureFormat::BC3;
        break;
    case Ren::eFormat::BC4:
        tex_desc.format = Ray::eTextureFormat::BC4;
        break;
    case Ren::eFormat::BC5:
        tex_desc.format = Ray::eTextureFormat::BC5;
        break;
    default:
        assert(false);
    }
    tex_desc.w = temp_params.w;
    tex_desc.h = temp_params.h;
    tex_desc.mips_count = use_mips ? temp_params.mip_count : 1;
    tex_desc.name = name.data();
    tex_desc.is_srgb = is_srgb;
    tex_desc.is_YCoCg = is_YCoCg;
    tex_desc.reconstruct_z = true;

    std::vector<uint8_t> data(header.dwPitchOrLinearSize);
    in_file.read((char *)data.data(), header.dwPitchOrLinearSize);
    tex_desc.data = data;

    return ray_scene_->AddTexture(tex_desc);
}

void BaseState::SetupView_PT(const Ren::Vec3f &origin, const Ren::Vec3f &fwd, const Ren::Vec3f &up, const float fov) {
    using namespace std::placeholders;
    auto parallel_for = std::bind(&Sys::ThreadPool::ParallelFor<Ray::ParallelForFunction>, threads_, _1, _2, _3);

    Ray::camera_desc_t cam_desc;
    ray_scene_->GetCamera(Ray::CameraHandle{0}, cam_desc);

    memcpy(&cam_desc.origin[0], ValuePtr(origin), 3 * sizeof(float));
    memcpy(&cam_desc.fwd[0], ValuePtr(fwd), 3 * sizeof(float));
    memcpy(&cam_desc.up[0], ValuePtr(up), 3 * sizeof(float));
    cam_desc.fov = fov;
    cam_desc.sensor_height = scene_manager_->main_cam().sensor_height;
    cam_desc.focus_distance = scene_manager_->main_cam().focus_distance;
    cam_desc.fstop = BaseStateInternal::ray_fstop_from_eng(scene_manager_->main_cam());
    cam_desc.lens_rotation = scene_manager_->main_cam().lens_rotation;
    cam_desc.lens_ratio = scene_manager_->main_cam().lens_ratio;
    cam_desc.lens_blades = scene_manager_->main_cam().lens_blades;

    const float desired_exposure = log2f(renderer_->readback_exposure());
    if (!DumpRequested() && renderer_->readback_exposure() > 0 &&
        std::abs(cam_desc.exposure - desired_exposure) > 4.0f) {
#if defined(REN_VK_BACKEND)
        if (ray_renderer_->type() == Ray::eRendererType::Vulkan) {
            ray_renderer_->set_command_buffer(
                Ray::GpuCommandBuffer{ren_ctx_->current_cmd_buf(), ren_ctx_->backend_frame()});
        }
#endif
        ray_renderer_->ResetSpatialCache(*ray_scene_, parallel_for);
        invalidate_view_ = true;
    }

    const Eng::SceneData &scene_data = scene_manager_->scene_data();
    if (Distance2(prev_sun_dir_, scene_data.env.sun_dir) > 0.001f && pt_sun_light_ != Ray::InvalidLightHandle) {
        ray_scene_->RemoveLight(pt_sun_light_);
        // Re-add sun light
        Ray::directional_light_desc_t sun_desc;
        memcpy(sun_desc.color, ValuePtr(scene_data.env.sun_col), 3 * sizeof(float));
        memcpy(sun_desc.direction, ValuePtr(scene_data.env.sun_dir), 3 * sizeof(float));
        sun_desc.angle = scene_data.env.sun_angle;
        pt_sun_light_ = ray_scene_->AddLight(sun_desc);
        prev_sun_dir_ = scene_data.env.sun_dir;

        ray_scene_->Finalize(parallel_for);
        invalidate_view_ = true;
    }

    if (invalidate_view_) {
        renderer_->set_pre_exposure(renderer_->readback_exposure());
    }
    if (DumpRequested()) {
        // One fixed gain for the whole accumulation: realtime autoexposure would rescale a group's
        // noisy and target frames differently. Keep the scene exposure rather than 1.0 - the
        // renderer bakes 2^exposure into full_buf_ (RendererCPU.h:822), so that is the range the
        // UNet and its fixed transfer constants are used to.
        cam_desc.exposure = viewer_->app_params.exposure.value_or(cam_desc.exposure);
        // Dumped frames must be non-adaptive by construction, not by default: pixels terminating on a
        // variance estimate would make the dumped variance alpha circular and break the noise ~ 1/N
        // statistics of the levels. min_samples = -1 also keeps the simple (non-ADAPTIVE) raygen
        // pipeline variant selected (RendererGPU_kernels.h:80).
        cam_desc.variance_threshold = 0.0f;
        cam_desc.min_samples = -1;
    } else if (invalidate_view_) {
        cam_desc.exposure = desired_exposure;
    }

    ray_scene_->SetCamera(Ray::CameraHandle{0}, cam_desc);
}

void BaseState::Clear_PT() {
    using namespace BaseStateInternal;

    for (auto &ctxs : ray_reg_ctx_) {
        for (auto &ctx : ctxs) {
            ctx.Clear();
        }
    }
#if defined(REN_VK_BACKEND)
    if (ray_renderer_->type() == Ray::eRendererType::Vulkan) {
        ray_renderer_->set_command_buffer(
            Ray::GpuCommandBuffer{ren_ctx_->current_cmd_buf(), ren_ctx_->backend_frame()});
    }
#endif
    ray_renderer_->Clear({});
}

void BaseState::Draw_PT(const Ren::ImageHandle target) {
    using namespace BaseStateInternal;

#if defined(REN_VK_BACKEND)
    if (ray_renderer_->type() == Ray::eRendererType::Vulkan) {
        ray_renderer_->set_command_buffer(
            Ray::GpuCommandBuffer{ren_ctx_->current_cmd_buf(), ren_ctx_->backend_frame()});
    }
#endif
    auto [res_x, res_y] = ray_renderer_->size();

    if (res_x != ren_ctx_->w() || res_y != ren_ctx_->h()) {
        ray_reg_ctx_.clear();
        ray_renderer_->Resize(ren_ctx_->w(), ren_ctx_->h());
        res_x = ren_ctx_->w();
        res_y = ren_ctx_->h();
        ren_ctx_->ReleaseImage(pt_result_);
        pt_result_ = {};
    }

    using namespace std::placeholders;
    auto parallel_for = std::bind(&Sys::ThreadPool::ParallelFor<Ray::ParallelForFunction>, threads_, _1, _2, _3);

    if (ray_reg_ctx_.empty()) {
        if (Ray::RendererSupportsMultithreading(ray_renderer_->type())) {
            const int TileSize = 64;

            for (int y = 0; y < res_y; y += TileSize) {
                ray_reg_ctx_.emplace_back();
                for (int x = 0; x < res_x; x += TileSize) {
                    const auto rect = Ray::rect_t{x, y, std::min(res_x - x, TileSize), std::min(res_y - y, TileSize)};
                    ray_reg_ctx_.back().emplace_back(rect);
                }
            }

            auto render_job = [this](const int i, const int j) {
                ray_renderer_->RenderScene(*ray_scene_, ray_reg_ctx_[i][j]);
            };

            auto denoise_job = [this](const int pass, const int i, const int j) {
                ray_renderer_->DenoiseImage(pass, ray_reg_ctx_[i][j]);
            };

            auto update_cache_job = [this](const int i, const int j) {
                ray_renderer_->UpdateSpatialCache(*ray_scene_, ray_reg_ctx_[i][j]);
            };

            render_tasks_ = std::make_unique<Sys::TaskList>();
            render_and_denoise_tasks_ = std::make_unique<Sys::TaskList>();
            update_cache_tasks_ = std::make_unique<Sys::TaskList>();

            std::vector<Sys::SmallVector<short, 128>> render_task_ids;

            for (int i = 0; i < int(ray_reg_ctx_.size()); ++i) {
                render_task_ids.emplace_back();
                for (int j = 0; j < int(ray_reg_ctx_[i].size()); ++j) {
                    render_tasks_->AddTask(render_job, i, j);
                    update_cache_tasks_->AddTask(update_cache_job, i, j);
                    render_task_ids.back().emplace_back(render_and_denoise_tasks_->AddTask(render_job, i, j));
                }
            }

            std::vector<Sys::SmallVector<short, 128>> denoise_task_ids[16];

            for (int i = 0; i < int(ray_reg_ctx_.size()); ++i) {
                denoise_task_ids[0].emplace_back();
                for (int j = 0; j < int(ray_reg_ctx_[i].size()); ++j) {
                    const short id = render_and_denoise_tasks_->AddTask(denoise_job, 0, i, j);

                    denoise_task_ids[0].back().push_back(id);

                    for (int k = -1; k <= 1; ++k) {
                        if (i + k < 0 || i + k >= int(render_task_ids.size())) {
                            continue;
                        }
                        for (int l = -1; l <= 1; ++l) {
                            if (j + l < 0 || j + l >= int(render_task_ids[i + k].size())) {
                                continue;
                            }
                            render_and_denoise_tasks_->AddDependency(id, render_task_ids[i + k][j + l]);
                        }
                    }
                }
            }

            for (int pass = 1; pass < unet_props_.pass_count; ++pass) {
                for (int y = 0, i = 0; y < res_y; y += TileSize, ++i) {
                    denoise_task_ids[pass].emplace_back();
                    for (int x = 0, j = 0; x < res_x; x += TileSize, ++j) {
                        const short id = render_and_denoise_tasks_->AddTask(denoise_job, pass, i, j);

                        denoise_task_ids[pass].back().push_back(id);

                        // Always assume dependency on previous pass
                        for (int k = -1; k <= 1; ++k) {
                            if (i + k < 0 || i + k >= int(denoise_task_ids[pass - 1].size())) {
                                continue;
                            }
                            for (int l = -1; l <= 1; ++l) {
                                if (j + l < 0 || j + l >= int(denoise_task_ids[pass - 1][i + k].size())) {
                                    continue;
                                }
                                render_and_denoise_tasks_->AddDependency(id, denoise_task_ids[pass - 1][i + k][j + l]);
                            }
                        }

                        // Account for aliasing dependency (wait for all tasks which use this memory region)
                        for (int ndx : unet_props_.alias_dependencies[pass]) {
                            if (ndx == -1) {
                                break;
                            }
                            for (const auto &deps : denoise_task_ids[ndx]) {
                                for (const short dep : deps) {
                                    render_and_denoise_tasks_->AddDependency(id, dep);
                                }
                            }
                        }
                    }
                }
            }

            render_tasks_->Sort();
            update_cache_tasks_->Sort();
            render_and_denoise_tasks_->Sort();
            assert(!render_and_denoise_tasks_->HasCycles());
        } else {
            ray_reg_ctx_.emplace_back();
            ray_reg_ctx_.back().emplace_back(Ray::rect_t{0, 0, res_x, res_y});
        }
    }

    if (Ray::RendererSupportsMultithreading(ray_renderer_->type())) {
        if (viewer_->app_params.ref_name.empty() && !DumpRequested()) {
            // Unfortunatedly has to happen in lockstep with rendering
            threads_->Enqueue(*update_cache_tasks_).wait();
            ray_renderer_->ResolveSpatialCache(*ray_scene_, parallel_for);
        }
        if (viewer_->app_params.pt_denoise && ray_reg_ctx_[0][0].iteration > 1) {
            threads_->Enqueue(*render_and_denoise_tasks_).wait();
        } else {
            threads_->Enqueue(*render_tasks_).wait();
        }
    } else {
        ray_renderer_->UpdateSpatialCache(*ray_scene_, ray_reg_ctx_[0][0]);
        ray_renderer_->ResolveSpatialCache(*ray_scene_);
        ray_renderer_->RenderScene(*ray_scene_, ray_reg_ctx_[0][0]);
        for (int i = 0;
             i < unet_props_.pass_count && ray_reg_ctx_[0][0].iteration > 1 && viewer_->app_params.pt_denoise; ++i) {
            ray_renderer_->DenoiseImage(i, ray_reg_ctx_[0][0]);
        }
    }

#if defined(REN_VK_BACKEND)
    if (ray_renderer_->type() == Ray::eRendererType::Vulkan) {
        const Ray::GpuImage pt_image = ray_renderer_->get_native_raw_pixels();
        if (!pt_result_) {
            Ren::ImageMain img_main = {};
            img_main.img = pt_image.vk_image;
            img_main.views.push_back(pt_image.vk_image_view);
            img_main.resource_state = to_ren_state(pt_image.state);

            Ren::ImgParams params = {};
            params.w = res_x;
            params.h = res_y;
            params.format = Ren::eFormat::RGBA32F;
            params.flags = Ren::eImgFlags::NoOwnership;

            pt_result_ = ren_ctx_->CreateImage(Ren::String{"PT Result"}, params, img_main, {});
            assert(pt_result_);
        }
        const Ren::ImageMain &img_main = ren_ctx_->storages().images[pt_result_].first;
        img_main.resource_state = to_ren_state(pt_image.state);
        renderer_->BlitImageTonemap(pt_result_, res_x, res_y, Ren::eFormat::RGBA32F, scene_manager_->main_cam().gamma,
                                    scene_manager_->main_cam().exposure,
                                    ray_reg_ctx_[0][0].iteration > 1 ? 0.15f : -1.0f, target, false, true);
        ray_renderer_->set_native_raw_pixels_state(to_ray_state(img_main.resource_state));
    } else
#endif
    {
        const Ray::color_data_rgba_t pixels = ray_renderer_->get_raw_pixels_ref();
        renderer_->BlitPixelsTonemap(reinterpret_cast<const uint8_t *>(pixels.ptr), res_x, res_y, pixels.pitch,
                                     Ren::eFormat::RGBA32F, scene_manager_->main_cam().gamma,
                                     scene_manager_->main_cam().exposure,
                                     ray_reg_ctx_[0][0].iteration > 1 ? 0.15f : -1.0f, target, false, true);
    }
}

bool BaseState::DumpRequested() const { return !viewer_->app_params.dump_dir.empty(); }

int BaseState::DumpFrameCount() const {
    if (cam_frames_.empty()) {
        return 1;
    }
    const int count = int(cam_frames_.size());
    return viewer_->app_params.dump_frames > 0 ? std::min(viewer_->app_params.dump_frames, count) : count;
}

void BaseState::PoseCamFrame(const int /*index*/) {
    // cam_frames_ is only populated by DrawTest, which overrides this
}

bool BaseState::DumpDatasetLevels(const int iteration) {
    const AppParams &params = viewer_->app_params;
    if (iteration <= 0 || dump_level_ >= int(params.dump_spp.size())) {
        return true;
    }

    const auto [res_x, res_y] = ray_renderer_->size();

    Ray::camera_desc_t pt_cam;
    ray_scene_->GetCamera(Ray::CameraHandle{0}, pt_cam);

    const Ren::Camera &cam = scene_manager_->main_cam();

    const std::string tag = DumpTag(params);

    while (dump_level_ < int(params.dump_spp.size()) && iteration >= params.dump_spp[dump_level_]) {
        Dataset::frame_desc_t desc;
        desc.dir = params.dump_dir;
        desc.tag = tag;
        desc.scene = params.scene_name;
        desc.levels = params.dump_spp;
        desc.frame = dump_frame_;
        desc.level = dump_level_;
        desc.spp = params.dump_spp[dump_level_];
        desc.accumulated = iteration;
        desc.width = res_x;
        desc.height = res_y;
        // The dumped color already has this gain baked in; the trainer normalizes per group, but the
        // value must stay constant across the levels of a frame for those groups to be comparable
        desc.exposure = pt_cam.exposure;
        desc.spatial_cache = ray_renderer_->is_spatial_caching_enabled();
        desc.fov = cam.angle();
        desc.sensor_height = cam.sensor_height;
        desc.fstop = cam.fstop;
        desc.focus_distance = cam.focus_distance;
        const auto store_pos = [](const Ren::Vec3f &v, float *out) { memcpy(out, ValuePtr(v), 3 * sizeof(float)); };
        store_pos(cam.world_position(), desc.cam_origin);
        store_pos(-cam.view_dir(), desc.cam_fwd);
        store_pos(cam.up(), desc.cam_up);

        std::vector<Dataset::plane_t> planes(3);
        const Ray::color_data_rgba_t hdr_src = ray_renderer_->get_raw_pixels_ref();
        const Ray::color_data_rgba_t var_src = ray_renderer_->get_aux_pixels_ref(Ray::eAUXBuffer::Variance);
        planes[0].feature = "hdr";
        planes[0].src.px = hdr_src.ptr;
        planes[0].src.pitch = hdr_src.pitch;
        planes[1].feature = "alb";
        planes[1].src.px = ray_renderer_->get_aux_pixels_ref(Ray::eAUXBuffer::BaseColor).ptr;
        planes[1].src.pitch = ray_renderer_->get_aux_pixels_ref(Ray::eAUXBuffer::BaseColor).pitch;
        planes[2].feature = "nrm";
        planes[2].src.px = ray_renderer_->get_aux_pixels_ref(Ray::eAUXBuffer::DepthNormals).ptr;
        planes[2].src.pitch = ray_renderer_->get_aux_pixels_ref(Ray::eAUXBuffer::DepthNormals).pitch;
        for (Dataset::plane_t &plane : planes) {
            plane.channels = 3;
            plane.src.w = res_x;
            plane.src.h = res_y;
        }
        // DepthNormals.w already carries the primary hit distance (both the shaders and CoreSIMD)
        planes[2].channels = 4;
        // Fold the split-stream accumulation variance (max over channels, same reduction as the
        // renderer's own adaptive gate) into the color plane's alpha: the dataset then carries a
        // measured noise level per pixel for every dumped level
        std::vector<Ray::color_rgba_t> hdr_with_var;
        if (var_src.ptr) {
            hdr_with_var.resize(size_t(res_x) * size_t(res_y));
            for (int y = 0; y < res_y; ++y) {
                const Ray::color_rgba_t *const hdr_row = hdr_src.ptr + size_t(hdr_src.pitch) * y;
                const Ray::color_rgba_t *const var_row = var_src.ptr + size_t(var_src.pitch) * y;
                Ray::color_rgba_t *const out_row = hdr_with_var.data() + size_t(res_x) * y;
                for (int x = 0; x < res_x; ++x) {
                    out_row[x] = hdr_row[x];
                    out_row[x].v[3] = std::max(std::max(var_row[x].v[0], var_row[x].v[1]), var_row[x].v[2]);
                }
            }
            planes[0].src.px = hdr_with_var.data();
            planes[0].src.pitch = res_x;
            planes[0].channels = 4;
        } else {
            log_->Warning("Renderer provided no variance buffer: hdr plane dumped without alpha");
        }

        std::string error;
        std::vector<Dataset::stats_t> stats;
        if (!Dataset::WriteFrame(error, desc, planes, stats)) {
            log_->Error("Dataset dump failed: %s", error.c_str());
            return false;
        }

        log_->Info("Dataset f%04d %i/%i spp=%i (accum %i) exp=%.2fEV  hdr [%.4f..%.2f] mean %.4f%s  alb mean %.3f  "
                   "nrm mean %.3f  var.a [%.5f..%.5f]  depth.a [%.1f..%.1f]",
                   desc.frame, desc.level + 1, int(params.dump_spp.size()), desc.spp, desc.accumulated, desc.exposure,
                   stats[0].min, stats[0].max, stats[0].mean, stats[0].invalid ? " NON-FINITE" : "", stats[1].mean,
                   stats[2].mean, stats[0].amin, stats[0].amax, stats[2].amin, stats[2].amax);

        ++dump_level_;
        if (dump_level_ == int(params.dump_spp.size())) {
            ++dump_frame_;
        }
    }
    return true;
}

bool BaseState::RealtimeDumpRequested() const { return DumpRequested() && viewer_->app_params.dump_rt; }

/// Frames the realtime take renders, which is also the number of `levels` of the dataset group.
/// Image tests keep the full static TSR accumulation; a dataset take can stop earlier.
int BaseState::RealtimeTakeFrames() const {
    const int full = !cam_frames_.empty() ? int(cam_frames_.size()) : RendererInternal::TaaSampleCountStatic;
    if (!RealtimeDumpRequested() || viewer_->app_params.dump_frames <= 0) {
        return full;
    }
    return std::min(viewer_->app_params.dump_frames, full);
}

/// Writes the realtime captures that landed since the previous call. The framegraph copies lag one
/// rendered frame behind, so the take keeps running until its last frame is on disk.
bool BaseState::DumpRealtimeFrames() {
    const Eng::FrameCapture &capture = renderer_->frame_capture();
    const Eng::FrameCapture::Frame &src = capture.Latest();
    if (!src.valid() || src.engine_frame == rt_dump_land_ || rt_dump_written_ >= RealtimeTakeFrames()) {
        return true;
    }
    rt_dump_land_ = src.engine_frame;

    const AppParams &params = viewer_->app_params;
    const int total = RealtimeTakeFrames();
    const Ren::Camera &cam = scene_manager_->main_cam();

    Dataset::frame_desc_t desc;
    desc.renderer = Dataset::frame_desc_t::renderer_e::Realtime;
    desc.dir = params.dump_dir;
    desc.tag = DumpTag(params);
    desc.scene = params.scene_name;
    desc.levels.resize(total);
    for (int i = 0; i < total; ++i) {
        desc.levels[i] = i + 1;
    }
    desc.frame = rt_dump_written_;
    desc.level = rt_dump_written_;
    // Each dataset frame is one rendered frame; for a still camera it is also the N-frame accumulation
    desc.spp = rt_dump_written_ + 1;
    desc.accumulated = rt_dump_written_ + 1;
    desc.width = src.width;
    desc.height = src.height;
    // MAIN COLOR carries pre_exposure (compress_hdr in gbuffer_shade), like the PT buffer's 2^EV
    desc.exposure = std::log2(renderer_->readback_exposure());
    desc.fov = cam.angle();
    desc.sensor_height = cam.sensor_height;
    desc.fstop = cam.fstop;
    desc.focus_distance = cam.focus_distance;
    const auto store_pos = [](const Ren::Vec3f &v, float *out) { memcpy(out, ValuePtr(v), 3 * sizeof(float)); };
    store_pos(cam.world_position(), desc.cam_origin);
    store_pos(-cam.view_dir(), desc.cam_fwd);
    store_pos(cam.up(), desc.cam_up);

    desc.realtime.render_w = src.width;
    desc.realtime.render_h = src.height;
    desc.realtime.display_w = ren_ctx_->w();
    desc.realtime.display_h = ren_ctx_->h();
    desc.realtime.res_scale = renderer_->settings.resolution_scale;
    desc.realtime.taa_mode = int(renderer_->settings.taa_mode);
    desc.realtime.jitter[0] = src.jitter[0];
    desc.realtime.jitter[1] = src.jitter[1];
    desc.realtime.near_z = cam.near();
    desc.realtime.far_z = cam.far();

    static const char *features[int(Eng::FrameCapture::PLANE_COUNT)] = {"hdr", "alb", "nrm", "dep", "vel"};

    std::vector<Dataset::plane_t> planes;
    for (int p = 0; p < int(Eng::FrameCapture::PLANE_COUNT); ++p) {
        if (!src.plane[p]) {
            continue;
        }
        Dataset::plane_t &plane = planes.emplace_back();
        plane.feature = features[p];
        plane.src.px = reinterpret_cast<const Ray::color_rgba_t *>(src.plane[p]);
        plane.src.w = src.width;
        plane.src.h = src.height;
        plane.src.pitch = src.pitch;
        plane.channels = (p == int(Eng::FrameCapture::PLANE_DEPTH)) ? 1 : 3;
#if defined(REN_GL_BACKEND)
        plane.flip_y = true;
#endif
    }

    std::string error;
    std::vector<Dataset::stats_t> stats;
    if (!Dataset::WriteFrame(error, desc, planes, stats)) {
        log_->Error("Dataset dump failed: %s", error.c_str());
        return false;
    }

    ++rt_dump_written_;

    log_->Info("Dataset rt f%04d %i/%i (engine %i) jitter [%.3f, %.3f] exp=%.2fEV  hdr [%.4f..%.2f] mean %.4f%s",
               desc.frame, rt_dump_written_, total, src.engine_frame, src.jitter[0], src.jitter[1], desc.exposure,
               stats[0].min, stats[0].max, stats[0].mean, stats[0].invalid ? " NON-FINITE" : "");
    return true;
}

void BaseState::ReloadSceneResources() {
    using namespace BaseStateInternal;

    // wait for backgroud thread iteration
    if (USE_TWO_THREADS) {
        std::unique_lock<std::mutex> lock(mtx_);
        while (notified_) {
            thr_done_.wait(lock);
        }
    }

    // clear outdated draw data
    main_view_lists_[0].Clear();
    main_view_lists_[1].Clear();

    scene_manager_->set_load_flags(Eng::SceneLoadAll);
    scene_manager_->LoadEnvMap();
    scene_manager_->AllocGICache();
    scene_manager_->Alloc_TLAS();
    scene_manager_->RebuildLightTree();
    scene_manager_->LoadMeshBuffers();
    scene_manager_->StartTextureLoaderThread();
    scene_manager_->AllocMaterialsBuffer();
    scene_manager_->AllocInstanceBuffer();

    if (USE_TWO_THREADS) {
        notified_ = true;
        thr_notify_.notify_one();
    }
}

int BaseState::WriteAndValidateCaptureResult(const int frame) {
    const Ren::BufferHandle readback = ren_ctx_->CreateBuffer(Ren::String{"Temp readback buf"}, Ren::eBufType::Readback,
                                                              4 * viewer_->width * viewer_->height);

    { // Download result
        Ren::CommandBuffer cmd_buf = ren_ctx_->BegTempSingleTimeCommands();

        const Ren::TransitionInfo transitions[] = {{capture_result_, Ren::eResState::CopySrc},
                                                   {readback, Ren::eResState::CopyDst}};
        TransitionResourceStates(ren_ctx_->api(), ren_ctx_->storages(), cmd_buf, Ren::AllStages, Ren::AllStages,
                                 transitions);

        const auto &[img_main, img_cold] = ren_ctx_->storages().images[capture_result_];
        const auto &[buf_main, buf_cold] = ren_ctx_->storages().buffers[readback];
        Image_CmdCopyToBuffer(ren_ctx_->api(), img_main, img_cold, buf_main, buf_cold, cmd_buf, 0);

        ren_ctx_->InsertReadbackMemoryBarrier(cmd_buf);
        ren_ctx_->EndTempSingleTimeCommands(cmd_buf);
    }

    const uint8_t *img_data = ren_ctx_->MapBuffer(readback);
    SCOPE_EXIT({
        ren_ctx_->UnmapBuffer(readback);
        ren_ctx_->ReleaseBuffer(readback, true /* immediately */);
    })

    const std::string index_prefix = (frame != -1) ? "_" + std::to_string(frame) : "";

    const std::string base_name =
        viewer_->app_params.scene_name.substr(7, viewer_->app_params.scene_name.size() - 7 - 5);
    const std::string out_name = base_name + index_prefix + ".png";
    const std::string diff_name = base_name + index_prefix + "_diff.png";

    std::string ref_name = "assets/" + viewer_->app_params.ref_name;
    if (frame != -1) {
        ref_name += "ref";
        ref_name += index_prefix;
        ref_name += ".uncompressed.jpg";
    }

    int ref_w, ref_h, ref_channels;
    uint8_t *ref_img = stbi_load(ref_name.c_str(), &ref_w, &ref_h, &ref_channels, 4);
    SCOPE_EXIT({ stbi_image_free(ref_img); })

    if (!ref_img || ref_w != viewer_->width || ref_h != viewer_->height) {
        log_->Error("Invalid reference image! (%s)", viewer_->app_params.ref_name.c_str());
        return -1;
    }

    const bool flip_y =
#if defined(REN_GL_BACKEND)
        true;
#else
        false;
#endif

    double mse = 0.0;
    std::unique_ptr<uint8_t[]> diff_data_u8(new uint8_t[ref_w * ref_h * 3]);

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
        }
    }

    mse /= 3.0;
    mse /= (ref_w * ref_h);

    double psnr = -10.0 * std::log10(mse / (255.0 * 255.0));
    psnr = std::floor(psnr * 100.0) / 100.0;

    if (frame >= int(viewer_->app_params.psnr.size())) {
        log_->Error("Not enough psnr values provided!");
        return -1;
    }

    captured_psnr_.push_back(psnr);

    log_->Info("PSNR: %.2f/%.2f dB", psnr, viewer_->app_params.psnr[std::max(frame, 0)]);

    stbi_flip_vertically_on_write(flip_y);
    stbi_write_png(out_name.c_str(), viewer_->width, viewer_->height, 4, img_data, 4 * viewer_->width);
    stbi_flip_vertically_on_write(false);
    stbi_write_png(diff_name.c_str(), ref_w, ref_h, 3, diff_data_u8.get(), 3 * ref_w);

    return (psnr >= viewer_->app_params.psnr[std::max(frame, 0)]) ? 0 : -1;
}