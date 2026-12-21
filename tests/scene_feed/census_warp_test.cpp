// SceneFeed Step 0: the D3D11 census on a real (WARP) device, so the context hooks actually run. hudfind.1 passed its tests
// with its detours never exercised and then saw nothing in a game; this test exists so that can't repeat.
// A geometry pass on a deferred context (colour, an R16G16_FLOAT velocity target, depth), a constant buffer holding a
// view-projection, then a full-screen pass on the immediate context that samples all three.
#include "scene_feed/census_d3d11.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace census = scene_feed::census;

namespace
{
constexpr UINT kWidth = 640, kHeight = 360;
constexpr int kFrames = 40, kDrawsPerFrame = 60;

const char kShaders[] = R"(
cbuffer Frame : register(b0) { float4 shift; row_major float4x4 viewProjection; };
struct VOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };
VOut SceneVS(uint id : SV_VertexID)
{
    VOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.uv = p;
    o.position = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.25 + 0.5 * shift.y, 1.0);
    return o;
}
struct POut { float4 color : SV_Target0; float2 velocity : SV_Target1; };
POut ScenePS(VOut i)
{
    POut o;
    float2 q = frac((i.uv + shift.xx) * 16.0);
    float v = ((q.x < 0.5) != (q.y < 0.5)) ? 0.9 : 0.1;
    o.color = float4(v, v, v, 1.0);
    o.velocity = float2(shift.x * 16.0, 0.0);
    return o;
}
Texture2D<float4> colorTexture : register(t0);
Texture2D<float2> velocityTexture : register(t1);
Texture2D<float> depthTexture : register(t2);
float4 PostPS(float4 position : SV_Position) : SV_Target
{
    int3 c = int3(position.xy, 0);
    return colorTexture.Load(c) + float4(velocityTexture.Load(c), depthTexture.Load(c), 0.0) * 0.001;
}
)";

struct Frame { float shift[4]; float viewProjection[16]; };

int Fail(const char* what)
{
    std::printf("FAILED: %s\n", what);
    return 1;
}

ComPtr<ID3DBlob> Compile(const char* entry, const char* target)
{
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors)))
    {
        std::printf("shader %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return nullptr;
    }
    return code;
}

// A row-vector view-projection: the fourth column's XYZ is the camera's unit forward axis.
void ViewProjection(float angle, float (&out)[16])
{
    const float c = std::cos(angle), s = std::sin(angle);
    const float view[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 3, -2, 9, 1};
    const float projection[16] = {1.2f, 0, 0, 0, 0, 2.1f, 0, 0, 0, 0, 1.001f, 1, 0, 0, -0.1f, 0};
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += view[row * 4 + k] * projection[k * 4 + column];
            out[row * 4 + column] = sum;
        }
}

size_t Count(const std::string& text, const char* what)
{
    size_t count = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++count;
    return count;
}

