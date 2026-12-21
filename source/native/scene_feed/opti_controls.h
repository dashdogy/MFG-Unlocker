#pragma once
// The host tab and the shared overlay edit the same settings, with separate widget contexts.
// Keep the policy and persistence here so a disabled host widget cannot change a setting.
#include "optiscaler_plugin.h"
#include "scene_feed/live_policy.h"

namespace scene_feed::opti_controls
{
using live_policy::DlssMode;
inline constexpr uint32_t kScaledModes = (1u << live_policy::kDlssModes) - 4u; // all except Auto and DLAA
inline bool SharedReady(bool dlss, bool registered) noexcept
{
    return dlss || registered;
}

struct Route
{
    bool attached = false, offered = false, game = false;
    bool nativeOnly = false;

    bool Feed() const noexcept { return attached && offered && !game; }
};

// globalfix.1: OptiScaler's upscaler is DLSS only when the name it reports says so ("DLSS", "DLSSD"; not "FSR 3.X 4.1.2"
// or "XeSS"). Otherwise the tab says "Upscaler" and "Upscaling quality": on AMD and Intel cards FSR or XeSS does the
// work. No name yet (nothing offered) keeps the DLSS wording.
inline bool UpscalerIsDlss(const char* name) noexcept
{
    if (!name || !name[0]) return true;
    const auto is = [&](size_t i, char upper) { return name[i] == upper || name[i] == char(upper + ('a' - 'A')); };
    return is(0, 'D') && is(1, 'L') && is(2, 'S') && is(3, 'S');
}

// globalfix.1: Auto follows OptiScaler's ratio, which is 1.0 in a game with no upscaler of its own. The upscaler then
// runs at native size and the frame rate gains nothing (beta 1: "no upscaling" in The Evil Within 2 and Darksiders 3).
// True where the tab should say so and point at a quality.
inline bool AutoAtNative(const Route& route, bool on, DlssMode mode, double ratio) noexcept
{
    return route.Feed() && on && !route.nativeOnly && mode == DlssMode::eGame && ratio > 0.0 && ratio < 1.0001;
}

// globalfix.1: FG Input is Plugin in a game whose own upscaler or frame generation inputs reach OptiScaler (Crimson
// Desert, beta 1). The Plugin input is for games without them; there OptiScaler's FG input should be the game's.
inline bool PluginInGameWithInputs(const Route& route) noexcept
{
    return route.attached && route.game;
}

template<class Value>
struct Pick
{
    Value value{};
    uint64_t until = 0;
    Value Shown(Value current, uint64_t now) const noexcept { return now < until ? value : current; }
    void Saved(Value pick, uint64_t now) noexcept { value = pick; until = now + 2500; }
};

struct Pending
{
    Pick<bool> dlss, jitter;
    Pick<DlssMode> quality;
    uint64_t errorUntil = 0;
};

struct Values
{
    bool dlss = false, jitter = false;
    DlssMode quality = DlssMode::eGame;
};
struct Label { const char* name; const char* id; const char* help; };
struct Labels
{
    Label dlss, quality, jitter;
    const char* modes[live_policy::kDlssModes];
};

// Only the plugin API can draw in the host's ImGui context. Disabled(bool) is a state,
// not a stack, so finish each control with the host enabled for the next card.
struct PluginWidgets
{
    const OptiPluginApi& ui;
    bool Toggle(const Label& item, bool& value, bool disabled) const
    {
        char text[256]{};
        std::snprintf(text, sizeof(text), "%s%s", item.name, item.id);
        ui.Disabled(disabled);
        const bool changed = ui.Checkbox(text, &value);
        ui.ItemTooltip(item.help);
        ui.Disabled(false);
        return changed;
    }
    bool Quality(const Labels& labels, int32_t& value, bool disabled, bool nativeOnly) const
    {
        char text[256]{};
        std::snprintf(text, sizeof(text), "%s%s", labels.quality.name, labels.quality.id);
        ui.Disabled(disabled);
        bool unavailable[live_policy::kDlssModes]{};
        for (uint32_t i = 0; i < live_policy::kDlssModes; ++i) unavailable[i] = (kScaledModes & (1u << i)) != 0;
        const bool changed = ui.Combo(text, &value, labels.modes, int32_t(live_policy::kDlssModes), nativeOnly ? unavailable : nullptr);
        ui.ItemTooltip(labels.quality.help);
        ui.Disabled(false);
        return changed;
    }
};

template<class Widgets, class Save>
Values Draw(const Widgets& widgets, const Labels& labels, const Route& route, const Values& current,
    Pending& pending, bool stale, uint64_t now, Save save)
{
    Values shown;
    const auto toggle = [&](const Label& label, bool enabled, Pick<bool>& pick, bool actual,
                            const wchar_t* section, const wchar_t* key, const wchar_t* on) {
        const bool previous = pick.Shown(actual, now);
        bool next = previous;
        if (!widgets.Toggle(label, next, stale || !enabled) || stale || !enabled || next == previous) return previous;
        if (!save(section, key, next ? on : L"0")) {
            pending.errorUntil = now + 4000;
            return previous;
        }
        pending.errorUntil = 0;
        pick.Saved(next, now);
        return next;
    };

    shown.dlss = toggle(labels.dlss, route.Feed(), pending.dlss, current.dlss, L"SceneFeed", L"Dlss", L"1");
    const bool editable = route.Feed() && shown.dlss && !stale;
    shown.quality = pending.quality.Shown(current.quality, now);
    if (uint32_t(shown.quality) >= live_policy::kDlssModes) shown.quality = DlssMode::eGame;
    int32_t value = int32_t(shown.quality);
    if (widgets.Quality(labels, value, !editable, route.nativeOnly) && editable && value >= 0
        && uint32_t(value) < live_policy::kDlssModes && (!route.nativeOnly || value <= int32_t(DlssMode::eDlaa))
        && value != int32_t(shown.quality)) {
        if (save(L"SceneFeed", L"OptiDlssMode", live_policy::OptiDlssModeKey(DlssMode(value)))) {
            pending.errorUntil = 0;
            shown.quality = DlssMode(value);
            pending.quality.Saved(shown.quality, now);
        } else pending.errorUntil = now + 4000;
    }
    shown.jitter = toggle(labels.jitter, route.Feed() && shown.dlss, pending.jitter, current.jitter, L"SceneFeed", L"Jitter", L"1");
    return shown;
}
}
