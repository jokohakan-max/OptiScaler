#include <pch.h>
#include <Config.h>
#include <Util.h>
#include <proxies/FfxApi_Proxy.h>
#include "FFXFeature_Dx12.h"
#include <misc/DeferredRelease.h>
#include <fsr4/FSR4Models.h>
#include "MathUtils.h"
#include <chrono>

using namespace OptiMath;

NVSDK_NGX_Parameter* FFXFeatureDx12::SetParameters(NVSDK_NGX_Parameter* InParameters)
{
    InParameters->Set("OptiScaler.SupportsUpscaleSize", true);
    return InParameters;
}

FFXFeatureDx12::FFXFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters,
                               const std::string& customUpscaler)
    : FFXFeature(InHandleId, InParameters), IFeature_Dx12(InHandleId, InParameters),
      IFeature(InHandleId, SetParameters(InParameters))
{
    // Regular dlls go first, so their name lookups don't find the custom dll
    FfxApiProxy::InitFfxDx12();

    if (customUpscaler.empty())
    {
        _moduleLoaded = FfxApiProxy::IsSRReady();
    }
    else
    {
        _customUpscaler = FfxApiProxy::LoadCustomUpscalerDx12(customUpscaler);
        _moduleLoaded = _customUpscaler != nullptr;

        if (!_moduleLoaded)
            ImGui::InsertNotification(
                { ImGuiToastType::Error, 10000, "Can't load custom upscaler %s", customUpscaler.c_str() });
    }

    if (_moduleLoaded)
        LOG_INFO("amd_fidelityfx_dx12.dll methods loaded!");
    else
        LOG_ERROR("can't load amd_fidelityfx_dx12.dll methods!");
}

bool FFXFeatureDx12::InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    LOG_DEBUG("FFXFeatureDx12::Init");

    if (IsInited())
        return true;

    return InitFFX(InParameters);
}

bool FFXFeatureDx12::EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    return EvaluateInternal(InCommandList, InParameters, nullptr);
}

