#pragma once
#include "localization.h"
#include "nvidia_mfg_policy.h"
#include "reshade_bridge.h"

namespace ui_dynamic_mfg
{
// A drag can span several fresh snapshots. Preserve its value through the
// release frame without putting an uncommitted target into mode requests.
struct TargetEdit
{
    int value = 0;
    int lastActive = -2;

    void Begin(int saved, int frame) noexcept
    {
        if (lastActive != frame - 1) value = saved;
    }
    void End(int frame, bool active) noexcept
    {
        lastActive = active ? frame : -2;
    }
};

enum class Availability { Checking, Unavailable, Supported };

inline Availability Classify(const MfgUnlockReShadeSnapshot& state) noexcept
{
    // These public Streamline APIs predate eDynamic and its state field:
    // https://github.com/NVIDIA-RTX/Streamline/blob/v2.10.0/include/sl_dlss_g.h
    // Only the observed callable owner's version establishes this negative.
    // A loaded but inactive sibling or an unknown version proves nothing.
    const bool legacyRuntime = state.activeWrapperObserved
        && state.activeWrapperVersionMajor == 2
        && state.activeWrapperVersionMinor <= 10;
    const bool rangeFits = nvidia_mfg_policy::DynamicRangeFits(
        state.numFramesToGenerateMax, state.safeMaximumMultiplier);
    const bool rangeBlocked = state.numFramesToGenerateMax != 0 && !rangeFits;
    const bool ampereLimit = (state.gpuFamily == 2 || state.gpuFamily == 4) && state.safeMaximumMultiplier < 6;

    // A known rejection or limit is already conclusive, even before a newer
    // capability query arrives or while the control bridge is unavailable.
    if (legacyRuntime || rangeBlocked || ampereLimit
        || (state.dynamicMfgSupportKnown && !state.dynamicMfgSupported))
        return Availability::Unavailable;
    if (!state.dynamicMfgSupportKnown || !rangeFits)
        return Availability::Checking;
    return Availability::Supported;
}

// The multiplier Dynamic MFG is presenting now (dynstatus.1). The applied multiplier is only Dynamic's
// ceiling, and DLSSGState reports no current count, so it comes from the FPS row's window: its DLSS and real
// rates cover the same time, so their ratio is the frames presented per real frame. 0 while there is no
// current measurement, or when the nearest whole count is outside 1x..the applied ceiling. A window that
// spans a step reads as the nearer count.
inline uint32_t RunningMultiplier(const MfgUnlockReShadeSnapshot& state) noexcept
{
    if (!state.appliedDynamicMode || !state.appliedFrameGenerationOn || state.appliedRevision == 0
        || state.appliedMultiplier == 0 || state.realFpsMilli == 0 || state.dlssFpsMilli == 0
        || state.fpsSampleAgeMs > 2000)
        return 0;
    const uint64_t real = state.realFpsMilli;
    const uint64_t nearest = (2 * static_cast<uint64_t>(state.dlssFpsMilli) + real) / (2 * real);
    return nearest >= 1 && nearest <= state.appliedMultiplier ? static_cast<uint32_t>(nearest) : 0;
}

// English; the menu translates it with l10n::T.
inline const char* Label(Availability value) noexcept
{
    switch (value)
    {
    case Availability::Supported: return N_("Dynamic");
    case Availability::Unavailable: return N_("Dynamic (unavailable)");
    default: return N_("Dynamic (checking...)");
    }
}
}
