#include "pch.h"
#include "D3D12_Hooks.h"
#include "../GTXLabFsrResidency.h"
#include <wrl/client.h>
#include <bit>
#include "Sampler_Overrides.h"

#include <Util.h>
#include <Config.h>
#include <misc/CustomProviders.h>

#include <magic_enum.hpp>

#include <resource_tracking/ResTrack_Dx12.h>

#include <proxies/D3D12_Proxy.h>
#include <proxies/XeFG_Proxy.h>
#include <proxies/XeSS_Proxy.h>
#include <proxies/IGDExt_Proxy.h>
#include <proxies/Streamline_Proxy.h>
#include <proxies/KernelBase_Proxy.h>
#include <hooks/Reflex_Hooks.h>
#include <inputs/FSR2_Dx12.h>
#include <inputs/FSR3_Dx12.h>
#include <inputs/NVNGX_DLSS.h>
#include <inputs/FfxApi_Dx12.h>
#include <inputs/FfxApiExe_Dx12.h>
#include <inputs/XeSS_Dx12.h>

#include <detours/detours.h>

#include <dxgi1_6.h>
#include <d3d12shader.h>
#include <misc/IdentifyGpu.h>

#include "Hook_Utils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <type_traits>
#include <new>
#include <cwchar>
#include <chrono>
#include <unordered_map>
#include <vector>
#include <psapi.h>

#pragma intrinsic(_ReturnAddress)

using PFN_CheckFeatureSupport = rewrite_signature<decltype(&ID3D12Device::CheckFeatureSupport)>::type;
using PFN_CreateSampler = rewrite_signature<decltype(&ID3D12Device::CreateSampler)>::type;
using PFN_CreateSampler2 = rewrite_signature<decltype(&ID3D12Device11::CreateSampler2)>::type;
using PFN_CreateCommittedResource = rewrite_signature<decltype(&ID3D12Device::CreateCommittedResource)>::type;
using PFN_CreatePlacedResource = rewrite_signature<decltype(&ID3D12Device::CreatePlacedResource)>::type;
using PFN_CreateHeap = rewrite_signature<decltype(&ID3D12Device::CreateHeap)>::type;
using PFN_MakeResident = rewrite_signature<decltype(&ID3D12Device::MakeResident)>::type;
using PFN_Evict = rewrite_signature<decltype(&ID3D12Device::Evict)>::type;
using PFN_EnqueueMakeResident = rewrite_signature<decltype(&ID3D12Device3::EnqueueMakeResident)>::type;
using PFN_SetResidencyPriority = rewrite_signature<decltype(&ID3D12Device1::SetResidencyPriority)>::type;
using PFN_CreateRootSignature = rewrite_signature<decltype(&ID3D12Device::CreateRootSignature)>::type;
using PFN_CreateComputePipelineState = rewrite_signature<decltype(&ID3D12Device::CreateComputePipelineState)>::type;
using PFN_CreateShaderResourceView = rewrite_signature<decltype(&ID3D12Device::CreateShaderResourceView)>::type;
using PFN_CreateUnorderedAccessView = rewrite_signature<decltype(&ID3D12Device::CreateUnorderedAccessView)>::type;
using PFN_CreateRenderTargetView = rewrite_signature<decltype(&ID3D12Device::CreateRenderTargetView)>::type;

// GetResourceAllocationInfo is a special case because of the struct return,
// see comment on hkGetResourceAllocationInfo for details
typedef void(STDMETHODCALLTYPE* PFN_GetResourceAllocationInfo)(ID3D12Device* device,
                                                               D3D12_RESOURCE_ALLOCATION_INFO* pResult,
                                                               UINT visibleMask, UINT numResourceDescs,
                                                               D3D12_RESOURCE_DESC* pResourceDescs);

typedef decltype(&D3D12GetInterface) PFN_D3D12GetInterface;

using PFN_CreateDevice = rewrite_signature<decltype(&ID3D12DeviceFactory::CreateDevice)>::type;

using PFN_Release = rewrite_signature<decltype(&IUnknown::Release)>::type;

static PFN_CreateSampler o_CreateSampler = nullptr;
static PFN_CreateSampler2 o_CreateSampler2 = nullptr;
static PFN_CreateShaderResourceView o_CreateShaderResourceView = nullptr;
static PFN_CreateUnorderedAccessView o_CreateUnorderedAccessView = nullptr;
static PFN_CreateRenderTargetView o_CreateRenderTargetView = nullptr;
static PFN_CheckFeatureSupport o_CheckFeatureSupport = nullptr;
static PFN_CreateCommittedResource o_CreateCommittedResource = nullptr;
static PFN_CreatePlacedResource o_CreatePlacedResource = nullptr;
static PFN_CreateHeap o_CreateHeap = nullptr;
static PFN_MakeResident o_MakeResident = nullptr;
static PFN_Evict o_Evict = nullptr;
static PFN_EnqueueMakeResident o_EnqueueMakeResident = nullptr;
static PFN_SetResidencyPriority o_SetResidencyPriority = nullptr;
static PFN_GetResourceAllocationInfo o_GetResourceAllocationInfo = nullptr;
static PFN_CreateRootSignature o_CreateRootSignature = nullptr;
static PFN_CreateComputePipelineState o_CreateComputePipelineState = nullptr;
static PFN_D3D12GetInterface o_D3D12GetInterface = nullptr;
static PFN_CreateDevice o_CreateDevice = nullptr;

static D3d12Proxy::PFN_D3D12CreateDevice o_D3D12CreateDevice = nullptr;
static D3d12Proxy::PFN_D3D12SerializeRootSignature o_D3D12SerializeRootSignature = nullptr;
static D3d12Proxy::PFN_D3D12SerializeVersionedRootSignature o_D3D12SerializeVersionedRootSignature = nullptr;

// One original per hooked Release, devices of other classes (debug layer, device factory runtimes) have their own
static PVOID _d3d12DeviceReleaseTargets[4] {};
static PFN_Release o_D3D12DeviceRelease[4] {};
static std::mutex _d3d12DeviceReleaseMutex;

static bool _creatingD3D12Device = false;
static bool _d3d12Captured = false;
static LUID _lastAdapterLuid = {};

using PFN_Reset = rewrite_signature<decltype(&ID3D12GraphicsCommandList::Reset)>::type;
using PFN_Close = rewrite_signature<decltype(&ID3D12GraphicsCommandList::Close)>::type;

// Common
using PFN_SetDescriptorHeaps = rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetDescriptorHeaps)>::type;
using PFN_SetPipelineState = rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetPipelineState)>::type;

// ComputeRoot
using PFN_SetComputeRootSignature =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootSignature)>::type;
using PFN_SetComputeRootDescriptorTable =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootDescriptorTable)>::type;
using PFN_SetComputeRoot32BitConstant =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRoot32BitConstant)>::type;
using PFN_SetComputeRoot32BitConstants =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRoot32BitConstants)>::type;
using PFN_SetComputeRootConstantBufferView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootConstantBufferView)>::type;
using PFN_SetComputeRootShaderResourceView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootShaderResourceView)>::type;
using PFN_SetComputeRootUnorderedAccessView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetComputeRootUnorderedAccessView)>::type;

// GraphicsRoot
using PFN_SetGraphicsRootSignature =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootSignature)>::type;
using PFN_SetGraphicsRootDescriptorTable =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootDescriptorTable)>::type;
using PFN_SetGraphicsRoot32BitConstant =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant)>::type;
using PFN_SetGraphicsRoot32BitConstants =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants)>::type;
using PFN_SetGraphicsRootConstantBufferView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView)>::type;
using PFN_SetGraphicsRootShaderResourceView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView)>::type;
using PFN_SetGraphicsRootUnorderedAccessView =
    rewrite_signature<decltype(&ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView)>::type;

// ID3D12GraphicsCommandList vtable indices
namespace CmdListVTable
{
constexpr int Close = 9;
constexpr int Reset = 10;
constexpr int SetPipelineState = 25;
constexpr int SetDescriptorHeaps = 28;
constexpr int SetComputeRootSignature = 29;
constexpr int SetGraphicsRootSignature = 30;
constexpr int SetComputeRootDescriptorTable = 31;
constexpr int SetGraphicsRootDescriptorTable = 32;
constexpr int SetComputeRoot32BitConstant = 33;
constexpr int SetGraphicsRoot32BitConstant = 34;
constexpr int SetComputeRoot32BitConstants = 35;
constexpr int SetGraphicsRoot32BitConstants = 36;
constexpr int SetComputeRootConstantBufferView = 37;
constexpr int SetGraphicsRootConstantBufferView = 38;
constexpr int SetComputeRootShaderResourceView = 39;
constexpr int SetGraphicsRootShaderResourceView = 40;
constexpr int SetComputeRootUnorderedAccessView = 41;
constexpr int SetGraphicsRootUnorderedAccessView = 42;
} // namespace CmdListVTable

template <typename T> struct RootRestoreHook
{
    T o_earlyHook = nullptr;
    T o_lateHook = nullptr;

    T GetHook() const { return o_lateHook ? o_lateHook : o_earlyHook; };
};

// D3D12 limits: a root signature is at most 64 DWORDs, so there can't be more than 64 parameters
// or more than 64 root constants in one parameter. At most one CBV_SRV_UAV and one SAMPLER heap.
static constexpr UINT kMaxRootParameters = 64;
static constexpr UINT kMaxRootConstants = 64;
static constexpr UINT kMaxDescriptorHeaps = 2;

enum class Pipeline
{
    Compute,
    Graphics,
};

enum class RootEntryType
{
    Invalid,
    Table,
    Constants,
    CBV,
    SRV,
    UAV,
};

struct RootParamInfo
{
    D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    UINT num32BitValues = 0;
};

struct RootSigLayout
{
    std::vector<RootParamInfo> params;
};

struct RootArg
{
    RootEntryType type = RootEntryType::Invalid;
    uint32_t generation = 0;

    // Table
    D3D12_GPU_DESCRIPTOR_HANDLE table {};

    // CBV / SRV / UAV
    D3D12_GPU_VIRTUAL_ADDRESS buffer {};

    // Constants, shadowed per DWORD. Bit N of constantsMask = DWORD N has been set.
    size_t constantsSlot = SIZE_MAX;
    uint64_t constantsMask = 0;
};

// GTXLab V1.4: Per-command-list high-water storage. Reset the active
// range on a rebind or close. The old vector kept the same allocation
// but reconstructed (zeroed) every 64-DWORD slot on the next bind.
// RootArg::constantsMask is cleared on bind and on a change of type.
// RestoreBindings only reads contiguous runs set in that mask.
struct RootConstantPool
{
    using Slot = std::array<uint32_t, kMaxRootConstants>;
    std::vector<Slot> slots;
    size_t active = 0;

    void clear() { active = 0; }
    bool empty() const { return active == 0; }
    size_t size() const { return active; }
    Slot& operator[](size_t i) { return slots[i]; }
    const Slot& operator[](size_t i) const { return slots[i]; }
    void emplace_back()
    {
        if (active == slots.size())
            slots.emplace_back();
        ++active;
    }
};

struct RootBindings
{
    ID3D12RootSignature* signature = nullptr;
    std::shared_ptr<const RootSigLayout> layout; // nullptr if the signature wasn't created through our hook
    std::vector<RootArg> args;
    uint32_t generation = 0;
    size_t activeArgs = 0;
    uint64_t layoutGeneration = 0;
    // Allocate DWORD storage only for root constants, not descriptor tables/views.
    RootConstantPool constantValues;

    void Bind(ID3D12RootSignature* newSignature, std::shared_ptr<const RootSigLayout> newLayout)
    {
        signature = newSignature;
        layout = std::move(newLayout);
        // A rebind invalidates all arguments in constant time. Keep only
        // high-water storage, never replay a slot from another generation.
        InvalidateArguments();
    }

    // Keep initialized high-water slots across Close/Reset. Generation
    // excludes stale entries; restore visits only the written prefix.
    void InvalidateArguments()
    {
        constantValues.clear();
        activeArgs = 0;
        if (++generation == 0)
        {
            args.clear();
            generation = 1;
        }
    }

    RootArg* Writable(UINT index)
    {
        const auto limit = layout ? layout->params.size() : static_cast<size_t>(kMaxRootParameters);
        if (index >= limit)
            return nullptr;
        if (index >= args.size())
            args.resize(layout ? limit : index + 1);
        activeArgs = std::max(activeArgs, static_cast<size_t>(index) + 1);
        auto& arg = args[index];
        if (arg.generation != generation)
        {
            arg.type = RootEntryType::Invalid;
            arg.constantsMask = 0;
            arg.constantsSlot = SIZE_MAX;
            arg.generation = generation;
        }
        return &arg;
    }

    void Clear()
    {
        signature = nullptr;
        layout.reset();
        layoutGeneration = 0;
        InvalidateArguments();
    }
};

struct CommandListState
{
    UINT numDescriptorHeaps = 0;
    ID3D12DescriptorHeap* descriptorHeaps[kMaxDescriptorHeaps] {};
    ID3D12PipelineState* pipelineState = nullptr;

    RootBindings compute;
    RootBindings graphics;

    void Clear()
    {
        numDescriptorHeaps = 0;
        std::fill(std::begin(descriptorHeaps), std::end(descriptorHeaps), nullptr);
        pipelineState = nullptr;
        compute.Clear();
        graphics.Clear();
    }
};

static std::shared_mutex s_cmdListStatesMutex;
static ankerl::unordered_dense::map<ID3D12GraphicsCommandList*, std::unique_ptr<CommandListState>> s_cmdListStates;

static std::shared_mutex s_rootSigLayoutsMutex;
static ankerl::unordered_dense::map<ID3D12RootSignature*, std::shared_ptr<const RootSigLayout>> s_rootSigLayouts;

static RootRestoreHook<PFN_Reset> s_Reset {};
static RootRestoreHook<PFN_Close> s_Close {};
static RootRestoreHook<PFN_SetDescriptorHeaps> s_SetDescriptorHeaps {};
static RootRestoreHook<PFN_SetPipelineState> s_SetPipelineState {};

static RootRestoreHook<PFN_SetComputeRootSignature> s_SetComputeRootSignature {};
static RootRestoreHook<PFN_SetComputeRootDescriptorTable> s_SetComputeRootDescriptorTable {};
static RootRestoreHook<PFN_SetComputeRoot32BitConstant> s_SetComputeRoot32BitConstant {};
static RootRestoreHook<PFN_SetComputeRoot32BitConstants> s_SetComputeRoot32BitConstants {};
static RootRestoreHook<PFN_SetComputeRootConstantBufferView> s_SetComputeRootConstantBufferView {};
static RootRestoreHook<PFN_SetComputeRootShaderResourceView> s_SetComputeRootShaderResourceView {};
static RootRestoreHook<PFN_SetComputeRootUnorderedAccessView> s_SetComputeRootUnorderedAccessView {};

static RootRestoreHook<PFN_SetGraphicsRootSignature> s_SetGraphicsRootSignature {};
static RootRestoreHook<PFN_SetGraphicsRootDescriptorTable> s_SetGraphicsRootDescriptorTable {};
static RootRestoreHook<PFN_SetGraphicsRoot32BitConstant> s_SetGraphicsRoot32BitConstant {};
static RootRestoreHook<PFN_SetGraphicsRoot32BitConstants> s_SetGraphicsRoot32BitConstants {};
static RootRestoreHook<PFN_SetGraphicsRootConstantBufferView> s_SetGraphicsRootConstantBufferView {};
static RootRestoreHook<PFN_SetGraphicsRootShaderResourceView> s_SetGraphicsRootShaderResourceView {};
static RootRestoreHook<PFN_SetGraphicsRootUnorderedAccessView> s_SetGraphicsRootUnorderedAccessView {};

static std::mutex s_lateHookMutex;
static bool s_lateHooksInstalled = false;
static std::atomic<bool> s_lateHookAttemptComplete { false };

// Raised while a late hook calls down the chain and while restoring
static thread_local int t_suppressRecording = 0;

// Set by D3D12Hooks::SetRootSignatureTracking, per thread so other threads keep recording
static thread_local bool t_upscalerActive = false;

struct SuppressRecordingScope
{
    SuppressRecordingScope() { ++t_suppressRecording; }
    ~SuppressRecordingScope() { --t_suppressRecording; }
    SuppressRecordingScope(const SuppressRecordingScope&) = delete;
    SuppressRecordingScope& operator=(const SuppressRecordingScope&) = delete;
};

static inline bool ShouldRecord(ID3D12GraphicsCommandList* commandList)
{
    return commandList != nullptr && t_suppressRecording == 0 && !t_upscalerActive;
}

static CommandListState* GetCmdListState(ID3D12GraphicsCommandList* commandList, bool create)
{
    // The registry is append-only. Its unique_ptr targets never move, even
    // when the map grows. Close/Reset clear the same object in place. Cache
    // positive hits only, so a first write on another thread is still seen.
    // Invalidate this cache if registry eviction is ever introduced.
    static thread_local ID3D12GraphicsCommandList* lastList = nullptr;
    static thread_local CommandListState* lastState = nullptr;
    if (lastState != nullptr && lastList == commandList)
        return lastState;

    // Interleaved recording can alternate several lists per thread. Keep
    // three displaced positive entries under the same append-only lifetime
    // rule. The keys are compared only, never dereferenced or AddRef'd.
    struct Entry
    {
        ID3D12GraphicsCommandList* list;
        CommandListState* state;
    };
    static thread_local Entry cold[3] {};
    static thread_local unsigned replace = 0;
    for (auto& slot : cold)
    {
        if (slot.list == commandList && slot.state != nullptr)
        {
            std::swap(lastList, slot.list);
            std::swap(lastState, slot.state);
            return lastState;
        }
    }

    const auto remember = [commandList](CommandListState* state)
    {
        if (state != nullptr)
        {
            cold[replace] = { lastList, lastState };
            replace = (replace + 1u) % 3u;
            lastList = commandList;
            lastState = state;
        }
        return state;
    };

    {
        std::shared_lock<std::shared_mutex> lock(s_cmdListStatesMutex);
        auto it = s_cmdListStates.find(commandList);
        if (it != s_cmdListStates.end())
            return remember(it->second.get());
    }

    if (!create)
        return nullptr;

    std::unique_lock<std::shared_mutex> lock(s_cmdListStatesMutex);
    auto& entry = s_cmdListStates[commandList];
    if (!entry)
        entry = std::make_unique<CommandListState>();

    return remember(entry.get());
}

