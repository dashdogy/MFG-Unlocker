#include "dlssg_reporting.h"
#include "ui_dlssg_preset.h"
#include <cstring>
#include <cstdio>

int main()
{
    using namespace dlssg_reporting;
    int failures = 0;
    const auto check = [&](bool ok, const char* why) {
        if (!ok) { ++failures; std::printf("FAIL %s\n", why); }
    };
    constexpr uint32_t saved = 2;
    History history;
    check(history.Read().accepted == Choice::Unknown && !std::strcmp(Control(true, false, saved), "follow"),
        "Follow hides the stored fixed count");
    history.Request(Generated(2));
    history.Submit(Generated(2), true);
    check(history.Read().accepted == Choice::X3 && history.Read().host == Choice::X3, "host 3x accepted");
    history.Request(Generated(3));
    history.Submit(Generated(3), false);
    check(history.Read().Json(saved) ==
        ",\"savedFixedMultiplier\":2,\"dlssgHostRequest\":\"4x\",\"dlssgLastAccepted\":\"3x\"",
        "a rejected 4x request preserves the accepted 3x and saved 2x");
    history.Submit(Generated(1), true);
    check(history.Read().accepted == Choice::X2 && history.Read().host == Choice::X4, "provider cap distinct from host");
    check(history.Read().FollowLimited(2, true), "Darktide: Follow asked for 4x and accepted the 2x ceiling");
    check(!history.Read().FollowLimited(4, true), "a different count alone does not establish a limit");
    check(!history.Read().FollowLimited(2, false), "ignore the old acceptance during a pending or rejected change");
    check(!Snapshot{Choice::X4, Choice::X4}.FollowLimited(2, true), "a new limit is not applied retroactively");
    for (auto mode : {Choice::Unknown, Choice::Off, Choice::Auto, Choice::Dynamic}) {
        check(!Snapshot{Choice::X4, mode}.FollowLimited(2, true), "no accepted fixed count");
        check(!Snapshot{mode, Choice::X2}.FollowLimited(2, true), "no requested fixed count");
    }
    check(HostMultiplier("2x") == 2 && HostMultiplier("6x") == 6 && HostMultiplier("auto") == 0
        && HostMultiplier("7x") == 0 && HostMultiplier("4") == 0 && HostMultiplier("4x!") == 0,
        "show only known numeric requests");
    check(!std::strcmp(Control(false, false, 1), "off") && !std::strcmp(Control(true, false, 1), "follow")
        && !std::strcmp(Control(false, true, 1), "dynamic"), "report Off without overriding active modes");
    history.Request(Choice::Auto);
    history.Submit(Choice::Dynamic, true);
    check(!std::strcmp(Label(history.Read().accepted), "dynamic") &&
        !std::strcmp(Label(history.Read().host), "auto"), "no capability ceiling as a dynamic count");
    history.Submit(Choice::Off, true);
    check(history.Read().accepted == Choice::Off, "accepted Off");
    history.Release();
    check(history.Read().accepted == Choice::Unknown && Generated(0) == Choice::Unknown &&
        Generated(UINT32_MAX) == Choice::Unknown && Generated(5) == Choice::X6, "no stale value, wrap or clamp");

    namespace preset = ui_dlssg_preset;
    using preset::Status;
    MfgUnlockReShadeSnapshot view{};
    check(!preset::Shown(view), "no preset control without a DLSS-G provider");
    view.ampereProgramReadyMfg = TRUE;
    check(preset::Shown(view), "OptiScaler shows a prepared RTX 20/30 provider before its first read");
    view.ampereProgramReadyMfg = FALSE;
    view.activeProviderVersionMajor = 310;
    check(preset::Shown(view), "the selected provider remains visible");
    view.activeProviderVersionMajor = 0;
    view.dlssgPresetReadCount = 1;
    check(preset::Shown(view) && preset::Readback(view) == Status::GameDriver, "game / driver preset read");

    // #280: the configuration accepted C, but the created feature reported A.
    view.dlssgPresetSelectionFrozen = TRUE;
    view.dlssgPresetRequested = view.dlssgPresetLatched = view.dlssgPresetObserved = 3;
    view.dlssgPresetObservedValid = view.dlssgPresetCAvailable = TRUE;
    view.dlssgPresetReadCount = 4;
    view.dlssgPresetOverrideReadCount = 2;
    view.dlssgPresetInUse = 1;
    check(preset::Readback(view) == Status::Different, "a differing feature takes precedence over the supplied C");
    view.dlssgPresetSwitching = TRUE;
    check(preset::Readback(view) != Status::Different, "no mismatch during recreation");
    view.dlssgPresetSwitching = FALSE;
    view.dlssgPresetRequested = 2;
    check(preset::Readback(view) != Status::Different, "a pending choice is not a mismatch");
    view.dlssgPresetRequested = 3;
    view.dlssgPresetInUse = 0;
    check(preset::Readback(view) == Status::Supplied, "unknown feature preset confirms only the override");
    view.dlssgPresetInUse = 3;
    check(preset::Readback(view) == Status::Supplied, "matching feature preset");
    view.dlssgPresetObservedValid = FALSE;
    check(preset::Readback(view) == Status::Waiting, "a previous read alone does not confirm the override");
    view.dlssgPresetOverrideFailure = 1;
    check(preset::Readback(view) == Status::Failed, "failed override is reported");
    view.dlssgPresetCAvailable = FALSE;
    check(preset::Readback(view) == Status::UnsupportedC, "unavailable C keeps the version explanation");

    view.activeWrapperObserved = view.nvidiaCompatibilityResolved = TRUE;
    view.wrapperNativeMaximumMultiplier = 6;
    view.nvidiaCompatibilityTier = view.nvidiaPolicyCeilingMultiplier = view.safeMaximumMultiplier = 4;
    check(preset::LimitedByProfile(view), "OptiScaler can explain the 4x game limit on a 6x wrapper");
    view.safeMaximumMultiplier = 2;
    check(!preset::LimitedByProfile(view), "a lower runtime fallback is not the game's listed limit");
    view.nvidiaCompatibilityTier = view.nvidiaPolicyCeilingMultiplier = 2;
    check(preset::LimitedByProfile(view), "ordinary FG gets the conservative limit explanation");
    view.nvidiaCompatibilityResolved = FALSE;
    check(!preset::LimitedByProfile(view), "unresolved list is not a policy limit");
    return failures ? 1 : 0;
}
