#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>
#include "maxine-runtime.h"
#ifndef RTX_FRAMES_ONLY
#include "rtx_hdr.h"
#include "rtx_vsr.h"
#endif

using Microsoft::WRL::ComPtr;
using namespace winrt::Windows::Graphics::Capture;
using winrt::Windows::Graphics::SizeInt32;
using namespace winrt::Windows::Graphics::DirectX;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;
using winrt::Windows::Foundation::Metadata::ApiInformation;
using winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus;
using CapturePermissionStatus = winrt::Windows::Foundation::AsyncStatus;
using ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;

namespace {
constexpr auto format = DXGI_FORMAT_B8G8R8A8_UNORM;
constexpr auto hdrFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr auto hdrColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
constexpr int rateBadgeWidth = 300, rateBadgeHeight = 82, rateBadgeMargin = 18;
struct ProcessingSize { const wchar_t* label; UINT width, height; };
constexpr ProcessingSize resolutions[]{
    {L"2.5K · 2560×1440", 2560, 1440}, {L"2K · 2048×1152", 2048, 1152},
    {L"1080p · 1920×1080", 1920, 1080}, {L"900p · 1600×900", 1600, 900},
    {L"720p · 1280×720", 1280, 720},
};
// A 96 ms playback queue can hold six originals from a 60 FPS source,
// plus the retained preview frame and graphics work still in flight.
constexpr UINT originalSlots = 9, generatedSlots = 20, poolCount = originalSlots + generatedSlots;
constexpr auto errorMessage = WM_APP + 1;
constexpr auto statusMessage = WM_APP + 2;
constexpr auto doneMessage = WM_APP + 3;

double now() {
    static const auto frequency = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return double(f.QuadPart); }();
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    return qpc.QuadPart / frequency;
}

std::wstring widen(const char* text) {
    const auto length = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (length < 2) return L"未知错误";
    std::wstring result(size_t(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), length);
    result.pop_back();
    return result;
}

struct WinHandle {
    HANDLE value{};
    ~WinHandle() { if (value) CloseHandle(value); }
    WinHandle() = default;
    WinHandle(const WinHandle&) = delete;
    WinHandle& operator=(const WinHandle&) = delete;
};

struct Graphics {
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIAdapter3> memory;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11DeviceContext4> context4;

    Graphics() {
        checkError(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        for (UINT i = 0;; ++i) {
            const HRESULT hr = factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND)
                throw std::runtime_error("未检测到受支持的 NVIDIA 独显。支持 GeForce RTX 50 系（含笔记本）和 RTX 4060 Laptop GPU。");
            checkError(hr, "EnumAdapters1");
            DXGI_ADAPTER_DESC1 details{};
            checkError(adapter->GetDesc1(&details), "GetDesc1");
            const std::wstring_view name(details.Description);
            if (details.VendorId == 0x10de && !(details.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                (name.find(L"GeForce RTX 50") != std::wstring_view::npos ||
                 name.find(L"GeForce RTX 4060 Laptop GPU") != std::wstring_view::npos)) break;
        }
        checkError(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                    &device, nullptr, &context), "D3D11CreateDevice");
        checkError(adapter.As(&memory), "IDXGIAdapter3");
        checkError(context.As(&context4), "ID3D11DeviceContext4");
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO budget() {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        checkError(memory->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info), "QueryVideoMemoryInfo");
        return info;
    }
};

class SharedFence {
    cudaExternalSemaphore_t semaphore_{};
public:
    ComPtr<ID3D11Fence> fence;

    void open(Graphics& g) {
        ComPtr<ID3D11Device5> modern;
        checkError(g.device.As(&modern), "ID3D11Device5");
        checkError(modern->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)), "CreateFence");
        WinHandle handle;
        checkError(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle.value), "Create fence handle");
        cudaExternalSemaphoreHandleDesc desc{};
        desc.type = cudaExternalSemaphoreHandleTypeD3D11Fence;
        desc.handle.win32.handle = handle.value;
        checkError(CUDA(cudaImportExternalSemaphore)(&semaphore_, &desc), "Import D3D11 fence into CUDA");
    }
    void wait(CUstream stream, UINT64 value) {
        cudaExternalSemaphoreWaitParams params{};
        params.params.fence.value = value;
        checkError(CUDA(cudaWaitExternalSemaphoresAsync)(&semaphore_, &params, 1, stream), "CUDA wait for D3D11");
    }
    void signal(CUstream stream, UINT64 value) {
        cudaExternalSemaphoreSignalParams params{};
        params.params.fence.value = value;
        checkError(CUDA(cudaSignalExternalSemaphoresAsync)(&semaphore_, &params, 1, stream), "CUDA signal for D3D11");
    }
    ~SharedFence() { if (semaphore_) CUDA(cudaDestroyExternalSemaphore)(semaphore_); }
};

struct TextureSlot {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> view;
    ComPtr<ID3D11RenderTargetView> target;
    cudaExternalMemory_t memory{};
    cudaMipmappedArray_t mipmap{};
    cudaArray_t array{};
    UINT64 graphicsDone{}, cudaDone{};
    bool queued{};

    void open(Graphics& g, UINT width, UINT height, bool registerWithCuda, bool rgba = false) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = rgba ? DXGI_FORMAT_R8G8B8A8_UNORM : format;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (rgba && !registerWithCuda) desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
        if (registerWithCuda) desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        checkError(g.device->CreateTexture2D(&desc, nullptr, &texture), "Create video texture");
        checkError(g.device->CreateShaderResourceView(texture.Get(), nullptr, &view), "Create video texture view");
        checkError(g.device->CreateRenderTargetView(texture.Get(), nullptr, &target), "Create video render target");
        if (!registerWithCuda) return;
        ComPtr<IDXGIResource> resource;
        checkError(texture.As(&resource), "IDXGIResource");
        HANDLE handle{};
        checkError(resource->GetSharedHandle(&handle), "Get video texture handle");
        cudaExternalMemoryHandleDesc import{};
        import.type = cudaExternalMemoryHandleTypeD3D11ResourceKmt;
        import.handle.win32.handle = handle;
        import.size = static_cast<unsigned long long>(width) * height * 4;
        import.flags = cudaExternalMemoryDedicated;
        checkError(CUDA(cudaImportExternalMemory)(&memory, &import), "Import shared texture into CUDA");
        cudaExternalMemoryMipmappedArrayDesc map{};
        map.formatDesc = {8, 8, 8, 8, cudaChannelFormatKindUnsigned};
        map.extent = {width, height, 0};
        map.flags = cudaArrayColorAttachment;
        map.numLevels = 1;
        checkError(CUDA(cudaExternalMemoryGetMappedMipmappedArray)(&mipmap, memory, &map), "Map shared video texture");
        checkError(CUDA(cudaGetMipmappedArrayLevel)(&array, mipmap, 0), "Get CUDA video array");
    }
    ~TextureSlot() {
        if (mipmap) CUDA(cudaFreeMipmappedArray)(mipmap);
        if (memory) CUDA(cudaDestroyExternalMemory)(memory);
    }
};

struct Capture {
    using Frame = Direct3D11CaptureFrame;
    winrt::Windows::Foundation::IAsyncOperation<AppCapabilityAccessStatus> permission{nullptr};
    GraphicsCaptureItem item{nullptr};
    GraphicsCaptureSession session{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    IDirect3DDevice device{nullptr};
    SizeInt32 size{};
    static constexpr int count = 4;

    Capture(Graphics& g, HWND source) {
        ComPtr<IDXGIDevice> dxgi;
        checkError(g.device.As(&dxgi), "IDXGIDevice for capture");
        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()));
        device = inspectable.as<IDirect3DDevice>();
        auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(factory->CreateForWindow(source, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
        size = item.Size();
        pool = Direct3D11CaptureFramePool::CreateFreeThreaded(device, DirectXPixelFormat::B8G8R8A8UIntNormalized, count, size);
        session = pool.CreateCaptureSession(item);
        session.IsCursorCaptureEnabled(false);
        if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval"))
            session.MinUpdateInterval(std::chrono::milliseconds(1));
        try {
            if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired"))
                permission = GraphicsCaptureAccess::RequestAccessAsync(GraphicsCaptureAccessKind::Borderless);
        } catch (const winrt::hresult_error&) {}
        applyPermission();
    }
    void applyPermission() {
        if (!permission || permission.Status() == CapturePermissionStatus::Started) return;
        try {
            if (permission.Status() == CapturePermissionStatus::Completed && permission.GetResults() == AppCapabilityAccessStatus::Allowed)
                session.IsBorderRequired(false);
        } catch (const winrt::hresult_error&) {}
        permission = nullptr;
    }
    ~Capture() {
        try { if (session) session.Close(); if (pool) pool.Close(); }
        catch (const winrt::hresult_error&) {}
    }
};

constexpr char shader[] = R"(
cbuffer Region : register(b0) { float2 uvScale; float2 pad; }
struct Vertex { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
Vertex vs(uint id : SV_VertexID) {
    Vertex v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.pos = float4(v.uv * float2(2,-2) + float2(-1,1), 0, 1);
    return v;
}
Texture2D source : register(t0);
SamplerState linearFilter : register(s0);
float4 ps(Vertex input) : SV_TARGET {
    return float4(source.SampleLevel(linearFilter, input.uv * uvScale, 0).rgb, 1);
}
float4 psHdrBadge(Vertex input) : SV_TARGET {
    float3 srgb = source.SampleLevel(linearFilter, input.uv, 0).rgb;
    float3 rgb = lerp(srgb / 12.92, pow((srgb + 0.055) / 1.055, 2.4), step(0.04045, srgb));
    float3 bt2020 = mul(float3x3(0.627404, 0.329283, 0.043313,
                               0.069097, 0.919540, 0.011362,
                               0.016392, 0.088013, 0.895595), rgb);
    float3 p = pow(bt2020 * 0.01, 0.1593017578125);
    return float4(pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375), 1);
})";

