#include "pch.h"

#include "RCAS_Dx12.h"

#include "precompile/RCAS_Shader.h"
#include "precompile/da_das_sharpen_Shader.h"
#include "precompile/da_rcas_sharpen_Shader.h"

#include "precompile/baba_neural_sharpen_Shader.h"
#include "precompile/opti_sharpen_fp16p_crisp_Shader.h"
#include "precompile/opti_sharpen_fp16p_natural_Shader.h"
#include "precompile/opti_sharpen_fp32_crisp_Shader.h"
#include "precompile/opti_sharpen_fp32_natural_Shader.h"

#include "shaders/OPTI_SHARPEN_FP16P_Shader.h"
#include "shaders/OPTI_SHARPEN_FP32_Shader.h"

#include <Config.h>
#include "shaders/GTX_UP_PLUS_Shader.h"

bool RCAS_Dx12::EnsureUpPlusPipeline()
{
    if (!_init || _device == nullptr || _upPlusPipelineFailed)
        return false;
    if (_upPlusPipeline != nullptr)
        return true;
    if (!CreateComputePipeline(_device, &_upPlusPipeline, nullptr, 0, gtxUpPlusCode.c_str()))
    {
        _upPlusPipelineFailed = true;
        LOG_WARN("GTXLab UP+: shader unavailable, preserving the existing pipeline");
        return false;
    }
    LOG_INFO("GTXLab UP+: experimental spatial edge pipeline ready");
    return true;
}

