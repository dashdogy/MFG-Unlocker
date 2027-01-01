#pragma once
// rtxhair.1: NVAPI LSS acceleration-structure builds as DOTS triangle builds.
//
// Prebuild answers for the DOTS triangles that replace the LSS geometries (with
// ALLOW_DATA_ACCESS_EX, which the rewritten shaders' position fetch needs), so the game
// sizes its BLAS and scratch for them. Build records, on the game's command list, the
// converter (dots_converter.hlsl) into a vertex buffer of ours, then the triangle build
// into the game's own BLAS and scratch. Game buffers are read only through their GPU
// addresses; nothing else of the game is touched except the compute bindings, which the
// caller restores through `restore`.
#include "nvapi_lss.h"
#include "vertex_lifetime.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace rtx_hair {
// One LSS geometry checked and reduced to the converter's constants (dots_converter.hlsl).
struct LssLayout
{
    uint32_t constants[16]{};
    D3D12_GPU_VIRTUAL_ADDRESS positions{}, radii{}, indices{}; // 4-byte aligned root SRV addresses (0: unused)
    uint32_t primitives{};
    bool valid{};          // false: every primitive becomes an inactive (NaN) triangle set
    const char* reason{};  // why it is not valid
};
LssLayout ReadLssLayout(const nvapi::LssDesc& desc);

struct BuilderStats
{
    uint64_t prebuilds{}, builds{}, updates{}, geometries{}, primitives{}, invalidGeometries{}, failures{};
    uint64_t inactiveBuilds{}, skippedUpdates{}, evictions{}, rebuilds{};
    uint64_t poolBuffers{}, poolBytes{}, retiredBuffers{}, retiredBytes{}, peakBytes{}, releases{}, growths{};
    uint64_t models{}, neededBytes{}, largestBytes{}, sharedBytes{}, merged{}; // hairshare.1: what a buffer for each model would take, and the shared one
    bool shareRefused{};                                                       // a second queue, or one that is not known
};

class DotsBuilder
{
public:
    // `converter`: dots_converter.hlsl compiled for cs_6_0 or later (signed DXIL).
    bool Initialize(ID3D12Device5* device, nvapi::PrebuildFn prebuild, nvapi::BuildFn build, std::span<const std::byte> converter,
        std::string& error);
    static bool HasLss(const nvapi::BuildInputsEx& inputs);
    nvapi::Status Prebuild(const nvapi::BuildInputsEx& inputs, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO& info);
    // `restore` re-binds the caller's compute root signature, root arguments and pipeline
    // on `list`; it runs once after the converter dispatches, before the triangle build.
    // `recordedHair` receives whether the build successfully recorded a nonempty hair conversion.
    nvapi::Status Build(ID3D12GraphicsCommandList4* list, const nvapi::BuildParams& params,
        const std::function<void(ID3D12GraphicsCommandList4*)>& restore, bool* recordedHair = nullptr,
        const VertexUse& recording = {});
    // Without the converter, for a list whose compute bindings cannot be restored: a new
    // BLAS is built from inactive (NaN) triangles, valid and never hit; an update leaves
    // the BLAS as it is. Updates of a BLAS built this way are skipped until its next full
    // build (their vertex count would not match). No compute state is touched.
    nvapi::Status BuildInactive(ID3D12GraphicsCommandList4* list, const nvapi::BuildParams& params);
    // Refits keep the first build's tree; strands that travel far (wind, riding) swell its
    // boxes and slow every ray through the hair. An update of a BLAS refitted `refits`
    // times, of at most `maxPrimitives` LSS primitives, that uses the scratch of its last
    // full build (so the game sized it for one) becomes a full build in place, at most one
    // per `spacingMs` (witcher_dots's policy: 300, 200k segments, 250 ms).
    void SetRebuildPolicy(uint32_t refits, uint32_t maxPrimitives, uint64_t spacingMs);
    // hairshare.1: off, every hair model keeps a buffer of its own, as before. Before the first build.
    void SetSharing(bool on);
    // Called by the backend worker whether or not the game is still building hair.
    void Collect(uint64_t now);
    BuilderStats Stats() const;
    std::string LastError() const;

private:
    struct Vertices
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        VertexUses uses;
        uint64_t bytes{};
    };
    struct Pool
    {
        Vertices own;                                   // none while it uses the shared one
        uint64_t lastUse{}, need{};                     // need: the bytes of its last build
        uint64_t smallSince{};                          // a close-up's buffer is still in use at a smaller size
        int kind{-1};                                   // of the list of its last build
        bool twoKinds{};                                // `own` was used by both kinds: it cannot become the shared one
        uint32_t refits{};                              // updates since its last full build
        D3D12_GPU_VIRTUAL_ADDRESS fullScratch{};        // the scratch its last full build used
    };
    // hairshare.1: the converted vertices are read by the one build that follows, so the hair models of a queue take turns with one buffer. The Witcher 3
    // had 463 MB for six of them, and its own pictures went off the card (26 Dec 2026).
    struct Shared
    {
        Vertices place;
        OneQueue queue;
        uint64_t lastUse{}, smallSince{};
    };
    enum class Why { eGrowth, eIdle, eMerged };
    void Retire(Vertices& vertices, Why why);
    bool Allocate(Vertices& vertices, uint64_t bytes, uint64_t granularity);
    uint64_t Largest(int kind) const;
    // The inputs with every LSS geometry replaced by DOTS triangles at `vertices` (+ its
    // offset); `layouts` receives the LSS geometries in order.
    bool Translate(const nvapi::BuildInputsEx& inputs, D3D12_GPU_VIRTUAL_ADDRESS vertices, std::vector<nvapi::GeometryDescEx>& geometries,
        nvapi::BuildInputsEx& translated, std::vector<LssLayout>* layouts, uint64_t& vertexBytes);
    void Error(std::string text);

    Microsoft::WRL::ComPtr<ID3D12Device5> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12Resource> inactive_; // upload heap of NaN vertices (BuildInactive)
    nvapi::PrebuildFn prebuild_{};
    nvapi::BuildFn build_{};
    mutable std::mutex lock_;
    std::map<D3D12_GPU_VIRTUAL_ADDRESS, Pool> pools_; // converted vertices per destination BLAS
    VertexMemory memory_{};
    std::vector<Vertices> retired_;                   // outgrown or idle buffers, released once no build can still read them
    Shared shared_[2];                                // for direct and for compute lists: those go to different queues
    bool sharing_{true};
    std::set<D3D12_GPU_VIRTUAL_ADDRESS> inactiveBlas_; // destinations whose last full build was BuildInactive
    std::string lastError_;
    std::atomic<uint64_t> prebuilds_{}, builds_{}, updates_{}, geometries_{}, primitives_{}, invalid_{}, failures_{};
    std::atomic<uint64_t> inactiveBuilds_{}, skippedUpdates_{}, rebuilds_{};
    uint32_t rebuildRefits_{300}, rebuildMaxPrimitives_{200000};
    uint64_t rebuildSpacingMs_{250}, lastRebuild_{};
};
}