class Presenter {
    Graphics& g_;
    HWND hwnd_;
    ComPtr<IDXGISwapChain3> chain_;
    ComPtr<ID3D11RenderTargetView> target_;
    ComPtr<ID3D11VertexShader> vertex_;
    ComPtr<ID3D11PixelShader> pixel_;
    ComPtr<ID3D11PixelShader> hdrBadge_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11Buffer> region_;
    ComPtr<ID3D11Texture2D> badge_;
    ComPtr<ID3D11ShaderResourceView> badgeView_;
    WinHandle ready_;
    UINT width_{}, height_{};
    UINT peakNits_{};
    bool hdrActive_{};
    bool badgeReady_{};
#ifndef RTX_FRAMES_ONLY
    RtxNgxSession ngx_;
    RtxHdr hdr_;
#endif
    static constexpr UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    void backBuffer() {
        ComPtr<ID3D11Texture2D> back;
        checkError(chain_->GetBuffer(0, IID_PPV_ARGS(&back)), "Get swap chain buffer");
        checkError(g_.device->CreateRenderTargetView(back.Get(), nullptr, &target_), "Create swap chain view");
    }
    void resize(bool hdr) {
        g_.context->OMSetRenderTargets(0, nullptr, nullptr);
        target_.Reset();
        checkError(chain_->ResizeBuffers(0, width_, height_, hdr ? hdrFormat : format, flags), "Resize swap chain");
        checkError(chain_->SetColorSpace1(hdr ? hdrColorSpace : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709), "Set swap chain color space");
        backBuffer();
        hdrActive_ = hdr;
    }
public:
    Presenter(Graphics& g, HWND hwnd, bool bufferedVsr) : g_(g), hwnd_(hwnd) {
        RECT rect{};
        GetClientRect(hwnd, &rect);
        width_ = UINT(std::max(2L, rect.right));
        height_ = UINT(std::max(2L, rect.bottom));
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width_;
        desc.Height = height_;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = bufferedVsr ? 5 : 3;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        desc.Flags = flags;
        ComPtr<IDXGISwapChain1> chain;
        checkError(g.factory->CreateSwapChainForHwnd(g.device.Get(), hwnd, &desc, nullptr, nullptr, &chain), "Create flip swap chain");
        g.factory->MakeWindowAssociation(GetAncestor(hwnd, GA_ROOT), DXGI_MWA_NO_ALT_ENTER);
        checkError(chain.As(&chain_), "IDXGISwapChain3");
        checkError(chain_->SetMaximumFrameLatency(bufferedVsr ? 4 : 2), "SetMaximumFrameLatency");
        ready_.value = chain_->GetFrameLatencyWaitableObject();
        if (!ready_.value) throw std::runtime_error("DXGI frame latency object unavailable");
        backBuffer();

        ComPtr<ID3DBlob> code;
        checkError(D3DCompile(shader, sizeof shader - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr), "Compile vertex shader");
        checkError(g.device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vertex_), "Create vertex shader");
        code.Reset();
        checkError(D3DCompile(shader, sizeof shader - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr), "Compile pixel shader");
        checkError(g.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &pixel_), "Create pixel shader");
        code.Reset();
        checkError(D3DCompile(shader, sizeof shader - 1, nullptr, nullptr, nullptr, "psHdrBadge", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr), "Compile HDR stats shader");
        checkError(g.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &hdrBadge_), "Create HDR stats shader");
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
        checkError(g.device->CreateSamplerState(&sampler, &sampler_), "Create sampler");
        D3D11_BUFFER_DESC region{};
        region.ByteWidth = 16;
        region.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        checkError(g.device->CreateBuffer(&region, nullptr, &region_), "Create region constants");
    }
#ifndef RTX_FRAMES_ONLY
    ~Presenter() { hdr_.Close(); ngx_.Close(); }
    bool enableHdr(const std::filesystem::path& features, const std::filesystem::path& cache) {
        ComPtr<IDXGIOutput> monitor;
        ComPtr<IDXGIOutput6> advanced;
        DXGI_OUTPUT_DESC1 desc{};
        if (FAILED(chain_->GetContainingOutput(&monitor)) || FAILED(monitor.As(&advanced)) ||
            FAILED(advanced->GetDesc1(&desc)) || desc.ColorSpace != hdrColorSpace) return false;
        checkError(hdr_.Initialize(ngx_, g_.device.Get(), g_.context.Get(), features.c_str(), cache.c_str()), "Enable RTX HDR");
        peakNits_ = desc.MaxLuminance > 0 ? UINT(std::lround(std::clamp(desc.MaxLuminance, 400.f, 2000.f))) : 1000;
        resize(true);
        return true;
    }
#endif
    bool statistics(DXGI_FRAME_STATISTICS& stats) {
        return chain_->GetFrameStatistics(&stats) == S_OK && stats.PresentCount && stats.SyncQPCTime.QuadPart > 0;
    }

    void updateBadge(int originalRate, int outputRate, bool interpolation) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = rateBadgeWidth;
        info.bmiHeader.biHeight = -rateBadgeHeight;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        HDC dc = CreateCompatibleDC(nullptr);
        if (!dc) return;
        void* pixels = nullptr;
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!bitmap) { DeleteDC(dc); return; }
        const HGDIOBJ old = SelectObject(dc, bitmap);
        RECT background{0, 0, rateBadgeWidth, rateBadgeHeight};
        const auto brush = CreateSolidBrush(RGB(16, 25, 36));
        FillRect(dc, &background, brush);
        DeleteObject(brush);
        const auto font = CreateFontW(-22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      0, 0, ANTIALIASED_QUALITY, 0, L"Microsoft YaHei UI");
        const auto originalFont = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(233, 241, 249));
        const wchar_t* captions[]{L"原始帧率", interpolation ? L"插帧后" : L"预览帧率"};
        const int rates[]{originalRate, outputRate};
        for (int i = 0; i < 2; ++i) {
            RECT label{14, 7 + i * 34, 165, 41 + i * 34};
            RECT value{162, label.top, rateBadgeWidth - 14, label.bottom};
            SetTextColor(dc, RGB(233, 241, 249));
            DrawTextW(dc, captions[i], -1, &label, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
            wchar_t number[32];
            if (rates[i] < 0) swprintf_s(number, L"— FPS");
            else swprintf_s(number, L"%d FPS", rates[i]);
            SetTextColor(dc, RGB(172, 236, 203));
            DrawTextW(dc, number, -1, &value, DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
        GdiFlush();
        if (!badge_) {
            D3D11_TEXTURE2D_DESC spec{};
            spec.Width = rateBadgeWidth;
            spec.Height = rateBadgeHeight;
            spec.MipLevels = spec.ArraySize = spec.SampleDesc.Count = 1;
            spec.Format = format;
            spec.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(g_.device->CreateTexture2D(&spec, nullptr, &badge_)))
                g_.device->CreateShaderResourceView(badge_.Get(), nullptr, &badgeView_);
        }
        if (badgeView_) g_.context->UpdateSubresource(badge_.Get(), 0, nullptr, pixels, rateBadgeWidth * 4, 0);
        badgeReady_ = !!badgeView_;
        SelectObject(dc, originalFont);
        DeleteObject(font);
        SelectObject(dc, old);
        DeleteObject(bitmap);
        DeleteDC(dc);
    }

    bool ready() {
        if (!hasSlot_) hasSlot_ = WaitForSingleObject(ready_.value, 0) == WAIT_OBJECT_0;
        return hasSlot_;
    }

    void draw(ID3D11ShaderResourceView* input, ID3D11RenderTargetView* output,
              const D3D11_VIEWPORT& bounds, float u = 1, float v = 1, bool hdrStats = false) {
        const float scale[4]{u, v};
        auto* c = g_.context.Get();
        c->UpdateSubresource(region_.Get(), 0, nullptr, scale, 0, 0);
        c->OMSetRenderTargets(1, &output, nullptr);
        c->RSSetViewports(1, &bounds);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vertex_.Get(), nullptr, 0);
        c->PSSetShader(hdrStats ? hdrBadge_.Get() : pixel_.Get(), nullptr, 0);
        c->PSSetConstantBuffers(0, 1, region_.GetAddressOf());
        c->PSSetShaderResources(0, 1, &input);
        c->PSSetSamplers(0, 1, sampler_.GetAddressOf());
        c->Draw(3, 0);
        ID3D11ShaderResourceView* empty = nullptr;
        c->PSSetShaderResources(0, 1, &empty);
        c->OMSetRenderTargets(0, nullptr, nullptr);
    }

    bool syncSize(bool& changed) {
        RECT rect{};
        GetClientRect(hwnd_, &rect);
        if (rect.right < 2 || rect.bottom < 2 || IsIconic(GetAncestor(hwnd_, GA_ROOT))) return false;
        if (UINT(rect.right) != width_ || UINT(rect.bottom) != height_) {
            width_ = UINT(rect.right);
            height_ = UINT(rect.bottom);
            resize(hdrActive_);
            changed = true;
        }
        return true;
    }

    bool present(TextureSlot& slot, [[maybe_unused]] UINT w, [[maybe_unused]] UINT h, bool badge, float sourceAspect) {
        const float pw = std::min(float(width_), std::round(height_ * sourceAspect));
        const float ph = std::min(float(height_), std::round(width_ / sourceAspect));
        if (pw != float(width_) || ph != float(height_)) {
            const float black[4]{0, 0, 0, 1};
            g_.context->ClearRenderTargetView(target_.Get(), black);
        }
        auto* view = slot.view.Get();
#ifndef RTX_FRAMES_ONLY
        if (hdrActive_) {
            checkError(hdr_.Evaluate(g_.device.Get(), g_.context.Get(), slot.texture.Get(), w, h, peakNits_), "Apply RTX HDR");
            view = hdr_.View();
        }
#endif
        draw(view, target_.Get(), {(width_ - pw) / 2, (height_ - ph) / 2, pw, ph, 0, 1});
        if (badge && badgeReady_ && width_ > rateBadgeWidth + 2 * rateBadgeMargin && height_ > rateBadgeHeight + 2 * rateBadgeMargin)
            draw(badgeView_.Get(), target_.Get(), {rateBadgeMargin, rateBadgeMargin, rateBadgeWidth, rateBadgeHeight, 0, 1},
                 1, 1, hdrActive_);
        const DXGI_PRESENT_PARAMETERS params{};
        const HRESULT hr = chain_->Present1(1, DXGI_PRESENT_DO_NOT_WAIT, &params);
        hasSlot_ = false;
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == DXGI_STATUS_OCCLUDED) return false;
        checkError(hr, "Present1");
        return true;
    }