// Immutable layouts only. Reusing even the same COM address invalidates
// all readers when publication completes. Do not cache misses or any GPU
// object. Limit retained layout metadata to eight entries per thread.
static std::atomic<uint64_t> s_layoutGeneration { 1 };

static std::shared_ptr<const RootSigLayout> GetRootSigLayout(ID3D12RootSignature* rootSignature)
{
    struct Entry
    {
        uintptr_t key = 0;
        uint64_t generation = 0;
        std::shared_ptr<const RootSigLayout> layout;
    };
    static thread_local Entry cache[8];
    const auto key = reinterpret_cast<uintptr_t>(rootSignature);
    auto& entry = cache[((key >> 5) ^ (key >> 12)) & 7u];
    auto generation = s_layoutGeneration.load(std::memory_order_acquire);
    if (entry.generation == generation && entry.key == key && entry.layout)
        return entry.layout;

    std::shared_ptr<const RootSigLayout> layout;
    {
        std::shared_lock<std::shared_mutex> lock(s_rootSigLayoutsMutex);
        auto it = s_rootSigLayouts.find(rootSignature);
        if (it == s_rootSigLayouts.end() || !it->second)
            return nullptr;
        layout = it->second;
        generation = s_layoutGeneration.load(std::memory_order_relaxed);
    }
    entry = { key, generation, layout };
    return layout;
}

// Kept for external users
UINT GetRootParameterCount(ID3D12RootSignature* pRootSignature)
{
    auto layout = GetRootSigLayout(pRootSignature);
    return layout ? static_cast<UINT>(layout->params.size()) : 0;
}

static std::shared_ptr<const RootSigLayout> BuildRootSigLayout(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc)
{
    if (desc == nullptr)
        return nullptr;

    auto layout = std::make_shared<RootSigLayout>();

    auto fill = [&](const auto* params, UINT count)
    {
        layout->params.reserve(count);

        for (UINT i = 0; i < count; ++i)
        {
            RootParamInfo info {};
            info.type = params[i].ParameterType;

            if (info.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
                info.num32BitValues = params[i].Constants.Num32BitValues;

            layout->params.push_back(info);
        }
    };

    switch (desc->Version)
    {
    case D3D_ROOT_SIGNATURE_VERSION_1_0:
        fill(desc->Desc_1_0.pParameters, desc->Desc_1_0.NumParameters);
        break;
    case D3D_ROOT_SIGNATURE_VERSION_1_1:
        fill(desc->Desc_1_1.pParameters, desc->Desc_1_1.NumParameters);
        break;
    case D3D_ROOT_SIGNATURE_VERSION_1_2:
        fill(desc->Desc_1_2.pParameters, desc->Desc_1_2.NumParameters);
        break;
    default:
        return nullptr;
    }

    return layout;
}

static void TrackCreatedRootSignature(ID3D12RootSignature* rootSignature,
                                      const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, bool trackLayout,
                                      bool trackHudfix)
{
    if (rootSignature == nullptr || desc == nullptr)
        return;

    if (trackLayout)
    {
        // Always overwrite, the pointer may be reused from a released signature
        auto layout = BuildRootSigLayout(desc);
        std::unique_lock<std::shared_mutex> lock(s_rootSigLayoutsMutex);
        s_rootSigLayouts.insert_or_assign(rootSignature, std::move(layout));
        s_layoutGeneration.fetch_add(1, std::memory_order_release);
    }

    if (trackHudfix)
        ResTrack_Dx12::RegisterRootSignature(rootSignature, desc);
}

// Per pipeline accessors so record / restore code is written once
template <Pipeline P> struct PipelineTraits;

template <> struct PipelineTraits<Pipeline::Compute>
{
    static constexpr const char* Name = "Compute";
    static RootBindings& Bindings(CommandListState& s) { return s.compute; }
    static bool Enabled() { return Config::Instance()->RestoreComputeSignature.value_or_default(); }
    static auto& Signature() { return s_SetComputeRootSignature; }
    static auto& Table() { return s_SetComputeRootDescriptorTable; }
    static auto& Constants() { return s_SetComputeRoot32BitConstants; }
    static auto& CBV() { return s_SetComputeRootConstantBufferView; }
    static auto& SRV() { return s_SetComputeRootShaderResourceView; }
    static auto& UAV() { return s_SetComputeRootUnorderedAccessView; }
};

template <> struct PipelineTraits<Pipeline::Graphics>
{
    static constexpr const char* Name = "Graphics";
    static RootBindings& Bindings(CommandListState& s) { return s.graphics; }
    static bool Enabled() { return Config::Instance()->RestoreGraphicSignature.value_or_default(); }
    static auto& Signature() { return s_SetGraphicsRootSignature; }
    static auto& Table() { return s_SetGraphicsRootDescriptorTable; }
    static auto& Constants() { return s_SetGraphicsRoot32BitConstants; }
    static auto& CBV() { return s_SetGraphicsRootConstantBufferView; }
    static auto& SRV() { return s_SetGraphicsRootShaderResourceView; }
    static auto& UAV() { return s_SetGraphicsRootUnorderedAccessView; }
};

// ---------------------------------------------------------------------------- Recording

static void RecordReset(ID3D12GraphicsCommandList* commandList, ID3D12PipelineState* pInitialState)
{
    // Not gated by the upscaler flag, a reset always invalidates everything
    if (commandList == nullptr || t_suppressRecording > 0)
        return;

    auto* state = GetCmdListState(commandList, false);
    if (state == nullptr)
        return;

    state->Clear();
    state->pipelineState = pInitialState;
}

// A new list can reuse a released list's address and starts recording without a Reset
static void RecordClose(ID3D12GraphicsCommandList* commandList)
{
    if (commandList == nullptr || t_suppressRecording > 0)
        return;

    if (auto* state = GetCmdListState(commandList, false))
        state->Clear();
}

static void RecordPipelineState(ID3D12GraphicsCommandList* commandList, ID3D12PipelineState* pPipelineState)
{
    if (!ShouldRecord(commandList) || pPipelineState == nullptr ||
        !Config::Instance()->ExtendedStateRestore.value_or_default())
    {
        return;
    }

    GetCmdListState(commandList, true)->pipelineState = pPipelineState;
}

static void RecordDescriptorHeaps(ID3D12GraphicsCommandList* commandList, UINT NumDescriptorHeaps,
                                  ID3D12DescriptorHeap* const* ppDescriptorHeaps)
{
    if (!ShouldRecord(commandList))
        return;

    auto config = Config::Instance();

    if (config->FGHudfixPersistentBindings.value_or_default())
        ResTrack_Dx12::OnSetDescriptorHeaps(commandList, NumDescriptorHeaps, ppDescriptorHeaps);

    if (!config->ExtendedStateRestore.value_or_default() || ppDescriptorHeaps == nullptr)
        return;

    auto* state = GetCmdListState(commandList, true);
    state->numDescriptorHeaps = std::min(NumDescriptorHeaps, kMaxDescriptorHeaps);

    for (UINT i = 0; i < kMaxDescriptorHeaps; ++i)
        state->descriptorHeaps[i] = (i < state->numDescriptorHeaps) ? ppDescriptorHeaps[i] : nullptr;
}

template <Pipeline P>
static void RecordRootSignature(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    if (!ShouldRecord(commandList))
        return;

    if (Config::Instance()->FGHudfixPersistentBindings.value_or_default())
    {
        if constexpr (P == Pipeline::Compute)
            ResTrack_Dx12::OnSetComputeRootSignature(commandList, pRootSignature);
        else
            ResTrack_Dx12::OnSetGraphicsRootSignature(commandList, pRootSignature);
    }

    if (pRootSignature == nullptr || !PipelineTraits<P>::Enabled())
        return;

    auto& bindings = PipelineTraits<P>::Bindings(*GetCmdListState(commandList, true));

    // Setting the same signature again keeps the root arguments
    if (bindings.signature == pRootSignature)
        return;

    // Repeated binds of an already-known immutable layout need no shared_ptr
    // reference-count traffic or lookup. Still invalidate arguments exactly as
    // before, including when rebinding the same signature. Never cache misses.
    const auto epoch = s_layoutGeneration.load(std::memory_order_acquire);
    if (bindings.signature == pRootSignature && bindings.layout && bindings.layoutGeneration == epoch)
    {
        bindings.InvalidateArguments();
        return;
    }
    bindings.Bind(pRootSignature, GetRootSigLayout(pRootSignature));
    // Keep the epoch read BEFORE lookup: a concurrent publication can only cause
    // an extra lookup next time, never mark an older layout as a newer epoch.
    bindings.layoutGeneration = epoch;
}

template <Pipeline P> static RootArg* GetRootArgForWrite(ID3D12GraphicsCommandList* commandList, UINT index,
                                                         RootBindings** owner = nullptr)
{
    if (!ShouldRecord(commandList) || !Config::Instance()->ExtendedStateRestore.value_or_default())
        return nullptr;

    auto* state = GetCmdListState(commandList, false);
    if (state == nullptr)
        return nullptr;

    auto& bindings = PipelineTraits<P>::Bindings(*state);
    if (bindings.signature == nullptr)
        return nullptr;

    auto* arg = bindings.Writable(index);
    if (arg && owner != nullptr)
        *owner = &bindings;
    return arg;
}

static void WriteRootConstants(RootArg& arg, RootBindings& bindings, UINT destOffset, UINT count, const uint32_t* src)
{
    if (count == 0 || destOffset >= kMaxRootConstants || count > kMaxRootConstants - destOffset)
        return;

    if (arg.type != RootEntryType::Constants)
    {
        arg.type = RootEntryType::Constants;
        arg.constantsMask = 0;
    }

    if (arg.constantsSlot == SIZE_MAX)
    {
        bindings.constantValues.emplace_back();
        arg.constantsSlot = bindings.constantValues.size() - 1;
    }
    auto& values = bindings.constantValues[arg.constantsSlot];
    if (count == 1)
    {
        // A fixed four-byte transfer lets the compiler use a single word
        // without requiring natural alignment of the bulk setter's void*.
        std::copy_n(reinterpret_cast<const unsigned char*>(src), sizeof(uint32_t),
                    reinterpret_cast<unsigned char*>(&values[destOffset]));
        arg.constantsMask |= 1ull << destOffset;
        return;
    }
    std::copy_n(reinterpret_cast<const unsigned char*>(src), count * sizeof(uint32_t),
                reinterpret_cast<unsigned char*>(&values[destOffset]));

    const uint64_t bits = (count >= 64) ? ~0ull : ((1ull << count) - 1);
    arg.constantsMask |= bits << destOffset;
}

template <Pipeline P>
static void RecordRootTable(ID3D12GraphicsCommandList* commandList, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle)
{
    if (handle.ptr == 0)
        return;

    if (auto* arg = GetRootArgForWrite<P>(commandList, index))
    {
        arg->type = RootEntryType::Table;
        arg->table = handle;
    }
}

template <Pipeline P>
static void RecordRootConstants(ID3D12GraphicsCommandList* commandList, UINT index, UINT count, const void* pSrcData,
                                UINT destOffset)
{
    if (pSrcData == nullptr)
        return;

    RootBindings* owner = nullptr;
    if (auto* arg = GetRootArgForWrite<P>(commandList, index, &owner))
        WriteRootConstants(*arg, *owner, destOffset, count, static_cast<const uint32_t*>(pSrcData));
}

template <Pipeline P>
static void RecordRootConstant(ID3D12GraphicsCommandList* commandList, UINT index, UINT value, UINT destOffset)
{
    RootBindings* owner = nullptr;
    if (auto* arg = GetRootArgForWrite<P>(commandList, index, &owner))
    {
        const uint32_t v = value;
        WriteRootConstants(*arg, *owner, destOffset, 1, &v);
    }
}

template <Pipeline P>
static void RecordRootView(RootEntryType type, ID3D12GraphicsCommandList* commandList, UINT index,
                           D3D12_GPU_VIRTUAL_ADDRESS bufferLocation)
{
    if (auto* arg = GetRootArgForWrite<P>(commandList, index))
    {
        arg->type = type;
        arg->buffer = bufferLocation;
    }
}

// ---------------------------------------------------------------------------- Early hooks (Opti's own cmdlist vtable)

VALIDATE_HOOK(hkReset, PFN_Reset)
static HRESULT hkReset(ID3D12GraphicsCommandList* commandList, ID3D12CommandAllocator* pAllocator,
                       ID3D12PipelineState* pInitialState)
{
    auto result = s_Reset.o_earlyHook(commandList, pAllocator, pInitialState);

    if (SUCCEEDED(result))
        RecordReset(commandList, pInitialState);

    return result;
}

VALIDATE_HOOK(hkClose, PFN_Close)
static HRESULT hkClose(ID3D12GraphicsCommandList* commandList)
{
    auto result = s_Close.o_earlyHook(commandList);
    RecordClose(commandList);
    return result;
}

VALIDATE_HOOK(hkSetPipelineState, PFN_SetPipelineState)
static void hkSetPipelineState(ID3D12GraphicsCommandList* commandList, ID3D12PipelineState* pPipelineState)
{
    RecordPipelineState(commandList, pPipelineState);
    s_SetPipelineState.o_earlyHook(commandList, pPipelineState);
}

VALIDATE_HOOK(hkSetDescriptorHeaps, PFN_SetDescriptorHeaps)
static void hkSetDescriptorHeaps(ID3D12GraphicsCommandList* commandList, UINT NumDescriptorHeaps,
                                 ID3D12DescriptorHeap* const* ppDescriptorHeaps)
{
    RecordDescriptorHeaps(commandList, NumDescriptorHeaps, ppDescriptorHeaps);
    s_SetDescriptorHeaps.o_earlyHook(commandList, NumDescriptorHeaps, ppDescriptorHeaps);
}

VALIDATE_HOOK(hkSetComputeRootSignature, PFN_SetComputeRootSignature)
static void hkSetComputeRootSignature(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    RecordRootSignature<Pipeline::Compute>(commandList, pRootSignature);
    s_SetComputeRootSignature.o_earlyHook(commandList, pRootSignature);
}

VALIDATE_HOOK(hkSetComputeRootDescriptorTable, PFN_SetComputeRootDescriptorTable)
static void hkSetComputeRootDescriptorTable(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                            D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    RecordRootTable<Pipeline::Compute>(commandList, RootParameterIndex, BaseDescriptor);
    s_SetComputeRootDescriptorTable.o_earlyHook(commandList, RootParameterIndex, BaseDescriptor);
}

VALIDATE_HOOK(hkSetComputeRoot32BitConstants, PFN_SetComputeRoot32BitConstants)
static void hkSetComputeRoot32BitConstants(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                           UINT Num32BitValuesToSet, const void* pSrcData, UINT DestOffsetIn32BitValues)
{
    RecordRootConstants<Pipeline::Compute>(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                           DestOffsetIn32BitValues);
    s_SetComputeRoot32BitConstants.o_earlyHook(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                               DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetComputeRoot32BitConstant, PFN_SetComputeRoot32BitConstant)
static void hkSetComputeRoot32BitConstant(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex, UINT SrcData,
                                          UINT DestOffsetIn32BitValues)
{
    RecordRootConstant<Pipeline::Compute>(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
    s_SetComputeRoot32BitConstant.o_earlyHook(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetComputeRootConstantBufferView, PFN_SetComputeRootConstantBufferView)
static void hkSetComputeRootConstantBufferView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                               D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Compute>(RootEntryType::CBV, commandList, RootParameterIndex, BufferLocation);
    s_SetComputeRootConstantBufferView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetComputeRootShaderResourceView, PFN_SetComputeRootShaderResourceView)
static void hkSetComputeRootShaderResourceView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                               D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Compute>(RootEntryType::SRV, commandList, RootParameterIndex, BufferLocation);
    s_SetComputeRootShaderResourceView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetComputeRootUnorderedAccessView, PFN_SetComputeRootUnorderedAccessView)
static void hkSetComputeRootUnorderedAccessView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Compute>(RootEntryType::UAV, commandList, RootParameterIndex, BufferLocation);
    s_SetComputeRootUnorderedAccessView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetGraphicsRootSignature, PFN_SetGraphicsRootSignature)
static void hkSetGraphicsRootSignature(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    RecordRootSignature<Pipeline::Graphics>(commandList, pRootSignature);
    s_SetGraphicsRootSignature.o_earlyHook(commandList, pRootSignature);
}

VALIDATE_HOOK(hkSetGraphicsRootDescriptorTable, PFN_SetGraphicsRootDescriptorTable)
static void hkSetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                             D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    RecordRootTable<Pipeline::Graphics>(commandList, RootParameterIndex, BaseDescriptor);
    s_SetGraphicsRootDescriptorTable.o_earlyHook(commandList, RootParameterIndex, BaseDescriptor);
}

