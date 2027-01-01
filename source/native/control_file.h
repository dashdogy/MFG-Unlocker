#pragma once

#include <Windows.h>
#include <array>
#include <string>

namespace control_file
{
enum class Result { Pending, Invalid, Ready };

template<class Config, class Parse>
Result Read(const std::wstring& path, Config& control, Parse parse)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return Result::Pending;

    // Read one extra byte so an oversized file with a valid prefix cannot
    // replace a working selection when the read lock clears.
    std::array<char, 4096 + 1> buffer{};
    DWORD bytesRead = 0;
    const BOOL read = ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr);
    CloseHandle(file);
    if (!read) return Result::Pending;
    if (bytesRead == buffer.size()) return Result::Invalid;
    return parse(buffer.data(), bytesRead, control) ? Result::Ready : Result::Invalid;
}

// Sample the timestamp before reading, including during startup. A subsequent
// save must still be visible even if it arrives while the worker initializes.
class Watch
{
    FILETIME observed{};
    bool seen = false;
    ULONGLONG retryAt = 0;
public:
    template<class Config, class Parse>
    Result Poll(const std::wstring& path, Config& control, Parse parse, ULONGLONG now = GetTickCount64())
    {
        WIN32_FILE_ATTRIBUTE_DATA attributes{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes))
            return Result::Pending;
        if (seen && CompareFileTime(&attributes.ftLastWriteTime, &observed) == 0
            && (!retryAt || now < retryAt))
            return Result::Pending;

        observed = attributes.ftLastWriteTime;
        seen = true;
        const auto result = Read(path, control, parse);
        // A scanner can deny reads even while the timestamp is available.
        // Retry on a later worker tick without sleeping or repeatedly logging.
        // An invalid document was readable, so wait for the next save.
        retryAt = result == Result::Pending ? now + 1000 : 0;
        return result;
    }
};
}
