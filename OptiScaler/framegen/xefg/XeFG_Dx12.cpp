#include "pch.h"
#include "XeFG_Dx12.h"
#include "GTXLabRestart.h"
#include "../../GTXLabWaitOverlap.h"
#include "../../GTXLabFramePolicy.h"

#include <hudfix/Hudfix_Dx11.h>
#include <hudfix/Hudfix_Dx12.h>

#include <menu/menu_overlay_dx.h>
#include <misc/DeferredRelease.h>
#include <misc/FrameLimit.h>
#include <low_latency/input/input_common.h>
#include <resource_tracking/ResTrack_dx12.h>

#include <magic_enum.hpp>

#include <DirectXMath.h>
#if defined(_M_X64) || defined(__SSE__)
#include <xmmintrin.h>
#endif
#include <cmath>
#include <chrono>
#include <type_traits>
#include <filesystem>
#include <Util.h>

using namespace DirectX;

void XeFG_Dx12::xefgLogCallback(const char* message, xefg_swapchain_logging_level_t level, void* userData)
{
    switch (level)
    {
    case XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG:
        spdlog::debug("XeFG Log: {}", message);
        return;

    case XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO:
        spdlog::info("XeFG Log: {}", message);
        return;

    case XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING:
        spdlog::warn("XeFG Log: {}", message);
        return;

    default:
        spdlog::error("XeFG Log: {}", message);
        return;
    }
}

int XeFG_Dx12::QueryMaxInterpolationCount(ID3D12Device* device)
{
    if (device == nullptr || (XeFGProxy::Module() == nullptr && !XeFGProxy::InitXeFG()) ||
        XeFGProxy::D3D12CreateContext() == nullptr || XeFGProxy::GetProperties() == nullptr ||
        XeFGProxy::Destroy() == nullptr)
    {
        return 0;
    }

#ifndef DONT_USE_XMX
    ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
#endif // !DONT_USE_XMX

    xefg_swapchain_handle_t context = nullptr;
    auto result = XeFGProxy::D3D12CreateContext()(device, &context);

    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        LOG_ERROR("D3D12CreateContext error: {} ({})", magic_enum::enum_name(result), (UINT) result);
        return 0;
    }

    // Only maxSupportedInterpolations is reported before swapchain init
    xefg_swapchain_properties_t props {};
    result = XeFGProxy::GetProperties()(context, &props);
    XeFGProxy::Destroy()(context);

    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        LOG_ERROR("GetProperties error: {} ({})", magic_enum::enum_name(result), (UINT) result);
        return 0;
    }

    LOG_INFO("Max supported interpolations: {}", props.maxSupportedInterpolations);
    return static_cast<int>(props.maxSupportedInterpolations);
}

bool XeFG_Dx12::CreateSwapchainContext(ID3D12Device* device)
{
    if (XeFGProxy::Module() == nullptr && !XeFGProxy::InitXeFG())
    {
        LOG_ERROR("XeFG proxy can't find libxess_fg.dll!");
        return false;
    }

    auto createResult = false;
    auto xellAcquired = false;

#ifndef DONT_USE_XMX
    ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
#endif // !DONT_USE_XMX

    do
    {
        auto result = XeFGProxy::D3D12CreateContext()(device, &_swapChainContext);

        if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            LOG_ERROR("D3D12CreateContext error: {} ({})", magic_enum::enum_name(result), (UINT) result);
            _swapChainContext = nullptr;
            return false;
        }

        _appliedDebugTag.reset();
        _appliedDebugOnlyInterpolation.reset();
        _resetAfterMissingInputs = false;
        _previousPresentTimeMs = _presentIntervalMs = 0.0;
        _previousRawTimingMs = 0.0f;
        _submittedGapMs = 0.0;
        _lastSubmittedInput = 0;
        _sequentialInputs = 0;
        _staleTimingCorrections = 0;
        for (size_t i = 0; i < BUFFER_COUNT; ++i)
        {
            _depthTaggedFrame[i].store(0, std::memory_order_relaxed);
            _velocityTaggedFrame[i].store(0, std::memory_order_relaxed);
        }
        _lastMemorySampleMs = 0;
        ClearRecoveryHistory("new_context");
        _recoveryLastPresentMs = _recoveryMemoryMs = 0;
        _recoveryUsageBytes = _recoveryOverBytes = 0;
        _recoveryInterrupted = false;
        _previousGameMs = _gameDeltaMax = _gameDeltaSum = 0.0;
        _gameDeltaCount = _recoverySlowFrames = _recoveryNoPressureFrames = 0;
        _memoryBudgetAdapter.Reset();
        _memoryBudgetAdapterLuid = {};
        _lastTimingReportMs = 0;
        _timingSamples = _timingFallbacks = _invalidGameTimes = _invalidOptiTimes = 0;
        _gameTimeSum = _optiTimeSum = _gameTimeMax = _optiTimeMax = 0.0;
        LOG_INFO("XeFG context created");
        // Do not request SDK debug messages that the active logger would discard.
        // Keep warnings, errors and information, and honor debug/trace logging at startup.
        const auto sdkLogLevel = spdlog::default_logger()->should_log(spdlog::level::debug) ?
                                     XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG : XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO;
        result = XeFGProxy::SetLoggingCallback()(_swapChainContext, sdkLogLevel, xefgLogCallback, nullptr);

        if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            LOG_ERROR("SetLoggingCallback error: {} ({})", magic_enum::enum_name(result), (UINT) result);
        }

        // XeFG reads the frames of the XeLL context it gets: the XeLL output's, or its own next to a Reflex or
        // AntiLag 2 output. Either stays valid until this context is destroyed.
        if (auto xellContext = InputCommon::acquire_xefg_xell(device); xellContext != nullptr)
        {
            xellAcquired = true;
            result = XeFGProxy::SetLatencyReduction()(_swapChainContext, xellContext);

            if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
            {
                LOG_ERROR("SetLatencyReduction error: {} ({})", magic_enum::enum_name(result), (UINT) result);
                break;
            }
        }
        else
        {
            LOG_ERROR("Couldn't create XeLL");
            break;
        }

        createResult = true;

    } while (false);

    // Callers take a context as created, a half initialized one is destroyed so the next try starts over
    if (!createResult && _swapChainContext != nullptr)
    {
        auto result = XeFGProxy::Destroy()(_swapChainContext);
        LOG_DEBUG("Destroyed the half initialized context: {} ({})", magic_enum::enum_name(result), (UINT) result);
        _swapChainContext = nullptr;

        // After the context, like DestroySwapchainContext
        if (xellAcquired)
            InputCommon::release_xefg_xell();
    }

    return createResult;
}

// The multiplier is shown from GetInterpolatedFrameCount, which also follows Dynamic MFG
const char* XeFG_Dx12::Name() { return "XeFG"; }

feature_version XeFG_Dx12::Version()
{
    if (XeFGProxy::InitXeFG())
    {
        auto ver = XeFGProxy::Version();
        return feature_version(ver.major, ver.minor, ver.patch);
    }

    return { 0, 0, 0 };
}

HWND XeFG_Dx12::Hwnd() { return _hwnd; }

bool XeFG_Dx12::DestroySwapchainContext()
{
    LOG_DEBUG("");

    if (_swapChainContext != nullptr && !State::Instance().isShuttingDown)
    {
        auto context = _swapChainContext;
        _swapChainContext = nullptr;

        auto result = XeFGProxy::Destroy()(context);

        LOG_INFO("Destroy result: {} ({})", magic_enum::enum_name(result), (UINT) result);

        // Set it back because context is not destroyed
        if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            _swapChainContext = context;
        }
        else
        {
            State::Instance().currentFGSwapchain = nullptr;
            _allowLowerFrameId = true;

            // New context starts with its defaults, Dispatch sets them again
            _framesToInterpolate = -1;
            _uiComposition = false;
            _uiRetryAfterMs = 0;

            // Its XeLL context isn't read anymore
            InputCommon::release_xefg_xell();
        }
    }

    return true;
}

// The only caller already holds the frame slot lock and has populated this entry.
// Consume it synchronously without another unordered_map lookup or cached pointer.
xefg_swapchain_d3d12_resource_data_t XeFG_Dx12::GetResourceData(FG_ResourceType type, Dx12Resource* fResource)
{
    xefg_swapchain_d3d12_resource_data_t resourceParam = {};
    resourceParam.validity = (fResource->validity == FG_ResourceValidity::ValidNow)
                                 ? XEFG_SWAPCHAIN_RV_ONLY_NOW
                                 : XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;

    resourceParam.resourceBase = { fResource->left, fResource->top };
    resourceParam.resourceSize = { static_cast<uint32_t>(fResource->width), fResource->height };
    resourceParam.pResource = fResource->GetResource();
    resourceParam.incomingState = fResource->state;

    switch (type)
    {
    case FG_ResourceType::Depth:
        resourceParam.type = XEFG_SWAPCHAIN_RES_DEPTH;
        break;

    case FG_ResourceType::HudlessColor:
        resourceParam.type = XEFG_SWAPCHAIN_RES_HUDLESS_COLOR;
        break;

    case FG_ResourceType::UIColor:
        resourceParam.type = XEFG_SWAPCHAIN_RES_UI;
        break;

    case FG_ResourceType::Velocity:
        resourceParam.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
        break;
    default:
        LOG_WARN("Unsupported resource type: {}", magic_enum::enum_name(type));
        return xefg_swapchain_d3d12_resource_data_t {};
    }

    return resourceParam;
}

// Explicit opt-in for a fixed Starfield 4X session only. This does not touch
// the saved multiplier or INI. Existing SDK, dynamic and game guards still apply.
static bool AutopilotFixedFour(int active, int capacity)
{
    if (active != 3 || capacity <= 3 || State::Instance().gameName != "Starfield")
        return false;
    std::error_code ec;
    const auto flag = Util::ExePath().parent_path() / L".gtxlab-autopilot-v03-fixed4";
    return std::filesystem::is_regular_file(std::filesystem::symlink_status(flag, ec)) && !ec;
}

bool XeFG_Dx12::CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, DXGI_SWAP_CHAIN_DESC* desc,
                                        IDXGISwapChain** swapChain)
{
    if (_swapChainContext == nullptr)
    {
        LOG_DEBUG("Creating swapchain context for the first time");

        if (State::Instance().currentD3D12Device == nullptr)
            return false;

        CreateSwapchainContext(State::Instance().currentD3D12Device);

        if (_swapChainContext == nullptr)
            return false;

        _width = desc->BufferDesc.Width;
        _height = desc->BufferDesc.Height;

        xefg_swapchain_properties_t props {};
        auto result = XeFGProxy::GetProperties()(_swapChainContext, &props);
        if (result == XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            _maxInterpolationCount = props.maxSupportedInterpolations;
            LOG_INFO("Max supported interpolations: {}", props.maxSupportedInterpolations);
        }
        else
        {
            LOG_ERROR("Can't get swapchain properties: {} ({})", magic_enum::enum_name(result), (UINT) result);
        }
    }

    IDXGIFactory* realFactory = nullptr;
    ID3D12CommandQueue* realQueue = nullptr;

    if (!CheckForRealObject(__FUNCTION__, factory, (IUnknown**) &realFactory))
        realFactory = factory;

    if (!CheckForRealObject(__FUNCTION__, cmdQueue, (IUnknown**) &realQueue))
        realQueue = cmdQueue;

    IDXGIFactory2* factory12 = nullptr;
    if (realFactory->QueryInterface(IID_PPV_ARGS(&factory12)) != S_OK)
        return false;

    factory12->Release();

    HWND hwnd = desc->OutputWindow;
    DXGI_SWAP_CHAIN_DESC1 scDesc {};

    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE; // No info
    scDesc.BufferCount = desc->BufferCount;
    scDesc.BufferUsage = desc->BufferUsage;
    scDesc.Flags = desc->Flags;
    scDesc.Format = desc->BufferDesc.Format;
    scDesc.Height = desc->BufferDesc.Height;
    scDesc.SampleDesc = desc->SampleDesc;

    switch (desc->BufferDesc.Scaling)
    {
    case DXGI_MODE_SCALING_CENTERED:
        scDesc.Scaling = DXGI_SCALING_ASPECT_RATIO_STRETCH;
        break;

    case DXGI_MODE_SCALING_STRETCHED:
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        break;

    case DXGI_MODE_SCALING_UNSPECIFIED:
        scDesc.Scaling = DXGI_SCALING_NONE;
        break;
    }

    scDesc.Stereo = false; // No info
    scDesc.SwapEffect = desc->SwapEffect;
    scDesc.Width = desc->BufferDesc.Width;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsDesc {};
    fsDesc.RefreshRate = desc->BufferDesc.RefreshRate;
    fsDesc.Scaling = desc->BufferDesc.Scaling;
    fsDesc.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
    fsDesc.Windowed = desc->Windowed;

    xefg_swapchain_d3d12_init_params_t params {};

    // GTXLab: keep the low-memory 4X default, while allowing optional
    // higher capacity at startup. The SDK maximum is selected explicitly by 0.
    // The initialized maximum is immutable for the lifetime of the swapchain.
    const int configuredCapacity = Config::Instance()->FGXeFGMaxInterpolationCount.value_or_default();
    int intTarget = configuredCapacity == 0 ? _maxInterpolationCount :
                                             std::min(_maxInterpolationCount, configuredCapacity);

    // For old libxess_fg versions we use max to control interpolation count.
    // Keep their existing initialization behavior.
    if (XeFGProxy::SetNumInterpolatedFrames() == nullptr)
        intTarget =
            Config::Instance()->FGInterpolationCount(Config::Instance()->FGXeFGInterpolationCount.value_or_default());

    // Fixed-count manual FG does not need additional swapchain capacity.
    // Keep the configured active count; only reduce the unused reservation.
    // Do not change legacy SDK behavior, game-controlled FG or dynamic MFG.
    if (XeFGProxy::SetNumInterpolatedFrames() != nullptr &&
        (Config::Instance()->GTXLabXeFGRightSizeCapacity.value_or_default() ||
         AutopilotFixedFour(Config::Instance()->FGXeFGInterpolationCount.value_or_default(), intTarget)) &&
        !Config::Instance()->FGFollowsGame() &&
        !Config::Instance()->FGXeFGDynamicMFG.value_or_default() &&
        !Config::Instance()->ForceXeLL.value_or_default())
    {
        const auto activeCount = Config::Instance()->FGXeFGInterpolationCount.value_or_default();
        if (activeCount >= 1 && activeCount < intTarget && intTarget <= _maxInterpolationCount)
        {
            LOG_INFO("GTXLab XeFG capacity right-size: reserved={} active={} restart_to_expand=true",
                     intTarget, activeCount);
            intTarget = activeCount;
        }
    }

    if (intTarget < 1 || intTarget > _maxInterpolationCount)
    {
        LOG_WARN("Invalid XeFG interpolation count: {}, max count: {}", intTarget, _maxInterpolationCount);

        intTarget = 1;
    }

    if (_framesToInterpolate > intTarget)
        Config::Instance()->FGXeFGInterpolationCount.set_volatile_value(intTarget);

    if (Config::Instance()->ForceXeLL.value_or_default())
        params.maxInterpolatedFrames = 1;

    params.maxInterpolatedFrames = intTarget;
    LOG_INFO("GTXLab XeFG init capacity: supported={} requested={}", _maxInterpolationCount, intTarget);

    params.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_NONE;

    if (Config::Instance()->FGXeFGDepthInverted.value_or_default())
        params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;

    if (Config::Instance()->FGXeFGJitteredMV.value_or_default())
        params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV;

    if (Config::Instance()->FGXeFGHighResMV.value_or_default())
        params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_HIGH_RES_MV;

    if (!Config::Instance()->FGUIPremultipliedAlpha.value_or_default())
        params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_UITEXTURE_NOT_PREMUL_ALPHA;

    LOG_DEBUG("Inverted Depth: {}", Config::Instance()->FGXeFGDepthInverted.value_or_default());
    LOG_DEBUG("Jittered Velocity: {}", Config::Instance()->FGXeFGJitteredMV.value_or_default());
    LOG_DEBUG("High Res MV: {}", Config::Instance()->FGXeFGHighResMV.value_or_default());

    if (Config::Instance()->FGXeFGDepthInverted.value_or_default())
        _constants.flags |= FG_Flags::InvertedDepth;

    if (Config::Instance()->FGXeFGJitteredMV.value_or_default())
        _constants.flags |= FG_Flags::JitteredMVs;

    if (Config::Instance()->FGXeFGHighResMV.value_or_default())
        _constants.flags |= FG_Flags::DisplayResolutionMVs;

#ifndef DONT_USE_XMX
    ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
#endif // !DONT_USE_XMX

    xefg_swapchain_result_t result;
    result = XeFGProxy::D3D12InitFromSwapChainDesc()(_swapChainContext, hwnd, &scDesc, &fsDesc, realQueue, factory12,
                                                     &params);

    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        LOG_ERROR("D3D12InitFromSwapChainDesc error: {} ({:X})", magic_enum::enum_name(result), (UINT) result);
        return false;
    }

    LOG_INFO("XeFG swapchain created");
    result = XeFGProxy::D3D12GetSwapChainPtr()(_swapChainContext, IID_PPV_ARGS(swapChain));
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        LOG_ERROR("D3D12GetSwapChainPtr error: {} ({})", magic_enum::enum_name(result), (UINT) result);
        return false;
    }

    // Dispatch and the menu must respect the initialized capacity, not the
    // larger hardware capability, until this swapchain is destroyed.
    _maxInterpolationCount = intTarget;
    LOG_INFO("GTXLab XeFG initialized capacity: {} generated frames", _maxInterpolationCount);

    // When forcing XeLL, always tell XeFG that FG is active, even tho we don't send anything
    if (State::Instance().activeFgInput == FGInput::ForceXeLL)
    {
        XeFGProxy::SetEnabled()(_swapChainContext, true);
    }

    _gameCommandQueue = realQueue;
    _swapChain = *swapChain;
    _hwnd = hwnd;

    return true;
}

