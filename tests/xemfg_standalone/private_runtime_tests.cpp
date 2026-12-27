// xefgcopy.1: the Nvngx providers' own copy of XeFG (source/native/xess/private_runtime.h) and what makes two XeFG images
// usable in one process (host_unlock.cpp, port/shader_port.h, port/model_port.h), on the CPU.
//
//   XemfgPrivateRuntimeTests                        the copy's rules on small files (CTest)
//   XemfgPrivateRuntimeTests image <libxess_fg.dll> <fg78|fg95>
//                                                   a real XeFG loaded twice, as OptiScaler's and as our copy (its
//                                                   start-up code runs; no device, no context, no libxell)
// Everything is written under the working folder (CTest's; test children may not write %TEMP%).
// The ports write C++ containers into XeFG's own: this target uses the DLL runtime without debug iterators, as XeFG does.
#include "xess/private_runtime.h"
#include "xess/host_unlock.h"
#include "xess/vulkan/xefg_internal.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

// What the ports take from the module: its log and the embedded programs (one program here, different for each port).
static std::string gPortLog;
static void logEvent(const char* stage, const std::string& fields = "") { gPortLog += std::string(stage) + " " + fields + "\n"; }
static std::string escape(const std::string& text) { return text; }
#include "xess/port/model_port.h"
#include "xess/port/shader_port.h"

static unsigned char gProgramFill{};
constexpr char kProgramKey[] = "3510000";
namespace xess_payload
{
Programs LoadPrograms(HMODULE) { return {{kProgramKey, std::vector<unsigned char>(500, gProgramFill)}}; }
std::vector<Replacement> LoadReplacements(HMODULE) { return {}; }
std::string Hash(std::span<const unsigned char>) { return {}; }
}