private:
    bool hasSlot_{};
};

class Inference {
    NvVFX_Handle effect_{};
    CUstream stream_{};
    std::array<NvCVImage, 3> buffers_;
    decltype(&NvVFX_SetImage) setImage_ = VFX(NvVFX_SetImage);
    decltype(&NvVFX_SetF32) setTime_ = VFX(NvVFX_SetF32);
    decltype(&NvVFX_Run) run_ = VFX(NvVFX_Run);
    decltype(&cudaMemcpy2DFromArrayAsync) fromArray_ = CUDA(cudaMemcpy2DFromArrayAsync);
    decltype(&cudaMemcpy2DToArrayAsync) toArray_ = CUDA(cudaMemcpy2DToArrayAsync);
    UINT width_, height_;
public:
    Inference(UINT w, UINT h, UINT mode, bool rgba) : width_(w), height_(h) {
        checkError(CUDA(cudaStreamCreateWithFlags)(&stream_, cudaStreamNonBlocking), "Create CUDA stream");
        try {
            for (auto& image : buffers_)
                checkError(IMAGE(NvCVImage_Alloc)(&image, w, h, rgba ? NVCV_RGBA : NVCV_BGRA, NVCV_U8, NVCV_INTERLEAVED, NVCV_GPU, 0), "Allocate CUDA image");
            checkError(VFX(NvVFX_CreateEffect)("VideoFrameGeneration", &effect_), "Create Maxine VFG");
            const auto set = VFX(NvVFX_SetU32);
            checkError(VFX(NvVFX_SetCudaStream)(effect_, NVVFX_CUDA_STREAM, stream_), "Set Maxine CUDA stream");
            checkError(set(effect_, "InputWidth", w), "Set Maxine width");
            checkError(set(effect_, "InputHeight", h), "Set Maxine height");
            checkError(set(effect_, "Mode", mode), "Set Maxine mode");
            checkError(set(effect_, "AutomaticShotChangeDetectionEnabled", 0), "Configure asynchronous Maxine inference");
            pair(0, 1);
            checkError(setImage_(effect_, NVVFX_OUTPUT_IMAGE, &buffers_[2]), "Set Maxine output");
            checkError(VFX(NvVFX_Load)(effect_), "Load Maxine model");
            checkError(set(effect_, "FrameMultiplier", 0), "Select timestamp-based interpolation");
        } catch (...) { close(); throw; }
    }
    void pair(unsigned earlier, unsigned later) {
        checkError(setImage_(effect_, NVVFX_INPUT_IMAGE_0, &buffers_[earlier]), "Set previous frame");
        checkError(setImage_(effect_, NVVFX_INPUT_IMAGE_1, &buffers_[later]), "Set current frame");
    }
    CUstream stream() const { return stream_; }
    void ingest(TextureSlot& slot, unsigned index) {
        auto& image = buffers_[index];
        checkError(fromArray_(image.pixels, size_t(image.pitch), slot.array, 0, 0, width_ * 4, height_,
                             cudaMemcpyDeviceToDevice, stream_), "Copy original inside GPU");
    }
    void generate(float fraction) {
        checkError(setTime_(effect_, "Timestep", fraction), "Set interpolation timestamp");
        checkError(run_(effect_, 1), "Enqueue Maxine interpolation");
    }
    void gather(TextureSlot& destination) {
        const auto& image = buffers_[2];
        checkError(toArray_(destination.array, 0, 0, image.pixels, size_t(image.pitch), width_ * 4, height_,
                           cudaMemcpyDeviceToDevice, stream_), "Copy generated frame inside GPU");
    }
    void close() {
        // The only stream drain is teardown, before destroying the registered images.
        if (stream_) CUDA(cudaStreamSynchronize)(stream_);
        if (effect_) VFX(NvVFX_DestroyEffect)(effect_);
        if (stream_) CUDA(cudaStreamDestroy)(stream_);
        effect_ = nullptr;
        stream_ = nullptr;
    }
    ~Inference() { close(); }
};

struct Options {
    unsigned target = 240, mode = 1, seconds = 0, vsr = 0, resolution = 0;
    bool fullscreen{}, hdr{}, originalOnly{};
    HWND sourceHandle{};
    std::wstring source;
    std::filesystem::path log;
    std::filesystem::path features;
};

struct PreviewRates {
    int source, preview, generated;
};

struct Playback {
    HWND owner, source, output;
    Options options;
    std::atomic<bool> stop{};
    std::atomic<bool> fullscreen{options.fullscreen};
    std::atomic<bool> interpolate{!options.originalOnly};
    std::atomic<double> lastInteraction{};
    std::mutex noticeMutex;
    std::wstring notice;
    std::optional<PreviewRates> rates;
    std::thread worker;

    Playback(HWND window, HWND input, HWND canvas, Options settings)
        : owner(window), source(input), output(canvas), options(std::move(settings)), worker([this] { run(); }) {}
    ~Playback() { stop = true; if (worker.joinable()) worker.join(); }
    void post(UINT message, const std::wstring& text, std::optional<PreviewRates> sample = {}) {
        { std::lock_guard<std::mutex> lock(noticeMutex); notice = text; rates = sample; }
        PostMessageW(owner, message, 0, 0);
    }

    struct Due { double time; TextureSlot* slot; double sourceTime{}; };
    struct Lease { Capture::Frame frame; UINT64 consumed; };
    struct Counts {
        unsigned originals{}, generated{}, shown{}, shownGenerated{}, missed{}, droppedCudaPending{}, droppedCudaReady{};
        unsigned originalPoolMisses{}, bridgeMisses{};
        double maxPresentGap{};
    };

    void run() {
        try { play(); }
        catch (const winrt::hresult_error& e) { post(errorMessage, L"窗口捕获或显示失败。" + std::wstring(e.message())); }
        catch (const std::exception& e) { post(errorMessage, widen(e.what())); }
        PostMessageW(owner, doneMessage, 0, 0);
    }

    void play() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        struct Apartment { ~Apartment() { winrt::uninit_apartment(); } } apartment;
        Graphics g;
        int cudaDevice = -1;
        checkError(CUDA(cudaD3D11GetDevice)(&cudaDevice, g.adapter.Get()), "Match RTX adapter to CUDA");
        checkError(CUDA(cudaSetDevice)(cudaDevice), "Select RTX CUDA device");
        const auto memory = g.budget();
        if (memory.Budget < memory.CurrentUsage + 1800ull * 1024 * 1024)
            throw std::runtime_error("可用显存不足。请关闭占用显存的程序，再启动原生预览。");
        Presenter presenter(g, output, options.vsr == 4 && options.target >= 200);
        Capture capture(g, source);
        bool hdrActive = false;
#ifndef RTX_FRAMES_ONLY
        RtxVsr superResolution;
        struct CloseVsr { RtxVsr& value; ~CloseVsr() { value.Close(); } } closeVsr{superResolution};
        if (options.vsr || options.hdr) {
            const auto cache = std::filesystem::temp_directory_path() / L"RTX-Video-Frames-Native";
            std::filesystem::create_directories(cache);
            if (options.vsr)
                checkError(superResolution.Initialize(g.device.Get(), g.context.Get(), options.features.c_str(), cache.c_str()), "Enable RTX Super Resolution");
            if (options.hdr) hdrActive = presenter.enableHdr(options.features, cache);
        }
#endif
        if (capture.size.Width < 32 || capture.size.Height < 32) throw std::runtime_error("来源窗口太小。");
        const auto& limit = resolutions[options.resolution];
        const float sourceAspect = float(capture.size.Width) / capture.size.Height;
        const auto scale = std::min({1.0, double(limit.width) / capture.size.Width, double(limit.height) / capture.size.Height});
        const UINT width = UINT(capture.size.Width * scale) & ~1u;
        const UINT height = UINT(capture.size.Height * scale) & ~1u;
        const bool directVsrOutput = options.vsr && !hdrActive &&
            width == UINT(capture.size.Width) && height == UINT(capture.size.Height);

