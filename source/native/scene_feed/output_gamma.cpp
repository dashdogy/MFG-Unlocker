// gammaramp.1: see output_gamma.h.
#include "scene_feed/output_gamma.h"
#include "single_module.h"
#include <Windows.h>
#include <MinHook.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <iterator>

namespace scene_feed::output_gamma
{
namespace
{
using Microsoft::WRL::ComPtr;
using Capabilities = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput*, DXGI_GAMMA_CONTROL_CAPABILITIES*);
using Set = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput*, const DXGI_GAMMA_CONTROL*);
using Get = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput*, DXGI_GAMMA_CONTROL*);
// Their places in IDXGIOutput's table: after IUnknown's three, IDXGIObject's four and six of its own.
constexpr size_t kCapabilities = 13, kSet = 14, kGet = 15;
constexpr UINT kPoints = 1025;

std::atomic<Capabilities> gCapabilities{nullptr};
std::atomic<Set> gSet{nullptr};
std::atomic<Get> gGet{nullptr};
std::atomic<unsigned> gOwners{0};
std::atomic<bool> gAnswered{false}, gCurveTold{false};
SRWLOCK gLock = SRWLOCK_INIT;
bool gTried = false;                    // under gLock, with the two below
bool gCurveSet = false;
DXGI_GAMMA_CONTROL gCurve{};

void LogLine(const wchar_t* format, ...) noexcept
{
    wchar_t text[400];
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text, std::size(text), _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(text);
}

bool Standing() noexcept { return gOwners.load(std::memory_order_acquire) != 0; }

void Plain(DXGI_GAMMA_CONTROL& curve) noexcept
{
    curve = DXGI_GAMMA_CONTROL{};
    curve.Scale = {1.0f, 1.0f, 1.0f};
    for (UINT point = 0; point < kPoints; ++point) {
        const float value = float(point) / float(kPoints - 1);
        curve.GammaCurve[point] = {value, value, value};
    }
}

HRESULT STDMETHODCALLTYPE CapabilitiesAnswer(IDXGIOutput* output, DXGI_GAMMA_CONTROL_CAPABILITIES* capabilities)
{
    const HRESULT result = gCapabilities.load(std::memory_order_acquire)(output, capabilities);
    if (SUCCEEDED(result) || !capabilities || !Standing()) return result;
    capabilities->ScaleAndOffsetSupported = FALSE;
    capabilities->MaxConvertedValue = 1.0f;
    capabilities->MinConvertedValue = 0.0f;
    capabilities->NumGammaControlPoints = kPoints;
    for (UINT point = 0; point < kPoints; ++point) capabilities->ControlPointPositions[point] = float(point) / float(kPoints - 1);
    if (!gAnswered.exchange(true))
        LogLine(L"SCENEFEED_LIVE fullscreen stand-in: the game asked for its display's gamma controls, which Windows gives in real "
            L"fullscreen only (0x%08X): answered with the usual ones", unsigned(result));
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SetAnswer(IDXGIOutput* output, const DXGI_GAMMA_CONTROL* curve)
{
    const HRESULT result = gSet.load(std::memory_order_acquire)(output, curve);
    if (SUCCEEDED(result) || !curve || !Standing()) return result;
    float apart = 0.0f;
    for (UINT point = 0; point < kPoints; ++point) {
        const float plain = float(point) / float(kPoints - 1);
        const DXGI_RGB& value = curve->GammaCurve[point];
        apart = (std::max)({apart, std::fabs(value.Red - plain), std::fabs(value.Green - plain), std::fabs(value.Blue - plain)});
    }
    AcquireSRWLockExclusive(&gLock);
    gCurve = *curve;
    gCurveSet = true;
    ReleaseSRWLockExclusive(&gLock);
    if (apart > 0.01f && !gCurveTold.exchange(true))
        LogLine(L"SCENEFEED_LIVE fullscreen stand-in: the game's brightness curve is up to %.3f off a plain one, which a borderless "
            L"window does not show", double(apart));
    return S_OK;
}

HRESULT STDMETHODCALLTYPE GetAnswer(IDXGIOutput* output, DXGI_GAMMA_CONTROL* curve)
{
    const HRESULT result = gGet.load(std::memory_order_acquire)(output, curve);
    if (SUCCEEDED(result) || !curve || !Standing()) return result;
    AcquireSRWLockShared(&gLock);
    const bool set = gCurveSet;
    if (set) *curve = gCurve;
    ReleaseSRWLockShared(&gLock);
    if (!set) Plain(*curve);
    return S_OK;
}

// The function in the display's table, where it is Windows' own.
void* Own(IDXGIOutput* output, size_t place, HMODULE dxgi) noexcept
{
    void* const function = output ? (*reinterpret_cast<void***>(output))[place] : nullptr;
    HMODULE module = nullptr;
    return function && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(function), &module) && module == dxgi ? function : nullptr;
}