bool XeFG_Dx12::CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                         DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                         IDXGISwapChain1** swapChain)
{
    if (_swapChainContext == nullptr)
    {
        if (State::Instance().currentD3D12Device == nullptr)
            return false;

        CreateSwapchainContext(State::Instance().currentD3D12Device);

        if (_swapChainContext == nullptr)
            return false;

        _width = desc->Width;
        _height = desc->Height;

        xefg_swapchain_properties_t props {};
        auto result = XeFGProxy::GetProperties()(_swapChainContext, &props);
        if (result == XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            _maxInterpolationCount = props.maxSupportedInterpolations;
            LOG_INFO("Max supported interpolations: {}", props.maxSupportedInterpolations);
        }
        else
        {
            LOG_ERROR("Can't get swapchain properties: {} ({})", magic_enum::enum_name(result), (UINT) result);
        }
    }

    IDXGIFactory* realFactory = nullptr;
    ID3D12CommandQueue* realQueue = nullptr;

    if (!CheckForRealObject(__FUNCTION__, factory, (IUnknown**) &realFactory))
        realFactory = factory;

    if (!CheckForRealObject(__FUNCTION__, cmdQueue, (IUnknown**) &realQueue))
        realQueue = cmdQueue;

    IDXGIFactory2* factory12 = nullptr;
    if (realFactory->QueryInterface(IID_PPV_ARGS(&factory12)) != S_OK)
        return false;

    factory12->Release();

    xefg_swapchain_d3d12_init_params_t params {};

    // GTXLab: keep the low-memory 4X default, while allowing optional
    // higher capacity at startup. The SDK maximum is selected explicitly by 0.
    // The initialized maximum is immutable for the lifetime of the swapchain.
    const int configuredCapacity = Config::Instance()->FGXeFGMaxInterpolationCount.value_or_default();
    int intTarget = configuredCapacity == 0 ? _maxInterpolationCount :
                                             std::min(_maxInterpolationCount, configuredCapacity);

    // For old libxess_fg versions we use max to control interpolation count.
    // Keep their existing initialization behavior.
    if (XeFGProxy::SetNumInterpolatedFrames() == nullptr)
        intTarget =
            Config::Instance()->FGInterpolationCount(Config::Instance()->FGXeFGInterpolationCount.value_or_default());

    // Fixed-count manual FG does not need additional swapchain capacity.
    // Keep the configured active count; only reduce the unused reservation.
    // Do not change legacy SDK behavior, game-controlled FG or dynamic MFG.
    if (XeFGProxy::SetNumInterpolatedFrames() != nullptr &&
        (Config::Instance()->GTXLabXeFGRightSizeCapacity.value_or_default() ||
         AutopilotFixedFour(Config::Instance()->FGXeFGInterpolationCount.value_or_default(), intTarget)) &&
        !Config::Instance()->FGFollowsGame() &&
        !Config::Instance()->FGXeFGDynamicMFG.value_or_default() &&
        !Config::Instance()->ForceXeLL.value_or_default())
    {
        const auto activeCount = Config::Instance()->FGXeFGInterpolationCount.value_or_default();
        if (activeCount >= 1 && activeCount < intTarget && intTarget <= _maxInterpolationCount)
        {
            LOG_INFO("GTXLab XeFG capacity right-size: reserved={} active={} restart_to_expand=true",
                     intTarget, activeCount);
            intTarget = activeCount;
        }
    }

    if (intTarget < 1 || intTarget > _maxInterpolationCount)
    {
        LOG_WARN("Invalid XeFG interpolation count: {}, max count: {}", intTarget, _maxInterpolationCount);

        intTarget = 1;
    }

    if (_framesToInterpolate > intTarget)
        Config::Instance()->FGXeFGInterpolationCount.set_volatile_value(intTarget);

    if (Config::Instance()->ForceXeLL.value_or_default())
        params.maxInterpolatedFrames = 1;

    params.maxInterpolatedFrames = intTarget;
    LOG_INFO("GTXLab XeFG init capacity: supported={} requested={}", _maxInterpolationCount, intTarget);

    params.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_NONE;

    if (Config::Instance()->FGXeFGDepthInverted.value_or_default())
        params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;

    if (Config::Instance()->FGXeFGJitteredMV.value_or_default())
        params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV;

    if (Config::Instance()->FGXeFGHighResMV.value_or_default())
        params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_HIGH_RES_MV;

    if (!Config::Instance()->FGUIPremultipliedAlpha.value_or_default())
        params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_UITEXTURE_NOT_PREMUL_ALPHA;

    LOG_DEBUG("Inverted Depth: {}", Config::Instance()->FGXeFGDepthInverted.value_or_default());
    LOG_DEBUG("Jittered Velocity: {}", Config::Instance()->FGXeFGJitteredMV.value_or_default());
    LOG_DEBUG("High Res MV: {}", Config::Instance()->FGXeFGHighResMV.value_or_default());

    if (Config::Instance()->FGXeFGDepthInverted.value_or_default())
        _constants.flags |= FG_Flags::InvertedDepth;

    if (Config::Instance()->FGXeFGJitteredMV.value_or_default())
        _constants.flags |= FG_Flags::JitteredMVs;

    if (Config::Instance()->FGXeFGHighResMV.value_or_default())
        _constants.flags |= FG_Flags::DisplayResolutionMVs;

    xefg_swapchain_result_t result;

    {
#ifndef DONT_USE_XMX
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
#endif // !DONT_USE_XMX
        result = XeFGProxy::D3D12InitFromSwapChainDesc()(_swapChainContext, hwnd, desc, pFullscreenDesc, realQueue,
                                                         factory12, &params);
    }

    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        LOG_ERROR("D3D12InitFromSwapChainDesc error: {} ({})", magic_enum::enum_name(result), (UINT) result);
        return false;
    }

    LOG_INFO("XeFG swapchain created");
    result = XeFGProxy::D3D12GetSwapChainPtr()(_swapChainContext, IID_PPV_ARGS(swapChain));
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        LOG_ERROR("D3D12GetSwapChainPtr error: {} ({})", magic_enum::enum_name(result), (UINT) result);
        return false;
    }

    // Dispatch and the menu must respect the initialized capacity, not the
    // larger hardware capability, until this swapchain is destroyed.
    _maxInterpolationCount = intTarget;
    LOG_INFO("GTXLab XeFG initialized capacity: {} generated frames", _maxInterpolationCount);

    // When forcing XeLL, always tell XeFG that FG is active, even tho we don't send anything
    if (State::Instance().activeFgInput == FGInput::ForceXeLL)
    {
        XeFGProxy::SetEnabled()(_swapChainContext, true);
    }

    _gameCommandQueue = realQueue;
    _swapChain = *swapChain;
    _hwnd = hwnd;

    return true;
}

void XeFG_Dx12::CreateContext(ID3D12Device* device, FG_Constants& fgConstants)
{
    _projectionValid = false;
    LOG_DEBUG("");

    if (device == nullptr)
    {
        static bool logged = false;
        if (!std::exchange(logged, true))
            LOG_ERROR("No D3D12 device");

        return;
    }

    _device = device;

    // GTXLab: modern XeFG with game-provided inputs does not need our auxiliary
    // command lists for normal SDK tagging. Keep eager setup for upscaler-driven
    // inputs, older SDKs, and explicit UI/debug drawing. The existing
    // GetUICommandList/GetSCCommandList paths create the objects on first use.
    const bool needsHelperObjects = State::Instance().activeFgInput == FGInput::Upscaler ||
                                    Version() < feature_version { 1, 2, 2 } ||
                                    Config::Instance()->FGDrawUIOverFG.value_or_default() ||
                                    State::Instance().fgHudlessCompare;
    if (needsHelperObjects)
        CreateObjects(device);
    else if (_uiCommandAllocator[0] == nullptr)
        LOG_INFO("GTXLab: deferred optional XeFG helper command objects");

    if (_fgContext == nullptr && _swapChainContext != nullptr)
    {
        _fgContext = _swapChainContext;
        _lastDispatchedFrame = 0;
    }

    if (_isActive)
    {
        LOG_INFO("FG context recreated while active, pausing");
        State::Instance().fgChanged = true;
        UpdateTarget();
        Deactivate();
    }
}

void XeFG_Dx12::Activate()
{
    LOG_DEBUG("");

    if (Config::Instance()->GTXLabXeFGUpscalerTransitionGuard.value_or_default() &&
        State::Instance().activeFgInput == FGInput::DLSSG && State::Instance().GtxUpscalerTransitionPending())
        return;

    auto currentFeature = State::Instance().currentFeature;
    bool nativeAA = false;
    if (State::Instance().activeFgInput == FGInput::Upscaler && currentFeature != nullptr)
        nativeAA = currentFeature->RenderWidth() == currentFeature->DisplayWidth();

    if (_swapChainContext != nullptr && _fgContext != nullptr && !_isActive &&
        (IsLowResMV() || nativeAA || (State::Instance().gameQuirks & GameQuirk::ForceFGRenderSizeMVs) ||
         Config::Instance()->FGXeFGIgnoreInitChecks.value_or_default()))
    {
        auto result = XeFGProxy::SetEnabled()(_swapChainContext, true);

        if (result == XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            _isActive = true;
            _lastDispatchedFrame = 0;
            _generationOff = false;
            _appliedDebugTag.reset();
            _appliedDebugOnlyInterpolation.reset();

            // FG back on: Dynamic MFG starts its averages over but keeps what it learned
            _dynamic.Restart();
            if (_recoveryAttemptMs != 0 && !_recoveryResumeReported)
            {
                _recoveryResumeReported = true;
                _recoveryResumeMs = GetTickCount64();
                LOG_INFO("GTXLab recovery: XeFG re-enabled after {} ms", GetTickCount64() - _recoveryAttemptMs);
            }
        }

        LOG_INFO("SetEnabled: true, result: {} ({})", magic_enum::enum_name(result), (UINT) result);
    }
}

void XeFG_Dx12::Deactivate()
{
    _projectionValid = false;
    _submittedGapMs = 0.0;
    LOG_DEBUG("");

    if (_isActive)
    {
        _recoveryInterrupted = true;
        auto fIndex = GetIndex();
        if (_uiCommandListResetted[fIndex])
        {
            LOG_DEBUG("Executing _uiCommandList[fIndex][{}]: {:X}", fIndex, (size_t) _uiCommandList[fIndex]);
            auto closeResult = _uiCommandList[fIndex]->Close();

            if (closeResult == S_OK)
                _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_uiCommandList[fIndex]);
            else
                LOG_ERROR("_uiCommandList[{}]->Close() error: {:X}", fIndex, (UINT) closeResult);

            _gameCommandQueue->Signal(_uiFence, _uiAllocatorFenceValues[fIndex]);

            _uiCommandListResetted[fIndex] = false;
        }

        xefg_swapchain_result_t result = XEFG_SWAPCHAIN_RESULT_SUCCESS;

        if (_swapChainContext != nullptr)
        {
            result = XeFGProxy::SetEnabled()(_swapChainContext, false);
            if (result == XEFG_SWAPCHAIN_RESULT_SUCCESS)
                _isActive = false;
        }
        else
        {
            _isActive = false;
        }

        // Activate switches frame generation back on
        _generationOff = false;

        //_lastDispatchedFrame = 0;
        _waitingNewFrameData = false;

        LOG_INFO("SetEnabled: false, result: {} ({})", magic_enum::enum_name(result), (UINT) result);
    }
}

void XeFG_Dx12::DestroyFGContext()
{
    Disable();

    if (_fgContext != nullptr)
        _fgContext = nullptr;

    ReleaseObjects();
}

bool XeFG_Dx12::Shutdown()
{
    MenuOverlayDx::CleanupRenderTarget(true, NULL);

    if (_fgContext != nullptr)
        DestroyFGContext();

    ReleaseObjects();

    if (_swapChainContext != nullptr)
        DestroySwapchainContext();

    return true;
}

void XeFG_Dx12::SampleMemoryBudget()
{
    if (_device == nullptr || _swapChain == nullptr)
        return;

    const auto now = GetTickCount64();
    if (_lastMemorySampleMs != 0 && now - _lastMemorySampleMs < 5000)
        return;
    _lastMemorySampleMs = now;

    const auto copyReuses = _explicitCopyReuses.exchange(0, std::memory_order_relaxed);
    const auto copyAllocations = _explicitCopyAllocations.exchange(0, std::memory_order_relaxed);
    const auto copyFailures = _explicitCopyFailures.exchange(0, std::memory_order_relaxed);
    LOG_INFO("GTXLab XeFG explicit copies: reused={} allocated={} failed={}", copyReuses, copyAllocations,
             copyFailures);

    // Cache the process-local telemetry adapter; avoid enumerating it in the render path
    // every five seconds. Reacquire on a device change, reset, or failed local query.
    const auto luid = _device->GetAdapterLuid();
    if (!_memoryBudgetAdapter || _memoryBudgetAdapterLuid.LowPart != luid.LowPart ||
        _memoryBudgetAdapterLuid.HighPart != luid.HighPart)
    {
        _memoryBudgetAdapter.Reset();
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
        if (FAILED(_swapChain->GetParent(IID_PPV_ARGS(factory.GetAddressOf()))) || !factory)
            return;

        if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(_memoryBudgetAdapter.GetAddressOf()))) ||
            !_memoryBudgetAdapter)
        {
            _memoryBudgetAdapter.Reset();
            return;
        }
        _memoryBudgetAdapterLuid = luid;
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO local {};
    DXGI_QUERY_VIDEO_MEMORY_INFO nonLocal {};
    const auto localResult = _memoryBudgetAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
    const auto nonLocalResult = _memoryBudgetAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal);
    if (FAILED(localResult))
    {
        _memoryBudgetAdapter.Reset();
        _recoveryMemoryMs = 0;
        _recoveryOverBytes = 0;
    }
    else
    {
        _recoveryMemoryMs = local.Budget != 0 ? now : 0;
        _recoveryUsageBytes = local.CurrentUsage;
        _recoveryOverBytes = local.Budget != 0 && local.CurrentUsage > local.Budget ?
                                 local.CurrentUsage - local.Budget : 0;
    }

    constexpr UINT64 MiB = 1024ull * 1024ull;
    if (SUCCEEDED(localResult))
    {
        LOG_INFO("GTXLab VRAM: local used={} MiB budget={} MiB headroom={} MiB over={} MiB",
                 local.CurrentUsage / MiB, local.Budget / MiB,
                 (local.Budget > local.CurrentUsage ? local.Budget - local.CurrentUsage : 0) / MiB,
                 (local.CurrentUsage > local.Budget ? local.CurrentUsage - local.Budget : 0) / MiB);
    }
    if (SUCCEEDED(nonLocalResult))
        LOG_INFO("GTXLab VRAM: nonlocal used={} MiB budget={} MiB", nonLocal.CurrentUsage / MiB,
                 nonLocal.Budget / MiB);
}

