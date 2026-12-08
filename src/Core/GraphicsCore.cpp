#include "Core/GraphicsCore.h"

#include "Core/Log.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

namespace
{

constexpr UINT kSrvHeapSize = 128;
constexpr UINT64 kUploadRingSize = 1024 * 1024;
constexpr UINT kSwapChainFlagsBase = 0;

std::string HrString(HRESULT hr)
{
	return std::format("0x{:08X}", static_cast<unsigned long>(hr));
}

}  // namespace

DXGI_FORMAT GraphicsCore::FormatForMode(OutputMode mode)
{
	return mode == OutputMode::scRGB ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
}

DXGI_FORMAT GraphicsCore::BackBufferFormat() const { return FormatForMode(m_OutputMode); }

bool GraphicsCore::Init(HWND window, UINT width, UINT height, bool enableDebugLayer, std::string& error)
{
	m_Window = window;
	UINT factoryFlags = 0;
	if (enableDebugLayer)
	{
		ComPtr<ID3D12Debug> debug;
		if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
		{
			debug->EnableDebugLayer();
			factoryFlags = DXGI_CREATE_FACTORY_DEBUG;
		}
		else
		{
			Log("D3D12 debug layer unavailable (install Graphics Tools optional feature)");
		}
	}

	HRESULT hr = CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_Factory));
	if (FAILED(hr))
	{
		error = "CreateDXGIFactory2 failed: " + HrString(hr);
		return false;
	}

	ComPtr<IDXGIAdapter1> adapter;
	for (UINT i = 0;
	     m_Factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) !=
	     DXGI_ERROR_NOT_FOUND;
	     ++i)
	{
		DXGI_ADAPTER_DESC1 desc;
		adapter->GetDesc1(&desc);
		if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
			continue;
		if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&m_Device))))
		{
			char name[128];
			WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
			Log("GPU: {}", name);
			break;
		}
	}
	if (!m_Device)
	{
		error = "No D3D12 feature level 12_0 adapter found";
		return false;
	}

	if (enableDebugLayer && SUCCEEDED(m_Device.As(&m_InfoQueue)))
	{
		m_InfoQueue->SetMuteDebugOutput(FALSE);
		// A clear to another color than the optimized one is only slower, and the scene's follows the theme.
		D3D12_MESSAGE_ID denied[] = { D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE };
		D3D12_INFO_QUEUE_FILTER filter = { };
		filter.DenyList.NumIDs = UINT(std::size(denied));
		filter.DenyList.pIDList = denied;
		m_InfoQueue->AddStorageFilterEntries(&filter);
	}

	const D3D12_COMMAND_QUEUE_DESC queueDesc = { D3D12_COMMAND_LIST_TYPE_DIRECT };
	m_Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_Queue));

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc = { };
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heapDesc.NumDescriptors = kBackBuffers + kAppRenderTargets;
	m_Device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_RtvHeap));
	m_RtvSize = m_Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = kSrvHeapSize;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	m_Device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_SrvHeap));
	m_SrvSize = m_Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	for (UINT i = kSrvHeapSize; i > 0; --i)
		m_FreeSrvs.push_back(i - 1);

	for (Frame& frame : m_Frames)
	{
		m_Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator));
		frame.upload = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, kUploadRingSize, D3D12_RESOURCE_STATE_GENERIC_READ);
		frame.upload->Map(0, nullptr, reinterpret_cast<void**>(&frame.uploadPtr));
	}
	m_Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_Frames[0].allocator.Get(), nullptr, IID_PPV_ARGS(&m_CommandList));
	m_CommandList->Close();

	m_Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_ImmediateAllocator));
	m_Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_ImmediateAllocator.Get(), nullptr, IID_PPV_ARGS(&m_ImmediateList));
	m_ImmediateList->Close();

	m_Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_Fence));
	m_FenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

	BOOL tearing = FALSE;
	m_Factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
	m_TearingSupported = tearing != FALSE;

	m_Width = std::max<UINT>(width, 1);
	m_Height = std::max<UINT>(height, 1);

	DXGI_SWAP_CHAIN_DESC1 swapDesc = { };
	swapDesc.Width = m_Width;
	swapDesc.Height = m_Height;
	swapDesc.Format = BackBufferFormat();
	swapDesc.SampleDesc.Count = 1;
	swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapDesc.BufferCount = kBackBuffers;
	swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	swapDesc.Scaling = DXGI_SCALING_NONE; // Prevent stretching when resizing the window.
	swapDesc.Flags = m_TearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : kSwapChainFlagsBase;

	ComPtr<IDXGISwapChain1> swapChain;
	hr = m_Factory->CreateSwapChainForHwnd(m_Queue.Get(), window, &swapDesc, nullptr, nullptr, &swapChain);
	if (FAILED(hr))
	{
		error = "CreateSwapChainForHwnd failed: " + HrString(hr);
		return false;
	}
	m_Factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
	swapChain.As(&m_SwapChain);
	m_BackBufferIndex = m_SwapChain->GetCurrentBackBufferIndex();
	CreateBackBufferViews();
	ApplyColorSpace();
	RefreshDisplayInfo();
	return true;
}

