#include "pch.h"

#include "RCAS_Dx12.h"
#include "GTXLabRcasVariant.h"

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

#include <array>
#include <cstddef>
#include <cstring>
#include <misc/IdentifyGpu.h>

namespace
{
// All sharpening shaders consume a scalar block at b0. The largest (depth adaptive)
// uses 24 DWORDs. The shared host structs also have 256-byte CBV alignment for other APIs.
constexpr UINT SharpenRootWords = 24;

template <size_t Words, typename T> void BindSharpenConstants(ID3D12GraphicsCommandList* cmd, const T& constants)
{
    static_assert(Words <= SharpenRootWords && Words * sizeof(UINT) <= sizeof(T));
    std::array<UINT, SharpenRootWords> data {};
    std::memcpy(data.data(), &constants, Words * sizeof(UINT));
    cmd->SetComputeRoot32BitConstants(1, SharpenRootWords, data.data(), 0);
}
} // namespace

void RCAS_Dx12::BindInputView(ID3D12Resource* input, FrameDescriptorHeap& heap)
{
    // Only our own scratch texture has a known lifetime. External inputs can
    // recycle an address, so never reuse a descriptor across those calls.
    const bool owned = input == _buffer;
    if (owned && _inputViewReady[_counter])
        return;

    CreateShaderResourceView(_device, input, heap.GetSrvCPU(0));
    _inputViewReady[_counter] = owned;
}

bool RCAS_Dx12::DispatchRCAS(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                             ID3D12Resource* InMotionVectors, RcasConstants InConstants, ID3D12Resource* OutResource,
                             FrameDescriptorHeap& currentHeap)
{
    if (InMotionVectors == nullptr || _device == nullptr)
        return false;

    BindInputView(InResource, currentHeap);
    const auto mvsDesc = CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    const auto outDesc = CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstants constants {};

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;

    FillMotionConstants(constants, InConstants);

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    const auto inDesc = InResource->GetDesc();
    const bool useTuring = _turingPipeline && InResource != OutResource &&
        inDesc.Width == outDesc.Width && inDesc.Height == outDesc.Height &&
        inDesc.Width > 0 && inDesc.Height > 0 && inDesc.Width <= 16384 && inDesc.Height <= 16384;
    InCmdList->SetPipelineState(useTuring ? _turingPipeline : _pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());
    BindSharpenConstants<14>(InCmdList, constants);

    const UINT tx = useTuring ? _turingX : InNumThreadsX;
    const UINT ty = useTuring ? _turingY : InNumThreadsY;
    UINT dispatchWidth = static_cast<UINT>((inDesc.Width + tx - 1) / tx);
    UINT dispatchHeight = (inDesc.Height + ty - 1) / ty;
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

    BindInputView(InResource, currentHeap);
    const auto mvsDesc = CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    const auto depthDesc = CreateShaderResourceView(_device, InDepth, currentHeap.GetSrvCPU(2));
    const auto outDesc = CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstantsDA constants {};

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;
    constants.DepthWidth = (uint32_t) depthDesc.Width;
    constants.DepthHeight = depthDesc.Height;

    FillMotionConstants(constants, InConstants);

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());
    BindSharpenConstants<24>(InCmdList, constants);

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

    // Separate opt-in trial; only the selected packed Natural model on GTX 1650.
    // Default and all other models retain the original precompiled pipeline.
    wchar_t neuralFlag[2] {};
    if (isOpti && InVariant == OptiVariant::Fp16PackedNatural &&
        State::Instance().gameName == "Starfield" &&
        GetEnvironmentVariableW(L"GTXLAB_TURING_NEURAL", neuralFlag, 2) == 1 && neuralFlag[0] == L'1' &&
        Config::Instance()->UsePrecompiledShaders.value_or_default())
    {
        const auto gpu = IdentifyGpu::getPrimaryGpu();
        if (IsEqualLUID(gpu.luid, _device->GetAdapterLuid()) && !gpu.softwareAdapter &&
            gpu.name.find("GTX 1650") != std::string::npos)
        {
            const auto candidate = std::string("#define GTXLAB_NEURAL_Y 8\n") + source;
            if (CreateComputePipeline(_device, &pipelineState, nullptr, 0, candidate.c_str()))
            {
                _turingNeural128 = true;
                LOG_INFO("GTXLab Natural FP16 packed 16x8 trial active");
                return true;
            }
            DeferredRelease::Release(pipelineState);
            LOG_WARN("GTXLab Natural FP16 packed trial unavailable, original pipeline retained");
        }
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

    BindInputView(InResource, currentHeap);
    const auto mvsDesc = CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    const auto outDesc = CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstantsBaba constants {};

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;

    FillMotionConstants(constants, InConstants, InShader);

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());
    BindSharpenConstants<18>(InCmdList, constants);

    UINT dispatchWidth = static_cast<UINT>((constants.OutputWidth + InNumThreadsX - 1) / InNumThreadsX);
    const UINT neuralY = _turingNeural128 && InShader == SharpenShader::OptiSharpen &&
                         InVariant == OptiVariant::Fp16PackedNatural ? 8u : InNumThreadsY;
    UINT dispatchHeight = (constants.OutputHeight + neuralY - 1) / neuralY;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

