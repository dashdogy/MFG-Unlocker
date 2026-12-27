#include "single_module.h"
#include "overlay_vulkan.h"
#include "overlay_platform.h"
#include "overlay_dx12.h"
#include "overlay_graphics_api.h"
#include "overlay_hook.h"
#include "overlay_install.h"
#include "overlay_color_spv.h"
#include "present_counter.h"
#include "rtx_hair/universal_hair.h"
#include "ui_input_coherence.h"
#include "vsync_control.h"
#include "xess/vulkan/vk_host.h"
#include "xess/vulkan/vk_provider.h"
#include "rtx_hair/vk_hair.h"
#include "scene_feed/live.h"
#include "scene_feed/vulkan_camera.h"
#include "scene_feed/vulkan_front.h"
#include "scene_feed/vulkan_observer.h"
#include <backends/imgui_impl_vulkan.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

namespace single_overlay::vulkan
{
namespace
{
std::atomic<PFN_vkGetInstanceProcAddr> gLoaderGipa{nullptr};
PFN_vkVoidFunction Wrap(const char* name, PFN_vkVoidFunction original);

// vkprov.2: the XeMFG DLSS-G provider's route beside OptiScaler's own menu (ResolveLifecycle) has resolved an entry.
std::atomic<bool> gLifecycleOnly{false};
std::atomic<bool> gLifecycleLogged{false};
// What the provider needs: the instance and device it records into, their queues, and their destruction.
bool LifecycleEntry(const char* name)
{
    for (const char* entry : {"vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkCreateInstance", "vkDestroyInstance",
            "vkEnumeratePhysicalDevices", "vkCreateDevice", "vkDestroyDevice", "vkGetDeviceQueue", "vkGetDeviceQueue2"})
        if (strcmp(name, entry) == 0) return true;
    return false;
}

struct Instance
{
    VkInstance handle = VK_NULL_HANDLE;
    uint32_t apiVersion = VK_API_VERSION_1_0;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
};
struct Device
{
    VkDevice handle = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    std::shared_ptr<Instance> instance;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    std::vector<VkQueueFamilyProperties> families;

    PFN_vkVoidFunction Get(const char* name) const
    {
        InternalScope internal;
        if (auto function = gdpa(handle, name)) return function;
        return instance->gipa(instance->handle, name);
    }
};
struct Queue
{
    VkQueue handle = VK_NULL_HANDLE;
    std::shared_ptr<Device> device;
    uint32_t family = UINT32_MAX;
    bool protectedQueue = false;
};
struct Surface
{
    HWND window = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
};

std::mutex gRegistryMutex;
std::unordered_map<VkInstance, std::shared_ptr<Instance>> gInstances;
std::unordered_map<VkPhysicalDevice, std::shared_ptr<Instance>> gPhysicalDevices;
std::unordered_map<VkDevice, std::shared_ptr<Device>> gDevices;
std::unordered_map<VkQueue, Queue> gQueues;
std::unordered_map<VkSurfaceKHR, Surface> gSurfaces;
// Only ordinary, locally created binary semaphores can be consumed and
// re-signaled around the UI draw. Imports can replace a semaphore's payload.
std::unordered_map<VkSemaphore, VkDevice> gNativeSemaphores;
std::atomic<bool> gSemaphoreCoverage{true};

#define MFG_VK_RENDER_FUNCTIONS(X) \
    X(GetSwapchainImagesKHR) X(CreateImageView) X(DestroyImageView) \
    X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
    X(CreateFence) X(DestroyFence) X(GetFenceStatus) X(WaitForFences) X(ResetFences) \
    X(ResetCommandPool) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdBeginRenderPass) X(CmdEndRenderPass) \
    X(QueueSubmit) X(QueueWaitIdle) X(DeviceWaitIdle)

struct RenderFunctions
{
#define MFG_VK_FIELD(name) PFN_vk##name name = nullptr;
    MFG_VK_RENDER_FUNCTIONS(MFG_VK_FIELD)
#undef MFG_VK_FIELD
    bool Load(const Device& device)
    {
#define MFG_VK_LOAD(name) name = reinterpret_cast<PFN_vk##name>(device.Get("vk" #name)); if (!name) return false;
        MFG_VK_RENDER_FUNCTIONS(MFG_VK_LOAD)
#undef MFG_VK_LOAD
        return true;
    }
};

struct Frame
{
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool submitted = false;
};

struct State
{
    std::mutex mutex;
    std::shared_ptr<Device> device;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D extent{};
    VkImageUsageFlags usage = 0;
    VkSwapchainCreateFlagsKHR flags = 0;
    uint32_t layers = 1;
    uint32_t minImageCount = 2;
    VkSharingMode sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    std::vector<uint32_t> sharingFamilies;
    HWND window = nullptr;
    Queue queue;
    RenderFunctions vk;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    std::vector<Frame> frames;
    PlatformState platform;
    bool initialized = false;
    bool rendererInitialized = false;
    bool disabled = false;

    static PFN_vkVoidFunction LoadImGuiFunction(const char* name, void* user)
    {
        return static_cast<Device*>(user)->Get(name);
    }
    static void CheckResult(VkResult result)
    {
        if (result < 0) RecordFailure(L"Vulkan UI backend reported a graphics error");
    }

    bool Initialize(const Queue& presentQueue)
    {
        if (initialized)
            return queue.handle == presentQueue.handle && queue.device == presentQueue.device;
        if (presentQueue.device != device || presentQueue.protectedQueue
            || presentQueue.family >= device->families.size()
            || !(device->families[presentQueue.family].queueFlags & VK_QUEUE_GRAPHICS_BIT)
            || !(usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || layers != 1
            || (flags & VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR)
            || !extent.width || !extent.height || !window
            || !IsWindow(window)) return false;
        if (sharingMode == VK_SHARING_MODE_CONCURRENT
            && std::find(sharingFamilies.begin(), sharingFamilies.end(), presentQueue.family) == sharingFamilies.end())
            return false;
        int colorMode = 0;
        if (colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) colorMode = 1;
        else if (colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) colorMode = 2;
        else if (colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        {
            if (format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB) colorMode = 3;
        }
        else return false;
        queue = presentQueue;
        if (!vk.Load(*device)) return false;
        // A chain the XeMFG Vulkan host took over has XeFG's back buffers as its images.
        auto images_ = [&](uint32_t* count, VkImage* images) {
            VkResult hosted = VK_SUCCESS;
            if (xess_vulkan::GetSwapchainImages(device->handle, swapchain, count, images, hosted)) return hosted;
            return vk.GetSwapchainImagesKHR(device->handle, swapchain, count, images);
        };
        uint32_t count = 0;
        if (images_(&count, nullptr) != VK_SUCCESS || count < 2 || count > 16) return false;
        std::vector<VkImage> images(count);
        if (images_(&count, images.data()) != VK_SUCCESS) return false;
        if (!platform.Initialize(window)) return false;
        ContextScope current(platform.context);
        InternalScope internal;
        frames.resize(count);
        VkAttachmentDescription attachment{};
        attachment.format = format;
        attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &reference;
        VkSubpassDependency dependency{};
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        VkRenderPassCreateInfo renderInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        renderInfo.attachmentCount = 1;
        renderInfo.pAttachments = &attachment;
        renderInfo.subpassCount = 1;
        renderInfo.pSubpasses = &subpass;
        renderInfo.dependencyCount = 1;
        renderInfo.pDependencies = &dependency;
        if (vk.CreateRenderPass(device->handle, &renderInfo, nullptr, &renderPass) != VK_SUCCESS) return false;
        for (uint32_t index = 0; index < count; ++index)
        {
            auto& frame = frames[index];
            frame.image = images[index];
            VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            // XeFG's back buffers also carry storage usage, which an sRGB view must not inherit.
            VkImageViewUsageCreateInfo viewUsage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, nullptr,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
            if (xess_vulkan::OwnsSwapchain(swapchain)) viewInfo.pNext = &viewUsage;
            viewInfo.image = images[index];
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = format;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.layerCount = 1;
            if (vk.CreateImageView(device->handle, &viewInfo, nullptr, &frame.view) != VK_SUCCESS) return false;
            VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            framebuffer.renderPass = renderPass;
            framebuffer.attachmentCount = 1;
            framebuffer.pAttachments = &frame.view;
            framebuffer.width = extent.width;
            framebuffer.height = extent.height;
            framebuffer.layers = 1;
            if (vk.CreateFramebuffer(device->handle, &framebuffer, nullptr, &frame.framebuffer) != VK_SUCCESS) return false;
            VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pool.queueFamilyIndex = queue.family;
            if (vk.CreateCommandPool(device->handle, &pool, nullptr, &frame.pool) != VK_SUCCESS) return false;
            VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            allocation.commandPool = frame.pool;
            allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocation.commandBufferCount = 1;
            if (vk.AllocateCommandBuffers(device->handle, &allocation, &frame.commands) != VK_SUCCESS) return false;
            VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            if (vk.CreateFence(device->handle, &fenceInfo, nullptr, &frame.fence) != VK_SUCCESS) return false;
        }
        if (!ImGui_ImplVulkan_LoadFunctions(device->instance->apiVersion, &LoadImGuiFunction, device.get())) return false;
        ImGui_ImplVulkan_InitInfo info{};
        info.ApiVersion = device->instance->apiVersion;
        info.Instance = device->instance->handle;
        info.PhysicalDevice = device->physical;
        info.Device = device->handle;
        info.QueueFamily = queue.family;
        info.Queue = queue.handle;
        info.DescriptorPoolSize = 128;
        info.MinImageCount = std::clamp(minImageCount, 2u, count);
        info.ImageCount = count;
        info.PipelineInfoMain.RenderPass = renderPass;
        info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
        info.CheckVkResultFn = &CheckResult;
        if (colorMode)
        {
            auto& shader = info.CustomShaderFragCreateInfo;
            shader.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            if (colorMode == 1) { shader.codeSize = sizeof(color::shader1); shader.pCode = color::shader1; }
            else if (colorMode == 2) { shader.codeSize = sizeof(color::shader2); shader.pCode = color::shader2; }
            else { shader.codeSize = sizeof(color::shader3); shader.pCode = color::shader3; }
        }
        rendererInitialized = ImGui_ImplVulkan_Init(&info);
        initialized = rendererInitialized;
        return initialized;
    }

    void Disable()
    {
        disabled = true;
        platform.RetireInput();
    }

    bool Drain()
    {
        if (!vk.WaitForFences || !queue.handle) return true;
        for (const auto& frame : frames)
        {
            if (!frame.submitted || !frame.fence) continue;
            const VkResult result = vk.WaitForFences(device->handle, 1, &frame.fence, VK_TRUE, 3000000000ull);
            if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) return false;
        }
        // The UI owns only draw resources. It never gives an owned semaphore
        // to WSI, whose asynchronous lifetime is not covered by QueueWaitIdle.
        return true;
    }

    bool Shutdown()
    {
        if (!Drain())
        {
            Disable();
            RecordFailure(L"Vulkan UI drain timed out; GPU resources retained");
            return false;
        }
        std::lock_guard uiLock(gUiMutex);
        InternalScope internal;
        if (platform.context)
        {
            ContextScope current(platform.context);
            if (rendererInitialized)
            {
                ImGui_ImplVulkan_LoadFunctions(device->instance->apiVersion, &LoadImGuiFunction, device.get());
                ImGui_ImplVulkan_Shutdown();
            }
        }
        rendererInitialized = false;
        for (auto& frame : frames)
        {
            if (frame.framebuffer) vk.DestroyFramebuffer(device->handle, frame.framebuffer, nullptr);
            if (frame.view) vk.DestroyImageView(device->handle, frame.view, nullptr);
            if (frame.pool) vk.DestroyCommandPool(device->handle, frame.pool, nullptr);
            if (frame.fence) vk.DestroyFence(device->handle, frame.fence, nullptr);
        }
        frames.clear();
        if (renderPass) vk.DestroyRenderPass(device->handle, renderPass, nullptr);
        renderPass = VK_NULL_HANDLE;
        platform.Shutdown();
        initialized = false;
        return true;
    }

    // Wait at ALL_COMMANDS, draw, then re-signal the same proven native binary
    // semaphores. Present keeps its original wait set and owns their lifetime.
    bool Render(const Queue& presentQueue, uint32_t index,
        const VkPresentInfoKHR& present, VkResult& failure)
    {
        std::lock_guard stateLock(mutex);
        if (disabled) return false;
        std::lock_guard uiLock(gUiMutex);
        InternalScope internal;
        if (!Initialize(presentQueue))
        {
            Disable();
            RecordFailure(L"Vulkan UI initialization rejected for this swapchain");
            Shutdown();
            return false;
        }
        if (!platform.WantsFrame()) return false;
        if (index >= frames.size()) { Disable(); return false; }
        auto& frame = frames[index];
        if (frame.submitted && vk.WaitForFences(device->handle, 1, &frame.fence,
                VK_TRUE, 3000000000ull) != VK_SUCCESS)
        {
            Disable();
            RecordFailure(L"Vulkan UI frame fence timed out");
            return false;
        }
        ContextScope current(platform.context);
        // The pinned backend has one dispatch table. Serialize and select the
        // exact device before touching a context, including multiple devices.
        if (!ImGui_ImplVulkan_LoadFunctions(device->instance->apiVersion, &LoadImGuiFunction, device.get())) return false;
        ImGui_ImplVulkan_NewFrame();
        if (!platform.NewFrame(extent.width, extent.height)) return false;
        platform.Draw();
        if (vk.ResetCommandPool(device->handle, frame.pool, 0) != VK_SUCCESS) return false;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vk.BeginCommandBuffer(frame.commands, &begin) != VK_SUCCESS) return false;
        VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        pass.renderPass = renderPass;
        pass.framebuffer = frame.framebuffer;
        pass.renderArea.extent = extent;
        vk.CmdBeginRenderPass(frame.commands, &pass, VK_SUBPASS_CONTENTS_INLINE);
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), frame.commands);
        vk.CmdEndRenderPass(frame.commands);
        if (vk.EndCommandBuffer(frame.commands) != VK_SUCCESS) return false;
        if (vk.ResetFences(device->handle, 1, &frame.fence) != VK_SUCCESS) return false;
        frame.submitted = false;
        std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = present.waitSemaphoreCount;
        submit.pWaitSemaphores = present.pWaitSemaphores;
        submit.pWaitDstStageMask = stages.data();
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &frame.commands;
        submit.signalSemaphoreCount = present.waitSemaphoreCount;
        submit.pSignalSemaphores = present.pWaitSemaphores;
        const VkResult result = vk.QueueSubmit(queue.handle, 1, &submit, frame.fence);
        if (result != VK_SUCCESS)
        {
            Disable();
            failure = result;
            RecordFailure(L"Vulkan UI submission failed");
            return false;
        }
        frame.submitted = true;
        gRenderedFrames.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
};

