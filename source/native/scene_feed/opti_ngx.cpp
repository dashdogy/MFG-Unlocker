#include "scene_feed/opti_ngx.h"
#include "scene_feed/live_opti.h"
#include "optiscaler_host.h"
#include "optiscaler_plugin.h"
#include "overlay_slots.h"
#include "single_module.h"
#include <nvsdk_ngx.h>
#include "scene_feed_dxbc/seed.h"
#include <wrl/client.h>
#include <new>

namespace scene_feed::opti_ngx
{
using Microsoft::WRL::ComPtr;

namespace
{
struct Api
{
    // OptiScaler's exported Init_Ext takes version before common info. The
    // regular NGX SDK declares Init instead, with those arguments reversed.
    using Init = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
                                               NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
    Init init = nullptr;
    decltype(&NVSDK_NGX_D3D12_GetCapabilityParameters) parameters = nullptr;
    decltype(&NVSDK_NGX_D3D12_DestroyParameters) destroy = nullptr;
    decltype(&NVSDK_NGX_D3D12_CreateFeature) create = nullptr;
    decltype(&NVSDK_NGX_D3D12_EvaluateFeature) evaluate = nullptr;
    decltype(&NVSDK_NGX_D3D12_ReleaseFeature) release = nullptr;
};

template<typename T> bool Bind(HMODULE image, const char* name, T& out) noexcept
{
    const auto entry = GetProcAddress(image, name);
    if (!single_overlay::slots::ImageEntry(image, reinterpret_cast<void*>(entry))) return false;
    out = reinterpret_cast<T>(entry);
    return true;
}

bool Resolve(Api& api) noexcept
{
    HMODULE host = optiscaler_host::Module();
    if (!host || optiscaler_host::CurrentRoute() != optiscaler_host::Route::Plugin
        || !optiscaler_host::IsOptiScalerImage(host)) return false;
    HMODULE retained = nullptr;
    return Bind(host, "NVSDK_NGX_D3D12_Init_Ext", api.init)
        && Bind(host, "NVSDK_NGX_D3D12_GetCapabilityParameters", api.parameters)
        && Bind(host, "NVSDK_NGX_D3D12_DestroyParameters", api.destroy)
        && Bind(host, "NVSDK_NGX_D3D12_CreateFeature", api.create)
        && Bind(host, "NVSDK_NGX_D3D12_EvaluateFeature", api.evaluate)
        && Bind(host, "NVSDK_NGX_D3D12_ReleaseFeature", api.release)
        && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(api.init), &retained) && retained == host;
}

struct Scope
{
    bool previous = inside;
    Scope() noexcept { inside = true; }
    ~Scope() { inside = previous; }
};

struct Key
{
    uint32_t width, height, targetWidth, targetHeight, flags, quality;
    bool operator==(const Key&) const = default;
};

Key Signature(const OptiUpscale& u) noexcept
{
    return {u.renderWidth, u.renderHeight, u.output.width, u.output.height,
        u.flags & ~uint32_t(OptiUpscale_Reset), u.quality};
}

int Quality(uint32_t quality) noexcept
{
    switch (quality) {
    case OptiUpscaleQuality_Native: return NVSDK_NGX_PerfQuality_Value_DLAA;
    case OptiUpscaleQuality_UltraQuality: return NVSDK_NGX_PerfQuality_Value_UltraQuality;
    case OptiUpscaleQuality_Quality: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    case OptiUpscaleQuality_Balanced: return NVSDK_NGX_PerfQuality_Value_Balanced;
    case OptiUpscaleQuality_Performance: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    case OptiUpscaleQuality_UltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    default: return -1;
    }
}

void SetCreate(NVSDK_NGX_Parameter& p, const Key& key)
{
    int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (key.flags & OptiUpscale_InvertedDepth) flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (key.flags & OptiUpscale_Hdr) flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    if (key.flags & OptiUpscale_AutoExposure) flags |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    p.Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
    p.Set(NVSDK_NGX_Parameter_Width, key.width);
    p.Set(NVSDK_NGX_Parameter_Height, key.height);
    p.Set(NVSDK_NGX_Parameter_OutWidth, key.targetWidth);
    p.Set(NVSDK_NGX_Parameter_OutHeight, key.targetHeight);
    p.Set(NVSDK_NGX_Parameter_PerfQualityValue, Quality(key.quality));
    p.Set("FSR.maxRenderSize.width", key.width);
    p.Set("FSR.maxRenderSize.height", key.height);
    p.Set("FSR.maxUpscaleSize.width", key.targetWidth);
    p.Set("FSR.maxUpscaleSize.height", key.targetHeight);
    p.Set("FSR.upscaleSize.width", key.targetWidth);
    p.Set("FSR.upscaleSize.height", key.targetHeight);
}

void SetFrame(NVSDK_NGX_Parameter& p, const OptiUpscale& u, bool first)
{
    p.Set(NVSDK_NGX_Parameter_Color, static_cast<ID3D12Resource*>(u.color.resource));
    p.Set(NVSDK_NGX_Parameter_Depth, static_cast<ID3D12Resource*>(u.depth.resource));
    p.Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<ID3D12Resource*>(u.motion.resource));
    p.Set(NVSDK_NGX_Parameter_Output, static_cast<ID3D12Resource*>(u.output.resource));
    p.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, u.renderWidth);
    p.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, u.renderHeight);
    p.Set(NVSDK_NGX_Parameter_MV_Scale_X, u.motionScaleX);
    p.Set(NVSDK_NGX_Parameter_MV_Scale_Y, u.motionScaleY);
    p.Set(NVSDK_NGX_Parameter_Jitter_Offset_X, u.jitterX);
    p.Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, u.jitterY);
    p.Set(NVSDK_NGX_Parameter_Reset, first || (u.flags & OptiUpscale_Reset) ? 1 : 0);
    p.Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
    p.Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, u.preExposure);
    p.Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
    p.Set("FSR.cameraNear", u.cameraNear);
    p.Set("FSR.cameraFar", u.cameraFar);
    p.Set("FSR.cameraFovAngleVertical", u.cameraVerticalFov);
    p.Set("FSR.frameTimeDelta", u.frameTimeMs);
}

