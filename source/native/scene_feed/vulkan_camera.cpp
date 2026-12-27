// SceneFeed live: the camera of a Vulkan game (vulkan_camera.h).
#include "scene_feed/vulkan_camera.h"
#include "scene_feed/vulkan_camera_policy.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>
#include <smmintrin.h>

namespace scene_feed::bridge { void Log(const wchar_t* format, ...) noexcept; }   // bridge_back.h

namespace scene_feed::vulkan_camera
{
namespace detail { std::atomic<bool> open{false}, watching{false}; }
namespace
{
using bridge::Log;
std::atomic<VkDevice> gDevice{VK_NULL_HANDLE};
std::atomic<bool> gHands{false};

// ---------------------------------------------------------------- the game's memory and buffers
struct Buffer
{
    VkDeviceSize size = 0;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize at = 0;                // in the memory
    VkDeviceAddress address = 0;
};
struct Mapping
{
    const uint8_t* data = nullptr;
    VkDeviceSize offset = 0, size = 0;  // size: VK_WHOLE_SIZE for the rest
};
std::shared_mutex gMemory;              // these three; held while mapped memory is read, so an unmap waits for it
std::unordered_map<VkBuffer, Buffer> gBuffers;
std::unordered_map<VkDeviceMemory, Mapping> gMappings;
std::map<VkDeviceAddress, VkBuffer> gAddresses;

// Out of memory that may be the card's own, seen through the bus and never cached: plain loads fetch a few bytes each time,
// streaming ones a whole line. The fence is for a line that was fetched before the game wrote it again.
bool CopyGuarded(void* to, const void* from, size_t bytes) noexcept
{
    __try
    {
        auto* out = static_cast<uint8_t*>(to);
        auto* in = static_cast<const uint8_t*>(from);
        if (!(reinterpret_cast<uintptr_t>(in) & 15u))
        {
            _mm_mfence();
            for (; bytes >= 16; bytes -= 16, in += 16, out += 16)
                _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(in))));
        }
        std::memcpy(out, in, bytes);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
    return true;
}

// Up to `most` bytes of a buffer from `offset` on as the CPU sees them. 0: the game has not mapped that part of it.
uint32_t ReadMapped(VkBuffer buffer, VkDeviceSize offset, uint32_t most, void* out) noexcept
{
    std::shared_lock lock(gMemory);
    const auto found = gBuffers.find(buffer);
    if (found == gBuffers.end() || offset >= found->second.size) return 0;
    const auto mapped = gMappings.find(found->second.memory);
    if (mapped == gMappings.end()) return 0;
    const VkDeviceSize at = found->second.at + offset;
    const Mapping& map = mapped->second;
    if (at < map.offset || (map.size != VK_WHOLE_SIZE && at - map.offset >= map.size)) return 0;
    VkDeviceSize room = found->second.size - offset;
    if (map.size != VK_WHOLE_SIZE) room = std::min(room, map.size - (at - map.offset));
    const uint32_t bytes = uint32_t(std::min<VkDeviceSize>(room, most));
    return CopyGuarded(out, map.data + (at - map.offset), bytes) ? bytes : 0;
}

// ---------------------------------------------------------------- descriptors
struct Bound                            // one buffer descriptor
{
    uint32_t binding = 0, element = 0;
    bool storage = false, dynamic = false;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, range = 0;
};
struct Dynamic { uint32_t binding = 0, count = 0; };
struct Layout
{
    bool buffers = false;
    std::shared_ptr<const std::vector<Dynamic>> dynamics;   // in the order their offsets are given in
};
struct Content
{
    std::vector<Bound> bounds;
    std::shared_ptr<const std::vector<Dynamic>> dynamics;
};
struct TemplateEntry
{
    uint32_t binding = 0, element = 0, count = 0;
    bool storage = false, dynamic = false;
    size_t offset = 0, stride = 0;
};
constexpr uint32_t kElements = 8;       // of an array of buffers in one binding
constexpr size_t kMostSets = 1u << 17;
std::shared_mutex gSets;                // these three
std::unordered_map<VkDescriptorSet, Content> gContents;
std::unordered_map<VkDescriptorSetLayout, Layout> gLayouts;
struct Template
{
    std::vector<TemplateEntry> entries;
    bool compute = false;               // pushes for a compute pass
};
std::unordered_map<VkDescriptorUpdateTemplate, Template> gTemplates;

bool BufferType(VkDescriptorType type, bool& storage, bool& dynamic) noexcept
{
    storage = type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    dynamic = type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    return storage || dynamic || type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
}
void Put(std::vector<Bound>& bounds, const Bound& bound)
{
    for (Bound& own : bounds)
        if (own.binding == bound.binding && own.element == bound.element) { own = bound; return; }
    bounds.push_back(bound);
}
void Put(std::vector<Bound>& bounds, const VkWriteDescriptorSet& write)
{
    Bound bound;
    if (!write.pBufferInfo || !BufferType(write.descriptorType, bound.storage, bound.dynamic)) return;
    bound.binding = write.dstBinding;
    for (uint32_t i = 0; i < write.descriptorCount && write.dstArrayElement + i < kElements; ++i)
    {
        bound.element = write.dstArrayElement + i;
        bound.buffer = write.pBufferInfo[i].buffer;
        bound.offset = write.pBufferInfo[i].offset;
        bound.range = write.pBufferInfo[i].range;
        Put(bounds, bound);
    }
}
void Put(std::vector<Bound>& bounds, const std::vector<TemplateEntry>& entries, const void* data)
{
    for (const TemplateEntry& entry : entries)
    {
        Bound bound;
        bound.binding = entry.binding;
        bound.storage = entry.storage;
        bound.dynamic = entry.dynamic;
        for (uint32_t i = 0; i < entry.count && entry.element + i < kElements; ++i)
        {
            VkDescriptorBufferInfo info;
            std::memcpy(&info, static_cast<const uint8_t*>(data) + entry.offset + i * entry.stride, sizeof(info));
            bound.element = entry.element + i;
            bound.buffer = info.buffer;
            bound.offset = info.offset;
            bound.range = info.range;
            Put(bounds, bound);
        }
    }
}

// ---------------------------------------------------------------- what recordings are asked to note
struct Wanted                           // a place, and the floats of its block that are read
{
    Slot slot;
    uint32_t first = 0, end = 0;
};
struct Plan
{
    uint64_t version = 0;
    bool search = false;                // everything a scene draw has bound
    std::vector<Wanted> wanted;         // or these places alone
    uint32_t sets = 0;                  // which sets they are in
    bool push = false;                  // and whether the push constants matter to them
    bool copies = false;                // copies between buffers
    bool motion = false;                // the game's own frame-to-frame matrix
};
std::mutex gPlanMutex;
std::shared_ptr<const Plan> gPlan;
std::atomic<uint64_t> gVersion{0};

struct Ref                              // a block, or the wanted floats of one
{
    Slot slot;
    uint32_t wanted = 0;                // Plan::wanted's index
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    uint32_t bytes = 0;
    uint64_t hash = 0;                  // of push constants, which are kept in Recording::bytes
    uint32_t own = 0;
};
bool SameBlock(const Ref& a, const Ref& b) noexcept
{
    return a.wanted == b.wanted && a.buffer == b.buffer && a.offset == b.offset && a.hash == b.hash;
}
enum class Kind : uint8_t { eDraw, eMotion, eCall, eCopy };
struct Event
{
    Kind kind = Kind::eDraw;
    uint64_t version = 0;               // the plan it was noted for
    // eDraw
    VkImage depth = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;     // the viewport's
    bool down = true, inherits = false;
    uint32_t draws = 0;
    uint32_t firstRef = 0, refs = 0;    // eMotion too
    // eCall
    uint64_t serial = 0;
    Call call;
    // eCopy: from a buffer, or (`own`) from Recording::bytes
    VkBuffer from = VK_NULL_HANDLE, to = VK_NULL_HANDLE;
    VkDeviceSize fromOffset = 0, toOffset = 0, size = 0;
    uint32_t own = UINT32_MAX;
};
constexpr uint32_t kSets = 8, kOffsets = 8, kPushBytes = 256;
struct BoundSet
{
    VkDescriptorSet set = VK_NULL_HANDLE;
    bool pushed = false;
    uint32_t offsets = 0;
    std::array<uint32_t, kOffsets> offset{};
    std::vector<Bound> own;             // of a pushed one
};
struct Recording                        // one command buffer's, touched by the thread that records it, then by the one that submits it
{
    bool inside = false, scene = false, inherits = false;
    bool over = false;                  // it was submitted, or run from another one
    VkImage depth = VK_NULL_HANDLE;
    uint32_t depthWidth = 0, depthHeight = 0;
    bool viewportKnown = false;
    float viewportWidth = 0.0f, viewportHeight = 0.0f;
    std::array<BoundSet, kSets> sets;
    std::array<uint8_t, kPushBytes> push{};
    uint32_t pushSize = 0;
    std::shared_ptr<const Plan> plan;
    bool changed = true;
    int last = -1;                      // the draw event later draws of the same constants join
    uint32_t notes = 0, copies = 0, motions = 0;
    std::vector<Event> events;
    std::vector<Ref> refs;
    std::vector<uint8_t> bytes;