void XeFG_Dx12::ClearRecoveryHistory(const char* reason)
{
    _restartRequest = {};
    if (_recoveryAttemptMs && !_recoveryReported)
        LOG_INFO("GTXLab recovery inconclusive: reason={} clean_windows={}", reason, _recoveryAfterWindows);
    else if (_recoveryBaselineSamples >= 3)
        LOG_INFO("GTXLab recovery baseline cleared: reason={}", reason);

    // Preserve the independent cooldown, including across context recreation.
    _recoveryStartedMs = _recoveryReadyMs = _recoveryAttemptMs = _recoveryResumeMs = 0;
    _recoverySlowWindows = _recoveryHealthyWindows = _recoveryBaselineSamples = 0;
    _recoveryLowPressureWindows = 0;
    _recoveryRequested = _recoveryAttempted = _recoveryReported = _recoveryResumeReported = false;
    _recoveryBaselineMs = _recoveryBeforeMs = _recoveryAfterSum = 0.0;
    _recoveryBaselineOverBytes = _recoveryAnchorBytes = 0;
    _recoveryAfterSamples = _recoveryAfterWindows = 0;
    _recoveryGapMs = _recoveryBeforeSamples = 0;
    _recoveryBeforeSum = 0.0;
    _recoveryInterpolationCount = -1;
    _recoveryHoldMs = 0;
    _restartEpisode = false;
    _sameEpochEpisode = false;
}

void XeFG_Dx12::ArmRecoveryEpisode(ULONGLONG now, const char* reason)
{
    // One recovery per episode, with a separate cooldown even if the scene changes again.
    if (_recoveryStartedMs != 0 && now - _recoveryStartedMs <= 180000)
        return;
    if (_recoveryLastAttemptMs != 0 && now - _recoveryLastAttemptMs < 180000)
        return;
    if (_recoveryHoldMs)
    {
        LOG_INFO("GTXLab recovery hold ended: reason=episode");
        _recoveryHoldMs = 0;
    }
    _restartEpisode = false;
    _sameEpochEpisode = false;
    _recoveryStartedMs = now;
    _recoveryReadyMs = 0;
    _recoveryAttemptMs = 0;
    _recoveryAttempted = _recoveryReported = _recoveryRequested = _recoveryResumeReported = false;
    _recoverySlowWindows = _recoveryHealthyWindows = 0;
    _recoveryLowPressureWindows = 0;
    LOG_INFO("GTXLab recovery armed: reason={} epoch={} baseline_ms={:.2f} baseline_over_MiB={}",
             reason, _recoveryEpoch, _recoveryBaselineMs, _recoveryBaselineOverBytes / (1024ull * 1024));
}

void XeFG_Dx12::ObserveRecoveryTransition()
{
    auto& state = State::Instance();
    const auto now = GetTickCount64();
    const auto previousPresent = _recoveryLastPresentMs;
    _recoveryLastPresentMs = now;
    if (previousPresent == 0)
        LOG_INFO("GTXLab recovery configuration: enabled={} input={} minimum_slow_ms=55 relative_threshold=1.35",
                 Config::Instance()->GTXLabXeFGPerformanceRecovery.value_or_default(),
                 static_cast<int>(state.activeFgInput));
    if (!Config::Instance()->GTXLabXeFGPerformanceRecovery.value_or_default() ||
        state.activeFgInput != FGInput::DLSSG || state.isShuttingDown)
        return;

    const auto generation = GTXLabFramePolicy::generation.load(std::memory_order_acquire);
    if (_gtxBackendGeneration != generation)
    {
        _gtxBackendGeneration = generation;
        ClearRecoveryHistory("backend_switch");
        _recoveryInterrupted = true;
        _submittedGapMs = 0.0;
        _stageGate.Stop(8);
    }

    // Expire before an epoch change or present gap can arm against a stale
    // reference. A hold alone never triggers an SDK operation.
    if (_recoveryHoldMs && now - _recoveryHoldMs >= 15000)
    {
        LOG_INFO("GTXLab recovery hold ended: reason=timeout");
        ClearRecoveryHistory("hold_timeout");
    }

    const auto epoch = state.gtxUpscalerReleaseEpoch.load();
    if (epoch != _recoveryEpoch)
    {
        _restartRequest = {};
        _recoveryEpoch = epoch;
        _submittedGapMs = 0.0;
        if (_recoveryAttemptMs != 0)
            ClearRecoveryHistory("upscaler_changed");
        _recoveryInterrupted = true;
        _recoveryGapMs = 0;
        _sameEpochEpisode = false;
        // Do not freeze an untrained baseline during startup feature creation.
        if (_recoveryBaselineSamples >= 3)
            ArmRecoveryEpisode(now, "upscaler_release");
        _restartEpisode = _recoveryStartedMs && !_recoveryAttempted && state.gameName == "Starfield";
        _recoveryReadyMs = 0;
        _recoveryRequested = false;
        _recoverySlowWindows = _recoveryHealthyWindows = 0;
        _recoveryLowPressureWindows = 0;
    }
    // A building exit can interrupt delivery without changing the NGX handle.
    // Do not treat a gap alone as proof of a fault: sustained foreground slowdown
    // and recent DXGI memory pressure are still required before any SDK action.
    if (_recoveryBaselineSamples >= 3 && previousPresent != 0 && now - previousPresent >= 1000)
    {
        _recoveryInterrupted = true;
        _recoveryRequested = false;
        if (_recoveryAttemptMs != 0)
        {
            ClearRecoveryHistory("present_gap");
            return;
        }
        DWORD pid = 0;
        const auto foreground = GetForegroundWindow();
        if (foreground != nullptr)
            GetWindowThreadProcessId(foreground, &pid);
        if (pid == GetCurrentProcessId())
        {
            ArmRecoveryEpisode(now, "present_gap");
            if (_recoveryStartedMs && !_recoveryAttempted)
                _recoveryGapMs = now;
        }
    }
    if (_recoveryStartedMs != 0 && _recoveryReadyMs == 0 &&
        !state.GtxUpscalerTransitionPending())
        _recoveryReadyMs = now;
}

// Do not add a reset to an actively memory-starved system. This is a
// read-only system-wide guard, not a measurement of process hard faults.
static bool GtxSystemMemoryAllowsProbe()
{
    MEMORYSTATUSEX memory {};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory))
        return false;
    constexpr ULONGLONG MiB = 1024ull * 1024ull;
    return memory.ullAvailPhys >= std::max(768ull * MiB, memory.ullTotalPhys / 20) &&
           memory.ullTotalPageFile > 0 && memory.ullAvailPageFile >= memory.ullTotalPageFile / 20;
}

void XeFG_Dx12::ObserveRecoveryWindow(double meanMs, bool valid, double maxMs, bool foreground)
{
    auto& state = State::Instance();
    if (!Config::Instance()->GTXLabXeFGPerformanceRecovery.value_or_default() ||
        state.activeFgInput != FGInput::DLSSG || state.isShuttingDown)
        return;

    const auto now = GetTickCount64();
    const bool memoryFresh = _recoveryMemoryMs != 0 && now - _recoveryMemoryMs <= 10000;
    const bool stable = memoryFresh && foreground && !state.GtxUpscalerTransitionPending() &&
                        FrameLimit::targetFps() <= 0.0f && IsGenerating() && !_generationOff &&
                        Config::Instance()->IsFGEnabled() && _framesToInterpolate > 0;
    const bool timingValid = valid;
    valid = valid && stable && !_recoveryInterrupted;

    // Do not compare a light menu with a newly loaded world. A large change
    // in either direction invalidates the reference, even if the budget itself
    // has not moved. Smaller increases can still arm the pressure detector.
    if (_recoveryBaselineSamples && memoryFresh)
    {
        const auto delta = std::max(_recoveryUsageBytes, _recoveryAnchorBytes) -
                           std::min(_recoveryUsageBytes, _recoveryAnchorBytes);
        if (delta >= 384ull * 1024 * 1024 || _framesToInterpolate != _recoveryInterpolationCount)
        {
            ClearRecoveryHistory("workload_changed");
            return;
        }
    }

    if (_recoveryAttemptMs != 0)
    {
        // Discard the one partial interval containing our own pause. Reject a
        // later interruption instead of waiting for a faster scene to appear.
        if (!stable || !_recoveryResumeReported || now - _recoveryAttemptMs > 30000 || maxMs >= 1000.0)
        {
            ClearRecoveryHistory("interrupted_or_expired");
            return;
        }
        if (_lastTimingReportMs < _recoveryResumeMs)
            return;
        if (!valid)
        {
            ClearRecoveryHistory("invalid_window");
            return;
        }

        _recoveryAfterSum += meanMs * _timingSamples;
        _recoveryAfterSamples += _timingSamples;
        if (++_recoveryAfterWindows == 3)
        {
            _recoveryReported = true;
            LOG_INFO("GTXLab recovery result: epoch={} baseline_ms={:.2f} before_ms={:.2f} after_ms={:.2f} "
                     "over_MiB={} clean_windows={} samples={}",
                     _recoveryEpoch, _recoveryBaselineMs, _recoveryBeforeMs, _recoveryAfterSum / _recoveryAfterSamples,
                     _recoveryOverBytes / (1024ull * 1024), _recoveryAfterWindows, _recoveryAfterSamples);
            ClearRecoveryHistory("measurement_complete");
        }
        return;
    }

    if (_recoveryStartedMs != 0 && now - _recoveryStartedMs > 180000)
        ClearRecoveryHistory("expired");

    const double threshold = std::max(55.0, 1.35 * _recoveryBaselineMs);
    // The existing game/Opti timing samples also expose stalls that do not
    // manifest as a gap between calls to our Present hook.
    if (_recoveryBaselineSamples >= 3 && foreground && maxMs >= 1000.0)
        ArmRecoveryEpisode(now, "frame_timing_gap");

    // Independently arm on a large increase over the recent memory-pressure
    // baseline and a degraded clean timing window, even with no visible gap.
    if (_recoveryBaselineSamples >= 3 && valid && memoryFresh &&
        _recoveryOverBytes >= 192ull * 1024 * 1024 &&
        _recoveryOverBytes >= _recoveryBaselineOverBytes &&
        _recoveryOverBytes - _recoveryBaselineOverBytes >= 128ull * 1024 * 1024 &&
        meanMs >= threshold)
        ArmRecoveryEpisode(now, "memory_growth");

    if (_recoveryStartedMs == 0 && state.gameName == "Starfield" &&
        Config::Instance()->GTXLabXeFGGapRecovery.value_or_default() &&
        valid && _recoveryBaselineSamples >= 6 && _timingSamples >= 24 &&
        _recoveryOverBytes < 64ull * 1024 * 1024 &&
        std::max(_recoveryUsageBytes, _recoveryAnchorBytes) -
            std::min(_recoveryUsageBytes, _recoveryAnchorBytes) <= 128ull * 1024 * 1024 &&
        meanMs >= std::max(60.0, 1.20 * _recoveryBaselineMs) &&
        _optiTimeSum >= std::max(60.0, 1.20 * _recoveryBaselineMs) * _timingSamples &&
        _recoveryNoPressureFrames * 4 >= _timingSamples * 3 &&
        GtxSystemMemoryAllowsProbe())
    {
        ArmRecoveryEpisode(now, "same_epoch_dual_clock");
        if (_recoveryStartedMs == now)
        {
            _sameEpochEpisode = true;
            _recoveryGapMs = 0;
            _recoveryReadyMs = now;
            return; // only subsequent complete windows may request action
        }
    }

    if (_recoveryStartedMs == 0)
    {
        if (valid && memoryFresh)
        {
            // Starfield only. If both clocks slow under newly increased memory
            // pressure, keep the learned reference briefly instead of teaching
            // both moving averages that the slowdown and overage are normal.
            // A lasting workload shift retrains from scratch after 15 seconds.
            // Neither the arming criteria above nor the action gates below change.
            if (state.gameName == "Starfield" && _recoveryBaselineSamples >= 6 &&
                _recoveryOverBytes >= _recoveryBaselineOverBytes &&
                _recoveryOverBytes - _recoveryBaselineOverBytes >= 64ull * 1024 * 1024 &&
                meanMs >= 1.20 * _recoveryBaselineMs && _timingSamples > 0 &&
                _optiTimeSum >= 1.20 * _recoveryBaselineMs * _timingSamples)
            {
                if (!_recoveryHoldMs)
                {
                    _recoveryHoldMs = now;
                    LOG_INFO("GTXLab recovery hold: mean_ms={:.2f} baseline_ms={:.2f} over_MiB={}",
                             meanMs, _recoveryBaselineMs, _recoveryOverBytes / (1024ull * 1024));
                }
                return;
            }
            if (_recoveryHoldMs)
            {
                LOG_INFO("GTXLab recovery hold ended: reason=stable");
                _recoveryHoldMs = 0;
            }
            if (_recoveryBaselineSamples == 0)
            {
                _recoveryAnchorBytes = _recoveryUsageBytes;
                _recoveryInterpolationCount = _framesToInterpolate;
            }
            _recoveryBaselineMs = _recoveryBaselineSamples != 0 ?
                                      0.75 * _recoveryBaselineMs + 0.25 * meanMs : meanMs;
            _recoveryBaselineOverBytes = _recoveryBaselineSamples != 0 ?
                                             (_recoveryBaselineOverBytes * 3 + _recoveryOverBytes) / 4 :
                                             _recoveryOverBytes;
            _recoveryBaselineSamples = std::min(_recoveryBaselineSamples + 1, 100u);
        }
        return;
    }

    // A scene change that settles back near its old baseline is not a stuck
    // episode. Re-arm later without waiting three minutes if no attempt occurred.
    if (!_recoveryAttempted && valid && _recoveryBaselineSamples >= 3 &&
        meanMs <= 1.10 * _recoveryBaselineMs)
    {
        if (++_recoveryHealthyWindows >= 3)
        {
            LOG_INFO("GTXLab recovery cleared: gameplay returned near baseline");
            _recoveryStartedMs = _recoveryReadyMs = 0;
            _sameEpochEpisode = false;
            _recoveryRequested = false;
            _recoverySlowWindows = _recoveryHealthyWindows = 0;
            _recoveryLowPressureWindows = 0;
            return;
        }
    }
    else
        _recoveryHealthyWindows = 0;

    // A bounded Starfield-only probe for a post-transition regression with
    // no VRAM overage. Require four complete, sustained dual-clock windows, a
    // trained baseline, stable allocation and the existing cooldown.
    const auto allocationDelta = std::max(_recoveryUsageBytes, _recoveryAnchorBytes) -
                                 std::min(_recoveryUsageBytes, _recoveryAnchorBytes);
    const bool lowPressure = state.gameName == "Starfield" &&
        Config::Instance()->GTXLabXeFGGapRecovery.value_or_default() &&
        (_recoveryGapMs || _restartEpisode || _sameEpochEpisode) && _recoveryReadyMs &&
        now - _recoveryReadyMs >= 5000 && now - _recoveryReadyMs <= 180000 &&
        memoryFresh && _recoveryOverBytes < 64ull * 1024 * 1024 &&
        allocationDelta <= 128ull * 1024 * 1024 && _recoveryBaselineSamples >= 6 &&
        GtxSystemMemoryAllowsProbe();
    // An independently confirmed FSR regression can survive a feature
    // transition while DXGI is on either side of its budget. Accept a
    // complete clean bin only. Never count a reset or a loading gap.
    if (valid && _restartEpisode && !_recoveryAttempted && _recoveryBaselineSamples >= 6 &&
        _recoveryReadyMs && now - _recoveryReadyMs <= 22000 && _timingSamples >= 32 &&
        _framesToInterpolate == _recoveryInterpolationCount && state.gameName == "Starfield" &&
        !Config::Instance()->FGXeFGDynamicMFG.value_or_default() &&
        Config::Instance()->GTXLabXeFGGapRecovery.value_or_default())
    {
        const auto evidence = GTXLabRestart::corroborated.load(std::memory_order_relaxed);
        const GTXLabReplayGuard::Window recent { now, _recoveryReadyMs, _lastTimingReportMs, evidence,
                                                _timingSamples, _recoveryBaselineMs, meanMs,
                                                _optiTimeSum / _timingSamples, _gameTimeMax, _optiTimeMax };
        if (recent.Severe() && GtxSystemMemoryAllowsProbe())
        {
            _restartRequest = { now, _recoveryEpoch, evidence };
            _recoveryBeforeMs = meanMs;
            _recoveryRequested = true;
            _recoveryLowPressureWindows = 0;
            LOG_INFO("GTXLab restart window qualified: epoch={} age_ms={} gpu_age_ms={} frames={} game_ms={:.2f} "
                     "opti_ms={:.2f} baseline_ms={:.2f} over_MiB={}",
                     _recoveryEpoch, now - _recoveryReadyMs, now - evidence, _timingSamples, meanMs,
                     recent.opti, _recoveryBaselineMs, _recoveryOverBytes / (1024ull * 1024));
            return;
        }
    }
    if (lowPressure && !_recoveryAttempted && valid && _timingSamples >= 24 &&
        _lastTimingReportMs >= _recoveryReadyMs &&
        _recoveryNoPressureFrames * 4 >= _timingSamples * 3 &&
        meanMs >= std::max(60.0, 1.20 * _recoveryBaselineMs) &&
        _optiTimeSum >= std::max(60.0, 1.20 * _recoveryBaselineMs) * _timingSamples)
    {
        if (!_recoveryLowPressureWindows)
        {
            _recoveryBeforeSum = 0.0;
            _recoveryBeforeSamples = 0;
        }
        _recoverySlowWindows = 0;
        _recoveryBeforeSum += meanMs * _timingSamples;
        _recoveryBeforeSamples += _timingSamples;
        if (++_recoveryLowPressureWindows >= 4)
        {
            _recoveryRequested = true;
            _recoveryBeforeMs = _recoveryBeforeSum / _recoveryBeforeSamples;
        }
        LOG_INFO("GTXLab recovery no-pressure probe: epoch={} windows={} requested={} mean_ms={:.2f} paired_slow={}/{} threshold_ms={:.2f}",
                 _recoveryEpoch, _recoveryLowPressureWindows, _recoveryRequested, meanMs,
                 _recoveryNoPressureFrames, _timingSamples, std::max(60.0, 1.20 * _recoveryBaselineMs));
        return;
    }
    _recoveryLowPressureWindows = 0;

    if (_recoveryAttempted || _recoveryReadyMs == 0 || now - _recoveryReadyMs < 5000 ||
        state.GtxUpscalerTransitionPending() || !valid || _recoveryBaselineSamples < 3 ||
        !memoryFresh || _recoveryOverBytes < 64ull * 1024 * 1024 ||
        FrameLimit::targetFps() > 0.0f || !IsGenerating() || _generationOff)
    {
        if (!_recoveryAttempted)
            LOG_INFO("GTXLab recovery gate: epoch={} valid={} ready_ms={} pending={} baseline_ms={:.2f} baseline_samples={} over_MiB={} memory_fresh={} cap={:.2f} generating={} generation_off={} interrupted={} timing_valid={}",
                     _recoveryEpoch, valid, _recoveryReadyMs == 0 ? 0ull : now - _recoveryReadyMs,
                     state.GtxUpscalerTransitionPending(), _recoveryBaselineMs, _recoveryBaselineSamples,
                     _recoveryOverBytes / (1024ull * 1024), memoryFresh, FrameLimit::targetFps(),
                     IsGenerating(), _generationOff, _recoveryInterrupted, timingValid);
        _recoverySlowWindows = 0;
        _recoveryLowPressureWindows = 0;
        _recoveryRequested = false;
        return;
    }

    LOG_INFO("GTXLab recovery window: epoch={} mean_ms={:.2f} baseline_ms={:.2f} threshold_ms={:.2f} over_MiB={} preceding_slow_windows={}",
             _recoveryEpoch, meanMs, _recoveryBaselineMs, threshold,
             _recoveryOverBytes / (1024ull * 1024), _recoverySlowWindows);
    if (meanMs >= threshold)
    {
        if (!_recoverySlowWindows)
        {
            _recoveryBeforeSum = 0.0;
            _recoveryBeforeSamples = 0;
        }
        _recoveryBeforeSum += meanMs * _timingSamples;
        _recoveryBeforeSamples += _timingSamples;

        // After a foreground gap only, allow a single *complete* five-second
        // window when both clocks and FSR independently show a sustained jump.
        const auto slowBlock = state.gtxFsrSlowBlockMs.load(std::memory_order_relaxed);
        const bool severe = Config::Instance()->GTXLabXeFGGapRecovery.value_or_default() && _recoveryGapMs &&
                            _lastTimingReportMs >= _recoveryGapMs && now - _recoveryGapMs <= 15000 &&
                            slowBlock > _recoveryGapMs && now - slowBlock <= 3500 && _recoveryBaselineSamples >= 6 &&
                            _recoveryOverBytes >= 192ull * 1024 * 1024 && _timingSamples >= 24 &&
                            _recoverySlowFrames * 5 >= _timingSamples * 4 &&
                            meanMs >= std::max(100.0, 1.70 * _recoveryBaselineMs);
        // The old per-instance FSR history cannot survive a feature recreation.
        // A short-lived reference can corroborate a *full* severe restart window.
        const bool restart = _restartEpisode && _recoveryBaselineSamples >= 6 &&
                             Config::Instance()->GTXLabXeFGGapRecovery.value_or_default() &&
                             GTXLabRestart::Severe(now, _recoveryReadyMs, _lastTimingReportMs,
                                 GTXLabRestart::corroborated.load(std::memory_order_relaxed),
                                 _timingSamples, _recoverySlowFrames, meanMs, _optiTimeSum / _timingSamples,
                                 _recoveryBaselineMs, _recoveryOverBytes);
        if (++_recoverySlowWindows >= 2 || severe || restart)
        {
            if (restart)
                LOG_INFO("GTXLab restart recovery corroborated: epoch={} slow={} frames={}",
                         _recoveryEpoch, _recoverySlowFrames, _timingSamples);
            _recoveryRequested = true;
            _recoveryBeforeMs = _recoveryBeforeSum / _recoveryBeforeSamples;
            LOG_INFO("GTXLab recovery evidence: severe_gap={} slow_frames={} window_frames={} before_samples={}",
                     severe, _recoverySlowFrames, _timingSamples, _recoveryBeforeSamples);
        }
    }
    else
    {
        _recoverySlowWindows = 0;
        _recoveryLowPressureWindows = 0;
        _recoveryRequested = false;
    }
}