        MONITORINFOEXW monitor{};
        monitor.cbSize = sizeof monitor;
        DEVMODEW display{};
        display.dmSize = sizeof display;
        const bool known = GetMonitorInfoW(MonitorFromWindow(output, MONITOR_DEFAULTTONEAREST), &monitor) &&
                           EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &display);
        const unsigned target = std::min(options.target, known && display.dmDisplayFrequency > 1 ? unsigned(display.dmDisplayFrequency) : 60u);
        const bool adaptive = options.vsr != 0;
        unsigned planned = adaptive ? std::min(120u, target) : target;
        unsigned sustainable = 0;
        double period = 1.0 / planned;
        const double baseDelay = options.vsr == 4 && target >= 200 ? .096 : .078;
        const double minimumDelay = baseDelay - .012;
        double delay = baseDelay, desiredDelay = baseDelay;
        post(statusMessage, L"正在加载 NVIDIA Maxine…");
        SharedFence drawDone, inferenceDone;
        drawDone.open(g);
        inferenceDone.open(g);
        std::array<TextureSlot, poolCount> slots;
        std::array<TextureSlot, 3> bridges;
        for (auto& bridge : bridges) bridge.open(g, width, height, true, directVsrOutput);
        for (UINT i = 0; i < slots.size(); ++i) slots[i].open(g, width, height, i >= originalSlots, directVsrOutput);
        std::deque<Due> pending;
        std::deque<Lease> leases;
        ComPtr<ID3D11Texture2D> captureTexture;
        ComPtr<ID3D11ShaderResourceView> captureView;
        Inference model(width, height, options.mode, directVsrOutput);
        // Starting earlier lets WGC accumulate stale frames while Maxine loads.
        capture.session.StartCapture();
        UINT64 graphicsSerial = 0, cudaSerial = 0;
        unsigned imageIndex = 0;
        double previous = 0;
        double lastAccepted = 0;
        double lastQueued = 0;
        bool wasEnabled = true;
        Counts count{};
        int sourceFps = -1, outputFps = -1;
        bool badgeVisible = false;
        bool redraw = true;
        // Keep the last picture available across resize and source pauses.
        TextureSlot* lastPresented = nullptr;
        const double started = now();
        double nextReport = started + 2, lastReport = started, nextProbe = started;
        double stableFor = 0, settleUntil = started;
        double trimAfter = started + 3, lastDelayUpdate = started;
        double interactionStart = 0, lastHandledInteraction = 0;
        double interactionSubmitMs = 0;
        std::ofstream log;
        if (!options.log.empty()) log.open(options.log);
        double lastPresentTime = 0;
        std::vector<double> originalAges;
        if (log) {
            originalAges.reserve(240);
            log << "width,height,target,source_fps,generated_fps,present_fps,present_generated_fps,missed,vram_mib,dxgi_fps,planned_fps,dropped_cuda_pending,dropped_cuda_ready,max_submit_gap_ms,mean_original_submit_age_ms,buffer_ms,original_pool_misses,bridge_misses,p95_original_submit_age_ms,interaction_first_submit_ms\n";
        }
        DXGI_FRAME_STATISTICS lastDisplay{};
        LARGE_INTEGER qpcFrequency{};
        QueryPerformanceFrequency(&qpcFrequency);

        const auto submitGraphics = [&](TextureSlot& slot) {
            slot.graphicsDone = ++graphicsSerial;
            checkError(g.context4->Signal(drawDone.fence.Get(), graphicsSerial), "D3D11 signal for video texture");
        };
        const auto freeSlot = [&](bool generated) -> TextureSlot* {
            const auto graphics = drawDone.fence->GetCompletedValue();
            const auto cuda = inferenceDone.fence->GetCompletedValue();
            const auto first = generated ? originalSlots : 0;
            const auto end = generated ? poolCount : originalSlots;
            for (auto index = first; index < end; ++index) {
                auto& slot = slots[index];
                if (&slot != lastPresented && !slot.queued && slot.graphicsDone <= graphics && slot.cudaDone <= cuda) return &slot;
            }
            return nullptr;
        };
        const auto queue = [&](TextureSlot& slot, double time, double sourceTime = 0) {
            slot.queued = true;
            pending.push_back({time, &slot, sourceTime});
            lastQueued = time;
        };
        const auto clearPending = [&] {
            for (const auto& frame : pending) frame.slot->queued = false;
            pending.clear();
            previous = 0;
            stableFor = 0;
        };

        while (!stop && IsWindow(source)) {
            const auto current = now();
            if (options.seconds && current - started >= options.seconds) break;
            const bool enabled = interpolate.load();
            const bool showBadge = fullscreen.load();
            const double interaction = lastInteraction.load(std::memory_order_relaxed);
            const bool freshInput = showBadge && enabled && interaction && current - interaction < .100;
            if (freshInput && interaction != lastHandledInteraction) {
                if (interaction - lastHandledInteraction >= .100) {
                    clearPending();
                    interactionStart = interaction;
                    delay = 0;
                }
                lastHandledInteraction = interaction;
                trimAfter = current + 2;
            }
            if (!showBadge || !enabled) interactionStart = 0;
            const bool recovering = lastHandledInteraction && current - lastHandledInteraction < .9;
            const bool generating = enabled && !freshInput && (!recovering || delay >= .050);
            const bool tuneDelay = showBadge && options.vsr == 4 && enabled && !recovering;
            if (!tuneDelay) desiredDelay = baseDelay;
            // Slew the playback clock so restoring headroom does not stall it abruptly.
            const double maxDelayChange = (current - lastDelayUpdate) * .15;
            if (!freshInput) delay += std::clamp(desiredDelay - delay, -maxDelayChange, maxDelayChange);
            lastDelayUpdate = current;
            if (showBadge && (!badgeVisible || enabled != wasEnabled)) presenter.updateBadge(sourceFps, outputFps, enabled);
            if (showBadge != badgeVisible || (showBadge && enabled != wasEnabled)) redraw = true;
            badgeVisible = showBadge;
            if (enabled != wasEnabled) {
                clearPending();
                wasEnabled = enabled;
            }
            if (current >= nextReport) {
                const auto span = current - lastReport;
                const auto mib = g.budget().CurrentUsage / (1024 * 1024);
                DXGI_FRAME_STATISTICS displayStats{};
                double dxgiFps = 0;
                if (presenter.statistics(displayStats)) {
                    const auto elapsed = displayStats.SyncQPCTime.QuadPart - lastDisplay.SyncQPCTime.QuadPart;
                    if (lastDisplay.PresentCount && displayStats.PresentCount >= lastDisplay.PresentCount && elapsed > 0)
                        dxgiFps = (displayStats.PresentCount - lastDisplay.PresentCount) * double(qpcFrequency.QuadPart) / elapsed;
                    lastDisplay = displayStats;
                } else lastDisplay = {};
                sourceFps = int(std::lround(count.originals / span));
                outputFps = int(std::lround(count.shown / span));
                const auto sampleTarget = planned;
                if (adaptive && enabled && !recovering && sourceFps >= 12) {
                    const auto lost = count.missed / span;
                    const auto floor = std::min(60u, target);
                    const bool stable = lost < planned * .025 && outputFps >= planned * .96;
                    stableFor = stable ? stableFor + span : 0;
                    if (current >= settleUntil && lost > planned * .08 && outputFps < planned * .92) {
                        // Shed inference work before the CUDA queue falls a whole source frame behind.
                        const auto reduced = planned > 15 ? std::max(floor, planned - 15) : floor;
                        planned = sustainable >= floor && sustainable < planned ? sustainable : reduced;
                        sustainable = 0;
                        settleUntil = current + 1.2;
                        nextProbe = current + (options.vsr == 4 && showBadge ? 30 : 12);
                    } else if (stableFor >= 2.5) {
                        sustainable = planned;
                        if (current >= nextProbe && planned < target) {
                            if (tuneDelay && delay < baseDelay - .001) {
                                // Restore headroom before raising inference load.
                                desiredDelay = baseDelay;
                                trimAfter = current + 2;
                            } else {
                                const unsigned step = showBadge && options.vsr == 4 && planned >= 120 ? 5 : 15;
                                planned = std::min(target, planned + step);
                                stableFor = 0;
                            }
                        }
                    }
                    period = 1.0 / planned;
                } else stableFor = 0;
                if (tuneDelay && sourceFps >= 12) {
                    if (count.droppedCudaPending >= 2 || count.missed > planned * .04 * span) {
                        desiredDelay = baseDelay;
                        trimAfter = current + 8;
                    } else if (planned == sampleTarget && current >= trimAfter && count.missed == 0 &&
                               outputFps >= planned * .98) {
                        desiredDelay = std::max(minimumDelay, desiredDelay - .003);
                    }
                }
                wchar_t targetStatus[58];
                if (adaptive && enabled && planned < target)
                    swprintf_s(targetStatus, L"上限 %u FPS  ·  动态 %u FPS", target, planned);
                else swprintf_s(targetStatus, L"目标 %u FPS", target);
                wchar_t status[190];
                swprintf_s(status, L"%u × %u  ·  %s  ·  跳过 %u  ·  显存 %llu MiB%s%s",
                    width, height, targetStatus, count.missed,
                    static_cast<unsigned long long>(mib), options.vsr ? L"  ·  RTX 超分" : L"",
                    hdrActive ? L"  ·  RTX HDR" : options.hdr ? L"  ·  等待系统 HDR" : L"");
                post(statusMessage, status, PreviewRates{sourceFps,
                         int(std::lround(count.shown / span)), int(std::lround(count.shownGenerated / span))});
                if (showBadge) {
                    presenter.updateBadge(sourceFps, outputFps, enabled);
                    redraw = true;
                }
                if (log) {
                    double meanAge = 0, p95Age = 0;
                    if (!originalAges.empty()) {
                        for (double age : originalAges) meanAge += age;
                        meanAge /= originalAges.size();
                        const auto p95 = originalAges.begin() + ((originalAges.size() * 95 + 99) / 100 - 1);
                        std::nth_element(originalAges.begin(), p95, originalAges.end());
                        p95Age = *p95;
                        originalAges.clear();
                    }
                    log << width << ',' << height << ',' << target << ',' << count.originals / span << ','
                        << count.generated / span << ',' << count.shown / span << ',' << count.shownGenerated / span << ','
                        << count.missed << ',' << mib << ',' << dxgiFps << ',' << sampleTarget << ','
                        << count.droppedCudaPending << ',' << count.droppedCudaReady << ',' << count.maxPresentGap * 1000 << ','
                        << meanAge << ',' << delay * 1000 << ',' << count.originalPoolMisses << ',' << count.bridgeMisses << ','
                        << p95Age << ',' << interactionSubmitMs << std::endl;
                    interactionSubmitMs = 0;
                }
                count = {};
                lastReport = current;
                nextReport = current + 1;
            }
            while (!leases.empty() && leases.front().consumed <= drawDone.fence->GetCompletedValue()) leases.pop_front();
            capture.applyPermission();
            const auto cutoff = current - (enabled ? delay : 0) + .001;
            const auto readyFence = inferenceDone.fence->GetCompletedValue();
            if (tuneDelay && desiredDelay < baseDelay && !pending.empty() && !pending.front().sourceTime &&
                pending.front().time < cutoff - 2 * period && pending.front().slot->cudaDone > readyFence) {
                desiredDelay = baseDelay;
                trimAfter = current + 8;
            }
            // Abort an overloaded trial before a full reporting window elapses.
            if (tuneDelay && sustainable && planned > sustainable &&
                !pending.empty() && !pending.front().sourceTime && pending.front().time < cutoff - period &&
                pending.front().slot->cudaDone > readyFence) {
                planned = sustainable;
                period = 1.0 / planned;
                stableFor = 0;
                settleUntil = current + 1.2;
                nextProbe = current + 30;
            }
            size_t newestReady = 0;
            for (size_t i = 1; i < pending.size() && pending[i].time < cutoff - period * .5; ++i) {
                if (pending[i].slot->cudaDone <= readyFence) newestReady = i;
            }
            for (size_t i = 0; i < newestReady; ++i) {
                if (log && !pending.front().sourceTime) {
                    if (pending.front().slot->cudaDone > readyFence) ++count.droppedCudaPending;
                    else ++count.droppedCudaReady;
                }
                pending.front().slot->queued = false;
                pending.pop_front();
                ++count.missed;
            }
            const bool visible = presenter.syncSize(redraw);
            if (visible && !pending.empty() && pending.front().time <= cutoff &&
                pending.front().slot->cudaDone <= readyFence && presenter.ready()) {
                const auto next = pending.front();
                const bool presented = presenter.present(*next.slot, width, height, showBadge, sourceAspect);
                submitGraphics(*next.slot);
                if (presented) {
                    if (log) {
                        const auto submitted = now();
                        if (lastPresentTime) count.maxPresentGap = std::max(count.maxPresentGap, submitted - lastPresentTime);
                        lastPresentTime = submitted;
                        if (next.sourceTime) originalAges.push_back((submitted - next.sourceTime) * 1000);
                    }
                    if (interactionStart && next.sourceTime >= interactionStart) {
                        if (log) interactionSubmitMs = (now() - interactionStart) * 1000;
                        interactionStart = 0;
                    }
                    next.slot->queued = false;
                    pending.pop_front();
                    lastPresented = next.slot;
                    redraw = false;
                    ++count.shown;
                    count.shownGenerated += !next.sourceTime;
                }
            } else if (visible && redraw && lastPresented && presenter.ready()) {
                if (presenter.present(*lastPresented, width, height, showBadge, sourceAspect)) redraw = false;
                submitGraphics(*lastPresented);
            }

            if (leases.size() < Capture::count - 1) {
                if (auto frame = capture.pool.TryGetNextFrame()) {
                    const auto size = frame.ContentSize();
                    if (size.Width != capture.size.Width || size.Height != capture.size.Height)
                        throw std::runtime_error("来源窗口尺寸变了。请重新开始预览。");
                    const double stamp = double(frame.SystemRelativeTime().count()) * 1e-7;
                    const auto tick = std::llround(stamp / period);
                    if ((!interactionStart || stamp >= interactionStart) && tick > std::llround(lastAccepted / period)) {
                        if (auto* original = freeSlot(false)) {
                            const auto surface = frame.Surface().as<IDirect3DDxgiInterfaceAccess>();
                            ComPtr<ID3D11Texture2D> texture;
                            winrt::check_hresult(surface->GetInterface(IID_PPV_ARGS(&texture)));
                            D3D11_TEXTURE2D_DESC desc{};
                            texture->GetDesc(&desc);
                            if (!captureTexture) {
                                D3D11_TEXTURE2D_DESC input{};
                                input.Width = UINT(size.Width);
                                input.Height = UINT(size.Height);
                                input.MipLevels = input.ArraySize = input.SampleDesc.Count = 1;
                                input.Format = format;
                                input.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                                checkError(g.device->CreateTexture2D(&input, nullptr, &captureTexture), "Create capture input texture");
                                checkError(g.device->CreateShaderResourceView(captureTexture.Get(), nullptr, &captureView), "Create capture texture view");
                            }
                            const D3D11_BOX captured{0, 0, 0, std::min(desc.Width, UINT(size.Width)),
                                                     std::min(desc.Height, UINT(size.Height)), 1};
                            g.context->CopySubresourceRegion(captureTexture.Get(), 0, 0, 0, 0, texture.Get(), 0, &captured);
                            const D3D11_VIEWPORT bounds{0, 0, float(width), float(height), 0, 1};
                            const bool vsrDirect = options.vsr && width == UINT(size.Width) && height == UINT(size.Height);
                            if (!vsrDirect) presenter.draw(captureView.Get(), original->target.Get(), bounds);
#ifndef RTX_FRAMES_ONLY
                            if (options.vsr) {
                                auto* vsrInput = vsrDirect ? captureTexture.Get() : original->texture.Get();
                                checkError(superResolution.Evaluate(g.context.Get(), vsrInput, width, height,
                                           width, height, options.vsr, directVsrOutput ? original->texture.Get() : nullptr),
                                           "Apply RTX Super Resolution to original frame");
                                if (!directVsrOutput) presenter.draw(superResolution.View(), original->target.Get(), bounds);
                            }
#endif
                            const auto completed = inferenceDone.fence->GetCompletedValue();
                            const auto bridge = std::find_if(bridges.begin(), bridges.end(), [completed](const TextureSlot& slot) {
                                return slot.cudaDone <= completed;
                            });
                            const bool ingest = generating && bridge != bridges.end();
                            if (ingest) g.context->CopyResource(bridge->texture.Get(), original->texture.Get());
                            submitGraphics(*original);
                            g.context->Flush(); // Submit the producer fence before CUDA waits on it.
                            leases.push_back({std::move(frame), original->graphicsDone});
                            if (ingest) {
                                drawDone.wait(model.stream(), original->graphicsDone);
                                model.ingest(*bridge, imageIndex);
                                bridge->cudaDone = ++cudaSerial;
                                inferenceDone.signal(model.stream(), cudaSerial);
                            } else if (generating) {
                                previous = 0;
                                ++count.missed;
                                ++count.bridgeMisses;
                            }
                            original->queued = true;
                            const double gap = stamp - previous;
                            if (ingest && previous && gap > 0 && gap < .070) {
                                model.pair(imageIndex ^ 1, imageIndex);
                                const auto previousTick = std::llround(previous / period);
                                const double oldestUseful = now() - delay;
                                // A valid pair spans under 70 ms, at at most 240 Hz.
                                std::array<double, 18> times{};
                                size_t candidateCount = 0;
                                for (auto i = previousTick + 1; i < tick; ++i) {
                                    const double time = i * period;
                                    if (time <= previous || time >= stamp || time <= lastQueued) continue;
                                    if (time < oldestUseful) { ++count.missed; continue; }
                                    times[candidateCount++] = time;
                                }
                                size_t admitted = candidateCount;
                                if (showBadge && options.vsr == 4 && candidateCount) {
                                    const auto done = inferenceDone.fence->GetCompletedValue();
                                    const auto outstanding = static_cast<size_t>(std::count_if(
                                        slots.begin() + originalSlots, slots.end(), [done](const TextureSlot& slot) {
                                            return slot.cudaDone > done;
                                        }));
                                    // Allow a pair's worth of overlap, then stop adding work to the backlog.
                                    const auto overlap = size_t(std::max(1L, std::lround(gap * planned) - 1));
                                    admitted -= std::min(admitted, outstanding > overlap ? outstanding - overlap : 0);
                                    count.missed += unsigned(candidateCount - admitted);
                                }
                                for (size_t j = 0; j < admitted; ++j) {
                                    const double time = times[(2 * j + 1) * candidateCount / (2 * admitted)];
                                    const float t = float((time - previous) / gap);
                                    if (t <= 0.f || t >= 1.f) continue;
                                    auto* generated = freeSlot(true);
                                    if (!generated) { ++count.missed; continue; }
                                    model.generate(t);
                                    model.gather(*generated);
                                    generated->cudaDone = ++cudaSerial;
                                    inferenceDone.signal(model.stream(), cudaSerial);
                                    queue(*generated, time);
                                    ++count.generated;
                                }
                            }
                            queue(*original, std::max(lastQueued, freshInput ? stamp : tick * period), stamp);
                            ++count.originals;
                            if (ingest) imageIndex ^= 1;
                            previous = ingest ? stamp : 0;
                            lastAccepted = stamp;
                        } else {
                            ++count.missed;
                            ++count.originalPoolMisses;
                        }
                    }
                }
            }
            Sleep(1);
        }
        g.context->Flush();
    }
};