    void Reset() noexcept
    {
        inside = scene = inherits = over = viewportKnown = false;
        depth = VK_NULL_HANDLE;
        depthWidth = depthHeight = 0;
        for (BoundSet& set : sets)
        {
            set.set = VK_NULL_HANDLE;
            set.pushed = false;
            set.offsets = 0;
            set.own.clear();
        }
        push.fill(0);
        pushSize = 0;
        changed = true;
        last = -1;
        notes = copies = motions = 0;
        events.clear();
        refs.clear();
        bytes.clear();
    }
};
constexpr uint32_t kSearchNotes = 24, kSearchRefs = 16, kNotes = 4096, kCopies = 2048, kMotions = 16;
// Recordings are made once a command buffer and stay until the device goes, so a pointer to one never dangles.
std::shared_mutex gRecordingsMutex;
std::unordered_map<VkCommandBuffer, std::unique_ptr<Recording>> gRecordings;
std::atomic<uint64_t> gEpoch{1};
std::atomic<uint32_t> gOutputWidth{0}, gOutputHeight{0};
std::array<std::atomic<uint32_t>, 3> gUnread{};

Recording* RecordingOf(VkCommandBuffer command) noexcept
{
    thread_local VkCommandBuffer last = VK_NULL_HANDLE;
    thread_local Recording* found = nullptr;
    thread_local uint64_t epoch = 0;
    const uint64_t now = gEpoch.load(std::memory_order_acquire);
    if (command == last && epoch == now) return found;
    Recording* recording = nullptr;
    try {
        {
            std::shared_lock lock(gRecordingsMutex);
            if (const auto at = gRecordings.find(command); at != gRecordings.end()) recording = at->second.get();
        }
        if (!recording) {
            std::unique_lock lock(gRecordingsMutex);
            auto& made = gRecordings[command];
            if (!made) made = std::make_unique<Recording>();
            recording = made.get();
        }
    } catch (...) { return nullptr; }
    last = command;
    found = recording;
    epoch = now;
    return recording;
}
// The recording a command is noted in. Once submitted, a command buffer is only recorded again from its beginning: what it held
// is over then, whether that beginning was seen here or not.
Recording* NotedIn(VkCommandBuffer command) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (recording && recording->over) recording->Reset();
    return recording;
}
// The plan of now. What was noted for another one means nothing to it.
void Refresh(Recording& recording)
{
    if (recording.plan && recording.plan->version == gVersion.load(std::memory_order_acquire)) return;
    std::lock_guard lock(gPlanMutex);
    recording.plan = gPlan;
    recording.changed = true;
    recording.last = -1;
    recording.notes = 0;
}
uint64_t Hash(const uint8_t* bytes, uint32_t count) noexcept      // FNV-1a
{
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < count; ++i) hash = (hash ^ bytes[i]) * 0x100000001B3ull;
    return hash | 1;
}
uint32_t RangeOf(const Bound& bound) noexcept
{
    return bound.range == VK_WHOLE_SIZE || bound.range > UINT32_MAX ? 0u : uint32_t(bound.range);
}
int DynamicIndex(const std::vector<Dynamic>* dynamics, uint32_t binding, uint32_t element) noexcept
{
    if (!dynamics) return -1;
    uint32_t index = 0;
    for (const Dynamic& own : *dynamics)
    {
        if (own.binding == binding) return element < own.count ? int(index + element) : -1;
        index += own.count;
    }
    return -1;
}
// With gSets held: every buffer the set has, and where its part starts with the offset given at the bind.
template<typename Take> void EachBound(const BoundSet& set, Take&& take)
{
    const std::vector<Bound>* bounds = set.pushed ? &set.own : nullptr;
    const std::vector<Dynamic>* dynamics = nullptr;
    if (!bounds)
    {
        const auto found = set.set ? gContents.find(set.set) : gContents.end();
        if (found == gContents.end()) return;
        bounds = &found->second.bounds;
        dynamics = found->second.dynamics.get();
    }
    for (const Bound& bound : *bounds)
    {
        if (!bound.buffer) continue;
        VkDeviceSize offset = bound.offset;
        if (bound.dynamic)
        {
            const int index = DynamicIndex(dynamics, bound.binding, bound.element);
            if (index < 0 || uint32_t(index) >= set.offsets) continue;
            offset += set.offset[size_t(index)];
        }
        take(bound, offset);
    }
}
// The buffer an address lies in.
bool Named(VkDeviceAddress address, VkBuffer& buffer, VkDeviceSize& offset) noexcept
{
    if (!address) return false;
    std::shared_lock lock(gMemory);
    auto at = gAddresses.upper_bound(address);
    if (at == gAddresses.begin()) return false;
    --at;
    const auto found = gBuffers.find(at->second);
    if (found == gBuffers.end() || address - at->first >= found->second.size) return false;
    buffer = at->second;
    offset = address - at->first;
    return true;
}
constexpr uint32_t kBlockBytes = 4096, kLooseBytes = 1024;      // read of a block when the camera is looked for; of one without a size of its own

void NoteEverything(Recording& recording, Event& event)
{
    const auto add = [&](const Ref& ref) {
        if (event.refs == kSearchRefs) return;
        recording.refs.push_back(ref);
        ++event.refs;
    };
    // Storage buffers last: a draw may have many, of its objects and materials.
    const auto buffers = [&](bool storage) {
        std::shared_lock lock(gSets);
        for (uint32_t index = 0; index < kSets; ++index)
            EachBound(recording.sets[index], [&](const Bound& bound, VkDeviceSize offset) {
                const uint32_t range = RangeOf(bound);
                if (bound.storage != storage || (range && range < 64)) return;
                Ref ref;
                ref.slot.source = storage ? Source::eStorage : Source::eUniform;
                ref.slot.set = index;
                ref.slot.binding = bound.binding;
                ref.slot.element = bound.element;
                ref.slot.range = storage ? 0 : range;
                ref.buffer = bound.buffer;
                ref.offset = offset;
                const uint32_t most = storage ? kLooseBytes : kBlockBytes;
                ref.bytes = range ? std::min(range & ~3u, most) : most;
                add(ref);
            });
    };
    buffers(false);
    if (recording.pushSize >= 64)
    {
        Ref ref;
        ref.slot.source = Source::ePush;
        ref.bytes = recording.pushSize & ~3u;
        ref.hash = Hash(recording.push.data(), ref.bytes);
        ref.own = uint32_t(recording.bytes.size());
        recording.bytes.insert(recording.bytes.end(), recording.push.begin(), recording.push.begin() + ref.bytes);
        add(ref);
    }
    for (uint32_t at = 0; at + 8 <= recording.pushSize; at += 8)
    {
        VkDeviceAddress address = 0;
        std::memcpy(&address, recording.push.data() + at, sizeof(address));
        Ref ref;
        if (!Named(address, ref.buffer, ref.offset)) continue;
        ref.slot.source = Source::eAddress;
        ref.slot.at = at;
        ref.bytes = kLooseBytes;
        add(ref);
    }
    buffers(true);
}

void NoteWanted(Recording& recording, Event& event)
{
    const std::vector<Wanted>& wanted = recording.plan->wanted;
    for (uint32_t index = 0; index < wanted.size(); ++index)
    {
        const Wanted& want = wanted[index];
        Ref ref;
        ref.slot = want.slot;
        ref.wanted = index;
        ref.bytes = (want.end - want.first) * 4;
        bool found = false;
        if (want.slot.source == Source::ePush)
        {
            found = want.end * 4 <= recording.pushSize;
            if (found)
            {
                const uint8_t* const from = recording.push.data() + size_t(want.first) * 4;
                ref.hash = Hash(from, ref.bytes);
                ref.own = uint32_t(recording.bytes.size());
                recording.bytes.insert(recording.bytes.end(), from, from + ref.bytes);
            }
        }
        else if (want.slot.source == Source::eAddress)
        {
            VkDeviceAddress address = 0;
            if (want.slot.at + 8 <= recording.pushSize) std::memcpy(&address, recording.push.data() + want.slot.at, sizeof(address));
            found = Named(address, ref.buffer, ref.offset);
        }
        else
        {
            std::shared_lock lock(gSets);
            EachBound(recording.sets[want.slot.set], [&](const Bound& bound, VkDeviceSize offset) {
                if (bound.binding != want.slot.binding || bound.element != want.slot.element || bound.storage != (want.slot.source == Source::eStorage)
                    || (!bound.storage && RangeOf(bound) != want.slot.range)) return;
                ref.buffer = bound.buffer;
                ref.offset = offset;
                found = true;
            });
        }
        if (!found) continue;
        if (!ref.hash) ref.offset += VkDeviceSize(want.first) * 4;
        recording.refs.push_back(ref);
        ++event.refs;
    }
}

