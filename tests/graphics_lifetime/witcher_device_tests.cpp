#include "witcher_dots/device_handoff.h"
#include <cstdio>
#include <initializer_list>

int main()
{
    using namespace witcher_dots::handoff;
    using Result = Once::Result;
    int failures = 0;
    const auto check = [&](bool ok, const char* why) {
        if (!ok) { ++failures; std::printf("FAIL %s\n", why); }
    };
    const Sample original{Route::Foreign, 0x1000, 0x2040, 0x2000};
    for (Route route : {Route::Gateway, Route::Missing, Route::Invalid, Route::Ambiguous})
    {
        Once already;
        check(already.Arm({route, 0x1000, 0x2040, 0x2000}) && !already.Ready() &&
            !already.Arm(original) && already.Take(original, true, true, true) == Result::Skip,
            "ordinary system/ReShade gateway, missing or invalid import stays untouched");
    }
    check(!Sample{Route::Foreign, 0x1004, 0x2040, 0x2000}.Candidate() &&
          !Sample{Route::Foreign, 0x1000, 0x2040, 0}.Candidate(), "slot alignment and mapped owner required");
    for (Sample changed : { Sample{Route::Foreign, 0x1008, 0x2040, 0x2000},
                            Sample{Route::Foreign, 0x1000, 0x2080, 0x2000},
                            Sample{Route::Foreign, 0x1000, 0x2040, 0x3000}, Sample{Route::Gateway} })
    {
        Once stale;
        check(stale.Arm(original) && stale.Take(changed, true, true, true) == Result::Changed &&
            stale.Take(original, true, true, true) == Result::Skip, "changed slot, entry or owner cancels handoff");
    }
    Once fallback;
    check(fallback.Arm(original) && fallback.Ready(), "independent public observation armed");
    check(fallback.Take(original, false, true, true) == Result::Skip &&
        fallback.Take(original, true, false, true) == Result::Skip &&
        fallback.Take(original, true, true, false) == Result::Skip, "no private caller, failed result or unverified device");
    check(fallback.Take(original, true, true, true) == Result::Observe &&
        fallback.Take(original, true, true, true) == Result::Skip && !fallback.Ready(), "exactly one, even on re-entry");
    return failures ? 1 : 0;
}