bool FFXFeatureDx12::EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters,
                                      RcasFrameInputs* inputs)
{
    LOG_FUNC();

    auto& cfg = *Config::Instance();

    struct ffxDispatchDescUpscale params = { 0 };
    params.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;

    params.flags = 0;

    const bool debugView = cfg.FsrDebugView.value_or_default();
    if (debugView)
    {
        params.flags |= FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW;
    }

    if (cfg.FsrNonLinearPQ.value_or_default())
        params.flags |= FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ;
    else if (cfg.FsrNonLinearSRGB.value_or_default())
        params.flags |= FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

    const auto jitterX = InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &params.jitterOffset.x);
    const auto jitterY = InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &params.jitterOffset.y);

    params.enableSharpening = _sharpness > 0.0f;
    params.sharpness = _sharpness;

    // Force enable RCAS when in FSR4 debug view mode
    // it crashes when sharpening is disabled
    // Debug view expects RCAS output (now sure why)
    if (Version() >= feature_version { 4, 0, 2 } && debugView && !params.enableSharpening)
    {
        params.enableSharpening = true;
        params.sharpness = 0.01f;
    }

    LOG_DEBUG("Jitter Offset: {0}x{1}", params.jitterOffset.x, params.jitterOffset.y);

    unsigned int reset = 0;
    InParameters->Get(NVSDK_NGX_Parameter_Reset, &reset);
    params.reset = (reset == 1);

    const std::pair<float, float> offset { params.jitterOffset.x, params.jitterOffset.y };
    const bool haveJitter = jitterX == NVSDK_NGX_Result_Success && jitterY == NVSDK_NGX_Result_Success;
    GetRenderResolution(InParameters, &params.renderSize.width, &params.renderSize.height, haveJitter ? &offset : nullptr);

    if (_loggedRenderWidth != params.renderSize.width || _loggedRenderHeight != params.renderSize.height)
    {
        unsigned int rawWidth = 0, rawHeight = 0, createWidth = 0, createHeight = 0;
        const bool rawW = InParameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &rawWidth) ==
                          NVSDK_NGX_Result_Success;
        const bool rawH = InParameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &rawHeight) ==
                          NVSDK_NGX_Result_Success;
        InParameters->Get(NVSDK_NGX_Parameter_Width, &createWidth);
        InParameters->Get(NVSDK_NGX_Parameter_Height, &createHeight);
        LOG_INFO("GTXLab FSR dimensions: raw_subrect={}x{} valid={}x{} parameter_size={}x{} effective={}x{} output={}x{}",
                 rawWidth, rawHeight, rawW, rawH, createWidth, createHeight, params.renderSize.width,
                 params.renderSize.height, TargetWidth(), TargetHeight());
        _loggedRenderWidth = params.renderSize.width;
        _loggedRenderHeight = params.renderSize.height;
    }
    LOG_DEBUG("Input Resolution: {0}x{1}", params.renderSize.width, params.renderSize.height);

    params.commandList = InCommandList;

    ID3D12Resource* paramColor = nullptr;
    ID3D12Resource* fusedClampSource = nullptr;
    if (InParameters->Get(NVSDK_NGX_Parameter_Color, &paramColor) != NVSDK_NGX_Result_Success)
        InParameters->Get(NVSDK_NGX_Parameter_Color, (void**) &paramColor);

    if (paramColor)
    {
        if (!_firstDispatchLogged)
        {
            const auto desc = paramColor->GetDesc();
            LOG_INFO("GTXLab FSR physical input: kind=color size={}x{} format={} mips={} samples={} effective={}x{}",
                     desc.Width, desc.Height, static_cast<unsigned>(desc.Format), desc.MipLevels,
                     desc.SampleDesc.Count, params.renderSize.width, params.renderSize.height);
        }
        LOG_DEBUG("Color exist..");

        if (std::optional<int32_t> barrier = cfg.ColorResourceBarrier; barrier.has_value())
        {
            ForwardBarrier(InCommandList, paramColor, (D3D12_RESOURCE_STATES) barrier.value(),
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        else if (State::Instance().NVNGX_Engine == NVSDK_NGX_ENGINE_TYPE_UNREAL ||
                 State::Instance().gameQuirks & GameQuirk::ForceUnrealEngine)
        {
            cfg.ColorResourceBarrier.set_volatile_value(D3D12_RESOURCE_STATE_RENDER_TARGET);
            ForwardBarrier(InCommandList, paramColor, D3D12_RESOURCE_STATE_RENDER_TARGET,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        paramColor = SubrectInput(InCommandList, paramColor, SubrectSlot::Color);
        paramColor = ClampColorInput(InCommandList, paramColor, params.renderSize.width, params.renderSize.height,
                                    &fusedClampSource);
        if (_clampLayoutInitialized &&
            (_compactClampPrevious != _compactClampUsed || _packedClampPrevious != _packedClampUsed))
            params.reset = true;
        _compactClampPrevious = _compactClampUsed;
        _packedClampPrevious = _packedClampUsed;
        _clampLayoutInitialized = true;
        params.color = ffxApiGetResourceDX12(paramColor, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    }
    else
    {
        LOG_ERROR("Color not exist!!");
        return false;
    }

    ID3D12Resource* paramVelocity = nullptr;
    constexpr auto computeRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto pendingMotion = computeRead;
    const auto flushMotion = [&]()
    {
        if (pendingMotion != computeRead)
            ForwardBarrier(InCommandList, paramVelocity, pendingMotion, computeRead);
    };
    if (inputs && inputs->motion)
        paramVelocity = inputs->motion;
    else if (InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, &paramVelocity) != NVSDK_NGX_Result_Success)
        InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, (void**) &paramVelocity);

    if (paramVelocity)
    {
        if (!_firstDispatchLogged)
        {
            const auto desc = paramVelocity->GetDesc();
            LOG_INFO("GTXLab FSR physical input: kind=motion size={}x{} format={} mips={} samples={} effective={}x{}",
                     desc.Width, desc.Height, static_cast<unsigned>(desc.Format), desc.MipLevels,
                     desc.SampleDesc.Count, params.renderSize.width, params.renderSize.height);
        }
        LOG_DEBUG("MotionVectors exist..");

        if (std::optional<int32_t> barrier = cfg.MVResourceBarrier; barrier.has_value())
        {
            // With no offset there is no crop to dispatch. Only CPU
            // parameter/descriptor reads remain before the depth transition.
            const auto before = static_cast<D3D12_RESOURCE_STATES>(barrier.value());
            if (GetSubrect(SubrectSlot::MV).HasOffset())
                ForwardBarrier(InCommandList, paramVelocity, before, computeRead);
            else
                pendingMotion = before;
        }
        else if (State::Instance().NVNGX_Engine == NVSDK_NGX_ENGINE_TYPE_UNREAL ||
                 State::Instance().gameQuirks & GameQuirk::ForceUnrealEngine)
        {
            cfg.MVResourceBarrier.set_volatile_value(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ForwardBarrier(InCommandList, paramVelocity, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        if (pendingMotion == computeRead)
            paramVelocity = SubrectInput(InCommandList, paramVelocity, SubrectSlot::MV);
        params.motionVectors = ffxApiGetResourceDX12(paramVelocity, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    }
    else
    {
        LOG_ERROR("MotionVectors not exist!!");
        return false;
    }

    ID3D12Resource* paramOutput = nullptr;
    if (InParameters->Get(NVSDK_NGX_Parameter_Output, &paramOutput) != NVSDK_NGX_Result_Success)
        InParameters->Get(NVSDK_NGX_Parameter_Output, (void**) &paramOutput);

    if (paramOutput)
    {
        if (!_firstDispatchLogged)
        {
            const auto desc = paramOutput->GetDesc();
            LOG_INFO("GTXLab FSR physical input: kind=output size={}x{} format={} mips={} samples={} effective={}x{}",
                     desc.Width, desc.Height, static_cast<unsigned>(desc.Format), desc.MipLevels,
                     desc.SampleDesc.Count, params.renderSize.width, params.renderSize.height);
        }
        LOG_DEBUG("Output exist..");

        params.output = ffxApiGetResourceDX12(paramOutput, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    else
    {
        flushMotion();
        LOG_ERROR("Output not exist!!");
        return false;
    }

    ID3D12Resource* paramDepth = nullptr;
    if (inputs && inputs->depth)
        paramDepth = inputs->depth;
    else if (InParameters->Get(NVSDK_NGX_Parameter_Depth, &paramDepth) != NVSDK_NGX_Result_Success)
        InParameters->Get(NVSDK_NGX_Parameter_Depth, (void**) &paramDepth);

    if (paramDepth)
    {
        if (!_firstDispatchLogged)
        {
            const auto desc = paramDepth->GetDesc();
            LOG_INFO("GTXLab FSR physical input: kind=depth size={}x{} format={} mips={} samples={} effective={}x{}",
                     desc.Width, desc.Height, static_cast<unsigned>(desc.Format), desc.MipLevels,
                     desc.SampleDesc.Count, params.renderSize.width, params.renderSize.height);
        }
        LOG_DEBUG("Depth exist..");

        if (std::optional<int32_t> barrier = cfg.DepthResourceBarrier; barrier.has_value())
        {
            const auto before = static_cast<D3D12_RESOURCE_STATES>(barrier.value());
            if (pendingMotion != computeRead)
                ForwardMotionDepth(InCommandList, paramVelocity, pendingMotion, paramDepth, before);
            else
                ForwardBarrier(InCommandList, paramDepth, before, computeRead);
        }
        else
            flushMotion();

        paramDepth = SubrectInput(InCommandList, paramDepth, SubrectSlot::Depth);
        params.depth = ffxApiGetResourceDX12(paramDepth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    }
    else
    {
        flushMotion();
        LOG_ERROR("Depth not exist!!");

        if (LowResMV())
        {
            return false;
        }
    }

    ID3D12Resource* paramExp = nullptr;
    if (AutoExposure())
    {
        LOG_DEBUG("AutoExposure enabled!");
    }
    else
    {
        if (InParameters->Get(NVSDK_NGX_Parameter_ExposureTexture, &paramExp) != NVSDK_NGX_Result_Success)
            InParameters->Get(NVSDK_NGX_Parameter_ExposureTexture, (void**) &paramExp);

        if (paramExp)
        {
            LOG_DEBUG("ExposureTexture exist..");

            if (std::optional<int32_t> barrier = cfg.ExposureResourceBarrier; barrier.has_value())
                ForwardBarrier(InCommandList, paramExp, (D3D12_RESOURCE_STATES) barrier.value(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

            params.exposure = ffxApiGetResourceDX12(paramExp, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        }
        else
        {
            LOG_DEBUG("AutoExposure disabled but ExposureTexture is not exist, it may cause problems!!");
            State::Instance().autoExposure = true;
            State::Instance().changeBackend[Handle()->Id] = true;
            return true;
        }
    }

    ID3D12Resource* paramReactiveMask = nullptr;
    if (InParameters->Get("FSR.reactive", &paramReactiveMask) != NVSDK_NGX_Result_Success)
        InParameters->Get("FSR.reactive", (void**) &paramReactiveMask);

    // GTXLab V1.9: a valid native mask wins unconditionally. Query the
    // NGX bias mask only when it can participate in the dispatch. Preserve
    // single validation for aliases, including a rejected integer mask.
    auto* rawReactive = paramReactiveMask;
    paramReactiveMask = MaskInput(rawReactive);
    ID3D12Resource* paramReactiveMask2 = nullptr;
    if (!paramReactiveMask)
    {
        if (InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, &paramReactiveMask2) !=
            NVSDK_NGX_Result_Success)
            InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, (void**) &paramReactiveMask2);

        paramReactiveMask2 = rawReactive == paramReactiveMask2 ? nullptr : MaskInput(paramReactiveMask2);
    }

    if (!cfg.DisableReactiveMask.value_or(paramReactiveMask == nullptr &&
                                                          paramReactiveMask2 == nullptr))
    {
        // GTXLab 1.4: only query transparency when mask processing is active.
        ID3D12Resource* paramTransparency = nullptr;
        if (InParameters->Get("FSR.transparencyAndComposition", &paramTransparency) != NVSDK_NGX_Result_Success)
            InParameters->Get("FSR.transparencyAndComposition", (void**) &paramTransparency);

        if (paramTransparency != nullptr)
        {
            LOG_DEBUG("Using FSR transparency mask..");
            params.transparencyAndComposition =
                ffxApiGetResourceDX12(paramTransparency, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        }

        if (paramReactiveMask != nullptr)
        {
            LOG_DEBUG("Using FSR reactive mask..");

            if (std::optional<int32_t> barrier = cfg.MaskResourceBarrier; barrier.has_value())
                ForwardBarrier(InCommandList, paramReactiveMask, (D3D12_RESOURCE_STATES) barrier.value(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

            params.reactive = ffxApiGetResourceDX12(paramReactiveMask, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        }
        else
        {
            if (paramReactiveMask2 != nullptr)
            {
                LOG_DEBUG("Input Bias mask exist..");
                cfg.DisableReactiveMask.set_volatile_value(false);

                const float biasStrength = cfg.DlssReactiveMaskBias.value_or_default();
                const bool useBiasForTransparency = paramTransparency == nullptr &&
                    cfg.FsrUseMaskForTransparency.value_or_default();

                // GTXLab: no consumer means no GPU barrier or subrect copy.
                // Preserve the mask discovery and all active mask processing.
                if (useBiasForTransparency || biasStrength > 0.0f)
                {
                    if (std::optional<int32_t> barrier = cfg.MaskResourceBarrier; barrier.has_value())
                        ForwardBarrier(InCommandList, paramReactiveMask2, (D3D12_RESOURCE_STATES) barrier.value(),
                                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                    paramReactiveMask2 = SubrectInput(InCommandList, paramReactiveMask2, SubrectSlot::Mask);
                }

                if (useBiasForTransparency)
                    params.transparencyAndComposition =
                        ffxApiGetResourceDX12(paramReactiveMask2, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                if (biasStrength > 0.0f)
                    _lastBiasUseMs = GetTickCount64();
                if (biasStrength > 0.0f && Bias == nullptr)
                    Bias = std::make_unique<Bias_Dx12>("Bias", Device);

                if (biasStrength > 0.0f && Bias != nullptr && Bias->IsInit() &&
                    Bias->CreateBufferResource(Device, paramReactiveMask2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
                    Bias->CanRender())
                {
                    Bias->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                    if (Bias->Dispatch(InCommandList, paramReactiveMask2,
                                       biasStrength, Bias->Buffer(), false))
                    {
                        Bias->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        params.reactive = ffxApiGetResourceDX12(Bias->Buffer(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                    }
                }
                else
                {
                    LOG_DEBUG("Skipping reactive mask, Bias: {0}, Bias Init: {1}, Bias CanRender: {2}",
                              biasStrength, Bias != nullptr && Bias->IsInit(),
                              Bias != nullptr && Bias->CanRender());
                }
            }
        }
    }

    _hasColor = params.color.resource != nullptr;
    _hasDepth = params.depth.resource != nullptr;
    _hasMV = params.motionVectors.resource != nullptr;
    _hasExposure = params.exposure.resource != nullptr;
    _hasTM = params.transparencyAndComposition.resource != nullptr;
    _accessToReactiveMask = paramReactiveMask != nullptr;
    _hasOutput = params.output.resource != nullptr;

    // For FSR 4 as it seems to be missing some conversions from typeless
    // transparencyAndComposition and exposure might be unnecessary here
    if (Version().major >= 4)
    {
        ffxResolveTypelessFormat(params.color.description.format);
        ffxResolveTypelessFormat(params.depth.description.format);
        ffxResolveTypelessFormat(params.motionVectors.description.format);
        ffxResolveTypelessFormat(params.exposure.description.format);
        ffxResolveTypelessFormat(params.transparencyAndComposition.description.format);
        ffxResolveTypelessFormat(params.output.description.format);
    }

    params.motionVectorScale.x = 1.0f;
    params.motionVectorScale.y = 1.0f;

    if (InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &params.motionVectorScale.x) != NVSDK_NGX_Result_Success ||
        InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &params.motionVectorScale.y) != NVSDK_NGX_Result_Success)
    {
        LOG_WARN("Can't get motion vector scales!");
    }
    else if (inputs)
    {
        inputs->scaleX = params.motionVectorScale.x;
        inputs->scaleY = params.motionVectorScale.y;
        inputs->haveScale = true;
    }

    LOG_DEBUG("Sharpness: {0}", params.sharpness);

    const bool useFsrInput = cfg.FsrUseFsrInputValues.value_or_default();
    if (!useFsrInput ||
        InParameters->Get("FSR.cameraNear", &params.cameraNear) != NVSDK_NGX_Result_Success)
    {
        if (DepthInverted())
            params.cameraFar = cfg.FsrCameraNear.value_or_default();
        else
            params.cameraNear = cfg.FsrCameraNear.value_or_default();
    }

    if (!useFsrInput ||
        InParameters->Get("FSR.cameraFar", &params.cameraFar) != NVSDK_NGX_Result_Success)
    {
        if (DepthInverted())
            params.cameraNear = cfg.FsrCameraFar.value_or_default();
        else
            params.cameraFar = cfg.FsrCameraFar.value_or_default();
    }

    if (!useFsrInput ||
        InParameters->Get(OptiKeys::FSR_CameraFovVertical, &params.cameraFovAngleVertical) != NVSDK_NGX_Result_Success)
    {
        if (cfg.FsrVerticalFov.has_value())
            params.cameraFovAngleVertical = GetRadiansFromDeg(cfg.FsrVerticalFov.value());
        else if (cfg.FsrHorizontalFov.value_or_default() > 0.0f)
        {
            const float hFovRad = GetRadiansFromDeg(cfg.FsrHorizontalFov.value());
            params.cameraFovAngleVertical =
                GetVerticalFovFromHorizontal(hFovRad, (float) TargetWidth(), (float) TargetHeight());
        }
        else
            params.cameraFovAngleVertical = GetRadiansFromDeg(60);
    }

    if (!useFsrInput ||
        InParameters->Get("FSR.frameTimeDelta", &params.frameTimeDelta) != NVSDK_NGX_Result_Success)
    {
        if (InParameters->Get(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, &params.frameTimeDelta) !=
                NVSDK_NGX_Result_Success ||
            params.frameTimeDelta < 1.0f)
            params.frameTimeDelta = (float) GetDeltaTime();
    }

    LOG_DEBUG("FrameTimeDeltaInMsec: {0}", params.frameTimeDelta);

    if (!useFsrInput ||
        InParameters->Get("FSR.viewSpaceToMetersFactor", &params.viewSpaceToMetersFactor) != NVSDK_NGX_Result_Success)
        params.viewSpaceToMetersFactor = 0.0f;

    if (InParameters->Get(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &params.preExposure) != NVSDK_NGX_Result_Success)
        params.preExposure = 1.0f;

    if (Version() >= feature_version { 3, 1, 1 } && _velocity != cfg.FsrVelocity.value_or_default())
    {
        _velocity = cfg.FsrVelocity.value_or_default();
        ffxConfigureDescUpscaleKeyValue m_upscalerKeyValueConfig {};
        m_upscalerKeyValueConfig.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
        m_upscalerKeyValueConfig.key = FFX_API_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR;
        m_upscalerKeyValueConfig.ptr = &_velocity;
        auto result = FfxApiProxy::D3D12_Configure(&_context, &m_upscalerKeyValueConfig.header);

        if (result != FFX_API_RETURN_OK)
            LOG_WARN("Velocity configure result: {}", (UINT) result);
    }

    if (Version() >= feature_version { 3, 1, 4 })
    {
        if (_reactiveScale != cfg.FsrReactiveScale.value_or_default())
        {
            _reactiveScale = cfg.FsrReactiveScale.value_or_default();
            ffxConfigureDescUpscaleKeyValue m_upscalerKeyValueConfig {};
            m_upscalerKeyValueConfig.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
            m_upscalerKeyValueConfig.key = FFX_API_CONFIGURE_UPSCALE_KEY_FREACTIVENESSSCALE;
            m_upscalerKeyValueConfig.ptr = &_reactiveScale;
            auto result = FfxApiProxy::D3D12_Configure(&_context, &m_upscalerKeyValueConfig.header);

            if (result != FFX_API_RETURN_OK)
                LOG_WARN("Reactive Scale configure result: {}", (UINT) result);
        }

        if (_shadingScale != cfg.FsrShadingScale.value_or_default())
        {
            _shadingScale = cfg.FsrShadingScale.value_or_default();
            ffxConfigureDescUpscaleKeyValue m_upscalerKeyValueConfig {};
            m_upscalerKeyValueConfig.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
            m_upscalerKeyValueConfig.key = FFX_API_CONFIGURE_UPSCALE_KEY_FSHADINGCHANGESCALE;
            m_upscalerKeyValueConfig.ptr = &_shadingScale;
            auto result = FfxApiProxy::D3D12_Configure(&_context, &m_upscalerKeyValueConfig.header);

            if (result != FFX_API_RETURN_OK)
                LOG_WARN("Shading Scale configure result: {}", (UINT) result);
        }

        if (_accAddPerFrame != cfg.FsrAccAddPerFrame.value_or_default())
        {
            _accAddPerFrame = cfg.FsrAccAddPerFrame.value_or_default();
            ffxConfigureDescUpscaleKeyValue m_upscalerKeyValueConfig {};
            m_upscalerKeyValueConfig.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
            m_upscalerKeyValueConfig.key = FFX_API_CONFIGURE_UPSCALE_KEY_FACCUMULATIONADDEDPERFRAME;
            m_upscalerKeyValueConfig.ptr = &_accAddPerFrame;
            auto result = FfxApiProxy::D3D12_Configure(&_context, &m_upscalerKeyValueConfig.header);

            if (result != FFX_API_RETURN_OK)
                LOG_WARN("Acc. Add Per Frame configure result: {}", (UINT) result);
        }

        if (_minDisOccAcc != cfg.FsrMinDisOccAcc.value_or_default())
        {
            _minDisOccAcc = cfg.FsrMinDisOccAcc.value_or_default();
            ffxConfigureDescUpscaleKeyValue m_upscalerKeyValueConfig {};
            m_upscalerKeyValueConfig.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
            m_upscalerKeyValueConfig.key = FFX_API_CONFIGURE_UPSCALE_KEY_FMINDISOCCLUSIONACCUMULATION;
            m_upscalerKeyValueConfig.ptr = &_minDisOccAcc;
            auto result = FfxApiProxy::D3D12_Configure(&_context, &m_upscalerKeyValueConfig.header);

            if (result != FFX_API_RETURN_OK)
                LOG_WARN("Minimum Disocclusion Acc. configure result: {}", (UINT) result);
        }
    }

    if (InParameters->Get("FSR.upscaleSize.width", &params.upscaleSize.width) == NVSDK_NGX_Result_Success &&
        cfg.OutputScalingEnabled.value_or_default())
    {
        auto originalWidth = static_cast<float>(params.upscaleSize.width);
        params.upscaleSize.width =
            static_cast<uint32_t>(originalWidth * cfg.OutputScalingMultiplier.value_or_default());
    }
    else if (params.upscaleSize.width == 0)
    {
        params.upscaleSize.width = TargetWidth();
    }

    if (InParameters->Get("FSR.upscaleSize.height", &params.upscaleSize.height) == NVSDK_NGX_Result_Success &&
        cfg.OutputScalingEnabled.value_or_default())
    {
        auto originalHeight = static_cast<float>(params.upscaleSize.height);
        params.upscaleSize.height =
            static_cast<uint32_t>(originalHeight * cfg.OutputScalingMultiplier.value_or_default());
    }
    else if (params.upscaleSize.height == 0)
    {
        params.upscaleSize.height = TargetHeight();
    }

    if (_customAutoExposure)
    {
        // The enclosing upscaler timer already measures exposure; skip nested query/resolve.
        bool exposureReady = false;
        if (fusedClampSource != nullptr)
        {
            exposureReady = _autoExposure->Dispatch(InCommandList, fusedClampSource, params.renderSize.width,
                                                     params.renderSize.height, params.preExposure,
                                                     params.frameTimeDelta / 1000.0f, params.reset, false, paramColor,
                                                     _colorClamp.get());
            if (!exposureReady)
            {
                // Dispatch can fail before recording work (e.g. data allocation).
                // Never let FSR read an unwritten clamp destination.
                LOG_WARN("GTXLab: fused color/exposure failed, reverting to separate passes");
                cfg.GTXLabFusedColorExposure.set_volatile_value(false);
                if (_packedClampUsed)
                {
                    // The standalone shader clamps to FP16 max, which overflows packed RGB.
                    // No work was recorded by the failed exposure dispatch.
                    if (!_colorClamp->CreateBufferResource(Device, fusedClampSource,
                                                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                        return false;
                    paramColor = _colorClamp->Buffer();
                    params.color = ffxApiGetResourceDX12(paramColor, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                    params.reset = true;
                    _packedClampPrevious = _packedClampUsed = false;
                }
                // The failed fused dispatch has not emitted its starting barriers.
                _colorClamp->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (!_colorClamp->Dispatch(InCommandList, fusedClampSource, false))
                    return false;
                // Successful fused dispatch already transitions the clamp and
                // updates its owner. Only this standalone fallback needs it.
                _colorClamp->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            else if (!_firstDispatchLogged)
            {
                LOG_INFO("GTXLab: fused R11G11B10 color clamp and exposure active");
                // Mirror AE_Dx12::Dispatch's normalization. Do not change
                // the actual DLSS input or the values passed to FSR.
                const auto aeScale = params.preExposure > 0.0f ? params.preExposure : 1.0f;
                LOG_INFO("GTXLab fused exposure first dispatch: handle={} unit_scale={}",
                         Handle()->Id, aeScale == 1.0f);
                LOG_INFO("GTXLab V1.6 exposure first dispatch: scaled_weights_eligible={}",
                         aeScale != 1.0f && aeScale >= 1.52587890625e-5f && aeScale <= 65536.0f);
            }
        }
        if (!exposureReady)
            exposureReady = _autoExposure->Dispatch(InCommandList, paramColor, params.renderSize.width,
                                                     params.renderSize.height, params.preExposure,
                                                     params.frameTimeDelta / 1000.0f, params.reset, false);
        if (exposureReady)
            params.exposure = ffxApiGetResourceDX12(_autoExposure->Exposure(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        else
            LOG_ERROR("Auto exposure dispatch failed");
    }

    LOG_DEBUG("Dispatch!!");
    if (!_firstDispatchLogged)
    {
        LOG_INFO("GTXLab FSR context dimensions: max_render={}x{} dispatch_render={}x{} dispatch_output={}x{}",
                 _contextDesc.maxRenderSize.width, _contextDesc.maxRenderSize.height,
                 params.renderSize.width, params.renderSize.height, params.upscaleSize.width, params.upscaleSize.height);
        LogLifecycleMemory("before-first-ffx-dispatch");
    }
    // The exposure pass has already consumed the game's original reset.
    // Discard stale reconstruction history only on resuming a dormant handle.
    if (!params.reset && _lastDispatchTick != 0 && GetTickCount64() - _lastDispatchTick >= 2000 &&
        State::Instance().gameName == "Starfield")
    {
        params.reset = true;
        LOG_INFO("GTXLab FSR history reset after idle gap: handle={}", Handle()->Id);
    }
    const auto cpuDispatchStart = std::chrono::steady_clock::now();
    auto result = FfxApiProxy::D3D12_Dispatch(&_context, &params.header);
    const double cpuDispatchMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - cpuDispatchStart).count();
    if (!_firstDispatchLogged && result == FFX_API_RETURN_OK)
    {
        _firstDispatchLogged = true;
        LogLifecycleMemory("after-first-ffx-dispatch");
    }

    if (result != FFX_API_RETURN_OK)
    {
        LOG_ERROR("_dispatch error: {0}", FfxApiProxy::ReturnCodeToString(result));

        if (_packedClampUsed)
        {
            cfg.GTXLabPackedColorClamp.set_volatile_value(false);
            State::Instance().changeBackend[Handle()->Id] = true;
            LOG_WARN("GTXLab: packed clamp rejected, reverting to FP16 on backend recreation");
        }

        if (_compactClampUsed)
        {
            // Do not dispatch the provider twice into the same command list. Recreate normally
            // with the original full-size clamp on the next frame if the provider rejected this layout.
            cfg.GTXLabCompactColorClamp.set_volatile_value(false);
            State::Instance().changeBackend[Handle()->Id] = true;
            LOG_WARN("GTXLab: compact clamp dispatch rejected, reverting to full-size clamp");
        }

        if (result == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
        {
            LOG_WARN("Trying to recover by recreating the feature");
            State::Instance().changeBackend[Handle()->Id] = true;
        }

        return false;
    }

    _frameCount++;

    // Count successful SDK dispatch submissions, separately from game-provided frame-time estimates.
    // A viewport/feature can dispatch more than once per presented game frame; do not call this presented FPS.
    const auto now = GetTickCount64();
    if (_dispatchWindowStart == 0)
        _dispatchWindowStart = now;
    if (_lastDispatchTick != 0)
    {
        const auto gap = now - _lastDispatchTick;
        _dispatchGapSum += gap;
        _dispatchGapMax = std::max(_dispatchGapMax, gap);
        ++_dispatchGaps;
        if (gap >= 100)
            ++_dispatchLongGaps;
    }
    _lastDispatchTick = now;
    if (_activeRenderWidth != params.renderSize.width || _activeRenderHeight != params.renderSize.height ||
        _activeOutputWidth != params.upscaleSize.width || _activeOutputHeight != params.upscaleSize.height)
    {
        if (_lastDispatchTick != 0 && _activeRenderWidth != 0)
            ++_dimensionChanges;
        _activeRenderWidth = params.renderSize.width;
        _activeRenderHeight = params.renderSize.height;
        _activeOutputWidth = params.upscaleSize.width;
        _activeOutputHeight = params.upscaleSize.height;
    }
    ++_dispatchCount;
    _dispatchCpuSumMs += cpuDispatchMs;
    _dispatchCpuMaxMs = std::max(_dispatchCpuMaxMs, cpuDispatchMs);
    if (cpuDispatchMs >= 5.0)
        ++_dispatchCpuSlow;
    const auto elapsed = now - _dispatchWindowStart;
    if (elapsed >= 5000)
    {
        LOG_INFO("GTXLab FSR dispatch window: handle={} count={} elapsed_ms={} rate={:.2f} gaps={} avg_gap_ms={:.2f} max_gap_ms={} gaps_ge100ms={}",
                 Handle()->Id, _dispatchCount, elapsed,
                 1000.0 * _dispatchCount / elapsed, _dispatchGaps,
                 _dispatchGaps ? static_cast<double>(_dispatchGapSum) / _dispatchGaps : 0.0,
                 _dispatchGapMax, _dispatchLongGaps);
        LOG_INFO("GTXLab FSR CPU dispatch: handle={} count={} avg_ms={:.3f} max_ms={:.3f} calls_ge5ms={}",
                 Handle()->Id, _dispatchCount, _dispatchCpuSumMs / _dispatchCount,
                 _dispatchCpuMaxMs, _dispatchCpuSlow);
        LOG_INFO("GTXLab FSR active dimensions: frames={} render={}x{} output={}x{} changes={}",
                 _dispatchCount, _activeRenderWidth, _activeRenderHeight, _activeOutputWidth, _activeOutputHeight,
                 _dimensionChanges);
        _dimensionChanges = 0;
        _dispatchCpuSumMs = _dispatchCpuMaxMs = 0.0;
        _dispatchCpuSlow = 0;
        _dispatchWindowStart = now;
        _dispatchCount = _dispatchGaps = _dispatchLongGaps = 0;
        _dispatchGapSum = _dispatchGapMax = 0;
    }

    return true;
}

UINT64 FFXFeatureDx12::BackendScratchAllocationBytes(bool memoryPressure, ULONGLONG now)
{
    // Like the clamp, reactive bias has no history and is created on demand.
    if (memoryPressure && Bias && _lastBiasUseMs && now - _lastBiasUseMs >= 15000)
    {
        Bias.reset();
        _lastBiasUseMs = 0;
        LOG_INFO("GTXLab: retired dormant FFX bias under memory pressure");
    }
    // The clamp is stateless. Retire only if the input/model has not needed it for 15 seconds.
    // Its destructor defers release of GPU objects through the existing retirement mechanism.
    if (memoryPressure && _colorClamp && _lastColorClampUseMs != 0 &&
        now - _lastColorClampUseMs >= 15000)
    {
        _colorClamp.reset();
        _lastColorClampUseMs = 0;
        LOG_INFO("GTXLab: retired inactive color clamp under memory pressure");
    }
    UINT64 bytes = _colorClamp ? ScratchAllocationBytes(_colorClamp->Buffer()) : 0;
    if (_autoExposure)
        bytes += ScratchAllocationBytes(_autoExposure->Exposure()) +
                 ScratchAllocationBytes(_autoExposure->DataBuffer());
    return bytes;
}

ID3D12Resource* FFXFeatureDx12::ClampColorInput(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InColor,
                                                uint32_t renderWidth, uint32_t renderHeight,
                                                ID3D12Resource** fusedSource)
{
    _compactClampUsed = _packedClampUsed = false;
    const auto sourceDesc = InColor->GetDesc();
    if (Version().major < 4 || !ColorClamp_Dx12::NeedsClamp(sourceDesc.Format))
        return InColor;

    // Only FP8 is known to handle +Inf, an unknown model gets the clamp too
    if (FSR4Models::ActiveModel(_upscalerModule) == FSR4Model::FP8)
        return InColor;

    _lastColorClampUseMs = GetTickCount64();
    const auto& cfg = *Config::Instance();
    // Only fixed, origin-aligned render regions with our own exposure pass are eligible.
    // Preserve the input's actual pixel values, format conversion, renderSize and upscaleSize.
    // The entire compact destination is written; no uninitialized padding is exposed to the SDK.
    const bool compact = (renderWidth < sourceDesc.Width || renderHeight < sourceDesc.Height) &&
                         cfg.GTXLabCompactColorClamp.value_or_default() && _customAutoExposure &&
                         !DynamicResolution() && !cfg.FsrDebugView.value_or_default() &&
                         !cfg.OutputScalingEnabled.value_or_default() &&
                         !cfg.FsrNonLinearColorSpace.value_or_default() &&
                         !cfg.FsrNonLinearSRGB.value_or_default() && !cfg.FsrNonLinearPQ.value_or_default() &&
                         !GetSubrect(SubrectSlot::Color).HasOffset() &&
                         sourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                         sourceDesc.DepthOrArraySize == 1 && sourceDesc.SampleDesc.Count == 1 &&
                         renderWidth != 0 && renderHeight != 0 && renderWidth % 16 == 0 && renderHeight % 16 == 0 &&
                         renderWidth <= sourceDesc.Width && renderHeight <= sourceDesc.Height &&
                         renderWidth <= _contextDesc.maxRenderSize.width && renderHeight <= _contextDesc.maxRenderSize.height;

    // Packing is only safe for the existing full-frame fused path. This excludes
    // dynamic resolution, subrects, other input formats and the standalone shader.
    const bool fuse = fusedSource && cfg.GTXLabFusedColorExposure.value_or_default() && _customAutoExposure &&
                      _autoExposure && _autoExposure->CanFuseClamp() && !DynamicResolution() &&
                      !GetSubrect(SubrectSlot::Color).HasOffset() && !cfg.OutputScalingEnabled.value_or_default() &&
                      !cfg.FsrDebugView.value_or_default() && !cfg.FsrNonLinearColorSpace.value_or_default() &&
                      !cfg.FsrNonLinearSRGB.value_or_default() && !cfg.FsrNonLinearPQ.value_or_default() &&
                      sourceDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT &&
                      sourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && sourceDesc.DepthOrArraySize == 1 &&
                      sourceDesc.MipLevels == 1 && sourceDesc.SampleDesc.Count == 1 &&
                      sourceDesc.Width == renderWidth && sourceDesc.Height == renderHeight;
    if (!_colorClamp)
        _colorClamp = std::make_unique<ColorClamp_Dx12>("ColorClamp", Device, fuse);
    if (!fuse && !_colorClamp->EnsureStandalone())
        return InColor;

    bool packed = fuse && cfg.GTXLabPackedColorClamp.value_or_default();
    if (packed && !_packedClampSupported.has_value())
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support {};
        support.Format = DXGI_FORMAT_R11G11B10_FLOAT;
        const auto required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_LOAD |
                              D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
        const auto result = Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
        _packedClampSupported = SUCCEEDED(result) && (support.Support1 & required) == required &&
                                (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
        LOG_INFO("GTXLab packed clamp: typed R11G11B10 available={}", *_packedClampSupported);
    }
    packed = packed && _packedClampSupported.value_or(false);

    bool created = false;
    D3D12_RESOURCE_DESC destDesc {};
    bool reusePacked = false;
    if (compact)
    {
        created = _colorClamp->CreateBufferResource(Device, InColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                    renderWidth, renderHeight);
        _compactClampUsed = created;
        if (!created)
        {
            Config::Instance()->GTXLabCompactColorClamp.set_volatile_value(false);
            LOG_WARN("GTXLab: compact clamp allocation failed, using full-size clamp");
        }
    }
    else if (packed)
    {
        // The fused path already read the source. Use the same match as
        // Shader_Dx12::CreateBufferResource, only for the live owned buffer.
        if (_colorClamp->Buffer())
        {
            destDesc = _colorClamp->BufferDesc();
            reusePacked = destDesc.Width == sourceDesc.Width && destDesc.Height == sourceDesc.Height &&
                          destDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT;
        }
        created = reusePacked || _colorClamp->CreateBufferResource(
                                     Device, InColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0, 0, true);
        _packedClampUsed = created;
        if (!created)
        {
            _packedClampSupported = false;
            LOG_WARN("GTXLab: packed allocation failed, using FP16 clamp");
        }
    }
    if (!created && !_colorClamp->CreateBufferResource(Device, InColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
        return InColor;

    if (!reusePacked)
        destDesc = _colorClamp->BufferDesc();
    if (_lastClampSourceWidth != sourceDesc.Width || _lastClampSourceHeight != sourceDesc.Height ||
        _lastClampWidth != destDesc.Width || _lastClampHeight != destDesc.Height ||
        _packedClampUsed != _packedClampPrevious)
    {
        LOG_INFO("GTXLab color clamp: source={}x{} active={}x{} destination={}x{} compact={}",
                 sourceDesc.Width, sourceDesc.Height, renderWidth, renderHeight,
                 destDesc.Width, destDesc.Height, _compactClampUsed);
        LOG_INFO("GTXLab clamp destination: packed={} format={} allocation_KiB={}", _packedClampUsed,
                 static_cast<unsigned>(destDesc.Format), ScratchAllocationBytes(_colorClamp->Buffer()) / 1024);
        _lastClampSourceWidth = sourceDesc.Width;
        _lastClampSourceHeight = sourceDesc.Height;
        _lastClampWidth = static_cast<uint32_t>(destDesc.Width);
        _lastClampHeight = destDesc.Height;
    }

    // The fused path transitions its private destination in the AE barrier batch.
    if (fuse && destDesc.Width == renderWidth && destDesc.Height == renderHeight)
    {
        *fusedSource = InColor;
        return _colorClamp->Buffer();
    }

    _colorClamp->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (_packedClampUsed)
    {
        // Never feed an unexpected layout to the standalone FP16 clamp.
        _packedClampSupported = false;
        _packedClampUsed = false;
        if (!_colorClamp->CreateBufferResource(Device, InColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
            return InColor;
    }

    // GTXLab: EvaluateInternal is already covered by UpscalerTime. Avoid
    // a nested timestamp pair and resolve that has no separate reader here.
    if (!_colorClamp->Dispatch(InCommandList, InColor, false))
    {
        _compactClampUsed = false;
        return InColor;
    }

    _colorClamp->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    return _colorClamp->Buffer();
}

bool FFXFeatureDx12::InitFFX(const NVSDK_NGX_Parameter* InParameters)
{
    LOG_FUNC();

    if (!ModuleLoaded())
        return false;

    if (IsInited())
        return true;

    if (Device == nullptr)
    {
        LOG_ERROR("D3D12Device is null!");
        return false;
    }

    {
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};

        auto& versions =
            _customUpscaler != nullptr ? _customUpscaler->versions : State::Instance().ffxUpscalerVersionsDx12;

        if (!QueryVersionsDx12(Device, _customUpscaler) || versions.ids.empty())
        {
            LOG_ERROR("No FFX upscalers reported!");
            return false;
        }

        InitFlags();

        ffxCreateBackendDX12Desc backendDesc = { 0 };
        backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backendDesc.device = Device;

        _contextDesc.header.pNext = &backendDesc.header;

        auto& upscalerIndex =
            Config::Instance()->FfxUpscalerIndexFor(_customUpscaler != nullptr ? _customUpscaler->name : "");

        if (upscalerIndex.value_or_default() < 0 || upscalerIndex.value_or_default() >= versions.ids.size())
            upscalerIndex.set_volatile_value(0);

        parse_version(versions.names[upscalerIndex.value_or_default()]);

        ffxOverrideVersion override = { 0 };
        override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        override.versionId = versions.ids[upscalerIndex.value_or_default()];
        backendDesc.header.pNext = &override.header;

        _upscalerModule =
            _customUpscaler != nullptr ? _customUpscaler->module.dll : FfxApiProxy::UpscalerModule(override.versionId);

        // FSR4's own auto exposure reads the whole color texture instead of just renderSize. On UE the padding
        // outside the view can hold garbage that makes it think the scene is very bright and black out the frame.
        // Run our own auto exposure instead and hand FSR4 the result as a regular exposure texture.
        // Only linear input is affected, color space changes recreate the feature.
        _customAutoExposure = false;
        auto& cfg = *Config::Instance();

        if (Version().major >= 4 && AutoExposure() && !cfg.FsrNonLinearPQ.value_or_default() &&
            !cfg.FsrNonLinearSRGB.value_or_default() && !cfg.FsrNonLinearColorSpace.value_or_default())
        {
            if (_autoExposure == nullptr)
                _autoExposure = std::make_unique<AE_Dx12>("AutoExposure", Device);

            if (_autoExposure->IsInit())
            {
                _customAutoExposure = true;
                if (_customUpscaler && _customUpscaler->name == "cyboman")
                    _autoExposure->EnableTuringFusedTrial();
                _contextDesc.flags &= ~FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
                LOG_INFO("Using OptiScaler auto exposure instead of FSR's");
            }
        }

        LOG_DEBUG("_createContext!");

        {
            ScopedSkipHeapCapture skipHeapCapture {};

            auto ret =
                _customUpscaler != nullptr
                    ? FfxApiProxy::D3D12_CreateContext(&_customUpscaler->module, &_context, &_contextDesc.header, NULL)
                    : FfxApiProxy::D3D12_CreateContext(&_context, &_contextDesc.header, NULL);

            if (ret != FFX_API_RETURN_OK)
            {
                LOG_ERROR("_createContext error: {0}", FfxApiProxy::ReturnCodeToString(ret));
                return false;
            }
        }

        _name = "FSR";
    }

    SetInit(true);

    return true;
}