void GraphicsCore::QueryDisplay(HWND window)
{
	m_Window = window;
	// Init replaces this factory with its own.
	if (!m_Factory && FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&m_Factory))))
		return;
	RefreshDisplayInfo();
}

void GraphicsCore::Shutdown()
{
	if (!m_Device)
		return;
	WaitIdle();
	if (m_FenceEvent)
		CloseHandle(m_FenceEvent);
	m_FenceEvent = nullptr;
}

ID3D12GraphicsCommandList* GraphicsCore::BeginFrame()
{
	Frame& frame = m_Frames[m_FrameIndex];
	if (m_Fence->GetCompletedValue() < frame.fenceValue)
	{
		m_Fence->SetEventOnCompletion(frame.fenceValue, m_FenceEvent);
		WaitForSingleObject(m_FenceEvent, INFINITE);
	}
	frame.allocator->Reset();
	m_CommandList->Reset(frame.allocator.Get(), nullptr);
	frame.uploadOffset = 0;
	m_BackBufferIndex = m_SwapChain->GetCurrentBackBufferIndex();

	ID3D12DescriptorHeap* heaps[] = { m_SrvHeap.Get() };
	m_CommandList->SetDescriptorHeaps(1, heaps);
	return m_CommandList.Get();
}

void GraphicsCore::EndFrame(bool vsync)
{
	m_CommandList->Close();
	ID3D12CommandList* lists[] = { m_CommandList.Get() };
	m_Queue->ExecuteCommandLists(1, lists);

	const UINT flags = (!vsync && m_TearingSupported) ? DXGI_PRESENT_ALLOW_TEARING : 0;
	const HRESULT hr = m_SwapChain->Present(vsync ? 1 : 0, flags);
	if (FAILED(hr))
	{
		Log("Present failed: {} (device removed reason {})", HrString(hr), HrString(m_Device->GetDeviceRemovedReason()));
	}

	m_Frames[m_FrameIndex].fenceValue = m_NextFenceValue;
	m_Queue->Signal(m_Fence.Get(), m_NextFenceValue++);
	m_FrameIndex = (m_FrameIndex + 1) % kFramesInFlight;
}

void GraphicsCore::WaitIdle()
{
	const UINT64 value = m_NextFenceValue++;
	m_Queue->Signal(m_Fence.Get(), value);
	if (m_Fence->GetCompletedValue() < value)
	{
		m_Fence->SetEventOnCompletion(value, m_FenceEvent);
		WaitForSingleObject(m_FenceEvent, INFINITE);
	}
}

void GraphicsCore::CreateBackBufferViews()
{
	const D3D12_CPU_DESCRIPTOR_HANDLE start = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
	for (UINT i = 0; i < kBackBuffers; ++i)
	{
		m_SwapChain->GetBuffer(i, IID_PPV_ARGS(&m_BackBuffers[i]));
		m_Device->CreateRenderTargetView(m_BackBuffers[i].Get(), nullptr, { start.ptr + SIZE_T(i) * m_RtvSize });
	}
}

void GraphicsCore::ReleaseBackBuffers()
{
	for (auto& buffer : m_BackBuffers)
		buffer.Reset();
}

D3D12_CPU_DESCRIPTOR_HANDLE GraphicsCore::CurrentBackBufferRtv() const
{
	return { m_RtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(m_BackBufferIndex) * m_RtvSize };
}