bool XeFG_Dx12::TryPerformanceRecovery()
{
    if (!_recoveryRequested)
    {
        // Discard a canceled request, but leave an empty ticket untouched on normal presents.
        if (_restartRequest.issued)
            _restartRequest = {};
        return false;
    }
    const auto restart = _restartRequest;
    _restartRequest = {};
    _recoveryRequested = false;
    auto& state = State::Instance();
    const auto now = GetTickCount64();
    if (restart.issued &&
        (!restart.Fresh(now, state.gtxUpscalerReleaseEpoch.load(),
                        GTXLabRestart::corroborated.load(std::memory_order_relaxed)) ||
         !_restartEpisode || state.gameName != "Starfield" || !GtxSystemMemoryAllowsProbe() ||
         !Config::Instance()->GTXLabXeFGGapRecovery.value_or_default() ||
         Config::Instance()->FGXeFGDynamicMFG.value_or_default() || !_hwnd ||
         GetForegroundWindow() != _hwnd || IsIconic(_hwnd) || _resetAfterMissingInputs ||
         _waitingNewFrameData || IsPaused()))
        return false;
    const auto allocationDelta = std::max(_recoveryUsageBytes, _recoveryAnchorBytes) -
                                 std::min(_recoveryUsageBytes, _recoveryAnchorBytes);
    const bool lowPressure = state.gameName == "Starfield" && _recoveryLowPressureWindows >= 4 &&
        Config::Instance()->GTXLabXeFGGapRecovery.value_or_default() &&
        (_recoveryGapMs || _restartEpisode || _sameEpochEpisode) && _recoveryReadyMs &&
        now - _recoveryReadyMs <= 180000 && allocationDelta <= 128ull * 1024 * 1024 &&
        _recoveryOverBytes < 64ull * 1024 * 1024 && GtxSystemMemoryAllowsProbe();
    if (_recoveryLowPressureWindows >= 4 && !lowPressure)
        return false;
    if (!Config::Instance()->GTXLabXeFGPerformanceRecovery.value_or_default() ||
        state.activeFgInput != FGInput::DLSSG || state.isShuttingDown ||
        _recoveryAttempted || _recoveryStartedMs == 0 || now - _recoveryStartedMs > 180000 ||
        _recoveryInterrupted || _framesToInterpolate != _recoveryInterpolationCount ||
        now - _lastTimingReportMs >= 250 || state.slFGInputs.GameStoppedProvidingInputs() ||
        state.GtxUpscalerTransitionPending() || !IsGenerating() || _generationOff ||
        !Config::Instance()->IsFGEnabled() || FrameLimit::targetFps() > 0.0f ||
        _recoveryMemoryMs == 0 || now - _recoveryMemoryMs > 10000 ||
        (_recoveryOverBytes < 64ull * 1024 * 1024 && !lowPressure && !restart.issued))
        return false;

    DWORD pid = 0;
    const auto foreground = GetForegroundWindow();
    if (!foreground || !GetWindowThreadProcessId(foreground, &pid) || pid != GetCurrentProcessId())
        return false;

    _recoveryAttempted = true;
    _recoveryLastAttemptMs = now;
    // Normal SDK disable and existing 10-frame pause. Never destroy the swapchain,
    // game heaps, SDK context or active GPU resources to force recovery.
    Deactivate();
    if (_isActive)
    {
        LOG_WARN("GTXLab recovery: XeFG disable failed, no further attempt this episode");
        ClearRecoveryHistory("deactivation_failed");
        return false;
    }
    _resetAfterMissingInputs = true;
    UpdateTarget();
    _recoveryAttemptMs = now;
    LOG_INFO("GTXLab recovery: XeFG paused for fresh frame data, epoch={} baseline_ms={:.2f} slow_ms={:.2f} over_MiB={}",
             _recoveryEpoch, _recoveryBaselineMs, _recoveryBeforeMs,
             _recoveryOverBytes / (1024ull * 1024));
    return true;
}

// Autopilot recording only. Sample the direct queue before the SDK present.
// Completion at the following dispatch does not measure total GPU duration,
// hardware queue depth or the time spent inside XeFG.
void XeFG_Dx12::SampleDirect(bool eligible, UINT64 frame)
{
    static const bool enabled = [] {
        wchar_t option[2] {};
        return GetEnvironmentVariableW(L"GTXLAB_DIRECT_SAMPLE", option, 2) == 1 && option[0] == L'1';
    }();
    auto& probe = _direct;
    if (!enabled || probe.disabled)
        return;
    auto* queue = _gameCommandQueue;
    auto& counts = probe.counts;
    if (probe.frame)
    {
        if (!eligible || !queue || probe.source != queue || frame != probe.frame + 1 ||
            !(_presentIntervalMs > 0 && _presentIntervalMs < 250))
            ++counts.skipped;
        else
        {
            const auto completed = probe.fence->GetCompletedValue();
            if (completed == UINT64_MAX)
            {
                ++counts.errors;
                probe.disabled = true;
            }
            else if (completed >= probe.value)
                ++counts.done;
            else
                ++counts.pending;
        }
        probe.frame = 0;
    }
    if (probe.disabled || !eligible || !frame || !queue || (++probe.phase & 7u))
        return;
    if (!probe.fence)
    {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            FAILED(queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&probe.fence))) || !probe.fence)
        {
            ++counts.errors;
            probe.disabled = true;
            return;
        }
        probe.source = queue;
    }
    if (probe.source != queue)
    {
        ++counts.skipped;
        probe.disabled = true;
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    const auto result = queue->Signal(probe.fence, ++probe.value);
    const auto us = static_cast<UINT64>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count());
    counts.us += us;
    counts.peak = std::max(counts.peak, us);
    if (FAILED(result))
    {
        ++counts.errors;
        probe.disabled = true;
        return;
    }
    ++counts.issued;
    probe.frame = frame;
    // Stop submitting markers if Signal itself is unusually expensive.
    if (us >= 1000)
    {
        ++counts.skipped;
        probe.frame = 0;
        probe.disabled = true;
    }
    else
        GTXLabWaitOverlap::Publish(probe.fence, probe.value, _gtxStageCount);
}

