#pragma once

#include "ui_status_json.h"
#include <windows.h>
#include <string>
#include <utility>

namespace control_update
{
inline constexpr size_t kMaximumBytes = 4096;
enum class Save { Refuse, Create, Replace };

// Only a missing file may be initialized from the status snapshot.
template<class Read, class Valid>
Save ReadForUpdate(const std::wstring& path, std::string& saved, Read read, Valid valid)
{
    if (!read(path, saved))
    {
        const auto readError = GetLastError();
        if (readError != ERROR_FILE_NOT_FOUND && readError != ERROR_PATH_NOT_FOUND) return Save::Refuse;
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return Save::Refuse;
        const auto error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? Save::Create : Save::Refuse;
    }
    return !saved.empty() && saved.size() <= kMaximumBytes && valid(saved) ? Save::Replace : Save::Refuse;
}

// A mode change must not restore stale preferences or drop unrelated fields.
template<class Read, class Valid>
Save PrepareMode(const std::wstring& path, std::string& content, Read read, Valid valid)
{
    std::string saved;
    const auto save = ReadForUpdate(path, saved, read, valid);
    if (save != Save::Replace) return save;
    std::string merged = "{";
    const auto copy = [&](const std::string& source, bool mode) {
        return ui_status_json::VisitObject(source, [&](std::string_view key, std::string_view value) {
            // A new mode also retires both legacy switches. In particular,
            // dynamicExperimental56=true would invalidate the request on RTX 20/30.
            const bool changed = key == "dynamicExperimental56" || key == "selectiveOtaDlssgWrapper"
                || key == "followGame" || key == "mode" || key == "multiplier"
                || key == "dynamicTargetFrameRate" || key == "generatedOnlyDebug" || key == "version";
            if (changed != mode) return;
            if (merged.size() > 1) merged += ',';
            merged += '"';
            merged += key;
            merged += "\":";
            merged += value;
        });
    };
    if (!copy(content, true) || !copy(saved, false)) return Save::Refuse;
    merged += "}\n";
    if (merged.size() > kMaximumBytes || !valid(merged)) return Save::Refuse;
    content = std::move(merged);
    return Save::Replace;
}
}