bool RCAS_Dx12::DispatchRCAS(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                             ID3D12Resource* InMotionVectors, RcasConstants InConstants, ID3D12Resource* OutResource,
                             FrameDescriptorHeap& currentHeap, ID3D12PipelineState* pipeline)
{
    if (InMotionVectors == nullptr || _device == nullptr)
        return false;

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstants constants {};

    auto outDesc = OutResource->GetDesc();
    auto mvsDesc = InMotionVectors->GetDesc();

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;

    FillMotionConstants(constants, InConstants);

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(pipeline ? pipeline : _pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    auto inDesc = InResource->GetDesc();
    UINT dispatchWidth = static_cast<UINT>((inDesc.Width + InNumThreadsX - 1) / InNumThreadsX);
    UINT dispatchHeight = (inDesc.Height + InNumThreadsY - 1) / InNumThreadsY;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

bool RCAS_Dx12::DispatchDepthAdaptive(ID3D12PipelineState* pipelineState, ID3D12GraphicsCommandList* InCmdList,
                                      ID3D12Resource* InResource, ID3D12Resource* InMotionVectors,
                                      ID3D12Resource* InDepth, RcasConstants InConstants, ID3D12Resource* OutResource,
                                      FrameDescriptorHeap& currentHeap)
{
    if (InDepth == nullptr || pipelineState == nullptr || _device == nullptr)
        return false;

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    CreateShaderResourceView(_device, InDepth, currentHeap.GetSrvCPU(2));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstantsDA constants {};

    auto outDesc = OutResource->GetDesc();
    auto mvsDesc = InMotionVectors->GetDesc();
    auto depthDesc = InDepth->GetDesc();

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;
    constants.DepthWidth = (uint32_t) depthDesc.Width;
    constants.DepthHeight = depthDesc.Height;

    FillMotionConstants(constants, InConstants);

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    UINT dispatchWidth = static_cast<UINT>((constants.OutputWidth + InNumThreadsX - 1) / InNumThreadsX);
    UINT dispatchHeight = (constants.OutputHeight + InNumThreadsY - 1) / InNumThreadsY;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

ID3D12PipelineState* RCAS_Dx12::NeuralPipeline(SharpenShader InShader, OptiVariant InVariant)
{
    if (InShader == SharpenShader::OptiSharpen)
        return _pipelineStateOpti[(size_t) InVariant];

    return _pipelineStateBaba;
}

bool RCAS_Dx12::EnsureDepthPipeline(SharpenShader shader)
{
    const bool das = shader == SharpenShader::DepthAwareDAS;
    auto& pipeline = das ? _pipelineStateDASDA : _pipelineStateDA;
    auto& failed = das ? _depthDasPipelineFailed : _depthPipelineFailed;

    if (pipeline != nullptr)
        return true;
    if (failed || _device == nullptr)
        return false;

    const void* bytecode = das ? static_cast<const void*>(da_das_sharpen_cso)
                               : static_cast<const void*>(da_rcas_sharpen_cso);
    const size_t size = das ? sizeof(da_das_sharpen_cso) : sizeof(da_rcas_sharpen_cso);
    const auto& source = das ? dasDASharpenCode : daRcasSharpenCode;

    if (!CreateComputePipeline(_device, &pipeline, bytecode, size, source.c_str()))
    {
        DeferredRelease::Release(pipeline);
        failed = true;
        LOG_ERROR("GTXLab: depth-aware sharpening pipeline creation failed; using RCAS");
        return false;
    }

    LOG_INFO("GTXLab: created depth-aware sharpening pipeline on demand (DAS={})", das);
    return true;
}

bool RCAS_Dx12::EnsureNeuralPipeline(SharpenShader InShader, OptiVariant InVariant)
{
    const bool isOpti = InShader == SharpenShader::OptiSharpen;
    auto& pipelineState = isOpti ? _pipelineStateOpti[(size_t) InVariant] : _pipelineStateBaba;
    auto& failed = isOpti ? _optiPipelineFailed[(size_t) InVariant] : _babaPipelineFailed;

    if (pipelineState != nullptr)
        return true;

    // Don't try to compile it again every frame
    if (failed || _device == nullptr)
        return false;

    const void* bytecode = baba_neural_sharpen_cso;
    size_t bytecodeSize = sizeof(baba_neural_sharpen_cso);
    std::string source = babaNeuralSharpenCode;
    std::string shaderName = "BaBa Neural";

    if (isOpti)
    {
        shaderName = std::format("OptiSharpen ({})", OptiVariantName(InVariant));

        switch (InVariant)
        {
        case OptiVariant::Fp32Natural:
            bytecode = opti_sharpen_fp32_natural_cso;
            bytecodeSize = sizeof(opti_sharpen_fp32_natural_cso);
            break;
        case OptiVariant::Fp32Crisp:
            bytecode = opti_sharpen_fp32_crisp_cso;
            bytecodeSize = sizeof(opti_sharpen_fp32_crisp_cso);
            break;
        case OptiVariant::Fp16PackedNatural:
            bytecode = opti_sharpen_fp16p_natural_cso;
            bytecodeSize = sizeof(opti_sharpen_fp16p_natural_cso);
            break;
        default:
            bytecode = opti_sharpen_fp16p_crisp_cso;
            bytecodeSize = sizeof(opti_sharpen_fp16p_crisp_cso);
            break;
        }

        // The runtime compiled one gets the preset the way the precompiled ones do
        source = std::format("#define OPTI_MODEL {}\n", IsCrisp(InVariant) ? 1 : 0) +
                 (IsFp16Packed(InVariant) ? optiSharpenFp16PackedCode : optiSharpenFp32Code);
    }

    LOG_INFO("[{0}] Creating {1} sharpening shader", _name, shaderName);

    if (!CreateComputePipeline(_device, &pipelineState, bytecode, bytecodeSize, source.c_str()))
    {
        LOG_ERROR("[{0}] Failed to create compute pipeline for {1}, RCAS will be used instead", _name, shaderName);
        pipelineState = nullptr;
        failed = true;
        return false;
    }

    return true;
}

bool RCAS_Dx12::DispatchNeural(SharpenShader InShader, OptiVariant InVariant, ID3D12GraphicsCommandList* InCmdList,
                               ID3D12Resource* InResource, ID3D12Resource* InMotionVectors, RcasConstants InConstants,
                               ID3D12Resource* OutResource, FrameDescriptorHeap& currentHeap)
{
    auto pipelineState = NeuralPipeline(InShader, InVariant);

    if (InMotionVectors == nullptr || pipelineState == nullptr || _device == nullptr)
        return false;

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstantsBaba constants {};

    auto outDesc = OutResource->GetDesc();
    auto mvsDesc = InMotionVectors->GetDesc();

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;

    FillMotionConstants(constants, InConstants, InShader);

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    UINT dispatchWidth = static_cast<UINT>((constants.OutputWidth + InNumThreadsX - 1) / InNumThreadsX);
    UINT dispatchHeight = (constants.OutputHeight + InNumThreadsY - 1) / InNumThreadsY;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

bool RCAS_Dx12::CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource, D3D12_RESOURCE_STATES InState)
{
    auto resourceFlags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    auto oldBuffer = _buffer;
    auto result = Shader_Dx12::CreateBufferResource(InDevice, InSource, InState, &_buffer, resourceFlags);

    if (result && _buffer != oldBuffer)
    {
        _buffer->SetName(L"RCAS_DA_Buffer");
        _bufferState = InState;
    }

    return result;
}

void RCAS_Dx12::SetBufferState(ID3D12GraphicsCommandList* InCommandList, D3D12_RESOURCE_STATES InState)
{
    return Shader_Dx12::SetBufferState(InCommandList, InState, _buffer, &_bufferState);
}

bool RCAS_Dx12::Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                         ID3D12Resource* InMotionVectors, RcasConstants InConstants, ID3D12Resource* OutResource,
                         ID3D12Resource* InDepth)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || InResource == nullptr || OutResource == nullptr ||
        InMotionVectors == nullptr)
        return false;

    LOG_DEBUG("[{0}] Start!", _name);

    ScopedGpuTime_Dx12 scopedGpuTime(GpuTime.get(), InCmdList);

    _counter++;
    _counter = _counter % RCAS_NUM_OF_HEAPS;
    FrameDescriptorHeap& currentHeap = _frameHeaps[_counter];

    if (InConstants.GtxUpPlus && _upPlusPipeline != nullptr)
    {
        SetUpPlusTimedShader();
        return DispatchRCAS(InCmdList, InResource, InMotionVectors, InConstants, OutResource, currentHeap,
                            _upPlusPipeline);
    }

    auto sharpnessShader = Config::Instance()->SharpnessShader.value_or_default();

    // Depth aware shaders fall back to plain RCAS without depth
    if (InDepth == nullptr &&
        (sharpnessShader == SharpenShader::DepthAwareDAS || sharpnessShader == SharpenShader::DepthAware))
        sharpnessShader = SharpenShader::RCAS;

    // Read once, the menu can change it meanwhile. FillMotionConstants takes the shader's Model from it.
    _optiModel = OptiModelSetting();
    const auto optiVariant = GetOptiVariant(_optiModel, false);

    // Neural shaders fall back to plain RCAS when their shader can't be created
    const bool isNeural = sharpnessShader == SharpenShader::BabaNeural || sharpnessShader == SharpenShader::OptiSharpen;
    if (isNeural && !EnsureNeuralPipeline(sharpnessShader, optiVariant))
        sharpnessShader = SharpenShader::RCAS;

    if ((sharpnessShader == SharpenShader::DepthAwareDAS || sharpnessShader == SharpenShader::DepthAware) &&
        !EnsureDepthPipeline(sharpnessShader))
        sharpnessShader = SharpenShader::RCAS;

    SetTimedShader(sharpnessShader, optiVariant);

    if (sharpnessShader == SharpenShader::DepthAwareDAS)
    {
        return DispatchDepthAdaptive(_pipelineStateDASDA, InCmdList, InResource, InMotionVectors, InDepth, InConstants,
                                     OutResource, currentHeap);
    }
    else if (sharpnessShader == SharpenShader::DepthAware)
    {
        return DispatchDepthAdaptive(_pipelineStateDA, InCmdList, InResource, InMotionVectors, InDepth, InConstants,
                                     OutResource, currentHeap);
    }
    else if (sharpnessShader == SharpenShader::BabaNeural || sharpnessShader == SharpenShader::OptiSharpen)
    {
        return DispatchNeural(sharpnessShader, optiVariant, InCmdList, InResource, InMotionVectors, InConstants,
                              OutResource, currentHeap);
    }
    else if (sharpnessShader == SharpenShader::RCAS)
    {
        return DispatchRCAS(InCmdList, InResource, InMotionVectors, InConstants, OutResource, currentHeap);
    }
    else
    {
        return false;
    }
}

