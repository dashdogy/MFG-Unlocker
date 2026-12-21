// The real plug-in widget adapter with a scripted host. No ImGui context, settings file, COM or device.
#include "scene_feed/opti_controls.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
using namespace scene_feed::opti_controls;
int failures = 0;
void Check(bool result, const char* condition, int line)
{
    if (!result) {
        std::fprintf(stderr, "line %d: %s\n", line, condition);
        ++failures;
    }
}
#define CHECK(expr) Check((expr), #expr, __LINE__)

constexpr Labels labels{
    {"DLSS", "##dlss", "help"}, {"DLSS quality", "##quality", "help"}, {"Jitter", "##jitter", "help"},
    {"Auto", "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"}
};

struct Host
{
    bool disabled = false, qualityDisabled = false, jitterDisabled = false, failSave = false;
    int controls = 0, tips = 0;
    int32_t choose = -2, shown = -1;
    bool clickAll = false, nativeOnly = false;
    const char* click = "";
    std::vector<std::wstring> writes;
};
Host host;

bool Checkbox(const char* name, bool* value)
{
    ++host.controls;
    if (!std::strcmp(name, "Jitter##jitter")) host.jitterDisabled = host.disabled;
    // Deliberately report changes even for disabled widgets. The plugin must refuse.
    if (!host.clickAll && std::strcmp(name, host.click)) return false;
    *value = !*value;
    return true;
}
bool Combo(const char* name, int32_t* value, const char* const* items, int32_t count, const bool* unavailable)
{
    ++host.controls;
    host.qualityDisabled = host.disabled;
    host.shown = *value;
    CHECK(!std::strcmp(name, "DLSS quality##quality") && count == 6 && bool(unavailable) == host.nativeOnly);
    if (unavailable)
        for (int32_t i = 0; i < count; ++i) CHECK(unavailable[i] == (i >= 2));
    CHECK(*value >= 0 && *value < count);
    for (int32_t i = 0; i < count; ++i) CHECK(!std::strcmp(items[i], labels.modes[i]));
    if (host.choose == -2) return false;
    *value = host.choose;
    return true;
}

Values Paint(Pending& pending, Route route, Values current, uint64_t now, bool stale = false)
{
    OptiPluginApi api{};
    api.Checkbox = &Checkbox;
    api.Combo = &Combo;
    api.Disabled = [](bool disabled) { host.disabled = disabled; };
    api.ItemTooltip = [](const char* help) { CHECK(help && *help); ++host.tips; };
    const auto save = [](const wchar_t* section, const wchar_t* key, const wchar_t* value) {
        if (host.failSave) return false;
        host.writes.emplace_back(std::wstring(section) + L"/" + key + L"=" + value);
        return true;
    };
    const Values result = Draw(PluginWidgets{api}, labels, route, current, pending, stale, now, save);
    CHECK(!host.disabled && host.controls == host.tips);
    return result;
}

