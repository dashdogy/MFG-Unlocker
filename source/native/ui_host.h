#pragma once
// The shared panel only needs these settings helpers and its opaque callback
// parameter. No ReShade code, API table, add-on registration or DLL is linked.
#include <Windows.h>
#include "build_variant.h"
#include "mod_folder.h"
#include <string>
#include <type_traits>
#include <cstdlib>
#include <cerrno>
#include <limits>

namespace standalone_ui
{
inline std::wstring Wide(const char* text)
{
    if (!text) return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (count <= 0) return {};
    std::wstring result(count, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, result.data(), count);
    result.resize(count-1);
    return result;
}
// The mod's own settings files live in MFG-Unlocker\ beside the game (mod_folder.h), which the first launch makes
// and moves an earlier version's files into.
inline std::wstring SettingsPath(const char* filename)
{
    return mod_folder::Path(Wide(filename));
}
// [section] key: 1, true or on (any case) is eOn; 0, false or off is eOff; any
// other value is eInvalid; no path, key or value is `missing`.
template<class Setting>
Setting ReadOnOff(const wchar_t* section, const wchar_t* key, const wchar_t* path, Setting missing) noexcept
{
    if (!path || !*path) return missing;
    wchar_t value[16]{};
    const DWORD count = GetPrivateProfileStringW(section, key, L"", value, static_cast<DWORD>(std::size(value)), path);
    if (!count) return missing;
    if (count >= std::size(value) - 1) return Setting::eInvalid;
    for (const wchar_t* on : {L"1", L"true", L"on"})
        if (!_wcsicmp(value, on)) return Setting::eOn;
    for (const wchar_t* off : {L"0", L"false", L"off"})
        if (!_wcsicmp(value, off)) return Setting::eOff;
    return Setting::eInvalid;
}
}

namespace reshade
{
namespace api { struct effect_runtime; }

template<class T>
bool get_config_value(api::effect_runtime*, const char* section,
    const char* key, T& value)
{
    const auto own = standalone_ui::SettingsPath(MFG_PRODUCT "-UI.ini");
    if (own.empty()) return false;
    const auto wideSection = standalone_ui::Wide(section);
    const auto wideKey = standalone_ui::Wide(key);
    wchar_t text[128]{};
    DWORD count = GetPrivateProfileStringW(wideSection.c_str(), wideKey.c_str(), L"", text, static_cast<DWORD>(std::size(text)), own.c_str());
    if (!count)
    {
        // Read-only migration preserves the former panel's UI-only custom
        // target preference. The backend JSON remains authoritative for mode.
        const auto previous = mod_folder::GamePath(L"ReShade.ini");
        count = GetPrivateProfileStringW(wideSection.c_str(), wideKey.c_str(), L"", text, static_cast<DWORD>(std::size(text)), previous.c_str());
    }
    if (!count || count >= std::size(text)-1) return false;
    wchar_t* end = nullptr;
    errno = 0;
    const long long parsed = wcstoll(text, &end, 10);
    if (end == text || *end || errno == ERANGE
        || parsed < static_cast<long long>(std::numeric_limits<T>::lowest())
        || parsed > static_cast<long long>(std::numeric_limits<T>::max())) return false;
    value = static_cast<T>(parsed);
    return true;
}

template<class T>
bool set_config_value(api::effect_runtime*, const char* section,
    const char* key, T value)
{
    const auto path = standalone_ui::SettingsPath(MFG_PRODUCT "-UI.ini");
    if (path.empty()) return false;
    const auto text = std::to_wstring(static_cast<int>(value));
    return WritePrivateProfileStringW(standalone_ui::Wide(section).c_str(),
        standalone_ui::Wide(key).c_str(), text.c_str(), path.c_str()) != FALSE;
}
}