std::unordered_map<VkSwapchainKHR, std::shared_ptr<State>> gSwapchains;
std::vector<std::shared_ptr<State>> gRetained;

std::shared_ptr<Device> FindDevice(VkDevice handle)
{
    std::lock_guard lock(gRegistryMutex);
    const auto found = gDevices.find(handle);
    return found == gDevices.end() ? nullptr : found->second;
}

void RememberQueue(VkDevice handle, uint32_t family, bool isProtected, VkQueue queue)
{
    if (!queue) return;
    auto device = FindDevice(handle);
    if (!device || family >= device->families.size()) return;
    std::lock_guard lock(gRegistryMutex);
    if (gQueues.size() < 128)
        gQueues[queue] = Queue{queue, device, family, isProtected};
}

void RememberDevice(VkPhysicalDevice physical, VkDevice handle)
{
    std::shared_ptr<Instance> instance;
    {
        std::lock_guard lock(gRegistryMutex);
        const auto found = gPhysicalDevices.find(physical);
        if (found != gPhysicalDevices.end()) instance = found->second;
    }
    if (!instance || !handle) return;
    InternalScope internal;
    auto device = std::make_shared<Device>();
    device->handle = handle;
    device->physical = physical;
    device->instance = instance;
    device->gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(instance->gipa(instance->handle, "vkGetDeviceProcAddr"));
    auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        instance->gipa(instance->handle, "vkGetPhysicalDeviceQueueFamilyProperties"));
    if (!device->gdpa || !properties) return;
    uint32_t count = 0;
    properties(physical, &count, nullptr);
    if (!count || count > 64) return;
    device->families.resize(count);
    properties(physical, &count, device->families.data());
    device->families.resize(count);
    std::lock_guard lock(gRegistryMutex);
    if (gDevices.size() < 32) gDevices[handle] = std::move(device);
}

struct GipaTag
{
    static PFN_vkVoidFunction Call(PFN_vkGetInstanceProcAddr original, VkInstance instance, const char* name)
    {
        const auto result = original(instance, name);
        return gInsideOverlay ? result : Wrap(name, result);
    }
};
struct GdpaTag
{
    static PFN_vkVoidFunction Call(PFN_vkGetDeviceProcAddr original, VkDevice device, const char* name)
    {
        const auto result = original(device, name);
        return gInsideOverlay ? result : Wrap(name, result);
    }
};
struct CreateInstanceTag
{
    static VkResult Call(PFN_vkCreateInstance original, const VkInstanceCreateInfo* info,
        const VkAllocationCallbacks* allocator, VkInstance* output)
    {
        const VkInstanceCreateInfo* used = info;
        // The XeMFG Vulkan host's programs need Vulkan 1.3 (the game's own version, if lower, is
        // raised only when the host is enabled and the loader offers it; a refusal retries the game's own).
        xess_vulkan::InstanceEdit edit;
        if (!gInsideOverlay) used = xess_vulkan::PrepareInstance(info, gLoaderGipa.load(std::memory_order_acquire), edit);
        // V1.8.1: and Vulkan 1.2 for a game whose chain the scene feed would present through DirectX 12.
        scene_feed::vulkan_front::InstanceEdit frontEdit;
        if (!gInsideOverlay && scene_feed::live::VulkanPrepared())
            used = scene_feed::vulkan_front::PrepareInstance(used, gLoaderGipa.load(std::memory_order_acquire), frontEdit);
        VkResult result = original(used, allocator, output);
        if (result != VK_SUCCESS && used != info)
        {
            used = info;
            result = original(info, allocator, output);
        }
        if (!gInsideOverlay && result == VK_SUCCESS && output && used)
        {
            graphics_api::Note(graphics_api::kVulkan); // dx11menu.1: bookkeeping only
            auto instance = std::make_shared<Instance>();
            instance->handle = *output;
            instance->gipa = gLoaderGipa.load(std::memory_order_acquire);
            if (used->pApplicationInfo && used->pApplicationInfo->apiVersion)
                instance->apiVersion = used->pApplicationInfo->apiVersion;
            xess_vulkan::InstanceCreated(*output, used, instance->gipa);
            rtx_hair::vk::InstanceCreated(*output, instance->gipa); // vkhair.4: universal hair's GPU admission
            std::lock_guard lock(gRegistryMutex);
            if (instance->gipa && gInstances.size() < 16) gInstances[*output] = std::move(instance);
        }
        return result;
    }
};
struct EnumeratePhysicalTag
{
    static VkResult Call(PFN_vkEnumeratePhysicalDevices original, VkInstance instance,
        uint32_t* count, VkPhysicalDevice* physical)
    {
        const VkResult result = original(instance, count, physical);
        if (!gInsideOverlay && (result == VK_SUCCESS || result == VK_INCOMPLETE) && physical && count)
        {
            std::lock_guard lock(gRegistryMutex);
            const auto found = gInstances.find(instance);
            if (found != gInstances.end() && *count < 128)
                for (uint32_t index = 0; index < *count; ++index)
                    gPhysicalDevices[physical[index]] = found->second;
        }
        return result;
    }
};
// V1.8.1: what the game is told a device has, without the extensions a chain of the scene feed's does not answer
// (vulkan_front.h HiddenExtension). Only in a process whose chains it would take, and never for a layer's own list.
struct EnumerateDeviceExtensionsTag
{
    static VkResult Call(PFN_vkEnumerateDeviceExtensionProperties original, VkPhysicalDevice physical, const char* layer,
        uint32_t* count, VkExtensionProperties* properties)
    {
        if (gInsideOverlay || layer || !count || !scene_feed::live::VulkanPrepared()) return original(physical, layer, count, properties);
        try
        {
            uint32_t offered = 0;
            VkResult result = original(physical, layer, &offered, nullptr);
            if (result != VK_SUCCESS) return result;
            std::vector<VkExtensionProperties> list(offered);
            result = original(physical, layer, &offered, list.data());
            if (result != VK_SUCCESS && result != VK_INCOMPLETE) return result;
            list.resize(offered);
            std::erase_if(list, [](const VkExtensionProperties& entry) {
                return scene_feed::vulkan_front::HiddenExtension(entry.extensionName); });
            const uint32_t shown = static_cast<uint32_t>(list.size());
            if (!properties) { *count = shown; return VK_SUCCESS; }
            const uint32_t given = (std::min)(*count, shown);
            std::copy_n(list.begin(), given, properties);
            *count = given;
            return given < shown ? VK_INCOMPLETE : VK_SUCCESS;
        }
        catch (...) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
    }
};
struct CreateDeviceTag
{
    // V1.8.1: the scene feed's edit, on top of the XeMFG host's.
    static scene_feed::vulkan_front::DeviceEditPtr FrontEdit(VkPhysicalDevice physical, const VkDeviceCreateInfo* info)
    {
        if (gInsideOverlay || !scene_feed::live::VulkanPrepared()) return {};
        std::shared_ptr<Instance> instance;
        {
            std::lock_guard lock(gRegistryMutex);
            const auto found = gPhysicalDevices.find(physical);
            if (found != gPhysicalDevices.end()) instance = found->second;
        }
        return instance ? scene_feed::vulkan_front::PrepareDevice(instance->handle, instance->apiVersion, instance->gipa, physical, info)
                        : scene_feed::vulkan_front::DeviceEditPtr{};
    }
    static VkResult Call(PFN_vkCreateDevice original, VkPhysicalDevice physical,
        const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* output)
    {
        // The XeMFG Vulkan host's queues, extensions and features join the game's device. A device
        // that refuses them is created again exactly as the game asked, and stays native.
        auto edit = gInsideOverlay ? xess_vulkan::DeviceEditPtr() : xess_vulkan::PrepareDevice(physical, info);
        const VkDeviceCreateInfo* used = xess_vulkan::EditedInfo(edit.get(), info);
        auto front = FrontEdit(physical, used);
        used = scene_feed::vulkan_front::EditedInfo(front.get(), used);
        // vkhair.4: a game that enables LSS on an admitted GPU gets position fetch in its place (on top of
        // the host's edit), and its device is converted for universal hair.
        auto hair = gInsideOverlay ? rtx_hair::vk::DeviceEditPtr() : rtx_hair::vk::PrepareDevice(physical, used);
        VkResult result = original(physical, rtx_hair::vk::EditedInfo(hair.get(), used), allocator, output);
        if (result != VK_SUCCESS && (edit || hair || front))
        {
            if (hair) rtx_hair::vk::DeviceCreationFailed(result);
            // apisetgpa.1: logged, since a device that refuses the edit is otherwise silent.
            single_module::Log((L"MFG_PROXY_UI edited vkCreateDevice failed (" + std::to_wstring(static_cast<int>(result))
                + L"); creating the game's own device, provider edit=" + (edit ? L"1" : L"0")
                + L" hair edit=" + (hair ? L"1" : L"0") + L" scene feed edit=" + (front ? L"1" : L"0")).c_str());
            scene_feed::vulkan_front::DeviceCreationFailed(front.get());
            front.reset();
            edit.reset();
            hair.reset();
            result = original(physical, info, allocator, output);
        }
        // The first result and every failure, written directly so they are on disk if the game ends at once.
        static std::atomic<bool> firstResultLogged{false};
        if (!gInsideOverlay && (result != VK_SUCCESS || !firstResultLogged.exchange(true)))
            single_module::Log((L"MFG_PROXY_UI vkCreateDevice returned " + std::to_wstring(static_cast<int>(result))).c_str());
        if (!gInsideOverlay && result == VK_SUCCESS && output)
        {
            graphics_api::Note(graphics_api::kVulkan); // dx11menu.1: bookkeeping only
            rtx_hair::universal::ObserveVulkanDevice(); // nulltoken.1: the hair panel's Vulkan reason
            RememberDevice(physical, *output);
            if (edit) xess_vulkan::DeviceCreated(std::move(edit), *output);
            if (hair) rtx_hair::vk::DeviceCreated(std::move(hair), *output);
            if (front) scene_feed::vulkan_front::DeviceCreated(std::move(front), *output);
            if (scene_feed::live::Config().observeVulkan && scene_feed::vulkan_front::CanObserve(*output)) scene_feed::vulkan_observer::Open(*output);
            if (const auto camera = scene_feed::live::Config().vulkanCamera; camera != scene_feed::live_policy::VulkanCamera::eOff
                && scene_feed::live::Config().observeVulkan && scene_feed::vulkan_front::CanObserve(*output))
                scene_feed::vulkan_camera::Open(*output, camera == scene_feed::live_policy::VulkanCamera::eUse);
        }
        return result;
    }
};
struct GetQueueTag
{
    static void Call(PFN_vkGetDeviceQueue original, VkDevice device, uint32_t family, uint32_t index, VkQueue* output)
    {
        original(device, family, index, output);
        if (!gInsideOverlay && output) RememberQueue(device, family, false, *output);
        if (!gInsideOverlay && output && *output) xess_vulkan::QueueSeen(device, family, index, *output);
        if (!gInsideOverlay && output && *output) scene_feed::vulkan_front::QueueSeen(device, family, *output);
    }
};
struct GetQueue2Tag
{
    static void Call(PFN_vkGetDeviceQueue2 original, VkDevice device,
        const VkDeviceQueueInfo2* info, VkQueue* output)
    {
        original(device, info, output);
        if (!gInsideOverlay && output && info)
            RememberQueue(device, info->queueFamilyIndex, (info->flags & VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT) != 0, *output);
        if (!gInsideOverlay && output && *output && info && !info->flags)
            xess_vulkan::QueueSeen(device, info->queueFamilyIndex, info->queueIndex, *output);
        if (!gInsideOverlay && output && *output && info) scene_feed::vulkan_front::QueueSeen(device, info->queueFamilyIndex, *output);
    }
};
struct CreateSemaphoreTag
{
    static VkResult Call(PFN_vkCreateSemaphore original, VkDevice device,
        const VkSemaphoreCreateInfo* info, const VkAllocationCallbacks* allocator, VkSemaphore* output)
    {
        const VkResult result = original(device, info, allocator, output);
        if (!gInsideOverlay && result == VK_SUCCESS && info && output)
        {
            std::lock_guard lock(gRegistryMutex);
            if (!info->pNext && !info->flags && gDevices.contains(device) && gNativeSemaphores.size() < 8192)
                gNativeSemaphores[*output] = device;
        }
        return result;
    }
};
struct DestroySemaphoreTag
{
    static void Call(PFN_vkDestroySemaphore original, VkDevice device,
        VkSemaphore semaphore, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay)
        {
            std::lock_guard lock(gRegistryMutex);
            gNativeSemaphores.erase(semaphore);
        }
        original(device, semaphore, allocator);
    }
};
struct ImportSemaphoreTag
{
    static VkResult Call(PFN_vkImportSemaphoreWin32HandleKHR original, VkDevice device,
        const VkImportSemaphoreWin32HandleInfoKHR* info)
    {
        if (!gInsideOverlay && info)
        {
            std::lock_guard lock(gRegistryMutex);
            gNativeSemaphores.erase(info->semaphore);
        }
        return original(device, info);
    }
};
struct CreateSurfaceTag
{
    static VkResult Call(PFN_vkCreateWin32SurfaceKHR original, VkInstance instance,
        const VkWin32SurfaceCreateInfoKHR* info, const VkAllocationCallbacks* allocator, VkSurfaceKHR* output)
    {
        const VkResult result = original(instance, info, allocator, output);
        if (!gInsideOverlay && result == VK_SUCCESS && output && info)
        {
            std::lock_guard lock(gRegistryMutex);
            if (gSurfaces.size() < 64) gSurfaces[*output] = Surface{info->hwnd, instance};
        }
        if (!gInsideOverlay && result == VK_SUCCESS && output && info) xess_vulkan::SurfaceCreated(instance, *output, info->hwnd);
        return result;
    }
};
// VK_EXT_swapchain_maintenance1 (newer than the pinned headers): the chain's
// own present-mode list constrains presentMode and lets each present switch.
constexpr VkStructureType kSwapchainPresentModesCreateInfo = static_cast<VkStructureType>(1000275002);

