#pragma once

#include <array>
#include <cstdint>
#include <cmath>
#include <dxgiformat.h>

namespace scene_feed::layers
{
// Only identical, single-sample, full-size display images are comparable.
// The two APIs may expose the same storage through their linear or sRGB view.
inline DXGI_FORMAT Storage(DXGI_FORMAT f) noexcept
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: return f;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
// A texture without a type of its own that can be read as such an image.
inline bool Holds(DXGI_FORMAT texture, DXGI_FORMAT image) noexcept
{
    return texture == image || (texture == DXGI_FORMAT_R8G8B8A8_TYPELESS && image == DXGI_FORMAT_R8G8B8A8_UNORM)
        || (texture == DXGI_FORMAT_B8G8R8A8_TYPELESS && image == DXGI_FORMAT_B8G8R8A8_UNORM);
}
template<class Viewport> bool Full(const Viewport& v, uint32_t w, uint32_t h) noexcept
{
    return w && h && std::fabs(v.TopLeftX) < 0.01f && std::fabs(v.TopLeftY) < 0.01f
        && std::fabs(v.Width - float(w)) < 0.01f && std::fabs(v.Height - float(h)) < 0.01f;
}

enum class Draw : uint8_t { Unknown, Opaque, Alpha };
enum class Step : uint8_t { Ignore, Save, Continue, Cancel };
struct Sequence
{
    uintptr_t target = 0;
    uint32_t draws = 0;
    bool scene = false, saved = false;
    void Clear() noexcept { *this = {}; }
    void Scene(uintptr_t id) noexcept { *this = {}; target = id; scene = id != 0; }
    Step Observe(uintptr_t id, Draw kind, uint32_t vertices, uint32_t instances) noexcept
    {
        if (!id || !vertices || !instances) return Step::Ignore;
        if (kind == Draw::Opaque && instances == 1 && (vertices == 3 || vertices == 4 || vertices == 6)) {
            Scene(id);
            return Step::Cancel;
        }
        if (kind != Draw::Alpha || vertices < 6 || vertices % 3 || !scene || id != target) {
            Clear();
            return Step::Cancel;
        }
        return ++draws == 1 ? Step::Save : Step::Continue;
    }
    bool Complete(uintptr_t id) const noexcept { return id && id == target && scene && saved && draws; }
};

// offscreenhud.1: many games finish their picture in a texture of their own, draw the interface over it there and copy the result
// to the screen last (God of War, 26 Dec 2026). What the back buffer gets then holds the interface already. The texture that last
// copy reads is followed like the back buffer itself.
//
// apartlayer.1: other games draw their interface into a texture of its own and lay it over the scene in the pass that fills the
// screen (Elden Ring, 26 Dec 2026). No picture without it exists then, and the pass has to be drawn once more with that texture
// empty. Which of the pictures the pass reads it is, is told by what is done to it in each frame: it is cleared, only flat things
// are drawn over that, blended, and no whole picture is put there.
struct Apart
{
    uint32_t laid = 0;          // draws blended over what is there, without a depth test
    uint32_t solid = 0;         // draws with one
    uint32_t filled = 0;        // whole pictures
    bool cleared = false;
};
inline constexpr uint32_t kSureApart = 3;
// The frames that spoke for it, less those that spoke against it. One with the interface hidden, or with a menu's background in it,
// says nothing.
inline uint32_t Apartness(uint32_t score, const Apart& frame) noexcept
{
    if (!frame.laid && !frame.solid && !frame.filled) return score;
    if (!frame.cleared || frame.solid > frame.laid) return score ? score - 1 : 0;
    return !frame.filled && frame.laid && score < 30 ? score + 1 : score;
}
// At least about half as wide and as high as the target of the pass.
inline bool LargePart(uint64_t width, uint64_t height, uint32_t ofWidth, uint32_t ofHeight, uint32_t share = 45) noexcept
{
    return ofWidth && ofHeight && width * 100 >= uint64_t(ofWidth) * share && height * 100 >= uint64_t(ofHeight) * share;
}

// What a full-screen draw reads, to tell whose picture it shows.
struct Read { uintptr_t id = 0; uint32_t width = 0, height = 0; DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; };
inline constexpr int kNoPicture = -1, kSeveralPictures = -2;
// The one picture among them: of at least about half the display's size across and down, for a scene drawn smaller than it. What
// is blurred over it (bloom, at half the size, in light) may come beside a larger one. Anything else that large, or in the
// display's own eight bits, may be the interface: which one is the scene is not guessed.
inline int Picture(const Read* reads, uint32_t count, uint32_t width, uint32_t height) noexcept
{
    const auto part = [&](const Read& read, uint32_t share) { return LargePart(read.width,read.height,width,height,share); };
    const auto light = [](DXGI_FORMAT f) {
        return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS || f == DXGI_FORMAT_R11G11B10_FLOAT
            || f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R32G32B32A32_TYPELESS || f == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    };
    int one = kNoPicture, large = kNoPicture;
    uint32_t seen = 0, larger = 0;
    bool plain = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (!part(reads[i],45)) continue;
        ++seen;
        one = int(i);
        plain = plain || !light(reads[i].format);
        if (part(reads[i],75)) { ++larger; large = int(i); }
    }
    if (seen <= 1) return one;
    return larger == 1 && !plain ? large : kSeveralPictures;
}