RCAS_Dx12::RCAS_Dx12(std::string InName, ID3D12Device* InDevice) : Shader_Dx12(InName, InDevice)
{
    if (InDevice == nullptr)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    LOG_DEBUG("{0} start!", _name);

    if (!SetupRootSignature(InDevice, 3, 1, 1))
    {
        LOG_ERROR("Failed to setup root signature");
        return;
    }

    if (!CreateComputePipeline(InDevice, &_pipelineState, rcas_cso, sizeof(rcas_cso), rcasCode.c_str()))
    {
        LOG_ERROR("[{0}] Failed to create compute pipeline", _name);
        return;
    }

    // GTXLab: do not recreate the two unused depth PSOs for every OptiSharpen context.
    // Keep the plain RCAS pipeline for fallback; create depth pipelines only on demand.
    _init = InitHeaps(InDevice, _frameHeaps, RCAS_NUM_OF_HEAPS);
}

RCAS_Dx12::~RCAS_Dx12()
{
    if (State::Instance().isShuttingDown)
        return;

    DeferredRelease::Release(_upPlusPipeline);
    DeferredRelease::Release(_pipelineStateDA);
    DeferredRelease::Release(_pipelineStateDASDA);
    DeferredRelease::Release(_pipelineStateBaba);
    for (auto& pipelineState : _pipelineStateOpti)
        DeferredRelease::Release(pipelineState);

    for (int i = 0; i < RCAS_NUM_OF_HEAPS; i++)
    {
        _frameHeaps[i].ReleaseHeaps();
    }

    DeferredRelease::Release(_buffer);
}