// The modes the creation's surface lists, for the V-Sync Off choice. A
// full-screen exclusive creation is asked about in that exact state.
vsync_control::VulkanSurfaceModes SurfacePresentModes(const Device& device, const VkSwapchainCreateInfoKHR& info)
{
    vsync_control::VulkanSurfaceModes modes{};
    modes.queried = true;
    modes.unsupported = true;
    const VkSurfaceFullScreenExclusiveInfoEXT* exclusive = nullptr;
    const VkSurfaceFullScreenExclusiveWin32InfoEXT* monitor = nullptr;
    unsigned links = 0;
    for (auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next; next = next->pNext)
    {
        if (++links > 64 || next->sType == kSwapchainPresentModesCreateInfo) return modes;
        if (next->sType == VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT)
            exclusive = reinterpret_cast<const VkSurfaceFullScreenExclusiveInfoEXT*>(next);
        else if (next->sType == VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT)
            monitor = reinterpret_cast<const VkSurfaceFullScreenExclusiveWin32InfoEXT*>(next);
    }
    InternalScope internal;
    const auto& instance = *device.instance;
    std::array<VkPresentModeKHR, 32> list{};
    uint32_t count = 0;
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    if (exclusive || monitor)
    {
        auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModes2EXT>(
            instance.gipa(instance.handle, "vkGetPhysicalDeviceSurfacePresentModes2EXT"));
        if (!query) return modes;
        VkSurfaceFullScreenExclusiveWin32InfoEXT monitorCopy{};
        VkSurfaceFullScreenExclusiveInfoEXT exclusiveCopy{};
        VkPhysicalDeviceSurfaceInfo2KHR surface{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
        surface.surface = info.surface;
        if (monitor)
        {
            monitorCopy = *monitor;
            monitorCopy.pNext = nullptr;
            surface.pNext = &monitorCopy;
        }
        if (exclusive)
        {
            exclusiveCopy = *exclusive;
            exclusiveCopy.pNext = const_cast<void*>(surface.pNext);
            surface.pNext = &exclusiveCopy;
        }
        result = query(device.physical, &surface, &count, nullptr);
        if (result == VK_SUCCESS && count && count <= list.size())
            result = query(device.physical, &surface, &count, list.data());
    }
    else
    {
        auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
            instance.gipa(instance.handle, "vkGetPhysicalDeviceSurfacePresentModesKHR"));
        if (!query) return modes;
        result = query(device.physical, info.surface, &count, nullptr);
        if (result == VK_SUCCESS && count && count <= list.size())
            result = query(device.physical, info.surface, &count, list.data());
    }
    if (result != VK_SUCCESS || !count || count > list.size()) return modes;
    modes.unsupported = false;
    for (uint32_t index = 0; index < count; ++index)
    {
        modes.immediate |= list[index] == VK_PRESENT_MODE_IMMEDIATE_KHR;
        modes.mailbox |= list[index] == VK_PRESENT_MODE_MAILBOX_KHR;
    }
    return modes;
}

