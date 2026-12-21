#pragma once
#include "ampere_provider_arch.h"
#include "ampere_diagnostics.h"
#include "ampere_presentation.h"
#include "dlssg_provider_selection.h"
#include <cstdio>
#include <string>

// RTX 30 status fields. Each fragment starts with a comma and adds top-level
// keys only: the menu and control readers accept one flat object
// (ui_status_json::CompleteObject) and drop the whole snapshot otherwise.
namespace ampere_status_fields
{
inline std::string Startup(const ampere_diagnostics::Snapshot& diagnostic)
{
    const auto& first = diagnostic.firstCreateRefusal;
    std::string fields = ",\"ampereStartupState\":\"";
    fields += StartupName(diagnostic.startup);
    fields += "\"";
    if (first.reason == ampere_diagnostics::CreateBlock::eNone) return fields;
    char fragment[320]{};
    std::snprintf(fragment, sizeof(fragment), ",\"ampereFirstCreate120Api\":\"%s\","
        "\"ampereFirstCreate120Reason\":\"%s\",\"ampereFirstCreate120Startup\":\"%s\","
        "\"ampereFirstCreate120Mask\":%u", first.ApiName(), BlockName(first.reason),
        StartupName(first.startup.state), first.startup.mask);
    return fields + fragment;
}

// A state query can fall between two submissions. Its frame is recorded
// only for a stable completed batch, and is not a scanout identifier.
inline std::string Delivery(const ampere_flip_metering::Delivery& d)
{
    std::string result = ",\"amperePresentGeneration\":" + std::to_string(d.generation);
    if (!d.generation) return result;
    result += ",\"amperePresentChain\":" + std::to_string(d.chain)
        + ",\"amperePresentFeature\":" + std::to_string(d.lifetime)
        + ",\"amperePresentWrapperGeneration\":" + std::to_string(d.wrapperGeneration)
        + ",\"amperePresentLuid\":" + std::to_string(d.luid)
        + ",\"amperePresentFrame\":" + std::to_string(d.frame)
        + ",\"amperePresentIndex\":" + std::to_string(d.index)
        + ",\"amperePresentCount\":" + std::to_string(d.count)
        + ",\"amperePresentSubmissions\":" + std::to_string(d.submitted)
        + ",\"amperePresentBatches\":" + std::to_string(d.completed)
        + ",\"amperePresentForwarded\":" + std::to_string(d.forwarded)
        + ",\"amperePresentSucceeded\":" + std::to_string(d.succeeded)
        + ",\"amperePresentOccluded\":" + std::to_string(d.occluded)
        + ",\"amperePresentFailures\":" + std::to_string(d.failed)
        + ",\"amperePresentOther\":" + std::to_string(d.other)
        + ",\"amperePresentLastResult\":" + std::to_string(d.lastResult)
        + ",\"amperePresentMismatches\":" + std::to_string(d.mismatches)
        + ",\"amperePresentRefusedRepeats\":" + std::to_string(d.refusedRepeats)
        + ",\"ampereHostStateCalls\":" + std::to_string(d.stateCalls)
        + ",\"ampereHostStateResult\":" + std::to_string(d.stateResult)
        + ",\"ampereHostStateFrames\":" + std::to_string(d.stateFrames)
        + ",\"ampereHostStateStableBatch\":" + (d.stateMatched ? "true" : "false")
        + ",\"ampereHostStateFrame\":" + std::to_string(d.stateFrame)
        + ",\"ampereHostStateAtSuccess\":" + std::to_string(d.stateAtSuccess)
        + ",\"ampereHostStateUnmatched\":" + std::to_string(d.unmatched)
        + ",\"ampereFrameStatsValid\":" + (d.statsValid ? "true" : "false")
        + ",\"ampereFrameStatsPresentCount\":" + std::to_string(d.statsValid ? d.statsPresentCount : 0)
        + ",\"ampereFrameStatsDisjoint\":" + std::to_string(d.disjoint);
    return result;
}

inline std::string Declaration(const ampere_provider_arch::Snapshot& declaration)
{
    char fragment[448]{};
    std::snprintf(fragment, sizeof(fragment), ",\"ampereDeclarationGpuArchitecture\":%u,"
        "\"ampereDeclarationGpuImplementation\":%u,\"ampereDeclarationDeclared\":%llu,"
        "\"ampereDeclarationAlreadyDeclared\":%llu,\"ampereDeclarationShapeMismatches\":%llu,"
        "\"ampereDeclarationPublicationFailures\":%llu,\"ampereDeclarationLast\":\"%s\"",
        declaration.gpuArchitecture, declaration.gpuImplementation,
        static_cast<unsigned long long>(declaration.declared),
        static_cast<unsigned long long>(declaration.alreadyDeclared),
        static_cast<unsigned long long>(declaration.shapeMismatches),
        static_cast<unsigned long long>(declaration.publicationFailures),
        ampere_provider_arch::OutcomeName(declaration.last));
    return fragment;
}

// `escapedPath` is the selected provider path already escaped for a JSON string.
inline std::string ProviderSelection(const dlssg_provider_selection::Snapshot& selection,
    const std::string& escapedPath)
{
    char fragment[640]{};
    std::snprintf(fragment, sizeof(fragment), ",\"ampereProviderVersion\":\"%u.%u.%u\","
        "\"ampereProviderAttempts\":%llu,\"ampereProviderVerifiedLoads\":%llu,\"ampereProviderFailures\":%llu,"
        "\"ampereProviderScanLimited\":%s,\"ampereProviderNvidiaSigned\":%s,\"ampereProviderNativePinned\":%s,"
        "\"ampereProviderExamined\":%u,\"ampereProviderSignatureRejections\":%u,\"ampereProviderPath\":\"",
        selection.selected.version.major, selection.selected.version.minor, selection.selected.version.build,
        static_cast<unsigned long long>(selection.attempts), static_cast<unsigned long long>(selection.loaded),
        static_cast<unsigned long long>(selection.failures), selection.scanLimited ? "true" : "false",
        selection.selected.nvidiaSigned ? "true" : "false", selection.nativeProviderPinned ? "true" : "false",
        selection.examined, selection.signatureRejections);
    return std::string(fragment) + escapedPath + "\"";
}
}
