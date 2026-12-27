// camerawrites.1: what a game wrote into its constant buffers, kept by buffer (scene_feed/constant_copies.h). A frame like
// God of War's, whose camera is written before a thousand other buffers; partial writes; the two limits; and a long run of
// writes beside a plain model of the same thing.
#include "scene_feed/constant_copies.h"
#include <cstdint>
#include <cstdio>
#include <list>
#include <map>
#include <random>
#include <string>
#include <vector>

using scene_feed::ConstantCopies;

namespace
{
int failures = 0;
void Check(bool condition, const std::string& what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) ++failures;
}
// Buffers as a heap hands them out.
const void* Buffer(uint32_t index) { return reinterpret_cast<const void*>(uintptr_t(0x1F4A2C3D000ull) + uintptr_t(index) * 0x90); }
std::vector<float> Values(uint32_t floats, float first)
{
    std::vector<float> values(floats);
    for (uint32_t index = 0; index < floats; ++index) values[index] = first + float(index);
    return values;
}
bool Holds(const ConstantCopies& copies, const void* buffer, const std::vector<float>& values)
{
    const ConstantCopies::Copy* const copy = copies.Find(buffer);
    return copy && copy->buffer == buffer && copy->floats == values.size()
        && !std::memcmp(copy->values, values.data(), values.size() * sizeof(float));
}

void Writes()
{
    ConstantCopies copies;
    Check(!copies.Find(Buffer(1)) && !copies.Find(nullptr) && !copies.Writes() && !copies.Buffers(), "an empty store holds nothing");
    const std::vector<float> first = Values(156, 1.0f), second = Values(156, 1000.0f);
    Check(copies.Write(Buffer(1), 156, 0, first.data(), 156, true) && Holds(copies, Buffer(1), first), "a whole write");
    Check(copies.Find(Buffer(1))->updated && copies.Find(Buffer(1))->written == 1 && copies.Writes() == 1, "how and when it was written");
    Check(copies.Write(Buffer(1), 156, 0, second.data(), 156, false) && Holds(copies, Buffer(1), second) && copies.Buffers() == 1
        && !copies.Find(Buffer(1))->updated && copies.Find(Buffer(1))->written == 2, "written again, the other way");
    Check(!copies.Find(Buffer(2)), "another buffer is another");

    // A part of a buffer: the rest of it stays, and is nothing where it was never seen.
    std::vector<float> wanted = second;
    for (uint32_t index = 0; index < 16; ++index) wanted[64 + index] = first[index];
    Check(copies.Write(Buffer(1), 156, 64, first.data(), 16, true) && Holds(copies, Buffer(1), wanted), "a part written over a whole");
    std::vector<float> part(156, 0.0f);
    for (uint32_t index = 0; index < 16; ++index) part[64 + index] = first[index];
    Check(copies.Write(Buffer(3), 156, 64, first.data(), 16, true) && Holds(copies, Buffer(3), part), "a part of a buffer not seen before");

    // A new buffer where a released one was, of another size: nothing of the old one is left.
    std::vector<float> small(32, 0.0f);
    small[0] = first[0];
    Check(copies.Write(Buffer(1), 32, 0, first.data(), 1, true) && Holds(copies, Buffer(1), small) && copies.Buffers() == 2,
        "another size at the same address");

    // More than is kept of a buffer, and what cannot be kept.
    const std::vector<float> large = Values(ConstantCopies::kMostFloats + 100, 5.0f);
    Check(copies.Write(Buffer(4), uint32_t(large.size()), 0, large.data(), uint32_t(large.size()), false)
        && Holds(copies, Buffer(4), {large.begin(), large.begin() + ConstantCopies::kMostFloats}), "the first 16 KB of a larger buffer");
    Check(!copies.Write(Buffer(5), uint32_t(large.size()), ConstantCopies::kMostFloats, large.data(), 4, false) && !copies.Find(Buffer(5)),
        "a write past them");
    Check(!copies.Write(nullptr, 16, 0, first.data(), 16, false) && !copies.Write(Buffer(5), 16, 0, nullptr, 16, false)
        && !copies.Write(Buffer(5), 16, 16, first.data(), 1, false) && !copies.Write(Buffer(5), 16, 0, first.data(), 0, false),
        "no buffer, no data, past the end, nothing");
}

// The camera's buffer is written before the pass, and a buffer for each of a thousand pieces of constants after it.
void GodOfWar()
{
    ConstantCopies copies;
    bool kept = true;
    for (uint32_t frame = 0; frame < 200; ++frame) {
        const std::vector<float> view = Values(156, float(frame) * 7.0f);
        copies.Write(Buffer(frame % 5), 156, 0, view.data(), 156, true);
        for (uint32_t object = 0; object < 1000; ++object) {
            const std::vector<float> constants = Values(16 + object % 7 * 16, float(object));
            copies.Write(Buffer(100 + object), uint32_t(constants.size()), 0, constants.data(), uint32_t(constants.size()), true);
        }
        kept = kept && Holds(copies, Buffer(frame % 5), view);
    }
    Check(kept, "the camera's buffer is there after a thousand others, every frame");
    Check(copies.Buffers() == 1005 && !copies.MadeWay(), "every buffer of the frame has its own place");
}