enum Control { sourceList = 100, refreshButton, targetList, modeList, startButton, fullButton, vsrList, hdrCheck, resolutionList };
constexpr wchar_t mainClass[] = L"RtxNativeMain";
constexpr wchar_t canvasClass[] = L"RtxNativeCanvas";
constexpr wchar_t title[] = L"RTX Video Frames";
constexpr COLORREF windowPaper = RGB(248, 250, 252);
constexpr COLORREF white = RGB(255, 255, 255);
constexpr COLORREF lineColor = RGB(218, 225, 233);
constexpr COLORREF inkColor = RGB(25, 37, 55);
constexpr COLORREF dimColor = RGB(86, 103, 123);
constexpr COLORREF accent = RGB(20, 105, 90);

int dip(int pixels, UINT dpi) { return MulDiv(pixels, int(dpi), 96); }

void fillRound(HDC dc, RECT rect, COLORREF fill, COLORREF edge, int radius) {
    const auto brush = CreateSolidBrush(fill);
    const auto pen = CreatePen(PS_SOLID, 1, edge);
    const auto oldBrush = SelectObject(dc, brush);
    const auto oldPen = SelectObject(dc, pen);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);
}

void drawText(HDC dc, const wchar_t* text, RECT rect, HFONT font, COLORREF color, UINT flags) {
    const auto old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, text, -1, &rect, flags | DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER);
    SelectObject(dc, old);
}

