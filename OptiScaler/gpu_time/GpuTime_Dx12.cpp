#include "pch.h"
#include "GpuTime_Dx12.h"

#include <State.h>
#include <misc/DeferredRelease.h>

#include <include/d3dx/d3dx12.h>

GpuTime_Dx12::GpuTime_Dx12(ID3D12Device* device)
{
    if (device == nullptr)
    {
        LOG_ERROR("GpuTime_Dx12 created with nullptr device");
        return;
    }

    // Reserve start, optional shared boundary, and end for each in-flight slot
    D3D12_QUERY_HEAP_DESC queryHeapDesc = {};
    queryHeapDesc.Count = QUERY_BUFFER_COUNT * QUERIES_PER_SLOT;
    queryHeapDesc.NodeMask = 0;
    queryHeapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;

    auto result = device->CreateQueryHeap(&queryHeapDesc, IID_PPV_ARGS(&_queryHeap));

    if (result != S_OK)
    {
        LOG_ERROR("CreateQueryHeap error: {:X}", (UINT) result);
        return;
    }

    // Create a readback buffer large enough for all frames
    const auto bufferDesc = CD3DX12_RESOURCE_DESC::Buffer(QUERY_BUFFER_COUNT * QUERIES_PER_SLOT * sizeof(UINT64));
    D3D12_HEAP_PROPERTIES heapProps = {};
    heapProps.Type = D3D12_HEAP_TYPE_READBACK;

    result = device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&_readbackBuffer));

    if (result != S_OK)
    {
        LOG_ERROR("CreateCommittedResource error: {:X}", (UINT) result);
        return;
    }

    _init = true;
}

GpuTime_Dx12::~GpuTime_Dx12()
{
    DeferredRelease::Release(_queryHeap);
    DeferredRelease::Release(_readbackBuffer);
}

void GpuTime_Dx12::Start(ID3D12GraphicsCommandList* cmdList)
{
    if (_init && _queryHeap != nullptr)
    {
        _currentFrameIndex = (_currentFrameIndex + 1) % QUERY_BUFFER_COUNT;

        _split = false;
        cmdList->EndQuery(_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, _currentFrameIndex * QUERIES_PER_SLOT);
    }
}

void GpuTime_Dx12::Split(ID3D12GraphicsCommandList* cmdList)
{
    if (_init && _queryHeap != nullptr)
    {
        cmdList->EndQuery(_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, _currentFrameIndex * QUERIES_PER_SLOT + 1);
        _split = true;
    }
}

void GpuTime_Dx12::End(ID3D12GraphicsCommandList* cmdList)
{
    if (_init && _queryHeap != nullptr)
    {
        const UINT first = _currentFrameIndex * QUERIES_PER_SLOT;
        const UINT count = _split ? 3u : 2u;
        cmdList->EndQuery(_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, first + count - 1);
        cmdList->ResolveQueryData(_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, first, count, _readbackBuffer,
                                  first * sizeof(UINT64));
        _pending[_currentFrameIndex] = count;
    }
}

std::optional<double> GpuTime_Dx12::ReadGpuTime(ID3D12CommandQueue* commandQueue, std::optional<double>* second)
{
    if (second)
        second->reset();
    if (!_init || !_queryHeap || !_readbackBuffer || !commandQueue)
        return std::nullopt;

    // The two- and three-timestamp layouts can alternate. Use the resolved
    // slot's own count, never the layout selected for the current frame.
    const auto slot = (_currentFrameIndex + 1) % QUERY_BUFFER_COUNT;
    const auto count = _pending[slot];
    if (!count)
        return std::nullopt;
    _pending[slot] = 0;

    UINT64 frequency = 0;
    // Timestamp frequency belongs to a queue. Keep the owning identity
    // for at most one queue per timer and refresh every 64 reads.
    // Do not alter query placement, pending slots or readback semantics.
    if (State::Instance().gameName == "Starfield")
    {
        if (_clockQueue.Get() != commandQueue || !_clockFrequency || _clockReads >= 63)
        {
            _clockQueue.Reset();
            _clockFrequency = 0;
            _clockReads = 0;
            if (FAILED(commandQueue->GetTimestampFrequency(&frequency)) || frequency == 0)
                return std::nullopt;
            _clockQueue = commandQueue;
            _clockFrequency = frequency;
        }
        else
        {
            frequency = _clockFrequency;
            ++_clockReads;
        }
    }
    else if (FAILED(commandQueue->GetTimestampFrequency(&frequency)) || frequency == 0)
        return std::nullopt;

    const auto first = slot * QUERIES_PER_SLOT;
    D3D12_RANGE readRange = { first * sizeof(UINT64), (first + count) * sizeof(UINT64) };
    UINT64* data = nullptr;
    if (FAILED(_readbackBuffer->Map(0, &readRange, reinterpret_cast<void**>(&data))))
        return std::nullopt;

    const UINT64 start = data ? data[first] : 0;
    const UINT64 boundary = data ? data[first + 1] : 0;
    const UINT64 finish = data && count == 3 ? data[first + 2] : boundary;
    D3D12_RANGE writeRange = { 0, 0 };
    _readbackBuffer->Unmap(0, &writeRange);
    if (!data || boundary < start || finish < boundary)
        return std::nullopt;

    const double msPerTick = 1000.0 / static_cast<double>(frequency);
    if (second && count == 3)
        *second = (finish - boundary) * msPerTick;
    return (boundary - start) * msPerTick;
}