// ---------------------------------------------------------------- the frame (all of this under gState)
std::mutex gState;
uint64_t gFrame = 1;
uint32_t gUnfed = 0;                    // presents since an upscaler call fed one
constexpr uint32_t kUnfed = 120;
uint64_t gLargest = 0;                  // the area of the scene's upscaler call, and calls much smaller than it in a row
uint32_t gSmaller = 0;

// What a buffer in the card's own memory was filled with.
struct Piece
{
    VkDeviceSize offset = 0, size = 0;
    VkBuffer from = VK_NULL_HANDLE;
    VkDeviceSize fromOffset = 0;
    std::vector<uint8_t> bytes;         // of a command that has the values in itself
    uint64_t serial = 0, frame = 0;
};
constexpr size_t kPieces = 256, kFilled = 16384;
std::unordered_map<VkBuffer, std::vector<Piece>> gPieces;
uint64_t gPieceSerial = 0;

struct Sample                           // a block the frame's scene was drawn with
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    uint64_t hash = 0, serial = 0;
    VkImage depth = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    bool down = true;
    uint32_t draws = 0;
    std::vector<float> values;
};
constexpr size_t kSamples = 4;
struct Candidate                        // of the search: one slot
{
    Slot slot;
    VkImage depth = VK_NULL_HANDLE;
    std::vector<Sample> samples;
};
constexpr size_t kCandidates = 32;
constexpr uint32_t kSearchBytes = 64 * 1024, kSearchEvery = 4;
struct Contender                        // a place that held a camera
{
    Place place;
    uint32_t first = 0, end = 0;        // the floats of its block that `samples` hold
    uint32_t draws = 0;
    bool copied = false;                // it is read where the game copies it from
    double pixelShape = 0.0;
    JitterMatch jitter;
    uint32_t frames = 0, seen = 0, refused = 0;
    uint32_t mixed = 0;                 // frames in which its draws had different ones: a matrix for each object
    std::vector<Sample> samples;
    Sample kept;                        // the last one that was copied: a game copies its constants again only when they change
    View view;
};
constexpr size_t kContenders = 8;

std::vector<Candidate> gCandidates;
uint32_t gSearchRead = 0;
std::vector<Contender> gContenders;
bool gChosen = false, gProven = false;  // gContenders[0] is the camera
uint32_t gWatched = 0, gMissed = 0, gSearches = 0, gReports = 0, gRestarts = 0, gLeftAlone = 0;
uint32_t gFrameDraws = 0;
uint32_t gInexact = 0;
bool gBeforeKnown = false;
float gBeforeX = 0.0f, gBeforeY = 0.0f;
View gPrevious;
uint64_t gPreviousFrame = 0;
std::vector<Reprojection> gReprojections;
struct Result { uint64_t serial = 0; Frame frame; };
std::array<Result, 16> gResults{};
size_t gNextResult = 0;

struct Tally                            // between two status lines
{
    uint32_t frames = 0, found = 0, exact = 0, motions = 0, compared = 0, several = 0;
    double plain = 0.0, jittered = 0.0; // the worst difference from the game's own matrix, without and with the jitters
    int64_t ticks = 0, most = 0, frame = 0;
};
Tally gTally;
constexpr uint32_t kStatusFrames = 600;
bool gFirstLogged = false;

int64_t Ticks() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}
double Microseconds(int64_t ticks) noexcept
{
    static const int64_t frequency = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart ? f.QuadPart : 1; }();
    return double(ticks) * 1e6 / double(frequency);
}

void Publish(Plan&& plan)
{
    auto made = std::make_shared<Plan>(std::move(plan));
    std::lock_guard lock(gPlanMutex);
    made->version = gVersion.load(std::memory_order_relaxed) + 1;
    gPlan = made;
    gVersion.store(made->version, std::memory_order_release);
}
void StartSearch()
{
    gCandidates.clear();
    gContenders.clear();
    gChosen = gProven = false;
    gWatched = gMissed = gSearches = 0;
    gPrevious = View{};
    Plan plan;
    plan.search = plan.copies = true;
    Publish(std::move(plan));
}
void StartWatch()
{
    Plan plan;
    for (Contender& contender : gContenders)
    {
        contender.samples.clear();
        uint32_t first = contender.place.First(), end = contender.place.End();
        // Without an exact place yet the whole block is read: the game may write one later (Enshrouded has none while it loads).
        if (gChosen && !contender.place.Exact() && contender.place.slot.source != Source::ePush)
        {
            first = 0;
            const uint32_t range = contender.place.slot.range;
            end = std::max(end, std::min(range ? range : kLooseBytes, kBlockBytes) / 4);
        }
        if (contender.first != first || contender.end != end) contender.kept = Sample{};
        contender.first = first;
        contender.end = end;
        plan.wanted.push_back({contender.place.slot, first, end});
        const Source source = contender.place.slot.source;
        if (source == Source::eUniform || source == Source::eStorage) plan.sets |= 1u << contender.place.slot.set;
        else plan.push = true;
        plan.copies = plan.copies || contender.copied;
    }
    plan.motion = gChosen;
    Publish(std::move(plan));
}

void Fill(const Event& event, const Recording& recording)
{
    if (gPieces.size() > kFilled) gPieces.clear();
    std::vector<Piece>& pieces = gPieces[event.to];
    std::erase_if(pieces, [&](const Piece& own) { return own.offset >= event.toOffset && own.offset + own.size <= event.toOffset + event.size; });
    if (pieces.size() >= kPieces) pieces.erase(pieces.begin());
    Piece piece;
    piece.offset = event.toOffset;
    piece.size = event.size;
    piece.from = event.from;
    piece.fromOffset = event.fromOffset;
    if (event.own != UINT32_MAX) piece.bytes.assign(recording.bytes.begin() + event.own, recording.bytes.begin() + event.own + size_t(event.size));
    piece.serial = ++gPieceSerial;
    piece.frame = gFrame;
    pieces.push_back(std::move(piece));
}
const Piece* PieceAt(VkBuffer buffer, VkDeviceSize offset) noexcept
{
    const auto found = gPieces.find(buffer);
    if (found == gPieces.end()) return nullptr;
    for (auto piece = found->second.rbegin(); piece != found->second.rend(); ++piece)
        if (offset >= piece->offset && offset - piece->offset < piece->size) return &*piece;
    return nullptr;
}

// The block of `ref` into `sample.values`. `kept`: what the same copy was read as before. False: it cannot be read.
bool Read(const Ref& ref, const Recording& recording, Sample& sample, const Sample* kept)
{
    sample.buffer = ref.buffer;
    sample.offset = ref.offset;
    sample.hash = ref.hash;
    sample.values.resize(ref.bytes / 4);
    uint32_t read = 0;
    if (ref.hash)
    {
        std::memcpy(sample.values.data(), recording.bytes.data() + ref.own, sample.values.size() * 4);
        read = uint32_t(sample.values.size() * 4);
    }
    else if (read = ReadMapped(ref.buffer, ref.offset, uint32_t(sample.values.size() * 4), sample.values.data()); !read)
    {
        const Piece* const piece = PieceAt(ref.buffer, ref.offset);
        if (!piece) return false;
        sample.serial = piece->serial;
        if (kept && kept->serial == piece->serial && kept->buffer == ref.buffer && kept->offset == ref.offset)
        {
            sample.values = kept->values;
            return true;
        }
        const VkDeviceSize into = ref.offset - piece->offset;
        const uint32_t most = uint32_t(std::min<VkDeviceSize>(piece->size - into, sample.values.size() * 4));
        if (!piece->bytes.empty())
        {
            std::memcpy(sample.values.data(), piece->bytes.data() + size_t(into), most);
            read = most;
        }
        // What was copied from is the game's to write again once the card has done it: only a copy of just now is still there.
        else if (piece->frame + 1 >= gFrame) read = ReadMapped(piece->from, piece->fromOffset + into, most, sample.values.data());
    }
    sample.values.resize(read / 4);
    return !sample.values.empty();
}
// The sample of `samples` that is `ref`'s block on this depth, read if it is new. Null: not to be read, or no room.
Sample* SampleOf(std::vector<Sample>& samples, const Event& event, const Ref& ref, const Recording& recording, const Sample* kept)
{
    for (Sample& own : samples)
        if (own.depth == event.depth && own.buffer == ref.buffer && own.offset == ref.offset && own.hash == ref.hash)
        {
            if (!own.serial) return &own;
            if (const Piece* const piece = PieceAt(ref.buffer, ref.offset); piece && piece->serial == own.serial) return &own;
        }
    if (samples.size() >= kSamples) return nullptr;
    Sample sample;
    if (!Read(ref, recording, sample, kept)) return nullptr;
    sample.depth = event.depth;
    sample.width = event.width;
    sample.height = event.height;
    sample.down = event.down;
    samples.push_back(std::move(sample));
    return &samples.back();
}

