#pragma once

#include "dlssg_preset_policy.h"
#include "reshade_bridge.h"

namespace ui_dlssg_preset
{
inline bool Shown(const MfgUnlockReShadeSnapshot& state) noexcept
{
    // RTX 20/30 prepare their own provider. It can be ready before the
    // first preset read without ever setting activeProviderVersionMajor.
    return state.activeProviderVersionMajor != 0 || state.dlssgPresetReadCount != 0
        || state.ampereProgramReadyMfg;
}

inline uint32_t Selection(const MfgUnlockReShadeSnapshot& state) noexcept
{
    return state.dlssgPresetSelectionFrozen ? state.dlssgPresetLatched : state.dlssgPresetRequested;
}

enum class Status { GameDriver, UnsupportedC, Waiting, Failed, Supplied, Different };

inline Status Readback(const MfgUnlockReShadeSnapshot& state) noexcept
{
    const uint32_t preset = Selection(state);
    if (preset == dlssg_preset::kGameOrDriver) return Status::GameDriver;
    if (preset == dlssg_preset::kPresetC && state.dlssgPresetReadCount && !state.dlssgPresetCAvailable)
        return Status::UnsupportedC;
    if (state.dlssgPresetObservedValid && state.dlssgPresetObserved == preset && state.dlssgPresetOverrideReadCount)
    {
        // The configuration read describes the input. DLSS-G can still
        // report a different model for the feature it created (#280).
        if (!state.dlssgPresetSwitching && preset == state.dlssgPresetRequested
            && dlssg_preset::IsOverride(state.dlssgPresetInUse)
            && state.dlssgPresetInUse != preset)
            return Status::Different;
        return Status::Supplied;
    }
    return state.dlssgPresetOverrideFailure ? Status::Failed : Status::Waiting;
}

// Only attribute a lower maximum to the game's listing when that limit
// actually binds. A runtime fallback can impose a lower one of its own.
inline bool LimitedByProfile(const MfgUnlockReShadeSnapshot& state) noexcept
{
    return state.activeWrapperObserved && state.nvidiaCompatibilityResolved
        && (state.nvidiaCompatibilityTier == 2 || state.nvidiaCompatibilityTier == 4)
        && state.nvidiaPolicyCeilingMultiplier == state.nvidiaCompatibilityTier
        && state.safeMaximumMultiplier == state.nvidiaPolicyCeilingMultiplier
        && state.safeMaximumMultiplier < state.wrapperNativeMaximumMultiplier;
}
}