// Windows' own dxgi.dll, by its path among the loaded modules. hostgamma.2: an OptiScaler that is the game's dxgi.dll answers every
// load of that name with itself, the one of Windows' by its full path too, so LoadSystemModule finds none there.
HMODULE WindowsDxgi() noexcept
{
    constexpr wchar_t kName[] = L"\\dxgi.dll";
    wchar_t path[MAX_PATH]{};
    HMODULE dxgi = nullptr;
    const UINT count = GetSystemDirectoryW(path, MAX_PATH);
    if (count && count < MAX_PATH - std::size(kName) && !wcscat_s(path, kName)
        && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, path, &dxgi) && dxgi) return dxgi;
    return single_module::LoadSystemModule(L"dxgi.dll");
}

ComPtr<IDXGIOutput> AnyDisplay(HMODULE dxgi) noexcept
{
    using Create = HRESULT(WINAPI*)(REFIID, void**);
    ComPtr<IDXGIOutput> found;
    ComPtr<IDXGIFactory1> factory;
    const auto create = reinterpret_cast<Create>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    if (!create || FAILED(create(IID_PPV_ARGS(&factory))) || !factory) return found;
    for (UINT at = 0; at < 16 && !found; ++at) {
        ComPtr<IDXGIAdapter> adapter;
        if (factory->EnumAdapters(at, &adapter) != S_OK || !adapter) break;
        if (adapter->EnumOutputs(0, &found) != S_OK) found.Reset();
    }
    return found;
}

template<class Function> bool Place(void* target, Function detour, std::atomic<Function>& original) noexcept
{
    void* trampoline = nullptr;
    if (!target || MH_CreateHook(target, reinterpret_cast<void*>(detour), &trampoline) != MH_OK || !trampoline) return false;
    // Published before the hook is on: a call may come through at once.
    original.store(reinterpret_cast<Function>(trampoline), std::memory_order_release);
    if (MH_EnableHook(target) == MH_OK) return true;
    MH_RemoveHook(target);
    return false;
}

// Once a process, under gLock. The hooks stay: without a chain that stands in they pass every answer on.
const wchar_t* Arm(IDXGIOutput* output) noexcept
{
    const HMODULE dxgi = WindowsDxgi();
    if (!dxgi) return L"no dxgi.dll";
    ComPtr<IDXGIOutput> display;
    if (!Own(output, kCapabilities, dxgi)) {
        display = AnyDisplay(dxgi);
        output = display.Get();
    }
    void* const capabilities = Own(output, kCapabilities, dxgi);
    if (!capabilities) return L"no display of DXGI's";
    const MH_STATUS initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) return L"no hook";
    // The curve's two first: a game that is told it has points sets them next.
    const bool set = Place(Own(output, kSet, dxgi), &SetAnswer, gSet), get = Place(Own(output, kGet, dxgi), &GetAnswer, gGet);
    if (!Place(capabilities, &CapabilitiesAnswer, gCapabilities)) return L"no hook";
    return set && get ? nullptr : L"the capabilities alone";
}
}

void StandIn(Owner owner, bool on, IDXGIOutput* output) noexcept
{
    if (!on) {
        gOwners.fetch_and(~unsigned(owner), std::memory_order_acq_rel);
        return;
    }
    AcquireSRWLockExclusive(&gLock);
    const bool first = !gTried;
    gTried = true;
    const wchar_t* const why = first ? Arm(output) : nullptr;
    ReleaseSRWLockExclusive(&gLock);
    gOwners.fetch_or(unsigned(owner), std::memory_order_acq_rel);
    if (first)
        LogLine(L"SCENEFEED_LIVE fullscreen stand-in: the display's gamma controls are %ls%ls%ls", why ? L"NOT answered for in full (" :
            L"answered for", why ? why : L"", why ? L")" : L"");
}
}
