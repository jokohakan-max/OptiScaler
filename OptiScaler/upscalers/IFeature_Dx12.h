#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include "IFeature.h"
#include "../GTXLabFramePolicy.h"

#include "SysUtils.h"
#include <Util.h>
#include <menu/menu_dx12.h>
#include <shaders/output_scaling/OS_Dx12.h>
#include <shaders/rcas/RCAS_Dx12.h>
#include <shaders/bias/Bias_Dx12.h>
#include <shaders/magnifier/Magnifier_Dx12.h>
#include <shaders/resource_copy/RC_Dx12.h>
#include <gpu_time/GpuTime_Dx12.h>

class IFeature_Dx12 : public virtual IFeature
{
  private:
    struct ShaderPass
    {
        // Requests the target buffer it needs to write to. Returns the buffer the PREVIOUS stage must write to
        std::function<ID3D12Resource*(ID3D12Resource* nextOutput)> Setup;

        // Runs the shader
        std::function<bool(ID3D12Resource* input, ID3D12Resource* output)> Dispatch;

        // Internal state tracked by the pipeline setup loop
        ID3D12Resource* inputBuffer = nullptr;
        ID3D12Resource* outputBuffer = nullptr;
    };

    std::vector<std::tuple<ID3D12Resource*, D3D12_RESOURCE_STATES, D3D12_RESOURCE_STATES>> _barrierTransitions;

    void RestoreBarriers(ID3D12GraphicsCommandList* InCommandList);

    // Reuse already collected GPU timestamp samples; no extra queries or GPU waits.
    struct GpuStageStats
    {
        double sum = 0.0;
        double peak = 0.0;
        unsigned int count = 0;
    };
    std::array<GpuStageStats, 3> _gpuStageStats {};
    ULONGLONG _lastGpuStageReportMs = 0;
    void ReportGpuStageTimes();
    GTXLabFramePolicy::Cadence _gtxCadence {};
    unsigned _gtxStageOmitted = 0;

    // Keep per-instance samples. A matched restart can consult a short-lived scalar reference.
    struct FsrCostHistory
    {
        ULONGLONG lastMs = 0, gapMs = 0;
        unsigned width = 0, height = 0, targetWidth = 0, targetHeight = 0;
        double baseline = 0.0, sum = 0.0;
        unsigned blocks = 0, samples = 0, elevated = 0;
        unsigned restartBlocks = 0, restartElevated = 0;
        ULONGLONG restarted = 0;
    };
    FsrCostHistory _fsrCost {};
    void ObserveFsrCost(ULONGLONG now, double ms);

    // Independent process memory diagnostics, including when no FG swapchain is in use.
    Microsoft::WRL::ComPtr<IDXGIAdapter3> _gtxMemoryAdapter;
    LUID _gtxMemoryLuid {};
    ULONGLONG _gtxMemorySampleMs = 0;
    void SampleUpscalerMemory(const char* phase, bool force = false);

    // PadToMaxUpscaleSize quirk, the inputs padded to the max upscale size's render size and the output crop
    enum PadSlot : uint8_t
    {
        PadColor,
        PadDepth,
        PadMV,
        PadMask,
        PadReactive,
        PadTransparency,
        PadOutput,
        PadSlotCount
    };

    std::array<std::unique_ptr<RC_Dx12>, PadSlotCount> PadCopy;
    bool _padWarned = false;
    // Last actual padding use, for pressure-driven retirement of inactive scratch.
    ULONGLONG _lastRcasUseMs = 0;
    ULONGLONG _lastPadUseMs = 0;
    unsigned int _gtxLowHeadroomSamples = 0;

    // Padding costs the bigger size's work every frame, an upscale size kept this long gets its own upscaler
    static constexpr uint32_t PadStableFrames = 60;
    uint32_t _padStableFrames = 0;
    uint32_t _padLastUpscaleWidth = 0;
    uint32_t _padLastUpscaleHeight = 0;

    // Recreates for an upscale size padding can't reach or one that stayed the same, true when this frame can't run
    bool CheckPadRecreation(NVSDK_NGX_Parameter* InParameters, uint32_t InUpscaleWidth, uint32_t InUpscaleHeight);

    // Game's resources and render size the padding replaced, restored after EvaluateInternal
    struct PadRestore
    {
        std::vector<std::tuple<const char*, ID3D12Resource*, ID3D12Resource*>> Resources; // Name, game's, padded
        unsigned int RenderWidth = 0;
        unsigned int RenderHeight = 0;
    };

