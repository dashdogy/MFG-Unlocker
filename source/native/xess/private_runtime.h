#pragma once
// xefgcopy.1: the Nvngx replacement providers' own copy of Intel's XeFG, for OptiScaler sessions.
//
// OptiScaler loads one libxess_fg.dll per process. Its own XeFG output runs on it, and so does another DLSS-G to XeFG
// replacement beside ours (FakeXeMFG takes the first loaded libxess_fg.dll by name). Port, frame-count unlock and that
// replacement's own changes are written into the image, so whoever came second found the other's bytes. The providers
// call XeFG's internal generator only, never its swap chain, so they can run on an image nobody else has: this copy.
//
// The copy is the user's own file, byte for byte: %LOCALAPPDATA%\RTXMFG\XeFG\<first 16 digits of its SHA-256>\
// rtxmfg_xefg.dll, one per XeFG version for every game (23 MB), never removed here. It is a real copy, not a link: the
// loader gives a second name of the same file the module it already has. The name must not start with libxess_fg (other
// mods and our own scans find XeFG by it) nor be igxess_fg.dll (XeFG reads its own base name and logs as Intel's native
// library under that one; it uses its path for nothing else that ships). No graphics types: the CPU tests include this.
#include "../file_replace.h"
#include "../sha256_util.h"
#include <Windows.h>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace xess_private_runtime
{
inline constexpr wchar_t kFileName[] = L"rtxmfg_xefg.dll";
inline constexpr uint64_t kMaxBytes = 256ull << 20;

struct Copy
{
    HMODULE module{};
    std::wstring path;          // the copy
    std::string sha256;         // the source's, and the copy's
    bool made{};                // written by this call; false: it was there already
    const char* reason = "";    // why there is none (a literal)
    DWORD error{};              // GetLastError of the step that failed, or 0
};

class File
{
public:
    File() = default;
    explicit File(HANDLE handle) noexcept : handle_(handle) {}
    ~File() { Close(); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    File(File&& other) noexcept : handle_(other.handle_) { other.handle_ = INVALID_HANDLE_VALUE; }
    File& operator=(File&& other) noexcept
    {
        if (this != &other) { Close(); handle_ = other.handle_; other.handle_ = INVALID_HANDLE_VALUE; }
        return *this;
    }
    // Readers may share the file; nobody can write, rename or delete it while this is open. `loaded`: a mapped DLL's
    // file, which the loader itself opened with delete sharing.
    static File Read(const std::wstring& path, bool loaded = false) noexcept
    {
        return File(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | (loaded ? FILE_SHARE_DELETE : 0), nullptr,
            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    }
    explicit operator bool() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const noexcept { return handle_; }
    void Close() noexcept { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); handle_ = INVALID_HANDLE_VALUE; }
private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

// The whole file's SHA-256 through its open handle; false (last error kept) when it is empty, too large or unreadable.
inline bool Digest(const File& file, sha256_util::Digest& digest)
{
    LARGE_INTEGER size{}, start{};
    if (!GetFileSizeEx(file.get(), &size) || !SetFilePointerEx(file.get(), start, nullptr, FILE_BEGIN)) return false;
    if (size.QuadPart <= 0 || uint64_t(size.QuadPart) > kMaxBytes) { SetLastError(ERROR_FILE_INVALID); return false; }
    sha256_util::Hasher hasher;
    std::vector<uint8_t> buffer(size_t{1} << 20);
    for (uint64_t left = uint64_t(size.QuadPart); left;)
    {
        DWORD got{};
        if (!ReadFile(file.get(), buffer.data(), DWORD(buffer.size()), &got, nullptr)) return false;
        if (!got || got > left || !hasher.Update(buffer.data(), got)) { SetLastError(ERROR_FILE_INVALID); return false; }
        left -= got;
    }
    return hasher.Finish(digest);
}

// %LOCALAPPDATA%\RTXMFG\XeFG, or "" without the variable. game_inputs.cpp's OwnFolder knows this folder.
inline std::wstring Root()
{
    wchar_t local[1024]{};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, DWORD(std::size(local)));
    if (!length || length >= std::size(local)) return {};
    return std::wstring(local, length) + L"\\RTXMFG\\XeFG";
}

inline bool Refuse(Copy& copy, const char* reason, DWORD error = ERROR_SUCCESS) noexcept
{
    copy.reason = reason;
    copy.error = error;
    return false;
}

// The copy of `source` under `root`, made when it is missing or damaged. On success `held` keeps the verified file open:
// it cannot change between the check and the load.
inline bool Keep(const std::wstring& source, const std::wstring& root, Copy& copy, File& held)
{
    copy = {};
    if (root.empty()) return Refuse(copy, "no_local_app_data");
    const File original = File::Read(source, true);
    if (!original) return Refuse(copy, "source_open", GetLastError());
    sha256_util::Digest wanted{};
    if (!Digest(original, wanted)) return Refuse(copy, "source_read", GetLastError());
    copy.sha256 = sha256_util::LowerHex(wanted);
    const std::string id = copy.sha256.substr(0, 16);
    const std::wstring folder = root + L"\\" + std::wstring(id.begin(), id.end());
    copy.path = folder + L"\\" + kFileName;
    if (copy.path.size() >= MAX_PATH) return Refuse(copy, "path_too_long");   // XeFG reads its own path into MAX_PATH
    const auto verified = [&] {
        File file = File::Read(copy.path);
        sha256_util::Digest found{};
        if (!file || !Digest(file, found) || found != wanted) return false;
        held = std::move(file);
        return true;
    };
    if (verified()) return true;

    std::error_code failed;
    std::filesystem::create_directories(folder, failed);
    if (failed) return Refuse(copy, "folder", DWORD(failed.value()));
    // Written beside the copy first, under this process's own name: a copy cut short is never taken for the file, and
    // two games that start together don't write into each other's.
    const std::wstring part = copy.path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    if (!CopyFileW(source.c_str(), part.c_str(), FALSE))
    {
        const DWORD error = GetLastError();
        DeleteFileW(part.c_str());
        return Refuse(copy, "copy", error);
    }
    SetFileAttributesW(part.c_str(), FILE_ATTRIBUTE_NORMAL);   // a read-only copy could not be replaced later
    copy.made = file_replace::MoveRetrying(part.c_str(), copy.path.c_str(), MOVEFILE_REPLACE_EXISTING);
    const DWORD moved = copy.made ? ERROR_SUCCESS : GetLastError();
    if (!copy.made) DeleteFileW(part.c_str());
    if (verified()) return true;                               // also when another game put the same file there first
    return Refuse(copy, copy.made ? "copy_differs" : "replace", moved);
}

// Keep, then the copy loaded as a module of its own, for the process lifetime. XeFG imports only the system's and the
// Visual C++ runtime's DLLs, so its folder is not searched.
inline bool Load(const std::wstring& source, const std::wstring& root, HMODULE shared, Copy& copy)
{
    File held;
    if (!Keep(source, root, copy, held)) return false;
    const HMODULE module = LoadLibraryExW(copy.path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) return Refuse(copy, "load", GetLastError());
    HMODULE pinned{};
    if (module == shared) { FreeLibrary(module); return Refuse(copy, "same_module"); }
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(module), &pinned) || pinned != module)
        return Refuse(copy, "pin", GetLastError());
    copy.module = module;
    return true;
}
}