void GraphicsCore::ApplyColorSpace()
{
	const DXGI_COLOR_SPACE_TYPE colorSpace =
	m_OutputMode == OutputMode::scRGB ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
	: m_OutputMode == OutputMode::HDR10 ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
	: DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
	UINT support = 0;
	if (SUCCEEDED(m_SwapChain->CheckColorSpaceSupport(colorSpace, &support)) &&
	    (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
	{
		m_SwapChain->SetColorSpace1(colorSpace);
	}
	else
	{
		Log("Swap chain does not support the requested color space");
	}
}

void GraphicsCore::Resize(UINT width, UINT height)
{
	width = std::max<UINT>(width, 1);
	height = std::max<UINT>(height, 1);
	if (width == m_Width && height == m_Height)
		return;
	WaitIdle();
	ReleaseBackBuffers();
	m_Width = width;
	m_Height = height;
	m_SwapChain->ResizeBuffers(kBackBuffers, width, height, BackBufferFormat(),
	                           m_TearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : kSwapChainFlagsBase);
	m_BackBufferIndex = m_SwapChain->GetCurrentBackBufferIndex();
	CreateBackBufferViews();
}

bool GraphicsCore::SetOutputMode(OutputMode mode)
{
	if (mode == m_OutputMode)
		return true;
	// Before Init, the swap chain is then created in this mode.
	if (!m_SwapChain)
	{
		m_OutputMode = mode;
		return true;
	}
	WaitIdle();
	ReleaseBackBuffers();
	m_OutputMode = mode;
	const HRESULT hr =
	m_SwapChain->ResizeBuffers(kBackBuffers, m_Width, m_Height, BackBufferFormat(),
	                           m_TearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : kSwapChainFlagsBase);
	m_BackBufferIndex = m_SwapChain->GetCurrentBackBufferIndex();
	CreateBackBufferViews();
	ApplyColorSpace();
	return SUCCEEDED(hr);
}

namespace
{

// DXGI doesn't expose the SDR white level, so this finds the display config target of the given GDI device name.
// This then gets used later in RefreshSDRWhiteLevel.
bool FindDisplayTarget(const std::wstring& deviceName, LUID& adapter, UINT32& id)
{
	std::vector<DISPLAYCONFIG_PATH_INFO> paths;
	std::vector<DISPLAYCONFIG_MODE_INFO> modes;
	LONG result;
	do
	{
		UINT pathCount = 0, modeCount = 0;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
			return false;
		paths.resize(pathCount);
		modes.resize(modeCount);
		result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
		paths.resize(pathCount);
	}
	while (result == ERROR_INSUFFICIENT_BUFFER);  // The configuration changed between the two calls.
	if (result != ERROR_SUCCESS)
		return false;

	for (const DISPLAYCONFIG_PATH_INFO& path : paths)
	{
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source = { };
		source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		source.header.size = sizeof(source);
		source.header.adapterId = path.sourceInfo.adapterId;
		source.header.id = path.sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || deviceName != source.viewGdiDeviceName)
			continue;

		adapter = path.targetInfo.adapterId;
		id = path.targetInfo.id;
		return true;
	}
	return false;
}

// The monitor's model name, as shown in Windows display settings. Empty for some built-in and virtual displays.
std::string MonitorFriendlyName(LUID adapter, UINT32 id)
{
	DISPLAYCONFIG_TARGET_DEVICE_NAME target = { };
	target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
	target.header.size = sizeof(target);
	target.header.adapterId = adapter;
	target.header.id = id;
	if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS)
		return { };
	char name[3 * std::size(target.monitorFriendlyDeviceName)];
	WideCharToMultiByte(CP_UTF8, 0, target.monitorFriendlyDeviceName, -1, name, sizeof(name), nullptr, nullptr);
	return name;
}

}  // namespace

void GraphicsCore::RefreshSDRWhiteLevel()
{
	if (!m_DisplayTargetFound)
		return;
	DISPLAYCONFIG_SDR_WHITE_LEVEL level = { };
	level.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
	level.header.size = sizeof(level);
	level.header.adapterId = m_DisplayTargetAdapter;
	level.header.id = m_DisplayTargetId;
	if (DisplayConfigGetDeviceInfo(&level.header) != ERROR_SUCCESS)
		return;
	// In thousandths of the nominal 80 nits.
	m_Display.sdrWhiteNits = float(level.SDRWhiteLevel) / 1000.f * 80.f;
}

