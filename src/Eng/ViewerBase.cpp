#include "ViewerBase.h"

#include <random>
#include <thread>

#include <Gui/BaseElement.h>
#include <Gui/Renderer.h>
#include <Ren/Context.h>
#include <Snd/Context.h>
#include <Sys/AssetFileIO.h>
#include <Sys/Json.h>
#include <Sys/ThreadPool.h>
#include <Sys/Time_.h>
#include <optick/optick.h>

#include "Log.h"
#include "ViewerStateManager.h"
#include "input/Gamepad.h"
#include "renderer/Renderer.h"
#include "scene/PhysicsManager.h"
#include "scene/SceneManager.h"
#include "utils/FlowControl.h"
#include "utils/Random.h"
#include "utils/ShaderLoader.h"

Eng::ViewerBase::ViewerBase(const int w, const int h, const int validation_level, const bool novsync, const bool nohwrt,
                            const bool nosubgroup, ILog *log, std::string_view device_name)
    : log_(log), width(w), height(h) {
    terminated = false;

    // Sys::InitWorker();

    ren_ctx_ = std::make_unique<Ren::Context>();
    if (!ren_ctx_->Init(w, h, log_, validation_level, novsync, nohwrt, nosubgroup, device_name)) {
        throw std::runtime_error("Initialization failed!");
    }
    InitOptickGPUProfiler();

    snd_ctx_ = std::make_unique<Snd::Context>();
    snd_ctx_->Init(log_);

    unsigned int num_threads = std::max(std::thread::hardware_concurrency(), 1u);
    threads_ = std::make_unique<Sys::ThreadPool>(num_threads, Sys::eThreadPriority::Normal, "worker");

    input_manager_ = std::make_unique<InputManager>();
    gamepad_manager_ = std::make_unique<GamepadManager>();
    gamepad_manager_->Init(input_manager_.get(), log_);

    shader_loader_ = std::make_unique<ShaderLoader>(*ren_ctx_);

    flow_control_ = std::make_unique<FlowControl>(2 * NET_UPDATE_DELTA, NET_UPDATE_DELTA);

    random_ = std::make_unique<Random>(std::random_device{}());

    renderer_ = std::make_unique<Renderer>(*ren_ctx_, *shader_loader_, *random_, *threads_);

    physics_manager_ = std::make_unique<PhysicsManager>();

    {
        using namespace std::placeholders;

        path_config_t paths;
        scene_manager_ = std::make_unique<SceneManager>(*ren_ctx_, *shader_loader_, snd_ctx_.get(), *threads_, paths);
        scene_manager_->SetPipelineInitializer(std::bind(&Renderer::InitPipelinesForProgram, renderer(), _1, _2, _3));
    }

    state_manager_ = std::make_unique<ViewerStateManager>();

    ui_renderer_ = std::make_unique<Gui::Renderer>(*ren_ctx_);
    if (!ui_renderer_->Init()) {
        throw std::runtime_error("Couldn't initialize UI renderer!");
    }

    ui_root_ = std::make_unique<Gui::RootElement>(Gui::Vec2i(w, h));
}

Eng::ViewerBase::~ViewerBase() = default;

void Eng::ViewerBase::Resize(const int w, const int h, const bool novsync) {
    width = w;
    height = h;

    ren_ctx_->Resize(width, height, novsync);

    ui_root_->set_zone(Gui::Vec2i{width, height});
    ui_root_->Resize();
}

void Eng::ViewerBase::Start() {}

void Eng::ViewerBase::Quit() { terminated = true; }

#if defined(REN_VK_BACKEND)

#include <Ren/Vk/VKCtx.h>

void Eng::ViewerBase::InitOptickGPUProfiler() {
    Ren::ApiContext &api = ren_ctx_->api();

    Optick::VulkanFunctions functions = {
        api.vkGetPhysicalDeviceProperties,
        (PFN_vkCreateQueryPool_)api.vkCreateQueryPool,
        (PFN_vkCreateCommandPool_)api.vkCreateCommandPool,
        (PFN_vkAllocateCommandBuffers_)api.vkAllocateCommandBuffers,
        (PFN_vkCreateFence_)api.vkCreateFence,
        api.vkCmdResetQueryPool,
        (PFN_vkQueueSubmit_)api.vkQueueSubmit,
        (PFN_vkWaitForFences_)api.vkWaitForFences,
        (PFN_vkResetCommandBuffer_)api.vkResetCommandBuffer,
        (PFN_vkCmdWriteTimestamp_)api.vkCmdWriteTimestamp,
        (PFN_vkGetQueryPoolResults_)api.vkGetQueryPoolResults,
        (PFN_vkBeginCommandBuffer_)api.vkBeginCommandBuffer,
        (PFN_vkEndCommandBuffer_)api.vkEndCommandBuffer,
        (PFN_vkResetFences_)api.vkResetFences,
        api.vkDestroyCommandPool,
        api.vkDestroyQueryPool,
        api.vkDestroyFence,
        api.vkFreeCommandBuffers,
    };

    OPTICK_GPU_INIT_VULKAN(&api.device, &api.physical_device, &api.graphics_queue, &api.graphics_family_index, 1,
                           &functions);
}

#else

void Eng::ViewerBase::InitOptickGPUProfiler() {}

#endif