void DrawSubmitted(const Event& event, const Recording& recording)
{
    if (event.version != gVersion.load(std::memory_order_relaxed)) return;
    gFrameDraws += event.draws;
    const bool search = gContenders.empty();
    if (search && gFrame % kSearchEvery) return;      // a quarter of the frames, while nothing is found
    for (uint32_t index = 0; index < event.refs; ++index)
    {
        const Ref& ref = recording.refs[size_t(event.firstRef) + index];
        if (!search)
        {
            if (ref.wanted >= gContenders.size()) continue;
            Contender& contender = gContenders[ref.wanted];
            if (Sample* const sample = SampleOf(contender.samples, event, ref, recording, &contender.kept))
            {
                sample->draws += event.draws;
                if (sample->serial && sample->serial != contender.kept.serial) contender.kept = *sample;
            }
            continue;
        }
        auto candidate = std::find_if(gCandidates.begin(), gCandidates.end(),
            [&](const Candidate& own) { return own.depth == event.depth && own.slot == ref.slot; });
        if (candidate == gCandidates.end())
        {
            if (gCandidates.size() >= kCandidates) continue;
            gCandidates.push_back({ref.slot, event.depth, {}});
            candidate = std::prev(gCandidates.end());
        }
        const size_t before = candidate->samples.size();
        if (gSearchRead + ref.bytes > kSearchBytes) continue;
        if (Sample* const sample = SampleOf(candidate->samples, event, ref, recording, nullptr)) sample->draws += event.draws;
        if (candidate->samples.size() > before) gSearchRead += ref.bytes;
    }
}

const Sample* MostDrawn(const std::vector<Sample>& samples, VkImage depth) noexcept
{
    bool named = false;
    for (const Sample& sample : samples) named = named || (depth && sample.depth == depth);
    const Sample* best = nullptr;
    for (const Sample& sample : samples)
        if ((!named || sample.depth == depth) && (!best || sample.draws >= best->draws)) best = &sample;
    return best;
}
void Size(const Call& call, const Sample& sample, uint32_t& width, uint32_t& height) noexcept
{
    width = call.width ? call.width : sample.width;
    height = call.height ? call.height : sample.height;
}
void LogPlace(const wchar_t* what, const Contender& contender, const SceneCamera& camera) noexcept
{
    const Place& place = contender.place;
    wchar_t where[96]{};
    if (place.slot.source == Source::eUniform || place.slot.source == Source::eStorage)
        _snwprintf_s(where, _TRUNCATE, L"set %u, binding %u, element %u, %u bytes", place.slot.set, place.slot.binding, place.slot.element, place.slot.range);
    else if (place.slot.source == Source::eAddress) _snwprintf_s(where, _TRUNCATE, L"the address at byte %u", place.slot.at);
    wchar_t exact[160] = L"no exact place";
    if (place.Exact()) _snwprintf_s(exact, _TRUNCATE, L"the camera at the origin at float %d, its exact place at float %d in steps of 2^-%d", place.centred, place.exact, place.shift);
    Log(L"vulkan camera %ls: %ls (%ls)%ls, float %u, stored as %ls %ls%ls; %ls; vertical field of view %.2f deg, pixels %.3f of square, jitter "
        L"(%.4f, %.4f) px, %u draws", what, SourceName(place.slot.source), where, contender.copied ? L", copied to the card" : L"", place.offset,
        live_policy::CameraFormName(place.form), place.columns ? L"by columns" : L"by rows", place.turnOnly ? L", at the origin" : L"", exact,
        live_policy::CameraFovDegrees(camera), camera.pixelShape, double(camera.jitterX), double(camera.jitterY), contender.draws);
}
void LogUnread() noexcept
{
    const uint32_t buffers = gUnread[0].load(std::memory_order_relaxed), heaps = gUnread[1].load(std::memory_order_relaxed),
        generated = gUnread[2].load(std::memory_order_relaxed);
    if (buffers || heaps || generated)
        Log(L"vulkan camera: the game also calls: descriptor buffers %u, descriptor heaps %u (constants in either are not found), draws made on the card %u",
            buffers, heaps, generated);
}
void ReportSearch(const std::vector<const Candidate*>& ranked)
{
    if (gReports >= 3) return;
    ++gReports;
    size_t mapped = 0, buffers = 0;
    {
        std::shared_lock lock(gMemory);
        mapped = gMappings.size();
        buffers = gBuffers.size();
    }
    Log(L"vulkan camera not found in what the scene's draws have bound (%zu places this frame, %u draws; %zu buffers, %zu mapped memories); the search goes on",
        ranked.size(), gFrameDraws, buffers, mapped);
    LogUnread();
    // Where a game keeps its camera in a form the shape test does not know, it shows here.
    for (size_t rank = 0; rank < ranked.size() && rank < (gReports == 1 ? 6u : 2u); ++rank)
    {
        const Candidate& candidate = *ranked[rank];
        const Sample* const sample = MostDrawn(candidate.samples, VK_NULL_HANDLE);
        if (!sample) continue;
        for (size_t from = 0; from < sample->values.size() && from < 64; from += 16)
        {
            wchar_t line[420]{};
            size_t used = 0;
            for (size_t i = from; i < from + 16 && i < sample->values.size(); ++i)
            {
                const int wrote = _snwprintf_s(line + used, std::size(line) - used, _TRUNCATE, L" %.6g", double(sample->values[i]));
                if (wrote < 0) break;
                used += size_t(wrote);
            }
            Log(L"vulkan camera place %zu: %ls set %u binding %u at %u, %u bytes, %u draws, floats %zu:%ls", rank + 1, SourceName(candidate.slot.source),
                candidate.slot.set, candidate.slot.binding, candidate.slot.at, candidate.slot.range, sample->draws, from, line);
        }
    }
}

void SearchEnds(const Call& call)
{
    if (gFrame % kSearchEvery) return;
    bool named = false;
    for (const Candidate& candidate : gCandidates) named = named || (call.depth && candidate.depth == call.depth);
    std::vector<const Candidate*> ranked;
    for (const Candidate& candidate : gCandidates)
        if (!candidate.samples.empty() && (!named || candidate.depth == call.depth)) ranked.push_back(&candidate);
    const auto draws = [](const Candidate* candidate) { return MostDrawn(candidate->samples, VK_NULL_HANDLE)->draws; };
    std::stable_sort(ranked.begin(), ranked.end(), [&](const Candidate* a, const Candidate* b) { return draws(a) > draws(b); });
    std::vector<Contender> found;
    std::vector<SceneCamera> shown;
    for (const Candidate* const candidate : ranked)
    {
        const Sample& sample = *MostDrawn(candidate->samples, VK_NULL_HANDLE);
        uint32_t width = 0, height = 0;
        Size(call, sample, width, height);
        Place places[4];
        SceneCamera cameras[4];
        const uint32_t count = PlacesIn(sample.values.data(), uint32_t(sample.values.size()), candidate->slot, width, height, places, cameras, 4);
        for (uint32_t index = 0; index < count; ++index)
        {
            if (std::any_of(found.begin(), found.end(), [&](const Contender& own) { return SamePlace(own.place, places[index]); })) continue;
            Contender contender;
            contender.place = places[index];
            contender.draws = sample.draws;
            contender.copied = sample.serial != 0;
            contender.pixelShape = cameras[index].pixelShape;
            if (sample.down) TurnOver(cameras[index]);
            found.push_back(std::move(contender));
            shown.push_back(cameras[index]);
        }
    }
    const uint32_t searchDraws = gFrameDraws;
    if (searchDraws) ++gSearches;
    // One that only turns, without a place beside it, is waited with: another block may say where the camera is.
    const auto places = [](const Contender& own) { return !own.place.turnOnly || own.place.Exact(); };
    const bool useful = std::any_of(found.begin(), found.end(), places);
    if (found.empty() || (!useful && gSearches < 60))
    {
        if (searchDraws && gSearches % 150 == 0) ReportSearch(ranked);
        gCandidates.clear();
        gSearchRead = 0;
        return;
    }
    // Square pixels are the scene's camera's; an exact place before none; then what drew the most.
    const auto rank = [&](const Contender& own) {
        const bool square = own.pixelShape >= 1.0 / live_policy::kCameraSquarePixels && own.pixelShape <= live_policy::kCameraSquarePixels;
        return (square ? 4 : 0) + (places(own) ? 2 : 0) + (own.place.Exact() ? 1 : 0);
    };
    std::vector<size_t> order(found.size());
    for (size_t index = 0; index < order.size(); ++index) order[index] = index;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return rank(found[a]) != rank(found[b]) ? rank(found[a]) > rank(found[b]) : found[a].draws > found[b].draws; });
    if (order.size() > kContenders) order.resize(kContenders);
    Log(L"vulkan camera: %zu place(s) hold something shaped like one (%zu places bound by the scene's draws, scene %ux%u); %ls", found.size(),
        ranked.size(), call.width, call.height, call.upscaler ? L"the one with the jitter the game hands its upscaler is taken"
            : L"no upscaler's call to compare with");
    gContenders.clear();
    for (const size_t index : order)
    {
        wchar_t what[32]{};
        _snwprintf_s(what, _TRUNCATE, L"place %zu", gContenders.size() + 1);
        LogPlace(what, found[index], shown[index]);
        gContenders.push_back(std::move(found[index]));
    }
    gCandidates.clear();
    gSearchRead = 0;
    gWatched = 0;
    StartWatch();
}