bool GraphicsCore::RefreshDisplayInfo()
{
	// A stale factory reports stale HDR state, so a fresh one is needed after display changes.
	if (!m_Factory->IsCurrent())
	{
		ComPtr<IDXGIFactory6> fresh;
		if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fresh))))
			m_Factory = fresh;
	}

	RECT windowRect;
	GetWindowRect(m_Window, &windowRect);
	if (IsIconic(m_Window))
	{
		// A minimized window sits off screen, so use the monitor it would be restored to.
		MONITORINFO monitor = { };
		monitor.cbSize = sizeof(monitor);
		if (GetMonitorInfoW(MonitorFromWindow(m_Window, MONITOR_DEFAULTTONEAREST), &monitor))
			windowRect = monitor.rcMonitor;
	}
	LONG bestArea = -1;
	DisplayInfo best;
	std::wstring bestDevice;

	ComPtr<IDXGIAdapter1> adapter;
	for (UINT a = 0; m_Factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a)
	{
		ComPtr<IDXGIOutput> output;
		for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o)
		{
			ComPtr<IDXGIOutput6> output6;
			DXGI_OUTPUT_DESC1 desc;
			if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc)))
				continue;
			const RECT& r = desc.DesktopCoordinates;
			const LONG w = std::min(windowRect.right, r.right) - std::max(windowRect.left, r.left);
			const LONG h = std::min(windowRect.bottom, r.bottom) - std::max(windowRect.top, r.top);
			const LONG area = std::max<LONG>(w, 0) * std::max<LONG>(h, 0);
			if (area > bestArea)
			{
				bestArea = area;
				best.hdrEnabled = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
				best.maxNits = desc.MaxLuminance;
				best.maxFullFrameNits = desc.MaxFullFrameLuminance;
				best.minNits = desc.MinLuminance;
				char name[64];
				WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, name, sizeof(name), nullptr, nullptr);
				best.name = name;
				bestDevice = desc.DeviceName;
			}
		}
	}
	// In SDR, Windows still reports a value (usually 270 nits), but we don't want to use it in that case. 
	if (!best.hdrEnabled)
	{
		best.maxNits = std::nullopt;
		best.maxFullFrameNits = std::nullopt;
		best.minNits = std::nullopt;
	}

	m_DisplayTargetFound = FindDisplayTarget(bestDevice, m_DisplayTargetAdapter, m_DisplayTargetId);
	if (m_DisplayTargetFound)
	{
		if (const std::string friendlyName = MonitorFriendlyName(m_DisplayTargetAdapter, m_DisplayTargetId);
			!friendlyName.empty())
		{
			// The GDI name is "\\.\DISPLAYn", where n is the number Windows display settings shows.
			const size_t index = best.name.find_first_of("0123456789");
			best.name = index == std::string::npos
			? friendlyName
			: std::format("{} ({})", friendlyName, std::string_view(best.name).substr(index));
		}
	}

	const bool changed = best.hdrEnabled != m_Display.hdrEnabled || best.maxNits != m_Display.maxNits ||
	                     best.maxFullFrameNits != m_Display.maxFullFrameNits || best.minNits != m_Display.minNits ||
	                     best.name != m_Display.name;
	// Logged only on change, since this runs every second.
	if (changed && best.hdrEnabled && best.maxFullFrameNits > best.maxNits)
	{
		Log("{} reports a full frame luminance above its peak ({:.0f} vs {:.0f} nits). Its EDID or calibration is "
		    "likely inaccurate, so the default full frame nits is clamped to the peak.",
			best.name, best.maxFullFrameNits.value(), best.maxNits.value());
	}
	m_Display = std::move(best);
	RefreshSDRWhiteLevel();
	return changed;
}

SrvSlot GraphicsCore::AllocSrv()
{
	const UINT index = m_FreeSrvs.back();
	m_FreeSrvs.pop_back();
	SrvSlot slot;
	slot.cpu.ptr = m_SrvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * m_SrvSize;
	slot.gpu.ptr = m_SrvHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(index) * m_SrvSize;
	return slot;
}