VALIDATE_HOOK(hkSetGraphicsRoot32BitConstants, PFN_SetGraphicsRoot32BitConstants)
static void hkSetGraphicsRoot32BitConstants(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                            UINT Num32BitValuesToSet, const void* pSrcData,
                                            UINT DestOffsetIn32BitValues)
{
    RecordRootConstants<Pipeline::Graphics>(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                            DestOffsetIn32BitValues);
    s_SetGraphicsRoot32BitConstants.o_earlyHook(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                                DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetGraphicsRoot32BitConstant, PFN_SetGraphicsRoot32BitConstant)
static void hkSetGraphicsRoot32BitConstant(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                           UINT SrcData, UINT DestOffsetIn32BitValues)
{
    RecordRootConstant<Pipeline::Graphics>(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
    s_SetGraphicsRoot32BitConstant.o_earlyHook(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetGraphicsRootConstantBufferView, PFN_SetGraphicsRootConstantBufferView)
static void hkSetGraphicsRootConstantBufferView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Graphics>(RootEntryType::CBV, commandList, RootParameterIndex, BufferLocation);
    s_SetGraphicsRootConstantBufferView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetGraphicsRootShaderResourceView, PFN_SetGraphicsRootShaderResourceView)
static void hkSetGraphicsRootShaderResourceView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Graphics>(RootEntryType::SRV, commandList, RootParameterIndex, BufferLocation);
    s_SetGraphicsRootShaderResourceView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetGraphicsRootUnorderedAccessView, PFN_SetGraphicsRootUnorderedAccessView)
static void hkSetGraphicsRootUnorderedAccessView(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                 D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Graphics>(RootEntryType::UAV, commandList, RootParameterIndex, BufferLocation);
    s_SetGraphicsRootUnorderedAccessView.o_earlyHook(commandList, RootParameterIndex, BufferLocation);
}

// ---------------------------------------------------------------------------- Late hooks (from upscaler eval)
// Record first, then call down with recording suppressed so a chained early hook doesn't record again.

VALIDATE_HOOK(hkResetLate, PFN_Reset)
static HRESULT hkResetLate(ID3D12GraphicsCommandList* commandList, ID3D12CommandAllocator* pAllocator,
                           ID3D12PipelineState* pInitialState)
{
    HRESULT result;
    {
        SuppressRecordingScope suppress;
        result = s_Reset.o_lateHook(commandList, pAllocator, pInitialState);
    }

    if (SUCCEEDED(result))
        RecordReset(commandList, pInitialState);

    return result;
}

VALIDATE_HOOK(hkCloseLate, PFN_Close)
static HRESULT hkCloseLate(ID3D12GraphicsCommandList* commandList)
{
    HRESULT result;
    {
        SuppressRecordingScope suppress;
        result = s_Close.o_lateHook(commandList);
    }

    RecordClose(commandList);
    return result;
}

VALIDATE_HOOK(hkSetPipelineStateLate, PFN_SetPipelineState)
static void hkSetPipelineStateLate(ID3D12GraphicsCommandList* commandList, ID3D12PipelineState* pPipelineState)
{
    RecordPipelineState(commandList, pPipelineState);
    SuppressRecordingScope suppress;
    s_SetPipelineState.o_lateHook(commandList, pPipelineState);
}

VALIDATE_HOOK(hkSetDescriptorHeapsLate, PFN_SetDescriptorHeaps)
static void hkSetDescriptorHeapsLate(ID3D12GraphicsCommandList* commandList, UINT NumDescriptorHeaps,
                                     ID3D12DescriptorHeap* const* ppDescriptorHeaps)
{
    RecordDescriptorHeaps(commandList, NumDescriptorHeaps, ppDescriptorHeaps);
    SuppressRecordingScope suppress;
    s_SetDescriptorHeaps.o_lateHook(commandList, NumDescriptorHeaps, ppDescriptorHeaps);
}

VALIDATE_HOOK(hkSetComputeRootSignatureLate, PFN_SetComputeRootSignature)
static void hkSetComputeRootSignatureLate(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    RecordRootSignature<Pipeline::Compute>(commandList, pRootSignature);
    SuppressRecordingScope suppress;
    s_SetComputeRootSignature.o_lateHook(commandList, pRootSignature);
}

VALIDATE_HOOK(hkSetComputeRootDescriptorTableLate, PFN_SetComputeRootDescriptorTable)
static void hkSetComputeRootDescriptorTableLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    RecordRootTable<Pipeline::Compute>(commandList, RootParameterIndex, BaseDescriptor);
    SuppressRecordingScope suppress;
    s_SetComputeRootDescriptorTable.o_lateHook(commandList, RootParameterIndex, BaseDescriptor);
}

VALIDATE_HOOK(hkSetComputeRoot32BitConstantsLate, PFN_SetComputeRoot32BitConstants)
static void hkSetComputeRoot32BitConstantsLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                               UINT Num32BitValuesToSet, const void* pSrcData,
                                               UINT DestOffsetIn32BitValues)
{
    RecordRootConstants<Pipeline::Compute>(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                           DestOffsetIn32BitValues);
    SuppressRecordingScope suppress;
    s_SetComputeRoot32BitConstants.o_lateHook(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                              DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetComputeRoot32BitConstantLate, PFN_SetComputeRoot32BitConstant)
static void hkSetComputeRoot32BitConstantLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                              UINT SrcData, UINT DestOffsetIn32BitValues)
{
    RecordRootConstant<Pipeline::Compute>(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
    SuppressRecordingScope suppress;
    s_SetComputeRoot32BitConstant.o_lateHook(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetComputeRootConstantBufferViewLate, PFN_SetComputeRootConstantBufferView)
static void hkSetComputeRootConstantBufferViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                   D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Compute>(RootEntryType::CBV, commandList, RootParameterIndex, BufferLocation);
    SuppressRecordingScope suppress;
    s_SetComputeRootConstantBufferView.o_lateHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetComputeRootShaderResourceViewLate, PFN_SetComputeRootShaderResourceView)
static void hkSetComputeRootShaderResourceViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                   D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Compute>(RootEntryType::SRV, commandList, RootParameterIndex, BufferLocation);
    SuppressRecordingScope suppress;
    s_SetComputeRootShaderResourceView.o_lateHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetComputeRootUnorderedAccessViewLate, PFN_SetComputeRootUnorderedAccessView)
static void hkSetComputeRootUnorderedAccessViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Compute>(RootEntryType::UAV, commandList, RootParameterIndex, BufferLocation);
    SuppressRecordingScope suppress;
    s_SetComputeRootUnorderedAccessView.o_lateHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetGraphicsRootSignatureLate, PFN_SetGraphicsRootSignature)
static void hkSetGraphicsRootSignatureLate(ID3D12GraphicsCommandList* commandList, ID3D12RootSignature* pRootSignature)
{
    RecordRootSignature<Pipeline::Graphics>(commandList, pRootSignature);
    SuppressRecordingScope suppress;
    s_SetGraphicsRootSignature.o_lateHook(commandList, pRootSignature);
}

VALIDATE_HOOK(hkSetGraphicsRootDescriptorTableLate, PFN_SetGraphicsRootDescriptorTable)
static void hkSetGraphicsRootDescriptorTableLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                 D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
    RecordRootTable<Pipeline::Graphics>(commandList, RootParameterIndex, BaseDescriptor);
    SuppressRecordingScope suppress;
    s_SetGraphicsRootDescriptorTable.o_lateHook(commandList, RootParameterIndex, BaseDescriptor);
}

VALIDATE_HOOK(hkSetGraphicsRoot32BitConstantsLate, PFN_SetGraphicsRoot32BitConstants)
static void hkSetGraphicsRoot32BitConstantsLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                UINT Num32BitValuesToSet, const void* pSrcData,
                                                UINT DestOffsetIn32BitValues)
{
    RecordRootConstants<Pipeline::Graphics>(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                            DestOffsetIn32BitValues);
    SuppressRecordingScope suppress;
    s_SetGraphicsRoot32BitConstants.o_lateHook(commandList, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                                               DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetGraphicsRoot32BitConstantLate, PFN_SetGraphicsRoot32BitConstant)
static void hkSetGraphicsRoot32BitConstantLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                               UINT SrcData, UINT DestOffsetIn32BitValues)
{
    RecordRootConstant<Pipeline::Graphics>(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
    SuppressRecordingScope suppress;
    s_SetGraphicsRoot32BitConstant.o_lateHook(commandList, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}

VALIDATE_HOOK(hkSetGraphicsRootConstantBufferViewLate, PFN_SetGraphicsRootConstantBufferView)
static void hkSetGraphicsRootConstantBufferViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Graphics>(RootEntryType::CBV, commandList, RootParameterIndex, BufferLocation);
    SuppressRecordingScope suppress;
    s_SetGraphicsRootConstantBufferView.o_lateHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetGraphicsRootShaderResourceViewLate, PFN_SetGraphicsRootShaderResourceView)
static void hkSetGraphicsRootShaderResourceViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Graphics>(RootEntryType::SRV, commandList, RootParameterIndex, BufferLocation);
    SuppressRecordingScope suppress;
    s_SetGraphicsRootShaderResourceView.o_lateHook(commandList, RootParameterIndex, BufferLocation);
}

VALIDATE_HOOK(hkSetGraphicsRootUnorderedAccessViewLate, PFN_SetGraphicsRootUnorderedAccessView)
static void hkSetGraphicsRootUnorderedAccessViewLate(ID3D12GraphicsCommandList* commandList, UINT RootParameterIndex,
                                                     D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
    RecordRootView<Pipeline::Graphics>(RootEntryType::UAV, commandList, RootParameterIndex, BufferLocation);
    SuppressRecordingScope suppress;
    s_SetGraphicsRootUnorderedAccessView.o_lateHook(commandList, RootParameterIndex, BufferLocation);
}

// ---------------------------------------------------------------------------- Hook installation

template <typename F> static void ForEachCmdListHook(F&& f)
{
    f(s_Reset);
    f(s_Close);
    f(s_SetPipelineState);
    f(s_SetDescriptorHeaps);
    f(s_SetComputeRootSignature);
    f(s_SetGraphicsRootSignature);
    f(s_SetComputeRootDescriptorTable);
    f(s_SetGraphicsRootDescriptorTable);
    f(s_SetComputeRoot32BitConstant);
    f(s_SetGraphicsRoot32BitConstant);
    f(s_SetComputeRoot32BitConstants);
    f(s_SetGraphicsRoot32BitConstants);
    f(s_SetComputeRootConstantBufferView);
    f(s_SetGraphicsRootConstantBufferView);
    f(s_SetComputeRootShaderResourceView);
    f(s_SetGraphicsRootShaderResourceView);
    f(s_SetComputeRootUnorderedAccessView);
    f(s_SetGraphicsRootUnorderedAccessView);
}

static void LoadCmdListHooks(PVOID* vtable, bool late)
{
    auto load = [&](auto& hook, int index)
    {
        using T = std::remove_reference_t<decltype(hook.o_earlyHook)>;
        (late ? hook.o_lateHook : hook.o_earlyHook) = reinterpret_cast<T>(vtable[index]);
    };

    using namespace CmdListVTable;
    load(s_Reset, Reset);
    load(s_Close, Close);
    load(s_SetPipelineState, SetPipelineState);
    load(s_SetDescriptorHeaps, SetDescriptorHeaps);
    load(s_SetComputeRootSignature, SetComputeRootSignature);
    load(s_SetGraphicsRootSignature, SetGraphicsRootSignature);
    load(s_SetComputeRootDescriptorTable, SetComputeRootDescriptorTable);
    load(s_SetGraphicsRootDescriptorTable, SetGraphicsRootDescriptorTable);
    load(s_SetComputeRoot32BitConstant, SetComputeRoot32BitConstant);
    load(s_SetGraphicsRoot32BitConstant, SetGraphicsRoot32BitConstant);
    load(s_SetComputeRoot32BitConstants, SetComputeRoot32BitConstants);
    load(s_SetGraphicsRoot32BitConstants, SetGraphicsRoot32BitConstants);
    load(s_SetComputeRootConstantBufferView, SetComputeRootConstantBufferView);
    load(s_SetGraphicsRootConstantBufferView, SetGraphicsRootConstantBufferView);
    load(s_SetComputeRootShaderResourceView, SetComputeRootShaderResourceView);
    load(s_SetGraphicsRootShaderResourceView, SetGraphicsRootShaderResourceView);
    load(s_SetComputeRootUnorderedAccessView, SetComputeRootUnorderedAccessView);
    load(s_SetGraphicsRootUnorderedAccessView, SetGraphicsRootUnorderedAccessView);
}

template <typename T, typename D> static void AttachIf(bool condition, T& target, D detour)
{
    if (condition && target != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&target), reinterpret_cast<PVOID>(detour));
}

struct CmdListHookConfig
{
    bool restoreCompute;
    bool restoreGraphics;
    bool extended;
    bool hookDescriptorHeaps;

    static CmdListHookConfig Get()
    {
        auto config = Config::Instance();
        CmdListHookConfig c {};
        c.restoreCompute = config->RestoreComputeSignature.value_or_default();
        c.restoreGraphics = config->RestoreGraphicSignature.value_or_default();
        c.extended = config->ExtendedStateRestore.value_or_default();
        c.hookDescriptorHeaps = c.extended || (config->FGHudfixPersistentBindings.value_or_default() &&
                                               State::Instance().activeFgInput == FGInput::Upscaler);
        return c;
    }
};

void D3D12Hooks::HookToCommandListLate(ID3D12GraphicsCommandList* commandList)
{
    if (commandList == nullptr || s_lateHookAttemptComplete.load(std::memory_order_acquire))
        return;

    std::lock_guard<std::mutex> lock(s_lateHookMutex);

    // Only try once, a failing transaction shouldn't be retried every frame
    if (s_lateHooksInstalled)
        return;

    s_lateHooksInstalled = true;

    LoadCmdListHooks(*(PVOID**) commandList, true);

    const auto c = CmdListHookConfig::Get();
    const bool computeArgs = c.extended && c.restoreCompute;
    const bool graphicsArgs = c.extended && c.restoreGraphics;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    // Common
    AttachIf(c.restoreCompute || c.restoreGraphics, s_Reset.o_lateHook, hkResetLate);
    AttachIf(c.restoreCompute || c.restoreGraphics, s_Close.o_lateHook, hkCloseLate);
    AttachIf(c.extended, s_SetPipelineState.o_lateHook, hkSetPipelineStateLate);
    AttachIf(c.hookDescriptorHeaps, s_SetDescriptorHeaps.o_lateHook, hkSetDescriptorHeapsLate);

    // Compute
    AttachIf(c.restoreCompute, s_SetComputeRootSignature.o_lateHook, hkSetComputeRootSignatureLate);
    AttachIf(computeArgs, s_SetComputeRootDescriptorTable.o_lateHook, hkSetComputeRootDescriptorTableLate);
    AttachIf(computeArgs, s_SetComputeRoot32BitConstant.o_lateHook, hkSetComputeRoot32BitConstantLate);
    AttachIf(computeArgs, s_SetComputeRoot32BitConstants.o_lateHook, hkSetComputeRoot32BitConstantsLate);
    AttachIf(computeArgs, s_SetComputeRootConstantBufferView.o_lateHook, hkSetComputeRootConstantBufferViewLate);
    AttachIf(computeArgs, s_SetComputeRootShaderResourceView.o_lateHook, hkSetComputeRootShaderResourceViewLate);
    AttachIf(computeArgs, s_SetComputeRootUnorderedAccessView.o_lateHook, hkSetComputeRootUnorderedAccessViewLate);

    // Graphics
    AttachIf(c.restoreGraphics, s_SetGraphicsRootSignature.o_lateHook, hkSetGraphicsRootSignatureLate);
    AttachIf(graphicsArgs, s_SetGraphicsRootDescriptorTable.o_lateHook, hkSetGraphicsRootDescriptorTableLate);
    AttachIf(graphicsArgs, s_SetGraphicsRoot32BitConstant.o_lateHook, hkSetGraphicsRoot32BitConstantLate);
    AttachIf(graphicsArgs, s_SetGraphicsRoot32BitConstants.o_lateHook, hkSetGraphicsRoot32BitConstantsLate);
    AttachIf(graphicsArgs, s_SetGraphicsRootConstantBufferView.o_lateHook, hkSetGraphicsRootConstantBufferViewLate);
    AttachIf(graphicsArgs, s_SetGraphicsRootShaderResourceView.o_lateHook, hkSetGraphicsRootShaderResourceViewLate);
    AttachIf(graphicsArgs, s_SetGraphicsRootUnorderedAccessView.o_lateHook, hkSetGraphicsRootUnorderedAccessViewLate);

    if (DetourTransactionCommit() == NO_ERROR)
    {
        LOG_DEBUG("Hooked command list functions Late");
    }
    else
    {
        ForEachCmdListHook([](auto& hook) { hook.o_lateHook = nullptr; });
        LOG_WARN("Hooking command list functions Late failed");
    }
    s_lateHookAttemptComplete.store(true, std::memory_order_release);
}

static void HookToCommandList(ID3D12Device* InDevice)
{
    if (s_SetComputeRootSignature.o_earlyHook != nullptr || s_SetGraphicsRootSignature.o_earlyHook != nullptr)
        return;

    ID3D12GraphicsCommandList* commandList = nullptr;
    ID3D12CommandAllocator* commandAllocator = nullptr;

    if (InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocator)) != S_OK)
        return;

    if (InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandAllocator, nullptr,
                                    IID_PPV_ARGS(&commandList)) == S_OK)
    {
        LoadCmdListHooks(*(PVOID**) commandList, false);

        const auto c = CmdListHookConfig::Get();
        const bool computeArgs = c.extended && c.restoreCompute;
        const bool graphicsArgs = c.extended && c.restoreGraphics;

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());

        // Common
        AttachIf(c.restoreCompute || c.restoreGraphics, s_Reset.o_earlyHook, hkReset);
        AttachIf(c.restoreCompute || c.restoreGraphics, s_Close.o_earlyHook, hkClose);
        AttachIf(c.extended, s_SetPipelineState.o_earlyHook, hkSetPipelineState);
        AttachIf(c.hookDescriptorHeaps, s_SetDescriptorHeaps.o_earlyHook, hkSetDescriptorHeaps);

        // Signatures are always hooked, ResTrack uses them too
        AttachIf(true, s_SetComputeRootSignature.o_earlyHook, hkSetComputeRootSignature);
        AttachIf(true, s_SetGraphicsRootSignature.o_earlyHook, hkSetGraphicsRootSignature);

        // Compute
        AttachIf(computeArgs, s_SetComputeRootDescriptorTable.o_earlyHook, hkSetComputeRootDescriptorTable);
        AttachIf(computeArgs, s_SetComputeRoot32BitConstant.o_earlyHook, hkSetComputeRoot32BitConstant);
        AttachIf(computeArgs, s_SetComputeRoot32BitConstants.o_earlyHook, hkSetComputeRoot32BitConstants);
        AttachIf(computeArgs, s_SetComputeRootConstantBufferView.o_earlyHook, hkSetComputeRootConstantBufferView);
        AttachIf(computeArgs, s_SetComputeRootShaderResourceView.o_earlyHook, hkSetComputeRootShaderResourceView);
        AttachIf(computeArgs, s_SetComputeRootUnorderedAccessView.o_earlyHook, hkSetComputeRootUnorderedAccessView);

        // Graphics
        AttachIf(graphicsArgs, s_SetGraphicsRootDescriptorTable.o_earlyHook, hkSetGraphicsRootDescriptorTable);
        AttachIf(graphicsArgs, s_SetGraphicsRoot32BitConstant.o_earlyHook, hkSetGraphicsRoot32BitConstant);
        AttachIf(graphicsArgs, s_SetGraphicsRoot32BitConstants.o_earlyHook, hkSetGraphicsRoot32BitConstants);
        AttachIf(graphicsArgs, s_SetGraphicsRootConstantBufferView.o_earlyHook, hkSetGraphicsRootConstantBufferView);
        AttachIf(graphicsArgs, s_SetGraphicsRootShaderResourceView.o_earlyHook, hkSetGraphicsRootShaderResourceView);
        AttachIf(graphicsArgs, s_SetGraphicsRootUnorderedAccessView.o_earlyHook, hkSetGraphicsRootUnorderedAccessView);

        if (DetourTransactionCommit() == NO_ERROR)
        {
            LOG_DEBUG("Hooked command list functions");
        }
        else
        {
            ForEachCmdListHook([](auto& hook) { hook.o_earlyHook = nullptr; });
            LOG_WARN("Hooking command list functions failed");
        }

        commandList->Close();
        commandList->Release();
    }

    commandAllocator->Reset();
    commandAllocator->Release();
}

