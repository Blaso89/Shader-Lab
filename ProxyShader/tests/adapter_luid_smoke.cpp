#include <d3d12.h>

#include <cstdio>

int main() {
    ID3D12Device* device = nullptr;
    const HRESULT result = D3D12CreateDevice(
        nullptr,
        D3D_FEATURE_LEVEL_11_0,
        __uuidof(ID3D12Device),
        reinterpret_cast<void**>(&device));
    if (FAILED(result) || !device) {
        std::fprintf(stderr, "D3D12CreateDevice failed: 0x%08lx\n", result);
        if (device) device->Release();
        return 1;
    }

    const LUID luid = device->GetAdapterLuid();
    device->Release();
    if (luid.HighPart == 0 && luid.LowPart == 0) {
        std::fprintf(stderr, "GetAdapterLuid returned zero for the default adapter\n");
        return 2;
    }

    return 0;
}
