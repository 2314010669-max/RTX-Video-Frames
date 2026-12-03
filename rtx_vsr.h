#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <nvsdk_ngx_helpers_vsr.h>
#include "rtx_ngx.h"

class RtxVsr {
public:
    HRESULT Initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                       const wchar_t* featurePath, const wchar_t* cachePath,
                       RtxNgxSession* sharedSession = nullptr) {
        if (feature_.handle) return S_OK;
        auto& session = sharedSession ? *sharedSession : ownedSession_;
        HRESULT hr = session.Initialize(device, featurePath, cachePath);
        if (FAILED(hr)) return hr;
        hr = feature_.Create(context, NVSDK_NGX_Feature_VSR, NVSDK_NGX_Parameter_VSR_Available);
        if (FAILED(hr)) {
            ownedSession_.Close();
            return hr;
        }
        device_ = device;
        return S_OK;
    }

    void Close() {
        feature_.Close();
        ownedSession_.Close();
        device_ = nullptr;
        view_.Reset();
        output_.Reset();
        width_ = height_ = 0;
    }

    HRESULT Evaluate(ID3D11DeviceContext* context, ID3D11Texture2D* input,
                     UINT sourceWidth, UINT sourceHeight, UINT width, UINT height, UINT quality,
                     ID3D11Texture2D* destination = nullptr) {
        if (!feature_.handle) return E_UNEXPECTED;
        if (!destination && (width_ != width || height_ != height)) {
            D3D11_TEXTURE2D_DESC spec{};
            spec.Width = width;
            spec.Height = height;
            spec.MipLevels = spec.ArraySize = 1;
            spec.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            spec.SampleDesc.Count = 1;
            spec.Usage = D3D11_USAGE_DEFAULT;
            spec.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            HRESULT hr = device_->CreateTexture2D(&spec, nullptr, &texture);
            if (FAILED(hr)) return hr;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
            hr = device_->CreateShaderResourceView(texture.Get(), nullptr, &view);
            if (FAILED(hr)) return hr;
            output_ = std::move(texture);
            view_ = std::move(view);
            width_ = width;
            height_ = height;
        }
        NVSDK_NGX_D3D11_VSR_Eval_Params params{};
        params.pInput = input;
        params.pOutput = destination ? destination : output_.Get();
        params.InputSubrectSize = {sourceWidth, sourceHeight};
        params.OutputSubrectSize = {width, height};
        params.QualityLevel = static_cast<NVSDK_NGX_VSR_QualityLevel>(quality);
        const auto result = NGX_D3D11_EVALUATE_VSR_EXT(context, feature_.handle, feature_.parameters, &params);
        return NVSDK_NGX_FAILED(result) ? HRESULT(result) : S_OK;
    }

    ID3D11ShaderResourceView* View() const { return view_.Get(); }
    ID3D11Texture2D* Texture() const { return output_.Get(); }

private:
    ID3D11Device* device_ = nullptr;
    RtxNgxSession ownedSession_;
    RtxNgxFeature feature_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view_;
    UINT width_ = 0, height_ = 0;
};
