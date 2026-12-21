#pragma once

#include "dlssg_preset_policy.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

// dmfgmax.1: an upper limit on the multiplier NVIDIA's Dynamic MFG picks, as the NVIDIA app's driver setting
// for RTX 50 ("maximum frame generation multiplier"). Streamline's DLSS-G plug-in (sl.dlss_g 2.14.x,
// dlfgDrs.cpp readDRSKeys) reads DRS key 0x10562D0F once, in slOnPluginStartup, through sl.common's DRS
// context: NvAPI DRS_GetSetting on the application profile, then on the global profile when the first has
// none. A value n > 0 holds Dynamic's generated frames per present at min(n, MultiFrameCountMax, 5)
// ("Requested dynamic multi-frame count max of %d, but clamping to maximum allowed %d"); 0 or no value leaves
// MultiFrameCountMax. Fixed modes never read it. The read is once per plug-in start; dmfgmax.2 always answers it,
// so the plug-in's copy is set and a later change is written there live (dynamic_max_live.h).
namespace dynamic_max_policy
{
inline constexpr uint32_t kSettingId = 0x10562D0Fu;
// No limit of ours: the plug-in gets the driver's (NVIDIA app's) value, or none.
inline constexpr uint32_t kNoLimit = 0;
inline constexpr uint32_t kMinimumMultiplier = 2;
inline constexpr uint32_t kMaximumMultiplier = 6;

// A saved choice is 0 or a multiplier 2..6; anything else reads as no limit.
constexpr uint32_t Normalize(uint32_t multiplier) noexcept
{
    return multiplier >= kMinimumMultiplier && multiplier <= kMaximumMultiplier ? multiplier : kNoLimit;
}

// The key holds generated frames per real frame: 3x is 2.
constexpr uint32_t DrsValue(uint32_t multiplier) noexcept
{
    return Normalize(multiplier) ? Normalize(multiplier) - 1 : 0;
}

// The most generated frames the plug-in ever uses (min(MultiFrameCountMax, 5)): as a limit, no limit at all.
inline constexpr uint32_t kUnlimitedGenerated = 5;

// What the plug-in is given, always 1..5: the chosen limit, else the driver's (NVIDIA app's) value, else no limit.
// Answering even without a limit of ours sets the plug-in's copy, which a later change then rewrites live.
constexpr uint32_t Answer(uint32_t choice, bool driverValid, uint32_t driverGenerated) noexcept
{
    if (Normalize(choice)) return DrsValue(choice);
    if (driverValid && driverGenerated) return std::min(driverGenerated, kUnlimitedGenerated);
    return kUnlimitedGenerated;
}

// Named apart from dlssg_preset::CompatibleRead, which argument-dependent lookup on Setting would also find.
inline bool LimitReadCompatible(uint32_t id, int32_t result, const dlssg_preset::Setting& setting) noexcept
{
    return id == kSettingId && setting.version == dlssg_preset::kSettingVersion
        && (result == dlssg_preset::kSettingNotFound
            || (result == dlssg_preset::kOk && setting.id == id && setting.type == 0));
}

// The driver's own answer (the NVIDIA app's limit), in generated frames. False when the key is not set or the
// answer is not a DWORD of the known structure.
inline bool DriverValue(uint32_t id, int32_t result, const dlssg_preset::Setting& setting,
    uint32_t& generated) noexcept
{
    if (result != dlssg_preset::kOk || !LimitReadCompatible(id, result, setting)) return false;
    generated = setting.current.dword;
    return true;
}

// Answers the read with `generated` (Answer), over the driver's value or its absence. The caller owns a writable
// buffer. False leaves the driver's answer: a value out of range, a driver error, or an unknown version or type.
inline bool OverrideRead(uint32_t id, int32_t result, dlssg_preset::Setting& setting, uint32_t generated) noexcept
{
    const uint32_t value = generated;
    if (!value || value > kUnlimitedGenerated || !LimitReadCompatible(id, result, setting)) return false;
    if (result == dlssg_preset::kSettingNotFound)
    {
        setting = {};
        setting.version = dlssg_preset::kSettingVersion;
        setting.id = id;
        constexpr char name[] = "Dynamic MFG maximum generated frames";
        for (size_t i = 0; i < sizeof(name); ++i)
            setting.name[i] = static_cast<uint16_t>(name[i]);
    }
    setting.location = 0; // NVDRS_CURRENT_PROFILE, for this returned value only.
    setting.currentPredefined = 0;
    std::memset(&setting.current, 0, sizeof(setting.current));
    setting.current.dword = value;
    return true;
}

// The generated frames the plug-in's startup read received: our answer, else the driver's (0: none).
constexpr uint32_t Received(bool overridden, uint32_t answer, bool driverValid, uint32_t driverGenerated) noexcept
{
    return overridden ? answer : driverValid ? driverGenerated : 0;
}

// The highest multiplier Dynamic can present: min(received, numFramesToGenerateMax) + 1, with
// numFramesToGenerateMax from slDLSSGGetState (the plug-in's own min(MultiFrameCountMax, 5)). 0 while that
// maximum is unknown or out of range.
constexpr uint32_t Ceiling(uint32_t numFramesToGenerateMax, uint32_t receivedGenerated) noexcept
{
    if (numFramesToGenerateMax == 0 || numFramesToGenerateMax > kMaximumMultiplier - 1) return 0;
    const uint32_t generated = receivedGenerated
        ? std::min(numFramesToGenerateMax, receivedGenerated) : numFramesToGenerateMax;
    return generated + 1;
}

// The plug-in holds a different limit than the saved choice gives (its live write failed): the change waits for the
// next game start. The same limit in other words (6x where the plug-in stops at 6x anyway, no limit over the
// driver's value) is no difference.
constexpr bool RestartRequired(bool seen, uint32_t receivedGenerated, uint32_t desiredChoice, bool driverValid,
    uint32_t driverGenerated, uint32_t numFramesToGenerateMax) noexcept
{
    if (!seen) return false;
    const uint32_t expected = Answer(desiredChoice, driverValid, driverGenerated);
    const uint32_t known = Ceiling(numFramesToGenerateMax, 0);
    return known ? Ceiling(numFramesToGenerateMax, receivedGenerated) != Ceiling(numFramesToGenerateMax, expected)
        : receivedGenerated != expected;
}
}
