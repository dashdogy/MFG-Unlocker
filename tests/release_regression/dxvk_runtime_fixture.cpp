#include <Windows.h>
// A DXVK runtime as the loader sees it: no graphics import at all. It loads vulkan-1.dll and resolves what it needs
// from it with GetProcAddress, from its own image. DxvkRuntimeFixture carries DXVK's version resource;
// DxvkImpostorFixture is the same code without one, as a wrapper DLL of the same name would be.
extern "C" __declspec(dllexport) FARPROC WINAPI RuntimeLookup(const wchar_t* library, LPCSTR name)
{
    const HMODULE module = GetModuleHandleW(library);
    FARPROC volatile entry = module ? GetProcAddress(module, name) : nullptr; // No tail call out of this image.
    return entry;
}
BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
