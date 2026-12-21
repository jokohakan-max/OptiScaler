#include "pch.h"
#include "AE_Dx12.h"
#include <shaders/color_clamp/CC_Dx12.h>

#include "AE_Common.h"
#include "precompile/AE_Shader.h"
#if __has_include("precompile/AE_Wave_Shader.h")
#include "precompile/AE_Wave_Shader.h"
#define GTXLAB_AE_WAVE_BYTECODE 1
#endif

#include <Config.h>
#include <cstddef>
#include <misc/IdentifyGpu.h>

using Microsoft::WRL::ComPtr;

static constexpr uint32_t AE_THREADS = 256;
static constexpr uint32_t AE_TILE = 32;

bool AE_Dx12::CreateRootSignature(ID3D12Device* InDevice)
{
    CD3DX12_DESCRIPTOR_RANGE1 ranges[2];
    ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
    ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0);

    // Root constants, so every dispatch has its own values without a constant buffer per frame
    CD3DX12_ROOT_PARAMETER1 rootParameters[2];
    rootParameters[0].InitAsConstants(sizeof(InternalConstants) / sizeof(uint32_t), 0);
    rootParameters[1].InitAsDescriptorTable(_countof(ranges), ranges);

    CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootSigDesc {};
    rootSigDesc.Init_1_1(_countof(rootParameters), rootParameters);

    ComPtr<ID3DBlob> errorBlob;
    ComPtr<ID3DBlob> signatureBlob;

    auto hr = D3D12SerializeVersionedRootSignature(&rootSigDesc, &signatureBlob, &errorBlob);

    if (FAILED(hr))
    {
        LOG_ERROR("[{0}] D3D12SerializeVersionedRootSignature error {1:x}", _name, hr);
        return false;
    }

    hr = InDevice->CreateRootSignature(0, signatureBlob->GetBufferPointer(), signatureBlob->GetBufferSize(),
                                       IID_PPV_ARGS(&_rootSignature));

    if (FAILED(hr))
    {
        LOG_ERROR("[{0}] CreateRootSignature error {1:x}", _name, hr);
        return false;
    }

    return true;
}

bool AE_Dx12::EnsureDataBuffer(uint32_t InElements)
{
    if (_data != nullptr && _dataElements >= InElements)
        return true;

    // Previous frames can still be using it
    DeferredRelease::Release(_data);
    _dataViewReady.fill(false);
    _dataElements = 0;
    _historyValid = false;

    auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    auto desc = CD3DX12_RESOURCE_DESC::Buffer(InElements * sizeof(float), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

    auto hr = _device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&_data));

    if (hr != S_OK)
    {
        LOG_ERROR("[{0}] CreateCommittedResource error {1:x}", _name, (unsigned int) hr);
        return false;
    }

    _data->SetName(L"AE_Data");
    _dataElements = InElements;

    return true;
}