// One such texture within a frame. `picture`: the draw replaced all of it, out of one picture.
struct Offscreen
{
    uintptr_t id = 0;
    uint32_t over = 0;          // draws over the finished picture
    bool drawn = false;         // drawn into this frame at all
    bool scene = false, saved = false;
    void Clear() noexcept { over = 0; drawn = scene = saved = false; }
    Step Draw(bool picture) noexcept
    {
        drawn = true;
        if (picture) {
            scene = true;
            saved = false;
            over = 0;
            return Step::Cancel;
        }
        // Whatever comes over a finished picture may be its interface, however it blends. The display's own picture is compared
        // with the one before it all the same (Proof).
        if (!scene) return Step::Ignore;
        return ++over == 1 ? Step::Save : Step::Continue;
    }
    // Nothing was drawn over the picture in it, or it was made without a draw (a compute pass, an upscaler).
    bool Whole() const noexcept { return drawn ? scene && !over : true; }
    bool Kept() const noexcept { return scene && saved && over; }
};

// offscreenhud.2: a DirectX 12 game records its frame in lists, on any of its threads, and submits them later. What one list does
// with such a texture is noted as it is recorded, and the notes add up to the frame's in the order the lists run.
struct ListShare
{
    bool drawn = false;
    bool replaced = false;      // a finished picture was put there in this list, and `over` counts from that
    bool lost = false;          // what it holds is not known: cleared, or written in a way that is not followed
    bool saved = false;         // the picture before the first of `over` is kept
    uint32_t over = 0;
    Step Draw(bool picture) noexcept
    {
        drawn = true;
        if (picture) {
            replaced = true;
            lost = saved = false;
            over = 0;
            return Step::Cancel;
        }
        if (lost) return Step::Ignore;
        return ++over == 1 ? Step::Save : Step::Continue;
    }
    void Lose() noexcept
    {
        drawn = lost = true;
        replaced = saved = false;
        over = 0;
    }
};
struct Frame : Offscreen
{
    // The kept picture is one a list took that had not put the picture there itself. It could not know that it was the first to
    // draw over it. Such lists share one image, so a second one of them spoils it.
    bool guessed = false;
    void Add(const ListShare& list) noexcept
    {
        if (!list.drawn) return;
        if (list.lost || list.replaced) {
            Clear();
            guessed = false;
            drawn = true;
            scene = list.replaced;
            over = list.over;
            saved = list.saved;
            return;
        }
        drawn = true;
        if (!scene || !list.over) return;
        if (!over) {
            saved = list.saved;
            guessed = true;
        } else if (guessed && list.saved) saved = false;
        over += list.over;
    }
};

inline constexpr uint32_t kColumns = 128, kRows = 72, kPoints = kColumns * kRows;
// One 32-bit word per sample. The top bit marks a difference between
// the clean and final RGB. The low byte is the pre-overlay brightness.
class Proof
{
    // steadylayer.1: a part of a known interface that slides in, a hint or a health bar, is in another place each frame. That
    // began the proof anew, and with it a second without that picture (God of War, 26 Dec 2026). So many frames of it are let go by.
    static constexpr uint32_t kSlides = 16;
    std::array<uint32_t,kPoints> previous_{};
    uint32_t good_ = 0, slides_ = 0;
    bool have_ = false, quiet_ = false;
    uint64_t last_ = 0;
public:
    void Reset() noexcept { good_ = slides_ = 0; have_ = quiet_ = false; last_ = 0; }
    // A frame that is known to have nothing over its picture. It was not compared.
    void Quiet(uint64_t frame) noexcept
    {
        if (!frame || frame <= last_) return;
        if (frame - last_ > 12) Reset();
        if (good_ < 4) ++good_;
        have_ = false;
        quiet_ = true;
        last_ = frame;
    }
    bool Ready(uint64_t frame) const noexcept { return good_ >= 3 && frame >= last_ && frame - last_ <= 12; }
    bool Count(uint32_t changed, uint32_t common, uint32_t previous, uint32_t moving, uint64_t frame) noexcept
    {
        if (!frame || frame <= last_) return false;
        if (changed > kPoints || previous > kPoints || common > changed || common > previous
            || changed + previous - common > kPoints || moving > kPoints - (changed + previous - common)) {
            Reset();
            return false;
        }
        if (frame - last_ > 12) Reset();
        const bool sparse = changed >= 3 && changed * 4 < kPoints;
        // offscreenhud.1: an interface that is hidden, or faded away. The two are the same picture then, whatever it is, and the one
        // before the interface is the one shown. When it comes back it is where the proof goes on.
        const bool quiet = changed < 3;
        const bool stays = sparse && (quiet_ || (have_ && common * 3 >= previous + changed));
        if (quiet) {
            good_ = good_ < 4 ? good_ + 1 : good_;
            slides_ = 0;
        } else if (sparse && !stays && good_ >= 3 && slides_ < kSlides) ++slides_;
        else if (!sparse || !stays) good_ = slides_ = 0;
        else {
            if (slides_) --slides_;
            if (moving >= kPoints / 40 && good_ < 4) ++good_;
        }
        have_ = sparse;
        quiet_ = quiet;
        last_ = frame;
        return Ready(frame);
    }
    bool Add(const uint32_t* samples, uint64_t frame) noexcept
    {
        if (!samples || !frame || frame <= last_) return false;
        if (frame - last_ > 12) Reset();
        uint32_t changed = 0, common = 0, previous = 0, moving = 0;
        for (uint32_t i = 0; i < kPoints; ++i) {
            const auto p = previous_[i], s = samples[i];
            const bool before = (p >> 31) != 0, now = (s >> 31) != 0;
            previous += before;
            changed += now;
            common += before && now;
            moving += !before && !now && std::abs(int(p & 255u) - int(s & 255u)) >= 8;
            previous_[i] = s;
        }
        return Count(changed,common,previous,moving,frame);
    }
};
}