// ---------------------------------------------------------------------------- Restore

static bool RestoreDescriptorHeaps(ID3D12GraphicsCommandList* cmdList, const CommandListState& state)
{
    if (state.numDescriptorHeaps == 0 || state.descriptorHeaps[0] == nullptr)
        return false;

    auto hook = s_SetDescriptorHeaps.GetHook();
    if (hook == nullptr)
    {
        LOG_ERROR("Couldn't restore DescriptorHeaps, no original SetDescriptorHeaps");
        return false;
    }

    ID3D12DescriptorHeap* heaps[kMaxDescriptorHeaps] = { state.descriptorHeaps[0], state.descriptorHeaps[1] };
    hook(cmdList, state.numDescriptorHeaps, heaps);
    return true;
}

static bool RestorePipelineState(ID3D12GraphicsCommandList* cmdList, const CommandListState& state)
{
    if (state.pipelineState == nullptr)
        return false;

    auto hook = s_SetPipelineState.GetHook();
    if (hook == nullptr)
    {
        LOG_ERROR("Couldn't restore PipelineState, no original SetPipelineState");
        return false;
    }

    hook(cmdList, state.pipelineState);
    return true;
}

template <Pipeline P>
static void RestoreBindings(ID3D12GraphicsCommandList* cmdList, const RootBindings& bindings, bool extended)
{
    using T = PipelineTraits<P>;

    auto setSignature = T::Signature().GetHook();
    if (setSignature == nullptr)
    {
        LOG_ERROR("Couldn't restore {} RootSignature, no original Set{}RootSignature", T::Name, T::Name);
        return;
    }

    LOG_TRACE("Restore {}RootSig: {:X}, for CmdList: {:X}", T::Name, (UINT64) bindings.signature, (UINT64) cmdList);
    setSignature(cmdList, bindings.signature);

    if (!extended)
        return;

    if (bindings.layout == nullptr)
    {
        LOG_DEBUG("{}RootSig {:X} layout unknown (created before hooks?), restoring recorded args only", T::Name,
                  (UINT64) bindings.signature);
    }

    for (UINT i = 0; i < static_cast<UINT>(bindings.activeArgs); ++i)
    {
        const auto& arg = bindings.args[i];
        if (arg.generation != bindings.generation)
            continue;

        switch (arg.type)
        {
        case RootEntryType::Table:
            if (auto hook = T::Table().GetHook())
                hook(cmdList, i, arg.table);
            else
                LOG_ERROR("Couldn't restore {} root table {}, no original function", T::Name, i);
            break;

        case RootEntryType::Constants:
            if (auto hook = T::Constants().GetHook())
            {
                // Restore each contiguous run of DWORDs the game actually set
                if (arg.constantsSlot >= bindings.constantValues.size())
                    break;
                const auto& values = bindings.constantValues[arg.constantsSlot];
                auto mask = arg.constantsMask;
                while (mask)
                {
                    const UINT start = static_cast<UINT>(std::countr_zero(mask));
                    const UINT count = static_cast<UINT>(std::countr_one(mask >> start));
                    hook(cmdList, i, count, &values[start], start);
                    if (start + count == 64)
                        break;
                    mask &= UINT64_MAX << (start + count);
                }
            }
            else
            {
                LOG_ERROR("Couldn't restore {} root constants {}, no original function", T::Name, i);
            }
            break;

        case RootEntryType::CBV:
            if (auto hook = T::CBV().GetHook())
                hook(cmdList, i, arg.buffer);
            else
                LOG_ERROR("Couldn't restore {} root CBV {}, no original function", T::Name, i);
            break;

        case RootEntryType::SRV:
            if (auto hook = T::SRV().GetHook())
                hook(cmdList, i, arg.buffer);
            else
                LOG_ERROR("Couldn't restore {} root SRV {}, no original function", T::Name, i);
            break;

        case RootEntryType::UAV:
            if (auto hook = T::UAV().GetHook())
                hook(cmdList, i, arg.buffer);
            else
                LOG_ERROR("Couldn't restore {} root UAV {}, no original function", T::Name, i);
            break;

        case RootEntryType::Invalid:
            // Nothing was bound to this slot since the signature was set. That's legal in D3D12 (engines often
            // use one big shared root signature and only bind what the current shader reads), and leaving the
            // slot untouched reproduces the game's state exactly, so this isn't an error.
            if (bindings.layout != nullptr && i < bindings.layout->params.size())
            {
                LOG_TRACE("{} root index: {} ({}) unbound by game for CmdList: {:X}, skipping", T::Name, i,
                          magic_enum::enum_name(bindings.layout->params[i].type), (UINT64) cmdList);
            }
            else
            {
                LOG_TRACE("{} root index: {} unbound by game for CmdList: {:X}, skipping", T::Name, i,
                          (UINT64) cmdList);
            }
            break;
        }
    }
}

void D3D12Hooks::SetRootSignatureTracking(bool enable) { t_upscalerActive = !enable; }

bool D3D12Hooks::CanRestoreRootSignature(ID3D12GraphicsCommandList* cmdList)
{
    auto* state = GetCmdListState(cmdList, false);
    return state != nullptr && (state->compute.signature != nullptr || state->graphics.signature != nullptr);
}

void D3D12Hooks::RestoreRoot(ID3D12GraphicsCommandList* cmdList)
{
    auto config = Config::Instance();
    const bool restoreCompute = config->RestoreComputeSignature.value_or_default();
    const bool restoreGraphics = config->RestoreGraphicSignature.value_or_default();

    if (!restoreCompute && !restoreGraphics)
        return;

    auto* state = GetCmdListState(cmdList, false);

    if (state == nullptr)
    {
        LOG_TRACE("Can't restore Root Signature for CmdList: {:X}", (UINT64) cmdList);
        return;
    }

    // Heaps and PSO are restored even when no root signature was set
    const bool hasCompute = restoreCompute && state->compute.signature != nullptr;
    const bool hasGraphics = restoreGraphics && state->graphics.signature != nullptr;

    // Restore calls must not be recorded (and must not take locks if they hit a chained hook)
    SuppressRecordingScope suppress;

    const bool extended = config->ExtendedStateRestore.value_or_default();

    // Heaps must be set before descriptor tables
    if (extended)
    {
        if (RestoreDescriptorHeaps(cmdList, *state))
            LOG_TRACE("Restored DescriptorHeaps for CmdList: {:X}", (UINT64) cmdList);
        else
            LOG_TRACE("Can't restore DescriptorHeaps for CmdList: {:X}", (UINT64) cmdList);
    }

    if (hasCompute)
        RestoreBindings<Pipeline::Compute>(cmdList, state->compute, extended);

    if (hasGraphics)
        RestoreBindings<Pipeline::Graphics>(cmdList, state->graphics, extended);

    if (extended)
    {
        if (RestorePipelineState(cmdList, *state))
            LOG_TRACE("Restored PipelineState for CmdList: {:X}", (UINT64) cmdList);
        else
            LOG_TRACE("Can't restore PipelineState for CmdList: {:X}", (UINT64) cmdList);
    }
}

// ============================================================================================
// Device hooks
// ============================================================================================

// Intel Atomic Extension
struct UE_D3D12_RESOURCE_DESC
{
    D3D12_RESOURCE_DIMENSION Dimension;
    UINT64 Alignment;
    UINT64 Width;
    UINT Height;
    UINT16 DepthOrArraySize;
    UINT16 MipLevels;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    D3D12_TEXTURE_LAYOUT Layout;
    D3D12_RESOURCE_FLAGS Flags;

    // UE Part
    uint8_t PixelFormat { 0 };
    uint8_t UAVPixelFormat { 0 };
    bool bRequires64BitAtomicSupport : 1 = false;
    bool bReservedResource : 1 = false;
    bool bBackBuffer : 1 = false;
    bool bExternal : 1 = false;
};

static ID3D12Device* _intelD3D12Device = nullptr;
static ULONG _intelD3D12DeviceRefTarget = 0;
static bool _skipCommitedResource = false;
static bool _skipGetResourceAllocationInfo = false;

#ifdef ENABLE_DEBUG_LAYER_DX12
static ID3D12Debug3* debugController = nullptr;
static ID3D12InfoQueue* infoQueue = nullptr;
static ID3D12InfoQueue1* infoQueue1 = nullptr;

static void CALLBACK D3D12DebugCallback(D3D12_MESSAGE_CATEGORY Category, D3D12_MESSAGE_SEVERITY Severity,
                                        D3D12_MESSAGE_ID ID, LPCSTR pDescription, void* pContext)
{
    LOG_DEBUG("[{}] [{}] [{}]: {}", magic_enum::enum_name(Category), magic_enum::enum_name(Severity),
              magic_enum::enum_name(ID), pDescription);
}
#endif

static void HookToDevice(ID3D12Device* InDevice);
static void UnhookDevice();
static void HookD3D12DeviceRelease(ID3D12Device* device);
static PFN_Release OriginalD3D12DeviceRelease(IUnknown* device);

VALIDATE_HOOK(hkD3D12CreateDevice, D3d12Proxy::PFN_D3D12CreateDevice)
static HRESULT hkD3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid,
                                   void** ppDevice)
{
    LOG_DEBUG("Adapter: {:X}, Level: {:X}, Caller: {}", (size_t) pAdapter, (UINT) MinimumFeatureLevel,
              Util::WhoIsTheCaller(_ReturnAddress()));

    Util::EnableD3D12FaultDiagnostics();

    RunAgilityUpgradeOnce();

#ifdef ENABLE_DEBUG_LAYER_DX12
    LOG_WARN("Debug layers active!");
    if (debugController == nullptr && D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)) == S_OK)
    {
        debugController->EnableDebugLayer();

#ifdef ENABLE_GPU_VALIDATION
        LOG_WARN("GPU Based Validation active!");
        debugController->SetEnableGPUBasedValidation(TRUE);
#endif

        debugController->Release();
    }
#endif
    IdentifyGpu::updateD3d12Capabilities(o_D3D12CreateDevice);

    DXGI_ADAPTER_DESC desc {};
    std::wstring szName;
    bool nonPrimaryGpu = false;
    if (pAdapter != nullptr && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        ScopedSkipSpoofingThread skipSpoofingThread {};

        if (((IDXGIAdapter*) pAdapter)->GetDesc(&desc) == S_OK)
        {
            szName = desc.Description;
            LOG_INFO("Adapter Desc: {}", wstring_to_string(szName));

            auto primaryGpu = IdentifyGpu::getPrimaryGpu();
            if (primaryGpu.vendorId != VendorId::Invalid && !IsEqualLUID(desc.AdapterLuid, primaryGpu.luid))
            {
                LOG_WARN("D3D12Device created with non-primary GPU");
                nonPrimaryGpu = true;
            }
        }
    }

    auto minLevel = MinimumFeatureLevel;
    if (Config::Instance()->SpoofFeatureLevel.value_or_default() && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        LOG_INFO("Forcing feature level 0xb000 for new device");
        minLevel = D3D_FEATURE_LEVEL_11_0;
    }

    if (ppDevice == nullptr)
    {
        LOG_TRACE("ppDevice is nullptr");

        _creatingD3D12Device = true;
        ScopedCreatingD3DDevice skipCreatingD3DDevice {};
        auto result = o_D3D12CreateDevice(pAdapter, minLevel, riid, ppDevice);
        _creatingD3D12Device = false;

        return result;
    }

    HRESULT result;
    _creatingD3D12Device = true;
    {
        std::scoped_lock probeLock(IdentifyGpu::probeDeviceMutex);

        if (desc.VendorId == VendorId::Intel)
        {
            ScopedSkipSpoofingThread skipSpoofingThread {};
            result = o_D3D12CreateDevice(pAdapter, minLevel, riid, ppDevice);
        }
        else
        {
            ScopedCreatingD3DDevice skipCreatingD3DDevice {};
            result = o_D3D12CreateDevice(pAdapter, minLevel, riid, ppDevice);
        }
    }
    _creatingD3D12Device = false;

    LOG_DEBUG("o_D3D12CreateDevice result: {:X}", (UINT) result);

    // Devices created while detecting GPUs are probes, not the game's
    const bool detectingGpus = IdentifyGpu::isDetecting();
    if (detectingGpus)
        LOG_DEBUG("Device created during GPU detection, not tracking it");

    if (result == S_OK && ppDevice != nullptr && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE && !nonPrimaryGpu &&
        !detectingGpus)
    {
        // Becomes current with the game's swapchain, devices of mods are only hooked
        LOG_DEBUG("Device created: {0:X}", (size_t) *ppDevice);

        if (desc.VendorId == VendorId::Intel && Config::Instance()->UESpoofIntelAtomics64.value_or_default())
        {
            IGDExtProxy::EnableAtomicSupport((ID3D12Device*) *ppDevice);
            _intelD3D12Device = (ID3D12Device*) *ppDevice;
            _intelD3D12DeviceRefTarget = _intelD3D12Device->AddRef();

            if (auto original = OriginalD3D12DeviceRelease(_intelD3D12Device))
                original(_intelD3D12Device);
            else
                _intelD3D12Device->Release();
        }

        // if (Config::Instance()->UESpoofIntelAtomics64.value_or_default())
        //     UnhookDevice();

        if (State::Instance().gameQuirks & GameQuirk::CreateSLOnThe2ndDevice)
        {
            static void* lastDevice = nullptr;

            if (lastDevice && lastDevice != *ppDevice && StreamlineProxy::IsD3D12Inited() &&
                StreamlineProxy::SetD3D12Device(*ppDevice, true) == sl::Result::eOk)
            {
                auto reflexConst = sl::ReflexOptions {};
                reflexConst.mode = sl::ReflexMode::eLowLatency;
                reflexConst.useMarkersToOptimize = false;

                ScopedOptiScalerReflex optiScalerCall {};
                auto result = StreamlineProxy::ReflexSetOptions()(reflexConst);
                LOG_TRACE("ReflexSetOptions");
            }

            lastDevice = *ppDevice;
        }

        HookToDevice((ID3D12Device*) *ppDevice);
        _d3d12Captured = true;

        State::Instance().AddD3D12Device((ID3D12Device*) *ppDevice);
        HookD3D12DeviceRelease((ID3D12Device*) *ppDevice);

#ifdef ENABLE_DEBUG_LAYER_DX12
        if (infoQueue != nullptr)
            infoQueue->Release();

        if (infoQueue1 != nullptr)
            infoQueue1->Release();

        if (((ID3D12Device*) *ppDevice)->QueryInterface(IID_PPV_ARGS(&infoQueue)) == S_OK)
        {
            LOG_DEBUG("infoQueue accuired");

            infoQueue->ClearRetrievalFilter();
            infoQueue->SetMuteDebugOutput(false);

            HRESULT res;
            res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
            // res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
            // res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, TRUE);

            if (infoQueue->QueryInterface(IID_PPV_ARGS(&infoQueue1)) == S_OK && infoQueue1 != nullptr)
            {
                LOG_DEBUG("infoQueue1 accuired, registering MessageCallback");
                res = infoQueue1->RegisterMessageCallback(D3D12DebugCallback, D3D12_MESSAGE_CALLBACK_FLAG_NONE, NULL,
                                                          NULL);
            }
        }
#endif
    }

    LOG_DEBUG("final result: {:X}", (UINT) result);
    return result;
}

VALIDATE_HOOK(hkCreateDevice, PFN_CreateDevice)
static HRESULT hkCreateDevice(ID3D12DeviceFactory* pFactory, IUnknown* pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel,
                              REFIID riid, void** ppDevice)
{
    LOG_DEBUG("Adapter: {:X}, Level: {:X}, Caller: {}", (size_t) pAdapter, (UINT) MinimumFeatureLevel,
              Util::WhoIsTheCaller(_ReturnAddress()));

    if (_creatingD3D12Device)
    {
        LOG_DEBUG("Calling from hkD3D12CreateDevice, calling original CreateDevice");
        return o_CreateDevice(pFactory, pAdapter, MinimumFeatureLevel, riid, ppDevice);
    }

    Util::EnableD3D12FaultDiagnostics();

#ifdef ENABLE_DEBUG_LAYER_DX12
    LOG_WARN("Debug layers active!");
    if (debugController == nullptr && D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)) == S_OK)
    {
        debugController->EnableDebugLayer();

#ifdef ENABLE_GPU_VALIDATION
        LOG_WARN("GPU Based Validation active!");
        debugController->SetEnableGPUBasedValidation(TRUE);
#endif

        debugController->Release();
    }
