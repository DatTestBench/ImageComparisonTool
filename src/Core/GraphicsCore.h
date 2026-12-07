#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

enum class OutputMode { SDR = 0, scRGB = 1, HDR10 = 2 };

struct DisplayInfo
{
	bool hdrEnabled = false;
	std::optional<float> maxNits;  // Peak of the last HDR display
	std::optional<float> maxFullFrameNits; // Full frame peak of the last HDR display
	std::optional<float> minNits;  // Black of the last HDR display
	float sdrWhiteNits = 203.f;  // Reasonable default if lookup fails
	std::string name;
};

struct SrvSlot
{
	D3D12_CPU_DESCRIPTOR_HANDLE cpu { };
	D3D12_GPU_DESCRIPTOR_HANDLE gpu { };
};

struct RenderTarget
{
	ComPtr<ID3D12Resource> resource;
	D3D12_CPU_DESCRIPTOR_HANDLE rtv { };
	SrvSlot srv;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT rtvSlot = 0;
};

// Owns the device, queue, swap chain and per-frame state. Plays the role of MiniEngine's
// Graphics namespace (GraphicsCore, CommandListManager, Display), without its generality.
class GraphicsCore
{
public:

	static constexpr UINT kFramesInFlight = 2;
	static constexpr UINT kBackBuffers = 3;
	static constexpr UINT kAppRenderTargets = 3;  // RTV slots available to the app.

	// Sizes the swap chain explicitly, since a window created minimized has an empty client area.
	bool Init(HWND window, UINT width, UINT height, bool enableDebugLayer, std::string& error);
	void Shutdown();

	// Blocks until the frame's previous use is complete. Returns an open command list.
	ID3D12GraphicsCommandList* BeginFrame();
	void EndFrame(bool vsync);
	void WaitIdle();

	void Resize(UINT width, UINT height);
	bool SetOutputMode(OutputMode mode);
	OutputMode GetOutputMode() const { return m_OutputMode; }
	DXGI_FORMAT BackBufferFormat() const;
	static DXGI_FORMAT FormatForMode(OutputMode mode);

	// Reads the display under the window before Init, so that the output mode can be chosen, and the window painted to
	// match it, before the device exists.
	void QueryDisplay(HWND window);
	// Re-queries the display under the window. Returns true when its description changed.
	bool RefreshDisplayInfo();
	// Re-reads the SDR white level of the display that RefreshDisplayInfo last found. Cheap enough for every frame.
	void RefreshSDRWhiteLevel();
	const DisplayInfo & Display() const { return m_Display; }

	ID3D12Device* Device() const { return m_Device.Get(); }
	ID3D12CommandQueue* Queue() const { return m_Queue.Get(); }
	ID3D12DescriptorHeap* SrvHeap() const { return m_SrvHeap.Get(); }
	ID3D12Resource* CurrentBackBuffer() const { return m_BackBuffers[m_BackBufferIndex].Get(); }
	D3D12_CPU_DESCRIPTOR_HANDLE CurrentBackBufferRtv() const;
	UINT Width() const { return m_Width; }
	UINT Height() const { return m_Height; }
	UINT FrameIndex() const { return m_FrameIndex; }

	SrvSlot AllocSrv();
	void FreeSrv(D3D12_CPU_DESCRIPTOR_HANDLE cpu);

	// Copies data into the current frame's upload ring. Valid until this frame slot comes around again.
	D3D12_GPU_VIRTUAL_ADDRESS AllocConstants(const void* data, size_t size);

	// Records and submits work, then blocks until the GPU finishes it.
	void ExecuteImmediate(const std::function<void(ID3D12GraphicsCommandList*)>& record);

	// srv must already be allocated; rtvSlot < kAppRenderTargets.
	void CreateRenderTarget(RenderTarget& target, UINT width, UINT height, DXGI_FORMAT format, UINT rtvSlot,
	                        const wchar_t* name);

	ComPtr<ID3D12Resource> CreateBuffer(D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_STATES state);

	// Drains debug layer messages to the log. Returns the running count of errors.
	int PumpDebugMessages();

private:

	void CreateBackBufferViews();
	void ReleaseBackBuffers();
	void ApplyColorSpace();

	HWND m_Window = nullptr;
	ComPtr<IDXGIFactory6> m_Factory;
	ComPtr<ID3D12Device> m_Device;
	ComPtr<ID3D12InfoQueue> m_InfoQueue;
	ComPtr<ID3D12CommandQueue> m_Queue;
	ComPtr<IDXGISwapChain4> m_SwapChain;
	ComPtr<ID3D12Resource> m_BackBuffers[kBackBuffers];
	ComPtr<ID3D12DescriptorHeap> m_RtvHeap;
	ComPtr<ID3D12DescriptorHeap> m_SrvHeap;
	UINT m_RtvSize = 0;
	UINT m_SrvSize = 0;
	std::vector<UINT> m_FreeSrvs;

	struct Frame
	{
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12Resource> upload;
		unsigned char* uploadPtr = nullptr;
		UINT64 uploadOffset = 0;
		UINT64 fenceValue = 0;
	};
	Frame m_Frames[kFramesInFlight];
	ComPtr<ID3D12GraphicsCommandList> m_CommandList;

	ComPtr<ID3D12CommandAllocator> m_ImmediateAllocator;
	ComPtr<ID3D12GraphicsCommandList> m_ImmediateList;

	ComPtr<ID3D12Fence> m_Fence;
	HANDLE m_FenceEvent = nullptr;
	UINT64 m_NextFenceValue = 1;

	UINT m_FrameIndex = 0;
	UINT m_BackBufferIndex = 0;
	UINT m_Width = 0;
	UINT m_Height = 0;
	bool m_TearingSupported = false;
	OutputMode m_OutputMode = OutputMode::SDR;
	DisplayInfo m_Display;
	bool m_DisplayTargetFound = false;
	LUID m_DisplayTargetAdapter { };
	UINT32 m_DisplayTargetId = 0;
	int m_DebugErrors = 0;
};

// A transition barrier for every subresource of a resource.
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after);

// Decodes a half float, as read back from an RGBA16F target.
float HalfToFloat(uint16_t h);
