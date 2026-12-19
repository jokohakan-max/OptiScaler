#include "pch.h"
#include "CC_Dx12.h"

#include "CC_Common.h"
#include "precompile/color_clamp_Shader.h"

bool ColorClamp_Dx12::CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource,
                                           D3D12_RESOURCE_STATES InState, uint32_t width, uint32_t height,
                                           bool packed)
{
    auto oldBuffer = _buffer;
    const auto format = packed ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
    auto result = Shader_Dx12::CreateBufferResource(InDevice, InSource, InState, &_buffer,
                                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, width, height, format);

    if (result && _buffer != oldBuffer)
    {
        _bufferDesc = _buffer->GetDesc();
        _buffer->SetName(L"ColorClamp_Buffer");
        _viewId = _nextViewId.fetch_add(1, std::memory_order_relaxed);
        _viewFormat = format;
        if (packed)
            PrioritizeScratch(_buffer);
        _bufferState = InState;
    }

    return result;
}

void ColorClamp_Dx12::SetBufferState(ID3D12GraphicsCommandList* InCommandList, D3D12_RESOURCE_STATES InState)
{
    return Shader_Dx12::SetBufferState(InCommandList, InState, _buffer, &_bufferState);
}

bool ColorClamp_Dx12::NeedsClamp(DXGI_FORMAT InFormat)
{
    switch (TranslateTypelessFormats(InFormat))
    {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return true;

    default:
        return false;
    }
}

bool ColorClamp_Dx12::Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, bool MeasureGpuTime)
{
    if (!_device || !InCmdList || !InResource || !_buffer || !EnsureStandalone())
        return false;

    LOG_DEBUG("[{0}] Start!", _name);

    ScopedGpuTime_Dx12 scopedGpuTime(OptionalGpuTimer(MeasureGpuTime), InCmdList);

    _counter++;
    _counter = _counter % CC_NUM_OF_HEAPS;
    FrameDescriptorHeap& currentHeap = _frameHeaps[_counter];

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateUnorderedAccessView(_device, _buffer, currentHeap.GetUavCPU(0), 0);

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);

    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineState);

    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    const auto& bufferDesc = _bufferDesc;
    auto dispatchWidth = static_cast<UINT>((bufferDesc.Width + InNumThreadsX - 1) / InNumThreadsX);
    auto dispatchHeight = (bufferDesc.Height + InNumThreadsY - 1) / InNumThreadsY;

    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

ColorClamp_Dx12::ColorClamp_Dx12(std::string InName, ID3D12Device* InDevice, bool deferStandalone)
    : Shader_Dx12(InName, InDevice, false)
{
    if (InDevice == nullptr)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    // The fused exposure shader only needs the destination texture. Don't build
    // another root signature, pipeline and descriptor ring on each FFX restart.
    if (deferStandalone)
    {
        LOG_INFO("GTXLab fused exposure deferred standalone clamp");
        return;
    }
    EnsureStandalone();
}

bool ColorClamp_Dx12::EnsureStandalone()
{
    if (_standaloneAttempted || !_device)
        return _init;
    _standaloneAttempted = true;
    auto* InDevice = _device;
    LOG_DEBUG("{0} start!", _name);

    if (!SetupRootSignature(InDevice, 1, 1, 0))
    {
        LOG_ERROR("Failed to setup root signature");
        return false;
    }

    if (!CreateComputePipeline(InDevice, &_pipelineState, color_clamp_cso, sizeof(color_clamp_cso),
                               colorClampShader.c_str()))
    {
        LOG_ERROR("[{0}] Failed to create compute pipeline", _name);
        return false;
    }

    _init = InitHeaps(InDevice, _frameHeaps, CC_NUM_OF_HEAPS);
    return _init;
}

ColorClamp_Dx12::~ColorClamp_Dx12()
{
    if (State::Instance().isShuttingDown)
        return;

    for (int i = 0; i < CC_NUM_OF_HEAPS; i++)
        _frameHeaps[i].ReleaseHeaps();

    DeferredRelease::Release(_buffer);
}