struct CreateSwapchainTag
{
    static VkResult Call(PFN_vkCreateSwapchainKHR original, VkDevice handle,
        const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* allocator, VkSwapchainKHR* output)
    {
        if (gInsideOverlay || !info) return original(handle, info, allocator, output);
        auto device = FindDevice(handle);
        VkSwapchainCreateInfoKHR adjusted = *info;
        // V1.8.1: a game the scene feed serves presents through DirectX 12, where the menu, V-Sync and the generator are
        // that chain's. Not inside an InternalScope: the presentation chain is made and wrapped as a game's own.
        if (device && output)
        {
            scene_feed::vulkan_front::Request request;
            request.device = handle;
            request.info = info;
            {
                std::lock_guard lock(gRegistryMutex);
                const auto surface = gSurfaces.find(info->surface);
                if (surface != gSurfaces.end() && surface->second.instance == device->instance->handle)
                    request.window = surface->second.window;
                for (const auto& [chain, state] : gSwapchains)
                    if (request.window && state->window == request.window) request.nativeOnWindow = true;
            }
            if (scene_feed::live::CreateVulkan(request, output)) return VK_SUCCESS;
            // Declined: the window is free of ours before the driver's chain is made, and a handle of ours stays here.
            if (request.window && scene_feed::vulkan_front::GiveBack(request.window, info->oldSwapchain))
                adjusted.oldSwapchain = VK_NULL_HANDLE;
        }
        if (device && !(adjusted.imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        {
            InternalScope internal;
            auto capabilities = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
                device->instance->gipa(device->instance->handle, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
            VkSurfaceCapabilitiesKHR support{};
            if (capabilities && capabilities(device->physical, info->surface, &support) == VK_SUCCESS
                && (support.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
                adjusted.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        }
        // V-Sync Off: the present mode is fixed here, so a change applies to
        // the game's next swapchain. Only presentMode changes, and only to a
        // mode the surface lists; Game leaves it untouched (vsync_control.h).
        vsync_control::VulkanSwapchainSubmission vsync{};
        if (device)
        {
            vsync = vsync_control::BeforeVulkanSwapchain(static_cast<uint32_t>(info->presentMode),
                vsync_control::OffRequested() ? SurfacePresentModes(*device, *info)
                    : vsync_control::VulkanSurfaceModes{});
            adjusted.presentMode = static_cast<VkPresentModeKHR>(vsync.presentMode);
        }
        VkResult result;
        {
            // Windows Vulkan drivers may build an internal DXGI swapchain.
            // It belongs to Vulkan WSI, not the application's D3D12 renderer.
            InternalScope internal;
            // The XeMFG Vulkan host may take the chain over (the handle is then its own).
            if (!device || !xess_vulkan::CreateSwapchain(handle, &adjusted, allocator, output, original, result))
                result = original(handle, &adjusted, allocator, output);
        }
        if (device)
            vsync_control::AfterVulkanSwapchain(vsync, result,
                result == VK_SUCCESS && output ? reinterpret_cast<uint64_t>(*output) : 0);
        if (result == VK_SUCCESS && output && device)
        {
            // Match the rebuilt DXGI path's bounded input setup. No graphics
            // work or waits occur here, and no Vulkan executable is patched.
            if (!install::PrepareInput()) return result;
            install::VulkanReady();
            ui_input_coherence::InvalidateResources();
            auto state = std::make_shared<State>();
            state->device = device;
            state->swapchain = *output;
            state->surface = info->surface;
            state->format = info->imageFormat;
            state->colorSpace = info->imageColorSpace;
            state->extent = info->imageExtent;
            state->usage = adjusted.imageUsage;
            state->flags = info->flags;
            state->layers = info->imageArrayLayers;
            state->minImageCount = info->minImageCount;
            state->sharingMode = info->imageSharingMode;
            if (info->queueFamilyIndexCount <= 64 && info->queueFamilyIndexCount && info->pQueueFamilyIndices)
                state->sharingFamilies.assign(info->pQueueFamilyIndices, info->pQueueFamilyIndices+info->queueFamilyIndexCount);
            std::lock_guard lock(gRegistryMutex);
            const auto surface = gSurfaces.find(info->surface);
            if (surface != gSurfaces.end() && surface->second.instance == device->instance->handle)
                state->window = surface->second.window;
            if (gSwapchains.size() < 64) gSwapchains[*output] = std::move(state);
        }
        return result;
    }
};

struct PresentTag
{
    static VkResult Call(PFN_vkQueuePresentKHR original, VkQueue handle, const VkPresentInfoKHR* info)
    {
        if (gInsideOverlay || !info || !info->swapchainCount || !info->pSwapchains || !info->pImageIndices)
            return original(handle, info);
        // V1.8.1: a chain of the scene feed's presents on DirectX 12, menu and frame counts included.
        if (VkResult bridged = VK_SUCCESS; scene_feed::vulkan_front::Present(handle, info, bridged)) return bridged;
        Queue queue;
        std::shared_ptr<State> selected;
        uint32_t selectedIndex = 0;
        bool nativeWaits = gSemaphoreCoverage.load(std::memory_order_acquire)
            && info->waitSemaphoreCount > 0 && info->waitSemaphoreCount <= 64 && info->pWaitSemaphores;
        {
            std::lock_guard lock(gRegistryMutex);
            const auto foundQueue = gQueues.find(handle);
            if (foundQueue != gQueues.end()) queue = foundQueue->second;
            if (queue.device && nativeWaits)
                for (uint32_t index = 0; index < info->waitSemaphoreCount; ++index)
                {
                    const auto semaphore = gNativeSemaphores.find(info->pWaitSemaphores[index]);
                    if (semaphore == gNativeSemaphores.end() || semaphore->second != queue.device->handle)
                    { nativeWaits = false; break; }
                }
            if (queue.device)
                for (uint32_t index = 0; index < info->swapchainCount; ++index)
                {
                    const auto found = gSwapchains.find(info->pSwapchains[index]);
                    if (found != gSwapchains.end() && found->second->device == queue.device)
                    {
                        selected = found->second;
                        selectedIndex = index;
                        break;
                    }
                }
        }
        VkResult renderFailure = VK_SUCCESS;
        bool supportedPresent = true;
        // Preserve arbitrary extensions verbatim. Rendering with incremental
        // regions or device-group masks needs additional image ownership proof.
        for (auto* next = static_cast<const VkBaseInStructure*>(info->pNext); next; next = next->pNext)
            if (next->sType == VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR
                || next->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_PRESENT_INFO_KHR)
                supportedPresent = false;
        // One menu per window. OptiScaler's XeFG-on-Vulkan interop presents this chain's image through
        // XeFG's D3D12 output chain on the same window, whose output layer draws the menu after frame generation; a
        // menu drawn here would be in the game's frame that XeFG interpolates.
        if (selected && supportedPresent && nativeWaits && single_module::OverlayAllowed()
            && !dx12::WindowSession(selected->window))
        {
            gVulkanFrames.fetch_add(1, std::memory_order_relaxed);
            selected->Render(queue, info->pImageIndices[selectedIndex], *info, renderFailure);
        }
        if (renderFailure != VK_SUCCESS)
        {
            if (info->pResults)
                std::fill_n(info->pResults, info->swapchainCount, renderFailure);
            return renderFailure;
        }
        // The device dispatch may re-enter the loader entry. Only one layer
        // may consume or substitute this call's original semaphore set.
        InternalScope internal;
        VulkanPresentForwardingScope forwarding;
        // A taken-over chain presents through XeFG (after the menu was drawn into the game's image).
        VkResult hosted = VK_SUCCESS;
        if (xess_vulkan::QueuePresent(handle, info, hosted))
        {
            if (selected && (hosted == VK_SUCCESS || hosted == VK_SUBOPTIMAL_KHR))
                frame_telemetry::SampleVulkanPresent();
            return hosted;
        }
        const VkResult result = original(handle, info);
        if (selected && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR))
            frame_telemetry::SampleVulkanPresent();
        return xess_vulkan::AfterNativePresent(handle, info, result);
    }
};

void ForgetSwapchain(VkDevice device, VkSwapchainKHR swapchain)
{
    std::shared_ptr<State> state;
    {
        std::lock_guard lock(gRegistryMutex);
        const auto found = gSwapchains.find(swapchain);
        if (found != gSwapchains.end() && found->second->device->handle == device)
        {
            state = found->second;
            gSwapchains.erase(found);
        }
    }
    if (state)
    {
        ui_input_coherence::InvalidateResources();
        std::lock_guard lock(state->mutex);
        if (!state->Shutdown())
        {
            std::lock_guard registryLock(gRegistryMutex);
            gRetained.push_back(std::move(state));
        }
    }
}
struct DestroySwapchainTag
{
    static void Call(PFN_vkDestroySwapchainKHR original, VkDevice device,
        VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay)
        {
            if (scene_feed::vulkan_front::Destroy(device, swapchain)) return;
            ForgetSwapchain(device, swapchain);
            vsync_control::VulkanSwapchainDestroyed(reinterpret_cast<uint64_t>(swapchain));
            InternalScope internal;
            if (xess_vulkan::DestroySwapchain(device, swapchain)) return;
        }
        original(device, swapchain, allocator);
    }
};
struct DestroyDeviceTag
{
    static void Call(PFN_vkDestroyDevice original, VkDevice device, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay)
        {
            scene_feed::vulkan_front::DeviceDestroying(device);
            std::vector<VkSwapchainKHR> chains;
            {
                std::lock_guard lock(gRegistryMutex);
                for (const auto& [chain, state] : gSwapchains)
                    if (state->device->handle == device) chains.push_back(chain);
            }
            for (auto chain : chains)
            {
                ForgetSwapchain(device, chain);
                vsync_control::VulkanSwapchainDestroyed(reinterpret_cast<uint64_t>(chain));
            }
            {
                std::lock_guard lock(gRegistryMutex);
                std::erase_if(gQueues, [&](const auto& row) { return row.second.device->handle == device; });
                std::erase_if(gNativeSemaphores, [&](const auto& row) { return row.second == device; });
                gDevices.erase(device);
            }
            InternalScope internal;
            xess_vulkan::DeviceDestroying(device);
            rtx_hair::vk::DeviceDestroyed(device); // vkhair.4: its converter buffers and pipelines
        }
        original(device, allocator);
    }
};
struct DestroySurfaceTag
{
    static void Call(PFN_vkDestroySurfaceKHR original, VkInstance instance,
        VkSurfaceKHR surface, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay)
        {
            HWND window = nullptr;
            {
                std::lock_guard lock(gRegistryMutex);
                if (const auto found = gSurfaces.find(surface); found != gSurfaces.end()) window = found->second.window;
                gSurfaces.erase(surface);
            }
            if (window) scene_feed::vulkan_front::SurfaceDestroyed(window);
        }
        if (!gInsideOverlay) xess_vulkan::SurfaceDestroyed(surface);
        original(instance, surface, allocator);
    }
};
struct DestroyInstanceTag
{
    static void Call(PFN_vkDestroyInstance original, VkInstance instance, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay)
        {
            std::lock_guard lock(gRegistryMutex);
            std::erase_if(gPhysicalDevices, [&](const auto& row) { return row.second->handle == instance; });
            gInstances.erase(instance);
        }
        if (!gInsideOverlay) xess_vulkan::InstanceDestroyed(instance);
        if (!gInsideOverlay) rtx_hair::vk::InstanceDestroyed(instance);
        original(instance, allocator);
    }
};

