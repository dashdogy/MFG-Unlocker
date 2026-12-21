#pragma once
// MFG-Unlocker\ beside the game's executable keeps every file the mod writes for that game: the menu's settings
// (RTX40MFG-UI.ini, its window layout, the hair and Witcher files, DLSS 5 presets), the control and status files, the
// runtime log with its rotations and crash dumps, and the opt-in traces. The first launch makes the folder and takes
// in what an earlier version left beside the executable; nothing is written beside the executable after that. Where
// the folder can't be made (a protected install) the executable's own folder is used, as before.
//
// Taking in the earlier layout, once per process at the first use:
//   - Settings files the menu edits key by key: each key of the earlier file is written into the folder's copy, then
//     the earlier file is deleted. A key added beside the executable later (an old guide, a tool) is taken in on the
//     next launch without dropping the folder's other settings. With no folder copy yet the file is moved as it is.
//   - The control file, the status file, the Dear ImGui layout, logs, dumps and traces (RTXMFG-*.log/.dmp/.csv/
//     .trace/.txt) and the hair SPIR-V dump folder are moved in. An earlier file replaces the folder's: this version
//     never writes beside the executable, so that copy is the newer one (a run of an earlier version).
//   - A file in use (another process of the same game) or one that can't be moved stays where it is and is taken in
//     at a later launch.
//   - The control and status files stay where they are while RTX_MFG_CONFIG_PATH / RTX_MFG_STATUS_PATH are set.
#include <Windows.h>
#include <cwchar>
#include <string>
#include "build_variant.h"

namespace mod_folder
{
inline constexpr wchar_t kName[] = L"MFG-Unlocker";

// Settings files whose keys are written into the folder's copy.
inline constexpr const wchar_t* kMergedSettings[] = {
    L"RTX40MFG-UI.ini", MFG_PRODUCT_W L"-UI.ini", L"RTXMFG.RtxHair.ini", L"RTXMFG.WitcherDOTS.ini"};
// Dear ImGui rewrites its whole file, so it is moved like a log.
inline constexpr wchar_t kLayoutSettings[] = L"RTX40MFG-UI-layout.ini";

struct State
{
    std::wstring game;     // the executable's folder with its trailing separator; empty when unknown
    std::wstring folder;   // MFG-Unlocker\ in it, or `game` when that could not be made
    bool own = false;      // `folder` is MFG-Unlocker
    bool created = false;  // made by this launch
    DWORD error = 0;       // why it could not be made
    unsigned taken = 0;    // earlier files moved or merged in
    unsigned left = 0;     // earlier files that stayed beside the executable
};

inline std::wstring ExecutableFolder()
{
    std::wstring path(32768, L'\0');
    const DWORD count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!count || count >= path.size()) return {};
    path.resize(count);
    const size_t end = path.find_last_of(L"\\/");
    if (end == std::wstring::npos) return {};
    path.resize(end + 1);
    return path;
}

// Set and not empty (GetEnvironmentVariableW returns the size it needs for a longer value).
inline bool EnvironmentSet(const wchar_t* variable) noexcept
{
    wchar_t value[2]{};
    return GetEnvironmentVariableW(variable, value, static_cast<DWORD>(_countof(value))) != 0;
}

inline bool Readable(const std::wstring& path) noexcept
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    CloseHandle(file);
    return true;
}

// Each key=value of `from` written into `to`; false at the first key that can't be written.
inline bool MergeSettings(const std::wstring& from, const std::wstring& to)
{
    std::wstring sections(32768, L'\0'), lines(32768, L'\0');
    if (!GetPrivateProfileSectionNamesW(sections.data(), static_cast<DWORD>(sections.size()), from.c_str()))
        return true;
    for (const wchar_t* section = sections.c_str(); *section; section += wcslen(section) + 1)
    {
        lines.assign(lines.size(), L'\0');
        if (!GetPrivateProfileSectionW(section, lines.data(), static_cast<DWORD>(lines.size()), from.c_str()))
            continue;
        for (const wchar_t* line = lines.c_str(); *line; line += wcslen(line) + 1)
        {
            const wchar_t* equals = wcschr(line, L'=');
            if (*line == L';' || !equals) continue;
            std::wstring key(line, equals);
            while (!key.empty() && (key.back() == L' ' || key.back() == L'\t')) key.pop_back();
            const wchar_t* value = equals + 1;
            while (*value == L' ' || *value == L'\t') ++value;
            if (key.empty()) continue;
            if (!WritePrivateProfileStringW(section, key.c_str(), value, to.c_str())) return false;
        }
    }
    return true;
}