void Controls()
{
    CHECK(!SharedReady(false, false) && SharedReady(true, false) && SharedReady(false, true));
    constexpr Route plugin{true, true, false, false};
    const Values active{true, false, DlssMode::eGame};
    Pending pending{};
    // A click and a pick in one frame: both are saved, and stand in the controls until the feed reads them back.
    host.choose = 2;
    host.click = "Jitter##jitter";
    const auto first = Paint(pending, plugin, active, 100);
    CHECK(first.jitter && first.quality == DlssMode::eQuality);
    CHECK(host.shown == 0 && !host.qualityDisabled && !host.jitterDisabled && host.controls == 3);
    CHECK(host.writes.size() == 2 && host.writes[0] == L"SceneFeed/OptiDlssMode=quality"
        && host.writes[1] == L"SceneFeed/Jitter=1");
    host = {};
    const auto second = Paint(pending, plugin, active, 200);
    CHECK(host.shown == 2 && second.jitter && host.writes.empty());
    host = {};
    const auto expired = Paint(pending, plugin, active, 2700);
    CHECK(host.shown == 0 && !expired.jitter && host.controls == 3);

    auto on = active;
    on.jitter = true;
    on.quality = DlssMode::eUltraPerformance;
    host = {};
    host.click = "Jitter##jitter";
    host.choose = 0;
    Paint(pending, plugin, on, 3000);
    CHECK(host.writes.size() == 2 && host.writes.front() == L"SceneFeed/OptiDlssMode=auto"
        && host.writes.back() == L"SceneFeed/Jitter=0");

    for (int invalid : {-1, 6, 100000}) {
        host = {};
        pending = {};
        host.choose = invalid;
        CHECK(Paint(pending, plugin, active, 4000).quality == DlssMode::eGame);
        CHECK(host.writes.empty() && !pending.quality.until);
    }
    host = {};
    host.failSave = true;
    host.choose = 4;
    host.click = "Jitter##jitter";
    const auto failed = Paint(pending, plugin, active, 5000);
    CHECK(host.writes.empty() && !failed.jitter && failed.quality == DlssMode::eGame && pending.errorUntil > 5000);
    CHECK(!pending.quality.until && !pending.jitter.until);
    host = {};
    host.click = "Jitter##jitter";
    CHECK(Paint(pending, plugin, active, 5100).jitter);
    CHECK(!pending.errorUntil && host.writes.size() == 1 && host.writes.front() == L"SceneFeed/Jitter=1");
    host = {};
    host.click = "DLSS##dlss";
    host.choose = 4;
    CHECK(!Paint(pending, plugin, active, 5200).dlss);
    CHECK(host.qualityDisabled && host.jitterDisabled && host.writes.size() == 1 && host.writes.front() == L"SceneFeed/Dlss=0");

    for (int blocked = 0; blocked != 4; ++blocked) {
        auto route = plugin;
        if (blocked == 0) route.attached = false;
        if (blocked == 1) route.offered = false;
        if (blocked == 2) route.game = true;
        pending = {};
        host = {};
        host.clickAll = true;
        host.choose = 3;
        Paint(pending, route, on, 6000, blocked == 3);
        CHECK(host.qualityDisabled && host.jitterDisabled && host.writes.empty() && host.controls == 3);
    }
    for (int32_t pick = 0; pick < 6; ++pick) {
        auto only = plugin;
        only.nativeOnly = true;
        host = {};
        host.choose = pick;
        host.nativeOnly = true;
        pending = {};
        Paint(pending, only, on, 7500);
        CHECK(host.writes.size() == (pick < 2 ? 1u : 0u));
        host = {};
        host.choose = pick;
        pending = {};
        Paint(pending, plugin, pick == 0 ? on : active, 7550);
        CHECK(host.writes.size() == 1 && host.writes.front() == std::wstring(L"SceneFeed/OptiDlssMode=")
            + scene_feed::live_policy::OptiDlssModeKey(DlssMode(pick)));
    }
}

// globalfix.1: the tab's wording and notes (opti_controls.h).
void Notes()
{
    // The upscaler's name: DLSS only when it says so; nothing offered yet keeps the DLSS wording.
    CHECK(UpscalerIsDlss(nullptr) && UpscalerIsDlss("") && UpscalerIsDlss("DLSS") && UpscalerIsDlss("DLSSD 310.5"));
    CHECK(UpscalerIsDlss("dlss"));
    CHECK(!UpscalerIsDlss("FSR 3.X 4.1.2") && !UpscalerIsDlss("XeSS 2.1") && !UpscalerIsDlss("DLS") && !UpscalerIsDlss("FSR"));

    // Auto at OptiScaler's ratio of 1.0 (no upscaler of the game's) says so; a fixed pick, a real ratio, an unsettled
    // ratio, DLSS off, a native-only game or a feed that is not this one's do not.
    Route feed{};
    feed.attached = feed.offered = true;
    CHECK(AutoAtNative(feed, true, DlssMode::eGame, 1.0));
    CHECK(!AutoAtNative(feed, true, DlssMode::eGame, 1.5));
    CHECK(!AutoAtNative(feed, true, DlssMode::eGame, 0.0));
    CHECK(!AutoAtNative(feed, true, DlssMode::eQuality, 1.0) && !AutoAtNative(feed, true, DlssMode::eDlaa, 1.0));
    CHECK(!AutoAtNative(feed, false, DlssMode::eGame, 1.0));
    Route native = feed;
    native.nativeOnly = true;
    CHECK(!AutoAtNative(native, true, DlssMode::eGame, 1.0));
    Route game = feed;
    game.game = true;
    CHECK(!AutoAtNative(game, true, DlssMode::eGame, 1.0));
    Route detached = feed;
    detached.attached = false;
    CHECK(!AutoAtNative(detached, true, DlssMode::eGame, 1.0));

    // The Plugin input in a game whose own inputs reach OptiScaler.
    CHECK(PluginInGameWithInputs(game) && !PluginInGameWithInputs(feed));
    Route gameDetached = game;
    gameDetached.attached = false;
    CHECK(!PluginInGameWithInputs(gameDetached));
}
}

int main()
{
    Controls();
    Notes();
    return failures ? 1 : 0;
}