int CheckOutput(const std::filesystem::path& folder)
{
    std::ifstream stream(folder / "census.jsonl", std::ios::binary);
    if (!stream) return Fail("no census.jsonl");
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    std::printf("census.jsonl: %zu bytes, %zu timelines, %zu bursts\n", text.size(), Count(text, "\"type\":\"timeline\""), Count(text, "\"type\":\"burst\""));
    if (Count(text, "\"type\":\"session\"") != 1) return Fail("session line");
    if (!Count(text, "\"api\":\"d3d11\"")) return Fail("api");
    if (!Count(text, "\"type\":\"timeline\"")) return Fail("no timeline: the draw hooks never ran");
    if (Count(text, "\"type\":\"burst\"") < 3) return Fail("fewer than one burst");
    if (!Count(text, "\"deferred\":true")) return Fail("deferred list not merged into the timeline");
    if (!Count(text, "\"fullscreen\":true")) return Fail("the post pass is not fullscreen");
    if (!Count(text, "\"class\":\"viewproj\"")) return Fail("the view-projection was not found (Map/Unmap hooks)");
    if (!Count(text, "\"kind\":\"luma\"")) return Fail("no luma dump");
    if (!Count(text, "\"kind\":\"depth\"")) return Fail("no depth dump");
    if (!Count(text, "\"kind\":\"rg\"")) return Fail("no velocity dump");
    if (!Count(text, "\"when\":\"first_read\"")) return Fail("no first_read capture");
    if (!Count(text, "\"when\":\"present\"")) return Fail("no present capture");
    if (Count(text, "\"skipped\"")) return Fail("a capture was skipped");
    bool depthAtCopy = false;
    const std::string depthKey = "\"kind\":\"depth\"";
    for (size_t at = text.find(depthKey); at != std::string::npos && !depthAtCopy; at = text.find(depthKey, at + 1))
        depthAtCopy = text.substr(at, text.find('}', at) - at).find("\"when\":\"first_read\"") != std::string::npos;
    if (!depthAtCopy) return Fail("the depth target was not captured at the game's copy");

    size_t files = 0;
    const std::string key = "\"file\":\"";
    for (size_t at = text.find(key); at != std::string::npos; at = text.find(key, at + 1))
    {
        const size_t start = at + key.size(), end = text.find('"', start);
        const std::string name = text.substr(start, end - start);
        std::ifstream dump(folder / name, std::ios::binary);
        if (!dump) return Fail("a listed dump is missing");
        const std::vector<char> bytes((std::istreambuf_iterator<char>(dump)), std::istreambuf_iterator<char>());
        if (bytes.size() < 64 || std::memcmp(bytes.data(), "SFDUMP1\0", 8)) return Fail("bad dump header");
        uint32_t kind = 0, width = 0, height = 0;
        std::memcpy(&kind, bytes.data() + 8, 4);
        std::memcpy(&width, bytes.data() + 12, 4);
        std::memcpy(&height, bytes.data() + 16, 4);
        const size_t texel = kind == 0 ? 1 : kind == 1 ? 4 : 8;
        if (bytes.size() != 64 + size_t(width) * height * texel) return Fail("dump size");
        if (width != kWidth || height != kHeight) return Fail("dump dimensions");   // 640 wide: no decimation
        if (kind == 0)
        {
            bool varies = false;
            for (size_t index = 65; index < bytes.size() && !varies; ++index) varies = bytes[index] != bytes[64];
            if (!varies) return Fail("luma dump is flat: the copy happened before the frame was drawn or read nothing");
        }
        if (kind == 2)
        {
            float first = 0.0f;
            bool nonzero = false;
            for (size_t index = 64; index + 8 <= bytes.size() && !nonzero; index += 8)
            {
                std::memcpy(&first, bytes.data() + index, 4);
                nonzero = first != 0.0f;
            }
            if (!nonzero) return Fail("velocity dump is all zero");
        }
        ++files;
    }
    if (files < 9) return Fail("expected at least three dumps per burst frame");
    std::printf("%zu dumps verified\n", files);
    return 0;
}

