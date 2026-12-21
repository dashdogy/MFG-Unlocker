#pragma once

#include "dlss5_presets.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// dlss5import.1: the DLSS 5 settings other DLSS 5 mods saved for this game, as presets (dlss5_presets.h). The menu
// reads their files beside the game's executable the first time it shows the DLSS 5 presets, and again when From mods
// is pressed, and adds each set of settings under the mod's name. The other mods' files are only read.
//
// Sources (key names and choices taken from each mod's saved files and settings tables, 5 Dec 2026):
//   ReShade.ini [RENODX-DLSS-preset1..3]  The RenoDX DLSS add-on (renodx-dlss.addon64): one preset per slot it saved.
//                                         [RENODX-DLSS] holds the Hook Method, resources, UI correction and encoding
//                                         of every slot. The DLSS 5 tab's settings follow this add-on's, so its
//                                         choices map one to one.
//   ReShade.ini [RenoDX.DLSS5]            The RenoDX DLSS5 add-ons (renodx-dlss5, the DLSS5 Easy Installer's
//                                         renodx-dlss5++): one flat set of NR* keys.
//   OptiScaler.ini [DlssNr]               OptiScaler builds with DLSS 5 Neural Rendering; "auto" is the build's default.
// A setting with no match here keeps the preset baseline (the provider's own look); a value outside our range is
// clamped (Sanitized), a choice we do not have is left at the baseline.
namespace dlss5::other_mods
{
struct Found
{
    // Stable for each source and slot ("renodx-dlss-preset1", "renodx-dlss5", "optiscaler-dlssnr"): the marks' key.
    std::string key;
    // The preset's name: the mod's name, with the slot when the mod saved more than one.
    std::string name;
    Settings settings{};
};

// One key=value line of an INI file, under its section.
struct IniValue
{
    std::string section, key, value;
};

inline std::string_view Trimmed(std::string_view text) noexcept
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
    return text;
}

// An INI file as both mods write it: [section] lines, key=value lines, ';' and '#' lines are comments. A UTF-8 byte
// order mark is skipped.
inline std::vector<IniValue> ParseIni(std::string_view content)
{
    std::vector<IniValue> values;
    if (content.substr(0, 3) == "\xEF\xBB\xBF") content.remove_prefix(3);
    std::string section;
    while (!content.empty())
    {
        const size_t newline = content.find('\n');
        const std::string_view line = Trimmed(content.substr(0, newline));
        content = newline == std::string_view::npos ? std::string_view{} : content.substr(newline + 1);
        if (line.empty() || line.front() == ';' || line.front() == '#') continue;
        if (line.front() == '[')
        {
            const size_t close = line.find(']');
            section = close == std::string_view::npos ? std::string{} : std::string(Trimmed(line.substr(1, close - 1)));
            continue;
        }
        const size_t equals = line.find('=');
        if (equals == std::string_view::npos || section.empty()) continue;
        const std::string_view key = Trimmed(line.substr(0, equals));
        if (!key.empty()) values.push_back({section, std::string(key), std::string(Trimmed(line.substr(equals + 1)))});
    }
    return values;
}

// Section and key names compare without ASCII case, as Windows' profile functions do; the first of a repeated key
// counts. Nullptr when absent.
inline const std::string* Lookup(const std::vector<IniValue>& values, std::string_view section, std::string_view key)
{
    for (const IniValue& value : values)
        if (presets::SameName(value.section, section) && presets::SameName(value.key, key)) return &value.value;
    return nullptr;
}

inline bool HasSection(const std::vector<IniValue>& values, std::string_view section)
{
    for (const IniValue& value : values)
        if (presets::SameName(value.section, section)) return true;
    return false;
}

// A finite number; "auto" and anything else are no value.
inline bool ParseNumber(std::string_view text, float& value) noexcept
{
    text = Trimmed(text);
    if (!text.empty() && text.front() == '+') text.remove_prefix(1);
    if (text.empty()) return false;
    float parsed = 0.0f;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !std::isfinite(parsed)) return false;
    value = parsed;
    return true;
}

// true/false, or 1/0 as ReShade writes a bool.
inline bool ParseFlag(std::string_view text, bool& value) noexcept
{
    text = Trimmed(text);
    if (text == "1" || presets::SameName(text, "true")) { value = true; return true; }
    if (text == "0" || presets::SameName(text, "false")) { value = false; return true; }
    return false;
}

// Reads one section's keys into settings and counts what it read.
struct SectionReader
{
    const std::vector<IniValue>& values;
    std::string_view section;
    uint32_t read = 0;

    bool Real(std::string_view key, float& target, float scale = 1.0f)
    {
        const std::string* text = Lookup(values, section, key);
        float value = 0.0f;
        if (!text || !ParseNumber(*text, value)) return false;
        target = value * scale;
        ++read;
        return true;
    }

