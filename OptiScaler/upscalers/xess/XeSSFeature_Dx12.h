#pragma once
#include "XeSSFeature.h"

#include <upscalers/IFeature_Dx12.h>

class XeSSFeatureDx12 : public XeSSFeature, public IFeature_Dx12
{
  private:
    // Per-feature, never shared between XeSS contexts or APIs.
    // Cache only settings successfully accepted by the SDK.
    bool _gtxVelocityValid = false;
    float _gtxVelocityX = 0.0f, _gtxVelocityY = 0.0f;
    bool _gtxMaskValid = false;
    float _gtxMaskMax = 0.0f;
    uint32_t _gtxInputW = 0, _gtxInputH = 0, _gtxSamples = 0, _gtxChanges = 0;

    bool EvaluateXeSS(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* parameters, RcasFrameInputs* inputs);
    bool EvaluateWithRcas(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* parameters,
                          RcasFrameInputs& inputs) override
    {
        return EvaluateXeSS(list, parameters, &inputs);
    }

  protected:
  public:
    feature_version Version() override { return XeSSFeature::Version(); }
    Upscaler GetUpscalerType() const final { return Upscaler::XeSS; }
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

    XeSSFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters)
        : IFeature(InHandleId, InParameters), IFeature_Dx12(InHandleId, InParameters),
          XeSSFeature(InHandleId, InParameters)
    {
        if (XeSSProxy::Module() == nullptr)
            XeSSProxy::InitXeSS();

        _moduleLoaded = XeSSProxy::Module() != nullptr && XeSSProxy::D3D12CreateContext() != nullptr;
    }

    bool InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;
    bool EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;

    bool IsWithDx12() final { return false; }

    ~XeSSFeatureDx12();
};