void Take(size_t index, bool proven, const wchar_t* why)
{
    if (index) std::swap(gContenders[0], gContenders[index]);
    gContenders.resize(1);
    gChosen = true;
    gProven = proven;
    gMissed = 0;
    LogPlace(L"taken", gContenders[0], gContenders[0].view.world);
    const JitterMatch& jitter = gContenders[0].jitter;
    Log(L"vulkan camera: %ls (jitter the same in %u of %u frames, signs x%lc y%lc, a frame late in %u; seen in %u of %u)", why, jitter.Same(),
        jitter.Asked(), jitter.Sign() & 1 ? L'-' : L'+', jitter.Sign() & 2 ? L'-' : L'+', jitter.Late(), gContenders[0].seen, gContenders[0].frames);
    StartWatch();
}
void Choose(const Call& call)
{
    const auto one = [](const Contender& own) { return own.mixed * 4 < own.frames; };
    const auto steady = [&](const Contender& own) { return own.frames >= 40 && own.seen * 10 >= own.frames * 9 && one(own); };
    if (call.upscaler)
    {
        int best = -1;
        for (size_t index = 0; index < gContenders.size(); ++index)
            if (gContenders[index].jitter.Proven() && one(gContenders[index]) && (best < 0 || (gContenders[index].place.Exact() && !gContenders[size_t(best)].place.Exact()))) best = int(index);
        if (best >= 0) { Take(size_t(best), true, L"its jitter is the one the game hands its upscaler, on the same frame"); return; }
        if (gWatched < 240) return;
        const bool asked = std::any_of(gContenders.begin(), gContenders.end(), [](const Contender& own) { return own.jitter.Asked() >= 40; });
        for (size_t index = 0; index < gContenders.size(); ++index)
            if (steady(gContenders[index]) && (!asked || !gContenders[index].jitter.Moves()))
            {
                Take(index, false, asked ? L"no place has the upscaler's jitter; this one has none at all, so nothing proves it"
                    : L"the upscaler is handed no jitter to compare with, so nothing proves it");
                return;
            }
    }
    else
    {
        if (gWatched < 60) return;
        for (size_t index = 0; index < gContenders.size(); ++index)
            if (steady(gContenders[index])) { Take(index, false, L"the game calls no upscaler, so nothing proves it"); return; }
    }
    if (++gRestarts <= 5)
    {
        Log(L"vulkan camera: none of the %zu places proved to be the game's camera; searched for afresh", gContenders.size());
        for (size_t index = 0; index < gContenders.size(); ++index)
        {
            const Contender& own = gContenders[index];
            Log(L"vulkan camera place %zu: seen in %u of %u frames, different ones at once in %u, jitter the same in %u of %u, a frame late in %u, %ls", index + 1,
                own.seen, own.frames, own.mixed,
                own.jitter.Same(), own.jitter.Asked(), own.jitter.Late(), own.jitter.Moves() ? L"it moves" : L"it has none");
        }
        LogUnread();
    }
    StartSearch();
}

View ViewOf(const Contender& contender, const Call& call) noexcept
{
    const Sample* const sample = MostDrawn(contender.samples, call.depth);
    if (!sample) return View{};
    uint32_t width = 0, height = 0;
    Size(call, *sample, width, height);
    return ReadView(sample->values.data(), uint32_t(sample->values.size()), contender.first, contender.place, width, height, sample->down);
}
// Whether a good part of the draws had another camera at this place than the most: then it is a matrix for each object, and
// one of them passes for a camera wherever the object is not scaled.
bool Mixed(const Contender& contender, const Call& call) noexcept
{
    const Sample* const best = MostDrawn(contender.samples, call.depth);
    if (!best || !contender.view.found) return false;
    for (const Sample& sample : contender.samples)
    {
        if (&sample == best || sample.depth != best->depth || sample.draws * 4 < best->draws) continue;
        uint32_t width = 0, height = 0;
        Size(call, sample, width, height);
        const View other = ReadView(sample.values.data(), uint32_t(sample.values.size()), contender.first, contender.place, width, height, sample.down);
        if (!other.found || !live_policy::SameSceneCamera(contender.view.world, other.world)) return true;
    }
    return false;
}
// The frame's answer for whoever asks with `serial`.
Frame Answer(const View& view, bool cut) noexcept
{
    Frame frame;
    frame.proven = gProven;
    frame.lens[0] = static_cast<float>(view.world.focalX);
    frame.lens[1] = static_cast<float>(view.world.focalY);
    frame.placed = !view.world.turnOnly;
    std::memcpy(frame.viewProjection, view.world.viewProjection, sizeof(frame.viewProjection));
    if (gPrevious.found && gPreviousFrame + 1 == gFrame && !cut)
    {
        frame.motionKnown = Motion(gPrevious, view, frame.motion);
        frame.turnKnown = live_policy::CameraTurn(gPrevious.world, view.world, frame.turn);
    }
    return frame;
}
void Store(uint64_t serial, const Frame& frame) noexcept
{
    gResults[gNextResult] = {serial, frame};
    gNextResult = (gNextResult + 1) % gResults.size();
}

void Status()
{
    const Tally& t = gTally;
    const Contender* const own = gContenders.empty() ? nullptr : &gContenders[0];
    wchar_t motion[200] = L"no matrix of the game's own to compare the motion with";
    if (t.compared) _snwprintf_s(motion, _TRUNCATE, L"against the game's own matrix in %u frames the motion was at most %.3f px off (%.3f with both jitters in it)", t.compared, t.plain, t.jittered);
    Log(L"vulkan camera status: %ls; seen in %u of %u frames, exact in %u, motion made in %u, different ones at once in %u; jitter the same in %u of %u frames, a frame "
        L"late in %u; %ls; read in %.1f us a frame, at most %.1f", !own ? L"searching" : !gChosen ? L"watching" : gProven ? L"proven" : L"taken, not proven",
        t.found, t.frames, t.exact, t.motions, t.several, own ? own->jitter.Same() : 0u, own ? own->jitter.Asked() : 0u, own ? own->jitter.Late() : 0u, motion,
        Microseconds(t.frames ? t.ticks / int64_t(t.frames) : 0), Microseconds(t.most));
    if (gChosen && own->view.found)
        Log(L"vulkan camera now: at (%.4f, %.4f, %.4f)%ls, vertical field of view %.2f deg, jitter (%.4f, %.4f) px", own->view.eye[0], own->view.eye[1],
            own->view.eye[2], own->view.exact ? L" exactly" : own->view.eyeKnown ? L"" : L" (it does not say where)", live_policy::CameraFovDegrees(own->view.world),
            double(own->view.world.jitterX), double(own->view.world.jitterY));
    LogUnread();
    gTally = Tally{};
}

// Now and then, while the camera's block has no exact place: whether it has one now.
bool LookForExact(Contender& own, const Call& call)
{
    if (own.place.Exact() || own.first || gFrame % 32) return false;
    const Sample* const sample = MostDrawn(own.samples, call.depth);
    if (!sample) return false;
    uint32_t width = 0, height = 0;
    Size(call, *sample, width, height);
    Place places[4];
    SceneCamera cameras[4];
    const uint32_t count = PlacesIn(sample->values.data(), uint32_t(sample->values.size()), own.place.slot, width, height, places, cameras, 4);
    for (uint32_t index = 0; index < count; ++index)
        if (SamePlace(places[index], own.place) && places[index].Exact())
        {
            own.place = places[index];
            Log(L"vulkan camera: its block has the exact place now: the camera at the origin at float %d, the place at float %d in steps of 2^-%d",
                own.place.centred, own.place.exact, own.place.shift);
            return true;
        }
    // What such a block holds, twice a session.
    if (++gInexact != 8 && gInexact != 64) return false;
    for (size_t from = 0; from < sample->values.size() && from < 128; from += 16)
    {
        wchar_t line[200]{};
        size_t used = 0;
        for (size_t i = from; i < from + 16 && i < sample->values.size(); ++i)
        {
            uint32_t bits = 0;
            std::memcpy(&bits, &sample->values[i], sizeof(bits));
            const int wrote = _snwprintf_s(line + used, std::size(line) - used, _TRUNCATE, L" %08X", bits);
            if (wrote < 0) break;
            used += size_t(wrote);
        }
        Log(L"vulkan camera without an exact place at (%.3f, %.3f, %.3f), floats %zu:%ls", own.view.eye[0], own.view.eye[1], own.view.eye[2], from, line);
    }
    return false;
}

