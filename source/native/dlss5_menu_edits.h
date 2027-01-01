#pragma once

#include "dlss5_policy.h"

namespace dlss5
{
// The DLSS 5 and Keybinds pages share a compare key. The OptiScaler tab
// and the standalone menu both defer slider writes until release or a timer.
struct MenuEdits
{
    bool dirty = false;
    bool held = false; // A pending Resolution Scale or Pass Count change.
    bool binding = false;
    uint64_t lastEdit = 0; // OptiScaler's delay before reading saved settings again.

    // Disabled widgets alone cannot stop key polling, a release or a delayed
    // save. Drop unfinished edits so none can overwrite newer settings on return.
    void CancelIfLocked(bool stale, uint32_t otherMod, const Settings& saved, Settings& current) noexcept
    {
        if (!stale && !otherMod) return;
        *this = {};
        current = saved;
    }
};
}