void Limits()
{
    ConstantCopies copies;
    const std::vector<float> values = Values(16, 0.5f);
    for (uint32_t index = 0; index < ConstantCopies::kMostBuffers + 10; ++index) copies.Write(Buffer(index), 16, 0, values.data(), 16, true);
    Check(copies.Buffers() == ConstantCopies::kMostBuffers && copies.MadeWay() == 10, "no more buffers than there is room for");
    bool oldest = false, others = true;
    for (uint32_t index = 0; index < 10; ++index) oldest = oldest || copies.Find(Buffer(index));
    for (uint32_t index = 10; index < ConstantCopies::kMostBuffers + 10; ++index) others = others && Holds(copies, Buffer(index), values);
    Check(!oldest && others, "the ones written longest ago made way");

    ConstantCopies heavy;
    const std::vector<float> large = Values(ConstantCopies::kMostFloats, 3.0f);
    constexpr uint32_t kFit = uint32_t(ConstantCopies::kMostBytes / (ConstantCopies::kMostFloats * sizeof(float)));
    bool within = true, last = true;
    for (uint32_t index = 0; index < kFit * 2; ++index) {
        last = last && heavy.Write(Buffer(index), ConstantCopies::kMostFloats, 0, large.data(), ConstantCopies::kMostFloats, true)
            && Holds(heavy, Buffer(index), large);
        within = within && heavy.Bytes() <= ConstantCopies::kMostBytes;
    }
    Check(within && last && heavy.Buffers() == kFit, "no more bytes than there is room for");
    Check(!heavy.Find(Buffer(kFit - 1)) && heavy.Find(Buffer(kFit)), "again the ones written longest ago made way");
}

// Writes of every kind in no order, beside a list and a map that do the same without a thought for speed. The memory limit
// is not reached (the case above has it), so which buffers are held is known exactly.
void BesideAModel()
{
    struct Held { std::vector<float> values; std::list<uint32_t>::iterator place; uint64_t written; };
    ConstantCopies copies;
    std::map<uint32_t, Held> model;
    std::list<uint32_t> order;
    std::mt19937 random(20261226);
    uint64_t writes = 0;
    bool same = true;
    constexpr uint32_t kSizes[] = {16, 32, 64, 156, 256};
    for (uint32_t step = 0; step < 200000 && same; ++step) {
        // Mostly the buffers of a frame, now and then one of far more than there is room for; one in a hundred of another size.
        const uint32_t id = random() % 4 ? random() % 3000 : random() % 20000;
        const uint32_t total = kSizes[(id + (random() % 100 ? 0 : 1)) % std::size(kSizes)];
        const uint32_t first = random() % 3 ? 0 : random() % total;
        const uint32_t floats = first ? 1 + random() % (total - first) : total;
        const std::vector<float> values = Values(floats, float(step));
        auto found = model.find(id);
        if (found != model.end() && found->second.values.size() != total) {
            order.erase(found->second.place);
            model.erase(found);
            found = model.end();
        }
        if (found == model.end()) {
            if (model.size() == ConstantCopies::kMostBuffers) {
                model.erase(order.front());
                order.pop_front();
            }
            found = model.emplace(id, Held{std::vector<float>(total, 0.0f), order.insert(order.end(), id), 0}).first;
        } else order.splice(order.end(), order, found->second.place);
        std::copy(values.begin(), values.end(), found->second.values.begin() + first);
        found->second.written = ++writes;
        same = copies.Write(Buffer(id), total, first, values.data(), floats, true) && copies.Buffers() == model.size()
            && Holds(copies, Buffer(id), found->second.values);
        // Now and then every buffer there ever was.
        for (uint32_t other = 0; same && step % 20000 == 19999 && other < 20000; ++other) {
            const auto held = model.find(other);
            const ConstantCopies::Copy* const copy = copies.Find(Buffer(other));
            same = held == model.end() ? !copy : Holds(copies, Buffer(other), held->second.values) && copy->written == held->second.written;
        }
        if (!same) std::printf("step %u, buffer %u, %u floats from %u of %u\n", step, id, floats, first, total);
    }
    Check(same, "200,000 writes as the model has them");
    Check(copies.Buffers() == ConstantCopies::kMostBuffers && copies.Bytes() <= ConstantCopies::kMostBytes, "and full at the end");
}
}

int main()
{
    Writes();
    GodOfWar();
    Limits();
    BesideAModel();
    std::printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
