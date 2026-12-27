#pragma once
// askagain.1: the DLSS quality of a running game that sets its picture up again when it is made to (asked_scale_policy.h has
// which and how). dlss_quality answers the question that follows with the pick's size.
#include "asked_scale_policy.h"
#include "dlss_quality.h"

namespace asked_scale
{
using LogCallback = void (*)(const wchar_t*);
void SetLogCallback(LogCallback callback) noexcept;
// As red_scale's: puts `hook` in front of a function of the game's executable, and what `original` is for a call before that.
// `which`: up to kHooks of them, each with a place of its own.
inline constexpr uint32_t kHooks = 5;
using HookInstaller = bool (*)(uint32_t which, void* target, void* hook, void** original);
using OriginalReader = void* (*)(uint32_t which);
void SetHookInstaller(HookInstaller installer, OriginalReader reader) noexcept;

// The executable's name says which game it is; its code has the last word.
bool Applies() noexcept;
const dlss_quality::EngineScale& Engine() noexcept;

#ifdef MFG_DLSS_QUALITY_TESTING
namespace testing
{
using SetUp = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t);
dlss_quality::EngineScale Engine(asked_scale_policy::Way way) noexcept;
void Attach(asked_scale_policy::Way way, void* value, SetUp original) noexcept;
uint64_t Call(uint64_t first, uint64_t second) noexcept;
// deep.1: The Witcher 3's two others.
void AttachLayout(SetUp lowest, SetUp layout) noexcept;
uint64_t CallLayout(asked_scale_policy::Layout* answer, uint32_t width, uint32_t height) noexcept;
uint64_t CallLowest(uint32_t kind) noexcept;
using PassOf = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
void AttachPass(uint32_t which, PassOf original) noexcept;
uint64_t CallPass(uint32_t which, void* pass, const void* view) noexcept;
// God of War's: its table, the two plain calls and the pointer to the one that tells its parts; then its two functions.
struct PictureOf
{
    asked_scale_policy::RenderTarget* table;
    uint32_t slots;
    void(__fastcall* wait)();
    void(__fastcall* forget)();
    const uint32_t* width;
    const uint32_t* height;
    void(__fastcall* const* resized)(uint32_t, uint32_t, uint32_t, uint32_t);
    uint64_t(__fastcall* swap)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    uint64_t(__fastcall* create)(asked_scale_policy::RenderTarget*, const void*);
};
void AttachPicture(const PictureOf& picture) noexcept;
uint64_t CallSwap(uint32_t outputWidth, uint32_t outputHeight, uint32_t renderWidth, uint32_t renderHeight) noexcept;
uint64_t CallCreate(asked_scale_policy::RenderTarget* target) noexcept;
uint32_t KeptTargets() noexcept;
uint32_t CameBack() noexcept;   // of the last change's, how many were there before it
void DropTargets() noexcept;
}
#endif
}