void XeFG_Dx12::ReportFrameTiming(double gameMs, double optiMs, float selectedMs, int source, bool fallback)
{
    const auto now = GetTickCount64();
    if (_lastTimingReportMs == 0)
        _lastTimingReportMs = now;
    ++_timingSamples;
    if (_recoveryGapMs || _restartEpisode)
    {
        const auto slow = std::max(90.0, 1.5 * _recoveryBaselineMs);
        if (gameMs >= slow && optiMs >= slow)
            ++_recoverySlowFrames;
    }
    if (_recoveryBaselineSamples >= 6)
    {
        const auto moderate = std::max(60.0, 1.20 * _recoveryBaselineMs);
        if (std::isfinite(gameMs) && std::isfinite(optiMs) && gameMs >= moderate && optiMs >= moderate)
            ++_recoveryNoPressureFrames;
    }
    if (fallback)
        ++_timingFallbacks;

    if (std::isfinite(gameMs) && gameMs > 0.0)
    {
        _gameTimeSum += gameMs;
        _gameTimeMax = std::max(_gameTimeMax, gameMs);
        if (_previousGameMs > 0.0 && _previousGameMs < 250.0 && gameMs < 250.0)
        {
            const auto delta = std::abs(gameMs - _previousGameMs);
            _gameDeltaSum += delta;
            _gameDeltaMax = std::max(_gameDeltaMax, delta);
            ++_gameDeltaCount;
        }
        _previousGameMs = gameMs;
    }
    else
    {
        ++_invalidGameTimes;
        _previousGameMs = 0.0;
    }
    if (std::isfinite(optiMs) && optiMs > 0.0)
    {
        _optiTimeSum += optiMs;
        _optiTimeMax = std::max(_optiTimeMax, optiMs);
    }
    else
        ++_invalidOptiTimes;

    if (now - _lastTimingReportMs < 5000)
        return;
    const auto gameCount = _timingSamples - _invalidGameTimes;
    const auto optiCount = _timingSamples - _invalidOptiTimes;
    LOG_INFO("GTXLab Timing: samples={} source={} game_avg={:.2f} game_max={:.2f} opti_avg={:.2f} opti_max={:.2f} selected={:.2f} invalid_game={} invalid_opti={} fallbacks={}",
             _timingSamples, source, gameCount ? _gameTimeSum / gameCount : 0.0, _gameTimeMax,
             optiCount ? _optiTimeSum / optiCount : 0.0, _optiTimeMax, selectedMs,
             _invalidGameTimes, _invalidOptiTimes, _timingFallbacks);
    LOG_INFO("GTXLab pacing: configured_cap={:.2f} effective_cap={:.2f} dynamic={} target_as_cap={} dynamic_cap={:.2f} last_present_ms={:.3f} last_sleep_ms={:.3f} active_interpolations={}",
             Config::Instance()->FramerateLimit.value_or_default(), FrameLimit::targetFps(),
             Config::Instance()->FGXeFGDynamicMFG.value_or_default(),
             Config::Instance()->FGXeFGTargetAsCapDMFG.value_or_default(),
             State::Instance().xefgDynamicCapFps, State::Instance().lastFGPresentMs,
             InputCommon::peek_sleep_ms(), _framesToInterpolate);
    auto& probeStats = _direct.counts;
    if (probeStats.issued || probeStats.done || probeStats.pending || probeStats.skipped || probeStats.errors)
    {
        LOG_INFO("GTXLab direct probe: issued={} next_done={} next_pending={} skipped={} errors={} signal_us={} peak_us={}",
                 probeStats.issued, probeStats.done, probeStats.pending, probeStats.skipped, probeStats.errors,
                 probeStats.us, probeStats.peak);
        probeStats = {};
    }
    if (_stageAttempts)
    {
        LOG_INFO("GTXLab XeFG overlap: attempts={} prepared={} hits={} recycled={} fallback={} rollbacks={} peak_us={}",
                 _stageAttempts, _stagePrepared, _stageHits, _stageRecycled,
                 _stageAttempts - _stagePrepared, _stageGate.rollbacks, _stagePeakUs);
        _stageAttempts = _stagePrepared = _stageHits = _stageRecycled = _stagePeakUs = _stageGate.rollbacks = 0;
    }
    if (_projectionReused || _projectionBuilt)
    {
        LOG_INFO("GTXLab XeFG projection: reused={} built={}", _projectionReused, _projectionBuilt);
        _projectionReused = _projectionBuilt = 0;
    }
    // A separate line preserves compatibility with the existing benchmark parser.
    DWORD foregroundPid = 0;
    const auto foreground = GetForegroundWindow();
    if (foreground != nullptr)
        GetWindowThreadProcessId(foreground, &foregroundPid);
    const auto window = _hwnd != nullptr ? _hwnd : State::Instance().currentSwapchainDesc.OutputWindow;
    LOG_INFO("GTXLab frame variance: pairs={} avg_abs_delta_ms={:.3f} max_abs_delta_ms={:.3f} foreground={} minimized={}",
             _gameDeltaCount, _gameDeltaCount ? _gameDeltaSum / _gameDeltaCount : 0.0, _gameDeltaMax,
             foregroundPid == GetCurrentProcessId(), window != nullptr && IsIconic(window));
    const bool recoveryValid = gameCount >= 15 && _invalidGameTimes == 0 && _invalidOptiTimes == 0 &&
                               _timingFallbacks == 0 && _gameTimeMax < 250.0 && _optiTimeMax < 250.0 &&
                               now - _lastTimingReportMs < 6000;
    ObserveRecoveryWindow(gameCount ? _gameTimeSum / gameCount : 0.0, recoveryValid,
                          std::max(_gameTimeMax, _optiTimeMax),
                          foregroundPid == GetCurrentProcessId() && window != nullptr && !IsIconic(window));
    _recoveryInterrupted = false;
    _gameDeltaCount = _recoverySlowFrames = _recoveryNoPressureFrames = 0;
    _gameDeltaSum = _gameDeltaMax = 0.0;
    _lastTimingReportMs = now;
    _timingSamples = _timingFallbacks = _invalidGameTimes = _invalidOptiTimes = 0;
    _gameTimeSum = _optiTimeSum = _gameTimeMax = _optiTimeMax = 0.0;
}