namespace
{
namespace fs = std::filesystem;
using namespace xess_private_runtime;
int gFailures = 0, gChecks = 0;

void Check(bool condition, const std::string& what, int line)
{
    ++gChecks;
    if (!condition) { ++gFailures; std::printf("FAIL line %d: %s\n", line, what.c_str()); }
}
#define CHECK(x) Check((x), #x, __LINE__)

fs::path gRoot;

void Fill(const fs::path& path, const std::string& bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}
std::string Bytes(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}
size_t Files(const fs::path& folder)
{
    size_t count = 0;
    std::error_code missing;
    for (const auto& entry : fs::recursive_directory_iterator(folder, missing)) count += entry.is_regular_file();
    return count;
}
// Keep's answer: "" or its reason.
std::string Reason(const fs::path& source, const fs::path& root, Copy& copy, File& held)
{
    const bool ok = Keep(source.wstring(), root.wstring(), copy, held);
    CHECK(ok == (copy.reason[0] == 0));
    CHECK(ok == static_cast<bool>(held));
    return copy.reason;
}

void Copies()
{
    const fs::path folder = gRoot / "copies", root = folder / "local" / "RTXMFG" / "XeFG";
    const fs::path first = folder / "game" / "libxess_fg.dll", second = folder / "game2" / "libxess_fg.dll";
    // Larger than one read of the hash loop.
    const std::string one(3000001, 'a'), two(1000, 'b');
    Fill(first, one);
    Fill(second, two);
    SetFileAttributesW(first.c_str(), FILE_ATTRIBUTE_READONLY);

    Copy copy;
    fs::path target;
    {
        File held;
        CHECK(Reason(first, root, copy, held).empty());
        target = copy.path;
        CHECK(copy.made && copy.sha256.size() == 64);
        CHECK(target == root / copy.sha256.substr(0, 16) / kFileName);
        CHECK(Bytes(target) == one && Files(root) == 1);
        CHECK(!(GetFileAttributesW(target.c_str()) & FILE_ATTRIBUTE_READONLY));
        // Between the check and the load nobody can change it.
        CHECK(!DeleteFileW(target.c_str()));
        CHECK(!File(CreateFileW(target.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, 0, nullptr)));
        // Another game starting now reads the same file.
        Copy other;
        File also;
        CHECK(Reason(first, root, other, also).empty() && !other.made && other.path == copy.path);
    }
    {
        // Another XeFG version gets its own folder.
        File held;
        CHECK(Reason(second, root, copy, held).empty());
        CHECK(copy.made && copy.path != target.wstring() && Bytes(copy.path) == two && Bytes(target) == one && Files(root) == 2);
    }
    for (const std::string& damaged : {one.substr(0, 77), std::string(one.size(), 'c'), std::string()})
    {
        Fill(target, damaged);
        File held;
        CHECK(Reason(first, root, copy, held).empty());
        CHECK(copy.made && Bytes(target) == one && Files(root) == 2);
    }
    {
        // Damaged and in use: nothing unverified is ever handed out, and no part file stays.
        Fill(target, "damaged");
        const File user(CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        CHECK(static_cast<bool>(user));
        File held;
        CHECK(Reason(first, root, copy, held) == "replace");
        CHECK(copy.error != 0 && !copy.made && Files(root) == 2);
    }
    SetFileAttributesW(first.c_str(), FILE_ATTRIBUTE_NORMAL);
}

void Refusals()
{
    const fs::path folder = gRoot / "refusals", root = folder / "XeFG", source = folder / "libxess_fg.dll";
    Fill(source, "not a library");
    Copy copy;
    File held;
    CHECK(Reason(source, {}, copy, held) == "no_local_app_data");
    CHECK(Reason(folder / "missing.dll", root, copy, held) == "source_open" && copy.error == ERROR_FILE_NOT_FOUND);
    Fill(folder / "empty.dll", "");
    CHECK(Reason(folder / "empty.dll", root, copy, held) == "source_read");
    CHECK(!fs::exists(root));
    // A file where the folder should be.
    Fill(folder / "blocked", "x");
    CHECK(Reason(source, folder / "blocked" / "XeFG", copy, held) == "folder" && copy.error != 0);
    // XeFG reads its own path into 260 characters.
    CHECK(Reason(source, folder / std::wstring(240, L'x'), copy, held) == "path_too_long");
    std::error_code absent;
    CHECK(!fs::exists(folder / std::wstring(240, L'x'), absent));
    // Copied, but no DLL: the load fails, nothing is handed out.
    const UINT mode = SetErrorMode(SEM_FAILCRITICALERRORS);
    CHECK(!Load(source.wstring(), root.wstring(), nullptr, copy));
    SetErrorMode(mode);
    CHECK(std::string(copy.reason) == "load" && copy.error == ERROR_BAD_EXE_FORMAT && !copy.module);
    // The real folder, without touching it.
    const std::wstring local = Root();
    CHECK(local.empty() || local.ends_with(L"\\RTXMFG\\XeFG"));
}

std::vector<uint8_t> Code(HMODULE module)
{
    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    std::vector<uint8_t> code;
    const auto* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        if (section[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)
            code.insert(code.end(), base + section[i].VirtualAddress, base + section[i].VirtualAddress + section[i].Misc.VirtualSize);
    return code;
}
// Calls whatever the image's program lookup calls now, as XeFG does: (store, key, output).
std::vector<unsigned char> Supplied(HMODULE module)
{
    const auto* site = reinterpret_cast<const uint8_t*>(module) + xess_layout::Rva(module, 0x1ad217);
    int32_t distance{};
    std::memcpy(&distance, site + 1, sizeof(distance));
    const auto call = reinterpret_cast<void (*)(void*, const void*, void*)>(reinterpret_cast<uintptr_t>(site + 5) + distance);
    const std::string key = kProgramKey;
    std::vector<unsigned char> output;
    call(nullptr, &key, &output);
    return output;
}
template <class Action> std::string Thrown(Action&& action)
{
    try { action(); } catch (const std::exception& error) { return error.what(); }
    return {};
}

void Image(const fs::path& source, const std::string& family)
{
    HMODULE shared = LoadLibraryExW(source.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    CHECK(shared != nullptr);
    if (!shared) { std::printf("cannot load the image (%lu)\n", GetLastError()); return; }
    Copy copy;
    const bool loaded = Load(source.wstring(), (gRoot / "image-local").wstring(), shared, copy);
    Check(loaded, std::string("the copy loads: ") + copy.reason + " " + std::to_string(copy.error), __LINE__);
    if (!loaded) return;
    const HMODULE own = copy.module;
    CHECK(own != shared && GetModuleHandleW(kFileName) == own && GetModuleHandleW(L"libxess_fg.dll") == shared);
    Copy again;
    CHECK(Load(source.wstring(), (gRoot / "image-local").wstring(), shared, again) && again.module == own && !again.made);

    for (const HMODULE module : {shared, own})
    {
        xefg_internal::Api api;
        std::string reason;
        CHECK(xefg_internal::Resolve(module, api, reason) && api.module == module && family == api.family);
        CHECK(family == xess_layout::Get(module).family);
    }
    CHECK(xess_layout::Get(own).addresses == xess_layout::Get(shared).addresses);

    // Everything the providers write goes to the copy only.
    const auto stock = Code(shared);
    const xess_host_unlock::ResidencyHint hint(own);
    const auto at = [&](HMODULE module) { return reinterpret_cast<const uint8_t*>(module) + hint.Rva(); };
    const std::array<uint8_t, 3> nop{0x0F, 0x1F, 0x00}, mov{0x44, 0x8B, 0xF8};
    CHECK(hint.Rva() == (family == "fg78" ? 0x1DBCA7u : 0x1D79D7u));
    CHECK(!std::memcmp(at(own), nop.data(), 3) && !std::memcmp(at(shared), mov.data(), 3));
    CHECK(Thrown([&] { xess_host_unlock::ResidencyHint twice(own); }) == "fg_residency_hint_not_found");
    {
        gProgramFill = 0x11;
        ShaderPort ownShaders(own, nullptr);
        ModelPort ownModel(own, true, true);
        const xess_host_unlock::Unlock ownUnlock(own, nullptr, 5, false);
        CHECK(!ownUnlock.Keeps2xModel() && ownUnlock.Applied().size() == 4);
        for (const auto& site : ownUnlock.Applied()) CHECK(site.fg);
        CHECK(Code(shared) == stock);

        // OptiScaler's own output then ports the shared image, with the copy's port live; each gets its own programs.
        const auto patched = Code(own);
        gProgramFill = 0x22;
        ShaderPort sharedShaders(shared, nullptr);
        ModelPort sharedModel(shared, true, true);
        const xess_host_unlock::Unlock sharedUnlock(shared, nullptr, 3, false);
        CHECK(Code(own) == patched && Code(shared) != stock);
        const std::vector<unsigned char> ownProgram(500, 0x11), sharedProgram(500, 0x22);
        CHECK(Supplied(own) == ownProgram);
        CHECK(Supplied(shared) == sharedProgram);
        // One port per image, as before.
        CHECK(Thrown([&] { ShaderPort twice(own, nullptr); }) == "shader_port_identity");
        CHECK(!Thrown([&] { ModelPort twice(own, true, true); }).empty());
        CHECK(Supplied(own) == ownProgram);
        CHECK(Code(own) == patched);
    }
    // The ports are gone from both (XeFG frees its records at exit); a new one can be made.
    CHECK(Thrown([&] { ModelPort later(shared, true, true); ShaderPort shaders(shared, nullptr); }).empty());
}
}

int main(int argc, char** argv)
{
    const bool image = argc > 1 && !std::strcmp(argv[1], "image");
    if (argc > 1 && (!image || argc != 4)) { std::printf("usage: %s [image <libxess_fg.dll> <fg78|fg95>]\n", argv[0]); return 2; }
    try
    {
        gRoot = fs::absolute(image ? "xefg-private-" + std::string(argv[3]) : std::string("xefg-private"));
        fs::remove_all(gRoot);
        fs::create_directories(gRoot);
        if (image) Image(fs::absolute(argv[2]), argv[3]);
        else { Copies(); Refusals(); }
        if (!image) fs::remove_all(gRoot); // a loaded copy stays until the next run
    }
    catch (const std::exception& error)
    {
        ++gFailures;
        std::printf("FAIL %s\n%s", error.what(), gPortLog.c_str());
    }
    std::printf("%d checks, %d failures\n", gChecks, gFailures);
    return gFailures || !gChecks ? 1 : 0;
}
