#pragma once
// xemfgcold.1: DLSS-G's fields among NGX's capability parameters, and the frame count Streamline's DLSS-G plug-in
// accepts. Header only, so tests/xemfg_standalone checks the rules on the CPU.
//
// Streamline's DLSS-G plug-in (sl.dlss_g 2.14.16, slOnPluginStartup) reads DLSSG.MultiFrameCountMax from the NGX
// capability parameters sl.common took from the NGX runtime (NVSDK_NGX_D3D12_GetCapabilityParameters). A failed read or
// a value of 0 makes it assume no multi-frame support: its maximum stays 1, the mod's lift of that maximum (the
// wrapper's min(v, 5)) never runs, and slSetData refuses every numFramesToGenerate above 1 with eErrorInvalidState,
// frame after frame. The maximum is fixed for the plug-in's life.
//
// The DLSS-G provider (nvngx_dlssg.dll 310.9.1, its NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl) writes those
// fields: the settings and VRAM callbacks, DLSSG.ModelVersion, then, only for a device it was initialized on,
// DLSSG.MultiFrameCountMax (1 on RTX 40, up to 5 on RTX 50) and DLSSG.ReflexWarp.Available. It answers only a caller
// inside NGX's runtime (nvngx.dll in the caller's module name). So the fields the runtime hands out say how far the
// provider got.
#include <cstdint>

namespace ngx_capability_policy
{
// NVSDK_NGX_FAILED: every result in 0xBAD00000..0xBADFFFFF is a failure.
constexpr bool Succeeded(int32_t result) noexcept
{
    return (static_cast<uint32_t>(result) & 0xFFF00000u) != 0xBAD00000u;
}

enum class Verdict : uint8_t
{
    eUnread = 0,          // no capability parameters seen yet
    ePublished,           // DLSSG.MultiFrameCountMax read, above 0
    eZero,                // read, but 0: Streamline takes that as no multi-frame support
    eDeviceUnknown,       // DLSSG.ModelVersion without DLSSG.MultiFrameCountMax: the provider did not know the device
    eNoProviderFields,    // neither: NGX did not ask the provider, or the provider refused the caller or the call
    eUnreadable,          // reading the parameters faulted
};

constexpr Verdict Classify(bool read, bool readable, int32_t maximumResult, uint32_t maximum,
    int32_t modelResult) noexcept
{
    if (!read) return Verdict::eUnread;
    if (!readable) return Verdict::eUnreadable;
    if (Succeeded(maximumResult)) return maximum ? Verdict::ePublished : Verdict::eZero;
    return Succeeded(modelResult) ? Verdict::eDeviceUnknown : Verdict::eNoProviderFields;
}

constexpr const char* VerdictName(Verdict verdict) noexcept
{
    switch (verdict)
    {
    case Verdict::eUnread: return "unread";
    case Verdict::ePublished: return "published";
    case Verdict::eZero: return "zero";
    case Verdict::eDeviceUnknown: return "device_unknown_to_provider";
    case Verdict::eNoProviderFields: return "no_provider_fields";
    case Verdict::eUnreadable: return "unreadable";
    default: return "unknown";
    }
}

// The plug-in's startup assumes no multi-frame support (maximum 1) for every verdict but ePublished.
constexpr bool LeavesPluginAtOne(Verdict verdict) noexcept
{
    return verdict == Verdict::eZero || verdict == Verdict::eDeviceUnknown || verdict == Verdict::eNoProviderFields
        || verdict == Verdict::eUnreadable;
}

// The count sent to Streamline: never above the maximum its DLSS-G plug-in reports (slDLSSGGetState's
// numFramesToGenerateMax; 0 while unknown leaves the count as asked).
constexpr uint32_t WithinPluginMaximum(uint32_t asked, uint32_t pluginMaximum) noexcept
{
    return pluginMaximum && asked > pluginMaximum ? pluginMaximum : asked;
}
}