#endif

    DXGI_ADAPTER_DESC desc {};
    std::wstring szName;
    if (pAdapter != nullptr && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        ScopedSkipSpoofingThread skipSpoofingThread {};

        if (((IDXGIAdapter*) pAdapter)->GetDesc(&desc) == S_OK)
        {
            szName = desc.Description;
            LOG_INFO("Adapter Desc: {}", wstring_to_string(szName));

            auto primaryGpu = IdentifyGpu::getPrimaryGpu();
            if (primaryGpu.vendorId != VendorId::Invalid && !IsEqualLUID(desc.AdapterLuid, primaryGpu.luid))
                LOG_WARN("D3D12Device created with non-primary GPU");
        }
    }

    auto minLevel = MinimumFeatureLevel;
    if (Config::Instance()->SpoofFeatureLevel.value_or_default() && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        LOG_INFO("Forcing feature level 0xb000 for new device");
        minLevel = D3D_FEATURE_LEVEL_11_0;
    }

    if (ppDevice == nullptr)
    {
        LOG_ERROR("ppDevice is nullptr");
        ScopedCreatingD3DDevice skipCreatingD3DDevice {};
        return o_CreateDevice(pFactory, pAdapter, minLevel, riid, ppDevice);
    }

    HRESULT result;
    {
        std::scoped_lock probeLock(IdentifyGpu::probeDeviceMutex);

        if (desc.VendorId == VendorId::Intel)
        {
            ScopedSkipSpoofingThread skipSpoofingThread {};
            ScopedCreatingD3DDevice skipCreatingD3DDevice {};
            result = o_CreateDevice(pFactory, pAdapter, minLevel, riid, ppDevice);
        }
        else
        {
            ScopedCreatingD3DDevice skipCreatingD3DDevice {};
            result = o_CreateDevice(pFactory, pAdapter, minLevel, riid, ppDevice);
        }
    }

    LOG_DEBUG("o_D3D12CreateDevice result: {:X}", (UINT) result);

    if (result == S_OK && ppDevice != nullptr && MinimumFeatureLevel != D3D_FEATURE_LEVEL_1_0_CORE)
    {
        // Becomes current with the game's swapchain, devices of mods are only hooked
        LOG_DEBUG("Device created: {0:X}", (size_t) *ppDevice);

        if (desc.VendorId == VendorId::Intel && Config::Instance()->UESpoofIntelAtomics64.value_or_default())
        {
            IGDExtProxy::EnableAtomicSupport((ID3D12Device*) *ppDevice);
            _intelD3D12Device = (ID3D12Device*) *ppDevice;
            _intelD3D12DeviceRefTarget = _intelD3D12Device->AddRef();

            if (auto original = OriginalD3D12DeviceRelease(_intelD3D12Device))
                original(_intelD3D12Device);
            else
                _intelD3D12Device->Release();
        }

        HookToDevice((ID3D12Device*) *ppDevice);
        _d3d12Captured = true;

        State::Instance().AddD3D12Device((ID3D12Device*) *ppDevice);
        HookD3D12DeviceRelease((ID3D12Device*) *ppDevice);

#ifdef ENABLE_DEBUG_LAYER_DX12
        if (infoQueue != nullptr)
            infoQueue->Release();

        if (infoQueue1 != nullptr)
            infoQueue1->Release();

        if (((ID3D12Device*) *ppDevice)->QueryInterface(IID_PPV_ARGS(&infoQueue)) == S_OK)
        {
            LOG_DEBUG("infoQueue accuired");

            infoQueue->ClearRetrievalFilter();
            infoQueue->SetMuteDebugOutput(false);

            HRESULT res;
            res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
            // res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
            // res = infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, TRUE);

            if (infoQueue->QueryInterface(IID_PPV_ARGS(&infoQueue1)) == S_OK && infoQueue1 != nullptr)
            {
                LOG_DEBUG("infoQueue1 accuired, registering MessageCallback");
                res = infoQueue1->RegisterMessageCallback(D3D12DebugCallback, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS,
                                                          NULL, NULL);
            }
        }
#endif
    }

    LOG_DEBUG("final result: {:X}", (UINT) result);
    return result;
}

VALIDATE_HOOK(hkD3D12SerializeRootSignature, D3d12Proxy::PFN_D3D12SerializeRootSignature)
static HRESULT hkD3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* pRootSignature,
                                             D3D_ROOT_SIGNATURE_VERSION Version, ID3DBlob** ppBlob,
                                             ID3DBlob** ppErrorBlob)
{
    // Sampler overrides are applied when the root signature is created, applying them here too doubles the bias
    return o_D3D12SerializeRootSignature(pRootSignature, Version, ppBlob, ppErrorBlob);
}

VALIDATE_HOOK(hkD3D12SerializeVersionedRootSignature, D3d12Proxy::PFN_D3D12SerializeVersionedRootSignature)
static HRESULT hkD3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* pRootSignature,
                                                      ID3DBlob** ppBlob, ID3DBlob** ppErrorBlob)
{
    // Sampler overrides are applied when the root signature is created, applying them here too doubles the bias
    return o_D3D12SerializeVersionedRootSignature(pRootSignature, ppBlob, ppErrorBlob);
}

static ULONG D3D12DeviceRelease(IUnknown* device, PFN_Release original)
{
    if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && device == _intelD3D12Device)
    {
        auto refCount = device->AddRef();

        if (refCount == _intelD3D12DeviceRefTarget)
        {
            LOG_INFO("Destroying IGDExt context!");
            _intelD3D12Device = nullptr;
            IGDExtProxy::DestroyContext();
        }

        original(device);
    }

    if (State::Instance().currentD3D12Device == device)
    {
        device->AddRef();
        auto refCount = original(device);

        if (refCount == 1)
        {
            LOG_DEBUG("Set State::Instance().currentD3D12Device = nullptr, was: {:X}", (size_t) device);
            State::Instance().currentD3D12Device = nullptr;
        }
    }

    auto result = original(device);

    if (result == 0)
    {
        State::Instance().RemoveD3D12Device(device);
        ReflexHooks::deviceDestroyed(device);
        FSR2Dx12DeviceDestroyed(device);
        FSR3Dx12DeviceDestroyed(device);
        NVNGXDx12DeviceDestroyed(device);
        FfxApiDx12DeviceDestroyed(device);
        FfxApiExeDx12DeviceDestroyed(device);
        XeSSDx12DeviceDestroyed(device);
    }

    return result;
}

template <size_t I> static ULONG hkD3D12DeviceRelease(IUnknown* device)
{
    return D3D12DeviceRelease(device, o_D3D12DeviceRelease[I]);
}
VALIDATE_MEMBER_HOOK(hkD3D12DeviceRelease<0>, PFN_Release)

static constexpr PFN_Release hkD3D12DeviceReleases[] = { hkD3D12DeviceRelease<0>, hkD3D12DeviceRelease<1>,
                                                         hkD3D12DeviceRelease<2>, hkD3D12DeviceRelease<3> };

// Hooks the Release of the device's class once
static void HookD3D12DeviceRelease(ID3D12Device* device)
{
    auto target = (*(PVOID**) device)[2];

    std::scoped_lock lock(_d3d12DeviceReleaseMutex);

    for (size_t i = 0; i < std::size(_d3d12DeviceReleaseTargets); i++)
    {
        if (_d3d12DeviceReleaseTargets[i] == target)
            return;

        if (_d3d12DeviceReleaseTargets[i] != nullptr)
            continue;

        _d3d12DeviceReleaseTargets[i] = target;
        o_D3D12DeviceRelease[i] = (PFN_Release) target;

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&(PVOID&) o_D3D12DeviceRelease[i], (PVOID) hkD3D12DeviceReleases[i]);

        auto detourResult = DetourTransactionCommit();
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to detour ID3D12Device::Release, error: {:X}", detourResult);
            o_D3D12DeviceRelease[i] = nullptr;
            _d3d12DeviceReleaseTargets[i] = nullptr;
        }

        return;
    }

    LOG_WARN("No free slot to hook ID3D12Device::Release of {:X}", (size_t) device);
}

// nullptr when the Release of the device's class is not hooked
static PFN_Release OriginalD3D12DeviceRelease(IUnknown* device)
{
    auto target = (*(PVOID**) device)[2];

    std::scoped_lock lock(_d3d12DeviceReleaseMutex);

    for (size_t i = 0; i < std::size(_d3d12DeviceReleaseTargets); i++)
    {
        if (_d3d12DeviceReleaseTargets[i] == target)
            return o_D3D12DeviceRelease[i];
    }

    return nullptr;
}

static void UnhookD3D12DeviceRelease()
{
    std::scoped_lock lock(_d3d12DeviceReleaseMutex);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    for (size_t i = 0; i < std::size(o_D3D12DeviceRelease); i++)
    {
        if (o_D3D12DeviceRelease[i] != nullptr)
            DetourDetach(&(PVOID&) o_D3D12DeviceRelease[i], (PVOID) hkD3D12DeviceReleases[i]);
    }

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to unhook ID3D12Device::Release, error: {:X}", detourResult);
        return;
    }

    for (size_t i = 0; i < std::size(o_D3D12DeviceRelease); i++)
    {
        o_D3D12DeviceRelease[i] = nullptr;
        _d3d12DeviceReleaseTargets[i] = nullptr;
    }
}

VALIDATE_HOOK(hkCheckFeatureSupport, PFN_CheckFeatureSupport)
static HRESULT hkCheckFeatureSupport(ID3D12Device* device, D3D12_FEATURE Feature, void* pFeatureSupportData,
                                     UINT FeatureSupportDataSize)
{
    auto result = o_CheckFeatureSupport(device, Feature, pFeatureSupportData, FeatureSupportDataSize);

    if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && Feature == D3D12_FEATURE_D3D12_OPTIONS9 &&
        device == _intelD3D12Device)
    {
        auto featureSupport = (D3D12_FEATURE_DATA_D3D12_OPTIONS9*) pFeatureSupportData;
        LOG_INFO("Spoofing AtomicInt64OnTypedResourceSupported {} -> 1",
                 featureSupport->AtomicInt64OnTypedResourceSupported);

        featureSupport->AtomicInt64OnTypedResourceSupported = 1;
    }

    return result;
}


