#include <windows.h>
#include <d3d12.h>
#include <cstdio>

int main() {
    wchar_t diagnosticFeatureLevel[2]{};
    const bool diagnosticFeatureLevelEnabled =
        GetEnvironmentVariableW(L"D3D12ON11_DIAGNOSTIC_FEATURE_LEVEL",
            diagnosticFeatureLevel, ARRAYSIZE(diagnosticFeatureLevel)) == 1 &&
        diagnosticFeatureLevel[0] == L'1';

    ID3D12Device* device = nullptr;
    HRESULT result = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0,
        __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
    if (FAILED(result) || !device) {
        std::fprintf(stderr, "D3D12CreateDevice at 11_0 failed: 0x%08lx\n", result);
        return 1;
    }

    const D3D_FEATURE_LEVEL requested[] = {
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D12_FEATURE_DATA_FEATURE_LEVELS featureLevels{
        ARRAYSIZE(requested), requested, D3D_FEATURE_LEVEL_9_1
    };
    result = device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS,
        &featureLevels, sizeof(featureLevels));
    if (FAILED(result) ||
        (diagnosticFeatureLevelEnabled
            ? featureLevels.MaxSupportedFeatureLevel != D3D_FEATURE_LEVEL_12_0
            : featureLevels.MaxSupportedFeatureLevel < D3D_FEATURE_LEVEL_11_0 ||
                featureLevels.MaxSupportedFeatureLevel > D3D_FEATURE_LEVEL_11_1)) {
        std::fprintf(stderr, "Unexpected reported feature level: 0x%08lx / 0x%x\n",
            result, featureLevels.MaxSupportedFeatureLevel);
        device->Release();
        return 2;
    }
    device->Release();

    ID3D12Device* featureLevel12Device = nullptr;
    result = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0,
        __uuidof(ID3D12Device), reinterpret_cast<void**>(&featureLevel12Device));
    if (diagnosticFeatureLevelEnabled
            ? FAILED(result) || !featureLevel12Device
            : result != DXGI_ERROR_UNSUPPORTED || featureLevel12Device) {
        std::fprintf(stderr, "Unexpected D3D12 feature level 12_0 creation result: 0x%08lx\n",
            result);
        if (featureLevel12Device) featureLevel12Device->Release();
        return 3;
    }
    if (featureLevel12Device) featureLevel12Device->Release();
    return 0;
}