struct Seed
{
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT step = 0;

    bool Create(ID3D12Device* device) noexcept
    {
        using Serialize = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        const auto library = single_module::LoadSystemModule(L"d3d12.dll");
        const auto serialize = library ? reinterpret_cast<Serialize>(GetProcAddress(library, "D3D12SerializeRootSignature")) : nullptr;
        if (!serialize) return false;
        ComPtr<ID3DBlob> signature;
        const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0},
                                                {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,1}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {2, ranges};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = {0,0,4};
        const D3D12_ROOT_SIGNATURE_DESC desc{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr)) || !signature
            || FAILED(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root))))
            return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = root.Get();
        pso.CS = dxbc::SeedCS;
        const D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2*kSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        step = device->GetDescriptorHandleIncrementSize(views.Type);
        return step && SUCCEEDED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline)))
            && SUCCEEDED(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&heap)));
    }

    void Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, const OptiUpscale& u, UINT slot, DXGI_FORMAT format)
    {
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += 2 * slot * step;
        gpu.ptr += 2 * slot * step;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(static_cast<ID3D12Resource*>(u.color.resource), &srv, cpu);
        cpu.ptr += step;
        auto* output = static_cast<ID3D12Resource*>(u.output.resource);
        device->CreateUnorderedAccessView(output, nullptr, nullptr, cpu);
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRootDescriptorTable(0, gpu);
        const UINT sizes[] = {u.renderWidth, u.renderHeight, u.output.width, u.output.height};
        list->SetComputeRoot32BitConstants(1, 4, sizes, 0);
        list->SetPipelineState(pipeline.Get());
        list->Dispatch((u.output.width+7)/8, (u.output.height+7)/8, 1);
        D3D12_RESOURCE_BARRIER order{};
        order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        order.UAV.pResource = output;
        list->ResourceBarrier(1, &order);
    }
};
} // namespace

struct Session
{
    Api api;
    ComPtr<ID3D12Device> device;
    Seed seed;
    Key key{};
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* handle = nullptr;
    bool initialized = false;
    bool failed = false;
    bool releaseFailed = false;
    bool first = true;
};

bool Available() noexcept
{
    Api api;
    return !gameUpscaling.load(std::memory_order_acquire) && Resolve(api);
}

Session* Open(ID3D12Device* device) noexcept
{
    if (!device || gameUpscaling.load(std::memory_order_acquire)) return nullptr;
    auto* s = new(std::nothrow) Session();
    if (!s) return nullptr;
    if (!Resolve(s->api) || !s->seed.Create(device)) { delete s; return nullptr; }
    s->device = device;
    return s;
}

bool Changing(const Session& s, const OptiUpscale& u) noexcept
{
    return s.handle && s.key != Signature(u);
}

bool Release(Session& s) noexcept
{
    // A failed release may have consumed the handle. Never try that pointer
    // again during a subsequent resize, settings change or detach.
    if (s.releaseFailed) return false;
    Scope scope;
    s.releaseFailed = true;
    try {
        if (s.handle) {
            if (s.api.release(s.handle) != NVSDK_NGX_Result_Success) {
                s.failed = true;
                return false;
            }
            s.handle = nullptr;
        }
        if (s.params) {
            auto* params = s.params;
            s.params = nullptr;
            if (s.api.destroy(params) != NVSDK_NGX_Result_Success) {
                s.failed = true;
                return false;
            }
        }
        s.releaseFailed = false;
        return true;
    } catch (...) { s.failed = true; return false; }
}

