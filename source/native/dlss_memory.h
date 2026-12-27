#pragma once
// router.1, router.2: the graphics memory of a game's Ray Reconstruction network and of those that the mod makes in its place. Every large piece lies in a
// place of the mod's own, so that a network can give what it knows of the frames before to the one that takes over at another render size
// (HandOver): that one then goes on as if the size had never changed, where Ray Reconstruction itself starts anew. Measured on 24 Dec 2026 (RrPicture,
// preset F): thin objects within 2 % of a size that never changes, against 39 to 44 % and three times as much in the first frame.
// NGX asks a callback for each piece; ours is in a parameter object only for the length of a call for such a network, and whatever has no place goes
// on to the callback that was there, Streamline's for one.
// first.1: Ray Reconstruction reads the callback in its Create alone, keeps the first one it ever gets and asks no other from then on (310.9.16,
// The Witcher 3, 25 Dec 2026: Streamline's was first, and nothing was ever handed over). So the mod's is there at the game's own first Create. D3D12.
#include "dlss_memory_policy.h"

#include <Windows.h>
#include <d3d12.h>
#include <nvsdk_ngx.h>

#include <cstdint>

namespace dlss_memory
{
using LogCallback = void (*)(const wchar_t*);
void SetLogCallback(LogCallback callback) noexcept;

// Around one call of NVIDIA's runtime, on the thread that makes it.
class Scope
{
public:
    // A Create of the game's network or of one of the mod's; without a command list nothing happens. Made() when it has a handle.
    Scope(const NVSDK_NGX_Parameter* parameters, ID3D12GraphicsCommandList* command, bool rayReconstruction, uint32_t outputWidth) noexcept;
    // An evaluation of a network; nothing happens for one that was not made in a Scope. Done() with its outcome.
    Scope(const NVSDK_NGX_Parameter* parameters, uintptr_t network) noexcept;
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    void Made(uintptr_t network) noexcept;
    void Done(bool good) noexcept;

private:
    void Enter(const NVSDK_NGX_Parameter* parameters) noexcept;

    const NVSDK_NGX_Parameter* parameters_ = nullptr;   // null: not entered
    void* allocate_ = nullptr;
    void* release_ = nullptr;
    size_t network_ = 0;          // 1 and up: its entry
    bool creates_ = false;
};

// A network that is to take over needs this many evaluations at its new size first: with fewer it still throws away what it has.
constexpr uint32_t kWarmUps = 2;
using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
// One of them, of blank pictures that take no memory; the n-th from 0. The command list is the caller's own, as is `parameters`.
bool WarmUp(ID3D12GraphicsCommandList* command, EvaluateFn evaluate, uintptr_t network, NVSDK_NGX_Parameter* parameters, uint32_t width, uint32_t height,
    uint32_t outputWidth, uint32_t outputHeight, uint32_t n) noexcept;
// stock.1: whether the render size will change by itself, as in the dynamic mode. Without it a network is made as it is without the mod: its memory is
// the game's or Streamline's, no network hands anything on, and none is kept for later. For those made from now on; what there is stays as it is.
void Want(bool on) noexcept;
// All of its pieces lie where the mod knows them.
bool Known(uintptr_t network) noexcept;
// It got some of its pieces from a network that was released before: NVIDIA's runtime keeps those and does not say so. Another one that is made while
// this one is there has to ask for its own.
bool GotOthers(uintptr_t network) noexcept;
// False: nobody wants it (Want), NVIDIA's runtime asks somebody else for its memory, or GiveUp. No network can hand anything on: each new size gets one, and none is kept. It is
// true again once all pieces of a network are known.
bool HandsOver() noexcept;
void GiveUp() noexcept;
// Records on `command` that `to` gets everything `from` knows of the frames before, right before the evaluation of `to` that is shown, which must not
// start over. False: nothing was recorded, and `to` has to start over.
bool HandOver(ID3D12GraphicsCommandList* command, uintptr_t from, uintptr_t to) noexcept;
// Nothing evaluates it from now on, until Wake.
void Rests(uintptr_t network) noexcept;
// Before a network that rested is evaluated again. False: its memory did not come back.
bool Wake(uintptr_t network) noexcept;
// The same for any network, before each evaluation: true as well for one whose memory is not known here.
bool Ready(uintptr_t network) noexcept;

// The network was released: its places go, once the pieces in them are gone.
void Released(uintptr_t network) noexcept;
// About once a second, from any thread: pieces that a network gave back while the GPU could still use them, and the memory of one that rests, which
// Windows takes off the card first until Wake. `done`: the GPU is done with everything that was given back.
void Collect(bool done = false) noexcept;

struct Snapshot
{
    uint32_t networks = 0, resting = 0, waiting = 0, handOvers = 0;
    uint64_t placed = 0, others = 0;   // pieces so far: in a place, and large ones without one
    uint64_t restingBytes = 0;         // full.1: of those that rest; Windows counts them as in use, on the card or not
};
Snapshot Read() noexcept;

#if defined(MFG_DLSS_MEMORY_TESTING)
namespace testing
{
using Clock = uint64_t (*)() noexcept;   // milliseconds
void SetClock(Clock clock) noexcept;
// What becomes of the memory of a network that rests: nothing; it goes off the card first; and is asked for at once when the network wakes; or it is
// given back, as until orbitdlss.17. `plain`: no rank for any of it, as then.
enum class Rest { eNot, eLow, ePull, eEvict };
void SetRest(Rest rest, bool plain) noexcept;
void Reset() noexcept;
// Of a network: the piece in one of its places for what it knows (0 to 5), or a small one (6 and up); a new reference.
ID3D12Resource* See(uintptr_t network, size_t index, D3D12_RESOURCE_STATES state) noexcept;
}
#endif
}