void FrameEnds(const Call& call, uint64_t serial)
{
    if (!gPlan) StartSearch();
    ++gTally.frames;
    gTally.ticks += gTally.frame;
    gTally.most = std::max(gTally.most, gTally.frame);
    gTally.frame = 0;
    if (gContenders.empty()) SearchEnds(call);
    else
    {
        if (gFrameDraws) ++gWatched;
        bool renew = false;             // more or less of the block is read from now on
        for (Contender& contender : gContenders)
        {
            contender.view = ViewOf(contender, call);
            if (gFrameDraws) ++contender.frames;
            if (!contender.view.found) continue;
            ++contender.seen;
            const bool mixed = Mixed(contender, call);
            if (mixed) ++contender.mixed;
            if (mixed && gChosen) ++gTally.several;
            if (call.upscaler)
                contender.jitter.Add(contender.view.world.jitterX, contender.view.world.jitterY, call.jitterX, call.jitterY, gBeforeKnown, gBeforeX, gBeforeY);
            // A frame without them goes by the product with the world; many in a row, and they are something else.
            contender.refused = contender.view.exactRefused ? contender.refused + 1 : 0;
            if (contender.refused == 60)
            {
                Log(L"vulkan camera: the whole numbers at float %d are not the camera's place; left out", contender.place.exact);
                contender.place.exact = contender.place.centred = -1;
                contender.refused = 0;
                renew = true;
            }
        }
        if (gChosen)
        {
            Contender& own = gContenders[0];
            if (own.view.found)
            {
                gMissed = 0;
                ++gTally.found;
                if (own.view.exact) ++gTally.exact;
                const Frame frame = Answer(own.view, call.reset);
                if (frame.motionKnown)
                {
                    ++gTally.motions;
                    for (const Reprojection& game : gReprojections)
                    {
                        if (call.width && (game.width != call.width || game.height != call.height)) continue;
                        const double plain = MotionDifference(game, frame.motion, gPrevious, own.view, false);
                        const double jittered = MotionDifference(game, frame.motion, gPrevious, own.view, true);
                        if (plain < 0.0 || jittered < 0.0) continue;
                        ++gTally.compared;
                        gTally.plain = std::max(gTally.plain, plain);
                        gTally.jittered = std::max(gTally.jittered, jittered);
                        break;
                    }
                    if (!gFirstLogged)
                    {
                        gFirstLogged = true;
                        const float* const m = frame.motion;
                        Log(L"vulkan camera: ClipToPrevClip, first frame (as the depth is stored): x' = (%.5f %.5f %.5f %.5f) y' = (%.5f %.5f %.5f %.5f) "
                            L"w = (%.5f %.5f %.5f 1)", double(m[0]), double(m[1]), double(m[2]), double(m[3]), double(m[4]), double(m[5]), double(m[6]),
                            double(m[7]), double(m[8]), double(m[9]), double(m[10]));
                    }
                }
                if (serial) Store(serial, frame);
                gPrevious = own.view;
                gPreviousFrame = gFrame;
                renew = renew || LookForExact(own, call);
            }
            else if (gFrameDraws && ++gMissed >= 300)
            {
                Log(L"vulkan camera lost: its place held none for %u frames of the scene's draws; searched for afresh", gMissed);
                StartSearch();
            }
        }
        else if (gFrameDraws) Choose(call);
        for (Contender& contender : gContenders) contender.samples.clear();
        if (renew && !gContenders.empty()) StartWatch();
    }
    if (call.upscaler)
    {
        gBeforeKnown = true;
        gBeforeX = call.jitterX;
        gBeforeY = call.jitterY;
    }
    gReprojections.clear();
    gFrameDraws = 0;
    ++gFrame;
    if (gTally.frames >= kStatusFrames) Status();
}

void CallSubmitted(const Event& event)
{
    if (!event.call.upscaler)
    {
        // The observer's copy of the depth: the frame goes on, and ends at the present.
        if (gUnfed < kUnfed || !gChosen) return;
        const View view = ViewOf(gContenders[0], event.call);
        if (view.found) Store(event.serial, Answer(view, false));
        return;
    }
    // A portrait or another small view beside the scene.
    const uint64_t area = uint64_t(event.call.width) * event.call.height;
    if (area * 2 < gLargest && ++gSmaller < 120) { ++gLeftAlone; return; }
    gSmaller = 0;
    gLargest = area;
    FrameEnds(event.call, event.serial);
}

void Process(const Recording& recording)
{
    for (const Event& event : recording.events)
        switch (event.kind)
        {
        case Kind::eDraw: DrawSubmitted(event, recording); break;
        case Kind::eCopy: Fill(event, recording); break;
        case Kind::eCall:
            // A command buffer may be submitted again as it is; the upscaler's call in it was one frame's.
            if (!recording.over) CallSubmitted(event);
            break;
        case Kind::eMotion:
            for (uint32_t index = 0; index < event.refs && gReprojections.size() < 8; ++index)
            {
                Sample sample;
                if (!Read(recording.refs[size_t(event.firstRef) + index], recording, sample, nullptr)) continue;
                if (const Reprojection game = ReadReprojection(sample.values.data(), uint32_t(sample.values.size())); game.found) gReprojections.push_back(game);
            }
            break;
        }
}
}

// ---------------------------------------------------------------- the device
bool Hands() noexcept { return gHands.load(std::memory_order_relaxed); }
void Open(VkDevice device, bool hand) noexcept
{
    VkDevice none = VK_NULL_HANDLE;
    if (!device || !gDevice.compare_exchange_strong(none, device, std::memory_order_acq_rel)) return;
    gHands.store(hand, std::memory_order_relaxed);
    gEpoch.fetch_add(1, std::memory_order_acq_rel);
    detail::open.store(true, std::memory_order_release);
}
void Close(VkDevice device) noexcept
{
    if (!device || gDevice.load(std::memory_order_acquire) != device) return;
    detail::open.store(false, std::memory_order_release);
    detail::watching.store(false, std::memory_order_release);
    gEpoch.fetch_add(1, std::memory_order_acq_rel);
    try {
        std::lock_guard state(gState);
        {
            std::unique_lock lock(gMemory);
            gBuffers.clear();
            gMappings.clear();
            gAddresses.clear();
        }
        {
            std::unique_lock lock(gSets);
            gContents.clear();
            gLayouts.clear();
            gTemplates.clear();
        }
        {
            std::unique_lock lock(gRecordingsMutex);
            gRecordings.clear();
        }
        gPieces.clear();
        gCandidates.clear();
        gContenders.clear();
        gReprojections.clear();
        gResults = {};
        gChosen = gProven = gBeforeKnown = gFirstLogged = false;
        gPrevious = View{};
        gPreviousFrame = 0;
        gWatched = gMissed = gSearches = gReports = gRestarts = gLeftAlone = gFrameDraws = gUnfed = gSmaller = gSearchRead = gInexact = 0;
        gLargest = 0;
        gTally = Tally{};
        std::lock_guard plan(gPlanMutex);
        gPlan.reset();
        gVersion.fetch_add(1, std::memory_order_acq_rel);
    } catch (...) {}
    gDevice.store(VK_NULL_HANDLE, std::memory_order_release);
}

// ---------------------------------------------------------------- memory
void Mapped(VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void* data) noexcept
{
    if (!memory || !data) return;
    try {
        std::unique_lock lock(gMemory);
        gMappings[memory] = {static_cast<const uint8_t*>(data), offset, size};
    } catch (...) {}
}
void Unmapped(VkDeviceMemory memory) noexcept
{
    if (!memory) return;
    try {
        std::unique_lock lock(gMemory);
        gMappings.erase(memory);
    } catch (...) {}
}
void BufferCreated(const VkBufferCreateInfo& info, VkBuffer buffer) noexcept
{
    // What a shader reads constants from, and what those are copied from.
    constexpr VkBufferUsageFlags wanted = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
        | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    // VkBufferUsageFlags2CreateInfoKHR takes the place of `usage`: then it is followed whatever it is for.
    if (!buffer || (info.usage && !(info.usage & wanted))) return;
    try {
        std::unique_lock lock(gMemory);
        gBuffers[buffer] = {info.size, VK_NULL_HANDLE, 0, 0};
    } catch (...) {}
}
void BufferBound(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) noexcept
{
    try {
        std::unique_lock lock(gMemory);
        if (const auto found = gBuffers.find(buffer); found != gBuffers.end())
        {
            found->second.memory = memory;
            found->second.at = offset;
        }
    } catch (...) {}
}
void BufferAddress(VkBuffer buffer, VkDeviceAddress address) noexcept
{
    if (!address) return;
    try {
        std::unique_lock lock(gMemory);
        const auto found = gBuffers.find(buffer);
        if (found == gBuffers.end() || found->second.address == address) return;
        found->second.address = address;
        gAddresses[address] = buffer;
    } catch (...) {}
}
void BufferDestroyed(VkBuffer buffer) noexcept
{
    if (!buffer) return;
    try {
        {
            std::unique_lock lock(gMemory);
            const auto found = gBuffers.find(buffer);
            if (found == gBuffers.end()) return;
            if (const auto named = gAddresses.find(found->second.address); found->second.address && named != gAddresses.end() && named->second == buffer)
                gAddresses.erase(named);
            gBuffers.erase(found);
        }
        std::lock_guard state(gState);
        gPieces.erase(buffer);
    } catch (...) {}
}

