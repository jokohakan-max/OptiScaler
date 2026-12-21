#pragma once
#include "FFXFeature.h"
#include <upscalers/IFeature_Dx12.h>

#include "dx12/ffx_api_dx12.h"
#include "proxies/FfxApi_Proxy.h"
#include <shaders/auto_exposure/AE_Dx12.h>
#include <shaders/color_clamp/CC_Dx12.h>

class FFXFeatureDx12 : public FFXFeature, public IFeature_Dx12
{
  private:
    std::unique_ptr<AE_Dx12> _autoExposure;
    bool _customAutoExposure = false;

    std::unique_ptr<ColorClamp_Dx12> _colorClamp;
    ULONGLONG _lastBiasUseMs = 0;
    ULONGLONG _lastColorClampUseMs = 0;
    bool _compactClampUsed = false;
    bool _compactClampPrevious = false;
    bool _packedClampUsed = false;
    bool _packedClampPrevious = false;
    std::optional<bool> _packedClampSupported;
    bool _clampLayoutInitialized = false;
    uint64_t _lastClampSourceWidth = 0;
    uint32_t _lastClampSourceHeight = 0, _lastClampWidth = 0, _lastClampHeight = 0;
    uint32_t _loggedRenderWidth = 0, _loggedRenderHeight = 0;
    uint32_t _activeRenderWidth = 0, _activeRenderHeight = 0, _activeOutputWidth = 0, _activeOutputHeight = 0;
    unsigned _dimensionChanges = 0;
    bool _firstDispatchLogged = false;
    ULONGLONG _dispatchWindowStart = 0, _lastDispatchTick = 0;
    unsigned _dispatchCount = 0, _dispatchGaps = 0, _dispatchLongGaps = 0;
    ULONGLONG _dispatchGapSum = 0, _dispatchGapMax = 0;
    double _dispatchCpuSumMs = 0.0, _dispatchCpuMaxMs = 0.0;
    unsigned _dispatchCpuSlow = 0;

    // Custom upscaler dll, nullptr for the regular FFX ones
    CustomFfxModule* _customUpscaler = nullptr;

    // Module running the context, to see which FSR 4 model it picked
    HMODULE _upscalerModule = nullptr;

    NVSDK_NGX_Parameter* SetParameters(NVSDK_NGX_Parameter* InParameters);

    // Clamped copy of the color for FSR 4 models that can't handle non finite input, the color itself otherwise
    ID3D12Resource* ClampColorInput(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InColor,
                                     uint32_t renderWidth, uint32_t renderHeight,
                                     ID3D12Resource** fusedSource = nullptr);

    bool EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters,
                          RcasFrameInputs* inputs);
    bool EvaluateWithRcas(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* parameters,
                          RcasFrameInputs& inputs) override
    {
        return EvaluateInternal(list, parameters, &inputs);
    }

  protected:
    bool InitFFX(const NVSDK_NGX_Parameter* InParameters);
    UINT64 BackendScratchAllocationBytes(bool memoryPressure, ULONGLONG now) override;

  public:
    FFXFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters, const std::string& customUpscaler = "");

    bool InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;
    bool EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;
    bool QueryProviders(ID3D12Device* device);

    feature_version Version() override { return FFXFeature::Version(); }
    Upscaler GetUpscalerType() const final { return Upscaler::FFX; }
    API Api() const override { return IFeature_Dx12::Api(); }
    bool CallsUpscalerEndByItself() override { return IFeature_Dx12::CallsUpscalerEndByItself(); }
    std::optional<double> ReadUpscalerTime(void* commandQueue) override
    {
        return IFeature_Dx12::ReadUpscalerTime(commandQueue);
    };
    void ReadDetailedGpuTimes(void* commandQueue, std::vector<DetailedGpuTime>& detailedGpuTimes) override
    {
        return IFeature_Dx12::ReadDetailedGpuTimes(commandQueue, detailedGpuTimes);
    };

    bool IsWithDx12() final { return false; }

    ~FFXFeatureDx12()
    {
        if (State::Instance().isShuttingDown)
            return;

        if (_context != nullptr)
        {
            const bool sample = Device != nullptr && Device == State::Instance().currentD3D12Device;
            if (sample)
                LogLifecycleMemory("before-ffx-destroy");
            const auto result = FfxApiProxy::D3D12_DestroyContext(&_context, NULL);
            LOG_INFO("GTXLab FFX context destroy: handle={} result={}", Handle()->Id, static_cast<unsigned>(result));
            if (sample)
                LogLifecycleMemory("after-ffx-destroy");
        }
    }
};