namespace
{
// Resource Intelligence Tracker: estimates live allocation bytes, not physical residency.
// Fixed buckets, bounded registrations, no ownership of GPU resources.
constexpr uint64_t RitMinBytes = 256ull * 1024;
constexpr uint32_t RitMaxRecords = 16384;
constexpr size_t RitSources = 6, RitKinds = 5, RitHeaps = 3;
constexpr const char* RitSourceNames[RitSources] = { "game", "fsr", "xefg", "opti", "runtime", "other" };
constexpr const char* RitKindNames[RitKinds] = { "texture", "rt_depth", "uav_texture", "buffer", "explicit_heap" };
constexpr const char* RitHeapNames[RitHeaps] = { "default", "upload_readback", "custom_other" };

struct RitBucket
{
    std::atomic<uint64_t> liveBytes { 0 }, createdBytes { 0 }, destroyedBytes { 0 };
    std::atomic<uint64_t> liveCount { 0 }, createdCount { 0 }, destroyedCount { 0 };
};
struct RitRecord
{
    RitBucket* bucket;
    uint64_t bytes;
};
RitBucket ritBuckets[RitSources][RitKinds][RitHeaps];
std::atomic<uint32_t> ritRecords { 0 };
std::atomic<uint64_t> ritObserved { 0 }, ritSmall { 0 }, ritUnknown { 0 }, ritFailed { 0 }, ritCapped { 0 };
std::atomic<uint64_t> ritLastReport { 0 };
thread_local unsigned ritCreateDepth = 0;

// Observation only: API request duration is not GPU residency or completion.
struct ResidencyStats
{
    std::atomic<uint64_t> calls { 0 }, objects { 0 }, failures { 0 }, ticks { 0 }, maxTicks { 0 };
};
ResidencyStats residencyStats[3];
thread_local unsigned residencyDepth = 0;
struct ResidencyScope
{
    bool outer = residencyDepth++ == 0;
    LARGE_INTEGER start {};
    ResidencyScope()
    {
        if (outer)
            QueryPerformanceCounter(&start);
    }
    ~ResidencyScope() { --residencyDepth; }
    void Record(size_t kind, UINT count, HRESULT hr) const
    {
        if (!outer)
            return;
        LARGE_INTEGER end {};
        QueryPerformanceCounter(&end);
        const auto elapsed = static_cast<uint64_t>(end.QuadPart - start.QuadPart);
        auto& stats = residencyStats[kind];
        stats.calls.fetch_add(1, std::memory_order_relaxed);
        stats.objects.fetch_add(count, std::memory_order_relaxed);
        if (FAILED(hr))
            stats.failures.fetch_add(1, std::memory_order_relaxed);
        stats.ticks.fetch_add(elapsed, std::memory_order_relaxed);
        auto peak = stats.maxTicks.load(std::memory_order_relaxed);
        while (elapsed > peak &&
               !stats.maxTicks.compare_exchange_weak(peak, elapsed, std::memory_order_relaxed)) {}
    }
};

void ReportResidencyRequests()
{
    LARGE_INTEGER frequency {};
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
        return;
    const char* names[] = { "make_resident", "evict", "enqueue_make_resident" };
    for (size_t i = 0; i < 3; ++i)
    {
        auto& stats = residencyStats[i];
        const auto calls = stats.calls.exchange(0, std::memory_order_relaxed);
        const auto objects = stats.objects.exchange(0, std::memory_order_relaxed);
        const auto failures = stats.failures.exchange(0, std::memory_order_relaxed);
        const auto ticks = stats.ticks.exchange(0, std::memory_order_relaxed);
        const auto peak = stats.maxTicks.exchange(0, std::memory_order_relaxed);
        LOG_INFO("GTXLab residency requests: api={} calls={} objects={} failures={} cpu_total_ms={:.3f} cpu_max_ms={:.3f}",
                 names[i], calls, objects, failures, ticks * 1000.0 / frequency.QuadPart,
                 peak * 1000.0 / frequency.QuadPart);
    }
}

struct RitCreateScope
{
    bool outer = ritCreateDepth++ == 0;
    ~RitCreateScope() { --ritCreateDepth; }
};

bool RitEnabled()
{
    return Config::Instance()->GTXLabResourceIntelligenceTracker.value_or_default() &&
           !Config::Instance()->UESpoofIntelAtomics64.value_or_default() && !State::Instance().isShuttingDown;
}

// Under system RAM pressure do not make the allocator problem worse by
// attaching new diagnostic lifetime records or querying allocation sizes.
// Existing records continue to count down, and actual D3D12 calls are untouched.
static std::atomic<uint64_t> ritPressureSkipped { 0 };
static bool RitPressure()
{
    struct Sample { ULONGLONG until = 0; bool low = false; };
    static thread_local Sample sample;
    const auto now = GetTickCount64();
    if (now >= sample.until)
    {
        MEMORYSTATUSEX memory {};
        memory.dwLength = sizeof(memory);
        if (GlobalMemoryStatusEx(&memory))
        {
            const uint64_t enter = (std::max)(768ull * 1024 * 1024, memory.ullTotalPhys / 20);
            const uint64_t leave = (std::max)(1280ull * 1024 * 1024, memory.ullTotalPhys / 12);
            sample.low = memory.ullAvailPhys < (sample.low ? leave : enter);
        }
        sample.until = now + 1000;
    }
    return sample.low;
}

bool RitDetailedEnabled()
{
    return RitEnabled() && Config::Instance()->GTXLabRITDetailedHeaps.value_or_default();
}

// Attribute the immediate caller's mapped module, not the ultimate owner.
// The thread-local cache avoids repeatedly resolving the same caller's image.
size_t RitSource(const void* caller)
{
    MEMORY_BASIC_INFORMATION info {};
    if (!VirtualQuery(caller, &info, sizeof(info)) || !info.AllocationBase)
        return 5;
    static const void* game = GetModuleHandleW(nullptr);
    static const void* self = []()
    {
        MEMORY_BASIC_INFORMATION own {};
        VirtualQuery(reinterpret_cast<const void*>(&RitEnabled), &own, sizeof(own));
        return own.AllocationBase;
    }();
    if (info.AllocationBase == game)
        return 0;
    if (info.AllocationBase == self)
        return 3;

    static thread_local const void* lastBase = nullptr;
    static thread_local size_t lastSource = 5;
    if (info.AllocationBase == lastBase)
        return lastSource;

    wchar_t path[1024] {};
    K32GetMappedFileNameW(GetCurrentProcess(), info.AllocationBase, path, static_cast<DWORD>(std::size(path) - 1));
    for (auto& ch : path)
        if (ch >= L'A' && ch <= L'Z')
            ch += L'a' - L'A';
    const auto* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    size_t source = 5;
    if (wcsstr(name, L"xess_fg") || wcsstr(name, L"xefg") || wcsstr(name, L"mfgunlocker"))
        source = 2;
    else if (wcsstr(name, L"ffx") || wcsstr(name, L"fsr") || wcsstr(name, L"fidelityfx") || wcsstr(name, L"cyboman"))
        source = 1;
    else if (wcsstr(name, L"d3d12") || wcsstr(name, L"dxgi") || wcsstr(name, L"nvwgf") || wcsstr(name, L"nvldum"))
        source = 4;
    lastBase = info.AllocationBase;
    lastSource = source;
    return source;
}

void __stdcall RitDestroyed(void* data)
{
    auto* record = static_cast<RitRecord*>(data);
    auto& bucket = *record->bucket;
    bucket.liveBytes.fetch_sub(record->bytes, std::memory_order_relaxed);
    bucket.liveCount.fetch_sub(1, std::memory_order_relaxed);
    bucket.destroyedBytes.fetch_add(record->bytes, std::memory_order_relaxed);
    bucket.destroyedCount.fetch_add(1, std::memory_order_relaxed);
    ritRecords.fetch_sub(1, std::memory_order_relaxed);
    delete record;
}

void RitRegister(IUnknown* object, uint64_t bytes, size_t kind, D3D12_HEAP_TYPE heapType, const void* caller)
{
    ritObserved.fetch_add(1, std::memory_order_relaxed);
    if (RitPressure())
    {
        ritPressureSkipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!bytes || bytes == UINT64_MAX)
    {
        ritUnknown.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (bytes < RitMinBytes)
    {
        ritSmall.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (ritRecords.fetch_add(1, std::memory_order_relaxed) >= RitMaxRecords)
    {
        ritRecords.fetch_sub(1, std::memory_order_relaxed);
        ritCapped.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const size_t heap = heapType == D3D12_HEAP_TYPE_DEFAULT ? 0 :
                        (heapType == D3D12_HEAP_TYPE_UPLOAD || heapType == D3D12_HEAP_TYPE_READBACK) ? 1 : 2;
    auto& bucket = ritBuckets[RitSource(caller)][kind][heap];
    auto* record = new (std::nothrow) RitRecord { &bucket, bytes };
    ID3DDestructionNotifier* notifier = nullptr;
    UINT callbackId = 0;
    if (!record || FAILED(object->QueryInterface(IID_PPV_ARGS(&notifier))) || !notifier ||
        FAILED(notifier->RegisterDestructionCallback(&RitDestroyed, record, &callbackId)))
    {
        if (notifier)
            notifier->Release();
        delete record;
        ritRecords.fetch_sub(1, std::memory_order_relaxed);
        ritFailed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Original creation owns a reference until we return. The notifier's temporary
    // reference also prevents destruction before publishing our accounting.
    bucket.liveBytes.fetch_add(bytes, std::memory_order_relaxed);
    bucket.liveCount.fetch_add(1, std::memory_order_relaxed);
    bucket.createdBytes.fetch_add(bytes, std::memory_order_relaxed);
    bucket.createdCount.fetch_add(1, std::memory_order_relaxed);
    notifier->Release();
}

void RitCommitted(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* props, const D3D12_RESOURCE_DESC* desc,
                  IUnknown* object, const void* caller)
{
    if (!device || !props || !desc || !object)
        return;
    // Avoid an extra driver query for tiny buffers; 64 KiB alignment is the
    // standard buffer allocation alignment and the threshold is 256 KiB.
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc->Width <= 128ull * 1024 &&
        desc->Alignment <= D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
    {
        ritObserved.fetch_add(1, std::memory_order_relaxed);
        ritSmall.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const bool lowRam = RitPressure();
    const bool skipTracking = lowRam || ritRecords.load(std::memory_order_relaxed) >= RitMaxRecords;
    if (skipTracking)
    {
        ritObserved.fetch_add(1, std::memory_order_relaxed);
        if (lowRam)
            ritPressureSkipped.fetch_add(1, std::memory_order_relaxed);
        else
            ritCapped.fetch_add(1, std::memory_order_relaxed);
        // Only the existing FSR candidate may reach the priority check.
        static const bool trial = [] {
            wchar_t flag[2] {};
            return GetEnvironmentVariableW(L"GTXLAB_PRIORITY_TRIAL", flag, 2) == 1 && flag[0] == L'1';
        }();
        if (!trial || !lowRam || props->Type != D3D12_HEAP_TYPE_DEFAULT ||
            desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            desc->Width < 256ull * 1024 || RitSource(caller) != 1)
            return;
    }
    const auto allocation = device->GetResourceAllocationInfo(0, 1, desc);
    size_t kind = 0;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        kind = 3;
    else if (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        kind = 1;
    else if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        kind = 2;
    // New committed buffers only. Restrict to the observed FSR allocation,
    // never a game texture, a placed resource, XeFG or a pre-existing heap.
    // The SDK can override this initial hint after CreateCommittedResource returns.
    if (kind == 3 && props->Type == D3D12_HEAP_TYPE_DEFAULT &&
        allocation.SizeInBytes == GTXLabFsrResidency::BufferBytes && RitSource(caller) == 1 &&
        GTXLabFsrResidency::Dispatch::Claim())
    {
        Microsoft::WRL::ComPtr<ID3D12Device1> priorityDevice;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(priorityDevice.GetAddressOf()));
        if (SUCCEEDED(hr) && priorityDevice)
            hr = object->QueryInterface(IID_PPV_ARGS(resource.GetAddressOf()));
        if (SUCCEEDED(hr) && resource && priorityDevice)
        {
            ID3D12Pageable* target = resource.Get();
            const auto priority = D3D12_RESIDENCY_PRIORITY_HIGH;
            hr = priorityDevice->SetResidencyPriority(1, &target, &priority);
        }
        LOG_INFO("GTXLab FSR buffer priority: allocation_KiB={} result={:#x}",
                 allocation.SizeInBytes / 1024, static_cast<UINT>(hr));
    }
    if (skipTracking) return;
    RitRegister(object, allocation.SizeInBytes, kind, props->Type, caller);
}

 // Advanced heap analysis: placed resources describe contents, not extra allocation bytes.
 // Keep only CPU metadata. No persistent COM reference, no residency changes.
struct RitHeapDetail
{
    uint64_t id, bytes;
    size_t source;
    D3D12_HEAP_TYPE type;
    std::array<uint64_t, 4> counts {}, spans {};
};
struct RitHeapLifetime
{
    IUnknown* key;
    std::shared_ptr<RitHeapDetail> detail;
};
struct RitPlacedLifetime
{
    std::shared_ptr<RitHeapDetail> detail;
    uint64_t bytes;
    size_t kind;
};
struct RitHeapRegistry
{
    std::mutex mutex;
    std::unordered_map<IUnknown*, std::shared_ptr<RitHeapDetail>> heaps;
    uint64_t nextId = 0;
    uint32_t placedLive = 0;
    uint64_t observed = 0, smallCount = 0, missing = 0, failed = 0, capped = 0, invalid = 0;
};
// Callbacks can run late during process teardown. Keep metadata registry alive.
RitHeapRegistry& RitDetails()
{
    static auto* registry = new RitHeapRegistry;
    return *registry;
}

void __stdcall RitHeapDestroyed(void* data)
{
    std::unique_ptr<RitHeapLifetime> record(static_cast<RitHeapLifetime*>(data));
    auto& r = RitDetails();
    {
        std::lock_guard lock(r.mutex);
        auto it = r.heaps.find(record->key);
        if (it != r.heaps.end() && it->second == record->detail)
            r.heaps.erase(it);
    }
    if (!State::Instance().isShuttingDown)
        LOG_INFO("GTXLab RIT heap destroy: id={} size_KiB={}", record->detail->id, record->detail->bytes / 1024);
}

void RitRegisterHeapDetail(IUnknown* object, const D3D12_HEAP_DESC& desc, const void* caller)
{
    if (desc.SizeInBytes < RitMinBytes)
        return;
    Microsoft::WRL::ComPtr<IUnknown> identity;
    Microsoft::WRL::ComPtr<ID3DDestructionNotifier> notifier;
    if (FAILED(object->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()))) ||
        FAILED(object->QueryInterface(IID_PPV_ARGS(notifier.GetAddressOf()))))
        return;
    auto& r = RitDetails();
    auto detail = std::make_shared<RitHeapDetail>();
    detail->bytes = desc.SizeInBytes;
    detail->source = RitSource(caller);
    detail->type = desc.Properties.Type;
    auto* record = new (std::nothrow) RitHeapLifetime { identity.Get(), detail };
    if (!record)
        return;
    {
        std::lock_guard lock(r.mutex);
        if (r.heaps.size() >= 1024 || r.heaps.contains(identity.Get()))
        {
            delete record;
            ++r.capped;
            return;
        }
        detail->id = ++r.nextId;
        r.heaps.emplace(identity.Get(), detail);
    }
    UINT callbackId = 0;
    if (FAILED(notifier->RegisterDestructionCallback(&RitHeapDestroyed, record, &callbackId)))
    {
        std::lock_guard lock(r.mutex);
        r.heaps.erase(identity.Get());
        ++r.failed;
        delete record;
        return;
    }
    LOG_INFO("GTXLab RIT heap create: id={} source={} heap_type={} size_KiB={} flags={:#x}",
             detail->id, RitSourceNames[detail->source], static_cast<unsigned>(detail->type),
             detail->bytes / 1024, static_cast<unsigned>(desc.Flags));
}

void __stdcall RitPlacedDestroyed(void* data)
{
    std::unique_ptr<RitPlacedLifetime> record(static_cast<RitPlacedLifetime*>(data));
    auto& r = RitDetails();
    std::lock_guard lock(r.mutex);
    --record->detail->counts[record->kind];
    record->detail->spans[record->kind] -= record->bytes;
    --r.placedLive;
}

void RitRegisterPlaced(ID3D12Device* device, ID3D12Heap* heap, uint64_t offset,
                       const D3D12_RESOURCE_DESC* desc, IUnknown* object)
{
    if (!device || !heap || !desc || !object)
        return;
    if (RitPressure())
    {
        ritPressureSkipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto& r = RitDetails();
    Microsoft::WRL::ComPtr<IUnknown> identity;
    if (FAILED(heap->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()))))
        return;
    std::shared_ptr<RitHeapDetail> detail;
    {
        std::lock_guard lock(r.mutex);
        ++r.observed;
        const auto it = r.heaps.find(identity.Get());
        if (it == r.heaps.end())
        {
            ++r.missing;
            return;
        }
        detail = it->second;
        if (r.placedLive >= 16384)
        {
            ++r.capped;
            return;
        }
    }
    const auto bytes = device->GetResourceAllocationInfo(0, 1, desc).SizeInBytes;
    if (!bytes || bytes == UINT64_MAX || offset > detail->bytes || bytes > detail->bytes - offset)
    {
        std::lock_guard lock(r.mutex);
        ++r.invalid;
        return;
    }
    if (bytes < RitMinBytes)
    {
        std::lock_guard lock(r.mutex);
        ++r.smallCount;
        return;
    }
    size_t kind = 0;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        kind = 3;
    else if (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        kind = 1;
    else if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        kind = 2;
    Microsoft::WRL::ComPtr<ID3DDestructionNotifier> notifier;
    auto* record = new (std::nothrow) RitPlacedLifetime { detail, bytes, kind };
    if (!record || FAILED(object->QueryInterface(IID_PPV_ARGS(notifier.GetAddressOf()))))
    {
        delete record;
        std::lock_guard lock(r.mutex);
        ++r.failed;
        return;
    }
    {
        std::lock_guard lock(r.mutex);
        if (r.placedLive >= 16384)
        {
            ++r.capped;
            delete record;
            return;
        }
        ++r.placedLive;
        ++detail->counts[kind];
        detail->spans[kind] += bytes;
    }
    UINT callbackId = 0;
    if (FAILED(notifier->RegisterDestructionCallback(&RitPlacedDestroyed, record, &callbackId)))
    {
        RitPlacedDestroyed(record);
        std::lock_guard lock(r.mutex);
        ++r.failed;
    }
}

void RitReportHeapDetails()
{
    auto& r = RitDetails();
    std::vector<RitHeapDetail> snapshot;
    uint64_t observed, smallCount, missing, failed, capped, invalid;
    uint32_t placedLive;
    {
        std::lock_guard lock(r.mutex);
        snapshot.reserve(r.heaps.size());
        for (const auto& [key, detail] : r.heaps)
            snapshot.push_back(*detail);
        observed = r.observed;
        smallCount = r.smallCount;
        missing = r.missing;
        failed = r.failed;
        capped = r.capped;
        invalid = r.invalid;
        placedLive = r.placedLive;
    }
    std::sort(snapshot.begin(), snapshot.end(), [](const auto& a, const auto& b)
              { return a.bytes != b.bytes ? a.bytes > b.bytes : a.id < b.id; });
    uint64_t heapBytes = 0;
    std::array<uint64_t, 4> spans {}, counts {};
    for (const auto& heap : snapshot)
    {
        heapBytes += heap.bytes;
        for (size_t k = 0; k < 4; ++k)
        {
            spans[k] += heap.spans[k];
            counts[k] += heap.counts[k];
        }
    }
    // Spans may overlap due to aliasing, and small/unobserved resources are omitted.
    // Never subtract the span sum from heap size or add it to allocation totals.
    LOG_INFO("GTXLab RIT placed summary: heaps={} heap_KiB={} placed_live={} observed={} small={} missing_heap={} failed={} capped={} invalid={} texture_KiB={} rt_depth_KiB={} uav_KiB={} buffer_KiB={}",
             snapshot.size(), heapBytes / 1024, placedLive, observed, smallCount, missing, failed, capped, invalid,
             spans[0] / 1024, spans[1] / 1024, spans[2] / 1024, spans[3] / 1024);
    for (size_t i = 0; i < std::min<size_t>(12, snapshot.size()); ++i)
    {
        const auto& heap = snapshot[i];
        LOG_INFO("GTXLab RIT heap detail: id={} source={} heap_type={} size_KiB={} texture_count={} texture_KiB={} rt_depth_count={} rt_depth_KiB={} uav_count={} uav_KiB={} buffer_count={} buffer_KiB={}",
                 heap.id, RitSourceNames[heap.source], static_cast<unsigned>(heap.type), heap.bytes / 1024,
                 heap.counts[0], heap.spans[0] / 1024, heap.counts[1], heap.spans[1] / 1024,
                 heap.counts[2], heap.spans[2] / 1024, heap.counts[3], heap.spans[3] / 1024);
    }
}
} // namespace

void D3D12Hooks::ReportResourceIntelligence(uint64_t localBytes, uint64_t budgetBytes, uint64_t nonlocalBytes)
{
    if (!RitEnabled())
        return;
    const auto now = GetTickCount64();
    auto last = ritLastReport.load(std::memory_order_relaxed);
    if (now - last < 5000 || !ritLastReport.compare_exchange_strong(last, now))
        return;
    ReportResidencyRequests();
    // Keep all attribution totals and the game heap series every sample.
    // Rotate bulky diagnostic snapshots at 60s unless full detail is enabled.
    static std::atomic<uint64_t> lastBuckets { 0 };
    const auto prior = lastBuckets.load(std::memory_order_relaxed);
    const bool fullBuckets = RitDetailedEnabled() || prior == 0 || now - prior >= 60000;
    if (fullBuckets)
        lastBuckets.store(now, std::memory_order_relaxed);
    constexpr uint64_t MiB = 1024ull * 1024;
    uint64_t total = 0;
    uint64_t defaultBySource[RitSources] = {};
    for (size_t s = 0; s < RitSources; ++s)
        for (size_t k = 0; k < RitKinds; ++k)
            for (size_t h = 0; h < RitHeaps; ++h)
            {
                const auto& b = ritBuckets[s][k][h];
                const auto created = b.createdCount.load(std::memory_order_relaxed);
                if (!created)
                    continue;
                const auto live = b.liveBytes.load(std::memory_order_relaxed);
                total += live;
                if (h == 0)
                    defaultBySource[s] += live;
                if (!fullBuckets && !(s == 0 && k == 4 && h == 0))
                    continue;
                LOG_INFO("GTXLab RIT bucket: source={} kind={} heap={} live_count={} live_KiB={} created_count={} created_KiB={} destroyed_count={} destroyed_KiB={}",
                         RitSourceNames[s], RitKindNames[k], RitHeapNames[h], b.liveCount.load(), live / 1024,
                         created, b.createdBytes.load() / 1024, b.destroyedCount.load(), b.destroyedBytes.load() / 1024);
            }
    LOG_INFO("GTXLab RIT summary: live_MiB={} tracked={} observed={} small={} unknown={} notifier_failed={} capped={} local_MiB={} budget_MiB={} nonlocal_MiB={}",
             total / MiB, ritRecords.load(), ritObserved.load(), ritSmall.load(), ritUnknown.load(), ritFailed.load(),
             ritCapped.load(), localBytes / MiB, budgetBytes / MiB, nonlocalBytes / MiB);
    // Allocation estimates, not residency. Separate the game's growing heap
    // footprint from SDK and OptiScaler allocations without extra GPU calls.
    LOG_INFO("GTXLab RIT memory-pressure skipped lifetime records: total={}", ritPressureSkipped.load());
    LOG_INFO("GTXLab RIT local allocation attribution: game_KiB={} fsr_KiB={} xefg_KiB={} opti_KiB={} runtime_KiB={} other_KiB={} headroom_KiB={}",
             defaultBySource[0] / 1024, defaultBySource[1] / 1024, defaultBySource[2] / 1024,
             defaultBySource[3] / 1024, defaultBySource[4] / 1024, defaultBySource[5] / 1024,
             (budgetBytes > localBytes ? budgetBytes - localBytes : 0) / 1024);
    if (RitDetailedEnabled())
        RitReportHeapDetails();
}

VALIDATE_HOOK(hkCreateCommittedResource, PFN_CreateCommittedResource)
static HRESULT hkCreateCommittedResource(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                         D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC* pDesc,
                                         D3D12_RESOURCE_STATES InitialResourceState,
                                         const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riidResource,
                                         void** ppvResource)
{
    RitCreateScope ritScope;
    const auto caller = _ReturnAddress();
    if (!_skipCommitedResource && pDesc != nullptr)
    {
        D3D12_RESOURCE_DESC localDesc = *pDesc;

        // UE passes its own extended desc, the extra fields follow the D3D12 ones
        auto ueDesc = reinterpret_cast<const UE_D3D12_RESOURCE_DESC*>(pDesc);

        if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && ueDesc->bRequires64BitAtomicSupport)
        {
            _skipCommitedResource = true;
            auto result =
                IGDExtProxy::CreateCommitedResource(pHeapProperties, HeapFlags, &localDesc, InitialResourceState,
                                                    pOptimizedClearValue, riidResource, ppvResource);

            LOG_DEBUG("IGDExtProxy::hkCreateCommittedResource result: {:X}", (UINT) result);
            _skipCommitedResource = false;

            return result;
        }
    }

    const auto result = o_CreateCommittedResource(device, pHeapProperties, HeapFlags, pDesc, InitialResourceState,
                                                   pOptimizedClearValue, riidResource, ppvResource);
    if (ritScope.outer && SUCCEEDED(result) && ppvResource && *ppvResource && RitEnabled())
        RitCommitted(device, pHeapProperties, pDesc, static_cast<IUnknown*>(*ppvResource), caller);
    return result;
}

VALIDATE_HOOK(hkMakeResident, PFN_MakeResident)
static HRESULT hkMakeResident(ID3D12Device* device, UINT count, ID3D12Pageable* const* objects)
{
    ResidencyScope scope;
    const auto result = o_MakeResident(device, count, objects);
    scope.Record(0, count, result);
    return result;
}

VALIDATE_HOOK(hkEvict, PFN_Evict)
static HRESULT hkEvict(ID3D12Device* device, UINT count, ID3D12Pageable* const* objects)
{
    ResidencyScope scope;
    const auto result = o_Evict(device, count, objects);
    scope.Record(1, count, result);
    return result;
}

VALIDATE_HOOK(hkEnqueueMakeResident, PFN_EnqueueMakeResident)
static HRESULT hkEnqueueMakeResident(ID3D12Device3* device, D3D12_RESIDENCY_FLAGS flags, UINT count, ID3D12Pageable* const* objects, ID3D12Fence* fence, UINT64 value)
{
    ResidencyScope scope;
    const auto result = o_EnqueueMakeResident(device, flags, count, objects, fence, value);
    scope.Record(2, count, result);
    return result;
}

VALIDATE_HOOK(hkCreateHeap, PFN_CreateHeap)
static HRESULT hkCreateHeap(ID3D12Device* device, const D3D12_HEAP_DESC* desc, REFIID riid, void** heap)
{
    RitCreateScope ritScope;
    const auto caller = _ReturnAddress();
    const auto result = o_CreateHeap(device, desc, riid, heap);
    if (ritScope.outer && SUCCEEDED(result) && desc && heap && *heap && RitEnabled())
    {
        RitRegister(static_cast<IUnknown*>(*heap), desc->SizeInBytes, 4, desc->Properties.Type, caller);
        if (RitDetailedEnabled() && !RitPressure())
            RitRegisterHeapDetail(static_cast<IUnknown*>(*heap), *desc, caller);
    }
    return result;
}

static bool skipPlacedResource = false;

VALIDATE_HOOK(hkCreatePlacedResource, PFN_CreatePlacedResource)
static HRESULT hkCreatePlacedResource(ID3D12Device* device, ID3D12Heap* pHeap, UINT64 HeapOffset,
                                      const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES InitialState,
                                      const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid, void** ppvResource)
{
    RitCreateScope ritScope;
    if (!skipPlacedResource && pDesc != nullptr)
    {
        D3D12_RESOURCE_DESC localDesc = *pDesc;

        // UE passes its own extended desc, the extra fields follow the D3D12 ones
        auto ueDesc = reinterpret_cast<const UE_D3D12_RESOURCE_DESC*>(pDesc);

        if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && ueDesc->bRequires64BitAtomicSupport)
        {
            skipPlacedResource = true;
            auto result = IGDExtProxy::CreatePlacedResource(pHeap, HeapOffset, &localDesc, InitialState,
                                                            pOptimizedClearValue, riid, ppvResource);
            LOG_DEBUG("IGDExtProxy::hkCreatePlacedResource result: {:X}", (UINT) result);
            skipPlacedResource = false;

            return result;
        }
    }

    const auto result = o_CreatePlacedResource(device, pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue,
                                                riid, ppvResource);
    if (ritScope.outer && SUCCEEDED(result) && ppvResource && *ppvResource && RitDetailedEnabled())
        RitRegisterPlaced(device, pHeap, HeapOffset, pDesc, static_cast<IUnknown*>(*ppvResource));
    return result;
}

VALIDATE_HOOK(hkSetResidencyPriority, PFN_SetResidencyPriority)
static HRESULT hkSetResidencyPriority(ID3D12Device1* This, UINT NumObjects, ID3D12Pageable* const* ppObjects,
                                      const D3D12_RESIDENCY_PRIORITY* pPriorities)
{
    auto result = o_SetResidencyPriority(This, NumObjects, ppObjects, pPriorities);

    // HACK: AMD Windows 25.20 drivers fail in xess/xefg with E_INVALIDARG
    // This hack allows them to work without the priority being actually set
    if (FAILED(result))
    {
        auto callerModule = Util::GetCallerModule(_ReturnAddress());
        auto xefgModule = XeFGProxy::Module();
        auto xessModule = XeSSProxy::Module();

        // The game's own XeFG too, Opti's copy is only loaded when used
        if (callerModule == xefgModule || callerModule == xessModule ||
            callerModule == KernelBaseProxy::GetModuleHandleW_()(L"libxess_fg.dll"))
        {
            LOG_WARN("SetResidencyPriority failed, faking success for xess/xefg");
            result = S_OK;
        }
    }

    return result;
}

/*
The Golden Rule of x64 Struct Returns
If a Windows x64 function returns a struct larger than 8 bytes (and isn't a vector intrinsic):

Input: The caller allocates stack memory and passes a pointer to it as a hidden argument.

Static Function: RCX = Hidden Ptr, RDX = Arg1

Member Function: RCX = this, RDX = Hidden Ptr, R8 = Arg1

Output: The function must return that same hidden pointer in RAX.

Why Agility SDK crashed but legacy didn't: The Agility SDK is compiled with newer MSVC optimizations that strictly
enforce the "Return in RAX" rule for chained calls. The legacy DLL likely had some wiggle room or didn't immediately
dereference RAX after the call.
*/
// Not using validation because of this hooks special case
static D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE
hkGetResourceAllocationInfo(ID3D12Device* device, D3D12_RESOURCE_ALLOCATION_INFO* pResult, UINT visibleMask,
                            UINT numResourceDescs, D3D12_RESOURCE_DESC* pResourceDescs)
{
    if (!_skipGetResourceAllocationInfo)
    {
        auto ueDesc = reinterpret_cast<UE_D3D12_RESOURCE_DESC*>(pResourceDescs);

        if (Config::Instance()->UESpoofIntelAtomics64.value_or_default() && ueDesc != nullptr &&
            ueDesc->bRequires64BitAtomicSupport)
        {
            _skipGetResourceAllocationInfo = true;
            auto result = IGDExtProxy::GetResourceAllocationInfo(visibleMask, numResourceDescs, pResourceDescs);
            LOG_DEBUG("IGDExtProxy::GetResourceAllocationInfo result: SizeInBytes={}", result.SizeInBytes);
            _skipGetResourceAllocationInfo = false;
            *pResult = result;
            return pResult;
        }
    }

    pResult->Alignment = 0;
    pResult->SizeInBytes = 0;
    o_GetResourceAllocationInfo(device, pResult, visibleMask, numResourceDescs, pResourceDescs);
    return pResult;
}

// DXBC/DXIL container hash, MD5 with a custom final block, see DxilHash.cpp in DirectXShaderCompiler
static void Md5Block(uint32_t state[4], const uint32_t x[16])
{
    static const uint8_t r[4][4] = { { 7, 12, 17, 22 }, { 5, 9, 14, 20 }, { 4, 11, 16, 23 }, { 6, 10, 15, 21 } };
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];