    // A whole number from minimum to maximum; another value is a choice we do not have.
    bool Choice(std::string_view key, uint32_t& target, uint32_t minimum, uint32_t maximum)
    {
        const std::string* text = Lookup(values, section, key);
        float value = 0.0f;
        if (!text || !ParseNumber(*text, value) || value != std::floor(value)
            || value < static_cast<float>(minimum) || value > static_cast<float>(maximum)) return false;
        target = static_cast<uint32_t>(value);
        ++read;
        return true;
    }

    bool Flag(std::string_view key, bool& target)
    {
        const std::string* text = Lookup(values, section, key);
        bool value = false;
        if (!text || !ParseFlag(*text, value)) return false;
        target = value;
        ++read;
        return true;
    }
};

inline constexpr uint32_t StageValue(Stage stage) noexcept { return static_cast<uint32_t>(stage); }

// The RenoDX DLSS add-on's look, per preset slot.
inline uint32_t ReadRenoDxDlssLook(SectionReader reader, Settings& s)
{
    reader.Real("DirectNeuralRenderingIntensity", s.intensity);
    reader.Choice("DirectNeuralRenderingStyle", s.model, 0, 2);
    reader.Real("DirectNeuralRenderingLocalStructureStrength", s.structure);
    reader.Real("DirectNeuralRenderingLocalToneStrength", s.tone);
    reader.Flag("DirectNeuralRenderingAutoMask", s.characterMask);
    reader.Real("DirectNeuralRenderingSkinStructureStrength", s.character);
    reader.Real("DirectNeuralRenderingProcessingScale", s.scale);
    reader.Choice("DirectNeuralRenderingFilterDomain", s.domain, 0, 2);
    reader.Choice("DirectNeuralRenderingDownsampleFilter", s.downsample, 0, 2);
    reader.Choice("DirectNeuralRenderingUpsampleFilter", s.upsample, 0, 2);
    reader.Choice("DirectNeuralRenderingScaleReconstruction", s.reconstruction, 0, 1);
    reader.Choice("DirectNeuralRenderingPreset", s.preset, 0, 2);
    reader.Choice("DirectNeuralRenderingPassCount", s.passes, 1, kMaxPasses);
    reader.Choice("DirectNeuralRenderingSignalEncoding", s.signal, 0, 2);
    reader.Flag("DirectNeuralRenderingBlockHudless", s.blockHudless);
    reader.Real("DirectNeuralRenderingExposure", s.exposure);
    reader.Choice("DirectNeuralRenderingExposureMode", s.exposureMode, 0, 2);
    return reader.read;
}

// Its add-on-wide settings, the same for every slot. Hook Method Off (0) keeps the baseline: a preset turns DLSS 5 on.
inline void ReadRenoDxDlssShared(SectionReader reader, Settings& s)
{
    uint32_t stage = 0;
    if (reader.Choice("DirectNeuralRenderingHookStage", stage, 0, 3) && stage != 0) s.stage = stage;
    reader.Choice("DirectNeuralRenderingReuseDlssUpscalingResources", s.resources, 0, 2);
    reader.Choice("DirectNeuralRenderingUiCorrectionMode", s.uiCorrection, 0, 2);
    reader.Choice("DirectNeuralRenderingEncoding", s.encoding, 0, 5);
    reader.Real("DirectNeuralRenderingDiffuseWhiteNits", s.diffuseWhite);
    reader.Flag("DirectNeuralRenderingDiffuseWhiteOverride", s.diffuseWhiteOverride);
}

// The RenoDX DLSS5 add-ons. Their transfer, paper white and look-grading keys have no match here.
inline uint32_t ReadRenoDxDlss5(SectionReader reader, Settings& s)
{
    reader.Choice("NRPreset", s.preset, 0, 2);
    reader.Choice("NRStyle", s.model, 0, 2);
    reader.Real("NRIntensity", s.intensity);
    reader.Real("NRLocalStructure", s.structure);
    reader.Real("NRLocalTone", s.tone);
    reader.Real("NRSkinStructure", s.character);
    reader.Flag("NRAutoMask", s.characterMask);
    bool flag = false;
    if (reader.Flag("NRUICorrection", flag))
        s.uiCorrection = static_cast<uint32_t>(flag ? UiCorrection::eOn : UiCorrection::eOff);
    if (reader.Flag("NRPreUpscale", flag)) s.stage = StageValue(flag ? Stage::eRender : Stage::eUpscaled);
    reader.Choice("NRPasses", s.passes, 1, kMaxPasses);
    return reader.read;
}