void GraphicsCore::FreeSrv(D3D12_CPU_DESCRIPTOR_HANDLE cpu)
{
	m_FreeSrvs.push_back(UINT((cpu.ptr - m_SrvHeap->GetCPUDescriptorHandleForHeapStart().ptr) / m_SrvSize));
}

D3D12_GPU_VIRTUAL_ADDRESS GraphicsCore::AllocConstants(const void* data, size_t size)
{
	Frame& frame = m_Frames[m_FrameIndex];
	const UINT64 aligned = (size + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1) &
	                       ~UINT64(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1);
	if (frame.uploadOffset + aligned > kUploadRingSize)
	{
		Log("Upload ring exhausted");
		frame.uploadOffset = 0;
	}
	memcpy(frame.uploadPtr + frame.uploadOffset, data, size);
	const D3D12_GPU_VIRTUAL_ADDRESS address = frame.upload->GetGPUVirtualAddress() + frame.uploadOffset;
	frame.uploadOffset += aligned;
	return address;
}

void GraphicsCore::ExecuteImmediate(const std::function<void(ID3D12GraphicsCommandList*)>& record)
{
	WaitIdle();
	m_ImmediateAllocator->Reset();
	m_ImmediateList->Reset(m_ImmediateAllocator.Get(), nullptr);
	record(m_ImmediateList.Get());
	m_ImmediateList->Close();
	ID3D12CommandList* lists[] = { m_ImmediateList.Get() };
	m_Queue->ExecuteCommandLists(1, lists);
	WaitIdle();
}

void GraphicsCore::CreateRenderTarget(RenderTarget& target, UINT width, UINT height, DXGI_FORMAT format, UINT rtvSlot, const wchar_t* name)
{
	D3D12_RESOURCE_DESC desc = { };
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

	D3D12_CLEAR_VALUE clear = { };  // Zero. The scene clears to the theme's background instead, which Init lets pass.
	clear.Format = format;
	const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
	target.resource.Reset();
	m_Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
	                                  &clear, IID_PPV_ARGS(&target.resource));
	target.resource->SetName(name);
	target.format = format;
	target.rtvSlot = rtvSlot;
	target.rtv.ptr = m_RtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(kBackBuffers + rtvSlot) * m_RtvSize;
	m_Device->CreateRenderTargetView(target.resource.Get(), nullptr, target.rtv);
	m_Device->CreateShaderResourceView(target.resource.Get(), nullptr, target.srv.cpu);
}

ComPtr<ID3D12Resource> GraphicsCore::CreateBuffer(D3D12_HEAP_TYPE heapType, UINT64 size, D3D12_RESOURCE_STATES state)
{
	D3D12_RESOURCE_DESC desc = { };
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	const D3D12_HEAP_PROPERTIES heap = { heapType };
	ComPtr<ID3D12Resource> buffer;
	m_Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer));
	return buffer;
}

int GraphicsCore::PumpDebugMessages()
{
	if (!m_InfoQueue)
		return m_DebugErrors;
	const UINT64 count = m_InfoQueue->GetNumStoredMessages();
	for (UINT64 i = 0; i < count; ++i)
	{
		SIZE_T size = 0;
		m_InfoQueue->GetMessage(i, nullptr, &size);
		std::vector<char> storage(size);
		auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
		if (SUCCEEDED(m_InfoQueue->GetMessage(i, message, &size)))
		{
			if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
				++m_DebugErrors;
			if (message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
				Log("[D3D12] {}", message->pDescription);
		}
	}
	m_InfoQueue->ClearStoredMessages();
	return m_DebugErrors;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier = { };
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = after;
	return barrier;
}

float HalfToFloat(uint16_t h)
{
	const uint32_t sign = uint32_t(h & 0x8000) << 16;
	const uint32_t exponent = (h >> 10) & 0x1F;
	const uint32_t mantissa = h & 0x3FF;
	if (exponent == 0)
		return float(mantissa) * std::pow(2.f, -24.f) * ((h & 0x8000) ? -1.f : 1.f);
	const uint32_t bits = sign | ((exponent == 31 ? 255u : exponent + 112u) << 23) | (mantissa << 13);
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}
