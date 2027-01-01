// GitHub issue 149 follow-up: the RTX 40 2X hold (ada_gate_hold.h). A game's old nvngx_dlssg.dll (no multi-frame
// check) beside NVIDIA's OTA 310.x (check restored): a mid-game inspection of the old file must not hold 2X again.
#include "ada_gate_hold.h"
#include "fg_lifetime_tracker.h"
#include "universal_route_policy.h"

#include <iostream>
#include <thread>
#include <vector>

namespace
{
unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{
    ++checks;
    failures += !ok;
    std::cout << (ok ? "PASS " : "FAIL ") << text << '\n';
}
using ada_gate_hold::Change;
using ada_gate_hold::Hold;
using ada_gate_hold::Source;
constexpr bool kMissing = true, kHasCheck = false;
}

int main()
{
    {
        // #290, RTX 4090: the wrapper accepted 2X, the runtime finished an FG Create, but
        // no provider was selected. Its next 4X request and its advertised 6X must stay at 2X.
        Hold hold;
        fg_lifetime::Tracker<> tracker;
        ada_gate_hold::PublicRoute route{};
        route.wrapperPatched = true;
        const auto limit = [&](uint32_t generated) {
            route.lifetime = tracker.Read();
            return hold.Limit(route).Generated(generated);
        };
        Check(limit(5) == 5, "ordinary startup before a feature exists");
        tracker.BeginCreate();
        route.unresolvedCreate = true;
        tracker.Created(0, 7);
        Check(limit(5) == 5, "allow a nested provider to establish the route before Create returns");
        tracker.EndCreate();
        Check(limit(3) == 1, "unresolved live feature caps a public 4X request");
        Check(limit(5) == 1, "the game's public maximum agrees with the 2X limit");
        Check(limit(0) == 0 && limit(1) == 1, "zero and one generated frame stay unchanged");
        route.providerSelected = true;
        Check(limit(5) == 5, "a selected provider keeps its own decision");
        route.providerSelected = false;
        route.providerReady = true;
        Check(limit(5) == 5, "a ready provider needs no fallback");
        route.providerReady = false;
        route.otherGenerator = true;
        Check(limit(5) == 5, "replacement generators retain their range");
        route.otherGenerator = false;
        route.wrapperPatched = false;
        Check(limit(5) == 5, "the game's unmodified wrapper retains control");
        route.wrapperPatched = true;
        route.unresolvedCreate = false;
        Check(limit(5) == 5, "an unseen runtime Create cannot establish the case");
        route.unresolvedCreate = true;
        tracker.BeginCreate();
        tracker.Created(1, 8);
        tracker.EndCreate();
        Check(limit(5) == 5, "no guess when more than one feature is live");
        tracker.Released(1, 8);
        Check(limit(2) == 1, "the sole unresolved feature is held again");
        tracker.Released(0, 7);
        Check(limit(5) == 5, "next feature starts with a clean decision");
        tracker.ObserveProviderCreate();
        tracker.Created(0, 9);
        Check(limit(5) == 5, "inexact lifetime tracking does not establish the case");
    }
    {
        // The reported order: old file, OTA (check restored), old file again, Create on OTA, old file mid-game.
        Hold hold;
        Check(hold.Note(kMissing, Source::eInspection) == Change::eHeld && hold.Held(), "an old provider alone holds 2X before any Create");
        Check(hold.Note(kHasCheck, Source::eInspection) == Change::eLifted && !hold.Held(), "a provider with the check lifts it");
        Check(hold.Note(kMissing, Source::eInspection) == Change::eNone && !hold.Held(),
            "the old provider inspected again beside one with the check does not hold");
        Check(hold.Note(kHasCheck, Source::eCreate) == Change::eNone && !hold.Held(), "the Create on the provider with the check keeps it lifted");
        bool stayed = true;
        for (int i = 0; i < 100; ++i) stayed &= hold.Note(kMissing, Source::eInspection) == Change::eNone && !hold.Held();
        Check(stayed, "mid-game inspections of the old provider never bring the hold back (the reported bug)");
    }
    {
        // Issue 149 itself (AION 2): only an old provider, and the Create uses it.
        Hold hold;
        Check(hold.Note(kMissing, Source::eInspection) == Change::eHeld, "AION 2: the old provider holds 2X at inspection");
        Check(hold.Note(kMissing, Source::eCreate) == Change::eNone && hold.Held(), "AION 2: and the Create on it keeps the hold");
        Check(hold.Note(kHasCheck, Source::eInspection) == Change::eNone && hold.Held(),
            "a later inspection of a provider with the check does not lift what the Create decided");
        Check(hold.Note(kHasCheck, Source::eCreate) == Change::eLifted && !hold.Held(), "a later Create on a provider with the check lifts it");
    }
    {
        // A Create on the old provider beside one with the check: the provider in use decides.
        Hold hold;
        hold.Note(kHasCheck, Source::eInspection);
        hold.Note(kMissing, Source::eInspection);
        Check(!hold.Held(), "before the Create, a provider with the check keeps it lifted whatever the order");
        Check(hold.Note(kMissing, Source::eCreate) == Change::eHeld && hold.Held(), "a Create that uses the old provider holds 2X");
        using namespace universal_route_policy;
        Readiness state{};
        state.activeRoute = state.wrapperPatched = state.structuresCompatible = state.setterCovered = state.stateEntryCovered = true;
        state.adapterVerified = state.createCovered = state.evaluateCovered = true;
        state.countGateUnavailable = hold.Held();
        Check(EvaluateReadiness(state) == Failure::eProviderNotSelected, "no active provider is not a 2X diagnosis");
        state.providerSelected = true;
        Check(EvaluateReadiness(state) == Failure::eCountGateUnavailable, "issue 238: explain the active provider's 2X limit");
        state.providerChanged = true;
        Check(EvaluateReadiness(state) == Failure::eProviderChangedAfterCreate, "a changed provider takes precedence");
        state.providerChanged = state.countGateUnavailable = false;
        Check(EvaluateReadiness(state) == Failure::eMidpointNotReady, "a different midpoint refusal keeps its reason");
        state.midpointReadyAtCreate = true;
        Check(EvaluateReadiness(state) == Failure::eNone, "a ready route needs no warning");
    }
    {
        // Inspections and a Create from different threads: the Create's decision stands.
        Hold hold;
        hold.Note(kMissing, Source::eInspection);
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t)
            threads.emplace_back([&hold] {
                for (int i = 0; i < 10000; ++i) hold.Note(kMissing, Source::eInspection);
            });
        hold.Note(kHasCheck, Source::eCreate);
        for (auto& thread : threads) thread.join();
        Check(!hold.Held(), "inspections racing a Create cannot undo it");
    }
    {
        Hold hold;
        Check(!hold.Held(), "nothing noted: no hold");
    }
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