// Found in a ReShade.ini: the RenoDX DLSS slots, then RenoDX DLSS5.
inline void FromReShade(std::string_view content, std::vector<Found>& found)
{
    const std::vector<IniValue> values = ParseIni(content);
    std::vector<Found> slots;
    for (unsigned slot = 1; slot <= 3; ++slot)
    {
        const std::string section = "RENODX-DLSS-preset" + std::to_string(slot);
        Found source;
        source.settings = presets::Baseline();
        if (!ReadRenoDxDlssLook({values, section}, source.settings)) continue;
        ReadRenoDxDlssShared({values, "RENODX-DLSS"}, source.settings);
        source.key = "renodx-dlss-preset" + std::to_string(slot);
        source.name = "RenoDX DLSS #" + std::to_string(slot);
        source.settings = Sanitized(source.settings);
        slots.push_back(std::move(source));
    }
    if (slots.size() == 1) slots.front().name = "RenoDX DLSS";
    for (Found& slot : slots) found.push_back(std::move(slot));
    Found flat;
    flat.settings = presets::Baseline();
    if (ReadRenoDxDlss5({values, "RenoDX.DLSS5"}, flat.settings))
    {
        flat.key = "renodx-dlss5";
        flat.name = "RenoDX DLSS5";
        flat.settings = Sanitized(flat.settings);
        found.push_back(std::move(flat));
    }
}

// Found in an OptiScaler.ini: its [DlssNr] settings, when any is set or Neural Rendering is turned on. A section of
// only "auto" values (the file as the build ships it) is not the player's.
inline void FromOptiScaler(std::string_view content, std::vector<Found>& found)
{
    const std::vector<IniValue> values = ParseIni(content);
    constexpr std::string_view kSection = "DlssNr";
    if (!HasSection(values, kSection)) return;
    Settings s = presets::Baseline();
    SectionReader reader{values, kSection};
    reader.Choice("Preset", s.preset, 0, 2);
    reader.Choice("Style", s.model, 0, 2);
    reader.Real("Intensity", s.intensity);
    reader.Real("LocalStructure", s.structure);
    reader.Real("LocalTone", s.tone);
    reader.Real("SkinStructure", s.character);
    reader.Flag("AutoMask", s.characterMask);
    reader.Choice("Passes", s.passes, 1, 3);
    // Transfer strength: how far the frame moves toward the network's picture; Colour strength: 0 keeps the game's hue.
    reader.Real("TransferStrength", s.blend);
    reader.Real("ColourStrength", s.color);
    // Halo suppression lifts dark rims beside bright surroundings; the bright one, bright rims beside dark ones.
    reader.Real("HaloSuppression", s.haloDark);
    reader.Real("HaloBrightSuppression", s.haloBright);
    reader.Choice("HaloRadius", s.haloRadius, kMinHaloRadius, kMaxHaloRadius);
    // A fraction of the frame; 1 is native.
    reader.Real("WorkingScale", s.scale, 100.0f);
    // Its enlargement 5 is edge-aware, as ours; the others keep the baseline.
    uint32_t transfer = 0;
    if (reader.Choice("Transfer", transfer, 0, 5) && transfer == 5)
        s.upsample = static_cast<uint32_t>(UpsampleFilter::eEdgeAware);
    const std::string* enabledText = Lookup(values, kSection, "Enabled");
    bool enabled = false;
    const bool turnedOn = enabledText && ParseFlag(*enabledText, enabled) && enabled;
    if (!reader.read && !turnedOn) return;
    // Where it runs: before upscaling unless RunBeforeSR is false (its default is true); Finished picture, the final image.
    bool before = true, finished = false;
    reader.Flag("RunBeforeSR", before);
    reader.Flag("FinishedPicture", finished);
    s.stage = StageValue(finished ? Stage::ePresent : before ? Stage::eRender : Stage::eUpscaled);
    // Passes 2 and later take its Pass2* values, else pass 1's, except Tone: there "auto" is 0.
    if (s.passes >= 2)
    {
        s.laterCustom = true;
        s.laterModel = s.model;
        s.laterIntensity = s.intensity;
        s.laterStructure = s.structure;
        s.laterTone = 0.0f;
        s.laterCharacter = s.character;
        reader.Choice("Pass2Style", s.laterModel, 0, 2);
        reader.Real("Pass2Intensity", s.laterIntensity);
        reader.Real("Pass2LocalStructure", s.laterStructure);
        reader.Real("Pass2LocalTone", s.laterTone);
        reader.Real("Pass2SkinStructure", s.laterCharacter);
    }
    Found source;
    source.key = "optiscaler-dlssnr";
    source.name = "OptiScaler NR";
    source.settings = Sanitized(s);
    found.push_back(std::move(source));
}

