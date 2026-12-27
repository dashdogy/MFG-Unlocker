#pragma once
// orbitdlss.1: Cyberpunk 2077's render scale, read and set in memory, for dlss_quality to change a running game's DLSS
// quality. red_scale_policy.h has how it is found and what is written.
#include "dlss_quality.h"
#include "red_scale_policy.h"

namespace red_scale
{
using LogCallback = void (*)(const wchar_t*);
void SetLogCallback(LogCallback callback) noexcept;
// Puts `hook` in front of a function of the game's executable; `original` calls it. The reader gives the same, for a call
// that comes before the installer is back.
using HookInstaller = bool (*)(void* target, void* hook, void** original);
using OriginalReader = void* (*)();
void SetHookInstaller(HookInstaller installer, OriginalReader reader) noexcept;
// orbitdlss.3: false, the default: a size gets buffers of its own, as when the game's own menu changes it. True: it is drawn
// into the ones there are, which the engine is not ready for everywhere: one of its passes reads a buffer to its full size, and
// what was in it before shows as a faint picture over the drawn part (Cyberpunk 2077 with Ray Reconstruction, 23 Dec 2026).
void SetKeepsBuffers(bool keeps) noexcept;

// The executable's name says which game it is; its code has the last word.
bool Applies() noexcept;
const dlss_quality::EngineScale& Engine() noexcept;

#ifdef MFG_DLSS_QUALITY_TESTING
namespace testing
{
using ComputeSizes = void(__fastcall*)(void* sizes, const void* rect, const void* view);
void Attach(const red_scale_policy::Layout& layout, uintptr_t base, ComputeSizes original) noexcept;
void Call(void* sizes, const void* rect, const void* view) noexcept;
}
#endif
}
