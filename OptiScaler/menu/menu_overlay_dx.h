#pragma once

#include "SysUtils.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>

namespace MenuOverlayDx
{
ID3D12GraphicsCommandList* MenuCommandList();
void CleanupRenderTarget(bool clearQueue, HWND hWnd);
void Present(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
             const DXGI_PRESENT_PARAMETERS* pPresentParameters, IUnknown* pDevice, HWND hWnd, bool isUWP,
             ID3D12CommandQueue* knownQueue = nullptr, ID3D12CommandQueue* resolvedQueue = nullptr,
             ID3D12Device* resolvedDevice = nullptr);
void ApplyThemeStyle();
} // namespace MenuOverlayDx