bool XeFG_Dx12::Dispatch()
{
    // One dispatch only, even on failed tags or missing inputs.
    const auto previousGap = _submittedGapMs;
    _submittedGapMs = 0.0;
    LOG_FUNC();

    // A game-off request alone is not sufficient: some games still supply valid FG inputs
    // when manual OptiScaler FG is enabled. Only suppress when the game also withdraws one.
    auto& inputState = State::Instance();
    if (inputState.activeFgInput == FGInput::DLSSG && inputState.slFGInputs.GameStoppedProvidingInputs())
    {
        if (IsActive())
        {
            _resetAfterMissingInputs = true;
            Disable();
            ResetCounters();
            LOG_INFO("GTXLab: suspended XeFG after game disabled DLSSG and withdrew required input");
        }
        return false;
    }

    UINT64 willDispatchFrame = 0;
    auto fIndex = GetDispatchIndex(willDispatchFrame);
    if (fIndex < 0)
        return false;

    if (!IsActive() || IsPaused())
        return false;

    SampleMemoryBudget();

    LOG_DEBUG("_frameCount: {}, willDispatchFrame: {}, fIndex: {}", _frameCount, willDispatchFrame, fIndex);

    auto& cfg = *Config::Instance();
    constexpr auto required = ReadyBit(FG_ResourceType::Depth) | ReadyBit(FG_ResourceType::Velocity);
    const auto ready = _denseReady[fIndex].load(std::memory_order_acquire);
    const bool temporalGuard = cfg.GTXLabXeFGTemporalGuard.value_or_default() &&
                               inputState.activeFgInput == FGInput::DLSSG;
    const bool guardStarfield = temporalGuard && inputState.gameName == "Starfield";
    const auto depthFrame = _depthTaggedFrame[fIndex].load(std::memory_order_acquire);
    const auto velocityFrame = _velocityTaggedFrame[fIndex].load(std::memory_order_acquire);
    const bool mismatchedTags = temporalGuard && willDispatchFrame != 0 &&
                                (depthFrame != willDispatchFrame || velocityFrame != willDispatchFrame);
    if (mismatchedTags)
        LOG_INFO("GTXLab XeFG tag identity mismatch: dispatch={} depth={} velocity={}",
                 willDispatchFrame, depthFrame, velocityFrame);
    if ((ready & required) != required || mismatchedTags)
    {
        _resetAfterMissingInputs = true;
        LOG_WARN("Depth or Velocity is not ready, pausing XeFG until fresh frame data");
        State::Instance().fgChanged = true;
        UpdateTarget();
        Deactivate();
        return false;
    }

    auto& state = inputState;

    if (XeFGProxy::SetUiCompositionState() != nullptr &&
        cfg.FGXeFGUIComposition.value_or_default() != _uiComposition && IsUsingHudless(fIndex) &&
        GetTickCount64() >= _uiRetryAfterMs)
    {
        // Do not commit a UI composition change until XeFG accepts it.
        const bool requestedUi = cfg.FGXeFGUIComposition.value_or_default();

        auto uiState =
            requestedUi ? XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED : XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_DISABLED;

#ifndef DONT_USE_XMX
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
#endif // !DONT_USE_XMX

        auto uiResult = XeFGProxy::SetUiCompositionState()(_swapChainContext, uiState);

        if (uiResult != XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            _uiRetryAfterMs = GetTickCount64() + 5000;
            LOG_ERROR("SetUiCompositionState error: {} ({})", magic_enum::enum_name(uiResult), (UINT) uiResult);
        }
        else
        {
            _uiComposition = requestedUi;
            _uiRetryAfterMs = 0;
            state.WAR_xefgRequestFGToggle = true;
            if (guardStarfield)
                LOG_INFO("GTXLab XeFG UI transition: enabled={} frame={}", _uiComposition, willDispatchFrame);
        }
    }

    if (XeFGProxy::SetNumInterpolatedFrames() != nullptr)
    {
        if (cfg.FGXeFGInterpolationCount.value_or_default() > _maxInterpolationCount)
        {
            cfg.FGXeFGInterpolationCount = _maxInterpolationCount;
            LOG_WARN("Requested interpolation count is higher than max supported, setting to max: {}",
                     _maxInterpolationCount);
        }

        int targetCount = std::clamp(
            cfg.FGInterpolationCount(cfg.FGXeFGInterpolationCount.value_or_default()),
            1, std::max(_maxInterpolationCount, 1));

        // Dynamic MFG, the game's wait in the present path is its last present
        const HWND window = _hwnd != nullptr ? _hwnd : state.currentSwapchainDesc.OutputWindow;
        const auto dynamic =
            _dynamic.Update(targetCount, _framesToInterpolate, _generationOff, state.lastFGPresentMs, window);
        bool dynamicChange = dynamic.ownChange;

        // 1X: frame generation off. XeFG keeps its count, so nothing is rebuilt, and turns back on in microseconds;
        // its first frame after that has no history and shows the real frame alone.
        if (dynamic.generationOff != _generationOff)
            SetGenerationOff(dynamic.generationOff);

        targetCount = dynamic.count;

        // Optional live 4x <-> 3x. Never change the configured count or capacity.
        const bool eligible = guardStarfield && !dynamic.dynamic && !dynamic.generationOff &&
                              !cfg.FGFollowsGame() && targetCount == 3 &&
                              (_framesToInterpolate == 3 || _framesToInterpolate == 2);
        const bool pressed = eligible && (GetAsyncKeyState(VK_F6) & 0x8000) &&
                             (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000);
        const bool switched = _combatSwitch.Update(eligible, pressed,
                                                   pressed && window != nullptr && GetForegroundWindow() == window);
        if (_combatSwitch.reduced)
            targetCount = 2;
        dynamicChange = dynamicChange || switched;

        if (_framesToInterpolate != targetCount)
        {
            LOG_INFO("Interpolation count changed {} -> {}", _framesToInterpolate, targetCount);

            // XeFG 3.x changes the count at the next frame, Dynamic MFG's own changes skip the FG toggle
            if (!dynamicChange)
                state.WAR_xefgRequestFGToggle = true;

#ifndef DONT_USE_XMX
            ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
#endif // !DONT_USE_XMX

            auto intResult = XeFGProxy::SetNumInterpolatedFrames()(_swapChainContext, targetCount);

            if (intResult == XEFG_SWAPCHAIN_RESULT_SUCCESS)
            {
                _framesToInterpolate = targetCount;
                if (switched)
                    LOG_INFO("GTXLab XeFG combat switch: {}X (session only)", targetCount + 1);
            }
            else if (switched)
                _combatSwitch.reduced = _framesToInterpolate == 2;

            if (intResult != XEFG_SWAPCHAIN_RESULT_SUCCESS)
            {
                LOG_ERROR("SetNumInterpolatedFrames error: {} ({})", magic_enum::enum_name(intResult),
                          (UINT) intResult);
            }
        }
    }

    // Workaround for wrong frame limit
    if (state.WAR_xefgRequestFGToggle)
    {
        state.WAR_xefgRequestFGToggle = false;

        state.fgChanged = true;
        UpdateTarget();
        Deactivate();

        // UpdateTarget invalidates this dispatch's eligibility. Do not continue
        // tagging resources or presenting an interpolation across a reset.
        LOG_INFO("GTXLab: skipped XeFG dispatch after requested FG reset");
        return false;
    }

    // Modern XeFG has no use for the old HUD-presence workaround.
    // Keep the initial record, but avoid rescanning every modern dispatch.
    if (!_haveHudless.has_value())
    {
        _haveHudless = IsUsingHudless(fIndex);
    }
    else
    {
        static auto version = Version();
        if (version < feature_version { 1, 2, 2 })
        {
            const bool usingHudless = IsUsingHudless(fIndex);
            if (_haveHudless.value() != usingHudless)
            {
                LOG_INFO("Hudless state changed {} -> {}, skipping rendering for 10 frames", _haveHudless.value(),
                         usingHudless);

                _haveHudless = usingHudless;
                state.fgChanged = true;
                UpdateTarget();
                Deactivate();

                return false;
            }
        }
    }

    if (!_noHudless[fIndex])
    {
        auto res = &_frameResources[fIndex][FG_ResourceType::HudlessColor];
        if (res->validity != FG_ResourceValidity::ValidNow)
        {
            res->validity = FG_ResourceValidity::UntilPresentFromDispatch;
            res->frameIndex = fIndex;
            if (!SetResource(res) && guardStarfield)
            {
                _resetAfterMissingInputs = true;
                UpdateTarget();
                Deactivate();
                LOG_WARN("GTXLab XeFG rejected hudless retag: frame={}", willDispatchFrame);
                return false;
            }
        }
    }

    if (!_noDistortionField[fIndex])
    {
        auto res = &_frameResources[fIndex][FG_ResourceType::Distortion];
        if (res->validity != FG_ResourceValidity::ValidNow)
        {
            res->validity = FG_ResourceValidity::UntilPresentFromDispatch;
            res->frameIndex = fIndex;
            SetResource(res);
        }
    }

    // Debug options are context state, not frame constants. Only send changes;
    // retry failures and reapply after context creation or FG activation.
    if (auto enableDebug = XeFGProxy::EnableDebugFeature(); enableDebug != nullptr)
    {
        const bool debugTag = cfg.FGXeFGDebugView.value_or_default();
        const bool debugOnly = state.fgOnlyGenerated;
        if (!_appliedDebugTag.has_value() || _appliedDebugTag.value() != debugTag)
        {
            if (enableDebug(_swapChainContext, XEFG_SWAPCHAIN_DEBUG_FEATURE_TAG_INTERPOLATED_FRAMES,
                            debugTag, nullptr) == XEFG_SWAPCHAIN_RESULT_SUCCESS)
                _appliedDebugTag = debugTag;
        }
        if (!_appliedDebugOnlyInterpolation.has_value() || _appliedDebugOnlyInterpolation.value() != debugOnly)
        {
            if (enableDebug(_swapChainContext, XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION,
                            debugOnly, nullptr) == XEFG_SWAPCHAIN_RESULT_SUCCESS)
                _appliedDebugOnlyInterpolation = debugOnly;
        }
    }

    xefg_swapchain_frame_constant_data_t constData = {};

    GTXLabCamera::Direction cameraDirection {};
    bool haveBasis = false;
    if (guardStarfield)
    {
        const auto direction = [](const float* a) { return GTXLabCamera::Direction { a[0], a[1], a[2] }; };
        cameraDirection = direction(_cameraForward[fIndex]);
        haveBasis = GTXLabCamera::Basis(direction(_cameraRight[fIndex]), direction(_cameraUp[fIndex]), cameraDirection);
        if (haveBasis && !_reportedCameraBasis)
        {
            LOG_INFO("GTXLab XeFG validated camera basis, turn guard available");
            _reportedCameraBasis = true;
        }
    }

    if (haveBasis || _cameraPosition[fIndex][0] != 0.0f || _cameraPosition[fIndex][1] != 0.0f || _cameraPosition[fIndex][2] != 0.0f)
    {
        XMVECTOR right = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(_cameraRight[fIndex]));
        XMVECTOR up = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(_cameraUp[fIndex]));
        XMVECTOR forward = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(_cameraForward[fIndex]));
        XMVECTOR pos = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(_cameraPosition[fIndex]));

        float x = -XMVectorGetX(XMVector3Dot(pos, right));
        float y = -XMVectorGetX(XMVector3Dot(pos, up));
        float z = -XMVectorGetX(XMVector3Dot(pos, forward));

        XMMATRIX view = { XMVectorSet(XMVectorGetX(right), XMVectorGetX(up), XMVectorGetX(forward), 0.0f),
                          XMVectorSet(XMVectorGetY(right), XMVectorGetY(up), XMVectorGetY(forward), 0.0f),
                          XMVectorSet(XMVectorGetZ(right), XMVectorGetZ(up), XMVectorGetZ(forward), 0.0f),
                          XMVectorSet(x, y, z, 1.0f) };

        memcpy(constData.viewMatrix, view.r, sizeof(view));
    }

    auto cameraNear = _cameraNear[fIndex];
    auto cameraFar = _cameraFar[fIndex];
    if (cfg.FGXeFGDepthInverted.value_or_default())
        std::swap(cameraNear, cameraFar);

    const auto& sky = _gtxSky[fIndex];
    const bool useSky = guardStarfield && cfg.GTXLabXeFGFrameSlotGuard.value_or_default() && sky.valid;
    const bool infinite = useSky ? sky.infinite : _infiniteDepth;
    if (infinite && cameraFar > cameraNear)
        cameraFar = std::numeric_limits<float>::infinity();
    else if (infinite && cameraNear > cameraFar)
        cameraNear = std::numeric_limits<float>::infinity();

    // Cyberpunk seems to be sending LH so do the same
    // it also sends some extra data in usually empty spots but no idea what that is
    if (useSky && sky.exact)
    {
        memcpy(constData.projectionMatrix, sky.projection, sizeof(sky.projection));
        if (!_reportedSkyProjection)
        {
            LOG_INFO("GTXLab sky: validated original perspective coefficients");
            _reportedSkyProjection = true;
        }
    }
    else if (cameraNear > 0.f && cameraFar > 0.f &&
        !XMScalarNearEqual(_cameraVFov[fIndex], 0.0f, 0.00001f) &&
        !XMScalarNearEqual(_cameraAspectRatio[fIndex], 0.0f, 0.00001f))
    {
        if (XMScalarNearEqual(cameraNear, cameraFar, 0.00001f))
            cameraFar++;

        // GTXLab Y. The projection depends on the lens and adjusted depth planes only.
        // Reuse the exact submitted bytes while turning. View, cuts, jitter and motion
        // vectors remain live. Include rounding, DAZ and FTZ bits, excluding status flags.
        const float fov = _cameraVFov[fIndex];
        const float aspect = _cameraAspectRatio[fIndex];
        uint32_t mathMode = 0;
#if defined(_M_X64) || defined(__SSE__)
        mathMode = _mm_getcsr() & 0xffc0u;
#endif
        const uint32_t key[] = { GTXLabCamera::Bits(fov), GTXLabCamera::Bits(aspect),
                                 GTXLabCamera::Bits(cameraNear), GTXLabCamera::Bits(cameraFar), mathMode };
        static_assert(sizeof(key) == sizeof(_projectionKey));
        static_assert(sizeof(constData.projectionMatrix) == sizeof(_projectionData));
        if (guardStarfield && _projectionValid && std::memcmp(key, _projectionKey, sizeof(key)) == 0)
        {
            memcpy(constData.projectionMatrix, _projectionData, sizeof(_projectionData));
            ++_projectionReused;
        }
        else
        {
            GTXLabCamera::Projection limit {};
            const bool useLimit = guardStarfield && GTXLabCamera::Infinite(cameraNear, cameraFar, limit);
            auto projectionMatrix = XMMatrixPerspectiveFovLH(fov, aspect, useLimit ? 1.f : cameraNear,
                                                             useLimit ? 2.f : cameraFar);
            if (useLimit)
            {
                projectionMatrix.r[2] = XMVectorSet(0.f, 0.f, limit.scale, 1.f);
                projectionMatrix.r[3] = XMVectorSet(0.f, 0.f, limit.offset, 0.f);
                if (!_reportedInfiniteProjection)
                {
                    LOG_INFO("GTXLab XeFG finite projection for infinite depth, reversed={}", limit.scale == 0.f);
                    _reportedInfiniteProjection = true;
                }
            }
            memcpy(constData.projectionMatrix, projectionMatrix.r, sizeof(projectionMatrix));
            if (guardStarfield)
            {
                memcpy(_projectionKey, key, sizeof(key));
                memcpy(_projectionData, constData.projectionMatrix, sizeof(_projectionData));
                _projectionValid = true;
                ++_projectionBuilt;
            }
        }
    }
    else
    {
        LOG_WARN("Can't calculate projectionMatrix");
    }

    constData.jitterOffsetX = _jitterX[fIndex];
    constData.jitterOffsetY = _jitterY[fIndex];
    constData.motionVectorScaleX = _mvScaleX[fIndex];
    constData.motionVectorScaleY = _mvScaleY[fIndex];
    if (useSky)
    {
        // Width and height from the successful velocity tag of this frame.
        GTXLabSky::Scale(sky.rawX, sky.rawY, _skyVelocityWidth[fIndex], _skyVelocityHeight[fIndex],
                         constData.motionVectorScaleX, constData.motionVectorScaleY);
    }

    const bool skipReset = cfg.FGSkipReset.value_or_default();
    if (!skipReset)
        constData.resetHistory = _reset[fIndex];
    else
        constData.resetHistory = false;

    const auto timingSource = cfg.FTInput.value_or_default();
    switch (timingSource)
    {
    case FrameTimeSource::Input:
        constData.frameRenderTime = (float) _ftDelta[fIndex];
        break;

    case FrameTimeSource::Opti:
        constData.frameRenderTime = static_cast<float>(state.lastFGFrameTime);
        break;

    case FrameTimeSource::Zero:
        constData.frameRenderTime = 0.0f;
        break;
    }

    // Never smooth or clamp a legitimate frame duration. Preserve explicit Zero mode.
    // On invalid selected timing, prefer the other available positive finite source.
    bool timingFallback = false;
    if (timingSource != FrameTimeSource::Zero &&
        (!std::isfinite(constData.frameRenderTime) || constData.frameRenderTime <= 0.0f))
    {
        const float alternative = timingSource == FrameTimeSource::Input ?
            static_cast<float>(state.lastFGFrameTime) : static_cast<float>(_ftDelta[fIndex]);
        if (std::isfinite(alternative) && alternative > 0.0f)
        {
            constData.frameRenderTime = alternative;
            timingFallback = true;
        }
    }
    // GTXLab: a skipped dispatch already advanced the frame ID. Do not
    // interpolate across that missing input frame. Never reuse stale vectors.
    if (_resetAfterMissingInputs && !skipReset)
    {
        constData.resetHistory = true;
        LOG_INFO("GTXLab: XeFG history reset after missing depth or motion vectors");
    }

    // GTXLab V0.4C: do not interpolate across a major timing discontinuity.
    // Keep the measured time intact, respect the user's explicit reset override,
    // and leave normal frame generation and interpolation count unchanged.
    constexpr float longFrameGapMs = 250.0f;
    const float rawTimingMs = constData.frameRenderTime;
    const bool sequential = _lastSubmittedInput != 0 && willDispatchFrame == _lastSubmittedInput + 1;
    bool rememberGap = false;
    if (previousGap && guardStarfield && sequential && timingSource == FrameTimeSource::Input &&
        !timingFallback && !constData.resetHistory && !_resetAfterMissingInputs && !_reset[fIndex] &&
        !skipReset && !state.GtxUpscalerTransitionPending() &&
        !(haveBasis && cameraDirection.Cut(_submittedForward)) &&
        GTXLabRestart::Echo(previousGap, rawTimingMs, _presentIntervalMs, state.lastFGFrameTime))
    {
        constData.frameRenderTime = static_cast<float>(_presentIntervalMs);
        timingFallback = true;
        LOG_INFO("GTXLab XeFG delayed gap matched: raw_ms={:.2f} present_ms={:.2f}",
                 rawTimingMs, _presentIntervalMs);
    }
    // A repeated large cached value is not another loading gap when a fresh
    // present interval on this swapchain is normal. Keep the first large value,
    // all genuine long present intervals, explicit reset flags and Zero mode.
    if (temporalGuard && timingSource != FrameTimeSource::Zero && constData.frameRenderTime >= longFrameGapMs &&
        std::isfinite(rawTimingMs) && rawTimingMs >= longFrameGapMs &&
        rawTimingMs == _previousRawTimingMs &&
        std::isfinite(_presentIntervalMs) && _presentIntervalMs >= 1.0 &&
        _presentIntervalMs < longFrameGapMs)
    {
        constData.frameRenderTime = static_cast<float>(_presentIntervalMs);
        timingFallback = true;
        ++_staleTimingCorrections;
        if (_staleTimingCorrections == 1)
            LOG_INFO("GTXLab XeFG stale timing corrected: repeated={:.2f} fresh_present={:.2f}",
                     rawTimingMs, _presentIntervalMs);
    }
    if (timingSource != FrameTimeSource::Zero && !skipReset &&
        !constData.resetHistory && std::isfinite(constData.frameRenderTime) &&
        constData.frameRenderTime >= longFrameGapMs)
    {
        constData.resetHistory = true;
        LOG_INFO("GTXLab: XeFG history reset after long frame gap ({:.2f} ms)", constData.frameRenderTime);
    }

    // GetDispatchIndex advances even when a later tag fails. Track the
    // last successful submission separately. Require eight clean advances before
    // treating a jump as a cut so a steady non-unit stride cannot reset FG
    // on every frame. Guard long real gaps even with a short cached delta.
    constexpr unsigned armAfter = 8;
    const bool skipped = _sequentialInputs >= armAfter && willDispatchFrame > _lastSubmittedInput && !sequential;
    const bool presentGap = timingSource != FrameTimeSource::Zero && std::isfinite(_presentIntervalMs) &&
                            _presentIntervalMs >= longFrameGapMs;
    if (temporalGuard && !constData.resetHistory && _lastSubmittedInput != 0 && (skipped || presentGap) &&
        !skipReset && inputState.gameName == "Starfield")
    {
        constData.resetHistory = true;
        rememberGap = sequential && presentGap && timingSource == FrameTimeSource::Input && !timingFallback;
        LOG_INFO("GTXLab XeFG continuity reset: previous={} current={} present_ms={:.2f}",
                 _lastSubmittedInput, willDispatchFrame, _presentIntervalMs);
    }

    // Only after eight consecutive clean submissions. Suppress stale interpolation
    // on a camera cut larger than 60 degrees within one application frame.
    if (haveBasis && sequential && _sequentialInputs >= armAfter && !constData.resetHistory &&
        !skipReset && cameraDirection.Cut(_submittedForward))
    {
        constData.resetHistory = true;
        LOG_INFO("GTXLab XeFG camera cut reset: frame={}", willDispatchFrame);
    }

    if (_staleTimingCorrections > 0 && rawTimingMs < longFrameGapMs)
    {
        LOG_INFO("GTXLab XeFG stale timing episode ended: corrected={}", _staleTimingCorrections);
        _staleTimingCorrections = 0;
    }

    if (constData.resetHistory || _generationOff || state.GtxUpscalerTransitionPending() ||
        (_recoveryBaselineSamples && _recoveryInterpolationCount != _framesToInterpolate))
        _recoveryInterrupted = true;
    ReportFrameTiming(_ftDelta[fIndex], state.lastFGFrameTime, constData.frameRenderTime,
                      static_cast<int>(timingSource), timingFallback);

    LOG_DEBUG("Reset: {}, Opti FT: {}, Source FT: {}, Set FT: {}, Opti Id: {}, Reflex Id: {}", _reset[fIndex],
              constData.frameRenderTime, _ftDelta[fIndex], constData.frameRenderTime, _frameCount,
              State::Instance().reflexFrameId);

    auto frameId = static_cast<uint32_t>(willDispatchFrame);

    auto result = XeFGProxy::TagFrameConstants()(_swapChainContext, frameId, &constData);
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        LOG_ERROR("TagFrameConstants error: {} ({})", magic_enum::enum_name(result), (UINT) result);

        state.fgChanged = true;
        UpdateTarget();
        Deactivate();

        return false;
    }

    result = XeFGProxy::SetPresentId()(_swapChainContext, frameId);
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        LOG_ERROR("SetPresentId error: {} ({})", magic_enum::enum_name(result), (UINT) result);

        state.fgChanged = true;
        UpdateTarget();
        Deactivate();

        return false;
    }

    // When using Hudfix, we always copy hudless as swapchain size
    if (state.activeFgInput != FGInput::Upscaler)
    {
        uint32_t left = 0;
        uint32_t top = 0;

        if (_interpolationWidth[fIndex] == 0 && _interpolationHeight[fIndex] == 0)
        {
            LOG_WARN("Interpolation size is 0, using swapchain size");
            _interpolationWidth[fIndex] = state.currentSwapchainDesc.BufferDesc.Width;
            _interpolationHeight[fIndex] = state.currentSwapchainDesc.BufferDesc.Height;
        }
        else
        {
            auto calculatedLeft =
                ((int) state.currentSwapchainDesc.BufferDesc.Width - (int) _interpolationWidth[fIndex]) / 2;
            if (calculatedLeft > 0)
                left = cfg.FGRectLeft.value_or(_interpolationLeft[fIndex].value_or(calculatedLeft));

            auto calculatedTop =
                ((int) state.currentSwapchainDesc.BufferDesc.Height - (int) _interpolationHeight[fIndex]) / 2;
            if (calculatedTop > 0)
                top = cfg.FGRectTop.value_or(_interpolationTop[fIndex].value_or(calculatedTop));
        }

        LOG_DEBUG("SwapChain Res: {}x{}, Interpolation Res: {}x{}", state.currentSwapchainDesc.BufferDesc.Width,
                  state.currentSwapchainDesc.BufferDesc.Height, _interpolationWidth[fIndex],
                  _interpolationHeight[fIndex]);

        xefg_swapchain_d3d12_resource_data_t backbuffer = {};
        backbuffer.type = XEFG_SWAPCHAIN_RES_BACKBUFFER;
        backbuffer.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        backbuffer.resourceBase = { (UINT) cfg.FGRectLeft.value_or(left),
                                    (UINT) cfg.FGRectTop.value_or(top) };
        backbuffer.resourceSize = { static_cast<uint32_t>(
                                        cfg.FGRectWidth.value_or(_interpolationWidth[fIndex])),
                                    (UINT) cfg.FGRectHeight.value_or(_interpolationHeight[fIndex]) };

        result = XeFGProxy::D3D12TagFrameResource()(_swapChainContext, (ID3D12CommandList*) 1, frameId, &backbuffer);

        if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            LOG_ERROR("D3D12TagFrameResource Backbuffer error: {} ({})", magic_enum::enum_name(result), (UINT) result);

            state.fgChanged = true;
            UpdateTarget();
            Deactivate();
            return false;
        }
    }

    if (result == XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        _resetAfterMissingInputs = false;
        _submittedGapMs = rememberGap ? _presentIntervalMs : 0.0;
        _previousRawTimingMs = rawTimingMs;
        _sequentialInputs = sequential && !constData.resetHistory ? std::min(armAfter, _sequentialInputs + 1u) : 0u;
        _submittedForward = haveBasis ? cameraDirection : GTXLabCamera::Direction {};
        if (_gtxStageCount != static_cast<unsigned>(_framesToInterpolate))
        {
            if (_gtxStageCount)
                _stageGate.Stop(8);
            _gtxStageCount = static_cast<unsigned>(_framesToInterpolate);
        }
        _stageCandidate = guardStarfield && sequential && !constData.resetHistory && !_reset[fIndex] &&
                          !timingFallback && !_generationOff && GTXLabFramePolicy::FixedStage(_gtxStageCount) &&
                          !cfg.FGXeFGDynamicMFG.value_or_default() && !state.GtxUpscalerTransitionPending() &&
                          !_recoveryRequested && !_restartRequest.issued && !state.scChanged && !state.fgChanged &&
                          _recoveryOverBytes == 0 && willDispatchFrame == _frameCount;
        // Preserve recording behavior for 4X. Higher fixed modes use sparse
        // progress markers only when the process-local latency trial is requested.
        static const bool highTrial = [] {
            wchar_t option[2] {};
            return GetEnvironmentVariableW(L"GTXLAB_XELL_HIGH_MFG_TEST", option, 2) == 1 && option[0] == L'1';
        }();
        SampleDirect(_stageCandidate && (_gtxStageCount == 3 ||
                     (highTrial && _gtxStageCount >= 4 && _gtxStageCount <= 5)), willDispatchFrame);
        _lastSubmittedInput = willDispatchFrame;
    }

    LOG_DEBUG("Result: Ok");

    return true;
}