    for (int i = 0; i < 64; i++)
    {
        uint32_t f;
        int g;

        if (i < 16)
            f = (b & c) | (~b & d), g = i;
        else if (i < 32)
            f = (d & b) | (~d & c), g = (5 * i + 1) & 15;
        else if (i < 48)
            f = b ^ c ^ d, g = (3 * i + 5) & 15;
        else
            f = c ^ (b | ~d), g = (7 * i) & 15;

        f += a + (uint32_t) (std::fabs(std::sin(i + 1.0)) * 4294967296.0) + x[g];
        a = d;
        d = c;
        c = b;
        b += _rotl(f, r[i / 16][i % 4]);
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

static void DxbcHash(const uint8_t* data, uint32_t size, uint32_t state[4])
{
    state[0] = 0x67452301;
    state[1] = 0xefcdab89;
    state[2] = 0x98badcfe;
    state[3] = 0x10325476;

    uint32_t full = size & ~63u;
    uint32_t x[16];

    for (uint32_t i = 0; i < full; i += 64)
    {
        memcpy(x, data + i, 64);
        Md5Block(state, x);
    }

    uint32_t left = size - full;
    auto tail = (uint8_t*) x;
    memset(x, 0, sizeof(x));

    if (left < 56)
    {
        x[0] = size << 3;
        memcpy(tail + 4, data + full, left);
        tail[4 + left] = 0x80;
    }
    else
    {
        memcpy(tail, data + full, left);
        tail[left] = 0x80;
        Md5Block(state, x);
        memset(x, 0, sizeof(x));
        x[0] = size << 3;
    }

    x[15] = (size << 1) | 1;
    Md5Block(state, x);
}

// D3D12 rejects shaders requiring native 16-bit ops when the device doesn't report them (Pascal),
// while the driver compiles them fine. Clear the requirement from the feature info part and re-sign.
static bool StripNative16BitRequirement(std::vector<uint8_t>& dxbc)
{
    if (dxbc.size() < 32 || memcmp(dxbc.data(), "DXBC", 4) != 0)
        return false;

    auto containerSize = *(uint32_t*) (dxbc.data() + 24);
    auto partCount = *(uint32_t*) (dxbc.data() + 28);

    if (containerSize > dxbc.size() || 32 + (uint64_t) partCount * 4 > containerSize)
        return false;

    for (uint32_t i = 0; i < partCount; i++)
    {
        auto offset = ((uint32_t*) (dxbc.data() + 32))[i];

        if ((uint64_t) offset + 16 > containerSize || memcmp(dxbc.data() + offset, "SFI0", 4) != 0)
            continue;

        auto flags = (uint64_t*) (dxbc.data() + offset + 8);

        if ((*flags & D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS) == 0)
            return false;

        *flags &= ~(uint64_t) D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS;
        DxbcHash(dxbc.data() + 20, containerSize - 20, (uint32_t*) (dxbc.data() + 4));
        return true;
    }

    return false;
}

VALIDATE_HOOK(hkCreateComputePipelineState, PFN_CreateComputePipelineState)
static HRESULT hkCreateComputePipelineState(ID3D12Device* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc,
                                            REFIID riid, void** ppPipelineState)
{
    static const bool trace = [] {
        wchar_t value[2] {};
        return GetEnvironmentVariableW(L"GTXLAB_SHADER_TRACE", value, 2) == 1 && value[0] == L'1';
    }();
    static std::atomic<unsigned> count {0};
    const bool sample = trace && pDesc && pDesc->CS.pShaderBytecode &&
        pDesc->CS.BytecodeLength && pDesc->CS.BytecodeLength <= 4u * 1024u * 1024u &&
        count.load(std::memory_order_relaxed) < 512 &&
        count.fetch_add(1, std::memory_order_relaxed) < 512;
    const auto start = sample ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
    auto result = o_CreateComputePipelineState(device, pDesc, riid, ppPipelineState);
    if (sample)
    {
        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();
        uint64_t hash = 14695981039346656037ull;
        const auto* bytes = static_cast<const uint8_t*>(pDesc->CS.pShaderBytecode);
        for (size_t i = 0; i < pDesc->CS.BytecodeLength; ++i)
            hash = (hash ^ bytes[i]) * 1099511628211ull;
        LOG_INFO("GTXLab shader PSO: hash={:016x} bytes={} cpu_us={} hr={:08x}", hash,
            pDesc->CS.BytecodeLength, micros, static_cast<unsigned>(result));
    }

    if (SUCCEEDED(result) || pDesc == nullptr || pDesc->CS.pShaderBytecode == nullptr)
        return result;

    auto bytecode = (const uint8_t*) pDesc->CS.pShaderBytecode;
    std::vector<uint8_t> cs(bytecode, bytecode + pDesc->CS.BytecodeLength);

    if (!StripNative16BitRequirement(cs))
        return result;

    LOG_DEBUG("Retrying without the native 16-bit shader ops requirement");

    auto desc = *pDesc;
    desc.CS = { cs.data(), cs.size() };
    return o_CreateComputePipelineState(device, &desc, riid, ppPipelineState);
}

static thread_local bool inCreateSampler = false;

VALIDATE_HOOK(hkCreateSampler, PFN_CreateSampler)
static void hkCreateSampler(ID3D12Device* device, const D3D12_SAMPLER_DESC* pDesc,
                            D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    if (pDesc == nullptr || device == nullptr)
        return;

    D3D12_SAMPLER_DESC newDesc = *pDesc;
    SamplerOverrides::Apply(newDesc);

    inCreateSampler = true;
    o_CreateSampler(device, &newDesc, DestDescriptor);
    inCreateSampler = false;
}

VALIDATE_HOOK(hkCreateSampler2, PFN_CreateSampler2)
static void hkCreateSampler2(ID3D12Device11* device, const D3D12_SAMPLER_DESC2* pDesc,
                             D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    if (pDesc == nullptr || device == nullptr)
        return;

    // Called by the runtime's CreateSampler, overrides are already applied
    if (inCreateSampler)
        return o_CreateSampler2(device, pDesc, DestDescriptor);

    D3D12_SAMPLER_DESC2 newDesc = *pDesc;
    SamplerOverrides::Apply(newDesc);

    return o_CreateSampler2(device, &newDesc, DestDescriptor);
}

VALIDATE_HOOK(hkCreateRootSignature, PFN_CreateRootSignature)
static HRESULT hkCreateRootSignature(ID3D12Device* device, UINT nodeMask, const void* pBlobWithRootSignature,
                                     SIZE_T blobLengthInBytes, REFIID riid, void** ppvRootSignature)
{
    auto* config = Config::Instance();
    const bool extendedStateRestore = config->ExtendedStateRestore.value_or_default();
    const bool samplerOverride = config->MipmapBiasOverride.has_value() || config->AnisotropyOverride.has_value();
    const bool trackRootLayout = extendedStateRestore || samplerOverride;
    const bool trackHudfixRootSignature = config->FGHudfixPersistentBindings.value_or_default() &&
                                          State::Instance().activeFgInput == FGInput::Upscaler &&
                                          !config->FGDisableHUDFix.value_or_default();

    if (!samplerOverride && !extendedStateRestore && !trackHudfixRootSignature)
    {
        return o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid,
                                     ppvRootSignature);
    }

    ID3D12VersionedRootSignatureDeserializer* deserializer = nullptr;
    auto result = D3d12Proxy::D3D12CreateVersionedRootSignatureDeserializer_()(
        pBlobWithRootSignature, blobLengthInBytes, IID_PPV_ARGS(&deserializer));

    // Deserialize the blob
    if (FAILED(result))
    {
        LOG_ERROR("Failed to create deserializer, error: {:X}", (UINT) result);
        return o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid,
                                     ppvRootSignature);
    }

    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = deserializer->GetUnconvertedRootSignatureDesc();

    // No sampler override is needed; create the original signature and only record requested metadata.
    if (!samplerOverride)
    {
        auto result =
            o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature);

        if (SUCCEEDED(result) && ppvRootSignature != nullptr && *ppvRootSignature != nullptr)
        {
            TrackCreatedRootSignature(static_cast<ID3D12RootSignature*>(*ppvRootSignature), desc, trackRootLayout,
                                      trackHudfixRootSignature);
        }

        deserializer->Release();
        return result;
    }

    // Create a modifiable copy
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC descCopy {};
    std::memcpy(&descCopy, desc, sizeof(D3D12_VERSIONED_ROOT_SIGNATURE_DESC));

    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    std::vector<D3D12_STATIC_SAMPLER_DESC1> samplers1;

    // Modify Samplers based on Version
    if (descCopy.Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
    {
        if (descCopy.Desc_1_0.NumStaticSamplers > 0)
        {
            samplers.assign(descCopy.Desc_1_0.pStaticSamplers,
                            descCopy.Desc_1_0.pStaticSamplers + descCopy.Desc_1_0.NumStaticSamplers);

            for (auto& s : samplers)
                SamplerOverrides::Apply(s, true);

            descCopy.Desc_1_0.pStaticSamplers = samplers.data();
        }
    }
    else if (descCopy.Version == D3D_ROOT_SIGNATURE_VERSION_1_1)
    {
        if (descCopy.Desc_1_1.NumStaticSamplers > 0)
        {
            samplers.assign(descCopy.Desc_1_1.pStaticSamplers,
                            descCopy.Desc_1_1.pStaticSamplers + descCopy.Desc_1_1.NumStaticSamplers);

            for (auto& s : samplers)
                SamplerOverrides::Apply(s, true);

            descCopy.Desc_1_1.pStaticSamplers = samplers.data();
        }
    }
    else if (descCopy.Version == D3D_ROOT_SIGNATURE_VERSION_1_2)
    {
        if (descCopy.Desc_1_2.NumStaticSamplers > 0)
        {
            samplers1.assign(descCopy.Desc_1_2.pStaticSamplers,
                             descCopy.Desc_1_2.pStaticSamplers + descCopy.Desc_1_2.NumStaticSamplers);

            for (auto& s : samplers1)
                SamplerOverrides::Apply(s, true);

            descCopy.Desc_1_2.pStaticSamplers = samplers1.data();
        }
    }

    ID3DBlob* newBlob = nullptr;
    ID3DBlob* errorBlob = nullptr;
    result = S_OK;

    // Reserialize
    result = o_D3D12SerializeVersionedRootSignature(&descCopy, &newBlob, &errorBlob);

    if (SUCCEEDED(result))
    {
        result = o_CreateRootSignature(device, nodeMask, newBlob->GetBufferPointer(), newBlob->GetBufferSize(), riid,
                                       ppvRootSignature);
        newBlob->Release();

        if (errorBlob)
            errorBlob->Release();
    }
    else
    {
        LOG_ERROR("Failed to reserialize modified RootSig, error: {:X}", (UINT) result);

        if (errorBlob)
        {
            LOG_ERROR("RootSig Serialization Failed: {}", (char*) errorBlob->GetBufferPointer());
            errorBlob->Release();
        }

        // Fallback to original blob
        result =
            o_CreateRootSignature(device, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature);
    }

    if (SUCCEEDED(result) && ppvRootSignature != nullptr && *ppvRootSignature != nullptr)
    {
        TrackCreatedRootSignature(static_cast<ID3D12RootSignature*>(*ppvRootSignature), desc, trackRootLayout,
                                  trackHudfixRootSignature);
    }

    deserializer->Release();
    return result;
}

// Swapchain buffers get the HDR format on resize, their views must match it
bool D3D12Hooks::IsForcedHDRBuffer(ID3D12Resource* resource)
{
    if (resource == nullptr || !Config::Instance()->ForceHDR.value_or_default() ||
        !State::Instance().IsSCBuffer(resource))
    {
        return false;
    }

    // A failed resize keeps the old format
    return resource->GetDesc().Format == ForcedHDRFormat();
}

DXGI_FORMAT D3D12Hooks::ForcedHDRFormat()
{
    return Config::Instance()->UseHDR10.value_or_default() ? DXGI_FORMAT_R10G10B10A2_UNORM
                                                           : DXGI_FORMAT_R16G16B16A16_FLOAT;
}

VALIDATE_HOOK(hkCreateShaderResourceView, PFN_CreateShaderResourceView)
static void hkCreateShaderResourceView(ID3D12Device* device, ID3D12Resource* pResource,
                                       const D3D12_SHADER_RESOURCE_VIEW_DESC* pDesc,
                                       D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    if (pDesc == nullptr || !D3D12Hooks::IsForcedHDRBuffer(pResource))
        return o_CreateShaderResourceView(device, pResource, pDesc, DestDescriptor);

    auto desc = *pDesc;
    desc.Format = D3D12Hooks::ForcedHDRFormat();
    o_CreateShaderResourceView(device, pResource, &desc, DestDescriptor);
}

VALIDATE_HOOK(hkCreateUnorderedAccessView, PFN_CreateUnorderedAccessView)
static void hkCreateUnorderedAccessView(ID3D12Device* device, ID3D12Resource* pResource,
                                        ID3D12Resource* pCounterResource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* pDesc,
                                        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    if (pDesc == nullptr || !D3D12Hooks::IsForcedHDRBuffer(pResource))
        return o_CreateUnorderedAccessView(device, pResource, pCounterResource, pDesc, DestDescriptor);

    auto desc = *pDesc;
    desc.Format = D3D12Hooks::ForcedHDRFormat();
    o_CreateUnorderedAccessView(device, pResource, pCounterResource, &desc, DestDescriptor);
}

VALIDATE_HOOK(hkCreateRenderTargetView, PFN_CreateRenderTargetView)
static void hkCreateRenderTargetView(ID3D12Device* device, ID3D12Resource* pResource,
                                     const D3D12_RENDER_TARGET_VIEW_DESC* pDesc,
                                     D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    if (pDesc == nullptr || !D3D12Hooks::IsForcedHDRBuffer(pResource))
        return o_CreateRenderTargetView(device, pResource, pDesc, DestDescriptor);

    auto desc = *pDesc;
    desc.Format = D3D12Hooks::ForcedHDRFormat();
    o_CreateRenderTargetView(device, pResource, &desc, DestDescriptor);
}

