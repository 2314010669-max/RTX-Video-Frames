#pragma once

#include <wrl/client.h>
#include <nvsdk_ngx_helpers_truehdr.h>
#include "rtx_ngx.h"

class RtxHdr {
public:
    HRESULT Initialize(RtxNgxSession& session, ID3D11Device* device, ID3D11DeviceContext* context,
                       const wchar_t* featurePath, const wchar_t* cachePath) {
        HRESULT hr = session.Initialize(device, featurePath, cachePath);
        if (FAILED(hr)) return hr;
        return feature_.Create(context, NVSDK_NGX_Feature_TrueHDR, NVSDK_NGX_Parameter_TrueHDR_Available);
    }

    void Close() {
        feature_.Close();
        view_.Reset();
        output_.Reset();
        width_ = height_ = 0;
    }

    HRESULT Evaluate(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* input,
                     UINT width, UINT height, UINT peakNits) {
        if (!feature_.handle) return E_UNEXPECTED;
        if (width_ != width || height_ != height) {
            D3D11_TEXTURE2D_DESC spec{};
            spec.Width = width;
            spec.Height = height;
            spec.MipLevels = spec.ArraySize = 1;
            spec.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            spec.SampleDesc.Count = 1;
            spec.Usage = D3D11_USAGE_DEFAULT;
            spec.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            HRESULT hr = device->CreateTexture2D(&spec, nullptr, &texture);
            if (FAILED(hr)) return hr;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
            hr = device->CreateShaderResourceView(texture.Get(), nullptr, &view);
            if (FAILED(hr)) return hr;
            output_ = std::move(texture);
            view_ = std::move(view);
            width_ = width;
            height_ = height;
        }
        NVSDK_NGX_D3D11_TRUEHDR_Eval_Params params{};
        params.pInput = input;
        params.pOutput = output_.Get();
        params.InputSubrectBR = params.OutputSubrectBR = {width, height};
        params.Contrast = params.Saturation = 100;
        params.MiddleGray = 50;
        params.MaxLuminance = peakNits;
        const auto result = NGX_D3D11_EVALUATE_TRUEHDR_EXT(context, feature_.handle, feature_.parameters, &params);
        return NVSDK_NGX_FAILED(result) ? HRESULT(result) : S_OK;
    }

    ID3D11ShaderResourceView* View() const { return view_.Get(); }

private:
    RtxNgxFeature feature_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view_;
    UINT width_ = 0, height_ = 0;
};
