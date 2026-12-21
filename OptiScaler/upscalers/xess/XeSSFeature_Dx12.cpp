#include <pch.h>
#include <Config.h>
#include <cmath>
#include <bit>

#include "XeSSFeature_Dx12.h"

bool XeSSFeatureDx12::InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    LOG_FUNC();

    if (IsInited())
        return true;

    _gtxVelocityValid = false;
    _gtxMaskValid = false;
    _gtxInputW = _gtxInputH = _gtxSamples = _gtxChanges = 0;
    return InitXeSS(Device, InParameters);
}

bool XeSSFeatureDx12::EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    return EvaluateXeSS(InCommandList, InParameters, nullptr);
}

bool XeSSFeatureDx12::EvaluateXeSS(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters,
                                   RcasFrameInputs* inputs)
{
    LOG_FUNC();

    if (!_xessContext || !ModuleLoaded())
    {
        LOG_ERROR("Not inited!");
        return false;
    }

    xess_result_t xessResult;

    const bool fast = Version() >= feature_version { 2, 0, 2 };
    const bool debugNames = !fast || State::Instance().xessDebug ||
                            spdlog::default_logger()->should_log(spdlog::level::debug);
    if (State::Instance().xessDebug)
    {
        LOG_ERROR("xessDebug");

        xess_dump_parameters_t dumpParams {};
        dumpParams.frame_count = State::Instance().xessDebugFrames;
        dumpParams.frame_idx = dumpCount;
        auto path = wstring_to_string(Util::DllPath().wstring());
        dumpParams.path = path.c_str();
        dumpParams.dump_elements_mask = XESS_DUMP_INPUT_COLOR | XESS_DUMP_INPUT_VELOCITY | XESS_DUMP_INPUT_DEPTH |
                                        XESS_DUMP_OUTPUT | XESS_DUMP_EXECUTION_PARAMETERS | XESS_DUMP_HISTORY;

        // if (!Config::Instance()->DisableReactiveMask.value_or(true))
        //     dumpParams.dump_elements_mask |= XESS_DUMP_INPUT_RESPONSIVE_PIXEL_MASK;

        xessResult = XeSSProxy::StartDump()(_xessContext, &dumpParams);
        LOG_DEBUG("Dump result: {}", ResultToString(xessResult));
        State::Instance().xessDebug = false;
        dumpCount += State::Instance().xessDebugFrames;
    }

    xess_d3d12_execute_params_t params {};

    const auto jitterX = InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &params.jitterOffsetX);
    const auto jitterY = InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &params.jitterOffsetY);

    if (InParameters->Get(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, &params.exposureScale) != NVSDK_NGX_Result_Success ||
        params.exposureScale <= 0.0f)
        params.exposureScale = 1.0f;

    InParameters->Get(NVSDK_NGX_Parameter_Reset, &params.resetHistory);
    if (params.resetHistory)
    {
        _gtxVelocityValid = false;
        _gtxMaskValid = false;
    }

    const std::pair<float, float> offset { params.jitterOffsetX, params.jitterOffsetY };
    const bool haveJitter = jitterX == NVSDK_NGX_Result_Success && jitterY == NVSDK_NGX_Result_Success;
    GetRenderResolution(InParameters, &params.inputWidth, &params.inputHeight, haveJitter ? &offset : nullptr);

    LOG_DEBUG("Input Resolution: {0}x{1}", params.inputWidth, params.inputHeight);

    ID3D12Resource* paramColor = nullptr;
    if (InParameters->Get(NVSDK_NGX_Parameter_Color, &paramColor) != NVSDK_NGX_Result_Success)
        InParameters->Get(NVSDK_NGX_Parameter_Color, (void**) &paramColor);

    std::optional<D3D12_RESOURCE_STATES> pendingColor;
    const auto flushColor = [&]() {
        if (pendingColor)
            ForwardBarrier(InCommandList, paramColor, *pendingColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    };
    if (paramColor)
    {
        LOG_DEBUG("Color exist..");
        if (debugNames)
            paramColor->SetName(L"paramColor");

        if (std::optional<int32_t> barrier = Config::Instance()->ColorResourceBarrier; barrier.has_value())
        {
            // A direct pass has no intervening graphics commands before the
            // velocity/depth transitions. Keep the early error paths intact.
            if (inputs && inputs->motion && inputs->depth && !debugNames)
                pendingColor = static_cast<D3D12_RESOURCE_STATES>(*barrier);
            else
                ForwardBarrier(InCommandList, paramColor, (D3D12_RESOURCE_STATES) barrier.value(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        else if (State::Instance().NVNGX_Engine == NVSDK_NGX_ENGINE_TYPE_UNREAL ||
                 State::Instance().gameQuirks & GameQuirk::ForceUnrealEngine)
        {
            Config::Instance()->ColorResourceBarrier.set_volatile_value(D3D12_RESOURCE_STATE_RENDER_TARGET);
            ForwardBarrier(InCommandList, paramColor, D3D12_RESOURCE_STATE_RENDER_TARGET,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        params.pColorTexture = paramColor;
    }
    else
    {
        LOG_ERROR("Color not exist!!");
        return false;
    }

    if (inputs && inputs->motion)
        params.pVelocityTexture = inputs->motion;
    else if (InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, &params.pVelocityTexture) != NVSDK_NGX_Result_Success)
        InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, (void**) &params.pVelocityTexture);

    std::optional<int32_t> motionBarrier;
    if (params.pVelocityTexture)
    {
        LOG_DEBUG("MotionVectors exist..");
        if (debugNames)
            params.pVelocityTexture->SetName(L"pVelocityTexture");

        if (std::optional<int32_t> barrier = Config::Instance()->MVResourceBarrier; barrier.has_value())
        {
            motionBarrier = barrier;
        }
        else if (State::Instance().NVNGX_Engine == NVSDK_NGX_ENGINE_TYPE_UNREAL ||
                 State::Instance().gameQuirks & GameQuirk::ForceUnrealEngine)
        {
            Config::Instance()->MVResourceBarrier.set_volatile_value(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            motionBarrier = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
    }
    else
    {
        flushColor();
        LOG_ERROR("MotionVectors not exist!!");
        return false;
    }

    ID3D12Resource* paramOutput = nullptr;

    if (InParameters->Get(NVSDK_NGX_Parameter_Output, &paramOutput) != NVSDK_NGX_Result_Success)
        InParameters->Get(NVSDK_NGX_Parameter_Output, (void**) &paramOutput);

    if (paramOutput)
    {
        LOG_DEBUG("Output exist..");
        if (debugNames)
            paramOutput->SetName(L"paramOutput");

        params.pOutputTexture = paramOutput;
    }
    else
    {
        flushColor();
        LOG_ERROR("Output not exist!!");
        return false;
    }

    std::optional<int32_t> depthBarrier;
    if (LowResMV())
    {
        if (inputs && inputs->depth)
            params.pDepthTexture = inputs->depth;
        else if (InParameters->Get(NVSDK_NGX_Parameter_Depth, &params.pDepthTexture) != NVSDK_NGX_Result_Success)
            InParameters->Get(NVSDK_NGX_Parameter_Depth, (void**) &params.pDepthTexture);

        if (params.pDepthTexture)
        {
            LOG_DEBUG("Depth exist..");
            if (debugNames)
                params.pDepthTexture->SetName(L"params.pDepthTexture");

            if (std::optional<int32_t> barrier = Config::Instance()->DepthResourceBarrier; barrier.has_value())
                depthBarrier = barrier;
        }
        else
        {
            flushColor();
            LOG_ERROR("Depth not exist!!");
            return false;
        }
    }

    if (pendingColor && motionBarrier && depthBarrier)
    {
        ForwardXeSSInputs(InCommandList, paramColor, *pendingColor, params.pVelocityTexture,
                          (D3D12_RESOURCE_STATES) *motionBarrier, params.pDepthTexture,
                          (D3D12_RESOURCE_STATES) *depthBarrier);
    }
    else
    {
        flushColor();
        // The V0.12 helper preserves order and falls back for aliases, pads,
        // combined states and identity transitions. No intervening GPU work.
        if (motionBarrier && depthBarrier)
            ForwardMotionDepth(InCommandList, params.pVelocityTexture,
                               (D3D12_RESOURCE_STATES) *motionBarrier, params.pDepthTexture,
                               (D3D12_RESOURCE_STATES) *depthBarrier);
        else if (motionBarrier)
            ForwardBarrier(InCommandList, params.pVelocityTexture, (D3D12_RESOURCE_STATES) *motionBarrier,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        else if (depthBarrier)
            ForwardBarrier(InCommandList, params.pDepthTexture, (D3D12_RESOURCE_STATES) *depthBarrier,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    if (!AutoExposure())
    {
        if (InParameters->Get(NVSDK_NGX_Parameter_ExposureTexture, &params.pExposureScaleTexture) !=
            NVSDK_NGX_Result_Success)
            InParameters->Get(NVSDK_NGX_Parameter_ExposureTexture, (void**) &params.pExposureScaleTexture);

        if (params.pExposureScaleTexture)
        {
            LOG_DEBUG("ExposureTexture exist..");

            if (std::optional<int32_t> barrier = Config::Instance()->ExposureResourceBarrier; barrier.has_value())
                ForwardBarrier(InCommandList, params.pExposureScaleTexture, (D3D12_RESOURCE_STATES) barrier.value(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        else
        {
            LOG_WARN("AutoExposure disabled but ExposureTexture is not exist, it may cause problems!!");
            State::Instance().autoExposure = true;
            State::Instance().changeBackend[_handle->Id] = true;
            return true;
        }
    }
    else
        LOG_DEBUG("AutoExposure enabled!");

    ID3D12Resource* paramReactiveMask = nullptr;
    InParameters->Get("FSR.reactive", &paramReactiveMask);
    bool supportsFloatResponsivePixelMask = Version() >= feature_version { 2, 0, 1 };

    if (paramReactiveMask != nullptr)
    {
        if (!Config::Instance()->DisableReactiveMask.value_or(!supportsFloatResponsivePixelMask))
        {
            if ((_xessInitFlags & XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK) == 0)
            {
                Config::Instance()->DisableReactiveMask = false;
                LOG_WARN("Reactive mask exist but not enabled, enabling it!");
                State::Instance().changeBackend[_handle->Id] = true;
                return true;
            }

            LOG_DEBUG("Using FSR reactive mask");
            params.pResponsivePixelMaskTexture = paramReactiveMask;

            if (std::optional<int32_t> barrier = Config::Instance()->MaskResourceBarrier; barrier.has_value())
                ForwardBarrier(InCommandList, paramReactiveMask, (D3D12_RESOURCE_STATES) barrier.value(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }
    else
    {
        if (InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, &paramReactiveMask) !=
            NVSDK_NGX_Result_Success)
            InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, (void**) &paramReactiveMask);

        if (!Config::Instance()->DisableReactiveMask.value_or(true) && paramReactiveMask)
        {
            LOG_DEBUG("Input Bias mask exist..");

            if ((_xessInitFlags & XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK) == 0)
            {
                Config::Instance()->DisableReactiveMask = false;
                LOG_WARN("Reactive mask exist but not enabled, enabling it!");
                State::Instance().changeBackend[_handle->Id] = true;
                return true;
            }

            if (std::optional<int32_t> barrier = Config::Instance()->MaskResourceBarrier; barrier.has_value())
                ForwardBarrier(InCommandList, paramReactiveMask, (D3D12_RESOURCE_STATES) barrier.value(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

            if (Config::Instance()->DlssReactiveMaskBias.value_or_default() > 0.0f && Bias->IsInit() &&
                Bias->CreateBufferResource(Device, paramReactiveMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
                Bias->CanRender())
            {
                Bias->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                if (Bias->Dispatch(InCommandList, paramReactiveMask,
                                   Config::Instance()->DlssReactiveMaskBias.value_or_default(), Bias->Buffer()))
                {
                    Bias->SetBufferState(InCommandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    params.pResponsivePixelMaskTexture = Bias->Buffer();
                }
            }
        }
    }

    if ((_xessInitFlags & XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK) > 0 && params.pResponsivePixelMaskTexture == nullptr)
    {
        LOG_WARN("Bias mask not exist and its enabled in config, it may cause problems!!");
        Config::Instance()->DisableReactiveMask = true;
        State::Instance().changeBackend[_handle->Id] = true;
        return true;
    }

    _hasColor = params.pColorTexture != nullptr;
    _hasMV = params.pVelocityTexture != nullptr;
    _hasOutput = params.pOutputTexture != nullptr;
    _hasDepth = params.pDepthTexture != nullptr;
    _hasExposure = params.pExposureScaleTexture != nullptr;
    _accessToReactiveMask = paramReactiveMask != nullptr;

    float MVScaleX = 1.0f;
    float MVScaleY = 1.0f;

    if (InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &MVScaleX) == NVSDK_NGX_Result_Success &&
        InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &MVScaleY) == NVSDK_NGX_Result_Success)
    {
        if (inputs)
        {
            inputs->scaleX = MVScaleX;
            inputs->scaleY = MVScaleY;
            inputs->haveScale = true;
        }
        const bool cacheable = std::isfinite(MVScaleX) && std::isfinite(MVScaleY);
        if (!fast || !_gtxVelocityValid || !cacheable ||
            std::bit_cast<uint32_t>(MVScaleX) != std::bit_cast<uint32_t>(_gtxVelocityX) ||
            std::bit_cast<uint32_t>(MVScaleY) != std::bit_cast<uint32_t>(_gtxVelocityY))
        {
            _gtxVelocityValid = false;
            xessResult = XeSSProxy::SetVelocityScale()(_xessContext, MVScaleX, MVScaleY);
            if (xessResult != XESS_RESULT_SUCCESS)
            {
                LOG_ERROR("xessSetVelocityScale: {0}", ResultToString(xessResult));
                return false;
            }
            _gtxVelocityX = MVScaleX;
            _gtxVelocityY = MVScaleY;
            _gtxVelocityValid = cacheable;
        }
    }
    else
    {
        _gtxVelocityValid = false;
        LOG_WARN("Can't get motion vector scales!");
    }

    float maxResponsiveMaskValue = 1.0f;

    if (InParameters->Get("XeSS.MaxResponsiveMaskValue", &maxResponsiveMaskValue) == NVSDK_NGX_Result_Success &&
        XeSSProxy::SetMaxResponsiveMaskValue() != nullptr)
    {
        const bool cacheable = std::isfinite(maxResponsiveMaskValue) &&
                               maxResponsiveMaskValue >= 0.0f && maxResponsiveMaskValue <= 1.0f;
        if (!fast || !_gtxMaskValid || !cacheable ||
            std::bit_cast<uint32_t>(maxResponsiveMaskValue) != std::bit_cast<uint32_t>(_gtxMaskMax))
        {
            _gtxMaskValid = false;
            xessResult = XeSSProxy::SetMaxResponsiveMaskValue()(_xessContext, maxResponsiveMaskValue);
            if (xessResult != XESS_RESULT_SUCCESS)
                LOG_ERROR("xessSetMaxResponsiveMaskValue: {0}", ResultToString(xessResult));
            else
            {
                _gtxMaskMax = maxResponsiveMaskValue;
                _gtxMaskValid = cacheable;
            }
        }
    }
    else
        _gtxMaskValid = false;

    // The direct path has already read all four input origins for this
    // evaluation. Keep the explicit output reads even when output subrects
    // are disabled, since that case forces the shared origin to zero.
    if (inputs)
    {
        const auto origin = [this](SubrectSlot slot, auto& dst)
        {
            const auto& rect = GetSubrect(slot);
            dst.x = rect.X;
            dst.y = rect.Y;
        };
        origin(SubrectSlot::Color, params.inputColorBase);
        origin(SubrectSlot::Depth, params.inputDepthBase);
        origin(SubrectSlot::MV, params.inputMotionVectorBase);
        origin(SubrectSlot::Mask, params.inputResponsiveMaskBase);
    }
    else
    {
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, &params.inputColorBase.x);
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, &params.inputColorBase.y);
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, &params.inputDepthBase.x);
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, &params.inputDepthBase.y);
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, &params.inputMotionVectorBase.x);
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, &params.inputMotionVectorBase.y);
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X,
                          &params.inputResponsiveMaskBase.x);
        InParameters->Get(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y,
                          &params.inputResponsiveMaskBase.y);
    }
    InParameters->Get(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, &params.outputColorBase.x);
    InParameters->Get(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, &params.outputColorBase.y);

    LOG_DEBUG("Executing!!");
    xessResult = XeSSProxy::D3D12Execute()(_xessContext, InCommandList, &params);

    if (xessResult != XESS_RESULT_SUCCESS)
    {
        _gtxVelocityValid = false;
        _gtxMaskValid = false;
        LOG_ERROR("xessD3D12Execute error: {0}", ResultToString(xessResult));
        return false;
    }

    // Count completed submissions only. Emit one record on the first
    // execute and then every 90 frames. No additional GPU query or fence.
    const bool firstSample = _gtxInputW == 0;
    if (!firstSample && (_gtxInputW != params.inputWidth || _gtxInputH != params.inputHeight))
        ++_gtxChanges;
    _gtxInputW = params.inputWidth;
    _gtxInputH = params.inputHeight;
    ++_gtxSamples;
    if (firstSample || _gtxSamples >= 90)
    {
        LOG_INFO("GTXLab XeSS active dimensions: frames={} render={}x{} output={}x{} changes={} direct={}",
                 _gtxSamples, _gtxInputW, _gtxInputH, TargetWidth(), TargetHeight(), _gtxChanges, inputs != nullptr);
        _gtxSamples = _gtxChanges = 0;
    }

    _frameCount++;

    return true;
}

XeSSFeatureDx12::~XeSSFeatureDx12() {}

