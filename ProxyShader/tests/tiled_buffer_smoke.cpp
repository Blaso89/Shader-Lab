#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdio>

int main() {
    IDXGIFactory4* factory = nullptr;
    HRESULT result = CreateDXGIFactory1(__uuidof(IDXGIFactory4),
        reinterpret_cast<void**>(&factory));
    if (FAILED(result) || !factory) {
        std::fprintf(stderr, "CreateDXGIFactory1 failed: 0x%08lx\n", result);
        return 1;
    }

    for (UINT index = 0;; ++index) {
        IDXGIAdapter1* adapter = nullptr;
        result = factory->EnumAdapters1(index, &adapter);
        if (result == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(result) || !adapter) {
            std::fprintf(stderr, "EnumAdapters1(%u) failed: 0x%08lx\n", index, result);
            factory->Release();
            return 2;
        }

        ID3D12Device* device = nullptr;
        result = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0,
            __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
        if (FAILED(result) || !device) {
            adapter->Release();
            continue;
        }

        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        result = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
            &options, sizeof(options));
        if (FAILED(result)) {
            device->Release();
            adapter->Release();
            factory->Release();
            std::fprintf(stderr, "D3D12 options query failed: 0x%08lx\n", result);
            return 3;
        }
        if (options.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_1) {
            device->Release();
            adapter->Release();
            continue;
        }
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ID3D12Resource* resource = nullptr;
        result = device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&resource));
        if (FAILED(result) || !resource) {
            std::fprintf(stderr, "CreateReservedResource 64 KiB tiled buffer failed on adapter %u: 0x%08lx\n",
                index, result);
            device->Release();
            adapter->Release();
            factory->Release();
            return 4;
        }
        resource->Release();
        resource = nullptr;

        desc.Width = 2ull * 1024 * 1024 * 1024;
        result = device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&resource));
        if (FAILED(result) || !resource) {
            std::fprintf(stderr, "CreateReservedResource 2 GiB tiled buffer failed on adapter %u: 0x%08lx\n",
                index, result);
            device->Release();
            adapter->Release();
            factory->Release();
            return 4;
        }

        UINT tileCount = 0;
        D3D12_PACKED_MIP_INFO packedMips{};
        D3D12_TILE_SHAPE tileShape{};
        UINT subresourceCount = 1;
        D3D12_SUBRESOURCE_TILING tiling{};
        device->GetResourceTiling(resource, &tileCount, &packedMips, &tileShape,
            &subresourceCount, 0, &tiling);
        const UINT expectedTiles = static_cast<UINT>(
            desc.Width / D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
        if (tileCount != expectedTiles || subresourceCount != 1 ||
            tiling.WidthInTiles != expectedTiles || tiling.HeightInTiles != 1 ||
            tiling.DepthInTiles != 1) {
            std::fprintf(stderr, "Unexpected tiled buffer layout: tiles=%u subresources=%u width=%u\n",
                tileCount, subresourceCount, tiling.WidthInTiles);
            resource->Release();
            device->Release();
            adapter->Release();
            factory->Release();
            return 5;
        }

        D3D12_HEAP_DESC heapDesc{};
        heapDesc.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        heapDesc.Properties.CreationNodeMask = heapDesc.Properties.VisibleNodeMask = 1;
        ID3D12Heap* tilePool = nullptr;
        result = device->CreateHeap(&heapDesc, __uuidof(ID3D12Heap),
            reinterpret_cast<void**>(&tilePool));
        if (FAILED(result) || !tilePool) {
            std::fprintf(stderr, "CreateHeap tile pool failed: 0x%08lx\n", result);
            resource->Release();
            device->Release();
            adapter->Release();
            factory->Release();
            return 6;
        }

        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* queue = nullptr;
        result = device->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue),
            reinterpret_cast<void**>(&queue));
        if (FAILED(result) || !queue) {
            std::fprintf(stderr, "CreateCommandQueue failed: 0x%08lx\n", result);
            tilePool->Release();
            resource->Release();
            device->Release();
            adapter->Release();
            factory->Release();
            return 7;
        }

        D3D12_TILED_RESOURCE_COORDINATE coordinate{};
        D3D12_TILE_REGION_SIZE region{};
        region.NumTiles = 1;
        const D3D12_TILE_RANGE_FLAGS rangeFlag = D3D12_TILE_RANGE_FLAG_NONE;
        const UINT heapOffset = 0;
        const UINT rangeTileCount = 1;
        queue->UpdateTileMappings(resource, 1, &coordinate, &region, tilePool, 1,
            &rangeFlag, &heapOffset, &rangeTileCount, D3D12_TILE_MAPPING_FLAG_NONE);

        queue->Release();
        tilePool->Release();
        resource->Release();
        device->Release();
        adapter->Release();
        factory->Release();
        return 0;
    }

    factory->Release();
    return 77;
}