// What the presets file remembers of each source: the settings last added from it, as Records' CRC-32. Lines
// "# imported <key> <8 hex digits>" after the codes; ParseStore and earlier builds read them as comments.
struct Mark
{
    std::string key;
    uint32_t fingerprint = 0;
};

inline constexpr std::string_view kMarkPrefix = "# imported ";
inline constexpr size_t kMaxMarks = 32, kMaxMarkKey = 48;

inline uint32_t Fingerprint(const Settings& settings)
{
    const std::string records = presets::Records(settings);
    return presets::Crc32(reinterpret_cast<const uint8_t*>(records.data()), records.size());
}

inline bool MarkKeyValid(std::string_view key) noexcept
{
    if (key.empty() || key.size() > kMaxMarkKey) return false;
    for (const char character : key)
        if (!((character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '-'))
            return false;
    return true;
}

inline std::vector<Mark> ParseMarks(std::string_view content)
{
    std::vector<Mark> marks;
    while (!content.empty() && marks.size() < kMaxMarks)
    {
        const size_t newline = content.find('\n');
        const std::string_view line = Trimmed(content.substr(0, newline));
        content = newline == std::string_view::npos ? std::string_view{} : content.substr(newline + 1);
        if (line.substr(0, kMarkPrefix.size()) != kMarkPrefix) continue;
        const std::string_view rest = line.substr(kMarkPrefix.size());
        const size_t space = rest.find(' ');
        if (space == std::string_view::npos) continue;
        const std::string_view key = rest.substr(0, space), hex = rest.substr(space + 1);
        uint32_t fingerprint = 0;
        const auto result = std::from_chars(hex.data(), hex.data() + hex.size(), fingerprint, 16);
        if (!MarkKeyValid(key) || hex.size() != 8 || result.ec != std::errc{} || result.ptr != hex.data() + hex.size())
            continue;
        bool repeated = false;
        for (const Mark& mark : marks) repeated |= mark.key == key;
        if (!repeated) marks.push_back({std::string(key), fingerprint});
    }
    return marks;
}

inline std::string WriteMarks(const std::vector<Mark>& marks)
{
    std::string content;
    for (const Mark& mark : marks)
    {
        if (!MarkKeyValid(mark.key)) continue;
        char hex[16]{};
        std::snprintf(hex, sizeof(hex), "%08X", static_cast<unsigned>(mark.fingerprint));
        content += std::string(kMarkPrefix) + mark.key + " " + hex + "\r\n";
    }
    return content;
}

inline bool Marked(const std::vector<Mark>& marks, std::string_view key, uint32_t fingerprint) noexcept
{
    for (const Mark& mark : marks)
        if (mark.key == key) return mark.fingerprint == fingerprint;
    return false;
}

// True when the marks changed.
inline bool SetMark(std::vector<Mark>& marks, std::string_view key, uint32_t fingerprint)
{
    for (Mark& mark : marks)
        if (mark.key == key)
        {
            if (mark.fingerprint == fingerprint) return false;
            mark.fingerprint = fingerprint;
            return true;
        }
    if (marks.size() >= kMaxMarks || !MarkKeyValid(key)) return false;
    marks.push_back({std::string(key), fingerprint});
    return true;
}

struct Result
{
    // The presets added, in order.
    std::vector<std::string> added;
    // A source not added: the presets list is full.
    bool full = false;
    // A source whose settings a saved preset already has.
    bool saved = false;
    // The presets or the marks changed: the caller writes the file.
    bool changed = false;
};

// `found` into the saved presets, each under its name (numbered when the name is taken), and into the marks. On its
// own (manual false) a source whose settings were added before is skipped, so a preset the player deleted or saved
// over does not come back, while new settings in the other mod are added. From mods (manual) adds every source no
// saved preset matches. A source a saved preset matches is not added again.
inline Result Add(std::vector<presets::Entry>& entries, std::vector<Mark>& marks, const std::vector<Found>& found,
    bool manual)
{
    Result result;
    for (const Found& source : found)
    {
        const uint32_t fingerprint = Fingerprint(source.settings);
        if (!manual && Marked(marks, source.key, fingerprint)) continue;
        if (presets::FindSettings(entries, source.settings) != presets::kNone)
        {
            result.saved = true;
            result.changed |= SetMark(marks, source.key, fingerprint);
            continue;
        }
        if (presets::ReadableCount(entries) >= presets::kMaxPresets)
        {
            result.full = true;
            continue;
        }
        const std::string name = presets::UniqueName(entries, source.name);
        presets::Entry entry;
        entry.readable = presets::Decode(presets::Encode(source.settings, name), entry.preset) == presets::Error::eNone;
        if (!entry.readable) continue;
        entries.push_back(std::move(entry));
        result.added.push_back(name);
        SetMark(marks, source.key, fingerprint);
        result.changed = true;
    }
    return result;
}
}