void* XeFG_Dx12::FrameGenerationContext() { return _fgContext; }

void* XeFG_Dx12::SwapchainContext() { return _swapChainContext; }

XeFG_Dx12::~XeFG_Dx12() { Shutdown(); }

bool XeFG_Dx12::SetInterpolatedFrameCount(UINT interpolatedFrameCount) { return true; }

void XeFG_Dx12::SetGenerationOff(bool off)
{
    if (_swapChainContext == nullptr || XeFGProxy::SetEnabled() == nullptr)
        return;

#ifndef DONT_USE_XMX
    ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
#endif // !DONT_USE_XMX

    // Only frame generation: OptiScaler's FG stays active and keeps dispatching, XeFG keeps its count
    const auto result = XeFGProxy::SetEnabled()(_swapChainContext, !off);

    if (result == XEFG_SWAPCHAIN_RESULT_SUCCESS)
    {
        _generationOff = off;
        _appliedDebugTag.reset();
        _appliedDebugOnlyInterpolation.reset();
    }

    LOG_INFO("Dynamic MFG 1X: frame generation {}, result: {} ({})", off ? "off" : "on", magic_enum::enum_name(result),
             (UINT) result);
}

void XeFG_Dx12::EvaluateState(ID3D12Device* device, FG_Constants& fgConstants)
{
    LOG_FUNC();

    OwnedLockGuard lock(Mutex, 555);

    auto& state = State::Instance();

    // If needed hooks are missing or XeFG proxy is not inited or FG swapchain is not created
    if (!XeFGProxy::InitXeFG() || state.currentFGSwapchain == nullptr)
        return;

    if (state.isShuttingDown)
    {
        DestroyFGContext();
        return;
    }

    _infiniteDepth = static_cast<bool>(fgConstants.flags & FG_Flags::InfiniteDepth);

    // If FG Enabled from menu
    if (Config::Instance()->IsFGEnabled())
    {
        // If FG context is nullptr
        if (_fgContext == nullptr)
        {
            // Create it again
            CreateContext(device, fgConstants);

            // Pause for 10 frames
            UpdateTarget();
        }
        // If there is a change deactivate it
        else if (state.fgChanged)
        {
            LOG_DEBUG("FGChanged");
            Deactivate();

            // Pause for 10 frames
            UpdateTarget();

            // Destroy if Swapchain has a change destroy FG Context too
            if (state.scChanged)
                DestroyFGContext();
        }

        if (_fgContext != nullptr && State::Instance().activeFgInput == FGInput::Upscaler && !IsPaused() && !IsActive())
            Activate();
    }
    else
    {
        LOG_DEBUG("!FGEnabled");
        Disable();
        ReleaseResourceCopies();
        _depthInvert.reset();

        state.clearCapturedHudlesses = true;
        Hudfix_Dx12::ResetCounters();
        Hudfix_Dx11::ResetCounters();
    }

    if (state.fgChanged)
    {
        LOG_DEBUG("FGchanged");

        state.fgChanged = false;

        Hudfix_Dx12::ResetCounters();
        Hudfix_Dx11::ResetCounters();

        // Pause for 10 frames
        UpdateTarget();

        // Release FG mutex
        if (Mutex.getOwner() == 2)
            Mutex.unlockThis(2);
    }

    state.scChanged = false;
}

void XeFG_Dx12::ReleaseObjects()
{
    GTXLabWaitOverlap::Forget(_direct.fence);
    DeferredRelease::Release(_direct.fence);
    _direct = {};
    _stageCandidate = false;
    _deferCounter.store(false, std::memory_order_relaxed);
    _stageGate.Stop(8);
    _restartRequest = {};
    _memoryBudgetAdapter.Reset();
    _memoryBudgetAdapterLuid = {};
    _lastMemorySampleMs = 0;
    _recoveryMemoryMs = 0;
    _recoveryOverBytes = 0;
    _recoveryStartedMs = _recoveryReadyMs = _recoveryAttemptMs = 0;
    _recoveryBaselineMs = _recoveryBeforeMs = 0.0;
    _recoverySlowWindows = 0;
    _recoveryLowPressureWindows = 0;
    _recoveryRequested = _recoveryAttempted = _recoveryReported = _recoveryResumeReported = false;
    _recoveryLastPresentMs = 0;
    _recoveryBaselineOverBytes = 0;
    _recoveryBaselineSamples = _recoveryHealthyWindows = 0;
    _recoveryHoldMs = 0;
    _recoveryEpoch = State::Instance().gtxUpscalerReleaseEpoch.load();

    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        // GPU can still be executing them
        DeferredRelease::Release(_uiCommandAllocator[i]);
        DeferredRelease::Release(_uiCommandList[i]);
        DeferredRelease::Release(_scCommandAllocator[i]);
        DeferredRelease::Release(_scCommandList[i]);

        // Reset command list state
        _scCommandListResetted[i] = false;
        _scAllocatorFenceValues[i] = 0;

        _uiCommandListResetted[i] = false;
        _uiAllocatorFenceValues[i] = 0;
    }

    ReleaseFences();

    _renderUI.reset();
    _hudlessCompare.reset();
    _mvFlip.reset();
    _depthFlip.reset();
    _depthInvert.reset();

    ReleaseResourceCopies();
}

void XeFG_Dx12::CreateObjects(ID3D12Device* InDevice)
{
    _device = InDevice;

    if (_uiCommandAllocator[0] != nullptr)
        return;

    LOG_INFO("GTXLab: allocating optional XeFG helper command objects");
    LOG_DEBUG("");

    do
    {
        HRESULT result;
        ID3D12CommandQueue* cmdQueue = nullptr;

        // FG
        for (size_t i = 0; i < BUFFER_COUNT; i++)
        {
            // Reset command list state
            _scCommandListResetted[i] = false;
            _scAllocatorFenceValues[i] = 0;

            _uiCommandListResetted[i] = false;
            _uiAllocatorFenceValues[i] = 0;

            result =
                InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_uiCommandAllocator[i]));
            if (result != S_OK)
            {
                LOG_ERROR("CreateCommandAllocators _uiCommandAllocator[{}]: {:X}", i, (unsigned long) result);
                break;
            }

            _uiCommandAllocator[i]->SetName(std::format(L"_uiCommandAllocator[{}]", i).c_str());
            ReplaceWithRealObject(__FUNCTION__, _uiCommandAllocator[i]);

            result = InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _uiCommandAllocator[i], NULL,
                                                 IID_PPV_ARGS(&_uiCommandList[i]));
            if (result != S_OK)
            {
                LOG_ERROR("CreateCommandList _hudlessCommandList[{}]: {:X}", i, (unsigned long) result);
                break;
            }
            _uiCommandList[i]->SetName(std::format(L"_uiCommandList[{}]", i).c_str());
            ReplaceWithRealObject(__FUNCTION__, _uiCommandList[i]);

            result = _uiCommandList[i]->Close();
            if (result != S_OK)
            {
                LOG_ERROR("_uiCommandList[{}]->Close: {:X}", i, (unsigned long) result);
                break;
            }

            if (_uiFence == nullptr)
            {
                result = InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_uiFence));
                if (FAILED(result))
                {
                    LOG_ERROR("Create UI fence failed: {:X}", (UINT) result);
                    break;
                }
            }

            if (_uiFenceEvent == nullptr)
            {
                _uiFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
                if (_uiFenceEvent == nullptr)
                {
                    LOG_ERROR("CreateEvent for UI fence failed");
                    break;
                }
            }

            result =
                InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_scCommandAllocator[i]));
            if (result != S_OK)
            {
                LOG_ERROR("CreateCommandAllocators _scCommandAllocator[{}]: {:X}", i, (unsigned long) result);
                break;
            }

            _scCommandAllocator[i]->SetName(std::format(L"_scCommandAllocator[{}]", i).c_str());
            ReplaceWithRealObject(__FUNCTION__, _scCommandAllocator[i]);

            result = InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _scCommandAllocator[i], NULL,
                                                 IID_PPV_ARGS(&_scCommandList[i]));
            if (result != S_OK)
            {
                LOG_ERROR("CreateCommandList _hudlessCommandList[{}]: {:X}", i, (unsigned long) result);
                break;
            }
            _scCommandList[i]->SetName(std::format(L"_scCommandList[{}]", i).c_str());
            ReplaceWithRealObject(__FUNCTION__, _scCommandList[i]);

            result = _scCommandList[i]->Close();
            if (result != S_OK)
            {
                LOG_ERROR("_scCommandList[{}]->Close: {:X}", i, (unsigned long) result);
                break;
            }

            if (_scFence == nullptr)
            {
                result = InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_scFence));
                if (FAILED(result))
                {
                    LOG_ERROR("Create SC fence failed: {:X}", (UINT) result);
                    break;
                }
            }

            if (_scFenceEvent == nullptr)
            {
                _scFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
                if (_scFenceEvent == nullptr)
                {
                    LOG_ERROR("CreateEvent for SC fence failed");
                    break;
                }
            }
        }

    } while (false);
}

void XeFG_Dx12::ClearFrameStorage(int index)
{
    static_assert(std::is_trivially_copyable_v<Dx12Resource>);
    // Eligibility was recorded under the presentation lock. Only an exact
    // slot and input ID can consume the already-prepared empty storage.
    _stage[index].Begin(_frameResources[index], _frameCount, true);
}

// Called under the original presentation mutex only after actual SDK submission.
// The next slot is not read, cleared, tagged, reset or waited on here.
void XeFG_Dx12::AfterXeFGPresent(bool complete, double presentMs)
{
    _deferCounter.store(false, std::memory_order_relaxed);
    if (!_stageCandidate && !_stageGate.active && !GTXLabFramePolicy::FixedStage(_framesToInterpolate))
        return;
    ++_stageAttempts;
    const auto id = _lastSubmittedInput;
    const bool good = complete && _stageCandidate && id == _frameCount && IsGenerating() &&
                      GTXLabFramePolicy::FixedStage(_gtxStageCount) && !_generationOff &&
                      _gtxStageCount == static_cast<unsigned>(_framesToInterpolate);
    _stageCandidate = false;
    if (!_stageGate.Accept(id, good, _presentIntervalMs, presentMs))
        return;

    const auto next = id + 1;
    const auto index = next % BUFFER_COUNT;
    const auto begin = std::chrono::steady_clock::now();
    std::unique_lock<std::shared_mutex> guard(_resourceMutex[index], std::try_to_lock);
    if (!guard.owns_lock())
    {
        _stageGate.Stop(16);
        return;
    }

    auto& slot = _stage[index];
    try
    {
        _stageHits += _slotHits[index];
        _slotHits[index] = 0;
        const auto recycled = slot.Prepare(next);
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - begin).count();
        const auto us = static_cast<unsigned>(std::clamp<int64_t>(elapsed, 0, UINT32_MAX));
        _stagePeakUs = std::max(_stagePeakUs, us);
        if (us > 250)
        {
            slot.target = 0;
            _stageGate.Stop(120);
            return;
        }
        _stageRecycled += recycled;
        ++_stagePrepared;
        // Keep the older counter deferral and direct-queue sampling specific to 4X.
        _deferCounter.store(_gtxStageCount == 3, std::memory_order_relaxed);
    }
    catch (const std::bad_alloc&)
    {
        slot.target = 0;
        _stageGate.Stop(600);
    }
}

bool XeFG_Dx12::Present()
{
    _stageCandidate = false;
    const auto presentNowMs = Util::MillisecondsNow();
    _presentIntervalMs = _previousPresentTimeMs > 0.0 ? presentNowMs - _previousPresentTimeMs : 0.0;
    _previousPresentTimeMs = presentNowMs;

    ObserveRecoveryTransition();
    // Consume the release notification on the present path, rather than calling SDK
    // SetEnabled from the game's resource-destruction hook.
    if (Config::Instance()->GTXLabXeFGUpscalerTransitionGuard.value_or_default() &&
        State::Instance().activeFgInput == FGInput::DLSSG && State::Instance().GtxUpscalerTransitionPending())
    {
        if (IsActive())
        {
            _resetAfterMissingInputs = true;
            Disable();
            ResetCounters();
            LOG_INFO("GTXLab: XeFG suspended during primary upscaler transition, frame={}", _frameCount);
        }
        return false;
    }

    auto fIndex = GetIndexWillBeDispatched();
    LOG_DEBUG("fIndex: {}", fIndex);

    if (Config::Instance()->FGDrawUIOverFG.value_or_default())
    {
        auto ui = GetResource(FG_ResourceType::UIColor, fIndex);
        if (ui && (ui->validity == FG_ResourceValidity::UntilPresent ||
                   ui->validity == FG_ResourceValidity::UntilPresentFromDispatch))
        {
            LOG_DEBUG("UI[{}] resource: {:X}, copy: {}", fIndex, (size_t) ui->resource, (size_t) ui->copy);
            if (_renderUI.get() == nullptr)
            {
                _renderUI = std::make_unique<RUI_Dx12>("RenderUI", _device,
                                                       Config::Instance()->FGUIPremultipliedAlpha.value_or_default());
            }
            else
            {
                if (Config::Instance()->FGUIPremultipliedAlpha.value_or_default() != _renderUI->IsPreMultipliedAlpha())
                {
                    LOG_INFO("UI premultiplied alpha changed, recreating RenderUI");
                    _renderUI = std::make_unique<RUI_Dx12>(
                        "RenderUI", _device, Config::Instance()->FGUIPremultipliedAlpha.value_or_default());
                }
                else if (_renderUI->IsInit())
                {
                    auto commandList = GetSCCommandList(fIndex);
                    _renderUI->Dispatch((IDXGISwapChain3*) _swapChain, commandList, ui->GetResource(), ui->state);
                }
            }
        }
        else if (!ui)
        {
            LOG_WARN("UI resource is nullptr");
        }
    }

    if (IsActive() && !IsPaused())
    {
        if (State::Instance().fgHudlessCompare)
        {
            auto hudless = GetResource(FG_ResourceType::HudlessColor, fIndex);
            if (hudless && (hudless->validity == FG_ResourceValidity::UntilPresent ||
                            hudless->validity == FG_ResourceValidity::UntilPresentFromDispatch))
            {
                LOG_DEBUG("Hudless[{}] resource: {:X}, copy: {}", fIndex, (size_t) hudless->resource,
                          (size_t) hudless->copy);
                if (_hudlessCompare.get() == nullptr)
                {
                    _hudlessCompare = std::make_unique<HC_Dx12>("HudlessCompare", _device);
                }
                else
                {
                    if (_hudlessCompare->IsInit())
                    {
                        auto commandList = GetSCCommandList(fIndex);
                        _hudlessCompare->Dispatch((IDXGISwapChain3*) _swapChain, commandList, hudless->GetResource(),
                                                  hudless->state);
                    }
                }
            }
            else if (!hudless)
            {
                LOG_WARN("Hudless resource is nullptr");
            }
        }
    }

    bool result = false;

    // if (IsActive() && !IsPaused())
    {
        if (_uiCommandListResetted[fIndex])
        {
            LOG_DEBUG("Executing _uiCommandList[{}]: {:X}", fIndex, (size_t) _uiCommandList[fIndex]);
            auto closeResult = _uiCommandList[fIndex]->Close();

            if (closeResult == S_OK)
                _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_uiCommandList[fIndex]);
            else
                LOG_ERROR("_uiCommandList[{}]->Close() error: {:X}", fIndex, (UINT) closeResult);

            _gameCommandQueue->Signal(_uiFence, _uiAllocatorFenceValues[fIndex]);

            _uiCommandListResetted[fIndex] = false;
        }

        SubmitSCCommandList(fIndex);
    }

    if ((_fgFramePresentId - _lastFGFramePresentId) > 3 && IsActive() && !_waitingNewFrameData)
    {
        LOG_DEBUG("Pausing FG");
        Deactivate();
        _waitingNewFrameData = true;
        return false;
    }

    _fgFramePresentId++;

    if (TryPerformanceRecovery())
        return false;

    const auto dispatched = Dispatch();
    if (!dispatched && _restartRequest.issued)
    {
        _restartRequest = {};
        _recoveryRequested = false;
    }
    // XeFG tags are valid until the next present. If we did not submit a new frame ID,
    // the SDK must not try to interpolate a second present using the consumed tags.
    // Use the existing waiting-for-new-frame recovery only on the Streamline input path.
    // Other Dispatch failure paths already deactivate or pause the SDK.
    if (!dispatched && Config::Instance()->GTXLabXeFGFreshPresentGuard.value_or_default() &&
        State::Instance().activeFgInput == FGInput::DLSSG &&
        IsGenerating() && !_generationOff &&
        (Config::Instance()->GTXLabXeFGTemporalGuard.value_or_default() ||
         (_lastDispatchedFrame != 0 && _frameCount == _lastDispatchedFrame)))
    {
        _resetAfterMissingInputs = true;
        Deactivate();
        if (!_isActive)
        {
            _waitingNewFrameData = true;
            LOG_INFO("GTXLab: paused XeFG before present without fresh Streamline frame tags, frame={}", _frameCount);
        }
    }
    return dispatched;
}

