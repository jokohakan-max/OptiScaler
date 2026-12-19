#pragma once
#include <d3d12.h>
#include <atomic>
#include <d3dx/d3dx12.h>
#include <shaders/Shader_Dx12Utils.h>
#include <shaders/Shader_Dx12.h>

#define CC_NUM_OF_HEAPS 3

// Sanitize non-finite color for FSR 4. The standalone clamp always uses RGBA16F.
//
// The INT8 FSR 4 models (INT8, INT8 Lite) blow up when the color has a +Inf pixel and the camera moves: the bad
// values get reprojected with the history and spread over the frame as white, blocky garbage until a reset.
// FP8 handles the same input fine. Games can write +Inf into fp16 targets, e.g. overflowing additive effects.
class ColorClamp_Dx12 : public Shader_Dx12
{
  private:
    FrameDescriptorHeap _frameHeaps[CC_NUM_OF_HEAPS];

    ID3D12Resource* _buffer = nullptr;
    D3D12_RESOURCE_DESC _bufferDesc {};
    bool _standaloneAttempted = false;
    // The AE descriptor ring may outlive this object or a specific allocation.
    friend class AE_Dx12;
    inline static std::atomic<uint64_t> _nextViewId { 1 };
    uint64_t _viewId = 0;
    DXGI_FORMAT _viewFormat = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES _bufferState = D3D12_RESOURCE_STATE_COMMON;

    UINT InNumThreadsX = 16;
    UINT InNumThreadsY = 16;

  public:
    // Only the fused exposure shader can target the packed R11G11B10 format.
    bool CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource, D3D12_RESOURCE_STATES InState,
                              uint32_t width = 0, uint32_t height = 0, bool packed = false);
    void SetBufferState(ID3D12GraphicsCommandList* InCommandList, D3D12_RESOURCE_STATES InState);

    // InResource has to be readable by compute shaders, the buffer has to be in UNORDERED_ACCESS
    bool Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, bool MeasureGpuTime = true);

    ID3D12Resource* Buffer() { return _buffer; }
    const D3D12_RESOURCE_DESC& BufferDesc() const { return _bufferDesc; }
    bool EnsureStandalone();
    bool CanRender() const { return _init && _buffer != nullptr; }

    // Only float formats can hold Inf or NaN
    static bool NeedsClamp(DXGI_FORMAT InFormat);

    ColorClamp_Dx12(std::string InName, ID3D12Device* InDevice, bool deferStandalone = false);

    ~ColorClamp_Dx12();
};