struct App {
    HINSTANCE instance;
    HWND window{}, canvas{}, source{}, refresh{}, target{}, mode{}, start{}, fullscreen{}, status{}, vsr{}, hdr{}, resolution{};
    std::vector<HWND> sources;
    std::unique_ptr<Playback> playback;
    std::filesystem::path runtime;
    Options options;
    bool full{}, closing{}, failed{};
    std::optional<PreviewRates> sample;
    HBRUSH paper = CreateSolidBrush(windowPaper);
    HFONT body{}, label{}, heading{}, figures{};
    UINT dpi = 96;
    HWND mouseTarget{};
    WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
    LONG_PTR windowedExStyle{};

    ~App() {
        for (const auto font : {body, label, heading, figures}) if (font) DeleteObject(font);
        DeleteObject(paper);
    }

    int u(int pixels) const { return dip(pixels, dpi); }
    void updateFonts() {
        const auto makeFont = [this](int pixels, int weight) {
            return CreateFontW(-u(pixels), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
        };
        const auto oldFonts = {body, label, heading, figures};
        body = makeFont(13, FW_NORMAL);
        label = makeFont(12, FW_SEMIBOLD);
        heading = makeFont(27, FW_BOLD);
        figures = makeFont(22, FW_SEMIBOLD);
        for (const auto child : {source, refresh, target, mode, start, fullscreen, status, vsr, hdr, resolution})
            if (child) SendMessageW(child, WM_SETFONT, WPARAM(body), TRUE);
        for (const auto font : oldFonts) if (font) DeleteObject(font);
        for (const auto combo : {source, target, mode, vsr, resolution}) {
            if (!combo) continue;
            SendMessageW(combo, CB_SETITEMHEIGHT, WPARAM(-1), LPARAM(u(29)));
            SendMessageW(combo, CB_SETITEMHEIGHT, 0, LPARAM(u(32)));
        }
    }

    HWND control(const wchar_t* type, const wchar_t* text, DWORD style, int id = 0) {
        auto child = CreateWindowExW(0, type, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0,
                                     window, reinterpret_cast<HMENU>(INT_PTR(id)), instance, nullptr);
        if (!child) throw std::runtime_error("Create native window control");
        return child;
    }
    void create() {
        source = control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, sourceList);
        refresh = control(L"BUTTON", L"刷新窗口", BS_OWNERDRAW | WS_TABSTOP, refreshButton);
        target = control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, targetList);
        mode = control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, modeList);
        start = control(L"BUTTON", L"开始预览", BS_OWNERDRAW | WS_TABSTOP, startButton);
        fullscreen = control(L"BUTTON", L"全屏  F11", BS_OWNERDRAW | WS_TABSTOP, fullButton);
        vsr = control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, vsrList);
        resolution = control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, resolutionList);
        hdr = control(L"BUTTON", L"RTX HDR", BS_AUTOCHECKBOX | WS_TABSTOP, hdrCheck);
        status = control(L"STATIC", L"F8 对照原帧  ·  F11 全屏", SS_CENTERIMAGE | SS_ENDELLIPSIS);
        canvas = control(canvasClass, L"", WS_CLIPSIBLINGS);
        SetWindowSubclass(canvas, canvasProc, 1, reinterpret_cast<DWORD_PTR>(this));
        for (const auto button : {start, fullscreen, refresh})
            SetWindowSubclass(button, buttonProc, 1, reinterpret_cast<DWORD_PTR>(this));
        dpi = GetDpiForWindow(window);
        updateFonts();
        for (const auto* value : {L"240 FPS", L"120 FPS"}) SendMessageW(target, CB_ADDSTRING, 0, LPARAM(value));
        for (const auto* value : {L"画质优先 · Medium", L"帧率优先 · Low"}) SendMessageW(mode, CB_ADDSTRING, 0, LPARAM(value));
        for (const auto* value : {L"关闭", L"1 档", L"2 档", L"3 档", L"4 档"})
            SendMessageW(vsr, CB_ADDSTRING, 0, LPARAM(value));
        for (const auto& size : resolutions) SendMessageW(resolution, CB_ADDSTRING, 0, LPARAM(size.label));
        SendMessageW(target, CB_SETCURSEL, options.target != 240, 0);
        SendMessageW(mode, CB_SETCURSEL, options.mode == 0, 0);
        SendMessageW(vsr, CB_SETCURSEL, options.vsr, 0);
        SendMessageW(resolution, CB_SETCURSEL, options.resolution, 0);
        SendMessageW(hdr, BM_SETCHECK, options.hdr ? BST_CHECKED : BST_UNCHECKED, 0);
#ifdef RTX_FRAMES_ONLY
        EnableWindow(vsr, FALSE);
        EnableWindow(hdr, FALSE);