bool XeFG_Dx12::SetResource(Dx12Resource* inputResource)
{
    if (inputResource == nullptr || inputResource->resource == nullptr ||
        (inputResource->type != FG_ResourceType::UIColor && (!IsActive() || IsPaused())))
    {
        return false;
    }

    // For late sent SL resources
    // we use provided frame index
    auto fIndex = inputResource->frameIndex;
    if (fIndex < 0)
        fIndex = GetIndex();

    auto& type = inputResource->type;

    std::unique_lock<std::shared_mutex> lock(_resourceMutex[fIndex]);

    // This is mostly useful for cases where the user has manually set validity as ValidNow
    if (!inputResource->cmdList && inputResource->validity != FG_ResourceValidity::UntilPresent &&
        inputResource->validity != FG_ResourceValidity::UntilPresentFromDispatch)
    {
        LOG_WARN("XeFG needs cmdList for ValidNow resources, YOLOing");
        inputResource->validity = FG_ResourceValidity::UntilPresent;
    }

    if (type == FG_ResourceType::HudlessColor)
    {
        if (Config::Instance()->FGDisableHudless.value_or_default())
            return false;

        // Making a copy if it's just valid now to be able to use it later
        if (State::Instance().fgHudlessCompare && inputResource->validity == FG_ResourceValidity::ValidNow)
            inputResource->validity = FG_ResourceValidity::ValidButMakeCopy;

        if (!_noHudless[fIndex] && (_frameResources[fIndex][type].validity == FG_ResourceValidity::ValidNow))
        {
            return false;
        }

        if (!_noHudless[fIndex] && Config::Instance()->FGOnlyAcceptFirstHudless.value_or_default() &&
            inputResource->validity != FG_ResourceValidity::UntilPresentFromDispatch)
        {
            return false;
        }
    }

    if (type == FG_ResourceType::UIColor)
    {
        if (Config::Instance()->FGDisableUI.value_or_default())
            return false;

        // Making a copy if it's just valid now
        if (Config::Instance()->FGDrawUIOverFG.value_or_default() &&
            inputResource->validity == FG_ResourceValidity::ValidNow)
        {
            inputResource->validity = FG_ResourceValidity::ValidButMakeCopy;
        }

        if (!_noUi[fIndex] && (_frameResources[fIndex][type].validity == FG_ResourceValidity::ValidNow))
        {
            return false;
        }
    }

    if (type == FG_ResourceType::Distortion)
    {
        if (!_noDistortionField[fIndex] && (_frameResources[fIndex][type].validity == FG_ResourceValidity::ValidNow))
        {
            return false;
        }
    }

    if (inputResource->cmdList == nullptr && inputResource->validity == FG_ResourceValidity::ValidNow)
    {
        LOG_ERROR("{}, validity == ValidNow but cmdList is nullptr!", magic_enum::enum_name(type));
        return false;
    }

    if (type == FG_ResourceType::Distortion)
    {
        LOG_TRACE("Distortion field is not supported by XeFG");
        return false;
    }

    // One lookup under the existing slot lock. A second depth or velocity tag
    // must still fail. Re-tagging a slot keeps its own descriptor and copy.
    bool storageHit = false;
    auto [slot, inserted] = _stage[fIndex].Insert(_frameResources[fIndex], type, _frameCount, true, storageHit);
    if (storageHit)
        ++_slotHits[fIndex];
    if (!inserted && (type == FG_ResourceType::Depth || type == FG_ResourceType::Velocity))
        return false;
    auto* fResource = &slot->second;
    if (inputResource != fResource)
    {
        fResource->type = type;
        fResource->state = inputResource->state;
        fResource->validity = inputResource->validity;
        fResource->resource = inputResource->resource;
        fResource->top = inputResource->top;
        fResource->left = inputResource->left;
        fResource->width = inputResource->width;
        fResource->height = inputResource->height;
        fResource->cmdList = inputResource->cmdList;
        fResource->flip = inputResource->flip;
        fResource->copy = nullptr;
    }

    // A re-tag at dispatch passes the slot, it's flipped already
    auto willFlip = inputResource != fResource && WillFlip(fResource);

    // Resource flipping
    if (willFlip && _device != nullptr)
        FlipResource(fResource, fIndex);

    // Depth Invert
    // https://github.com/intel/xess/issues/50
    static auto version = Version();

    // SDK version 2.1.1 fixed this
    if (version < feature_version { 1, 2, 2 } && _device != nullptr && type == FG_ResourceType::Depth &&
        !Config::Instance()->FGXeFGDepthInverted.value_or_default())
    {
        // Depth states are only valid on depth stencil resources
        auto copyState = (fResource->state & (D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_DEPTH_WRITE)) != 0
                             ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                             : fResource->state;

        if (_depthInvert.get() == nullptr)
        {
            _depthInvert = std::make_unique<DI_Dx12>("DepthInvert", _device);
        }
        else if (_depthInvert->IsInit())
        {
            auto cmdList = (fResource->cmdList != nullptr) ? fResource->cmdList : GetUICommandList(fIndex);

            if (cmdList != nullptr &&
                _depthInvert->CreateBufferResource(_device, fResource->GetResource(), fResource->width,
                                                   fResource->height, copyState) &&
                _depthInvert->Buffer() != nullptr)
            {
                _depthInvert->SetBufferState(cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                // Shader reads the input as SRV
                auto inResource = fResource->GetResource();
                auto inState = fResource->state;
                auto inNeedsBarrier = (inState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;

                if (inNeedsBarrier)
                    ResourceBarrier(cmdList, inResource, inState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                if (_depthInvert->Dispatch(cmdList, inResource, _depthInvert->Buffer()))
                {
                    fResource->copy = _depthInvert->Buffer();
                    fResource->state = copyState;
                }

                if (inNeedsBarrier)
                    ResourceBarrier(cmdList, inResource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, inState);

                _depthInvert->SetBufferState(cmdList, copyState);
            }
        }
    }

    // We usually don't copy any resources for XeFG, the ones with this tag are the exception
    if (inputResource->cmdList != nullptr && fResource->validity == FG_ResourceValidity::ValidButMakeCopy)
    {
        LOG_DEBUG("Making a resource copy of: {}", magic_enum::enum_name(type));

        // Keep the owning slot current even if buffer recreation fails. The helper
        // clears a retired pointer before allocating its replacement.
        auto& copyOutput = _resourceCopy[fIndex][type];
        auto* previousCopy = copyOutput;

        if (!CopyResource(inputResource->cmdList, inputResource->resource, &copyOutput, inputResource->state))
        {
            _explicitCopyFailures.fetch_add(1, std::memory_order_relaxed);
            LOG_ERROR("{}, CopyResource error!", magic_enum::enum_name(type));
            return false;
        }

        // A reused buffer already has its name; avoid formatting and a driver call per copy.
        if (copyOutput != previousCopy)
        {
            _explicitCopyAllocations.fetch_add(1, std::memory_order_relaxed);
            copyOutput->SetName(std::format(L"_resourceCopy[{}][{}]", fIndex, (UINT) type).c_str());
        }
        else
            _explicitCopyReuses.fetch_add(1, std::memory_order_relaxed);
        fResource->copy = copyOutput;
        fResource->state = D3D12_RESOURCE_STATE_COPY_DEST;

        fResource->validity = FG_ResourceValidity::UntilPresent;
    }

    if (type == FG_ResourceType::UIColor)
        _noUi[fIndex] = false;
    else if (type == FG_ResourceType::Distortion)
        _noDistortionField[fIndex] = false;
    else if (type == FG_ResourceType::HudlessColor)
        _noHudless[fIndex] = false;

    if ((type == FG_ResourceType::Depth || type == FG_ResourceType::Velocity) ||
        fResource->validity != FG_ResourceValidity::UntilPresent)
    {
        // Flip only made a copy when the shader ran
        fResource->validity =
            (fResource->validity != FG_ResourceValidity::ValidNow || (willFlip && fResource->copy != nullptr))
                ? FG_ResourceValidity::UntilPresent
                : FG_ResourceValidity::ValidNow;

        if (type == FG_ResourceType::HudlessColor)
        {
            static DXGI_FORMAT lastFormat[BUFFER_COUNT] = {};
            auto desc = fResource->GetResource()->GetDesc();

            if (lastFormat[fIndex] != DXGI_FORMAT_UNKNOWN && lastFormat[fIndex] != desc.Format)
            {
                std::fill_n(lastFormat, BUFFER_COUNT, desc.Format);
                State::Instance().fgChanged = true;
                return false;
            }

            lastFormat[fIndex] = desc.Format;
        }

        xefg_swapchain_d3d12_resource_data_t resourceParam = GetResourceData(type, fResource);
        auto taggedState = resourceParam.incomingState;
        bool movedToCopyDest = false;
        auto tagCmdList = fResource->cmdList;

        // SDK version 2.1.1 fixes those issues
        if (version < feature_version { 1, 2, 2 })
        {
            // HACK: XeFG docs lie and cmd list is technically required as it checks for it
            // But it doesn't seem to use it when the validity is UNTIL_NEXT_PRESENT
            // https://github.com/intel/xess/issues/45
            // Not stored, a later re-tag would use it for a barrier
            if (tagCmdList == nullptr && resourceParam.validity == XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT)
                tagCmdList = (ID3D12GraphicsCommandList*) 1;

            // HACK: XeFG seems to crash if the resource is in COPY_SOURCE state
            // even though the docs say it's the preferred state
            // https://github.com/intel/xess/issues/47
            // Tagged resource can be our flip or invert copy
            if (taggedState == D3D12_RESOURCE_STATE_COPY_SOURCE && inputResource->cmdList != nullptr)
            {
                ResourceBarrier(inputResource->cmdList, resourceParam.pResource, taggedState,
                                D3D12_RESOURCE_STATE_COPY_DEST);

                resourceParam.incomingState = D3D12_RESOURCE_STATE_COPY_DEST;
                movedToCopyDest = true;
            }
        }

        const auto taggingFrame = _frameCount;
        int indexDiff = static_cast<int>(taggingFrame % BUFFER_COUNT) - fIndex;
        if (indexDiff < 0)
            indexDiff += BUFFER_COUNT;
        const auto taggedFrame = taggingFrame - indexDiff;

        auto result = XEFG_SWAPCHAIN_RESULT_SUCCESS;

        // We will us UI color later with Render UI
        if (type != FG_ResourceType::UIColor ||
            (XeFGProxy::SetUiCompositionState() != nullptr || Config::Instance()->FGDrawUIOverFG.value_or_default()))
        {
            auto frameId = static_cast<uint32_t>(taggedFrame);
            result = XeFGProxy::D3D12TagFrameResource()(_swapChainContext, tagCmdList, frameId, &resourceParam);
            LOG_DEBUG("D3D12TagFrameResource, frameId: {}, type: {} result: {} ({})", frameId,
                      magic_enum::enum_name(type), magic_enum::enum_name(result), (int32_t) result);
        }

        // Potentially we don't need to restore but do it just to be safe
        if (movedToCopyDest)
        {
            ResourceBarrier(inputResource->cmdList, resourceParam.pResource, D3D12_RESOURCE_STATE_COPY_DEST,
                            taggedState);
        }

        if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            State::Instance().fgChanged = true;
            UpdateTarget();
            Deactivate();

            return false;
        }

        // XeFG consumes the exact slot ID and dense bit. The legacy shared
        // type-to-current-frame map cannot identify a late tag and has no
        // reader on this path. Publish the ID before releasing the ready bit.
        if (type == FG_ResourceType::Depth)
        {
            _depthTaggedFrame[fIndex].store(taggedFrame, std::memory_order_release);
            _denseReady[fIndex].fetch_or(ReadyBit(FG_ResourceType::Depth), std::memory_order_release);
        }
        else if (type == FG_ResourceType::Velocity)
        {
            _skyVelocityWidth[fIndex] = fResource->width;
            _skyVelocityHeight[fIndex] = fResource->height;
            _velocityTaggedFrame[fIndex].store(taggedFrame, std::memory_order_release);
            _denseReady[fIndex].fetch_or(ReadyBit(FG_ResourceType::Velocity), std::memory_order_release);
        }
        else
            SetResourceReady(type, fIndex);
    }

    LOG_TRACE("_frameResources[{}][{}]: {:X}", fIndex, magic_enum::enum_name(type), (size_t) fResource->GetResource());

    return true;
}

void XeFG_Dx12::SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) { _gameCommandQueue = queue; }

bool XeFG_Dx12::ReleaseSwapchain(HWND hwnd)
{
    if (hwnd != _hwnd || _hwnd == NULL)
        return false;

    LOG_DEBUG("");

    if (Config::Instance()->FGUseMutexForSwapchain.value_or_default())
    {
        if (Mutex.getOwner() == 1)
        {
            LOG_WARN("Skipping Mutex we are already in ReleaseSwapchain");
            return true;
        }

        LOG_TRACE("Waiting Mutex 1, current: {}", Mutex.getOwner());
        Mutex.lock(1);
        LOG_TRACE("Accuired Mutex: {}", Mutex.getOwner());
    }

    MenuOverlayDx::CleanupRenderTarget(true, NULL);

    if (_fgContext != nullptr)
        DestroyFGContext();

    if (!State::Instance().isShuttingDown)
    {
        auto fgSwapchain = State::Instance().currentFGSwapchain;
        State::Instance().currentFGSwapchain = nullptr;

        if (_swapChainContext != nullptr)
            DestroySwapchainContext();

        // Destroy failed, the context still owns the swapchain and the window
        if (_swapChainContext != nullptr)
            State::Instance().currentFGSwapchain = fgSwapchain;
    }

    ReleaseObjects();

    if (Config::Instance()->FGUseMutexForSwapchain.value_or_default())
    {
        LOG_TRACE("Releasing Mutex: {}", Mutex.getOwner());
        Mutex.unlockThis(1);
    }

    return true;
}
