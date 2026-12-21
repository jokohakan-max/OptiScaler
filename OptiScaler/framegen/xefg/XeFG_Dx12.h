#pragma once

#include <framegen/IFGFeature_Dx12.h>

#include <proxies/XeLL_Proxy.h>
#include <proxies/XeFG_Proxy.h>

#include "shaders/depth_invert/DI_Dx12.h"
#include "XeFG_DynamicMFG.h"
#include "GTXLabCamera.h"
#include "GTXLabOverlap.h"
#include "GTXLabReplayGuard.h"

#include <atomic>
#include <wrl/client.h>
#include <xell.h>
#include <xell_d3d12.h>
#include <xefg_swapchain.h>
#include <xefg_swapchain_d3d12.h>
#include <xefg_swapchain_debug.h>

class XeFG_Dx12 : public virtual IFGFeature_Dx12
{
  private:
    xefg_swapchain_handle_t _swapChainContext = nullptr;
    xefg_swapchain_handle_t _fgContext = nullptr;

    uint32_t _width = 0;
    uint32_t _height = 0;
    bool _infiniteDepth = false;
    bool _reportedSkyProjection = false;
    uint64_t _skyVelocityWidth[BUFFER_COUNT] {};
    uint32_t _skyVelocityHeight[BUFFER_COUNT] {};
    // A missing input consumes a dispatch ID; reset on the next complete frame.
    bool _resetAfterMissingInputs = false;

    // A game-present interval measured on this swapchain, independently of the
    // cached global frame time copied into Streamline's constants.
    double _previousPresentTimeMs = 0.0;
    double _presentIntervalMs = 0.0;
    float _previousRawTimingMs = 0.0f;
    double _submittedGapMs = 0.0;
    bool _restartEpisode = false;
    GTXLabReplayGuard::Request _restartRequest;
    UINT64 _lastSubmittedInput = 0;
    unsigned _sequentialInputs = 0;
    unsigned _staleTimingCorrections = 0;
    // Successful SDK resource tags, indexed by slot and exact internal frame ID.
    std::atomic<UINT64> _depthTaggedFrame[BUFFER_COUNT] {};
    std::atomic<UINT64> _velocityTaggedFrame[BUFFER_COUNT] {};
    std::optional<bool> _haveHudless = std::nullopt;
    bool _uiComposition = false;
    ULONGLONG _uiRetryAfterMs = 0;
    std::optional<bool> _appliedDebugTag;
    std::optional<bool> _appliedDebugOnlyInterpolation;

    // GTX lab: sample process-local DXGI memory budget at a low frequency.
    ULONGLONG _lastMemorySampleMs = 0;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> _memoryBudgetAdapter;
    LUID _memoryBudgetAdapterLuid {};
    void SampleMemoryBudget();

    // One bounded recovery attempt per transition episode. Present/Dispatch path only.
    uint64_t _recoveryEpoch = 0;
    ULONGLONG _recoveryStartedMs = 0, _recoveryReadyMs = 0, _recoveryAttemptMs = 0;
    ULONGLONG _recoveryMemoryMs = 0;
    ULONGLONG _recoveryHoldMs = 0; // unarmed, bounded protection against learning a transient stall
    UINT64 _recoveryOverBytes = 0;
    double _recoveryBaselineMs = 0.0, _recoveryBeforeMs = 0.0;
    unsigned _recoverySlowWindows = 0;
    unsigned _recoveryLowPressureWindows = 0;
    bool _recoveryRequested = false, _recoveryAttempted = false, _recoveryReported = false;
    ULONGLONG _recoveryLastPresentMs = 0, _recoveryLastAttemptMs = 0;
    UINT64 _recoveryBaselineOverBytes = 0;
    unsigned _recoveryBaselineSamples = 0, _recoveryHealthyWindows = 0;
    bool _recoveryResumeReported = false;
    UINT64 _recoveryUsageBytes = 0, _recoveryAnchorBytes = 0;
    ULONGLONG _recoveryResumeMs = 0;
    ULONGLONG _recoveryGapMs = 0;
    unsigned _recoverySlowFrames = 0, _recoveryNoPressureFrames = 0;
    unsigned _recoveryBeforeSamples = 0;
    double _recoveryBeforeSum = 0.0;
    double _recoveryAfterSum = 0.0;
    unsigned _recoveryAfterSamples = 0, _recoveryAfterWindows = 0;
    int _recoveryInterpolationCount = -1;
    bool _recoveryInterrupted = false;
    bool _sameEpochEpisode = false;
    void ClearRecoveryHistory(const char* reason);
    void ArmRecoveryEpisode(ULONGLONG now, const char* reason);
    void ObserveRecoveryTransition();
    void ObserveRecoveryWindow(double meanMs, bool valid, double maxMs, bool foreground);
    bool TryPerformanceRecovery();

