// V1.8.2: a made-up Vulkan game hands its camera over in every way the reader follows (source/native/scene_feed/
// vulkan_camera.cpp). Its handles are numbers and its memory is this process's own: no Vulkan device, no graphics card.
// Built with the Vulkan headers and source/native on the include path. Exit code 0 when everything passed.
#include "scene_feed/vulkan_camera.h"
#include "vulkan_camera_truth.h"
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

namespace
{
int gFailures = 0;
bool gShow = false;
std::vector<std::wstring> gLog;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d (%s): %s\n", __LINE__, gCase, #condition); ++gFailures; } } while (false)
const char* gCase = "";
}
namespace scene_feed::bridge
{
void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[1000]{};
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(line, std::size(line), _TRUNCATE, format, arguments);
    va_end(arguments);
    gLog.push_back(line);
    if (gShow) std::printf("    %ls\n", line);
}
}

namespace
{
namespace camera = scene_feed::vulkan_camera;
template<typename Handle> Handle H(uintptr_t value) noexcept { return reinterpret_cast<Handle>(value); }
const VkDevice kDevice = H<VkDevice>(0x10);
const VkCommandBuffer kCommands = H<VkCommandBuffer>(0x100), kSecondary = H<VkCommandBuffer>(0x101), kUploads = H<VkCommandBuffer>(0x102);
const VkImage kDepth = H<VkImage>(0x200), kShadow = H<VkImage>(0x201);
const VkBuffer kRing = H<VkBuffer>(0x300), kStaging = H<VkBuffer>(0x301), kOwn = H<VkBuffer>(0x302);
const VkDeviceMemory kRingMemory = H<VkDeviceMemory>(0x400), kStagingMemory = H<VkDeviceMemory>(0x401), kOwnMemory = H<VkDeviceMemory>(0x402);
const VkDescriptorSetLayout kLayout = H<VkDescriptorSetLayout>(0x500);
const VkDescriptorUpdateTemplate kTemplate = H<VkDescriptorUpdateTemplate>(0x600);
VkDescriptorSet Set(uint32_t index) noexcept { return H<VkDescriptorSet>(0x1000 + index); }

constexpr uint32_t kMemory = 1u << 20;
std::vector<uint8_t> gRing, gStaging;
uint32_t gRingAt = 0;

void Buffer(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize at, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = kMemory - 4096;
    info.usage = usage;
    camera::BufferCreated(info, buffer);
    camera::BufferBound(buffer, memory, at);
}
void Start(const char* name)
{
    gCase = name;
    gLog.clear();
    gRing.assign(kMemory, 0);
    gStaging.assign(kMemory, 0);
    gRingAt = 0;
    camera::Close(kDevice);
    camera::Open(kDevice, true);
    camera::Mapped(kRingMemory, 0, VK_WHOLE_SIZE, gRing.data());
    camera::Mapped(kStagingMemory, 0, kMemory, gStaging.data());
    // The ring's buffer does not start where its memory does.
    Buffer(kRing, kRingMemory, 4096, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    Buffer(kStaging, kStagingMemory, 0, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    Buffer(kOwn, kOwnMemory, 0, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    camera::Present(3840, 2160, true);
}
// A slice of the ring with these values in it; its offset in the buffer.
uint32_t Slice(const void* data, uint32_t bytes)
{
    if (gRingAt + 4096 > kMemory - 8192) gRingAt = 0;
    const uint32_t at = gRingAt;
    std::memcpy(gRing.data() + 4096 + at, data, bytes);
    gRingAt += (bytes + 255u) & ~255u;
    return at;
}
void Write(VkDescriptorSet set, uint32_t binding, VkDescriptorType type, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize range)
{
    const VkDescriptorBufferInfo info{buffer, offset, range};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = binding;
    write.descriptorCount = 1;
    write.descriptorType = type;
    write.pBufferInfo = &info;
    camera::SetsWritten(1, &write, 0, nullptr);
}
void Bind(VkCommandBuffer command, uint32_t first, VkDescriptorSet set, std::initializer_list<uint32_t> offsets = {})
{
    camera::SetsBound(command, false, first, 1, &set, uint32_t(offsets.size()), offsets.size() ? offsets.begin() : nullptr);
}
bool gBeginSeen = true;
void Begin(VkCommandBuffer command, float height = float(truth::kHeight))
{
    const VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (gBeginSeen) camera::Begun(command, &info);
    camera::ViewportSet(command, {0.0f, 0.0f, float(truth::kWidth), height, 0.0f, 1.0f});
}
void Pass(VkCommandBuffer command) { camera::PassBegins(command, kDepth, truth::kWidth, truth::kHeight); }

struct Frames
{
    truth::Camera now, before;
    uint64_t serial = 0;
    uint32_t answers = 0, proven = 0;
    double worst = 0.0;
    camera::Frame last;
};
// `record`: everything of the frame up to the upscaler's call, on kCommands.
template<typename Record> Frames Run(uint32_t count, Record&& record)
{
    Frames frames;
    for (uint32_t frame = 0; frame < count; ++frame)
    {
        frames.before = frames.now;
        frames.now = truth::Step(frames.before, frame);
        record(frames, frame);
        ++frames.serial;
        camera::Called(kCommands, frames.serial, {true, kDepth, truth::kWidth, truth::kHeight, frames.now.jitterX, -frames.now.jitterY, false});
        camera::Submitted(&kCommands, 1);
        if (camera::Frame answer; camera::Of(frames.serial, answer))
        {
            ++frames.answers;
            frames.proven += answer.proven ? 1u : 0u;
            if (answer.motionKnown) frames.worst = (std::max)(frames.worst, truth::MotionError(frames.before, frames.now, answer.motion));
            frames.last = answer;
        }
        camera::Present(3840, 2160, true);
    }
    return frames;
}
void Expect(const Frames& frames, uint32_t least, double worst = 0.05)
{
    CHECK(frames.answers >= least);
    CHECK(frames.proven == frames.answers);
    CHECK(frames.last.motionKnown && frames.last.turnKnown && frames.last.placed);
    CHECK(frames.worst < worst);
    std::printf("%-34s answers %u, motion at most %.4f px off\n", gCase, frames.answers, frames.worst);
}

// ---- Enshrouded's way: a slice of a ring a pass, in a uniform buffer written into a set. With a shadow pass at the same
// binding, and the game's own motion matrix in a compute pass.
void TestUniform()
{
    Start("uniform buffer");
    const Frames frames = Run(700, [](Frames& f, uint32_t frame) {
        Begin(kCommands);
        // Another block at the very binding, for another depth image.
        truth::Camera light = f.now;
        light.yaw = 2.0;
        const truth::Block shadow = truth::GBufferBlock(light, light);
        Write(Set(frame % 8), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(shadow.data(), 1024), 1024);
        camera::PassBegins(kCommands, kShadow, 4096, 4096);
        Bind(kCommands, 1, Set(frame % 8));
        camera::Drawn(kCommands, 900);
        camera::PassEnds(kCommands);
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        Write(Set(20 + frame % 8), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Pass(kCommands);
        Bind(kCommands, 1, Set(20 + frame % 8));
        for (int draw = 0; draw < 40; ++draw) camera::Drawn(kCommands, 1);
        camera::PassEnds(kCommands);
        const auto own = truth::ReprojectionBlock(f.before, f.now, false);
        Write(Set(40 + frame % 8), 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(own.data(), 80), 80);
        const VkDescriptorSet compute = Set(40 + frame % 8);
        camera::SetsBound(kCommands, true, 0, 1, &compute, 0, nullptr);
    });
    Expect(frames, 640);
    bool compared = false;
    for (const std::wstring& line : gLog) compared = compared || line.find(L"against the game's own matrix in") != std::wstring::npos;
    CHECK(compared);
    char text[160];
    camera::Describe(text, sizeof(text));
    CHECK(std::string(text).find("camera=proven") == 0);
}
// ---- the offset of the slice is given at the bind, among another binding's, which the layout lists the other way about.
void TestDynamic()
{
    Start("dynamic offsets");
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 5;
    bindings[1].binding = 2;
    for (auto& binding : bindings) { binding.descriptorCount = 1; binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; }
    VkDescriptorSetLayoutCreateInfo layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout.bindingCount = 2;
    layout.pBindings = bindings;
    camera::LayoutCreated(layout, kLayout);
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &kLayout;
    const VkDescriptorSet set = Set(1);
    camera::SetsAllocated(allocate, &set);
    Write(set, 5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kRing, 0, 1024);
    Write(set, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kRing, 0, 256);
    const Frames frames = Run(80, [&](Frames& f, uint32_t) {
        Begin(kCommands);
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        const uint32_t view = Slice(block.data(), 1024);
        Pass(kCommands);
        for (uint32_t object = 0; object < 30; ++object)
        {
            float own[64]{};
            own[0] = own[5] = own[10] = own[15] = 1.0f + float(object);
            Bind(kCommands, 0, set, {Slice(own, sizeof(own)), view});     // binding 2's first
            camera::Drawn(kCommands, 1);
        }
        camera::PassEnds(kCommands);
    });
    Expect(frames, 50);
}
void TestStorage()
{
    Start("storage buffer");
    const Frames frames = Run(80, [](Frames& f, uint32_t) {
        Begin(kCommands);
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        Write(Set(1), 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kRing, Slice(block.data(), 1024), VK_WHOLE_SIZE);
        Pass(kCommands);
        Bind(kCommands, 0, Set(1));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
    });
    Expect(frames, 50);
}
// The product by columns, the usual GLSL way, and nothing exact beside it: near the world's origin.
void Near(truth::Camera& camera) { camera.eye[0] -= 5190.0; camera.eye[2] -= 6880.0; camera.eye[1] -= 400.0; }
void TestPush()
{
    Start("push constants");
    const Frames frames = Run(80, [](Frames& f, uint32_t frame) {
        if (!frame) { Near(f.now); Near(f.before); }
        Begin(kCommands);
        double m[16];
        truth::Matrix(f.now, true, true, true, m);
        float values[20]{};
        truth::Put(values, m, true);
        Pass(kCommands);
        for (uint32_t draw = 0; draw < 200; ++draw)
        {
            const uint32_t material = draw;
            if (!draw) camera::Pushed(kCommands, 0, 64, values);
            camera::Pushed(kCommands, 64, 4, &material);
            camera::Drawn(kCommands, 1);
        }
        camera::PassEnds(kCommands);
    });
    Expect(frames, 50, 0.2);
}
void TestAddress()
{
    Start("address in the push constants");
    constexpr VkDeviceAddress base = 0x7000000000ull;
    camera::BufferAddress(kRing, base);
    const Frames frames = Run(80, [](Frames& f, uint32_t) {
        Begin(kCommands);
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        const VkDeviceAddress addresses[2] = {0x1234ull, base + Slice(block.data(), 1024)};
        camera::Pushed(kCommands, 0, sizeof(addresses), addresses);
        Pass(kCommands);
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
    });
    Expect(frames, 50);
}
// ---- a uniform buffer in the card's own memory, filled by a copy on a command buffer of its own. While the camera stands
// still the game copies nothing, and writes its staging memory for other things.
void TestCopied(bool update)
{
    Start(update ? "values in the command itself" : "copied to the card");
    Write(Set(1), 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kOwn, 2048, 1024);
    const Frames frames = Run(120, [&](Frames& f, uint32_t frame) {
        const bool still = frame >= 60 && frame < 64;
        if (still) f.now = f.before;
        Begin(kUploads);
        if (!still)
        {
            const truth::Block block = truth::GBufferBlock(f.now, f.before);
            if (update) camera::Updated(kUploads, kOwn, 2048, 1024, block.data());
            else
            {
                std::memcpy(gStaging.data() + 512, block.data(), 1024);
                const VkBufferCopy region{0, 1536, 4096};       // more than the block, as one copy of many
                camera::Copied(kUploads, kStaging, kOwn, 1, &region);
            }
        }
        else std::memset(gStaging.data(), 0xCD, 8192);
        camera::Submitted(&kUploads, 1);
        Begin(kCommands);
        Pass(kCommands);
        Bind(kCommands, 2, Set(1));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
    });
    Expect(frames, 80);
}
void TestTemplate(bool pushed)
{
    Start(pushed ? "pushed through a template" : "written through a template");
    VkDescriptorUpdateTemplateEntry entries[2]{};
    entries[0] = {1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0, 0};
    entries[1] = {6, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64, 0};
    VkDescriptorUpdateTemplateCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO};
    info.descriptorUpdateEntryCount = 2;
    info.pDescriptorUpdateEntries = entries;
    info.templateType = pushed ? VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR : VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
    info.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    camera::TemplateCreated(info, kTemplate);
    const Frames frames = Run(80, [&](Frames& f, uint32_t) {
        Begin(kCommands);
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        uint8_t data[128]{};
        const VkDescriptorBufferInfo buffer{kRing, Slice(block.data(), 1024), 1024};
        std::memcpy(data + 64, &buffer, sizeof(buffer));
        if (!pushed) camera::SetWritten(Set(3), kTemplate, data);
        Pass(kCommands);
        if (pushed) camera::SetPushed(kCommands, 0, kTemplate, data);
        else Bind(kCommands, 0, Set(3));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
    });
    Expect(frames, 50);
}
// ---- a matrix for each object passes for a camera; the scene's own is in a uniform buffer, and last frame's is bound
// where more is drawn.
void TestTraps()
{
    Start("objects, and last frame's camera");
    const Frames frames = Run(200, [](Frames& f, uint32_t) {
        Begin(kCommands);
        double m[16];
        truth::Matrix(f.before, true, true, true, m);
        float last[16];
        truth::Put(last, m);
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        Write(Set(1), 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(last, sizeof(last)), 64);
        Write(Set(1), 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Write(Set(2), 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(last, sizeof(last)), 64);
        Pass(kCommands);
        Bind(kCommands, 0, Set(1));
        for (uint32_t object = 0; object < 20; ++object)
        {
            truth::Camera own = f.now;
            own.eye[0] -= object * 7.0;
            own.yaw += object * 0.3;
            truth::Matrix(own, true, true, true, m);
            float values[16];
            truth::Put(values, m);
            camera::Pushed(kCommands, 0, 64, values);
            camera::Drawn(kCommands, 5);
        }
        Bind(kCommands, 0, Set(2));
        camera::Drawn(kCommands, 500);
        camera::PassEnds(kCommands);
    });
    Expect(frames, 100);
}
void TestSecondary()
{
    Start("secondary command buffer");
    const Frames frames = Run(80, [](Frames& f, uint32_t) {
        VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        info.flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
        camera::Begun(kSecondary, &info);
        camera::ViewportSet(kSecondary, {0.0f, 0.0f, float(truth::kWidth), float(truth::kHeight), 0.0f, 1.0f});
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        Write(Set(1), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Bind(kSecondary, 1, Set(1));
        camera::Drawn(kSecondary, 100);
        Begin(kCommands);
        Pass(kCommands);
        camera::Executed(kCommands, &kSecondary, 1);
        camera::PassEnds(kCommands);
    });
    Expect(frames, 50);
}
// ---- a viewport of negative height, a game that draws no jitter, and one without an upscaler.
void TestDirectionAndProof()
{
    Start("viewport turned over");
    Expect(Run(80, [](Frames& f, uint32_t) {
        Begin(kCommands, -float(truth::kHeight));
        const truth::Block block = truth::GBufferBlock(f.now, f.before, false);
        Write(Set(1), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Pass(kCommands);
        Bind(kCommands, 1, Set(1));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
    }), 50);

    Start("no jitter in the matrix");
    const Frames still = Run(420, [](Frames& f, uint32_t) {
        Begin(kCommands);
        truth::Camera now = f.now, before = f.before;
        now.jitterX = now.jitterY = before.jitterX = before.jitterY = 0.0f;
        const truth::Block block = truth::GBufferBlock(now, before);
        Write(Set(1), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Pass(kCommands);
        Bind(kCommands, 1, Set(1));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
    });
    CHECK(still.answers >= 100 && !still.proven && still.worst < 0.05);

    Start("no upscaler");
    truth::Camera now, before;
    uint32_t answers = 0;
    double worst = 0.0;
    for (uint32_t frame = 0; frame < 300; ++frame)
    {
        before = now;
        now = truth::Step(before, frame);
        now.jitterX = now.jitterY = 0.0f;
        Begin(kCommands);
        const truth::Block block = truth::GBufferBlock(now, before);
        Write(Set(1), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Pass(kCommands);
        Bind(kCommands, 1, Set(1));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
        camera::Called(kCommands, 1000 + frame, {false, kDepth, truth::kWidth, truth::kHeight, 0.0f, 0.0f, false});
        camera::Submitted(&kCommands, 1);
        if (camera::Frame answer; camera::Of(1000 + frame, answer))
        {
            ++answers;
            CHECK(!answer.proven);
            if (answer.motionKnown) worst = (std::max)(worst, truth::MotionError(before, now, answer.motion));
        }
        camera::Present(3840, 2160, false);
    }
    CHECK(answers >= 80 && worst < 0.05);
    std::printf("%-34s answers %u, motion at most %.4f px off\n", gCase, answers, worst);
}
// ---- Enshrouded, 26 Dec 2026: another part of the mod took vkBeginCommandBuffer for itself. A command buffer's old frames may
// not be run through again with it.
void TestBeginUnseen()
{
    Start("a begin that is not seen");
    gBeginSeen = false;
    const Frames frames = Run(300, [](Frames& f, uint32_t frame) {
        Begin(kCommands);
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        Write(Set(frame % 3), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Pass(kCommands);
        Bind(kCommands, 1, Set(frame % 3));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
    });
    gBeginSeen = true;
    Expect(frames, 280);
    char text[160];
    camera::Describe(text, sizeof(text));
    unsigned same = 0, asked = 0;
    const char* const at = std::strstr(text, "jitter=");
    CHECK(at && sscanf_s(at, "jitter=%u/%u", &same, &asked) == 2 && same == asked && asked > 200 && asked <= 300);
}
// ---- the game writes the exact place only once it has loaded, and has other numbers there for a few frames.
void TestExactLater()
{
    Start("exact place written later");
    const Frames frames = Run(300, [](Frames& f, uint32_t frame) {
        if (frame == 200) f.worst = 0.0;
        Begin(kCommands);
        truth::Block block = truth::GBufferBlock(f.now, f.before);
        if (frame < 100) for (int k = 0; k < 8; ++k) block[size_t(204 + k)] = 0.0f;
        if (frame >= 180 && frame < 186) for (int k = 0; k < 8; ++k) block[size_t(204 + k)] = 1.0f;
        Write(Set(1), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Pass(kCommands);
        Bind(kCommands, 1, Set(1));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
    });
    Expect(frames, 270);
    bool found = false, left = false;
    for (const std::wstring& line : gLog)
    {
        found = found || line.find(L"its block has the exact place now") != std::wstring::npos;
        left = left || line.find(L"left out") != std::wstring::npos;
    }
    CHECK(found && !left);
}
// ---- nothing of the game's is read once it is gone.
void TestGone()
{
    Start("memory taken back");
    uint32_t after = 0;
    const Frames frames = Run(120, [&](Frames& f, uint32_t frame) {
        Begin(kCommands);
        const truth::Block block = truth::GBufferBlock(f.now, f.before);
        Write(Set(1), 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kRing, Slice(block.data(), 1024), 1024);
        Pass(kCommands);
        Bind(kCommands, 1, Set(1));
        camera::Drawn(kCommands, 100);
        camera::PassEnds(kCommands);
        if (frame == 80) camera::Unmapped(kRingMemory);
        if (frame == 100) camera::BufferDestroyed(kRing);
        after += frame > 80 ? 1u : 0u;
    });
    CHECK(frames.answers >= 30 && frames.answers <= 80 && after == 39);
    camera::Close(kDevice);
    camera::Frame gone;
    CHECK(!camera::Of(frames.serial, gone) && !camera::Follows() && !camera::Watching());
}
}

int main(int count, char** arguments)
{
    gShow = count > 1 && !std::strcmp(arguments[1], "--log");
    TestUniform();
    TestDynamic();
    TestStorage();
    TestPush();
    TestAddress();
    TestCopied(false);
    TestCopied(true);
    TestTemplate(false);
    TestTemplate(true);
    TestTraps();
    TestSecondary();
    TestDirectionAndProof();
    TestBeginUnseen();
    TestExactLater();
    TestGone();
    if (gFailures) std::printf("%d failed\n", gFailures);
    else std::printf("all passed\n");
    return gFailures ? 1 : 0;
}
