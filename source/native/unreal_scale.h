#pragma once
// dlssquality.2: Unreal Engine's render scale (r.ScreenPercentage) of the game this DLL runs in, read and set in memory.
// unreal_scale_policy.h has how it is found; dlss_quality uses it to change a running game's DLSS quality.
#include "dlss_quality_policy.h"

namespace unreal_scale
{
using LogCallback = void (*)(const wchar_t*);
void SetLogCallback(LogCallback callback) noexcept;

// Looks for the variable once, in the game's executable: a fraction of a second, on the calling thread, and no search of
// the heap. True once it is found. While the engine has not made the variable yet, a later call looks again. False for
// good in a game that is not an Unreal one, or whose variable is not where its own class says.
bool Find() noexcept;

// The percentage, when both of the engine's copies agree.
bool Read(float& percent) noexcept;
// Both copies at once, and only while they are still `expected`.
bool Exchange(float expected, float wanted) noexcept;

// dlssquality.4: true: the engine's buffers keep their largest size (r.SceneRenderTargetResizeMethod 2), so that a new
// scale allocates nothing. False: the game's own setting again, unless the game changed it meanwhile.
void KeepBuffers(bool keep) noexcept;

const dlss_quality::EngineScale& Engine() noexcept;
}
