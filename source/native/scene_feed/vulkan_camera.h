#pragma once
// SceneFeed live: the camera of a Vulkan game, read where its draws into the scene's depth find it (V1.8.2, vkcamera.1).
//
// A game hands its shaders constants in several ways. All of these are followed, and what a scene draw has bound in any of
// them is searched for a camera (vulkan_camera_policy.h):
//   - uniform and storage buffers in descriptor sets, with and without dynamic offsets, written one by one or through a
//     template, or pushed with the draw;
//   - push constants, and buffers named by an address in them;
//   - each of those buffers in memory the game mapped, or in the card's own memory, filled by a copy from mapped memory or
//     with the values in the command itself.
// Constants a shader works out on the card are in no memory the CPU sees, and descriptor buffers and heaps are not followed;
// a game that uses those is named in the log (Unread).
//
// What a draw has bound is only noted as it is recorded. It is read when the game submits the command buffer, before the
// call goes on: by then the game has written it, and it may not be written again before the card is done. The scene of a
// frame is submitted before the upscaler's call, so what was read since the last call is that call's frame, however far the
// game runs ahead. Several places can hold something shaped like a camera (last frame's, another view's). The one whose
// jitter is the one the game hands its upscaler, frame after frame, is the camera. Without an upscaler's call the one most
// of the scene is drawn with is taken, and nothing has proven it.
//
// The game's own calls go on unchanged. [SceneFeed] VulkanCamera, off by default: log reads it and says what it found; 1 hands
// it to the feed too, where live_policy::CameraTrust asks the game's own vectors about it; 0 reads nothing.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <Windows.h>
#include <vulkan/vulkan.h>
#include "scene_feed/vulkan_newer.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace scene_feed::vulkan_camera
{
// The device whose memory and descriptors are followed, from its creation to its end. One at a time: the game's renderer.
// `hand`: the feed is given the camera, and not only the log.
void Open(VkDevice device, bool hand) noexcept;
void Close(VkDevice device) noexcept;

namespace detail { extern std::atomic<bool> open, watching; }
inline bool Follows() noexcept { return detail::open.load(std::memory_order_relaxed); }
// Commands matter now: a chain of the front's was presented.
inline bool Watching() noexcept { return detail::watching.load(std::memory_order_relaxed); }

// ---- memory. Unmapped, before the game's own call: nothing reads there any more once it returned.
void Mapped(VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void* data) noexcept;
void Unmapped(VkDeviceMemory memory) noexcept;
void BufferCreated(const VkBufferCreateInfo& info, VkBuffer buffer) noexcept;
void BufferBound(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) noexcept;
void BufferAddress(VkBuffer buffer, VkDeviceAddress address) noexcept;
void BufferDestroyed(VkBuffer buffer) noexcept;

// ---- descriptors
void LayoutCreated(const VkDescriptorSetLayoutCreateInfo& info, VkDescriptorSetLayout layout) noexcept;
void LayoutDestroyed(VkDescriptorSetLayout layout) noexcept;
void SetsAllocated(const VkDescriptorSetAllocateInfo& info, const VkDescriptorSet* sets) noexcept;
void SetsWritten(uint32_t writes, const VkWriteDescriptorSet* write, uint32_t copies, const VkCopyDescriptorSet* copy) noexcept;
void TemplateCreated(const VkDescriptorUpdateTemplateCreateInfo& info, VkDescriptorUpdateTemplate made) noexcept;
void TemplateDestroyed(VkDescriptorUpdateTemplate gone) noexcept;
void SetWritten(VkDescriptorSet set, VkDescriptorUpdateTemplate by, const void* data) noexcept;

// ---- recording, on the thread that records the command buffer
void Begun(VkCommandBuffer command, const VkCommandBufferBeginInfo* info) noexcept;
void SetsBound(VkCommandBuffer command, bool compute, uint32_t first, uint32_t count, const VkDescriptorSet* sets, uint32_t offsets, const uint32_t* offset) noexcept;
void SetPushed(VkCommandBuffer command, uint32_t set, uint32_t writes, const VkWriteDescriptorSet* write) noexcept;
void SetPushed(VkCommandBuffer command, uint32_t set, VkDescriptorUpdateTemplate by, const void* data) noexcept;
void Pushed(VkCommandBuffer command, uint32_t offset, uint32_t size, const void* values) noexcept;
void ViewportSet(VkCommandBuffer command, const VkViewport& viewport) noexcept;
// `depth`: the image the pass draws its depth into, null for none.
void PassBegins(VkCommandBuffer command, VkImage depth, uint32_t width, uint32_t height) noexcept;
void PassEnds(VkCommandBuffer command) noexcept;
void Drawn(VkCommandBuffer command, uint32_t draws) noexcept;
void Copied(VkCommandBuffer command, VkBuffer from, VkBuffer to, uint32_t count, const VkBufferCopy* regions) noexcept;
void Updated(VkCommandBuffer command, VkBuffer to, VkDeviceSize offset, VkDeviceSize size, const void* data) noexcept;
void Executed(VkCommandBuffer primary, const VkCommandBuffer* secondaries, uint32_t count) noexcept;
// A way of handing constants or draws over that is not followed. For the log.
enum class Way : uint32_t { eDescriptorBuffer = 0, eDescriptorHeap = 1, eGeneratedCommands = 2 };
void Unread(Way way) noexcept;

// The game's upscaler was called on this command buffer, or (`upscaler` false) the observer copied the scene's depth on it.
// `serial`: the copy's, by which Of finds the frame's camera.
struct Call
{
    bool upscaler = false;
    VkImage depth = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;     // the rendered part
    float jitterX = 0.0f, jitterY = 0.0f;
    bool reset = false;
};
void Called(VkCommandBuffer command, uint64_t serial, const Call& call) noexcept;

// Before the game's own submission goes on.
void Submitted(const VkCommandBuffer* commands, uint32_t count) noexcept;
// The present. `fed`: an upscaler call of the game's gave this frame its inputs.
void Present(uint32_t width, uint32_t height, bool fed) noexcept;

// A frame's camera, y running as the depth is stored (live::SceneCapture::gameCameraStored).
struct Frame
{
    bool motionKnown = false;           // ClipToPrevClip, live::FeedFrame::camera's form
    float motion[11]{};
    bool turnKnown = false;
    float turn[3]{};
    float lens[2]{};
    bool placed = false;                // the matrix says where the eye is, and not only how it turned
    double viewProjection[16]{};
    bool proven = false;                // by the upscaler's jitter
};
// The camera of the frame whose inputs were copied as `serial`.
bool Of(uint64_t serial, Frame& out) noexcept;
bool Hands() noexcept;
void Describe(char* text, size_t count) noexcept;
}
