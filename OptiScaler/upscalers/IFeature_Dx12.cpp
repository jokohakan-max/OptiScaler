#include <pch.h>

#include <functional>
#include <optional>
#include <vector>
#include <array>
#include <span>
#include <utility>
#include <cmath>

#include "IFeature_Dx12.h"
#include "../GTXLabFsrResidency.h"
#include <cstring>
#include "State.h"
#include <framegen/xefg/GTXLabRestart.h>
#include <misc/DeferredRelease.h>
#include <hooks/D3D12_Hooks.h>
#include <proxies/Dxgi_Proxy.h>
#include <shaders/resource_copy/RC_Common.h>

void IFeature_Dx12::ResourceBarrier(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                                    D3D12_RESOURCE_STATES InBeforeState, D3D12_RESOURCE_STATES InAfterState) const
{
    if (InBeforeState == InAfterState)
        return;

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = InResource;
    barrier.Transition.StateBefore = InBeforeState;
    barrier.Transition.StateAfter = InAfterState;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    InCommandList->ResourceBarrier(1, &barrier);
}

void IFeature_Dx12::ForwardBarrier(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                                   D3D12_RESOURCE_STATES InBeforeState, D3D12_RESOURCE_STATES InAfterState)
{
    // Backends get our padded copies in place of the game's inputs, they track their own state
    if (InBeforeState == InAfterState || IsPadBuffer(InResource))
        return;

    ResourceBarrier(InCommandList, InResource, InBeforeState, InAfterState);
    _barrierTransitions.emplace_back(InResource, InBeforeState, InAfterState);
}

void IFeature_Dx12::ForwardMotionDepth(ID3D12GraphicsCommandList* list, ID3D12Resource* motion,
                                       D3D12_RESOURCE_STATES motionState, ID3D12Resource* depth,
                                       D3D12_RESOURCE_STATES depthState)
{
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // Batch only known individual source states. Leave aliases, combined
    // states, identity transitions and internally tracked pads on the old path.
    const auto simple = [](D3D12_RESOURCE_STATES state)
    {
        return state == D3D12_RESOURCE_STATE_COMMON || state == D3D12_RESOURCE_STATE_RENDER_TARGET ||
               state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS || state == D3D12_RESOURCE_STATE_DEPTH_WRITE ||
               state == D3D12_RESOURCE_STATE_DEPTH_READ || state == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ||
               state == D3D12_RESOURCE_STATE_COPY_DEST || state == D3D12_RESOURCE_STATE_COPY_SOURCE;
    };
    if (!motion || !depth || motion == depth || !simple(motionState) || !simple(depthState) ||
        IsPadBuffer(motion) || IsPadBuffer(depth))
    {
        if (motion)
            ForwardBarrier(list, motion, motionState, read);
        if (depth)
            ForwardBarrier(list, depth, depthState, read);
        return;
    }

    D3D12_RESOURCE_BARRIER pair[2] {};
    for (auto& barrier : pair)
    {
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateAfter = read;
    }
    pair[0].Transition.pResource = motion;
    pair[0].Transition.StateBefore = motionState;
    pair[1].Transition.pResource = depth;
    pair[1].Transition.StateBefore = depthState;
    list->ResourceBarrier(2, pair);
    // RestoreBarriers reverses the original recording order.
    _barrierTransitions.emplace_back(motion, motionState, read);
    _barrierTransitions.emplace_back(depth, depthState, read);
}