VALIDATE_HOOK(hkD3D12GetInterface, PFN_D3D12GetInterface)
static HRESULT hkD3D12GetInterface(REFCLSID rclsid, REFIID riid, void** ppvDebug)
{
    LOG_DEBUG("D3D12GetInterface called: {:X}, {:X}, Caller: {}", (size_t) &rclsid, (size_t) &riid,
              Util::WhoIsTheCaller(_ReturnAddress()));

    auto result = o_D3D12GetInterface(rclsid, riid, ppvDebug);

    if (SUCCEEDED(result) && ppvDebug != nullptr && *ppvDebug != nullptr && rclsid == CLSID_D3D12DeviceFactory &&
        o_CreateDevice == nullptr)
    {
        auto deviceFactory = (ID3D12DeviceFactory*) *ppvDebug;

        PVOID* pVTable = *(PVOID**) deviceFactory;

        o_CreateDevice = (PFN_CreateDevice) pVTable[9];

        if (o_CreateDevice != nullptr)
        {
            LOG_DEBUG("Detouring ID3D12DeviceFactory::CreateDevice");

            DetourTransactionBegin();
            DetourUpdateThread(GetCurrentThread());
            DetourAttach(&(PVOID&) o_CreateDevice, hkCreateDevice);
            auto detourResult = DetourTransactionCommit();
            if (detourResult != NO_ERROR)
            {
                LOG_ERROR("Failed to detour ID3D12DeviceFactory::CreateDevice, error: {:X}", detourResult);
                o_CreateDevice = nullptr;
            }
        }
    }

    return result;
}

static void HookToDevice(ID3D12Device* InDevice)
{
    if (InDevice == nullptr)
        return;

    // Later devices can have another Release, it tracks the current d3d12 device too
    static ID3D12Device* lastReleaseDevice = nullptr;
    if (InDevice != lastReleaseDevice)
    {
        lastReleaseDevice = InDevice;

        ID3D12Device* realDevice = nullptr;
        Util::CheckForRealObject(__FUNCTION__, InDevice, (IUnknown**) &realDevice);
        HookD3D12DeviceRelease(realDevice != nullptr ? realDevice : InDevice);
    }

    if (o_CreateSampler != nullptr)
        return;

    LOG_DEBUG("Dx12");

    // Get the vtable pointer
    PVOID* pVTable = *(PVOID**) InDevice;

    ID3D12Device* realDevice = nullptr;
    if (Util::CheckForRealObject(__FUNCTION__, InDevice, (IUnknown**) &realDevice))
        pVTable = *(PVOID**) realDevice;

    // hudless
    o_CreateSampler = (PFN_CreateSampler) pVTable[22];
    o_CreateComputePipelineState = (PFN_CreateComputePipelineState) pVTable[11];
    o_CheckFeatureSupport = (PFN_CheckFeatureSupport) pVTable[13];
    o_CreateRootSignature = (PFN_CreateRootSignature) pVTable[16];
    const bool ueSpoof = Config::Instance()->UESpoofIntelAtomics64.value_or_default();
    const bool rit = RitEnabled();
    // Null unhooked optional entry points so teardown only detaches actual hooks.
    o_CheckFeatureSupport = ueSpoof ? (PFN_CheckFeatureSupport) pVTable[13] : nullptr;
    o_GetResourceAllocationInfo = ueSpoof ? (PFN_GetResourceAllocationInfo) pVTable[25] : nullptr;
    o_CreateCommittedResource = (ueSpoof || rit) ? (PFN_CreateCommittedResource) pVTable[27] : nullptr;
    o_CreateHeap = rit ? (PFN_CreateHeap) pVTable[28] : nullptr;
    o_MakeResident = rit ? (PFN_MakeResident) pVTable[34] : nullptr;
    o_Evict = rit ? (PFN_Evict) pVTable[35] : nullptr;
    o_EnqueueMakeResident = nullptr;
    if (rit)
    {
        ID3D12Device3* device3 = nullptr;
        if (SUCCEEDED((realDevice != nullptr ? realDevice : InDevice)->QueryInterface(IID_PPV_ARGS(&device3))) &&
            device3 != nullptr)
        {
            o_EnqueueMakeResident = (PFN_EnqueueMakeResident) (*(PVOID**) device3)[50];
            device3->Release();
        }
    }
    o_CreatePlacedResource = (ueSpoof || RitDetailedEnabled()) ? (PFN_CreatePlacedResource) pVTable[29] : nullptr;

    ID3D12Device1* device12_1 = nullptr;
    if (realDevice)
        realDevice->QueryInterface(IID_PPV_ARGS(&device12_1));
    else
        InDevice->QueryInterface(IID_PPV_ARGS(&device12_1));

    if (device12_1 /*&& isAMD*/)
    {
        PVOID* pVTable = *(PVOID**) device12_1;
        o_SetResidencyPriority = (PFN_SetResidencyPriority) pVTable[46];
        device12_1->Release();
    }

    // Older runtimes don't have the slot
    ID3D12Device11* device11 = nullptr;
    if ((realDevice != nullptr ? realDevice : InDevice)->QueryInterface(IID_PPV_ARGS(&device11)) == S_OK)
    {
        o_CreateSampler2 = (PFN_CreateSampler2) (*(PVOID**) device11)[79];
        device11->Release();
    }

    // Apply the detour
    if (o_CreateSampler != nullptr)
    {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());

        if (o_CreateSampler != nullptr)
            DetourAttach(&(PVOID&) o_CreateSampler, hkCreateSampler);

        if (o_CreateSampler2 != nullptr)
            DetourAttach(&(PVOID&) o_CreateSampler2, hkCreateSampler2);

        if (o_CreateRootSignature != nullptr)
            DetourAttach(&(PVOID&) o_CreateRootSignature, hkCreateRootSignature);

        if (o_CreateComputePipelineState != nullptr)
            DetourAttach(&(PVOID&) o_CreateComputePipelineState, hkCreateComputePipelineState);

        // HACK: see reason in hkSetResidencyPriority
        if (o_SetResidencyPriority != nullptr)
            DetourAttach(&(PVOID&) o_SetResidencyPriority, hkSetResidencyPriority);

        if (o_CreateCommittedResource != nullptr)
            DetourAttach(&(PVOID&) o_CreateCommittedResource, hkCreateCommittedResource);
        if (o_CreateHeap != nullptr)
            DetourAttach(&(PVOID&) o_CreateHeap, hkCreateHeap);
        if (o_MakeResident != nullptr)
            DetourAttach(&(PVOID&) o_MakeResident, hkMakeResident);
        if (o_Evict != nullptr)
            DetourAttach(&(PVOID&) o_Evict, hkEvict);
        if (o_EnqueueMakeResident != nullptr)
            DetourAttach(&(PVOID&) o_EnqueueMakeResident, hkEnqueueMakeResident);
        if (o_CreatePlacedResource != nullptr)
            DetourAttach(&(PVOID&) o_CreatePlacedResource, hkCreatePlacedResource);

        if (ueSpoof)
        {
            LOG_DEBUG("UE spoofing for Intel Atomics64 enabled, applying detours");

            if (o_CheckFeatureSupport != nullptr)
                DetourAttach(&(PVOID&) o_CheckFeatureSupport, hkCheckFeatureSupport);

            if (o_GetResourceAllocationInfo != nullptr)
                DetourAttach(&(PVOID&) o_GetResourceAllocationInfo, hkGetResourceAllocationInfo);
        }

        auto detourResult = DetourTransactionCommit();
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to detour ID3D12Device methods, error: {:X}", detourResult);
            o_CreateSampler = nullptr;
            o_CreateSampler2 = nullptr;
            o_CheckFeatureSupport = nullptr;
            o_CreateRootSignature = nullptr;
            o_CreateComputePipelineState = nullptr;
            o_CreateCommittedResource = nullptr;
            o_CreateHeap = nullptr;
            o_MakeResident = nullptr;
            o_Evict = nullptr;
            o_EnqueueMakeResident = nullptr;
            o_CreatePlacedResource = nullptr;
            o_GetResourceAllocationInfo = nullptr;
        }
        else if (rit)
        {
            LOG_INFO("GTXLab RIT enabled: committed={} explicit_heap={} placed={} min_KiB={} max_live_records={}",
                     o_CreateCommittedResource != nullptr, o_CreateHeap != nullptr, o_CreatePlacedResource != nullptr,
                     RitMinBytes / 1024, RitMaxRecords);
            LOG_INFO("GTXLab residency hooks: make_resident={} evict={} enqueue={}",
                     o_MakeResident != nullptr, o_Evict != nullptr, o_EnqueueMakeResident != nullptr);
        }
    }

    HookToCommandList(InDevice);

    if (State::Instance().activeFgInput == FGInput::Upscaler &&
        !Config::Instance()->FGDisableHUDFix.value_or_default() &&
        State::Instance().swapchainInteropApi == SwapchainInteropApi::None)
    {
        ResTrack_Dx12::HookDevice(InDevice);
    }
    else if (Config::Instance()->ForceHDR.value_or_default() && o_CreateShaderResourceView == nullptr)
    {
        // ResTrack forces these itself
        o_CreateShaderResourceView = (PFN_CreateShaderResourceView) pVTable[18];
        o_CreateUnorderedAccessView = (PFN_CreateUnorderedAccessView) pVTable[19];
        o_CreateRenderTargetView = (PFN_CreateRenderTargetView) pVTable[20];

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&(PVOID&) o_CreateShaderResourceView, hkCreateShaderResourceView);
        DetourAttach(&(PVOID&) o_CreateUnorderedAccessView, hkCreateUnorderedAccessView);
        DetourAttach(&(PVOID&) o_CreateRenderTargetView, hkCreateRenderTargetView);

        if (DetourTransactionCommit() != NO_ERROR)
        {
            LOG_ERROR("Failed to detour view creation for ForceHDR");
            o_CreateShaderResourceView = nullptr;
            o_CreateUnorderedAccessView = nullptr;
            o_CreateRenderTargetView = nullptr;
        }
    }

    if (State::Instance().activeFgOutput == FGOutput::DLSSG && !State::Instance().creatingD3DDevice &&
        StreamlineProxy::LoadStreamline())
    {
        // RDR2 probes D3D12 before starting its Vulkan renderer. slInit chooses an API for
        // the lifetime of the process. The real DX12 swapchain path (DLSSG_Dx12's ctor)
        // still calls InitWithD3D12; Vulkan selects its API in CreateFGFeature instead.
        if (State::Instance().gameQuirks & GameQuirk::DeferStreamlineUntilRenderApi)
        {
            LOG_INFO("Deferring Streamline API selection for RDR2's D3D12 device");
            // The custom DLL used to load during the eager slInit. Preserve its early
            // hook installation WITHOUT selecting a render API: XeMFG needs to see
            // vkCreateInstance as well as vkCreateDevice. Loading it from either of
            // those callbacks is too late for the call already in progress.
            if (State::Instance().activeFgNvngx == FGNvngxReplacement::Custom)
            {
                // A provider may create D3D12 devices during load. Do not recursively
                // load it or wait on a once_flag owned by this same thread.
                static std::atomic_bool preloadStarted { false };
                if (!preloadStarted.exchange(true))
                {
                    const auto& name = State::Instance().activeFgNvngxCustom;
                    LOG_INFO("Preloading custom DLSSG {} before RDR2 selects its rendering API", name);
                    if (!CustomProviders::Load(name, CustomProviders::Kind::Dlssg))
                        LOG_ERROR("Custom DLSSG preload failed; check the provider path and restart the game");
                }
            }
        }
        // Its Streamline device follows the game's device creations (hkD3D12CreateDevice)
        else if (State::Instance().gameQuirks & GameQuirk::CreateSLOnThe2ndDevice)
            StreamlineProxy::InitWithD3D12(InDevice);

        // Only slInit here, this can be a device the game probes with. The swapchain's device is the one Streamline
        // gets (DLSSG_Dx12).
        else
            StreamlineProxy::PrepareD3D12();
    }
}

static void UnhookDevice()
{
    LOG_FUNC();

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (o_CreateSampler != nullptr)
        DetourDetach(&(PVOID&) o_CreateSampler, hkCreateSampler);

    if (o_CreateSampler2 != nullptr)
        DetourDetach(&(PVOID&) o_CreateSampler2, hkCreateSampler2);

    if (o_CreateComputePipelineState != nullptr)
        DetourDetach(&(PVOID&) o_CreateComputePipelineState, hkCreateComputePipelineState);

    if (o_CreateRootSignature != nullptr)
        DetourDetach(&(PVOID&) o_CreateRootSignature, hkCreateRootSignature);

    if (o_CheckFeatureSupport != nullptr)
        DetourDetach(&(PVOID&) o_CheckFeatureSupport, hkCheckFeatureSupport);

    if (o_CreateCommittedResource != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource, hkCreateCommittedResource);

    if (o_CreateHeap != nullptr)
        DetourDetach(&(PVOID&) o_CreateHeap, hkCreateHeap);
    if (o_MakeResident != nullptr)
        DetourDetach(&(PVOID&) o_MakeResident, hkMakeResident);
    if (o_Evict != nullptr)
        DetourDetach(&(PVOID&) o_Evict, hkEvict);
    if (o_EnqueueMakeResident != nullptr)
        DetourDetach(&(PVOID&) o_EnqueueMakeResident, hkEnqueueMakeResident);

    if (o_CreatePlacedResource != nullptr)
        DetourDetach(&(PVOID&) o_CreatePlacedResource, hkCreatePlacedResource);

    if (o_GetResourceAllocationInfo != nullptr)
        DetourDetach(&(PVOID&) o_GetResourceAllocationInfo, hkGetResourceAllocationInfo);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to unhook ID3D12Device methods, error: {:X}", detourResult);
    }
    else
    {
        o_CreateSampler = nullptr;
        o_CreateSampler2 = nullptr;
        o_CreateComputePipelineState = nullptr;
        o_CheckFeatureSupport = nullptr;
        o_CreateCommittedResource = nullptr;
        o_CreateHeap = nullptr;
        o_MakeResident = nullptr;
        o_Evict = nullptr;
        o_EnqueueMakeResident = nullptr;
        o_CreatePlacedResource = nullptr;
        o_GetResourceAllocationInfo = nullptr;
    }

    UnhookD3D12DeviceRelease();
    ResTrack_Dx12::ReleaseDeviceHooks();
}

void D3D12Hooks::Hook()
{
    std::lock_guard<std::mutex> lock(hookMutex);

    LOG_DEBUG("");

    if (o_D3D12CreateDevice == nullptr)
        o_D3D12CreateDevice = D3d12Proxy::Hook_D3D12CreateDevice(hkD3D12CreateDevice);

    if (o_D3D12SerializeRootSignature == nullptr)
        o_D3D12SerializeRootSignature = D3d12Proxy::Hook_D3D12SerializeRootSignature(hkD3D12SerializeRootSignature);

    if (o_D3D12SerializeVersionedRootSignature == nullptr)
        o_D3D12SerializeVersionedRootSignature =
            D3d12Proxy::Hook_D3D12SerializeVersionedRootSignature(hkD3D12SerializeVersionedRootSignature);
}

void D3D12Hooks::HookAgility(HMODULE module)
{
    std::lock_guard<std::mutex> lock(agilityMutex);

    if (module == nullptr || o_D3D12GetInterface != nullptr)
        return;

    LOG_DEBUG("Hooking D3D12GetInterface from D3D12 Agility SDK");

    o_D3D12GetInterface = (PFN_D3D12GetInterface) KernelBaseProxy::GetProcAddress_()(module, "D3D12GetInterface");

    if (o_D3D12GetInterface != nullptr)
    {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&(PVOID&) o_D3D12GetInterface, hkD3D12GetInterface);
        auto detourResult = DetourTransactionCommit();
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to detour D3D12GetInterface, error: {:X}", detourResult);
            o_D3D12GetInterface = nullptr;
        }
    }
}

void D3D12Hooks::Unhook()
{
    if (o_D3D12CreateDevice == nullptr)
        return;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (o_CreateSampler != nullptr)
        DetourDetach(&(PVOID&) o_CreateSampler, hkCreateSampler);

    if (o_CreateSampler2 != nullptr)
        DetourDetach(&(PVOID&) o_CreateSampler2, hkCreateSampler2);

    if (o_CreateComputePipelineState != nullptr)
        DetourDetach(&(PVOID&) o_CreateComputePipelineState, hkCreateComputePipelineState);

    if (o_CheckFeatureSupport != nullptr)
        DetourDetach(&(PVOID&) o_CheckFeatureSupport, hkCheckFeatureSupport);

    if (o_CreateCommittedResource != nullptr)
        DetourDetach(&(PVOID&) o_CreateCommittedResource, hkCreateCommittedResource);

    if (o_CreateHeap != nullptr)
        DetourDetach(&(PVOID&) o_CreateHeap, hkCreateHeap);
    if (o_MakeResident != nullptr)
        DetourDetach(&(PVOID&) o_MakeResident, hkMakeResident);
    if (o_Evict != nullptr)
        DetourDetach(&(PVOID&) o_Evict, hkEvict);
    if (o_EnqueueMakeResident != nullptr)
        DetourDetach(&(PVOID&) o_EnqueueMakeResident, hkEnqueueMakeResident);

    if (o_CreatePlacedResource != nullptr)
        DetourDetach(&(PVOID&) o_CreatePlacedResource, hkCreatePlacedResource);

    if (o_GetResourceAllocationInfo != nullptr)
        DetourDetach(&(PVOID&) o_GetResourceAllocationInfo, hkGetResourceAllocationInfo);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to unhook ID3D12Device methods, error: {:X}", detourResult);
    }
    else
    {
        o_CreateSampler = nullptr;
        o_CreateSampler2 = nullptr;
        o_CreateComputePipelineState = nullptr;
        o_CheckFeatureSupport = nullptr;
        o_CreateCommittedResource = nullptr;
        o_CreateHeap = nullptr;
        o_MakeResident = nullptr;
        o_Evict = nullptr;
        o_EnqueueMakeResident = nullptr;
        o_CreatePlacedResource = nullptr;
        o_GetResourceAllocationInfo = nullptr;
    }

    UnhookD3D12DeviceRelease();
}

void D3D12Hooks::HookDevice(ID3D12Device* device) { HookToDevice(device); }

void D3D12Hooks::CaptureDevice(ID3D12CommandQueue* queue)
{
    ID3D12Device* device = nullptr;
    if (queue->GetDevice(IID_PPV_ARGS(&device)) != S_OK || device == nullptr)
        return;

    if (State::Instance().currentD3D12Device != device)
    {
        LOG_INFO("Captured D3D12 device from command queue: {:X}", (size_t) device);
        State::Instance().currentD3D12Device = device;
        HookToDevice(device);
    }

    device->Release();
}

