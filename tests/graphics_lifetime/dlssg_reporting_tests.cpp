#include "dlssg_reporting.h"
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
    history.Request(Choice::Auto);
    history.Submit(Choice::Dynamic, true);
    check(!std::strcmp(Label(history.Read().accepted), "dynamic") &&
        !std::strcmp(Label(history.Read().host), "auto"), "no capability ceiling as a dynamic count");
    history.Submit(Choice::Off, true);
    check(history.Read().accepted == Choice::Off, "accepted Off");
    history.Release();
    check(history.Read().accepted == Choice::Unknown && Generated(0) == Choice::Unknown &&
        Generated(UINT32_MAX) == Choice::Unknown && Generated(5) == Choice::X6, "no stale value, wrap or clamp");
    return failures ? 1 : 0;
}