bool AE_Dx12::Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InColor, uint32_t InRenderWidth,
                       uint32_t InRenderHeight, float InPreExposure, float InDeltaTimeSeconds, bool InReset,
                       bool MeasureGpuTime, ID3D12Resource* FusedClampOutput, ColorClamp_Dx12* FusedOwner)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || InColor == nullptr || InRenderWidth == 0 ||
        InRenderHeight == 0)
        return false;

    if (FusedClampOutput != nullptr && !CanFuseClamp())
        return false;
    if (FusedOwner && (!FusedClampOutput || FusedOwner->_buffer != FusedClampOutput ||
                       (FusedOwner->_bufferState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                        FusedOwner->_bufferState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)))
        return false;

    LOG_DEBUG("[{0}] Start!", _name);

    const uint32_t groupCountX = (InRenderWidth + AE_TILE - 1) / AE_TILE;
    const uint32_t groupCountY = (InRenderHeight + AE_TILE - 1) / AE_TILE;
    const uint32_t groupCount = groupCountX * groupCountY;

    if (!EnsureDataBuffer(groupCount + 1))
        return false;

    ScopedGpuTime_Dx12 scopedGpuTime(OptionalGpuTimer(MeasureGpuTime), InCmdList);

    _counter++;
    _counter = _counter % AE_NUM_OF_HEAPS;
    FrameDescriptorHeap& currentHeap = _frameHeaps[_counter];

    CreateShaderResourceView(_device, InColor, currentHeap.GetSrvCPU(0));

    // Only refresh this slot when it rotates back after allocation or growth.
    // The other descriptor heaps can still be referenced by older command lists.
    if (!_dataViewReady[_counter])
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC dataUav {};
        dataUav.Format = DXGI_FORMAT_UNKNOWN;
        dataUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        dataUav.Buffer.NumElements = _dataElements;
        dataUav.Buffer.StructureByteStride = sizeof(float);
        _device->CreateUnorderedAccessView(_data, nullptr, &dataUav, currentHeap.GetUavCPU(0));
        _dataViewReady[_counter] = true;
    }

    // Refresh only the active slot. A new allocation has its own identity
    // even when the allocator recycled a previous COM address.
    const auto viewId = FusedOwner ? FusedOwner->_viewId : 0;
    if (FusedClampOutput != nullptr)
    {
        if (!viewId || viewId != _clampViews[_counter])
            CreateUnorderedAccessView(_device, FusedClampOutput, currentHeap.GetUavCPU(2), 0);
        _clampViews[_counter] = viewId;
        _nullClampReady[_counter] = false;
    }
    else
    {
        _clampViews[_counter] = 0;
        if (!_nullClampReady[_counter])
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav {};
            nullUav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            _device->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, currentHeap.GetUavCPU(2));
            _nullClampReady[_counter] = true;
        }
    }

    // Both private destinations are first written by the same dispatch.
    // Keep the previous sums dependency, including on first use.
    const auto writeState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto dataBarrier = CD3DX12_RESOURCE_BARRIER::UAV(_data);
    D3D12_RESOURCE_BARRIER startBarriers[3] {};
    UINT count = 0;
    if (FusedOwner && FusedOwner->_bufferState != writeState)
        startBarriers[count++] =
            CD3DX12_RESOURCE_BARRIER::Transition(FusedClampOutput, FusedOwner->_bufferState, writeState);
    if (_exposureState != writeState)
        startBarriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(_exposure, _exposureState, writeState);
    startBarriers[count++] = dataBarrier;
    InCmdList->ResourceBarrier(count, startBarriers);
    if (FusedOwner)
        FusedOwner->_bufferState = writeState;
    _exposureState = writeState;

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);

    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineState);
    InCmdList->SetComputeRootDescriptorTable(1, currentHeap.GetTableGPUStart());

    InternalConstants constants {};
    constants.RenderWidth = InRenderWidth;
    constants.RenderHeight = InRenderHeight;
    constants.GroupCountX = groupCountX;
    constants.GroupCount = groupCount;
    constants.DeltaTime = std::clamp(InDeltaTimeSeconds, 0.0f, 1.0f);
    constants.PreExposure = InPreExposure > 0.0f ? InPreExposure : 1.0f;
    // Without history the scene luma is taken as is instead of adapting from a stale value
    constants.Reset = (InReset || !_historyValid) ? 1 : 0;

    // Per tile log luma sums
    // 0 = ordinary, 1 = reduce, 2 = fused FP16, 3 = fused packed RGB.
    if (FusedClampOutput != nullptr)
    {
        const auto format = FusedOwner ? FusedOwner->_viewFormat : FusedClampOutput->GetDesc().Format;
        constants.PassIndex = format == DXGI_FORMAT_R11G11B10_FLOAT ? 3 : 2;
        if (_turingFusedTrial && _wavePipeline)
        {
            constants.PassIndex += 2;
            if (!_turingFusedLogged)
            {
                LOG_INFO("GTXLab Cyboman FSR4 fused exposure 32-wide tile trial active");
                _turingFusedLogged = true;
            }
        }
    }
    InCmdList->SetComputeRoot32BitConstants(0, sizeof(constants) / sizeof(uint32_t), &constants, 0);
    InCmdList->Dispatch(groupCountX, groupCountY, 1);

    InCmdList->ResourceBarrier(1, &dataBarrier);

    // Average, temporal adaptation and exposure
    // The first dispatch already supplied every other root constant.
    InCmdList->SetComputeRoot32BitConstant(0, 1, offsetof(InternalConstants, PassIndex) / sizeof(uint32_t));
    InCmdList->Dispatch(1, 1, 1);

    const auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (FusedOwner)
    {
        // Both writes have finished recording. Keep both transitions and
        // update both owners so the caller's fallback transition is a no-op.
        const D3D12_RESOURCE_BARRIER barriers[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(_exposure, _exposureState, readState),
            CD3DX12_RESOURCE_BARRIER::Transition(FusedClampOutput, FusedOwner->_bufferState, readState)
        };
        InCmdList->ResourceBarrier(_countof(barriers), barriers);
        FusedOwner->_bufferState = _exposureState = readState;
    }
    else
        SetBufferState(InCmdList, readState, _exposure, &_exposureState);

    _historyValid = true;

    return true;
}

