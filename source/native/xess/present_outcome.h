#pragma once
#include <Windows.h>
#include <dxgi.h>
#include <cstdint>

namespace xemfg_standalone
{
// A successful DXGI status can still mean that no frame was displayed. Only
// failed, non-retryable calls justify asking the retained device for a reason.
enum class PresentOutcome { eAccepted, eOccluded, eRetry, eFailed, eRemoved };
constexpr PresentOutcome ClassifyPresent(HRESULT result, HRESULT removal = S_OK) noexcept
{
    if (result == DXGI_STATUS_OCCLUDED) return PresentOutcome::eOccluded;
    if (result == DXGI_ERROR_WAS_STILL_DRAWING) return PresentOutcome::eRetry;
    if (SUCCEEDED(result)) return PresentOutcome::eAccepted;
    if (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET
        || result == DXGI_ERROR_DEVICE_HUNG || result == DXGI_ERROR_DRIVER_INTERNAL_ERROR || FAILED(removal))
        return PresentOutcome::eRemoved;
    return PresentOutcome::eFailed;
}
constexpr const char* PresentReason(PresentOutcome outcome) noexcept
{
    switch (outcome) {
    case PresentOutcome::eOccluded: return "occluded";
    case PresentOutcome::eRetry: return "present_retry";
    case PresentOutcome::eRemoved: return "device_removed";
    case PresentOutcome::eFailed: return "present_failed";
    default: return "";
    }
}

struct PresentTicket
{
    uint64_t chain = 0, sequence = 0;
    uint32_t frame = 0, move = 0;
    bool generating = false;
    bool Current(uint64_t generation, uint64_t serial, uint32_t id) const noexcept
    {
        return chain && chain == generation && sequence == serial && frame && frame == id;
    }
};

// Protected by the host mutex. Keep the first failed HRESULT through later
// successes, and log a terminal loss even when another error preceded it.
struct PresentFailures
{
    HRESULT first = S_OK, removed = S_OK;
    uint32_t frame = 0;
    HRESULT firstRemovalReason = S_OK;
    bool Begin(const PresentTicket& ticket, HRESULT result) noexcept
    {
        const auto outcome = ClassifyPresent(result);
        if (FAILED(first) || (outcome != PresentOutcome::eFailed && outcome != PresentOutcome::eRemoved)) return false;
        first = result;
        frame = ticket.frame;
        return true;
    }
    bool Confirm(HRESULT result, HRESULT reason, bool initial) noexcept
    {
        if (initial) firstRemovalReason = reason;
        if (FAILED(removed) || ClassifyPresent(result, reason) != PresentOutcome::eRemoved) return false;
        removed = result;
        return true;
    }
};
}