    // Explicit XeFG copies only; the SDK's internal copies are not visible here.
    std::atomic<unsigned> _explicitCopyReuses { 0 };
    std::atomic<unsigned> _explicitCopyAllocations { 0 };
    std::atomic<unsigned> _explicitCopyFailures { 0 };

    // GTX lab: aggregate timing observations without logging every frame.
    ULONGLONG _lastTimingReportMs = 0;
    unsigned _timingSamples = 0, _timingFallbacks = 0;
    unsigned _invalidGameTimes = 0, _invalidOptiTimes = 0;
    double _gameTimeSum = 0.0, _optiTimeSum = 0.0;
    double _gameTimeMax = 0.0, _optiTimeMax = 0.0;
    double _previousGameMs = 0.0, _gameDeltaSum = 0.0, _gameDeltaMax = 0.0;
    unsigned _gameDeltaCount = 0;
    void ReportFrameTiming(double gameMs, double optiMs, float selectedMs, int source, bool fallback);

    // Recorded on the dispatch thread only. No wait, event or pacing operation.
    struct DirectSample
    {
        ID3D12Fence* fence = nullptr;
        ID3D12CommandQueue* source = nullptr; // comparison only
        UINT64 value = 0, frame = 0;
        unsigned phase = 0;
        bool disabled = false;
        struct Counts
        {
            unsigned issued = 0, done = 0, pending = 0, skipped = 0, errors = 0;
            UINT64 us = 0, peak = 0;
        } counts;
    } _direct;
    void SampleDirect(bool eligible, UINT64 frame);

    // Dynamic MFG
    XeFG_DynamicMFG _dynamic;
    GTXLabCamera::Direction _submittedForward {};
    GTXLabCamera::Switch _combatSwitch {};
    bool _reportedInfiniteProjection = false;
    bool _reportedCameraBasis = false;

    // Private to this context. A projection value only, never a frame, resource or view.
    uint32_t _projectionKey[5] {};
    float _projectionData[16] {};
    bool _projectionValid = false;
    unsigned _projectionReused = 0, _projectionBuilt = 0;
    void SetGenerationOff(bool off); // Dynamic MFG 1X

    std::unique_ptr<DI_Dx12> _depthInvert;

    static void xefgLogCallback(const char* message, xefg_swapchain_logging_level_t level, void* userData);

    bool CreateSwapchainContext(ID3D12Device* device);
    bool DestroySwapchainContext();
    xefg_swapchain_d3d12_resource_data_t GetResourceData(FG_ResourceType type, Dx12Resource* fResource);

    bool Dispatch();
    bool DenseReadiness() const override final { return true; }

    GTXLabOverlap::Slot<FG_ResourceType, Dx12Resource> _stage[BUFFER_COUNT];
    GTXLabOverlap::Gate _stageGate {};
    bool _stageCandidate = false;
    unsigned _gtxStageCount = 0, _gtxBackendGeneration = 0;
    unsigned _stageAttempts = 0, _stagePrepared = 0, _stageRecycled = 0, _stagePeakUs = 0;
    unsigned _slotHits[BUFFER_COUNT] {}, _stageHits = 0;
    std::atomic<bool> _deferCounter { false };
    bool StagingReady() const override final { return _deferCounter.load(std::memory_order_relaxed); }
    void ClearFrameStorage(int index) override final;
    void AfterXeFGPresent(bool complete, double presentMs) override final;

  protected:
    void ReleaseObjects() override final;
    void CreateObjects(ID3D12Device* InDevice) override final;

  public:
    // Uses a temporary context, works before our FG swapchain exists. Returns 0 on failure
    static int QueryMaxInterpolationCount(ID3D12Device* device);

    // IFGFeature
    const char* Name() override final;
    feature_version Version() override final;
    HWND Hwnd() override final;

    // IFGFeature_Dx12
    bool CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, DXGI_SWAP_CHAIN_DESC* desc,
                                 IDXGISwapChain** swapChain) override final;
    bool CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                  DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                  IDXGISwapChain1** swapChain) override final;

    bool ReleaseSwapchain(HWND hwnd) override final;

    void CreateContext(ID3D12Device* device, FG_Constants& fgConstants) override final;
    void Activate() override final;
    void Deactivate() override final;
    void DestroyFGContext() override final;
    bool Shutdown() override final;

    void EvaluateState(ID3D12Device* device, FG_Constants& fgConstants) override final;

    bool Present() override final;

    bool SetResource(Dx12Resource* inputResource) override final;
    void SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) override final;

    void* FrameGenerationContext() override final;
    void* SwapchainContext() override final;

    XeFG_Dx12() : IFGFeature_Dx12(), IFGFeature()
    {
        if (XeFGProxy::Module() == nullptr)
            XeFGProxy::InitXeFG();
    }

    ~XeFG_Dx12();

    // Inherited via IFGFeature_Dx12
    bool SetInterpolatedFrameCount(UINT interpolatedFrameCount) override;
};