// ---------------------------------------------------------------- descriptors
void LayoutCreated(const VkDescriptorSetLayoutCreateInfo& info, VkDescriptorSetLayout layout) noexcept
{
    if (!layout) return;
    try {
        Layout made;
        std::vector<Dynamic> dynamics;
        for (uint32_t i = 0; i < info.bindingCount && info.pBindings; ++i)
        {
            bool storage = false, dynamic = false;
            if (!BufferType(info.pBindings[i].descriptorType, storage, dynamic)) continue;
            made.buffers = true;
            if (dynamic) dynamics.push_back({info.pBindings[i].binding, info.pBindings[i].descriptorCount});
        }
        // Their offsets come in the order of the binding numbers, however the layout lists them.
        std::sort(dynamics.begin(), dynamics.end(), [](const Dynamic& a, const Dynamic& b) { return a.binding < b.binding; });
        if (!dynamics.empty()) made.dynamics = std::make_shared<const std::vector<Dynamic>>(std::move(dynamics));
        std::unique_lock lock(gSets);
        gLayouts[layout] = std::move(made);
    } catch (...) {}
}
void LayoutDestroyed(VkDescriptorSetLayout layout) noexcept
{
    if (!layout) return;
    try {
        std::unique_lock lock(gSets);
        gLayouts.erase(layout);
    } catch (...) {}
}
void SetsAllocated(const VkDescriptorSetAllocateInfo& info, const VkDescriptorSet* sets) noexcept
{
    if (!sets || !info.pSetLayouts) return;
    try {
        std::unique_lock lock(gSets);
        if (gContents.size() > kMostSets) gContents.clear();
        for (uint32_t i = 0; i < info.descriptorSetCount; ++i)
        {
            const auto layout = gLayouts.find(info.pSetLayouts[i]);
            // The handle may have been another set's before.
            if (layout == gLayouts.end() || !layout->second.buffers) { gContents.erase(sets[i]); continue; }
            Content& content = gContents[sets[i]];
            content.bounds.clear();
            content.dynamics = layout->second.dynamics;
        }
    } catch (...) {}
}
void SetsWritten(uint32_t writes, const VkWriteDescriptorSet* write, uint32_t copies, const VkCopyDescriptorSet* copy) noexcept
{
    // Most writes are images: nothing is locked for them.
    bool buffers = copies && copy;
    for (uint32_t i = 0; i < writes && write && !buffers; ++i)
    {
        bool storage = false, dynamic = false;
        buffers = BufferType(write[i].descriptorType, storage, dynamic);
    }
    if (!buffers) return;
    try {
        std::unique_lock lock(gSets);
        for (uint32_t i = 0; i < writes && write; ++i)
        {
            bool storage = false, dynamic = false;
            if (BufferType(write[i].descriptorType, storage, dynamic)) Put(gContents[write[i].dstSet].bounds, write[i]);
        }
        for (uint32_t i = 0; i < copies && copy; ++i)
        {
            const auto from = gContents.find(copy[i].srcSet);
            if (from == gContents.end()) continue;
            std::vector<Bound> moved;
            for (const Bound& bound : from->second.bounds)
                if (bound.binding == copy[i].srcBinding && bound.element >= copy[i].srcArrayElement && bound.element - copy[i].srcArrayElement < copy[i].descriptorCount)
                {
                    moved.push_back(bound);
                    moved.back().binding = copy[i].dstBinding;
                    moved.back().element = bound.element - copy[i].srcArrayElement + copy[i].dstArrayElement;
                }
            if (moved.empty()) continue;
            std::vector<Bound>& to = gContents[copy[i].dstSet].bounds;
            for (const Bound& bound : moved) Put(to, bound);
        }
    } catch (...) {}
}
void TemplateCreated(const VkDescriptorUpdateTemplateCreateInfo& info, VkDescriptorUpdateTemplate made) noexcept
{
    if (!made) return;
    try {
        Template own;
        own.compute = info.templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR && info.pipelineBindPoint != VK_PIPELINE_BIND_POINT_GRAPHICS;
        for (uint32_t i = 0; i < info.descriptorUpdateEntryCount && info.pDescriptorUpdateEntries; ++i)
        {
            const VkDescriptorUpdateTemplateEntry& from = info.pDescriptorUpdateEntries[i];
            TemplateEntry entry{from.dstBinding, from.dstArrayElement, from.descriptorCount, false, false, from.offset, from.stride};
            if (BufferType(from.descriptorType, entry.storage, entry.dynamic)) own.entries.push_back(entry);
        }
        std::unique_lock lock(gSets);
        gTemplates[made] = std::move(own);
    } catch (...) {}
}
void TemplateDestroyed(VkDescriptorUpdateTemplate gone) noexcept
{
    if (!gone) return;
    try {
        std::unique_lock lock(gSets);
        gTemplates.erase(gone);
    } catch (...) {}
}
void SetWritten(VkDescriptorSet set, VkDescriptorUpdateTemplate by, const void* data) noexcept
{
    if (!set || !data) return;
    try {
        std::unique_lock lock(gSets);
        const auto own = gTemplates.find(by);
        if (own == gTemplates.end() || own->second.entries.empty()) return;
        Put(gContents[set].bounds, own->second.entries, data);
    } catch (...) {}
}