bool RCAS_Dx12::CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource, D3D12_RESOURCE_STATES InState)
{
    auto resourceFlags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    // Match Shader_Dx12::CreateBufferResource's exact three-field reuse
    // rule. Only the private destination has a known lifetime. Always
    // query the external source again, even at an identical COM address.
    if (_buffer && InDevice && InSource)
    {
        const auto source = InSource->GetDesc();
        if (source.Width == _bufferDesc.Width && source.Height == _bufferDesc.Height &&
            source.Format == _bufferDesc.Format)
            return true;
    }

    auto oldBuffer = _buffer;
    auto result = Shader_Dx12::CreateBufferResource(InDevice, InSource, InState, &_buffer, resourceFlags);

    if (!result || _buffer != oldBuffer)
        _inputViewReady.fill(false);

    if (result && _buffer != oldBuffer)
    {
        _bufferDesc = _buffer->GetDesc();
        _buffer->SetName(L"RCAS_DA_Buffer");
        PrioritizeScratch(_buffer);
        _bufferState = InState;
    }

    return result;
}

// Keep the compiled pipelines, descriptors and timestamps. Subsequent
// use gets a fresh resource and rebinds the input in each descriptor slot.
void RCAS_Dx12::RetireIdleBuffer()
{
    _inputViewReady.fill(false);
    DeferredRelease::Release(_buffer);
    _bufferDesc = {};
    _bufferState = D3D12_RESOURCE_STATE_COMMON;
}

void RCAS_Dx12::SetBufferState(ID3D12GraphicsCommandList* InCommandList, D3D12_RESOURCE_STATES InState)
{
    return Shader_Dx12::SetBufferState(InCommandList, InState, _buffer, &_bufferState);
}

bool RCAS_Dx12::Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                         ID3D12Resource* InMotionVectors, RcasConstants InConstants, ID3D12Resource* OutResource,
                         ID3D12Resource* InDepth, bool MeasureGpuTime)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || InResource == nullptr || OutResource == nullptr ||
        InMotionVectors == nullptr)
        return false;

    LOG_DEBUG("[{0}] Start!", _name);

    ScopedGpuTime_Dx12 scopedGpuTime(MeasureGpuTime ? GpuTime.get() : nullptr, InCmdList);

    _counter++;
    _counter = _counter % RCAS_NUM_OF_HEAPS;
    FrameDescriptorHeap& currentHeap = _frameHeaps[_counter];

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

    static_assert(offsetof(InternalConstants, OutputHeight) == 13 * sizeof(UINT));
    static_assert(offsetof(InternalConstantsDA, DepthHeight) == 23 * sizeof(UINT));
    static_assert(offsetof(InternalConstantsBaba, IsHdr) == 17 * sizeof(UINT));

    if (!SetupRootSignature(InDevice, 3, 1, 0, 0, 0, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE, SharpenRootWords))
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
    // Process-local, opt-in: no settings edits, no per-frame compilation.
    // Check adapter identity and Starfield; no SDK dependency.
    wchar_t mode[2] {};
    if (State::Instance().gameName == "Starfield" &&
        GetEnvironmentVariableW(L"GTXLAB_TURING_RCAS", mode, 2) == 1 &&
        mode[0] >= L'1' && mode[0] <= L'5')
    {
        const auto gpu = IdentifyGpu::getPrimaryGpu();
        if (IsEqualLUID(gpu.luid, InDevice->GetAdapterLuid()) && !gpu.softwareAdapter &&
            gpu.name.find("GTX 1650") != std::string::npos &&
            Config::Instance()->UsePrecompiledShaders.value_or_default())
        {
            _turingX = mode[0] == L'1' ? 8u : mode[0] == L'3' ? 32u : 16u;
            _turingY = mode[0] == L'3' ? 4u : 8u;
            const std::string source = "#define GTX_GROUP_X " + std::to_string(_turingX) +
                "\n#define GTX_GROUP_Y " + std::to_string(_turingY) +
                "\n#define GTX_SWIZZLE " + std::string(mode[0] >= L'4' ? "1" : "0") +
                "\n#define GTX_SHARED " + std::string(mode[0] == L'5' ? "1" : "0") +
                "\n" + GTXLabRcasSource;
            if (!CreateComputePipeline(InDevice, &_turingPipeline, nullptr, 0, source.c_str()))
                LOG_WARN("GTXLab Turing RCAS: compilation failed, using original");
            else
                LOG_INFO("GTXLab Turing RCAS: variant={} group={}x{} (experimental)", unsigned(mode[0]-L'0'), _turingX, _turingY);
        }
    }
    _init = InitHeaps(InDevice, _frameHeaps, RCAS_NUM_OF_HEAPS);
}

RCAS_Dx12::~RCAS_Dx12()
{
    if (State::Instance().isShuttingDown)
        return;

    DeferredRelease::Release(_turingPipeline);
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