void AE_Dx12::EnableTuringFusedTrial()
{
    wchar_t flag[2] {};
    if (!_wavePipeline || !_device || State::Instance().gameName != "Starfield" ||
        GetEnvironmentVariableW(L"GTXLAB_CYBOMAN_TURING", flag, 2) != 1 || flag[0] != L'1')
        return;
    const auto gpu = IdentifyGpu::getPrimaryGpu();
    _turingFusedTrial = !gpu.softwareAdapter && IsEqualLUID(gpu.luid, _device->GetAdapterLuid()) &&
                        gpu.name.find("GTX 1650") != std::string::npos;
}

AE_Dx12::AE_Dx12(std::string InName, ID3D12Device* InDevice) : Shader_Dx12(InName, InDevice, false)
{
    if (InDevice == nullptr)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    LOG_DEBUG("{0} start!", _name);

    if (!CreateRootSignature(InDevice))
    {
        LOG_ERROR("Failed to create root signature");
        return;
    }

    bool wavePipeline = false;
#ifdef GTXLAB_AE_WAVE_BYTECODE
    if (Config::Instance()->GTXLabWaveAutoExposure.value_or_default() &&
        Config::Instance()->UsePrecompiledShaders.value_or_default())
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 options {};
        D3D12_FEATURE_DATA_SHADER_MODEL model { D3D_SHADER_MODEL_6_0 };
        if (SUCCEEDED(InDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options, sizeof(options))) &&
            options.WaveOps && options.WaveLaneCountMin >= 4 &&
            SUCCEEDED(InDevice->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) &&
            model.HighestShaderModel >= D3D_SHADER_MODEL_6_0)
        {
            wavePipeline = CreateComputeShader(InDevice, _rootSignature, &_pipelineState, nullptr,
                                               CD3DX12_SHADER_BYTECODE(AE_wave_cso, sizeof(AE_wave_cso)));
        }
    }
#endif
    if (!wavePipeline && !CreateComputePipeline(InDevice, &_pipelineState, AE_cso, sizeof(AE_cso), aeShader.c_str()))
    {
        LOG_ERROR("[{0}] Failed to create compute pipeline", _name);
        return;
    }

    _wavePipeline = wavePipeline;
    LOG_INFO("GTXLab AE reduction: {}", wavePipeline ? "wave" : "original");

    auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 1, 1, 0,
                                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

    auto hr = InDevice->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc, _exposureState, nullptr,
                                                IID_PPV_ARGS(&_exposure));

    if (hr != S_OK)
    {
        LOG_ERROR("[{0}] CreateCommittedResource error {1:x}", _name, (unsigned int) hr);
        return;
    }

    _exposure->SetName(L"AE_Exposure");

    ScopedSkipHeapCapture skipHeapCapture {};

    for (int i = 0; i < AE_NUM_OF_HEAPS; i++)
    {
        if (!_frameHeaps[i].Initialize(InDevice, 1, 3, 0))
        {
            LOG_ERROR("[{0}] Failed to init heap", _name);
            return;
        }
        // Owned for the lifetime of this pipeline, unlike the input and clamp textures.
        CreateUnorderedAccessView(InDevice, _exposure, _frameHeaps[i].GetUavCPU(1), 0);
    }

    _init = true;
}

AE_Dx12::~AE_Dx12()
{
    if (State::Instance().isShuttingDown)
        return;

    for (int i = 0; i < AE_NUM_OF_HEAPS; i++)
        _frameHeaps[i].ReleaseHeaps();

    DeferredRelease::Release(_data);
    DeferredRelease::Release(_exposure);
}

