#pragma once

#include "dlss5_import.h"

#include <cstdint>
#include <string_view>

// dlss5import.2: another DLSS 5 mod that runs DLSS 5 in this game. DLSS 5 then passes through: ours acts as if Off (its
// features released, nothing evaluated) and the menu locks its DLSS 5 settings, naming the mod. The backend's worker
// decides (patcher.cpp RefreshDlss5OtherMod) from the modules loaded and each mod's own saved settings; a DLSS 5
// feature another caller creates through NGX counts too (dlss5::ForeignCreated), until the game restarts.
namespace dlss5::other_mod
{
// Part of the status protocol (dlss5OtherMod).
enum class Mod : uint32_t
{
    eNone = 0,
    // renodx-dlss.addon64: DLSS 5 on while its Hook Method ([RENODX-DLSS] DirectNeuralRenderingHookStage) is not Off.
    eRenoDxDlss = 1,
    // renodx-dlss5.addon64, the DLSS5 Easy Installer's renodx-dlss5++.addon64: on unless [RenoDX.DLSS5] turns it off.
    eRenoDxDlss5 = 2,
    // An OptiScaler build with DLSS 5 Neural Rendering: on with [DlssNr] Enabled=true (its default is false).
    eOptiScalerNr = 3,
    // NGX's DLSS 5 feature was created by another caller; which mod is not known.
    eFeature = 4,
};

inline constexpr uint32_t kModCount = 5;

// The mod's name in the menu; nullptr for eNone and eFeature.
constexpr const char* Name(Mod mod) noexcept
{
    switch (mod)
    {
    case Mod::eRenoDxDlss: return "RenoDX DLSS";
    case Mod::eRenoDxDlss5: return "RenoDX DLSS5";
    case Mod::eOptiScalerNr: return "OptiScaler NR";
    default: return nullptr;
    }
}

constexpr bool StartsWithNoCase(std::wstring_view text, std::wstring_view prefix) noexcept
{
    if (text.size() < prefix.size()) return false;
    for (size_t index = 0; index != prefix.size(); ++index)
    {
        wchar_t a = text[index], b = prefix[index];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) return false;
    }
    return true;
}

constexpr bool EndsWithNoCase(std::wstring_view text, std::wstring_view suffix) noexcept
{
    return text.size() >= suffix.size() && StartsWithNoCase(text.substr(text.size() - suffix.size()), suffix);
}

// The RenoDX DLSS add-on a loaded module is, by its file name: ReShade loads add-ons under the name they were saved
// with ("renodx-dlss5++.addon64", a second download "renodx-dlss (1).addon64").
constexpr Mod FromModuleName(std::wstring_view name) noexcept
{
    if (!EndsWithNoCase(name, L".addon64") && !EndsWithNoCase(name, L".addon32") && !EndsWithNoCase(name, L".addon")
        && !EndsWithNoCase(name, L".dll"))
        return Mod::eNone;
    if (StartsWithNoCase(name, L"renodx-dlss5")) return Mod::eRenoDxDlss5;
    if (StartsWithNoCase(name, L"renodx-dlss")) return Mod::eRenoDxDlss;
    return Mod::eNone;
}

// [RENODX-DLSS] DirectNeuralRenderingHookStage of its ReShade.ini: 1 Render, 2 Upscaled, 3 Present; 0 Off, its default.
inline bool RenoDxDlssOn(std::string_view reshadeIni)
{
    const auto values = other_mods::ParseIni(reshadeIni);
    const std::string* text = other_mods::Lookup(values, "RENODX-DLSS", "DirectNeuralRenderingHookStage");
    float stage = 0.0f;
    return text && other_mods::ParseNumber(*text, stage) && (stage == 1.0f || stage == 2.0f || stage == 3.0f);
}

// [RenoDX.DLSS5]: the add-on is there to run DLSS 5, so it is on unless NeuralUplift (its "Enable DLSS Neural
// Rendering") or EnableHooks (every hook) is 0.
inline bool RenoDxDlss5On(std::string_view reshadeIni)
{
    const auto values = other_mods::ParseIni(reshadeIni);
    for (const char* key : {"NeuralUplift", "EnableHooks"})
    {
        const std::string* text = other_mods::Lookup(values, "RenoDX.DLSS5", key);
        float value = 0.0f;
        if (text && other_mods::ParseNumber(*text, value) && value == 0.0f) return false;
        bool flag = true;
        if (text && other_mods::ParseFlag(*text, flag) && !flag) return false;
    }
    return true;
}

// [DlssNr] Enabled of its OptiScaler.ini: true; false, auto or absent are its default, off.
inline bool OptiScalerNrOn(std::string_view optiscalerIni)
{
    const auto values = other_mods::ParseIni(optiscalerIni);
    const std::string* text = other_mods::Lookup(values, "DlssNr", "Enabled");
    bool enabled = false;
    return text && other_mods::ParseFlag(*text, enabled) && enabled;
}
}
