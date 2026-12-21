#pragma once
#include "SysUtils.h"
#include <d3d12.h>
#include <wrl/client.h>

class GpuTime_Dx12
{
    static constexpr int QUERY_BUFFER_COUNT = 3;
    // A third timestamp lets adjacent stages share the middle boundary.
    static constexpr int QUERIES_PER_SLOT = 3;

    ID3D12QueryHeap* _queryHeap = nullptr;
    ID3D12Resource* _readbackBuffer = nullptr;
    std::array<unsigned, QUERY_BUFFER_COUNT> _pending {};
    bool _split = false;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> _clockQueue;
    UINT64 _clockFrequency = 0;
    unsigned _clockReads = 0;

    int _currentFrameIndex = 0;
    bool _init = false;

  public:
    GpuTime_Dx12(ID3D12Device* device);
    ~GpuTime_Dx12();

    void Start(ID3D12GraphicsCommandList* cmdList);

    // Advance by one real evaluation even if no query was submitted.
    // Never reuse the old measurement from an unsampled ring slot.
    void Skip()
    {
        if (_init && _queryHeap)
        {
            _currentFrameIndex = (_currentFrameIndex + 1) % QUERY_BUFFER_COUNT;
            _pending[_currentFrameIndex] = 0;
            _split = false;
        }
    }
    void Split(ID3D12GraphicsCommandList* cmdList);
    void End(ID3D12GraphicsCommandList* cmdList);

    std::optional<double> ReadGpuTime(ID3D12CommandQueue* commandQueue, std::optional<double>* second = nullptr);
};

class ScopedGpuTime_Dx12
{
    GpuTime_Dx12* _gpuTime;
    ID3D12GraphicsCommandList* _cmdList;

  public:
    ScopedGpuTime_Dx12(GpuTime_Dx12* gpuTime, ID3D12GraphicsCommandList* cmdList) : _gpuTime(gpuTime), _cmdList(cmdList)
    {
        if (_gpuTime && _cmdList)
            _gpuTime->Start(_cmdList);
    }

    ~ScopedGpuTime_Dx12()
    {
        if (_gpuTime && _cmdList)
            _gpuTime->End(_cmdList);
    }
};