// V1.8.1: which submission carries a copy of the game's upscaler inputs, and which one a present waits for
// (scene_feed/vulkan_input_ring.h). One atomic load a call until an input was copied.
struct QueueSubmitTag
{
    static VkResult Call(PFN_vkQueueSubmit original, VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
    {
        // The camera first: a present that takes the inputs asks for theirs.
        if (!gInsideOverlay && submits && scene_feed::vulkan_camera::Watching())
            for (uint32_t index = 0; index < count; ++index)
                scene_feed::vulkan_camera::Submitted(submits[index].pCommandBuffers, submits[index].commandBufferCount);
        if (!gInsideOverlay && submits && scene_feed::vulkan_front::WatchesSubmits())
            for (uint32_t index = 0; index < count; ++index)
                scene_feed::vulkan_front::Submitting(submits[index].pCommandBuffers, submits[index].commandBufferCount,
                    submits[index].pSignalSemaphores, submits[index].signalSemaphoreCount);
        return original(queue, count, submits, fence);
    }
};
struct QueueSubmit2Tag
{
    static VkResult Call(PFN_vkQueueSubmit2KHR original, VkQueue queue, uint32_t count, const VkSubmitInfo2KHR* submits, VkFence fence)
    {
        const bool camera = !gInsideOverlay && submits && scene_feed::vulkan_camera::Watching();
        const bool front = !gInsideOverlay && submits && scene_feed::vulkan_front::WatchesSubmits();
        if (camera || front)
            try
            {
                std::vector<VkCommandBuffer> commands;
                std::vector<VkSemaphore> signals;
                for (uint32_t index = 0; index < count; ++index)
                {
                    commands.clear();
                    signals.clear();
                    for (uint32_t at = 0; at < submits[index].commandBufferInfoCount; ++at)
                        commands.push_back(submits[index].pCommandBufferInfos[at].commandBuffer);
                    for (uint32_t at = 0; at < submits[index].signalSemaphoreInfoCount; ++at)
                        signals.push_back(submits[index].pSignalSemaphoreInfos[at].semaphore);
                    if (camera) scene_feed::vulkan_camera::Submitted(commands.data(), static_cast<uint32_t>(commands.size()));
                    if (front)
                        scene_feed::vulkan_front::Submitting(commands.data(), static_cast<uint32_t>(commands.size()),
                            signals.data(), static_cast<uint32_t>(signals.size()));
                }
            }
            catch (...) {}
        return original(queue, count, submits, fence);
    }
};
// V1.8.1: the scene feed's observer (scene_feed/vulkan_observer.h). Installed only where its feed may take the game
// (Wrap), and passed straight on for anything but the device it follows.
namespace observer = scene_feed::vulkan_observer;
// V1.8.2: and the camera's reader (scene_feed/vulkan_camera.h), which follows the same passes and draws whether the
// observer counts them or not.
namespace camera = scene_feed::vulkan_camera;
template<typename Info> void CameraPass(VkCommandBuffer command, const Info& info) noexcept
{
    VkImage depth = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    observer::DepthOf(info, depth, width, height);
    camera::PassBegins(command, depth, width, height);
}
struct ObservedCreateImageTag
{
    static VkResult Call(PFN_vkCreateImage original, VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator, VkImage* image)
    {
        if (gInsideOverlay || !info || !image) return original(device, info, allocator, image);
        VkImageCreateInfo storage;
        const VkImageCreateInfo* used = observer::EditImage(device, info, storage);
        VkResult result = original(device, used, allocator, image);
        if (result != VK_SUCCESS && used != info) result = original(device, used = info, allocator, image);
        if (result == VK_SUCCESS) observer::ImageCreated(device, *used, *image);
        return result;
    }
};
struct ObservedImageRequirementsTag    // asked of an image not made yet: as it will be made
{
    static void Call(PFN_vkGetDeviceImageMemoryRequirements original, VkDevice device, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* needs)
    {
        if (gInsideOverlay || !info || !info->pCreateInfo) { original(device, info, needs); return; }
        VkImageCreateInfo storage;
        VkDeviceImageMemoryRequirements edited = *info;
        edited.pCreateInfo = observer::EditImage(device, info->pCreateInfo, storage);
        original(device, &edited, needs);
    }
};
struct ObservedDestroyImageTag
{
    static void Call(PFN_vkDestroyImage original, VkDevice device, VkImage image, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay) observer::ImageDestroyed(image);
        original(device, image, allocator);
    }
};
struct ObservedCreateViewTag
{
    static VkResult Call(PFN_vkCreateImageView original, VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view)
    {
        const VkResult result = original(device, info, allocator, view);
        if (!gInsideOverlay && result == VK_SUCCESS && info && view && observer::Follows(device)) observer::ViewCreated(*info, *view);
        return result;
    }
};
struct ObservedDestroyViewTag
{
    static void Call(PFN_vkDestroyImageView original, VkDevice device, VkImageView view, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay && observer::Follows(device)) observer::ViewDestroyed(view);
        original(device, view, allocator);
    }
};
struct ObservedCreatePassTag
{
    static VkResult Call(PFN_vkCreateRenderPass original, VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* allocator, VkRenderPass* pass)
    {
        if (gInsideOverlay || !info || !pass || !observer::Follows(device)) return original(device, info, allocator, pass);
        VkRenderPassCreateInfo edited;
        std::vector<VkAttachmentDescription> storage;
        const VkResult result = original(device, observer::EditPass(device, info, edited, storage), allocator, pass);
        if (result == VK_SUCCESS) observer::PassCreated(device, *info, *pass);
        return result;
    }
};
struct ObservedCreatePass2Tag
{
    static VkResult Call(PFN_vkCreateRenderPass2 original, VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* allocator, VkRenderPass* pass)
    {
        if (gInsideOverlay || !info || !pass || !observer::Follows(device)) return original(device, info, allocator, pass);
        VkRenderPassCreateInfo2 edited;
        std::vector<VkAttachmentDescription2> storage;
        const VkResult result = original(device, observer::EditPass(device, info, edited, storage), allocator, pass);
        if (result == VK_SUCCESS) observer::PassCreated(device, *info, *pass);
        return result;
    }
};
struct ObservedDestroyPassTag
{
    static void Call(PFN_vkDestroyRenderPass original, VkDevice device, VkRenderPass pass, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay && observer::Follows(device)) observer::PassDestroyed(pass);
        original(device, pass, allocator);
    }
};
struct ObservedCreateFramebufferTag
{
    static VkResult Call(PFN_vkCreateFramebuffer original, VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
    {
        const VkResult result = original(device, info, allocator, framebuffer);
        if (!gInsideOverlay && result == VK_SUCCESS && info && framebuffer) observer::FramebufferCreated(device, *info, *framebuffer);
        return result;
    }
};
struct ObservedDestroyFramebufferTag
{
    static void Call(PFN_vkDestroyFramebuffer original, VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay && observer::Follows(device)) observer::FramebufferDestroyed(framebuffer);
        original(device, framebuffer, allocator);
    }
};
struct ObservedBeginTag
{
    static VkResult Call(PFN_vkBeginCommandBuffer original, VkCommandBuffer command, const VkCommandBufferBeginInfo* info)
    {
        const VkResult result = original(command, info);
        if (!gInsideOverlay && result == VK_SUCCESS && observer::Counting()) observer::Begun(command);
        if (!gInsideOverlay && result == VK_SUCCESS && camera::Watching()) camera::Begun(command, info);
        return result;
    }
};
struct ObservedBeginPassTag
{
    static void Call(PFN_vkCmdBeginRenderPass original, VkCommandBuffer command, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
    {
        if (!gInsideOverlay && info && observer::Counting()) observer::PassBegins(command, *info);
        if (!gInsideOverlay && info && camera::Watching()) CameraPass(command, *info);
        original(command, info, contents);
    }
};
struct ObservedBeginPass2Tag
{
    static void Call(PFN_vkCmdBeginRenderPass2 original, VkCommandBuffer command, const VkRenderPassBeginInfo* info, const VkSubpassBeginInfo* subpass)
    {
        if (!gInsideOverlay && info && observer::Counting()) observer::PassBegins(command, *info);
        if (!gInsideOverlay && info && camera::Watching()) CameraPass(command, *info);
        original(command, info, subpass);
    }
};
struct ObservedEndPassTag
{
    static void Call(PFN_vkCmdEndRenderPass original, VkCommandBuffer command)
    {
        original(command);
        if (!gInsideOverlay && observer::Counting()) observer::Ended(command);
        if (!gInsideOverlay && camera::Watching()) camera::PassEnds(command);
    }
};
struct ObservedEndPass2Tag
{
    static void Call(PFN_vkCmdEndRenderPass2 original, VkCommandBuffer command, const VkSubpassEndInfo* info)
    {
        original(command, info);
        if (!gInsideOverlay && observer::Counting()) observer::Ended(command);
        if (!gInsideOverlay && camera::Watching()) camera::PassEnds(command);
    }
};
struct ObservedBeginRenderingTag
{
    static void Call(PFN_vkCmdBeginRendering original, VkCommandBuffer command, const VkRenderingInfo* info)
    {
        if (!gInsideOverlay && info && camera::Watching()) CameraPass(command, *info);
        if (gInsideOverlay || !info || !observer::Counting()) { original(command, info); return; }
        VkRenderingInfo edited;
        VkRenderingAttachmentInfo depth;
        original(command, observer::EditRendering(info, edited, depth));
        observer::RenderingBegins(command, *info);
    }
};
struct ObservedEndRenderingTag
{
    static void Call(PFN_vkCmdEndRendering original, VkCommandBuffer command)
    {
        original(command);
        if (!gInsideOverlay && observer::Counting()) observer::Ended(command);
        if (!gInsideOverlay && camera::Watching()) camera::PassEnds(command);
    }
};
// One tag for every kind of draw: an indirect one counts as many as it may draw, an indirect-count one as one.
template<uint32_t Kind> struct ObservedDrawTag
{
    template<typename Fn, typename... Args> static void Call(Fn original, VkCommandBuffer command, Args... args)
    {
        original(command, args...);
        if (observer::Counting() && !gInsideOverlay) observer::Drawn(command, Count(args...));
        if (camera::Watching() && !gInsideOverlay) camera::Drawn(command, Count(args...));
    }
private:
    template<typename... Args> static uint32_t Count([[maybe_unused]] Args... args) noexcept
    {
        if constexpr (Kind == 1) return IndirectCount(args...);
        else return 1u;
    }
    static uint32_t IndirectCount(VkBuffer, VkDeviceSize, uint32_t draws, uint32_t) noexcept { return draws; }
};
struct ObservedDrawMultiTag
{
    static void Call(PFN_vkCmdDrawMultiEXT original, VkCommandBuffer command, uint32_t draws, const VkMultiDrawInfoEXT* info, uint32_t instances, uint32_t first, uint32_t stride)
    {
        original(command, draws, info, instances, first, stride);
        if (observer::Counting() && !gInsideOverlay) observer::Drawn(command, draws);
        if (camera::Watching() && !gInsideOverlay) camera::Drawn(command, draws);
    }
};
struct ObservedDrawMultiIndexedTag
{
    static void Call(PFN_vkCmdDrawMultiIndexedEXT original, VkCommandBuffer command, uint32_t draws, const VkMultiDrawIndexedInfoEXT* info, uint32_t instances, uint32_t first,
        uint32_t stride, const int32_t* offset)
    {
        original(command, draws, info, instances, first, stride, offset);
        if (observer::Counting() && !gInsideOverlay) observer::Drawn(command, draws);
        if (camera::Watching() && !gInsideOverlay) camera::Drawn(command, draws);
    }
};
struct ObservedClearAttachmentsTag
{
    static void Call(PFN_vkCmdClearAttachments original, VkCommandBuffer command, uint32_t count, const VkClearAttachment* attachments, uint32_t rects, const VkClearRect* areas)
    {
        original(command, count, attachments, rects, areas);
        if (!gInsideOverlay && observer::Counting()) observer::ClearedInside(command, count, attachments);
    }
};
struct ObservedClearDepthTag
{
    static void Call(PFN_vkCmdClearDepthStencilImage original, VkCommandBuffer command, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value,
        uint32_t ranges, const VkImageSubresourceRange* range)
    {
        original(command, image, layout, value, ranges, range);
        if (!gInsideOverlay && value && observer::Counting()) observer::ClearedDepth(image, value->depth);
    }
};
// ---- the camera's reader: the game's memory, buffers and descriptors, followed from the device's creation on (Follows), and
// what its command buffers bind and copy while the feed presents (Watching). Nothing of the game's is changed.
struct CameraMapTag
{
    static VkResult Call(PFN_vkMapMemory original, VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** data)
    {
        const VkResult result = original(device, memory, offset, size, flags, data);
        if (!gInsideOverlay && result == VK_SUCCESS && data && camera::Follows()) camera::Mapped(memory, offset, size, *data);
        return result;
    }
};
struct CameraMap2Tag
{
    static VkResult Call(PFN_vkMapMemory2 original, VkDevice device, const VkMemoryMapInfo* info, void** data)
    {
        const VkResult result = original(device, info, data);
        if (!gInsideOverlay && result == VK_SUCCESS && info && data && camera::Follows()) camera::Mapped(info->memory, info->offset, info->size, *data);
        return result;
    }
};
struct CameraUnmapTag
{
    static void Call(PFN_vkUnmapMemory original, VkDevice device, VkDeviceMemory memory)
    {
        if (!gInsideOverlay && camera::Follows()) camera::Unmapped(memory);
        original(device, memory);
    }
};
struct CameraUnmap2Tag
{
    static VkResult Call(PFN_vkUnmapMemory2 original, VkDevice device, const VkMemoryUnmapInfo* info)
    {
        if (!gInsideOverlay && info && camera::Follows()) camera::Unmapped(info->memory);
        return original(device, info);
    }
};
struct CameraFreeMemoryTag              // which unmaps it too
{
    static void Call(PFN_vkFreeMemory original, VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay && camera::Follows()) camera::Unmapped(memory);
        original(device, memory, allocator);
    }
};
struct CameraCreateBufferTag
{
    static VkResult Call(PFN_vkCreateBuffer original, VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer)
    {
        const VkResult result = original(device, info, allocator, buffer);
        if (!gInsideOverlay && result == VK_SUCCESS && info && buffer && camera::Follows()) camera::BufferCreated(*info, *buffer);
        return result;
    }
};
struct CameraDestroyBufferTag
{
    static void Call(PFN_vkDestroyBuffer original, VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay && camera::Follows()) camera::BufferDestroyed(buffer);
        original(device, buffer, allocator);
    }
};
struct CameraBindBufferTag
{
    static VkResult Call(PFN_vkBindBufferMemory original, VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
    {
        const VkResult result = original(device, buffer, memory, offset);
        if (!gInsideOverlay && result == VK_SUCCESS && camera::Follows()) camera::BufferBound(buffer, memory, offset);
        return result;
    }
};
struct CameraBindBuffer2Tag
{
    static VkResult Call(PFN_vkBindBufferMemory2 original, VkDevice device, uint32_t count, const VkBindBufferMemoryInfo* infos)
    {
        const VkResult result = original(device, count, infos);
        if (!gInsideOverlay && result == VK_SUCCESS && infos && camera::Follows())
            for (uint32_t i = 0; i < count; ++i) camera::BufferBound(infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
        return result;
    }
};
struct CameraBufferAddressTag
{
    static VkDeviceAddress Call(PFN_vkGetBufferDeviceAddress original, VkDevice device, const VkBufferDeviceAddressInfo* info)
    {
        const VkDeviceAddress address = original(device, info);
        if (!gInsideOverlay && info && camera::Follows()) camera::BufferAddress(info->buffer, address);
        return address;
    }
};
struct CameraCreateLayoutTag
{
    static VkResult Call(PFN_vkCreateDescriptorSetLayout original, VkDevice device, const VkDescriptorSetLayoutCreateInfo* info, const VkAllocationCallbacks* allocator,
        VkDescriptorSetLayout* layout)
    {
        const VkResult result = original(device, info, allocator, layout);
        if (!gInsideOverlay && result == VK_SUCCESS && info && layout && camera::Follows()) camera::LayoutCreated(*info, *layout);
        return result;
    }
};
struct CameraDestroyLayoutTag
{
    static void Call(PFN_vkDestroyDescriptorSetLayout original, VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay && camera::Follows()) camera::LayoutDestroyed(layout);
        original(device, layout, allocator);
    }
};
struct CameraAllocateSetsTag
{
    static VkResult Call(PFN_vkAllocateDescriptorSets original, VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets)
    {
        const VkResult result = original(device, info, sets);
        if (!gInsideOverlay && result == VK_SUCCESS && info && sets && camera::Follows()) camera::SetsAllocated(*info, sets);
        return result;
    }
};
struct CameraUpdateSetsTag
{
    static void Call(PFN_vkUpdateDescriptorSets original, VkDevice device, uint32_t writes, const VkWriteDescriptorSet* write, uint32_t copies, const VkCopyDescriptorSet* copy)
    {
        original(device, writes, write, copies, copy);
        if (!gInsideOverlay && camera::Follows()) camera::SetsWritten(writes, write, copies, copy);
    }
};
struct CameraCreateTemplateTag
{
    static VkResult Call(PFN_vkCreateDescriptorUpdateTemplate original, VkDevice device, const VkDescriptorUpdateTemplateCreateInfo* info,
        const VkAllocationCallbacks* allocator, VkDescriptorUpdateTemplate* made)
    {
        const VkResult result = original(device, info, allocator, made);
        if (!gInsideOverlay && result == VK_SUCCESS && info && made && camera::Follows()) camera::TemplateCreated(*info, *made);
        return result;
    }
};
struct CameraDestroyTemplateTag
{
    static void Call(PFN_vkDestroyDescriptorUpdateTemplate original, VkDevice device, VkDescriptorUpdateTemplate gone, const VkAllocationCallbacks* allocator)
    {
        if (!gInsideOverlay && camera::Follows()) camera::TemplateDestroyed(gone);
        original(device, gone, allocator);
    }
};
struct CameraUpdateByTemplateTag
{
    static void Call(PFN_vkUpdateDescriptorSetWithTemplate original, VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate by, const void* data)
    {
        original(device, set, by, data);
        if (!gInsideOverlay && camera::Follows()) camera::SetWritten(set, by, data);
    }
};
constexpr VkShaderStageFlags kDrawStages = VK_SHADER_STAGE_ALL_GRAPHICS | 0x40u | 0x80u;     // and the task and mesh shaders'
struct CameraBindSetsTag
{
    static void Call(PFN_vkCmdBindDescriptorSets original, VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t count,
        const VkDescriptorSet* sets, uint32_t offsets, const uint32_t* offset)
    {
        original(command, point, layout, first, count, sets, offsets, offset);
        if (camera::Watching() && !gInsideOverlay && (point == VK_PIPELINE_BIND_POINT_GRAPHICS || point == VK_PIPELINE_BIND_POINT_COMPUTE))
            camera::SetsBound(command, point == VK_PIPELINE_BIND_POINT_COMPUTE, first, count, sets, offsets, offset);
    }
};
struct CameraBindSets2Tag
{
    static void Call(PFN_vkCmdBindDescriptorSets2 original, VkCommandBuffer command, const VkBindDescriptorSetsInfo* info)
    {
        original(command, info);
        if (!info || !camera::Watching() || gInsideOverlay) return;
        for (const bool compute : {false, true})
            if (info->stageFlags & (compute ? VkShaderStageFlags(VK_SHADER_STAGE_COMPUTE_BIT) : kDrawStages))
                camera::SetsBound(command, compute, info->firstSet, info->descriptorSetCount, info->pDescriptorSets, info->dynamicOffsetCount, info->pDynamicOffsets);
    }
};
struct CameraPushSetTag
{
    static void Call(PFN_vkCmdPushDescriptorSetKHR original, VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t set, uint32_t writes,
        const VkWriteDescriptorSet* write)
    {
        original(command, point, layout, set, writes, write);
        if (camera::Watching() && !gInsideOverlay && point == VK_PIPELINE_BIND_POINT_GRAPHICS) camera::SetPushed(command, set, writes, write);
    }
};
struct CameraPushSet2Tag
{
    static void Call(PFN_vkCmdPushDescriptorSet2 original, VkCommandBuffer command, const VkPushDescriptorSetInfo* info)
    {
        original(command, info);
        if (info && camera::Watching() && !gInsideOverlay && (info->stageFlags & kDrawStages))
            camera::SetPushed(command, info->set, info->descriptorWriteCount, info->pDescriptorWrites);
    }
};
struct CameraPushByTemplateTag
{
    static void Call(PFN_vkCmdPushDescriptorSetWithTemplateKHR original, VkCommandBuffer command, VkDescriptorUpdateTemplate by, VkPipelineLayout layout, uint32_t set,
        const void* data)
    {
        original(command, by, layout, set, data);
        if (camera::Watching() && !gInsideOverlay) camera::SetPushed(command, set, by, data);
    }
};
struct CameraPushByTemplate2Tag
{
    static void Call(PFN_vkCmdPushDescriptorSetWithTemplate2 original, VkCommandBuffer command, const VkPushDescriptorSetWithTemplateInfo* info)
    {
        original(command, info);
        if (info && camera::Watching() && !gInsideOverlay) camera::SetPushed(command, info->set, info->descriptorUpdateTemplate, info->pData);
    }
};
struct CameraPushConstantsTag
{
    static void Call(PFN_vkCmdPushConstants original, VkCommandBuffer command, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size,
        const void* values)
    {
        original(command, layout, stages, offset, size, values);
        if (camera::Watching() && !gInsideOverlay && (stages & kDrawStages)) camera::Pushed(command, offset, size, values);
    }
};
struct CameraPushConstants2Tag
{
    static void Call(PFN_vkCmdPushConstants2 original, VkCommandBuffer command, const VkPushConstantsInfo* info)
    {
        original(command, info);
        if (info && camera::Watching() && !gInsideOverlay && (info->stageFlags & kDrawStages)) camera::Pushed(command, info->offset, info->size, info->pValues);
    }
};
struct CameraViewportTag
{
    static void Call(PFN_vkCmdSetViewport original, VkCommandBuffer command, uint32_t first, uint32_t count, const VkViewport* viewports)
    {
        original(command, first, count, viewports);
        if (camera::Watching() && !gInsideOverlay && !first && count && viewports) camera::ViewportSet(command, viewports[0]);
    }
};
struct CameraViewportsTag
{
    static void Call(PFN_vkCmdSetViewportWithCountEXT original, VkCommandBuffer command, uint32_t count, const VkViewport* viewports)
    {
        original(command, count, viewports);
        if (camera::Watching() && !gInsideOverlay && count && viewports) camera::ViewportSet(command, viewports[0]);
    }
};
struct CameraCopyBufferTag
{
    static void Call(PFN_vkCmdCopyBuffer original, VkCommandBuffer command, VkBuffer from, VkBuffer to, uint32_t count, const VkBufferCopy* regions)
    {
        original(command, from, to, count, regions);
        if (camera::Watching() && !gInsideOverlay) camera::Copied(command, from, to, count, regions);
    }
};
struct CameraCopyBuffer2Tag
{
    static void Call(PFN_vkCmdCopyBuffer2KHR original, VkCommandBuffer command, const VkCopyBufferInfo2KHR* info)
    {
        original(command, info);
        if (!info || !info->pRegions || !camera::Watching() || gInsideOverlay) return;
        for (uint32_t i = 0; i < info->regionCount; ++i)
        {
            const VkBufferCopy region{info->pRegions[i].srcOffset, info->pRegions[i].dstOffset, info->pRegions[i].size};
            camera::Copied(command, info->srcBuffer, info->dstBuffer, 1, &region);
        }
    }
};
struct CameraUpdateBufferTag
{
    static void Call(PFN_vkCmdUpdateBuffer original, VkCommandBuffer command, VkBuffer to, VkDeviceSize offset, VkDeviceSize size, const void* data)
    {
        original(command, to, offset, size, data);
        if (camera::Watching() && !gInsideOverlay) camera::Updated(command, to, offset, size, data);
    }
};
// Seen for the log alone: constants in these are not found. The extensions are newer than the pinned headers.
struct CameraDescriptorBuffersTag
{
    template<typename Fn> static void Call(Fn original, VkCommandBuffer command, uint32_t count, const void* infos)
    {
        original(command, count, infos);
        if (camera::Watching() && !gInsideOverlay) camera::Unread(camera::Way::eDescriptorBuffer);
    }
};
struct CameraDescriptorHeapTag
{
    template<typename Fn> static void Call(Fn original, VkCommandBuffer command, const void* info)
    {
        original(command, info);
        if (camera::Watching() && !gInsideOverlay) camera::Unread(camera::Way::eDescriptorHeap);
    }
};
struct CameraGeneratedTag               // draws all the same, with the constants bound here
{
    template<typename Fn> static void Call(Fn original, VkCommandBuffer command, VkBool32 prepared, const void* info)
    {
        original(command, prepared, info);
        if (!camera::Watching() || gInsideOverlay) return;
        camera::Unread(camera::Way::eGeneratedCommands);
        camera::Drawn(command, 1);
    }
};
struct ExecuteCommandsTag
{
    static void Call(PFN_vkCmdExecuteCommands original, VkCommandBuffer primary, uint32_t count, const VkCommandBuffer* secondaries)
    {
        if (!gInsideOverlay && scene_feed::vulkan_front::WatchesSubmits())
            scene_feed::vulkan_front::Executing(primary, secondaries, count);
        if (!gInsideOverlay && observer::Counting()) observer::Executed(primary, secondaries, count);
        if (!gInsideOverlay && camera::Watching()) camera::Executed(primary, secondaries, count);
        original(primary, count, secondaries);
    }
};

// vkDeviceWaitIdle synchronizes every queue of the device, the XeMFG host's layer queues included.
struct DeviceWaitIdleTag
{
    static VkResult Call(PFN_vkDeviceWaitIdle original, VkDevice device)
    {
        VkResult result = VK_SUCCESS;
        const auto held = gInsideOverlay ? scene_feed::vulkan_front::QueueHold{} : scene_feed::vulkan_front::HoldQueue(device);
        if (!gInsideOverlay && xess_vulkan::DeviceWaitIdle(device, result)) return result;
        return original(device);
    }
};
// The swap-chain entry points a taken-over chain's handle reaches. Native handles pass straight on.
struct GetSwapchainImagesTag
{
    static VkResult Call(PFN_vkGetSwapchainImagesKHR original, VkDevice device, VkSwapchainKHR swapchain,
        uint32_t* count, VkImage* images)
    {
        VkResult result = VK_SUCCESS;
        if (!gInsideOverlay && scene_feed::vulkan_front::GetImages(swapchain, count, images, result)) return result;
        if (!gInsideOverlay && xess_vulkan::GetSwapchainImages(device, swapchain, count, images, result)) return result;
        return original(device, swapchain, count, images);
    }
};
struct AcquireNextImageTag
{
    static VkResult Call(PFN_vkAcquireNextImageKHR original, VkDevice device, VkSwapchainKHR swapchain,
        uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index)
    {
        VkResult result = VK_SUCCESS;
        if (!gInsideOverlay)
        {
            if (scene_feed::vulkan_front::Acquire(swapchain, timeout, semaphore, fence, index, result)) return result;
            InternalScope internal;
            if (xess_vulkan::AcquireNextImage(device, swapchain, timeout, semaphore, fence, index, result)) return result;
        }
        return original(device, swapchain, timeout, semaphore, fence, index);
    }
};
struct AcquireNextImage2Tag
{
    static VkResult Call(PFN_vkAcquireNextImage2KHR original, VkDevice device, const VkAcquireNextImageInfoKHR* info, uint32_t* index)
    {
        VkResult result = VK_SUCCESS;
        if (!gInsideOverlay && info)
        {
            if (scene_feed::vulkan_front::Acquire(info->swapchain, info->timeout, info->semaphore, info->fence, index, result)) return result;
            InternalScope internal;
            if (xess_vulkan::AcquireNextImage(device, info->swapchain, info->timeout, info->semaphore, info->fence, index, result))
                return result;
        }
        return original(device, info, index);
    }
};
struct SetHdrMetadataTag
{
    static void Call(PFN_vkSetHdrMetadataEXT original, VkDevice device, uint32_t count,
        const VkSwapchainKHR* swapchains, const VkHdrMetadataEXT* metadata)
    {
        if (!gInsideOverlay && count && swapchains && metadata)
        {
            std::vector<VkSwapchainKHR> native;
            std::vector<VkHdrMetadataEXT> nativeMetadata;
            for (uint32_t i = 0; i < count; ++i)
                if (!scene_feed::vulkan_front::SetHdrMetadata(swapchains[i], metadata[i])
                    && !xess_vulkan::SetHdrMetadata(device, swapchains[i], &metadata[i]))
                {
                    native.push_back(swapchains[i]);
                    nativeMetadata.push_back(metadata[i]);
                }
            if (!native.empty()) original(device, uint32_t(native.size()), native.data(), nativeMetadata.data());
            return;
        }
        original(device, count, swapchains, metadata);
    }
};

PFN_vkVoidFunction Wrap(const char* name, PFN_vkVoidFunction original)
{
    if (!name || !original) return original;
    // V1.8.1: beneath universal hair's wrapper of the same entry (next), so both see to the list.
    if (strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0)
        original = reinterpret_cast<PFN_vkVoidFunction>(HookFamily<EnumerateDeviceExtensionsTag, VkResult, VkPhysicalDevice,
            const char*, uint32_t*, VkExtensionProperties*>::Bind(reinterpret_cast<void*>(original), false));
    // vkcamera.2: and the scene feed's of this one. Universal hair is asked for by default, and its wrapper took the entry alone:
    // neither the observer nor the camera's reader ever saw a command buffer begin (Enshrouded, 26 Dec 2026).
    if (strcmp(name, "vkBeginCommandBuffer") == 0 && scene_feed::live::VulkanPrepared() && scene_feed::live::Config().observeVulkan)
        original = reinterpret_cast<PFN_vkVoidFunction>(HookFamily<ObservedBeginTag, VkResult, VkCommandBuffer,
            const VkCommandBufferBeginInfo*>::Bind(reinterpret_cast<void*>(original), false));
    // vkhair.4: universal hair's entries, whatever else the overlay wraps; each passes through on devices it
    // does not convert.
    if (const auto hair = rtx_hair::vk::Wrap(name, original); hair != original) return hair;
    // vkprov.2: beside OptiScaler's own menu the provider's route wraps the instance and device lifecycle only;
    // swapchain, present, surface and semaphore entries stay the game's, as without the provider.
    if (gLifecycleOnly.load(std::memory_order_acquire) && !single_module::OverlayAllowed() && !LifecycleEntry(name))
        return original;
    // A missed destroy/import could leave a stale or replaced payload marked
    // native. Disable this route if either callable cannot be intercepted.
#define MFG_VK_SEMAPHORE_WRAP(nameLiteral, Tag, Result, ...) \
    if (strcmp(name, nameLiteral) == 0) { \
        const auto wrapped = reinterpret_cast<PFN_vkVoidFunction>( \
            HookFamily<Tag, Result, __VA_ARGS__>::Bind(reinterpret_cast<void*>(original), false)); \
        if (wrapped == original) gSemaphoreCoverage.store(false, std::memory_order_release); \
        return wrapped; }
    MFG_VK_SEMAPHORE_WRAP("vkDestroySemaphore", DestroySemaphoreTag, void, VkDevice, VkSemaphore, const VkAllocationCallbacks*)
    MFG_VK_SEMAPHORE_WRAP("vkImportSemaphoreWin32HandleKHR", ImportSemaphoreTag, VkResult, VkDevice, const VkImportSemaphoreWin32HandleInfoKHR*)
#undef MFG_VK_SEMAPHORE_WRAP
    // The V-Sync status distinguishes a missing swapchain from a missing route.
    if (strcmp(name, "vkCreateSwapchainKHR") == 0)
    {
        const auto wrapped = reinterpret_cast<PFN_vkVoidFunction>(
            HookFamily<CreateSwapchainTag, VkResult, VkDevice, const VkSwapchainCreateInfoKHR*,
                const VkAllocationCallbacks*, VkSwapchainKHR*>::Bind(reinterpret_cast<void*>(original), false));
        if (wrapped != original) vsync_control::VulkanSwapchainHookInstalled();
        if (wrapped != original) xess_vulkan::EntryWrapped("vkCreateSwapchainKHR");
        if (wrapped != original) scene_feed::vulkan_front::EntryWrapped("vkCreateSwapchainKHR");
        return wrapped;
    }
    // A taken-over chain needs every entry point its handle reaches to be ours.
    for (const char* hosted : {"vkQueuePresentKHR", "vkDestroySwapchainKHR"})
        if (strcmp(name, hosted) == 0)
        {
            const auto wrapped = strcmp(name, "vkQueuePresentKHR") == 0
                ? reinterpret_cast<PFN_vkVoidFunction>(HookFamily<PresentTag, VkResult, VkQueue, const VkPresentInfoKHR*>::Bind(
                    reinterpret_cast<void*>(original), false))
                : reinterpret_cast<PFN_vkVoidFunction>(HookFamily<DestroySwapchainTag, void, VkDevice, VkSwapchainKHR,
                    const VkAllocationCallbacks*>::Bind(reinterpret_cast<void*>(original), false));
            if (wrapped != original) xess_vulkan::EntryWrapped(hosted);
            if (wrapped != original) scene_feed::vulkan_front::EntryWrapped(hosted);
            return wrapped;
        }
#define MFG_VK_WRAP(nameLiteral, Tag, Result, ...) \
    if (strcmp(name, nameLiteral) == 0) return reinterpret_cast<PFN_vkVoidFunction>( \
        HookFamily<Tag, Result, __VA_ARGS__>::Bind(reinterpret_cast<void*>(original), false));
    MFG_VK_WRAP("vkGetInstanceProcAddr", GipaTag, PFN_vkVoidFunction, VkInstance, const char*)
    MFG_VK_WRAP("vkGetDeviceProcAddr", GdpaTag, PFN_vkVoidFunction, VkDevice, const char*)
    MFG_VK_WRAP("vkCreateInstance", CreateInstanceTag, VkResult, const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance*)
    MFG_VK_WRAP("vkEnumeratePhysicalDevices", EnumeratePhysicalTag, VkResult, VkInstance, uint32_t*, VkPhysicalDevice*)
    MFG_VK_WRAP("vkCreateDevice", CreateDeviceTag, VkResult, VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice*)
    MFG_VK_WRAP("vkGetDeviceQueue", GetQueueTag, void, VkDevice, uint32_t, uint32_t, VkQueue*)
    MFG_VK_WRAP("vkGetDeviceQueue2", GetQueue2Tag, void, VkDevice, const VkDeviceQueueInfo2*, VkQueue*)
    MFG_VK_WRAP("vkQueueSubmit", QueueSubmitTag, VkResult, VkQueue, uint32_t, const VkSubmitInfo*, VkFence)
    MFG_VK_WRAP("vkQueueSubmit2", QueueSubmit2Tag, VkResult, VkQueue, uint32_t, const VkSubmitInfo2KHR*, VkFence)
    MFG_VK_WRAP("vkQueueSubmit2KHR", QueueSubmit2Tag, VkResult, VkQueue, uint32_t, const VkSubmitInfo2KHR*, VkFence)
    MFG_VK_WRAP("vkCmdExecuteCommands", ExecuteCommandsTag, void, VkCommandBuffer, uint32_t, const VkCommandBuffer*)
    MFG_VK_WRAP("vkCreateSemaphore", CreateSemaphoreTag, VkResult, VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore*)
    MFG_VK_WRAP("vkCreateWin32SurfaceKHR", CreateSurfaceTag, VkResult, VkInstance, const VkWin32SurfaceCreateInfoKHR*, const VkAllocationCallbacks*, VkSurfaceKHR*)
    MFG_VK_WRAP("vkQueuePresentKHR", PresentTag, VkResult, VkQueue, const VkPresentInfoKHR*)
    MFG_VK_WRAP("vkDestroySwapchainKHR", DestroySwapchainTag, void, VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*)
    MFG_VK_WRAP("vkDestroyDevice", DestroyDeviceTag, void, VkDevice, const VkAllocationCallbacks*)
    MFG_VK_WRAP("vkDestroySurfaceKHR", DestroySurfaceTag, void, VkInstance, VkSurfaceKHR, const VkAllocationCallbacks*)
    MFG_VK_WRAP("vkDestroyInstance", DestroyInstanceTag, void, VkInstance, const VkAllocationCallbacks*)
    if (scene_feed::live::VulkanPrepared() && scene_feed::live::Config().observeVulkan)
    {
        MFG_VK_WRAP("vkCreateImage", ObservedCreateImageTag, VkResult, VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage*)
        MFG_VK_WRAP("vkGetDeviceImageMemoryRequirements", ObservedImageRequirementsTag, void, VkDevice, const VkDeviceImageMemoryRequirements*, VkMemoryRequirements2*)
        MFG_VK_WRAP("vkGetDeviceImageMemoryRequirementsKHR", ObservedImageRequirementsTag, void, VkDevice, const VkDeviceImageMemoryRequirements*, VkMemoryRequirements2*)
        MFG_VK_WRAP("vkDestroyImage", ObservedDestroyImageTag, void, VkDevice, VkImage, const VkAllocationCallbacks*)
        MFG_VK_WRAP("vkCreateImageView", ObservedCreateViewTag, VkResult, VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView*)
        MFG_VK_WRAP("vkDestroyImageView", ObservedDestroyViewTag, void, VkDevice, VkImageView, const VkAllocationCallbacks*)
        MFG_VK_WRAP("vkCreateRenderPass", ObservedCreatePassTag, VkResult, VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*, VkRenderPass*)
        MFG_VK_WRAP("vkCreateRenderPass2", ObservedCreatePass2Tag, VkResult, VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass*)
        MFG_VK_WRAP("vkCreateRenderPass2KHR", ObservedCreatePass2Tag, VkResult, VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass*)
        MFG_VK_WRAP("vkDestroyRenderPass", ObservedDestroyPassTag, void, VkDevice, VkRenderPass, const VkAllocationCallbacks*)
        MFG_VK_WRAP("vkCreateFramebuffer", ObservedCreateFramebufferTag, VkResult, VkDevice, const VkFramebufferCreateInfo*, const VkAllocationCallbacks*, VkFramebuffer*)
        MFG_VK_WRAP("vkDestroyFramebuffer", ObservedDestroyFramebufferTag, void, VkDevice, VkFramebuffer, const VkAllocationCallbacks*)
        MFG_VK_WRAP("vkBeginCommandBuffer", ObservedBeginTag, VkResult, VkCommandBuffer, const VkCommandBufferBeginInfo*)
        MFG_VK_WRAP("vkCmdBeginRenderPass", ObservedBeginPassTag, void, VkCommandBuffer, const VkRenderPassBeginInfo*, VkSubpassContents)
        MFG_VK_WRAP("vkCmdBeginRenderPass2", ObservedBeginPass2Tag, void, VkCommandBuffer, const VkRenderPassBeginInfo*, const VkSubpassBeginInfo*)
        MFG_VK_WRAP("vkCmdBeginRenderPass2KHR", ObservedBeginPass2Tag, void, VkCommandBuffer, const VkRenderPassBeginInfo*, const VkSubpassBeginInfo*)
        MFG_VK_WRAP("vkCmdEndRenderPass", ObservedEndPassTag, void, VkCommandBuffer)
        MFG_VK_WRAP("vkCmdEndRenderPass2", ObservedEndPass2Tag, void, VkCommandBuffer, const VkSubpassEndInfo*)
        MFG_VK_WRAP("vkCmdEndRenderPass2KHR", ObservedEndPass2Tag, void, VkCommandBuffer, const VkSubpassEndInfo*)
        MFG_VK_WRAP("vkCmdBeginRendering", ObservedBeginRenderingTag, void, VkCommandBuffer, const VkRenderingInfo*)
        MFG_VK_WRAP("vkCmdBeginRenderingKHR", ObservedBeginRenderingTag, void, VkCommandBuffer, const VkRenderingInfo*)
        MFG_VK_WRAP("vkCmdEndRendering", ObservedEndRenderingTag, void, VkCommandBuffer)
        MFG_VK_WRAP("vkCmdEndRenderingKHR", ObservedEndRenderingTag, void, VkCommandBuffer)
        MFG_VK_WRAP("vkCmdDraw", ObservedDrawTag<0>, void, VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawIndexed", ObservedDrawTag<0>, void, VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawIndirect", ObservedDrawTag<1>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawIndexedIndirect", ObservedDrawTag<1>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawIndirectCount", ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawIndirectCountKHR", ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawIndexedIndirectCount", ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawIndexedIndirectCountKHR", ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawMeshTasksEXT", ObservedDrawTag<0>, void, VkCommandBuffer, uint32_t, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawMeshTasksIndirectEXT", ObservedDrawTag<1>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawMeshTasksIndirectCountEXT", ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawMultiEXT", ObservedDrawMultiTag, void, VkCommandBuffer, uint32_t, const VkMultiDrawInfoEXT*, uint32_t, uint32_t, uint32_t)
        MFG_VK_WRAP("vkCmdDrawMultiIndexedEXT", ObservedDrawMultiIndexedTag, void, VkCommandBuffer, uint32_t, const VkMultiDrawIndexedInfoEXT*, uint32_t, uint32_t, uint32_t, const int32_t*)
        MFG_VK_WRAP("vkCmdClearAttachments", ObservedClearAttachmentsTag, void, VkCommandBuffer, uint32_t, const VkClearAttachment*, uint32_t, const VkClearRect*)
        MFG_VK_WRAP("vkCmdClearDepthStencilImage", ObservedClearDepthTag, void, VkCommandBuffer, VkImage, VkImageLayout, const VkClearDepthStencilValue*, uint32_t, const VkImageSubresourceRange*)
    }
    if (scene_feed::live::VulkanPrepared() && scene_feed::live::Config().observeVulkan
        && scene_feed::live::Config().vulkanCamera != scene_feed::live_policy::VulkanCamera::eOff)
    {
        MFG_VK_WRAP("vkMapMemory", CameraMapTag, VkResult, VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void**)
        MFG_VK_WRAP("vkUnmapMemory", CameraUnmapTag, void, VkDevice, VkDeviceMemory)
        MFG_VK_WRAP("vkFreeMemory", CameraFreeMemoryTag, void, VkDevice, VkDeviceMemory, const VkAllocationCallbacks*)
        MFG_VK_WRAP("vkCreateBuffer", CameraCreateBufferTag, VkResult, VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*, VkBuffer*)
        MFG_VK_WRAP("vkDestroyBuffer", CameraDestroyBufferTag, void, VkDevice, VkBuffer, const VkAllocationCallbacks*)
        MFG_VK_WRAP("vkBindBufferMemory", CameraBindBufferTag, VkResult, VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize)
        MFG_VK_WRAP("vkCreateDescriptorSetLayout", CameraCreateLayoutTag, VkResult, VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout*)
        MFG_VK_WRAP("vkDestroyDescriptorSetLayout", CameraDestroyLayoutTag, void, VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*)
        MFG_VK_WRAP("vkAllocateDescriptorSets", CameraAllocateSetsTag, VkResult, VkDevice, const VkDescriptorSetAllocateInfo*, VkDescriptorSet*)
        MFG_VK_WRAP("vkUpdateDescriptorSets", CameraUpdateSetsTag, void, VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t, const VkCopyDescriptorSet*)
        MFG_VK_WRAP("vkCmdBindDescriptorSets", CameraBindSetsTag, void, VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*, uint32_t, const uint32_t*)
        MFG_VK_WRAP("vkCmdPushConstants", CameraPushConstantsTag, void, VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t, const void*)
        MFG_VK_WRAP("vkCmdSetViewport", CameraViewportTag, void, VkCommandBuffer, uint32_t, uint32_t, const VkViewport*)
        MFG_VK_WRAP("vkCmdCopyBuffer", CameraCopyBufferTag, void, VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy*)
        MFG_VK_WRAP("vkCmdUpdateBuffer", CameraUpdateBufferTag, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, const void*)
        MFG_VK_WRAP("vkCmdBindDescriptorBuffersEXT", CameraDescriptorBuffersTag, void, VkCommandBuffer, uint32_t, const void*)
        MFG_VK_WRAP("vkCmdBindResourceHeapEXT", CameraDescriptorHeapTag, void, VkCommandBuffer, const void*)
        MFG_VK_WRAP("vkCmdExecuteGeneratedCommandsEXT", CameraGeneratedTag, void, VkCommandBuffer, VkBool32, const void*)
        // Under the names they had as extensions too.
#define MFG_VK_WRAP_ALSO(first, second, Tag, Result, ...) \
        MFG_VK_WRAP(first, Tag, Result, __VA_ARGS__) \
        MFG_VK_WRAP(second, Tag, Result, __VA_ARGS__)
        MFG_VK_WRAP_ALSO("vkMapMemory2", "vkMapMemory2KHR", CameraMap2Tag, VkResult, VkDevice, const VkMemoryMapInfo*, void**)
        MFG_VK_WRAP_ALSO("vkUnmapMemory2", "vkUnmapMemory2KHR", CameraUnmap2Tag, VkResult, VkDevice, const VkMemoryUnmapInfo*)
        MFG_VK_WRAP_ALSO("vkBindBufferMemory2", "vkBindBufferMemory2KHR", CameraBindBuffer2Tag, VkResult, VkDevice, uint32_t, const VkBindBufferMemoryInfo*)
        MFG_VK_WRAP_ALSO("vkGetBufferDeviceAddress", "vkGetBufferDeviceAddressKHR", CameraBufferAddressTag, VkDeviceAddress, VkDevice, const VkBufferDeviceAddressInfo*)
        MFG_VK_WRAP("vkGetBufferDeviceAddressEXT", CameraBufferAddressTag, VkDeviceAddress, VkDevice, const VkBufferDeviceAddressInfo*)
        MFG_VK_WRAP_ALSO("vkCreateDescriptorUpdateTemplate", "vkCreateDescriptorUpdateTemplateKHR", CameraCreateTemplateTag, VkResult, VkDevice, const VkDescriptorUpdateTemplateCreateInfo*, const VkAllocationCallbacks*, VkDescriptorUpdateTemplate*)
        MFG_VK_WRAP_ALSO("vkDestroyDescriptorUpdateTemplate", "vkDestroyDescriptorUpdateTemplateKHR", CameraDestroyTemplateTag, void, VkDevice, VkDescriptorUpdateTemplate, const VkAllocationCallbacks*)
        MFG_VK_WRAP_ALSO("vkUpdateDescriptorSetWithTemplate", "vkUpdateDescriptorSetWithTemplateKHR", CameraUpdateByTemplateTag, void, VkDevice, VkDescriptorSet, VkDescriptorUpdateTemplate, const void*)
        MFG_VK_WRAP_ALSO("vkCmdBindDescriptorSets2", "vkCmdBindDescriptorSets2KHR", CameraBindSets2Tag, void, VkCommandBuffer, const VkBindDescriptorSetsInfo*)
        MFG_VK_WRAP_ALSO("vkCmdPushConstants2", "vkCmdPushConstants2KHR", CameraPushConstants2Tag, void, VkCommandBuffer, const VkPushConstantsInfo*)
        MFG_VK_WRAP_ALSO("vkCmdPushDescriptorSet", "vkCmdPushDescriptorSetKHR", CameraPushSetTag, void, VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t, const VkWriteDescriptorSet*)
        MFG_VK_WRAP_ALSO("vkCmdPushDescriptorSet2", "vkCmdPushDescriptorSet2KHR", CameraPushSet2Tag, void, VkCommandBuffer, const VkPushDescriptorSetInfo*)
        MFG_VK_WRAP_ALSO("vkCmdPushDescriptorSetWithTemplate", "vkCmdPushDescriptorSetWithTemplateKHR", CameraPushByTemplateTag, void, VkCommandBuffer, VkDescriptorUpdateTemplate, VkPipelineLayout, uint32_t, const void*)
        MFG_VK_WRAP_ALSO("vkCmdPushDescriptorSetWithTemplate2", "vkCmdPushDescriptorSetWithTemplate2KHR", CameraPushByTemplate2Tag, void, VkCommandBuffer, const VkPushDescriptorSetWithTemplateInfo*)
        MFG_VK_WRAP_ALSO("vkCmdSetViewportWithCount", "vkCmdSetViewportWithCountEXT", CameraViewportsTag, void, VkCommandBuffer, uint32_t, const VkViewport*)
        MFG_VK_WRAP_ALSO("vkCmdCopyBuffer2", "vkCmdCopyBuffer2KHR", CameraCopyBuffer2Tag, void, VkCommandBuffer, const VkCopyBufferInfo2KHR*)
#undef MFG_VK_WRAP_ALSO
    }
#define MFG_VK_HOST_WRAP(nameLiteral, Tag, Result, ...) \
    if (strcmp(name, nameLiteral) == 0) { \
        const auto wrapped = reinterpret_cast<PFN_vkVoidFunction>( \
            HookFamily<Tag, Result, __VA_ARGS__>::Bind(reinterpret_cast<void*>(original), false)); \
        if (wrapped != original) xess_vulkan::EntryWrapped(nameLiteral); \
        if (wrapped != original) scene_feed::vulkan_front::EntryWrapped(nameLiteral); \
        return wrapped; }
    MFG_VK_HOST_WRAP("vkGetSwapchainImagesKHR", GetSwapchainImagesTag, VkResult, VkDevice, VkSwapchainKHR, uint32_t*, VkImage*)
    MFG_VK_HOST_WRAP("vkAcquireNextImageKHR", AcquireNextImageTag, VkResult, VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*)
    MFG_VK_HOST_WRAP("vkAcquireNextImage2KHR", AcquireNextImage2Tag, VkResult, VkDevice, const VkAcquireNextImageInfoKHR*, uint32_t*)
    MFG_VK_HOST_WRAP("vkSetHdrMetadataEXT", SetHdrMetadataTag, void, VkDevice, uint32_t, const VkSwapchainKHR*, const VkHdrMetadataEXT*)
    MFG_VK_HOST_WRAP("vkDeviceWaitIdle", DeviceWaitIdleTag, VkResult, VkDevice)
#undef MFG_VK_HOST_WRAP
#undef MFG_VK_WRAP
    return original;
}
}

bool AnySession() noexcept
{
    std::lock_guard lock(gRegistryMutex);
    return !gSwapchains.empty();
}

FARPROC Resolve(HMODULE module, LPCSTR name, FARPROC original) noexcept
{
    if (!name || reinterpret_cast<uintptr_t>(name) <= 0xFFFFu || !original
        || name[0] != 'v' || name[1] != 'k') return original;
    // Establish the public loader ABI in its exact image. All downstream
    // layer/driver functions still come from that loader's GIPA/GDPA chain.
    // Bind(false) pins each returned callable and never changes its code.
    // Renderers may resolve Vulkan from engine threads with small stacks.
    std::unique_ptr<wchar_t[]> path(new(std::nothrow) wchar_t[32768]);
    if (!path) return original;
    const DWORD length = module ? GetModuleFileNameW(module, path.get(), 32768) : 0;
    if (!length || length >= 32768) return original;
    const wchar_t* leaf = wcsrchr(path.get(), L'\\');
    if (_wcsicmp(leaf ? leaf+1 : path.get(), L"vulkan-1.dll")
        || !slots::ImageEntry(module, reinterpret_cast<void*>(original))
        || GetProcAddress(module,name)!=original) return original;
    for (const char* symbol : {"vkGetInstanceProcAddr", "vkGetDeviceProcAddr",
            "vkCreateInstance", "vkEnumeratePhysicalDevices", "vkCreateDevice"})
        if (!slots::ImageEntry(module, reinterpret_cast<void*>(GetProcAddress(module, symbol))))
            return original;
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(original), &pinned) || pinned != module) return original;
    auto loader = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
    auto expected = static_cast<PFN_vkGetInstanceProcAddr>(nullptr);
    if (!gLoaderGipa.compare_exchange_strong(expected, loader, std::memory_order_acq_rel)
        && expected != loader) return original; // Never mix loader ownership.
    const auto wrapped = reinterpret_cast<FARPROC>(Wrap(name, reinterpret_cast<PFN_vkVoidFunction>(original)));
    if (wrapped != original) gVulkanHooked.store(true, std::memory_order_release);
    return wrapped;
}

FARPROC ResolveLifecycle(HMODULE module, LPCSTR name, FARPROC original) noexcept
{
    if (!name || reinterpret_cast<uintptr_t>(name) <= 0xFFFFu || !original || !LifecycleEntry(name)
        || !xess_vulkan_provider::ShimInstalled()) return original;
    gLifecycleOnly.store(true, std::memory_order_release);
    const FARPROC wrapped = Resolve(module, name, original);
    if (wrapped != original && !gLifecycleLogged.exchange(true, std::memory_order_acq_rel))
        single_module::Log(L"MFG_PROXY_UI Vulkan instance and device entries wrapped for the XeMFG DLSS-G provider "
                           L"beside OptiScaler's menu (no RTXMFG Vulkan overlay)");
    return wrapped;
}
}