void Close(Session*& s) noexcept
{
    if (!s) return;
    // OptiScaler owns global initialization. A client only destroys what it created.
    if (Release(*s)) delete s;
    else {
        gameUpscaling.store(true, std::memory_order_release);
        single_module::Log(L"SCENEFEED_LIVE OptiScaler NGX release failed, retaining resources until exit");
    }
    s = nullptr;
}

static bool Owned(ID3D12DeviceChild* object, ID3D12Device* device) noexcept
{
    ComPtr<ID3D12Device> owner;
    return object && SUCCEEDED(object->GetDevice(IID_PPV_ARGS(&owner))) && live_opti::SameObject(owner.Get(), device);
}

static bool Fits(const OptiFgTexture& texture, ID3D12Device* device, bool output) noexcept
{
    auto* resource = static_cast<ID3D12Resource*>(texture.resource);
    if (!Owned(resource, device)) return false;
    const auto desc = resource->GetDesc();
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1
        && desc.SampleDesc.Count == 1 && desc.Width >= texture.width && desc.Height >= texture.height
        && (output ? desc.Width == texture.width && desc.Height == texture.height
            && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0
            : (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0);
}

const char* Evaluate(Session& s, const OptiUpscale& u, uint32_t slot, uint32_t colorFormat) noexcept
{
    auto* device = s.device.Get();
    auto* list = static_cast<ID3D12GraphicsCommandList*>(u.commandList);
    auto* color = static_cast<ID3D12Resource*>(u.color.resource);
    const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (s.failed || inside || gameUpscaling.load(std::memory_order_acquire)) return "host_busy";
    if (slot >= kSlots || !Owned(list, device) || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT
        || u.color.width != u.renderWidth || u.color.height != u.renderHeight
        || u.depth.width != u.renderWidth || u.depth.height != u.renderHeight
        || u.motion.width != u.renderWidth || u.motion.height != u.renderHeight
        || u.renderWidth > u.output.width || u.renderHeight > u.output.height
        || u.depth.resource == u.output.resource || u.motion.resource == u.output.resource
        || !Fits(u.color, device, false) || !Fits(u.depth, device, false) || !Fits(u.motion, device, false)
        || !Fits(u.output, device, true) || u.color.resource == u.output.resource || u.depth.state != read
        || u.motion.state != read || u.output.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS
        || !u.renderWidth || !u.renderHeight || Quality(u.quality) < 0 || Changing(s, u)) return "input_contract";
    const auto stored = color->GetDesc().Format;
    const auto format = DXGI_FORMAT(colorFormat);
    if (format == DXGI_FORMAT_UNKNOWN || (stored != format
        && (live_policy::CopyGroup(stored) != stored || !live_policy::CopiesTo(format, stored)))) return "color_format";
    Scope scope;
    try {
        if (!s.initialized) {
            wchar_t path[MAX_PATH]{};
            const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
            if (!length || length >= MAX_PATH) return "exe_path";
            auto* end = wcsrchr(path, L'\\');
            if (!end) return "exe_path";
            end[1] = 0;
            if (s.api.init(0x24480451ull, path, device, NVSDK_NGX_Version_API, nullptr) != NVSDK_NGX_Result_Success)
                return "init";
            s.initialized = true;
        }
        if (!s.params) {
            NVSDK_NGX_Parameter* params = nullptr;
            if (s.api.parameters(&params) != NVSDK_NGX_Result_Success || !params) return "parameters";
            s.params = params;
        }
        if (!s.handle) {
            const Key key = Signature(u);
            SetCreate(*s.params, key);
            NVSDK_NGX_Handle* handle = nullptr;
            if (s.api.create(list, NVSDK_NGX_Feature_SuperSampling, s.params, &handle) != NVSDK_NGX_Result_Success
                || !handle) return "create";
            s.key = key;
            s.handle = handle;
            s.first = true;
        }
        SetFrame(*s.params, u, s.first);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {color, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATES(u.color.state), read};
        const bool transition = barrier.Transition.StateBefore != read;
        if (transition) list->ResourceBarrier(1, &barrier);
        s.seed.Record(device, list, u, slot, format);
        NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
        try { result = s.api.evaluate(list, s.handle, s.params, nullptr); }
        catch (...) { s.failed = true; }
        if (transition) {
            barrier.Transition.StateBefore = read;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATES(u.color.state);
            list->ResourceBarrier(1, &barrier);
        }
        s.first = result != NVSDK_NGX_Result_Success;
        return s.first ? "evaluate" : nullptr;
    } catch (...) { s.failed = true; return "host_exception"; }
}
}
