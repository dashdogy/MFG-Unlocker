#pragma once
// GitHub issue 197: a game that reads its own folder through DirectStorage (GTA V Enhanced) opens the files there for an
// instant, unbuffered and with read-only sharing, many times a second. While such a handle is open, moving a new copy
// over one of our files fails with ERROR_ACCESS_DENIED, so about half of the menu's saves were refused. The handle closes
// within milliseconds; the move is tried again for a short while before the save counts as failed.
#include <windows.h>

namespace file_replace
{
// Another process holds the target (or the temporary file) open for a moment.
inline bool Transient(DWORD error) noexcept
{
    return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION;
}

// MoveFileExW, retried for up to budgetMs while the failure is transient. GetLastError holds the last failure.
inline bool MoveRetrying(const wchar_t* from, const wchar_t* to, DWORD flags, DWORD budgetMs = 250) noexcept
{
    const ULONGLONG start = GetTickCount64();
    for (;;)
    {
        if (MoveFileExW(from, to, flags)) return true;
        const DWORD error = GetLastError();
        if (!Transient(error) || GetTickCount64() - start >= budgetMs)
        {
            SetLastError(error);
            return false;
        }
        Sleep(2);
    }
}
}