int Run()
{
    const HWND window = CreateWindowExW(0, L"STATIC", L"census test", WS_POPUP, 0, 0, int(kWidth), int(kHeight), nullptr, nullptr, nullptr, nullptr);
    if (!window) return Fail("window");

    DXGI_SWAP_CHAIN_DESC swap{};
    swap.BufferDesc.Width = kWidth;
    swap.BufferDesc.Height = kHeight;
    swap.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swap.SampleDesc.Count = 1;
    swap.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap.BufferCount = 2;
    swap.OutputWindow = window;
    swap.Windowed = TRUE;
    swap.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> immediate;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &swap, &chain, &device, nullptr, &immediate)))
        return Fail("D3D11CreateDeviceAndSwapChain on WARP");
    ComPtr<ID3D11DeviceContext> deferred;
    if (FAILED(device->CreateDeferredContext(0, &deferred))) return Fail("deferred context");

    const auto scene = Compile("SceneVS", "vs_5_0"), pixel = Compile("ScenePS", "ps_5_0"), post = Compile("PostPS", "ps_5_0");
    if (!scene || !pixel || !post) return 1;
    ComPtr<ID3D11VertexShader> sceneVs;
    ComPtr<ID3D11PixelShader> scenePs, postPs;
    if (FAILED(device->CreateVertexShader(scene->GetBufferPointer(), scene->GetBufferSize(), nullptr, &sceneVs))
        || FAILED(device->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &scenePs))
        || FAILED(device->CreatePixelShader(post->GetBufferPointer(), post->GetBufferSize(), nullptr, &postPs)))
        return Fail("shaders");

    const auto target = [&](DXGI_FORMAT format, UINT bind, ComPtr<ID3D11Texture2D>& texture) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = bind;
        return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &texture));
    };
    ComPtr<ID3D11Texture2D> color, velocity, depth, depthCopy;
    if (!target(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, color)
        || !target(DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, velocity)
        || !target(DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depth)
        || !target(DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depthCopy))
        return Fail("targets");
    ComPtr<ID3D11RenderTargetView> colorRtv, velocityRtv, backBufferRtv;
    ComPtr<ID3D11ShaderResourceView> colorSrv, velocitySrv, depthSrv;
    ComPtr<ID3D11DepthStencilView> dsv;
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    D3D11_SHADER_RESOURCE_VIEW_DESC depthSrvDesc{};
    depthSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    depthSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    depthSrvDesc.Texture2D.MipLevels = 1;
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(device->CreateRenderTargetView(color.Get(), nullptr, &colorRtv))
        || FAILED(device->CreateRenderTargetView(velocity.Get(), nullptr, &velocityRtv))
        || FAILED(device->CreateShaderResourceView(color.Get(), nullptr, &colorSrv))
        || FAILED(device->CreateShaderResourceView(velocity.Get(), nullptr, &velocitySrv))
        || FAILED(device->CreateShaderResourceView(depthCopy.Get(), &depthSrvDesc, &depthSrv))
        || FAILED(device->CreateDepthStencilView(depth.Get(), &dsvDesc, &dsv))
        || FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))
        || FAILED(device->CreateRenderTargetView(backBuffer.Get(), nullptr, &backBufferRtv)))
        return Fail("views");

    D3D11_BUFFER_DESC bufferDesc{};
    bufferDesc.ByteWidth = sizeof(Frame);
    bufferDesc.Usage = D3D11_USAGE_DYNAMIC;
    bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> constants;
    if (FAILED(device->CreateBuffer(&bufferDesc, nullptr, &constants))) return Fail("constant buffer");

    const std::filesystem::path root = std::filesystem::temp_directory_path() / (L"scenefeed-census-test-" + std::to_wstring(GetCurrentProcessId()));
    census::testing::Options options;
    options.root = root.wstring();
    census::testing::Force(options);
    census::Attach(chain.Get(), device.Get());

    D3D11_VIEWPORT viewport{};
    viewport.Width = float(kWidth);
    viewport.Height = float(kHeight);
    viewport.MaxDepth = 1.0f;
    const FLOAT black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    for (int index = 0; index < kFrames; ++index)
    {
        Frame frame{};
        frame.shift[0] = float(index) * 0.01f;
        frame.shift[1] = 0.1f;
        ViewProjection(0.5f + float(index) * 0.02f, frame.viewProjection);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(deferred->Map(constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return Fail("map on the deferred context");
        std::memcpy(mapped.pData, &frame, sizeof(frame));
        deferred->Unmap(constants.Get(), 0);

        ID3D11RenderTargetView* const targets[2] = {colorRtv.Get(), velocityRtv.Get()};
        deferred->ClearRenderTargetView(colorRtv.Get(), black);
        deferred->ClearRenderTargetView(velocityRtv.Get(), black);
        deferred->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
        deferred->OMSetRenderTargets(2, targets, dsv.Get());
        deferred->RSSetViewports(1, &viewport);
        deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        deferred->VSSetShader(sceneVs.Get(), nullptr, 0);
        deferred->PSSetShader(scenePs.Get(), nullptr, 0);
        ID3D11Buffer* const buffer = constants.Get();
        deferred->VSSetConstantBuffers(0, 1, &buffer);
        deferred->PSSetConstantBuffers(0, 1, &buffer);
        for (int draw = 0; draw < kDrawsPerFrame; ++draw) deferred->Draw(3, 0);
        ComPtr<ID3D11CommandList> list;
        if (FAILED(deferred->FinishCommandList(FALSE, &list))) return Fail("FinishCommandList");
        immediate->ExecuteCommandList(list.Get(), FALSE);
        // As Unity does: the depth target is copied, and only the copy is ever sampled.
        immediate->CopyResource(depthCopy.Get(), depth.Get());

        ID3D11RenderTargetView* const output = backBufferRtv.Get();
        immediate->OMSetRenderTargets(1, &output, nullptr);
        immediate->RSSetViewports(1, &viewport);
        immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        immediate->VSSetShader(sceneVs.Get(), nullptr, 0);
        immediate->VSSetConstantBuffers(0, 1, &buffer);
        immediate->PSSetShader(postPs.Get(), nullptr, 0);
        ID3D11ShaderResourceView* const inputs[3] = {colorSrv.Get(), velocitySrv.Get(), depthSrv.Get()};
        immediate->PSSetShaderResources(0, 3, inputs);
        immediate->Draw(3, 0);
        ID3D11ShaderResourceView* const none[3] = {};
        immediate->PSSetShaderResources(0, 3, none);

        census::BeforePresent(chain.Get());
        if (FAILED(chain->Present(0, 0))) return Fail("Present");
        census::AfterPresent(chain.Get());
    }
    census::testing::WaitForWriter();
    const std::filesystem::path folder = census::testing::OutputFolder();
    census::Detach(chain.Get());
    if (folder.empty()) return Fail("the census never attached");
    const int result = CheckOutput(folder);
    if (!result)
    {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        std::printf("census D3D11 on WARP: passed\n");
    }
    else std::printf("output kept at %ls\n", folder.c_str());
    DestroyWindow(window);
    return result;
}
}

int main()
{
    return Run();
}
