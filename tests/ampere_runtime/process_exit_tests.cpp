// indiefix.1: process_exit::Underway() is false while a process runs, its exit handlers included, and true once Windows
// unloads its modules, which is when NVIDIA's DLSS-G plug-in releases its features. The end is watched in a child of
// this test, from a thread-local-storage callback: Windows calls it as it calls a DLL's DllMain.
#include "process_exit.h"
#include <cstdio>
#include <cstdlib>
#include <cwchar>

namespace
{
constexpr UINT kUnderway = 42, kNotUnderway = 43, kEarly = 44;
bool gChild = false;

void NTAPI AtUnload(PVOID, DWORD reason, PVOID)
{
    if (reason == DLL_PROCESS_DETACH && gChild)
        TerminateProcess(GetCurrentProcess(), process_exit::Underway() ? kUnderway : kNotUnderway);
}

void AtExit()
{
    if (process_exit::Underway()) TerminateProcess(GetCurrentProcess(), kEarly);
}
}

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:gProcessExitCallback")
#pragma const_seg(".CRT$XLY")
extern "C" const PIMAGE_TLS_CALLBACK gProcessExitCallback = AtUnload;
#pragma const_seg()

int wmain(int count, wchar_t** arguments)
{
    if (count > 1 && !std::wcscmp(arguments[1], L"child"))
    {
        gChild = true;
        std::atexit(AtExit);
        return 0;
    }
    if (process_exit::Underway())
    {
        std::puts("PROCESS_EXIT_TESTS_FAIL underway in a running process");
        return 1;
    }
    wchar_t path[MAX_PATH]{}, line[MAX_PATH + 16]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    swprintf_s(line, L"\"%ls\" child", path);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(path, line, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child))
    {
        std::printf("PROCESS_EXIT_TESTS_FAIL no child process (%lu)\n", GetLastError());
        return 1;
    }
    DWORD code = 0;
    const bool ended = WaitForSingleObject(child.hProcess, 30000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.hProcess, &code);
    if (!ended) TerminateProcess(child.hProcess, 1);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    if (!ended || code != kUnderway)
    {
        std::printf("PROCESS_EXIT_TESTS_FAIL ended=%d code=%lu, expected %u (43: not underway at unload, 44: underway in an "
            "exit handler, 0: the callback did not run)\n", ended, code, kUnderway);
        return 1;
    }
    std::puts("PROCESS_EXIT_TESTS_PASS");
    return 0;
}