    bool IsPadBuffer(ID3D12Resource* InResource) const;
    ID3D12Resource* PadInput(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource, PadSlot InSlot,
                             uint32_t InWidth, uint32_t InHeight, uint32_t InPadWidth, uint32_t InPadHeight);

    // Replaces the inputs and the render size with padded ones, false when the upscale size needs no padding.
    // A failed padding turns it off and recreates the upscaler for the upscale size.
    bool PadInputs(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters, uint32_t InUpscaleWidth,
                   uint32_t InUpscaleHeight, PadRestore& OutRestore);
    void RestorePadding(NVSDK_NGX_Parameter* InParameters, const PadRestore& InRestore);

  protected:
    ID3D12Device* Device = nullptr;
    static inline std::unique_ptr<Menu_Dx12> Imgui = nullptr;
    std::unique_ptr<OS_Dx12> OutputScaler = nullptr;
    std::unique_ptr<RCAS_Dx12> RCAS = nullptr;
    std::unique_ptr<Bias_Dx12> Bias = nullptr;
    std::unique_ptr<Magnifier_Dx12> Magnifier = nullptr;

    std::unique_ptr<GpuTime_Dx12> UpscalerTime = nullptr;

    // Created on the first view that doesn't start at (0, 0)
    std::array<std::unique_ptr<RC_Dx12>, (size_t) SubrectSlot::Count> SubrectCopy;
    std::array<ULONGLONG, (size_t) SubrectSlot::Count> _subrectLastUseMs {};
    std::array<ID3D12Resource*, (size_t) SubrectSlot::Count> _subrectCopied {}; // This frame's copies

    void ResourceBarrier(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                         D3D12_RESOURCE_STATES InBeforeState, D3D12_RESOURCE_STATES InAfterState) const;

    // Recorded transitions are undone by Evaluate after the shader passes
    void ForwardBarrier(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                        D3D12_RESOURCE_STATES InBeforeState, D3D12_RESOURCE_STATES InAfterState);

    void ForwardXeSSInputs(ID3D12GraphicsCommandList* list, ID3D12Resource* color, D3D12_RESOURCE_STATES colorState,
                           ID3D12Resource* motion, D3D12_RESOURCE_STATES motionState, ID3D12Resource* depth,
                           D3D12_RESOURCE_STATES depthState);

    // Consecutive transitions with no command between them.
    void ForwardMotionDepth(ID3D12GraphicsCommandList* list, ID3D12Resource* motion, D3D12_RESOURCE_STATES motionState,
                            ID3D12Resource* depth, D3D12_RESOURCE_STATES depthState);

    // Warns once when the subrect doesn't fit the resource, logs it once and creates its copy shader
    bool CheckSubrect(SubrectSlot InSlot, const Subrect& InRect, ID3D12Resource* InResource);

    // Resource for backends without subrect support, a copy of the view when it doesn't start at (0, 0).
    // Call after the barrier forwarding, the copy is ours and must not get ForwardBarrier.
    ID3D12Resource* SubrectInput(ID3D12GraphicsCommandList* InCommandList, ID3D12Resource* InResource,
                                 SubrectSlot InSlot);

    // Masks with integer formats can't be read as float, they are treated as not given
    ID3D12Resource* MaskInput(ID3D12Resource* InResource);

    // Force a process-level memory snapshot only at lifecycle boundaries.
    void LogLifecycleMemory(const char* phase) { SampleUpscalerMemory(phase, true); }

    // Allocation estimates for our own live scratch only, not SDK or game memory.
    UINT64 ScratchAllocationBytes(ID3D12Resource* resource) const;
    virtual UINT64 BackendScratchAllocationBytes(bool memoryPressure, ULONGLONG now) { return 0; }

    virtual bool InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) = 0;
    virtual bool EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) = 0;

    // Borrowed for one FFX or XeSS evaluation only. No resource survives this call.
    struct RcasFrameInputs
    {
        ID3D12Resource* motion = nullptr;
        ID3D12Resource* depth = nullptr;
        float scaleX = 0.0f, scaleY = 0.0f;
        bool haveScale = false;
    };

    virtual bool EvaluateWithRcas(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* parameters,
                                  RcasFrameInputs&)
    {
        return EvaluateInternal(list, parameters);
    }

  public:
    bool Init(ID3D12Device* InDevice, ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters);
    bool Evaluate(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters);

    API Api() const override { return API::DX12; }
    std::optional<double> ReadUpscalerTime(void* commandQueue) override;
    void ReadDetailedGpuTimes(void* commandQueue, std::vector<DetailedGpuTime>& detailedGpuTimes) override;

    IFeature_Dx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters);

    ~IFeature_Dx12();
};