// ---------------------------------------------------------------- recording
void Begun(VkCommandBuffer command, const VkCommandBufferBeginInfo* info) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording) return;
    recording->Reset();
    recording->inherits = info && (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT);
}
void SetsBound(VkCommandBuffer command, bool compute, uint32_t first, uint32_t count, const VkDescriptorSet* sets, uint32_t offsets, const uint32_t* offset) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording || !sets) return;
    try {
        if (compute)
        {
            Refresh(*recording);
            if (!recording->plan || !recording->plan->motion || recording->motions >= kMotions) return;
        }
        std::shared_lock lock(gSets, std::defer_lock);
        if (offsets || compute) lock.lock();
        uint32_t used = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t index = first + i;
            BoundSet passing;           // of a compute pass, which has sets of its own
            BoundSet& bound = compute || index >= kSets ? passing : recording->sets[index];
            bound.set = sets[i];
            bound.pushed = false;
            bound.offsets = 0;
            if (offsets)
            {
                const auto content = gContents.find(sets[i]);
                uint32_t own = 0;
                if (content != gContents.end() && content->second.dynamics)
                    for (const Dynamic& dynamic : *content->second.dynamics) own += dynamic.count;
                for (uint32_t at = 0; at < own && used + at < offsets && at < kOffsets && offset; ++at) bound.offset[bound.offsets++] = offset[used + at];
                used += own;
            }
            if (!compute)
            {
                if (index < kSets && (!recording->plan || recording->plan->search || (recording->plan->sets >> index & 1u))) recording->changed = true;
                continue;
            }
            EachBound(bound, [&](const Bound& own, VkDeviceSize at) {
                if (own.storage || RangeOf(own) != kReprojectionBytes || recording->motions >= kMotions) return;
                Event event;
                event.kind = Kind::eMotion;
                event.version = recording->plan->version;
                event.firstRef = uint32_t(recording->refs.size());
                event.refs = 1;
                Ref ref;
                ref.buffer = own.buffer;
                ref.offset = at;
                ref.bytes = kReprojectionBytes;
                recording->refs.push_back(ref);
                recording->events.push_back(event);
                ++recording->motions;
            });
        }
    } catch (...) {}
}
namespace
{
BoundSet* PushedSet(Recording& recording, uint32_t set)
{
    if (set >= kSets) return nullptr;
    BoundSet& bound = recording.sets[set];
    // A push adds to what was pushed before it.
    if (!bound.pushed) bound.own.clear();
    bound.pushed = true;
    bound.set = VK_NULL_HANDLE;
    bound.offsets = 0;
    if (!recording.plan || recording.plan->search || (recording.plan->sets >> set & 1u)) recording.changed = true;
    return &bound;
}
}
void SetPushed(VkCommandBuffer command, uint32_t set, uint32_t writes, const VkWriteDescriptorSet* write) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording || !write) return;
    try {
        if (BoundSet* const bound = PushedSet(*recording, set))
            for (uint32_t i = 0; i < writes; ++i) Put(bound->own, write[i]);
    } catch (...) {}
}
void SetPushed(VkCommandBuffer command, uint32_t set, VkDescriptorUpdateTemplate by, const void* data) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording || !data) return;
    try {
        std::shared_lock lock(gSets);
        const auto own = gTemplates.find(by);
        if (own == gTemplates.end() || own->second.compute) return;
        if (BoundSet* const bound = PushedSet(*recording, set)) Put(bound->own, own->second.entries, data);
    } catch (...) {}
}
void Pushed(VkCommandBuffer command, uint32_t offset, uint32_t size, const void* values) noexcept
{
    if (!values || offset >= kPushBytes) return;
    Recording* const recording = NotedIn(command);
    if (!recording) return;
    const uint32_t bytes = std::min(size, kPushBytes - offset);
    std::memcpy(recording->push.data() + offset, values, bytes);
    recording->pushSize = std::max(recording->pushSize, offset + bytes);
    if (!recording->plan || recording->plan->search || recording->plan->push) recording->changed = true;
}
void ViewportSet(VkCommandBuffer command, const VkViewport& viewport) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording) return;
    if (!recording->viewportKnown || recording->viewportWidth != viewport.width || recording->viewportHeight != viewport.height) recording->changed = true;
    recording->viewportKnown = true;
    recording->viewportWidth = viewport.width;
    recording->viewportHeight = viewport.height;
}
void PassBegins(VkCommandBuffer command, VkImage depth, uint32_t width, uint32_t height) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording) return;
    recording->inside = true;
    recording->depth = depth;
    recording->depthWidth = width;
    recording->depthHeight = height;
    recording->scene = depth && live_policy::SceneSized(width, height, gOutputWidth.load(std::memory_order_relaxed), gOutputHeight.load(std::memory_order_relaxed));
    recording->changed = true;
    recording->last = -1;
}
void PassEnds(VkCommandBuffer command) noexcept
{
    if (Recording* const recording = NotedIn(command)) recording->inside = false;
}
void Drawn(VkCommandBuffer command, uint32_t draws) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording || !draws || !(recording->inside ? recording->scene : recording->inherits)) return;
    try {
        Refresh(*recording);
        if (!recording->plan) return;
        if (!recording->changed)
        {
            if (recording->last >= 0) recording->events[size_t(recording->last)].draws += draws;
            return;
        }
        const Plan& plan = *recording->plan;
        if (recording->notes >= (plan.search ? kSearchNotes : kNotes))
        {
            recording->last = -1;
            return;
        }
        recording->changed = false;
        Event event;
        event.kind = Kind::eDraw;
        event.version = plan.version;
        event.depth = recording->depth;
        event.inherits = !recording->inside;
        event.down = !recording->viewportKnown || recording->viewportHeight > 0.0f;
        event.width = recording->viewportKnown ? uint32_t(std::max(recording->viewportWidth, 0.0f)) : recording->depthWidth;
        event.height = recording->viewportKnown ? uint32_t(std::fabs(recording->viewportHeight)) : recording->depthHeight;
        event.draws = draws;
        event.firstRef = uint32_t(recording->refs.size());
        const size_t bytes = recording->bytes.size();
        if (plan.search) NoteEverything(*recording, event);
        else NoteWanted(*recording, event);
        if (recording->last >= 0)
        {
            Event& before = recording->events[size_t(recording->last)];
            bool same = before.refs == event.refs && before.width == event.width && before.height == event.height && before.down == event.down;
            for (uint32_t i = 0; i < event.refs && same; ++i)
                same = SameBlock(recording->refs[size_t(before.firstRef) + i], recording->refs[size_t(event.firstRef) + i])
                    && recording->refs[size_t(before.firstRef) + i].slot == recording->refs[size_t(event.firstRef) + i].slot;
            if (same)
            {
                before.draws += draws;
                recording->refs.resize(event.firstRef);
                recording->bytes.resize(bytes);
                return;
            }
        }
        recording->last = int(recording->events.size());
        recording->events.push_back(event);
        ++recording->notes;
    } catch (...) { recording->last = -1; }
}
void Copied(VkCommandBuffer command, VkBuffer from, VkBuffer to, uint32_t count, const VkBufferCopy* regions) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording || !regions) return;
    try {
        Refresh(*recording);
        if (!recording->plan || !recording->plan->copies) return;
        for (uint32_t i = 0; i < count && recording->copies < kCopies; ++i)
        {
            if (regions[i].size < 64) continue;
            Event event;
            event.kind = Kind::eCopy;
            event.from = from;
            event.to = to;
            event.fromOffset = regions[i].srcOffset;
            event.toOffset = regions[i].dstOffset;
            event.size = regions[i].size;
            recording->events.push_back(event);
            ++recording->copies;
        }
    } catch (...) {}
}
void Updated(VkCommandBuffer command, VkBuffer to, VkDeviceSize offset, VkDeviceSize size, const void* data) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording || !data || size < 64 || size > kBlockBytes) return;
    try {
        Refresh(*recording);
        if (!recording->plan || !recording->plan->copies || recording->copies >= kCopies) return;
        Event event;
        event.kind = Kind::eCopy;
        event.to = to;
        event.toOffset = offset;
        event.size = size;
        event.own = uint32_t(recording->bytes.size());
        recording->bytes.insert(recording->bytes.end(), static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size_t(size));
        recording->events.push_back(event);
        ++recording->copies;
    } catch (...) {}
}
void Executed(VkCommandBuffer primary, const VkCommandBuffer* secondaries, uint32_t count) noexcept
{
    Recording* const recording = NotedIn(primary);
    if (!recording || !secondaries) return;
    try {
        for (uint32_t i = 0; i < count; ++i)
        {
            Recording* own = nullptr;
            {
                std::shared_lock lock(gRecordingsMutex);
                if (const auto found = gRecordings.find(secondaries[i]); found != gRecordings.end()) own = found->second.get();
            }
            if (!own || own == recording) continue;
            own->over = true;
            const uint32_t refs = uint32_t(recording->refs.size()), bytes = uint32_t(recording->bytes.size());
            recording->refs.insert(recording->refs.end(), own->refs.begin(), own->refs.end());
            for (size_t at = refs; at < recording->refs.size(); ++at) recording->refs[at].own += bytes;
            recording->bytes.insert(recording->bytes.end(), own->bytes.begin(), own->bytes.end());
            for (Event event : own->events)
            {
                event.firstRef += refs;
                if (event.own != UINT32_MAX) event.own += bytes;
                if (event.kind == Kind::eDraw && event.inherits)
                {
                    // It draws into the pass it is run in.
                    if (!recording->inside || !recording->scene) continue;
                    event.inherits = false;
                    event.depth = recording->depth;
                    if (!event.width || !event.height) { event.width = recording->depthWidth; event.height = recording->depthHeight; }
                }
                recording->events.push_back(event);
            }
        }
        recording->last = -1;
        recording->changed = true;
    } catch (...) {}
}
void Unread(Way way) noexcept { gUnread[size_t(way)].fetch_add(1, std::memory_order_relaxed); }

void Called(VkCommandBuffer command, uint64_t serial, const Call& call) noexcept
{
    Recording* const recording = NotedIn(command);
    if (!recording) return;
    try {
        Event event;
        event.kind = Kind::eCall;
        event.serial = serial;
        event.call = call;
        recording->events.push_back(event);
        recording->last = -1;
        recording->changed = true;
    } catch (...) {}
}

// ---------------------------------------------------------------- the submission and the present
void Submitted(const VkCommandBuffer* commands, uint32_t count) noexcept
{
    if (!commands || !count) return;
    try {
        std::lock_guard lock(gState);
        const int64_t from = Ticks();
        for (uint32_t i = 0; i < count; ++i)
        {
            Recording* recording = nullptr;
            {
                std::shared_lock own(gRecordingsMutex);
                if (const auto found = gRecordings.find(commands[i]); found != gRecordings.end()) recording = found->second.get();
            }
            if (!recording) continue;
            if (!recording->events.empty()) Process(*recording);
            recording->over = true;
        }
        gTally.frame += Ticks() - from;
    } catch (...) {}
}
void Present(uint32_t width, uint32_t height, bool fed) noexcept
{
    if (!Follows()) return;
    gOutputWidth.store(width, std::memory_order_relaxed);
    gOutputHeight.store(height, std::memory_order_relaxed);
    try {
        std::lock_guard lock(gState);
        if (!gPlan) StartSearch();
        detail::watching.store(true, std::memory_order_release);
        gUnfed = fed ? 0u : std::min(gUnfed + 1u, UINT32_MAX / 2);
        if (gUnfed >= kUnfed) FrameEnds(Call{}, 0);
    } catch (...) {}
}

bool Of(uint64_t serial, Frame& out) noexcept
{
    if (!serial) return false;
    try {
        std::lock_guard lock(gState);
        // The last one: the observer copies a frame's depth more than once.
        for (size_t back = 1; back <= gResults.size(); ++back)
        {
            const Result& own = gResults[(gNextResult + gResults.size() - back) % gResults.size()];
            if (own.serial != serial) continue;
            out = own.frame;
            return true;
        }
    } catch (...) {}
    return false;
}
void Describe(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    try {
        std::lock_guard lock(gState);
        if (!Follows()) { snprintf(text, count, "camera=none"); return; }
        const Contender* const own = gContenders.empty() ? nullptr : &gContenders[0];
        snprintf(text, count, "camera=%s places=%zu source=%d jitter=%u/%u small_calls=%u", !own ? "search" : !gChosen ? "watch" : gProven ? "proven" : "unproven",
            gContenders.size(), own ? int(own->place.slot.source) : -1, own ? own->jitter.Same() : 0u, own ? own->jitter.Asked() : 0u, gLeftAlone);
    } catch (...) { text[0] = '\0'; }
}
}
