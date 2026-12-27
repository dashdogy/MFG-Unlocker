// xefgcopy.1: a second image that creates compute pipelines, for proxy_tests.cpp --test two-images. It calls the device from a
// thread of its own: no frame of the test (the first image) is on that stack, as on XeFG's own worker threads.
#include <windows.h>
#include <d3d12.h>

namespace
{
struct Request { ID3D12Device* device; const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc; ID3D12PipelineState** out; HRESULT result; };
DWORD WINAPI Make(void* parameter)
{
    auto& request = *static_cast<Request*>(parameter);
    request.result = request.device->CreateComputePipelineState(request.desc, IID_PPV_ARGS(request.out));
    return 0;
}
}

extern "C" __declspec(dllexport) HRESULT MakePipelineOnOwnThread(ID3D12Device* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
    ID3D12PipelineState** out)
{
    Request request{device, desc, out, E_FAIL};
    const HANDLE thread = CreateThread(nullptr, 0, &Make, &request, 0, nullptr);
    if (!thread) return HRESULT_FROM_WIN32(GetLastError());
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return request.result;
}
