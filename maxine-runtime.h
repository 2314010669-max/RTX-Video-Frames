#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>
#include <cuda_runtime_api.h>
#include <nvTransferD3D11.h>
#include <nvVideoEffects.h>

extern "C" cudaError_t CUDARTAPI cudaD3D11GetDevice(int*, IDXGIAdapter*);

inline HMODULE imageLib{}, effectsLib{}, cudaLib{};

template<class Selector> Selector symbol(HMODULE dll, const char* name) {
    const auto address = GetProcAddress(dll, name);
    if (!address) throw std::runtime_error(std::string("Missing runtime function: ") + name);
    return reinterpret_cast<Selector>(address);
}

#define IMAGE(api) symbol<decltype(&api)>(imageLib, #api)
#define VFX(api) symbol<decltype(&api)>(effectsLib, #api)
#define CUDA(api) symbol<decltype(&api)>(cudaLib, #api)

inline void checkError(int code, const char* action) {
    if (!code) return;
    char suffix[32];
    std::snprintf(suffix, sizeof suffix, " (0x%08X)", unsigned(code));
    throw std::runtime_error(std::string(action) + suffix);
}

inline void loadRuntime(const std::filesystem::path& folder) {
    if (effectsLib) return;
    const auto load = [&](const wchar_t* file) {
        const auto path = folder / file;
        const auto dll = LoadLibraryExW(path.c_str(), nullptr,
                                       LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!dll) checkError(int(HRESULT_FROM_WIN32(GetLastError())), "Load NVIDIA runtime DLL");
        return dll;
    };
    cudaLib = load(L"cudart64_12.dll");
    imageLib = load(L"NVCVImage.dll");
    const auto core = load(L"NVVideoEffects.dll");
    load(L"nvVFXVideoFrameGeneration.dll");
    unsigned version = 0;
    checkError(symbol<decltype(&NvVFX_GetVersion)>(core, "NvVFX_GetVersion")(&version), "NvVFX_GetVersion");
    if (version != 0x01030000) throw std::runtime_error("Maxine runtime 1.3.0 is required by this build");
    effectsLib = core;
}

// Older NVIDIA headers export these C++ constructors and inline convenience methods.
void NvCV_API NvCVImage_Dealloc(NvCVImage* image) { IMAGE(NvCVImage_Dealloc)(image); }
NvCV_Status NvCV_API NvCVImage_Alloc(NvCVImage* image, unsigned w, unsigned h, NvCVImage_PixelFormat format,
                                     NvCVImage_ComponentType type, unsigned layout, unsigned memory, unsigned alignment) {
    return IMAGE(NvCVImage_Alloc)(image, w, h, format, type, layout, memory, alignment);
}
void NvCV_API NvCVImage_InitView(NvCVImage* image, NvCVImage* full, int x, int y, unsigned w, unsigned h) {
    IMAGE(NvCVImage_InitView)(image, full, x, y, w, h);
}
NvCV_Status NvCV_API NvCVImage_Transfer(const NvCVImage* src, NvCVImage* dst, float scale, CUstream stream, NvCVImage* tmp) {
    return IMAGE(NvCVImage_Transfer)(src, dst, scale, stream, tmp);
}
NvCV_Status NvCV_API NvCVImage_TransferRect(const NvCVImage* src, const NvCVRect2i* rect, NvCVImage* dst,
                                            const NvCVPoint2i* point, float scale, CUstream stream, NvCVImage* tmp) {
    return IMAGE(NvCVImage_TransferRect)(src, rect, dst, point, scale, stream, tmp);
}