#endif
        populate();
        layout();
    }
    void populate() {
        const auto selected = SendMessageW(source, CB_GETCURSEL, 0, 0);
        const HWND prior = selected >= 0 && size_t(selected) < sources.size() ? sources[size_t(selected)] : nullptr;
        sources.clear();
        SendMessageW(source, CB_RESETCONTENT, 0, 0);
        int preferred = -1;
        struct Listing { App* app; HWND prior; int* preferred; } listing{this, prior, &preferred};
        EnumWindows([](HWND hwnd, LPARAM opaque) -> BOOL {
            const auto& data = *reinterpret_cast<Listing*>(opaque);
            if (hwnd == data.app->window || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
            DWORD cloaked{};
            DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
            if (cloaked || (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
            wchar_t text[512];
            if (!GetWindowTextW(hwnd, text, static_cast<int>(std::size(text)))) return TRUE;
            const std::wstring_view label(text);
            if (label.find(title) == 0 || label.find(L"RTX 视频插帧") == 0) return TRUE;
            if (hwnd == data.prior || hwnd == data.app->options.sourceHandle ||
                (!data.app->options.source.empty() && label.find(data.app->options.source) != std::wstring_view::npos) ||
                (!data.prior && data.app->options.source.empty() && !data.app->options.sourceHandle &&
                 (label == L"douyin" || label == L"抖音")))
                *data.preferred = int(data.app->sources.size());
            data.app->sources.push_back(hwnd);
            SendMessageW(data.app->source, CB_ADDSTRING, 0, LPARAM(text));
            return TRUE;
        }, reinterpret_cast<LPARAM>(&listing));
        if (!sources.empty() && (preferred >= 0 || options.source.empty()))
            SendMessageW(source, CB_SETCURSEL, WPARAM(std::max(0, preferred)), 0);
    }
    void layout() {
        if (!canvas) return;
        RECT client{};
        GetClientRect(window, &client);
        const int w = client.right, h = client.bottom;
        for (const auto item : {source, refresh, target, mode, start, fullscreen, status, vsr, hdr, resolution}) {
            const bool visible = (GetWindowLongPtrW(item, GWL_STYLE) & WS_VISIBLE) != 0;
            if (visible == full) ShowWindow(item, full ? SW_HIDE : SW_SHOWNA);
        }
        if (full) {
            MoveWindow(canvas, 0, 0, w, h, TRUE);
        } else {
            MoveWindow(start, w - u(148), u(25), u(124), u(36), TRUE);
            MoveWindow(fullscreen, w - u(258), u(25), u(100), u(36), TRUE);
            MoveWindow(source, u(40), u(106), std::max(u(80), w - u(178)), u(250), TRUE);
            MoveWindow(refresh, w - u(128), u(106), u(88), u(35), TRUE);
            MoveWindow(target, u(40), u(168), u(96), u(144), TRUE);
            MoveWindow(mode, u(152), u(168), u(158), u(144), TRUE);
            MoveWindow(resolution, u(326), u(168), u(146), u(214), TRUE);
            MoveWindow(vsr, u(488), u(168), u(81), u(214), TRUE);
            MoveWindow(hdr, u(585), u(170), u(85), u(30), TRUE);
            MoveWindow(canvas, u(25), u(231), std::max(1, w - u(50)), std::max(1, h - u(352)), TRUE);
            MoveWindow(status, u(28), h - u(37), std::max(1, w - u(56)), u(25), TRUE);
        }
        InvalidateRect(window, nullptr, FALSE);
    }
    void paint() {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(window, &paint);
        RECT area{};
        GetClientRect(window, &area);
        FillRect(dc, &paint.rcPaint, paper);
        if (!full) {
            drawText(dc, title, {u(24), u(12), area.right - u(270), u(52)}, heading, inkColor, DT_LEFT | DT_END_ELLIPSIS);
            drawText(dc, L"C++ 原生预览", {u(25), u(50), area.right - u(270), u(72)}, body, dimColor, DT_LEFT);
            fillRound(dc, {u(24), u(76), area.right - u(24), u(214)}, white, lineColor, u(18));
            drawText(dc, L"来源窗口", {u(40), u(81), u(149), u(104)}, label, dimColor, DT_LEFT);
            drawText(dc, L"目标帧率", {u(40), u(142), u(142), u(166)}, label, dimColor, DT_LEFT);
            drawText(dc, L"插帧画质", {u(152), u(142), u(310), u(166)}, label, dimColor, DT_LEFT);
            drawText(dc, L"处理分辨率", {u(326), u(142), u(472), u(166)}, label, dimColor, DT_LEFT);
            drawText(dc, L"RTX 超分", {u(488), u(142), u(569), u(166)}, label, dimColor, DT_LEFT);
            const int previewBottom = area.bottom - u(121);
            fillRound(dc, {u(24), u(230), area.right - u(24), previewBottom + u(1)}, RGB(14, 22, 33), lineColor, u(12));

            const wchar_t* names[]{L"原始帧率", L"预览帧率", L"生成帧率"};
            const int readings[]{sample ? sample->source : -1, sample ? sample->preview : -1, sample ? sample->generated : -1};
            const int available = area.right - u(48), gap = u(10);
            const int top = area.bottom - u(109), bottom = area.bottom - u(43);
            for (int i = 0; i < 3; ++i) {
                const int x = u(24) + (available + gap) * i / 3;
                const int end = u(24) + (available + gap) * (i + 1) / 3 - gap;
                const COLORREF background = i == 1 ? RGB(232, 246, 240) : white;
                fillRound(dc, {x, top, end, bottom}, background, i == 1 ? RGB(192, 226, 211) : lineColor, u(16));
                drawText(dc, names[i], {x + u(14), top + u(7), end - u(12), top + u(26)}, label, dimColor, DT_LEFT);
                const auto rateText = readings[i] < 0 ? std::wstring(L"—") : std::to_wstring(readings[i]);
                drawText(dc, rateText.c_str(), {x + u(14), top + u(26), end - u(44), bottom - u(5)}, figures,
                         i == 1 ? accent : inkColor, DT_LEFT | DT_END_ELLIPSIS);
                drawText(dc, L"FPS", {end - u(50), top + u(31), end - u(13), bottom - u(5)}, label, dimColor, DT_RIGHT);
            }
        }
        EndPaint(window, &paint);
    }
    void buttonDraw(const DRAWITEMSTRUCT& item) {
        const bool disabled = item.itemState & ODS_DISABLED, down = item.itemState & ODS_SELECTED;
        const bool primary = item.CtlID == startButton;
        const bool live = primary && playback != nullptr;
        const bool hot = !!GetPropW(item.hwndItem, L"Hover");
        const COLORREF quiet = down ? RGB(228, 235, 242) : hot ? RGB(238, 244, 249) : white;
        const COLORREF active = down ? RGB(12, 74, 64) : hot ? RGB(18, 91, 79) : accent;
        COLORREF fill = primary && !live ? active : quiet;
        COLORREF text = primary && !live ? white : inkColor;
        if (disabled) { fill = RGB(239, 243, 247); text = RGB(123, 138, 155); }
        FillRect(item.hDC, &item.rcItem, paper);
        fillRound(item.hDC, item.rcItem, fill, primary && !disabled && !live ? fill : lineColor, u(15));
        const wchar_t* caption = primary ? (live ? L"停止预览" : L"开始预览") :
                                  item.CtlID == fullButton ? L"全屏  F11" : L"刷新窗口";
        drawText(item.hDC, caption, item.rcItem, label, text, DT_CENTER);
        if ((item.itemState & ODS_FOCUS) && !disabled) {
            RECT focus = item.rcItem;
            InflateRect(&focus, -u(5), -u(5));
            DrawFocusRect(item.hDC, &focus);
        }
    }
    static LRESULT CALLBACK buttonProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
        if (msg == WM_MOUSEMOVE && !GetPropW(hwnd, L"Hover")) {
            TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
            SetPropW(hwnd, L"Hover", reinterpret_cast<HANDLE>(1));
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (msg == WM_MOUSELEAVE || msg == WM_NCDESTROY) {
            RemovePropW(hwnd, L"Hover");
            if (msg == WM_MOUSELEAVE) InvalidateRect(hwnd, nullptr, FALSE);
        }
        return DefSubclassProc(hwnd, msg, w, l);
    }
    void toggleFullscreen() {
        full = !full;
        auto style = GetWindowLongPtrW(window, GWL_STYLE);
        if (full) {
            GetWindowPlacement(window, &placement);
            MONITORINFO monitor{sizeof(MONITORINFO)};
            GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
            windowedExStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
            // Some Chromium-based players stop drawing behind a regular fullscreen window.
            SetWindowLongPtrW(window, GWL_EXSTYLE, (windowedExStyle & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW);
            SetWindowLongPtrW(window, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            const auto& rect = monitor.rcMonitor;
            SetWindowPos(window, HWND_TOP, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        } else {
            SetWindowLongPtrW(window, GWL_EXSTYLE, windowedExStyle);
            SetWindowLongPtrW(window, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPlacement(window, &placement);
            SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        }
        layout();
        if (playback) playback->fullscreen = full;
    }
    void toggle() {
        if (playback) {
            playback->stop = true;
            EnableWindow(start, FALSE);
            return;
        }
        const auto selected = SendMessageW(source, CB_GETCURSEL, 0, 0);
        if (options.sourceHandle ? !IsWindow(options.sourceHandle) :
            (selected < 0 || size_t(selected) >= sources.size() || !IsWindow(sources[size_t(selected)]))) {
            SetWindowTextW(status, L"请先打开视频播放器，然后刷新窗口列表。");
            if (options.seconds) { failed = true; DestroyWindow(window); }
            return;
        }
        const HWND input = options.sourceHandle ? options.sourceHandle : sources[size_t(selected)];
        loadRuntime(runtime);
        options.target = SendMessageW(target, CB_GETCURSEL, 0, 0) == 0 ? 240 : 120;
        options.mode = SendMessageW(mode, CB_GETCURSEL, 0, 0) == 0 ? 1 : 0;
        options.vsr = unsigned(SendMessageW(vsr, CB_GETCURSEL, 0, 0));
        const auto size = SendMessageW(resolution, CB_GETCURSEL, 0, 0);
        options.resolution = size >= 0 && size_t(size) < std::size(resolutions) ? unsigned(size) : 0;
        options.hdr = SendMessageW(hdr, BM_GETCHECK, 0, 0) == BST_CHECKED;
        options.fullscreen = full;
        failed = false;
        sample.reset();
        SetWindowTextW(start, L"停止预览");
        SetWindowTextW(status, L"正在启动原生捕获…");
        for (const auto item : {source, refresh, target, mode, vsr, hdr, resolution}) EnableWindow(item, FALSE);
        playback = std::make_unique<Playback>(window, input, canvas, options);
        InvalidateRect(start, nullptr, FALSE);
        InvalidateRect(canvas, nullptr, TRUE);
        InvalidateRect(window, nullptr, FALSE);
    }
    static LRESULT CALLBACK canvasProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
        const auto app = reinterpret_cast<App*>(data);
        if ((!app->playback || !app->sample) && msg == WM_PAINT) {
            PAINTSTRUCT state{};
            const HDC dc = BeginPaint(hwnd, &state);
            RECT box{};
            GetClientRect(hwnd, &box);
            const auto brush = CreateSolidBrush(RGB(18, 27, 41));
            FillRect(dc, &box, brush);
            DeleteObject(brush);
            const int cx = box.right / 2, cy = box.bottom / 2;
            const int radius = app->u(27);
            fillRound(dc, {cx - radius, cy - app->u(70), cx + radius, cy - app->u(16)},
                      RGB(33, 52, 68), RGB(63, 87, 103), app->u(20));
            POINT icon[]{{cx - app->u(4), cy - app->u(52)}, {cx - app->u(4), cy - app->u(34)}, {cx + app->u(10), cy - app->u(43)}};
            const auto triangle = CreateSolidBrush(RGB(157, 224, 204));
            const auto oldBrush = SelectObject(dc, triangle);
            const auto oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
            Polygon(dc, icon, int(std::size(icon)));
            SelectObject(dc, oldPen);
            SelectObject(dc, oldBrush);
            DeleteObject(triangle);
            drawText(dc, app->playback ? L"正在启动预览" : L"等待预览", {0, cy - app->u(4), box.right, cy + app->u(27)},
                     app->figures, RGB(239, 245, 251), DT_CENTER);
            drawText(dc, app->playback ? L"正在等待来源画面" : L"选择播放窗口后，点击「开始预览」",
                     {0, cy + app->u(31), box.right, cy + app->u(55)},
                     app->body, RGB(172, 188, 206), DT_CENTER | DT_END_ELLIPSIS);
            EndPaint(hwnd, &state);
            return 0;
        }
        if (app->full && app->playback && (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_MOUSEWHEEL || msg == WM_MOUSEMOVE)) {
            const HWND source = app->playback->source;
            if (IsWindow(source) && (msg != WM_MOUSEMOVE || app->mouseTarget)) {
                RECT image{}, original{};
                GetClientRect(hwnd, &image);
                if (FAILED(DwmGetWindowAttribute(source, DWMWA_EXTENDED_FRAME_BOUNDS, &original, sizeof original)))
                    GetWindowRect(source, &original);
                const auto width = original.right - original.left, height = original.bottom - original.top;
                if (width <= 0 || height <= 0) return 0;
                const double scale = std::min(double(image.right) / width, double(image.bottom) / height);
                POINT pos{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                if (msg == WM_MOUSEWHEEL) ScreenToClient(hwnd, &pos);
                const double x = (pos.x - (image.right - width * scale) / 2) / scale;
                const double y = (pos.y - (image.bottom - height * scale) / 2) / scale;
                const bool onBadge = pos.x >= rateBadgeMargin && pos.y >= rateBadgeMargin &&
                                     pos.x < rateBadgeWidth + rateBadgeMargin && pos.y < rateBadgeHeight + rateBadgeMargin;
                if (!app->mouseTarget && (x < 0 || y < 0 || x >= width || y >= height || onBadge)) return 0;
                POINT to{original.left + LONG(x), original.top + LONG(y)};
                HWND destination = app->mouseTarget;
                if (!destination) {
                    destination = source;
                    for (;;) {
                        POINT client = to;
                        ScreenToClient(destination, &client);
                        HWND child = ChildWindowFromPointEx(destination, client, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
                        if (!child || child == destination) break;
                        destination = child;
                    }
                }
                if (msg != WM_MOUSEWHEEL) ScreenToClient(destination, &to);
                const double inputTime = now();
                if (PostMessageW(destination, msg, w, MAKELPARAM(to.x, to.y)) && msg != WM_LBUTTONDOWN)
                    app->playback->lastInteraction.store(inputTime, std::memory_order_relaxed);
                if (msg == WM_LBUTTONDOWN) { app->mouseTarget = destination; SetCapture(hwnd); }
                if (msg == WM_LBUTTONUP) { app->mouseTarget = nullptr; ReleaseCapture(); }
                return 0;
            }
        }
        if (msg == WM_CAPTURECHANGED) app->mouseTarget = nullptr;
        return DefSubclassProc(hwnd, msg, w, l);
    }
    LRESULT message(UINT msg, WPARAM w, LPARAM l) {
        switch (msg) {
        case WM_CREATE: create(); return 0;
        case WM_SIZE: layout(); return 0;
        case WM_DPICHANGED: {
            dpi = HIWORD(w);
            updateFonts();
            if (!full) {
                const auto& suggested = *reinterpret_cast<const RECT*>(l);
                SetWindowPos(window, nullptr, suggested.left, suggested.top, suggested.right - suggested.left,
                             suggested.bottom - suggested.top, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            layout();
            return 0;
        }
        case WM_PAINT: paint(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_DRAWITEM: buttonDraw(*reinterpret_cast<DRAWITEMSTRUCT*>(l)); return TRUE;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            const auto dc = reinterpret_cast<HDC>(w);
            SetTextColor(dc, dimColor);
            SetBkMode(dc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(paper);
        }
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize = {u(720), u(535)};
            return 0;
        case WM_COMMAND:
            switch (LOWORD(w)) {
            case refreshButton: populate(); break;
            case startButton: toggle(); break;
            case fullButton: toggleFullscreen(); break;
            }
            return 0;
        case errorMessage:
        case statusMessage:
            if (playback) {
                std::wstring notice;
                { std::lock_guard<std::mutex> lock(playback->noticeMutex); notice = playback->notice; sample = playback->rates; }
                SetWindowTextW(status, notice.c_str());
                if (!full) {
                    RECT footer{};
                    GetClientRect(window, &footer);
                    footer.top = footer.bottom - u(116);
                    InvalidateRect(window, &footer, FALSE);
                }
                if (msg == errorMessage) {
                    failed = true;
                    if (!options.seconds && !closing) MessageBoxW(window, notice.c_str(), title, MB_OK | MB_ICONERROR);
                    if (options.seconds && !options.log.empty()) {
                        std::ofstream report(options.log, std::ios::app);
                        const int length = WideCharToMultiByte(CP_UTF8, 0, notice.c_str(), -1, nullptr, 0, nullptr, nullptr);
                        if (length > 0) {
                            std::string message(size_t(length), '\0');
                            WideCharToMultiByte(CP_UTF8, 0, notice.c_str(), -1, message.data(), length, nullptr, nullptr);
                            report << "ERROR " << message.c_str() << '\n';
                        }
                    }
                }
            }
            return 0;
        case doneMessage:
            playback.reset();
            sample.reset();
            if (closing || options.seconds) { DestroyWindow(window); return 0; }
            for (const auto item : {source, refresh, target, mode, start, vsr, hdr, resolution}) EnableWindow(item, TRUE);
#ifdef RTX_FRAMES_ONLY
            EnableWindow(vsr, FALSE);
            EnableWindow(hdr, FALSE);
#endif
            SetWindowTextW(start, L"开始预览");
            if (!failed) SetWindowTextW(status, L"预览已结束。");
            InvalidateRect(canvas, nullptr, TRUE);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        case WM_CLOSE:
            if (playback) { closing = true; playback->stop = true; }
            else DestroyWindow(window);
            return 0;
        case WM_DESTROY: PostQuitMessage(failed ? 1 : 0); return 0;
        }
        return DefWindowProcW(window, msg, w, l);
    }
};

LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        app->window = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (app) {
        try { return app->message(msg, w, l); }
        catch (const std::exception& e) {
            MessageBoxW(hwnd, widen(e.what()).c_str(), title, MB_ICONERROR);
            return msg == WM_CREATE ? -1 : 0;
        }
    }
    return DefWindowProcW(hwnd, msg, w, l);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) try {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    timeBeginPeriod(1);
    App app{instance};
    wchar_t exe[32768];
    GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    app.runtime = std::filesystem::path(exe).parent_path() / L"nvidia-runtime";
    app.options.features = std::filesystem::path(exe).parent_path() / L"rtx-video-runtime";
    int argc = 0;
    const auto args = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; args && i < argc; ++i) {
        const std::wstring_view key(args[i]);
        if (key == L"--fullscreen") app.options.fullscreen = true;
        else if (key == L"--original-only") app.options.originalOnly = true;
        else if (key == L"--low") app.options.mode = 0;
        else if (key == L"--120") app.options.target = 120;
        else if (key == L"--hdr") app.options.hdr = true;
        else if (i + 1 < argc && key == L"--vsr") app.options.vsr = std::min(4ul, std::stoul(args[++i]));
        else if (i + 1 < argc && key == L"--resolution") app.options.resolution = unsigned(std::min<size_t>(std::stoul(args[++i]), std::size(resolutions) - 1));
        else if (i + 1 < argc && key == L"--features") app.options.features = std::filesystem::absolute(args[++i]);
        else if (i + 1 < argc && key == L"--runtime") app.runtime = std::filesystem::absolute(args[++i]);
        else if (i + 1 < argc && key == L"--source") app.options.source = args[++i];
        else if (i + 1 < argc && key == L"--source-hwnd") app.options.sourceHandle = reinterpret_cast<HWND>(std::stoull(args[++i], nullptr, 0));
        else if (i + 1 < argc && key == L"--seconds") app.options.seconds = std::stoul(args[++i]);
        else if (i + 1 < argc && key == L"--log") app.options.log = args[++i];
    }
    if (args) LocalFree(args);
#ifdef RTX_FRAMES_ONLY
    if (app.options.vsr || app.options.hdr)
        throw std::runtime_error("此版本只提供插帧。RTX 超分和 HDR 需要使用 RTX Video SDK 构建的版本。");
#endif
    WNDCLASSW canvas{};
    canvas.hInstance = instance;
    canvas.lpfnWndProc = DefWindowProcW;
    canvas.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    canvas.lpszClassName = canvasClass;
    canvas.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    RegisterClassW(&canvas);
    WNDCLASSW main = canvas;
    main.lpfnWndProc = windowProc;
    main.lpszClassName = mainClass;
    main.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    main.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassW(&main);
    const UINT startupDpi = GetDpiForSystem();
    HWND window = CreateWindowExW(0, mainClass, title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                                  CW_USEDEFAULT, dip(980, startupDpi), dip(730, startupDpi), nullptr, nullptr, instance, &app);
    if (!window) throw std::runtime_error("Create main window");
    ShowWindow(window, show);
    if (app.options.fullscreen) app.toggleFullscreen();
    if (!app.options.source.empty() || app.options.sourceHandle) app.toggle();
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_F11) {
            if (!(msg.lParam & (1ll << 30))) app.toggleFullscreen();
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && app.full) { app.toggleFullscreen(); continue; }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_F8 && app.playback) {
            if (!(msg.lParam & (1ll << 30))) app.playback->interpolate = !app.playback->interpolate.load();
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    timeEndPeriod(1);
    return int(msg.wParam);
} catch (const std::exception& e) {
    MessageBoxW(nullptr, widen(e.what()).c_str(), title, MB_OK | MB_ICONERROR);
    return 1;
}