void IFeature_Dx12::ForwardXeSSInputs(ID3D12GraphicsCommandList* list, ID3D12Resource* color,
                                      D3D12_RESOURCE_STATES colorState, ID3D12Resource* motion,
                                      D3D12_RESOURCE_STATES motionState, ID3D12Resource* depth,
                                      D3D12_RESOURCE_STATES depthState)
{
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto simple = [](D3D12_RESOURCE_STATES state) {
        return state == D3D12_RESOURCE_STATE_RENDER_TARGET || state == D3D12_RESOURCE_STATE_DEPTH_WRITE ||
               state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS || state == D3D12_RESOURCE_STATE_COMMON ||
               state == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE || state == D3D12_RESOURCE_STATE_DEPTH_READ;
    };
    if (!color || !motion || !depth || color == motion || color == depth || motion == depth ||
        !simple(colorState) || !simple(motionState) || !simple(depthState) ||
        IsPadBuffer(color) || IsPadBuffer(motion) || IsPadBuffer(depth))
    {
        if (color)
            ForwardBarrier(list, color, colorState, read);
        ForwardMotionDepth(list, motion, motionState, depth, depthState);
        return;
    }

    ID3D12Resource* const resources[] = { color, motion, depth };
    const D3D12_RESOURCE_STATES states[] = { colorState, motionState, depthState };
    D3D12_RESOURCE_BARRIER batch[3] {};
    for (unsigned i = 0; i < 3; ++i)
    {
        batch[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        batch[i].Transition.pResource = resources[i];
        batch[i].Transition.StateBefore = states[i];
        batch[i].Transition.StateAfter = read;
        batch[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    list->ResourceBarrier(3, batch);
    for (unsigned i = 0; i < 3; ++i)
        _barrierTransitions.emplace_back(resources[i], states[i], read);
}

void IFeature_Dx12::RestoreBarriers(ID3D12GraphicsCommandList* InCommandList)
{
    if (_barrierTransitions.empty())
        return;

    // Submit consecutive restore transitions together, retaining reverse order.
    // No dispatch or other GPU operation occurs between these transitions.
    std::array<D3D12_RESOURCE_BARRIER, 16> batch {};
    UINT count = 0;
    for (const auto& [resource, before, after] : _barrierTransitions | std::views::reverse)
    {
        auto& barrier = batch[count++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.StateBefore = after;
        barrier.Transition.StateAfter = before;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (count == batch.size())
        {
            InCommandList->ResourceBarrier(count, batch.data());
            count = 0;
        }
    }
    if (count != 0)
        InCommandList->ResourceBarrier(count, batch.data());

    _barrierTransitions.clear();
}

bool IFeature_Dx12::CheckSubrect(SubrectSlot InSlot, const Subrect& InRect, ID3D12Resource* InResource)
{
    const auto desc = InResource->GetDesc();

    if (!SubrectFits(InSlot, InRect, desc.Width, desc.Height))
        return false;

    auto& copy = SubrectCopy[(size_t) InSlot];

    if (copy == nullptr)
        copy = std::make_unique<RC_Dx12>("Subrect Copy", Device, InSlot == SubrectSlot::Depth);

    if (!copy->IsInit())
        return false;

    // Track input and output scratch use, including the output-placement pass.
    _subrectLastUseMs[(size_t) InSlot] = GetTickCount64();
    return true;
}

ID3D12Resource* IFeature_Dx12::SubrectInput(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                                            SubrectSlot InSlot)
{
    const auto& rect = GetSubrect(InSlot);

    if (InResource == nullptr || !rect.HasOffset() || !CheckSubrect(InSlot, rect, InResource))
        return InResource;

    auto& copy = SubrectCopy[(size_t) InSlot];

    if (!copy->CreateBufferResource(Device, InResource, rect.Width, rect.Height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
    {
        return InResource;
    }

    copy->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    if (!copy->Dispatch(InCommandList, InResource, copy->Buffer(), rect.X, rect.Y, 0, 0, rect.Width, rect.Height))
        return InResource;

    copy->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    _subrectCopied[(size_t) InSlot] = copy->Buffer();
    return copy->Buffer();
}

ID3D12Resource* IFeature_Dx12::MaskInput(ID3D12Resource* InResource)
{
    if (InResource == nullptr)
        return nullptr;

    const auto format = InResource->GetDesc().Format;
    if (!RC_Formats::IsInteger(format))
        return InResource;

    WarnIntegerMask(format);
    return nullptr;
}

bool IFeature_Dx12::IsPadBuffer(ID3D12Resource* InResource) const
{
    return InResource != nullptr && std::ranges::any_of(PadCopy, [InResource](const auto& copy)
                                                        { return copy != nullptr && copy->Buffer() == InResource; });
}

ID3D12Resource* IFeature_Dx12::PadInput(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                                        PadSlot InSlot, uint32_t InWidth, uint32_t InHeight, uint32_t InPadWidth,
                                        uint32_t InPadHeight)
{
    auto& copy = PadCopy[InSlot];

    if (copy == nullptr)
        copy = std::make_unique<RC_Dx12>("Pad Copy", Device, InSlot == PadDepth);

    // Grows with dynamic resolution, the upscaler reads only the padded size from (0, 0)
    if (!copy->IsInit() ||
        !copy->CreateBufferResource(Device, InResource, InPadWidth, InPadHeight, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
    {
        return nullptr;
    }

    copy->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // Repeating the edges keeps the padding out of the view's border pixels
    if (!copy->Dispatch(InCommandList, InResource, copy->Buffer(), 0, 0, 0, 0, InWidth, InHeight, InPadWidth,
                        InPadHeight))
    {
        return nullptr;
    }

    copy->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return copy->Buffer();
}

bool IFeature_Dx12::CheckPadRecreation(NVSDK_NGX_Parameter* InParameters, uint32_t InUpscaleWidth,
                                       uint32_t InUpscaleHeight)
{
    if (InUpscaleWidth == 0 || InUpscaleHeight == 0)
        return false;

    // Padding only shrinks, a bigger upscale size needs the max size upscaler back
    unsigned int maxWidth = 0;
    unsigned int maxHeight = 0;
    InParameters->Get("FSR.maxUpscaleSize.width", &maxWidth);
    InParameters->Get("FSR.maxUpscaleSize.height", &maxHeight);

    if ((InUpscaleWidth > DisplayWidth() || InUpscaleHeight > DisplayHeight()) &&
        (DisplayWidth() < maxWidth || DisplayHeight() < maxHeight))
    {
        LOG_INFO("Upscale size {}x{} is bigger than {}x{}, recreating the upscaler for the max size", InUpscaleWidth,
                 InUpscaleHeight, DisplayWidth(), DisplayHeight());
        InParameters->Set("OptiScaler.PadExactUpscaleSize", 0);
        State::Instance().changeBackend[Handle()->Id] = true;
        return true;
    }

    if (InUpscaleWidth == DisplayWidth() && InUpscaleHeight == DisplayHeight())
    {
        _padStableFrames = 0;
        return false;
    }

    if (InUpscaleWidth != _padLastUpscaleWidth || InUpscaleHeight != _padLastUpscaleHeight)
    {
        _padLastUpscaleWidth = InUpscaleWidth;
        _padLastUpscaleHeight = InUpscaleHeight;
        _padStableFrames = 0;
        return false;
    }

    // Padded this frame too, the new upscaler takes over on the next one
    if (++_padStableFrames == PadStableFrames)
    {
        LOG_INFO("Upscale size {}x{} stayed the same for {} frames, recreating the upscaler for it", InUpscaleWidth,
                 InUpscaleHeight, PadStableFrames);
        InParameters->Set("OptiScaler.PadExactUpscaleSize", 1);
        InParameters->Set("OptiScaler.PadExactWidth", InUpscaleWidth);
        InParameters->Set("OptiScaler.PadExactHeight", InUpscaleHeight);
        State::Instance().changeBackend[Handle()->Id] = true;
    }

    return false;
}

bool IFeature_Dx12::PadInputs(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters,
                              uint32_t InUpscaleWidth, uint32_t InUpscaleHeight, PadRestore& OutRestore)
{
    if (InUpscaleWidth == 0 || InUpscaleHeight == 0 || InUpscaleWidth > DisplayWidth() ||
        InUpscaleHeight > DisplayHeight() || (InUpscaleWidth == DisplayWidth() && InUpscaleHeight == DisplayHeight()))
    {
        return false;
    }

    _lastPadUseMs = GetTickCount64();

    auto disablePadding = [&](const char* reason)
    {
        LOG_ERROR("Can't pad {}, recreating the upscaler for the upscale size", reason);
        RestorePadding(InParameters, OutRestore);
        OutRestore = {};

        // Also for the next upscaler, the FFX inputs set it on the game's parameters
        _padToMaxUpscaleSize = false;
        InParameters->Set("OptiScaler.PadToMaxUpscaleSize", 0);
        State::Instance().changeBackend[Handle()->Id] = true;
        return false;
    };

    unsigned int renderWidth = 0;
    unsigned int renderHeight = 0;

    if (InParameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &renderWidth) !=
            NVSDK_NGX_Result_Success ||
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &renderHeight) !=
            NVSDK_NGX_Result_Success ||
        renderWidth == 0 || renderHeight == 0)
    {
        return disablePadding("without a render size");
    }

    // Same pixel size as the upscale size's render, the upscaler can't take more than it was created with
    auto padWidth = (uint32_t) ((uint64_t) renderWidth * DisplayWidth() / InUpscaleWidth);
    auto padHeight = (uint32_t) ((uint64_t) renderHeight * DisplayHeight() / InUpscaleHeight);

    if (padWidth > _maxRenderWidth || padHeight > _maxRenderHeight)
    {
        if (!_padWarned)
        {
            LOG_WARN("Render {}x{} for upscale size {}x{} needs {}x{}, more than {}x{}, the view will be scaled",
                     renderWidth, renderHeight, InUpscaleWidth, InUpscaleHeight, padWidth, padHeight, _maxRenderWidth,
                     _maxRenderHeight);
            _padWarned = true;
        }

        padWidth = std::min(padWidth, _maxRenderWidth);
        padHeight = std::min(padHeight, _maxRenderHeight);
    }

    // Checked first, a missing crop would leave the max size output in the game's
    auto& outputCopy = PadCopy[PadOutput];

    if (outputCopy == nullptr)
        outputCopy = std::make_unique<RC_Dx12>("Pad Copy", Device);

    if (!outputCopy->IsInit())
        return disablePadding("the output");

    struct PadInputDesc
    {
        PadSlot Slot;
        const char* Name;
        std::optional<int32_t> Barrier;
    };

    // XeSS and the FSR 2 backends read the FFX masks
    const PadInputDesc inputs[] = {
        { PadColor, NVSDK_NGX_Parameter_Color, Config::Instance()->ColorResourceBarrier },
        { PadDepth, NVSDK_NGX_Parameter_Depth, Config::Instance()->DepthResourceBarrier },
        { PadMV, NVSDK_NGX_Parameter_MotionVectors, Config::Instance()->MVResourceBarrier },
        { PadMask, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, Config::Instance()->MaskResourceBarrier },
        { PadReactive, "FSR.reactive", Config::Instance()->MaskResourceBarrier },
        { PadTransparency, "FSR.transparencyAndComposition", Config::Instance()->MaskResourceBarrier },
    };

    for (const auto& input : inputs)
    {
        ID3D12Resource* resource = nullptr;
        if (InParameters->Get(input.Name, &resource) != NVSDK_NGX_Result_Success)
            InParameters->Get(input.Name, (void**) &resource);

        if (resource == nullptr || (input.Slot >= PadMask && MaskInput(resource) == nullptr))
            continue;

        // The FFX inputs pass the reactive mask as the bias mask too
        ID3D12Resource* padded = nullptr;
        for (const auto& [name, game, copy] : OutRestore.Resources)
        {
            if (game == resource)
                padded = copy;
        }

        if (padded == nullptr)
        {
            // The backends' barrier forwarding skips our copies, the game's resource gets it here
            if (input.Barrier.has_value())
            {
                ForwardBarrier(InCommandList, resource, (D3D12_RESOURCE_STATES) input.Barrier.value(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }

            // Display resolution motion vectors pad the upscale size to the max one
            padded = input.Slot == PadMV && !LowResMV() ? PadInput(InCommandList, resource, input.Slot, InUpscaleWidth,
                                                                   InUpscaleHeight, DisplayWidth(), DisplayHeight())
                                                        : PadInput(InCommandList, resource, input.Slot, renderWidth,
                                                                   renderHeight, padWidth, padHeight);
        }

        // A missing input would mix padded and unpadded sizes
        if (padded == nullptr)
            return disablePadding(input.Name);

        OutRestore.Resources.emplace_back(input.Name, resource, padded);
        InParameters->Set(input.Name, (void*) padded);
    }

    OutRestore.RenderWidth = renderWidth;
    OutRestore.RenderHeight = renderHeight;
    InParameters->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, padWidth);
    InParameters->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, padHeight);

    return true;
}

void IFeature_Dx12::RestorePadding(NVSDK_NGX_Parameter* InParameters, const PadRestore& InRestore)
{
    for (const auto& [name, resource, padded] : InRestore.Resources)
        InParameters->Set(name, (void*) resource);

    if (InRestore.RenderWidth != 0)
    {
        InParameters->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, InRestore.RenderWidth);
        InParameters->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, InRestore.RenderHeight);

        // The backend read the padded size, frame generation describes the game's resources with it
        _renderWidth = InRestore.RenderWidth;
        _renderHeight = InRestore.RenderHeight;
    }
}

bool IFeature_Dx12::Init(ID3D12Device* InDevice, ID3D12GraphicsCommandList* InCommandList,
                         NVSDK_NGX_Parameter* InParameters)
{
    Device = InDevice;
    SampleUpscalerMemory("before-init", true);

    auto result = InitInternal(InCommandList, InParameters);

    if (result)
    {
        if (!Config::Instance()->OverlayMenu.value_or_default() && (Imgui == nullptr || Imgui.get() == nullptr))
            Imgui = std::make_unique<Menu_Dx12>(Util::GetProcessWindow(), InDevice);

        // Skip the unused pipeline, descriptor heaps and timestamp resources until needed.
        OutputScaler.reset();
        if (Config::Instance()->OutputScalingEnabled.value_or_default())
            OutputScaler = std::make_unique<OS_Dx12>("Output Scaling", InDevice, (TargetWidth() < DisplayWidth()));
        _gtxCadence = {};
        _gtxStageOmitted = 0;
        _gpuStageStats = {};
        _lastGpuStageReportMs = 0;
        _fsrCost = {};
        _lastRcasUseMs = 0;
        RCAS = std::make_unique<RCAS_Dx12>("RCAS", InDevice);
        // FFX creates its bias shader only when a usable input mask requests it.
        // Other backends retain their existing allocation behavior.
        if (GetUpscalerType() != Upscaler::DLSS && GetUpscalerType() != Upscaler::DLSSD &&
            GetUpscalerType() != Upscaler::FFX)
            Bias = std::make_unique<Bias_Dx12>("Bias", InDevice);
        // Avoid allocating GPU descriptors and pipeline state for an unused diagnostic feature.
        if (Config::Instance()->MagnifierEnabled.value_or_default())
            Magnifier = std::make_unique<Magnifier_Dx12>("Magnifier", InDevice);

        UpscalerTime = std::make_unique<GpuTime_Dx12>(InDevice);
    }

    SampleUpscalerMemory(result ? "after-init" : "failed-init", true);
    return result;
}

bool IFeature_Dx12::Evaluate(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    // Frees deferred objects even when presents aren't hooked
    DeferredRelease::Collect();
    SampleUpscalerMemory("evaluate");

    _subrectCopied = {};

    // The padding forwards barriers before the backend
    _barrierTransitions.clear();

    if (!IsInited())
    {
        LOG_ERROR("Not inited!");
        return false;
    }

    if (Config::Instance()->OverrideSharpness.value_or_default())
        _sharpness = Config::Instance()->Sharpness.value_or_default();
    else
        _sharpness = GetSharpness(InParameters);

    if (_sharpness > 1.0f)
        _sharpness = 1.0f;

    // Those upcalers don't have their own sharpness so always need to use RCAS when sharpness is set
    auto upscaler = GetUpscalerType();
    bool useRcas = upscaler == Upscaler::XeSS ||
                   (upscaler == Upscaler::DLSS && Version() >= feature_version(2, 5, 1)) || upscaler == Upscaler::DLSSD;

    if (!useRcas)
        useRcas = Config::Instance()->RcasEnabled.value_or_default();

    if (_sharpness == 0.0f)
        useRcas = false;

    // Need RCAS for MAS
    if (!useRcas && (Config::Instance()->MotionSharpnessEnabled.value_or_default() &&
                     Config::Instance()->MotionSharpness.value_or_default() > 0.0f))
    {
        useRcas = true;
    }

    if (!RCAS->IsInit())
        useRcas = false;

    bool useOutputScaling =
        Config::Instance()->OutputScalingEnabled.value_or_default() && (LowResMV() || RenderWidth() == DisplayWidth());

    if (useOutputScaling && OutputScaler == nullptr)
    {
        OutputScaler = std::make_unique<OS_Dx12>("Output Scaling", Device, (TargetWidth() < DisplayWidth()));
        LOG_INFO("GTXLab: created output scaler on demand");
    }

    if (useOutputScaling && !OutputScaler->IsInit())
        useOutputScaling = false;

    // Smaller upscale sizes run at the max one, padded inputs and the upscale size cropped from the output
    PadRestore padRestore;
    unsigned int padUpscaleWidth = 0;
    unsigned int padUpscaleHeight = 0;
    const bool padding = _padToMaxUpscaleSize;

    if (padding)
    {
        InParameters->Get("FSR.upscaleSize.width", &padUpscaleWidth);
        InParameters->Get("FSR.upscaleSize.height", &padUpscaleHeight);

        if (CheckPadRecreation(InParameters, padUpscaleWidth, padUpscaleHeight))
            return true;
    }

    const bool padded =
        padding && PadInputs(InCommandList, InParameters, padUpscaleWidth, padUpscaleHeight, padRestore);

    // Recreated for the upscale size, this frame would be stretched
    if (padding && !_padToMaxUpscaleSize)
    {
        RestoreBarriers(InCommandList);
        return true;
    }

    ID3D12Resource* paramOutput = nullptr;
    ID3D12Resource* paramMotion = nullptr;
    InParameters->Get(NVSDK_NGX_Parameter_Output, &paramOutput);
    const auto motionResult = InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, &paramMotion);

    // GTXLab: FFX reads all input subrects in GetRenderResolution before
    // consuming them. Preflight only the output placement for this backend.
    // Keep the original path for other backends.
    Subrect outputRect {};
    if (upscaler == Upscaler::FFX)
    {
        outputRect.Width = DisplayWidth();
        outputRect.Height = DisplayHeight();
        if (_outputSubrects)
        {
            const auto& keys = SubrectBaseKeys[(size_t) SubrectSlot::Output];
            InParameters->Get(keys.first, &outputRect.X);
            InParameters->Get(keys.second, &outputRect.Y);
        }
    }
    else
    {
        ReadSubrects(InParameters);
        outputRect = GetSubrect(SubrectSlot::Output);
    }

    ID3D12Resource* paramDepth = nullptr;
    // Keep the pre-evaluation resource snapshot for all active sharpening
    // passes, including a live shader change; skip it when no RCAS pass runs.
    RcasFrameInputs frameInputs;
    if (useRcas)
    {
        if (InParameters->Get(NVSDK_NGX_Parameter_Depth, &paramDepth) == NVSDK_NGX_Result_Success)
            frameInputs.depth = paramDepth;
        if (motionResult == NVSDK_NGX_Result_Success)
            frameInputs.motion = paramMotion;
    }

    // Order is important as that's the order of shader dispatch
    // At most five passes: scaling, sharpening, magnifier, subrect placement and padding crop.
    // Keep pass storage on the stack rather than growing a heap vector on every evaluation.
    std::optional<std::array<ShaderPass, 5>> pipelineStorage;
    bool pairedTiming = false;
    size_t passCount = 0;
    auto addPass = [&](ShaderPass pass)
    {
        if (!pipelineStorage)
            pipelineStorage.emplace();
        (*pipelineStorage)[passCount++] = std::move(pass);
    };

    if (useOutputScaling)
    {
        addPass(
            { // Setup
              [&](ID3D12Resource* nextOutput) -> ID3D12Resource*
              {
                  if (OutputScaler->CreateBufferResource(Device, nextOutput, TargetWidth(), TargetHeight(),
                                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                  {
                      OutputScaler->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                      return OutputScaler->Buffer();
                  }
                  return nullptr;
              },

              // Dispatch
              [&](ID3D12Resource* input, ID3D12Resource* output) -> bool
              {
                  LOG_DEBUG("Scaling output...");
                  OutputScaler->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                  if (!OutputScaler->Dispatch(InCommandList, input, output))
                  {
                      Config::Instance()->OutputScalingEnabled.set_volatile_value(false);
                      State::Instance().changeBackend[Handle()->Id] = true;
                      return false;
                  }
                  return true;
              } });
    }

    _actualSharpness.reset();
    // Keep both large closures alive until the last post-pass. Storing a
    // reference_wrapper in each std::function avoids heap allocation every
    // frame, including the FFX -> OptiSharpen path. No callbacks escape.
    const auto setupRcas = [&](ID3D12Resource* nextOutput) -> ID3D12Resource*
    {
        // Same checks as Dispatch, a skipped pass must not take over the output
        _lastRcasUseMs = GetTickCount64();
        if (paramMotion && paramOutput &&
            RCAS->CreateBufferResource(Device, nextOutput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
            RCAS->CanRender())
        {
            // Disable any built-in sharpness shaders
            InParameters->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
            _actualSharpness = _sharpness;
            _sharpness = 0.0f;

            RCAS->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            return RCAS->Buffer();
        }
        return nullptr;
    };

    const auto dispatchRcas = [&](ID3D12Resource* input, ID3D12Resource* output) -> bool
    {
        if (!RCAS->CanRender() || !paramMotion || !paramOutput)
            return true;

        RCAS->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        RcasConstants rcasConstants {};

        rcasConstants.Sharpness = _actualSharpness.value_or(_sharpness);
        rcasConstants.DepthIsLinear = DepthLinear();
        rcasConstants.DepthIsReversed = DepthInverted();
        rcasConstants.IsHdr = IsHdr();

        // Restore value
        _sharpness = _actualSharpness.value_or(_sharpness);
        _actualSharpness.reset();

        if (frameInputs.haveScale)
        {
            rcasConstants.MvScaleX = frameInputs.scaleX;
            rcasConstants.MvScaleY = frameInputs.scaleY;
        }
        else
        {
            InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &rcasConstants.MvScaleX);
            InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &rcasConstants.MvScaleY);
        }

        // GTXLab: only depth-aware sharpening consumes camera planes and depth.
        const auto shader = Config::Instance()->SharpnessShader.value_or_default();
        const bool needsDepth =
            shader == SharpenShader::DepthAwareDAS || shader == SharpenShader::DepthAware;
        if (needsDepth)
        {
            float nearPlane = 0.0f;
            float farPlane = 0.0f;
            if (InParameters->Get("DLSSG.CameraNear", &nearPlane) == NVSDK_NGX_Result_Success &&
                InParameters->Get("DLSSG.CameraFar", &farPlane) == NVSDK_NGX_Result_Success)
            {
                rcasConstants.CameraNear = nearPlane;
                rcasConstants.CameraFar = farPlane;
            }
            else
            {
                rcasConstants.CameraNear = Config::Instance()->FsrCameraNear.value_or_default();
                rcasConstants.CameraFar = Config::Instance()->FsrCameraFar.value_or_default();
            }
        }

        // RCAS works on the view at (0, 0), reuse the backend's copies or crop for native subrect backends
        auto viewInput = [&](SubrectSlot slot, ID3D12Resource* resource)
        {
            auto copied = _subrectCopied[(size_t) slot];
            return copied != nullptr ? copied : SubrectInput(InCommandList, resource, slot);
        };

        auto depth = needsDepth ? viewInput(SubrectSlot::Depth, paramDepth) : nullptr;
        if (!RCAS->Dispatch(InCommandList, input, viewInput(SubrectSlot::MV, paramMotion), rcasConstants,
                            output, depth, !pairedTiming))
        {
            Config::Instance()->RcasEnabled.set_volatile_value(false);
            return false;
        }
        return true;
    };

    // Create on demand if the user enables the magnifier after initialization.
    if (Magnifier == nullptr && Config::Instance()->MagnifierEnabled.value_or_default())
        Magnifier = std::make_unique<Magnifier_Dx12>("Magnifier", Device);

    // GTXLab V1.9: the single sharpening pass needs neither a generic
    // callback chain nor five pairs of std::function objects. Keep the same
    // lambdas, resource states and timer split as the general path.
    const bool magnify = Magnifier != nullptr && Magnifier->ShouldRun();
    const bool needsPlacement = paramOutput && PlacesOutput(outputRect, passCount != 0 || useRcas || magnify) &&
                                CheckSubrect(SubrectSlot::Output, outputRect, paramOutput);
    // XeSS + one sharpening pass can use the same split timestamp and
    // one resolve as FFX. Leave all complex or padded XeSS pipelines intact.
    const bool directBackend = upscaler == Upscaler::FFX || (upscaler == Upscaler::XeSS && !padding);
    const bool directRcas = directBackend && useRcas && !useOutputScaling && !magnify && !needsPlacement && !padded;
    if (useRcas && !directRcas)
        addPass({ std::cref(setupRcas), std::cref(dispatchRcas) });

    if (magnify)
    {
        addPass(
            { // Setup
              [&](ID3D12Resource* nextOutput) -> ID3D12Resource*
              {
                  // Same checks as Dispatch, a skipped pass must not take over the output
                  if (paramMotion && paramOutput &&
                      Magnifier->CreateBufferResource(Device, nextOutput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
                      Magnifier->CanRender())
                  {
                      Magnifier->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                      return Magnifier->Buffer();
                  }

                  return nullptr;
              },

              // Dispatch
              [&](ID3D12Resource* input, ID3D12Resource* output) -> bool
              {
                  if (!Magnifier->CanRender() || !paramMotion || !paramOutput)
                      return true;

                  Magnifier->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                  return Magnifier->Dispatch(InCommandList, input, output);
              } });
    }

    bool placeOutput = false;

    if (needsPlacement)
    {
        // By value, the lambdas run after this scope
        RC_Dx12* copy = SubrectCopy[(size_t) SubrectSlot::Output].get();

        addPass({ // Setup
                             [&, copy](ID3D12Resource* nextOutput) -> ID3D12Resource*
                             {
                                 // Exact, output scaling and RCAS size their work by it
                                 if (!copy->CreateBufferResource(Device, nextOutput, outputRect.Width,
                                                                 outputRect.Height,
                                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, false))
                                 {
                                     return nullptr;
                                 }

                                 copy->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                 placeOutput = true;
                                 return copy->Buffer();
                             },

                             // Dispatch
                             [&, copy](ID3D12Resource* input, ID3D12Resource* output) -> bool
                             {
                                 copy->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                                 return copy->Dispatch(InCommandList, input, output, 0, 0, outputRect.X, outputRect.Y,
                                                       outputRect.Width, outputRect.Height);
                             } });
    }

    if (padded && paramOutput)
    {
        // By value, the lambdas run after this scope. PadInputs checked it's ready.
        RC_Dx12* copy = PadCopy[PadOutput].get();

        addPass({ // Setup
                             [&, copy](ID3D12Resource* nextOutput) -> ID3D12Resource*
                             {
                                 // Exact, output scaling and RCAS size their work by it
                                 if (!copy->CreateBufferResource(Device, nextOutput, DisplayWidth(), DisplayHeight(),
                                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, false))
                                 {
                                     return nullptr;
                                 }

                                 copy->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                 return copy->Buffer();
                             },

                             // Dispatch
                             [&, copy](ID3D12Resource* input, ID3D12Resource* output) -> bool
                             {
                                 copy->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                                 return copy->Dispatch(InCommandList, input, output, 0, 0, 0, 0, padUpscaleWidth,
                                                       padUpscaleHeight);
                             } });
    }

    std::span<ShaderPass> pipeline;
    if (pipelineStorage)
        pipeline = std::span<ShaderPass>(pipelineStorage->data(), passCount);

    // RCAS setup and DLSS zero the game's sharpness, restored after EvaluateInternal
    float originalSharpness = 0.0f;
    bool hasSharpness =
        InParameters->Get(NVSDK_NGX_Parameter_Sharpness, &originalSharpness) == NVSDK_NGX_Result_Success;

    // Iterate BACKWARDS to establish where each shader needs to pull its input from
    ID3D12Resource* directInput = directRcas ? setupRcas(paramOutput) : nullptr;
    ID3D12Resource* currentTarget = directInput ? directInput : paramOutput;
    for (auto it = pipeline.rbegin(); it != pipeline.rend(); ++it)
    {
        ID3D12Resource* requiredInput = it->Setup(currentTarget);
        if (requiredInput)
        {
            it->outputBuffer = currentTarget;
            it->inputBuffer = requiredInput;
            currentTarget = requiredInput; // Shift the target back for the next previous stage
        }
    }

    // Upscaler will write to the first active shader, or just output
    InParameters->Set(NVSDK_NGX_Parameter_Output, currentTarget);

    if (placeOutput)
        SetSubrectBase(InParameters, SubrectSlot::Output, 0, 0);

    const bool primary = State::Instance().currentFeature == this && State::Instance().gameName == "Starfield";
    static const bool fullTiming = [] {
        wchar_t setting[2] {};
        return GetEnvironmentVariableW(L"GTXLAB_FULL_STAGE_TIMING", setting, 2) == 1 && setting[0] == L'1';
    }();
    const bool measure = _gtxCadence.Measure(primary && upscaler == Upscaler::XeSS && directInput &&
                                             paramOutput && !fullTiming && !State::Instance().xessDebug &&
                                             !State::Instance().GtxUpscalerTransitionPending());
    if (measure)
        UpscalerTime->Start(InCommandList);
    else
    {
        UpscalerTime->Skip();
        ++_gtxStageOmitted;
    }

    // Game's real output, our pass buffers track their own state
    std::optional<int32_t> outputBarrier = Config::Instance()->OutputResourceBarrier;
    if (paramOutput && outputBarrier.has_value() && upscaler != Upscaler::DLSS && upscaler != Upscaler::DLSSD)
    {
        ForwardBarrier(InCommandList, paramOutput, (D3D12_RESOURCE_STATES) outputBarrier.value(),
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    auto evalResult = [&]()
    {
        GTXLabFsrResidency::Dispatch scope;
        // Direct FFX/XeSS sharpening changes only output and sharpness. Reuse
        // successful reads of untouched keys, never the substituted target.
        if (directInput && !padding)
            return EvaluateWithRcas(InCommandList, InParameters, frameInputs);
        return EvaluateInternal(InCommandList, InParameters);
    }();

    // The common FFX -> sharpening path has just one post-pass. Keep its
    // transition inside stage two and resolve all timestamps after that pass.
    pairedTiming = evalResult && directInput && paramOutput;
    if (measure)
    {
        if (pairedTiming)
            UpscalerTime->Split(InCommandList);
        else
            UpscalerTime->End(InCommandList);
    }

    InParameters->Set(NVSDK_NGX_Parameter_Output, paramOutput);

    if (padded)
        RestorePadding(InParameters, padRestore);

    if (placeOutput)
        SetSubrectBase(InParameters, SubrectSlot::Output, outputRect.X, outputRect.Y);

    if (hasSharpness)
        InParameters->Set(NVSDK_NGX_Parameter_Sharpness, originalSharpness);

    if (!evalResult)
    {
        RestoreBarriers(InCommandList);
        return false;
    }

    if (pairedTiming)
    {
        const bool dispatched = dispatchRcas(directInput, paramOutput);
        if (measure)
            UpscalerTime->End(InCommandList);
        if (!dispatched)
        {
            RestoreBarriers(InCommandList);
            return true;
        }
    }

    // Iterate FORWARDS to execute the shaders in the defined order
    for (auto& pass : pipeline)
    {
        if (pass.inputBuffer && pass.outputBuffer)
        {
            const auto dispatched = pass.Dispatch(pass.inputBuffer, pass.outputBuffer);
            if (!dispatched)
            {
                RestoreBarriers(InCommandList);
                return true;
            }
        }
    }

    // imgui
    if (!Config::Instance()->OverlayMenu.value_or_default() && _frameCount > 30)
    {
        if (Imgui != nullptr && Imgui.get() != nullptr)
        {
            if (Imgui->IsHandleDifferent())
            {
                Imgui.reset();
            }
            else
                Imgui->Render(InCommandList, paramOutput);
        }
        else
        {
            if (Imgui == nullptr || Imgui.get() == nullptr)
                Imgui = std::make_unique<Menu_Dx12>(GetForegroundWindow(), Device);
        }
    }

    // After Imgui, which expects the output in UAV
    RestoreBarriers(InCommandList);
    if (primary && evalResult)
        GTXLabFramePolicy::Publish(upscaler == Upscaler::XeSS ? 1u : upscaler == Upscaler::FFX ? 2u : 3u);

    return evalResult;
}

std::optional<double> IFeature_Dx12::ReadUpscalerTime(void* commandQueueVoid)
{
    if (!UpscalerTime || !RCAS || commandQueueVoid == nullptr)
        return std::nullopt;

    ID3D12CommandQueue* commandQueue = (ID3D12CommandQueue*) commandQueueVoid;

    lastUpscalerTime = UpscalerTime->ReadGpuTime(commandQueue, &lastRcasTime);
    if (!lastRcasTime)
        lastRcasTime = RCAS->ReadGpuTime(commandQueue);
    lastOutputScalingTime = OutputScaler ? OutputScaler->ReadGpuTime(commandQueue) : std::nullopt;
    ReportGpuStageTimes();

    return sumOpts(lastUpscalerTime, lastRcasTime, lastOutputScalingTime);
}

UINT64 IFeature_Dx12::ScratchAllocationBytes(ID3D12Resource* resource) const
{
    if (!Device || !resource)
        return 0;
    const auto desc = resource->GetDesc();
    const auto info = Device->GetResourceAllocationInfo(0, 1, &desc);
    return info.SizeInBytes == UINT64_MAX ? 0 : info.SizeInBytes;
}

void IFeature_Dx12::SampleUpscalerMemory(const char* phase, bool force)
{
    if (Device == nullptr)
        return;

    const auto now = GetTickCount64();
    if (!force && _gtxMemorySampleMs != 0 && now - _gtxMemorySampleMs < 2000)
        return;
    _gtxMemorySampleMs = now;

    const auto luid = Device->GetAdapterLuid();
    if (!_gtxMemoryAdapter || _gtxMemoryLuid.LowPart != luid.LowPart ||
        _gtxMemoryLuid.HighPart != luid.HighPart)
    {
        _gtxMemoryAdapter.Reset();
        // Use the existing DXGI proxy's factory entry point; never create another D3D device.
        auto createFactory = DxgiProxy::CreateDxgiFactory1_();
        if (createFactory == nullptr)
            return;

        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
        if (FAILED(createFactory(__uuidof(IDXGIFactory1), factory.GetAddressOf())) || !factory ||
            FAILED(factory.As(&factory4)) || !factory4 ||
            FAILED(factory4->EnumAdapterByLuid(luid, IID_PPV_ARGS(_gtxMemoryAdapter.GetAddressOf()))) ||
            !_gtxMemoryAdapter)
        {
            _gtxMemoryAdapter.Reset();
            return;
        }

        _gtxMemoryLuid = luid;
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO local {};
    DXGI_QUERY_VIDEO_MEMORY_INFO nonlocal {};
    const auto hrLocal = _gtxMemoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
    const auto hrNonlocal = _gtxMemoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal);
    if (FAILED(hrLocal))
    {
        _gtxMemoryAdapter.Reset();
        return;
    }

    // Scope the first-dispatch allocation hint to this thread and this
    // invocation. A failed budget query or unrelated evaluation cannot arm it.
    if (force && phase && std::strcmp(phase, "before-first-ffx-dispatch") == 0 &&
        GTXLabFsrResidency::NearBudget(local.Budget, local.CurrentUsage) &&
        GetUpscalerType() == Upscaler::FFX && RenderWidth() == 1920 && RenderHeight() == 1080 &&
        TargetWidth() == 1920 && TargetHeight() == 1080 &&
        State::Instance().gameName == "Starfield" && State::Instance().activeFgInput == FGInput::DLSSG &&
        State::Instance().activeFgOutput == FGOutput::XeFG &&
        Config::Instance()->GTXLabScratchPriority.value_or_default() && GTXLabFsrResidency::Enabled())
    {
        GTXLabFsrResidency::Dispatch::Arm();
        LOG_INFO("GTXLab FSR buffer priority eligible: used_MiB={} budget_MiB={}",
                 local.CurrentUsage >> 20, local.Budget >> 20);
    }

    // Start reclaiming eligible private scratch before the process exceeds its
    // local budget. Require consecutive near-budget samples; actual excess
    // still triggers the existing immediate cleanup path. Never evict a game
    // allocation, shrink active histories or reduce render dimensions.
    // On small local budgets, allow two samples of lead time below 256 MiB.
    // All retirement is private and deferred. Do not force residency changes.
    constexpr UINT64 unit = 1024ull * 1024ull;
    const UINT64 ReserveBytes = local.Budget <= 4096ull * unit ? 256ull * unit : 128ull * unit;
    const bool overBudget = local.Budget != 0 && local.CurrentUsage > local.Budget;
    const bool lowHeadroom = local.Budget != 0 &&
                             (overBudget || local.Budget - local.CurrentUsage <= ReserveBytes);
    if (!force)
    {
        if (lowHeadroom)
            _gtxLowHeadroomSamples = std::min(_gtxLowHeadroomSamples + 1u, 2u);
        else
            _gtxLowHeadroomSamples = 0;
    }
    const bool reclaimScratch = overBudget || (lowHeadroom && _gtxLowHeadroomSamples >= 2);

    const bool severe = overBudget && local.CurrentUsage - local.Budget >= 64ull * unit;
    const auto idleMs = severe ? 6000ull : 15000ull;
    if (!force && reclaimScratch && RCAS && RCAS->Buffer() && _lastRcasUseMs &&
        now - _lastRcasUseMs >= idleMs)
    {
        const auto bytes = ScratchAllocationBytes(RCAS->Buffer());
        RCAS->RetireIdleBuffer();
        _lastRcasUseMs = 0;
        LOG_INFO("GTXLab VRAM trim: rcas_KiB={} over_MiB={}", bytes / 1024,
                 overBudget ? (local.CurrentUsage - local.Budget) / unit : 0);
    }

    // Retire only idle padding, never change the requested image.
    // Sample runs before Evaluate builds the next command list's pass graph.
    // The existing RC_Dx12 destructor defers GPU object release.
    if (!force && reclaimScratch &&
        _lastPadUseMs != 0 && now - _lastPadUseMs >= idleMs)
    {
        unsigned int retired = 0;
        for (auto& copy : PadCopy)
        {
            if (copy != nullptr)
            {
                copy.reset();
                ++retired;
            }
        }
        _lastPadUseMs = 0;
        if (retired != 0)
            LOG_INFO("GTXLab: retired {} idle padding resources under memory pressure", retired);
    }

    // Under sustained game-process pressure, retire only optional helpers
    // whose settings are disabled. Their destructors defer GPU resource
    // releases; Evaluate recreates them on demand if enabled again.
    // Do not evict game resources, active FSR history, or XeFG resources.
    if (!force && reclaimScratch)
    {
        // Reclaim private subrect scratch only after sustained inactivity.
        // The existing RC_Dx12 destructor uses deferred GPU release.
        for (size_t slot = 0; slot < SubrectCopy.size(); ++slot)
        {
            if (SubrectCopy[slot] && _subrectLastUseMs[slot] != 0 &&
                now - _subrectLastUseMs[slot] >= idleMs)
            {
                SubrectCopy[slot].reset();
                _subrectCopied[slot] = nullptr;
                _subrectLastUseMs[slot] = 0;
                LOG_INFO("GTXLab: retired idle subrect scratch slot {}", slot);
            }
        }

        if (OutputScaler && !Config::Instance()->OutputScalingEnabled.value_or_default())
        {
            OutputScaler.reset();
            lastOutputScalingTime.reset();
            LOG_INFO("GTXLab menu recovery: retired disabled output scaler");
        }
        if (Magnifier && !Config::Instance()->MagnifierEnabled.value_or_default())
        {
            Magnifier.reset();
            LOG_INFO("GTXLab menu recovery: retired disabled magnifier");
        }
    }

    constexpr UINT64 MiB = 1024ull * 1024ull;
    if (!force)
        D3D12Hooks::ReportResourceIntelligence(local.CurrentUsage, local.Budget,
                                               SUCCEEDED(hrNonlocal) ? nonlocal.CurrentUsage : 0ull);
    if (!force)
    {
        UINT64 padBytes = 0, subrectBytes = 0;
        for (const auto& copy : PadCopy)
            if (copy)
                padBytes += ScratchAllocationBytes(copy->Buffer());
        for (const auto& copy : SubrectCopy)
            if (copy)
                subrectBytes += ScratchAllocationBytes(copy->Buffer());
        const auto rcasBytes = RCAS ? ScratchAllocationBytes(RCAS->Buffer()) : 0;
        const auto scalerBytes = OutputScaler ? ScratchAllocationBytes(OutputScaler->Buffer()) : 0;
        const auto magnifierBytes = Magnifier ? ScratchAllocationBytes(Magnifier->Buffer()) : 0;
        const auto backendBytes = BackendScratchAllocationBytes(reclaimScratch, now);
        LOG_INFO("GTXLab scratch allocation KiB: rcas={} pad={} subrect={} scaler={} magnifier={} backend={} total={}",
                 rcasBytes / 1024, padBytes / 1024, subrectBytes / 1024, scalerBytes / 1024,
                 magnifierBytes / 1024, backendBytes / 1024,
                 (rcasBytes + padBytes + subrectBytes + scalerBytes + magnifierBytes + backendBytes) / 1024);
    }
    LOG_INFO("GTXLab SR memory: phase={} feature={:X} fg_output={} local={} budget={} over={} nonlocal={} nonlocal_valid={}",
             phase, reinterpret_cast<uintptr_t>(this), static_cast<int>(State::Instance().activeFgOutput),
             local.CurrentUsage / MiB, local.Budget / MiB,
             (local.CurrentUsage > local.Budget ? local.CurrentUsage - local.Budget : 0) / MiB,
             SUCCEEDED(hrNonlocal) ? nonlocal.CurrentUsage / MiB : 0ull, SUCCEEDED(hrNonlocal));
}

void IFeature_Dx12::ObserveFsrCost(ULONGLONG now, double ms)
{
    auto& state = State::Instance();
    if (state.currentFeature != this || GetUpscalerType() != Upscaler::FFX)
        return;

    auto& cost = _fsrCost;
    // Same render thread, adapter object, FFX model, preset and dimensions only.
    // No reference crosses a thread switch. Never carry resources or frame history.
    static thread_local GTXLabRestart::Reference reference;
    const auto key = [&]()
    {
        auto* cfg = Config::Instance();
        return GTXLabRestart::Reference {
            reinterpret_cast<std::uintptr_t>(Device), cost.width, cost.height, cost.targetWidth, cost.targetHeight,
            cfg->Fsr4Model.has_value() ? static_cast<unsigned>(*cfg->Fsr4Model) : ~0u,
            cfg->Fsr4Preset.value_or(~0u), static_cast<unsigned>(cfg->Fsr4GpuSupport.value_or_default())
        };
    };
    if (cost.width != RenderWidth() || cost.height != RenderHeight() || cost.targetWidth != TargetWidth() ||
        cost.targetHeight != TargetHeight() || (cost.lastMs && now - cost.lastMs > 60000))
    {
        cost = {};
        cost.width = RenderWidth();
        cost.height = RenderHeight();
        cost.targetWidth = TargetWidth();
        cost.targetHeight = TargetHeight();
        GTXLabRestart::corroborated.store(0, std::memory_order_relaxed);
        if (state.gameName == "Starfield" && reference.Matches(key(), now))
        {
            cost.restarted = now;
            LOG_INFO("GTXLab matched FSR restart: reference_ms={:.3f} age_ms={}",
                     reference.baseline, now - reference.trained);
        }
        else
            reference = {};
        state.gtxFsrSlowBlockMs.store(0, std::memory_order_relaxed);
    }

    // Drop a partial block across a pause. Allow up to 22 s after recreation
    // so the first slow frames cannot train their own reference.
    if (cost.lastMs && now - cost.lastMs >= 1000)
    {
        cost.gapMs = now;
        cost.restartBlocks = cost.restartElevated = 0;
        GTXLabRestart::corroborated.store(0, std::memory_order_relaxed);
        cost.sum = 0.0;
        cost.samples = cost.elevated = 0;
        state.gtxFsrSlowBlockMs.store(0, std::memory_order_relaxed);
    }
    cost.lastMs = now;
    cost.sum += ms;
    if (ms >= 1.25 * cost.baseline)
        ++cost.elevated;
    if (cost.restarted && ms >= 1.25 * reference.baseline)
        ++cost.restartElevated;
    if (++cost.samples < 16)
        return;

    const double avg = cost.sum / cost.samples;
    if (cost.restarted)
    {
        if (now - cost.restarted > 22000 || !reference.Matches(key(), now))
        {
            cost.restarted = 0;
            GTXLabRestart::corroborated.store(0, std::memory_order_relaxed);
        }
        else
        {
            // Two consecutive blocks. Neither a creation spike nor a single
            // long sample can qualify. This does not feed the ordinary gap gate.
            const bool high = cost.restartElevated >= 12 && avg >= 1.35 * reference.baseline;
            cost.restartBlocks = high ? cost.restartBlocks + 1 : 0;
            GTXLabRestart::corroborated.store(cost.restartBlocks >= 2 ? now : 0, std::memory_order_relaxed);
            if (cost.restartBlocks == 2)
                LOG_INFO("GTXLab FSR restart confirmed: baseline_ms={:.3f} block_ms={:.3f}",
                         reference.baseline, avg);
        }
        cost.restartElevated = 0;
    }
    if (cost.gapMs && now - cost.gapMs <= 15000 && cost.blocks >= 6)
    {
        // A single expensive frame must not certify an entire block.
        const bool high = cost.elevated >= 12 && avg >= 1.35 * cost.baseline;
        state.gtxFsrSlowBlockMs.store(high ? now : 0, std::memory_order_relaxed);
        if (high)
            LOG_INFO("GTXLab post-gap FSR: baseline_ms={:.3f} block_ms={:.3f} elevated={}/16", cost.baseline, avg,
                     cost.elevated);
    }
    else
    {
        cost.baseline = cost.blocks ? 0.875 * cost.baseline + 0.125 * avg : avg;
        cost.blocks = std::min(cost.blocks + 1, 100u);
        if (!cost.restarted && cost.blocks >= 6 && state.gameName == "Starfield")
        {
            reference = key();
            reference.trained = now;
            reference.baseline = cost.baseline;
        }
    }
    cost.sum = 0.0;
    cost.samples = cost.elevated = 0;
}

void IFeature_Dx12::ReportGpuStageTimes()
{
    const std::array<std::optional<double>, 3> values { lastUpscalerTime, lastRcasTime, lastOutputScalingTime };
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (!values[i] || !std::isfinite(*values[i]) || *values[i] <= 0.0)
            continue;
        auto& stats = _gpuStageStats[i];
        stats.sum += *values[i];
        stats.peak = std::max(stats.peak, *values[i]);
        ++stats.count;
    }

    const auto now = GetTickCount64();
    if (lastUpscalerTime && std::isfinite(*lastUpscalerTime) && *lastUpscalerTime > 0.0 && *lastUpscalerTime < 250.0)
        ObserveFsrCost(now, *lastUpscalerTime);
    if (_lastGpuStageReportMs == 0)
    {
        _lastGpuStageReportMs = now;
        return;
    }
    if (now - _lastGpuStageReportMs < 5000)
        return;

    const auto mean = [](const GpuStageStats& s) { return s.count ? s.sum / s.count : 0.0; };
    const auto& u = _gpuStageStats[0];
    const auto& r = _gpuStageStats[1];
    const auto& o = _gpuStageStats[2];
    if (u.count || r.count || o.count)
    {
        LOG_INFO("GTXLab GPU stages (ms): upscaler_n={} avg={:.3f} peak={:.3f}; sharpen_n={} avg={:.3f} peak={:.3f}; output_n={} avg={:.3f} peak={:.3f}",
                 u.count, mean(u), u.peak, r.count, mean(r), r.peak, o.count, mean(o), o.peak);
    }
    if (_gtxStageOmitted)
    {
        LOG_INFO("GTXLab XeSS stage sampling: skipped_pairs={}", _gtxStageOmitted);
        _gtxStageOmitted = 0;
    }
    _gpuStageStats = {};
    _lastGpuStageReportMs = now;
}

void IFeature_Dx12::ReadDetailedGpuTimes(void* commandQueueVoid, std::vector<DetailedGpuTime>& detailedGpuTimes)
{
    ID3D12CommandQueue* commandQueue = (ID3D12CommandQueue*) commandQueueVoid;

    detailedGpuTimes.clear();

    // Do not call ReadGpuTime twice for shaders
    if (lastUpscalerTime)
        detailedGpuTimes.emplace_back(DetailedGpuTime { ShortName(), lastUpscalerTime.value(), true });

    if (lastRcasTime)
        detailedGpuTimes.emplace_back(DetailedGpuTime { RCAS->TimedShaderName(), lastRcasTime.value(), true });

    if (OutputScaler && lastOutputScalingTime)
        detailedGpuTimes.emplace_back(DetailedGpuTime { OutputScaler->Name(), lastOutputScalingTime.value(), true });

    if (Magnifier != nullptr)
    {
        auto magnifierTime = Magnifier->ReadGpuTime(commandQueue);

        if (magnifierTime)
            detailedGpuTimes.emplace_back(DetailedGpuTime { Magnifier->Name(), magnifierTime.value(), false });
    }
}

IFeature_Dx12::IFeature_Dx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters) {}

IFeature_Dx12::~IFeature_Dx12()
{
    if (State::Instance().isShuttingDown)
        return;

    Imgui.reset();
    OutputScaler.reset();
    RCAS.reset();
    Bias.reset();
}