inline void TakeIn(State& state, const wchar_t* name, bool merge)
{
    const std::wstring from = state.game + name, to = state.folder + name;
    const DWORD attributes = GetFileAttributesW(from.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return;
    bool done = false;
    if (attributes & FILE_ATTRIBUTE_DIRECTORY)
        done = MoveFileExW(from.c_str(), to.c_str(), 0) != FALSE;  // only while the folder has none
    else if (merge && GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        done = Readable(from) && MergeSettings(from, to);
        if (done && (attributes & FILE_ATTRIBUTE_READONLY))
            SetFileAttributesW(from.c_str(), attributes & ~DWORD(FILE_ATTRIBUTE_READONLY));
        done = done && DeleteFileW(from.c_str()) != FALSE;
    }
    else
        done = MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    if (done) ++state.taken;
    else ++state.left;
}

// RTXMFG-*.log, .dmp, .csv, .trace and .txt: logs and their rotations, crash dumps, traces, DLSS 5 presets.
inline bool Logged(const wchar_t* name) noexcept
{
    constexpr wchar_t prefix[] = MFG_LOG_PREFIX_W L"-";
    if (_wcsnicmp(name, prefix, _countof(prefix) - 1)) return false;
    const wchar_t* dot = wcsrchr(name, L'.');
    if (!dot) return false;
    for (const wchar_t* extension : {L".log", L".dmp", L".csv", L".trace", L".txt"})
        if (!_wcsicmp(dot, extension)) return true;
    return false;
}

inline void TakeInEarlierLayout(State& state)
{
    for (const wchar_t* name : kMergedSettings) TakeIn(state, name, true);
    TakeIn(state, kLayoutSettings, false);
    if (!EnvironmentSet(MFG_CONFIG_ENV_W)) TakeIn(state, MFG_CONFIG_W, false);
    if (!EnvironmentSet(MFG_STATUS_ENV_W)) TakeIn(state, MFG_STATUS_W, false);
    WIN32_FIND_DATAW found{};
    const HANDLE search = FindFirstFileExW((state.game + MFG_LOG_PREFIX_W L"-*").c_str(), FindExInfoBasic, &found,
        FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (search == INVALID_HANDLE_VALUE) return;
    do
    {
        const bool directory = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (directory ? !_wcsicmp(found.cFileName, MFG_LOG_PREFIX_W L"-hair-spirv") : Logged(found.cFileName))
            TakeIn(state, found.cFileName, false);
    } while (FindNextFileW(search, &found));
    FindClose(search);
}

// Made, and the earlier layout taken in, at the first call in the process (the backend calls it from DllMain).
inline const State& Current()
{
    static const State state = []
    {
        State made;
        made.game = ExecutableFolder();
        made.folder = made.game;
        if (made.game.empty()) return made;
        const std::wstring path = made.game + kName;
        if (CreateDirectoryW(path.c_str(), nullptr))
            made.created = true;
        else
        {
            made.error = GetLastError();
            const DWORD attributes = GetFileAttributesW(path.c_str());
            if (made.error != ERROR_ALREADY_EXISTS || attributes == INVALID_FILE_ATTRIBUTES
                || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
                return made;
            made.error = 0;
        }
        made.folder = path + L"\\";
        made.own = true;
        TakeInEarlierLayout(made);
        return made;
    }();
    return state;
}

// The folder with its trailing separator; empty when the executable's path is unknown.
inline const std::wstring& Directory() { return Current().folder; }

// A file of the mod's: MFG-Unlocker\<name>. Empty when the executable's path is unknown.
inline std::wstring Path(const std::wstring& name)
{
    const std::wstring& folder = Directory();
    return folder.empty() ? std::wstring{} : folder + name;
}

// A file that belongs beside the executable itself (another tool's, such as ReShade.ini).
inline std::wstring GamePath(const std::wstring& name)
{
    const std::wstring& game = Current().game;
    return game.empty() ? std::wstring{} : game + name;
}
}
