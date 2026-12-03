#pragma once

#include <d3d11.h>
#include <nvsdk_ngx_helpers.h>

class RtxNgxSession {
public:
    HRESULT Initialize(ID3D11Device* device, const wchar_t* featurePath, const wchar_t* cachePath) {
        if (device_) return S_OK;
        const wchar_t* paths[] = {featurePath};
        NVSDK_NGX_FeatureCommonInfo info{};
        info.PathListInfo = {paths, 1};
        const auto result = NVSDK_NGX_D3D11_Init(0, cachePath, device, &info);
        if (NVSDK_NGX_FAILED(result)) return HRESULT(result);
        device_ = device;
        return S_OK;
    }

    void Close() {
        if (device_) NVSDK_NGX_D3D11_Shutdown1(device_);
        device_ = nullptr;
    }

private:
    ID3D11Device* device_ = nullptr;
};

class RtxNgxFeature {
public:
    HRESULT Create(ID3D11DeviceContext* context, NVSDK_NGX_Feature type, const char* capability) {
        if (handle) return S_OK;
        auto result = NVSDK_NGX_D3D11_GetCapabilityParameters(&parameters);
        if (NVSDK_NGX_FAILED(result)) {
            Close();
            return HRESULT(result);
        }
        int available = 0;
        result = parameters->Get(capability, &available);
        if (NVSDK_NGX_SUCCEED(result)) {
            result = available ? NVSDK_NGX_D3D11_CreateFeature(context, type, parameters, &handle)
                               : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
        }
        if (NVSDK_NGX_FAILED(result)) {
            Close();
            return HRESULT(result);
        }
        return S_OK;
    }

    void Close() {
        if (handle) NVSDK_NGX_D3D11_ReleaseFeature(handle);
        if (parameters) NVSDK_NGX_D3D11_DestroyParameters(parameters);
        handle = nullptr;
        parameters = nullptr;
    }

    NVSDK_NGX_Parameter* parameters = nullptr;
    NVSDK_NGX_Handle* handle = nullptr;
};
