#include "App.h"
#include "Resource.h"

#include <ShObjIdl.h>
#include <d3dcompiler.h>
#include <dwmapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <print>
#include <thread>

#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>

#include "Clipboard.h"
#include "Color/ColorSpace.h"
#include "Core/Log.h"
#include "Core/PathUtf8.h"
#include "DropTarget.h"
#include "EmbeddedShaders.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace fs = std::filesystem;

namespace
{

constexpr DXGI_FORMAT kSceneFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kSourceFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
constexpr DXGI_FORMAT kUIFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr const wchar_t* kWindowClass = L"ImageComparisonToolWindow";
constexpr const wchar_t* kAppTitle = L"Image Comparison Tool";
constexpr const char* kSlotNames[kImageCount] = { "A", "B" };
constexpr uint64_t kCaptureAtFrame = 4;  // Lets the ImGui layout settle.
// Keep updating during resize / move (even when no mouse events come in). 
constexpr UINT_PTR kSizeMoveTimer = 1;

enum RootParameter { RootConstants, RootTable0, RootTable1, RootCount };

// Must match shaders/view_ps.hlsl.
struct ViewConstants
{
	float toBT709[3][4];
	float viewPan[2];
	float viewImageSize[2];
	int isHDR;
	int sdrDecoding;
	float sdrWhite;
	int usePointSampling;
	int tonemap;
	float peak;
	float sourceMax;
	int highlightOverPeak;
};

// Must match shaders/present_ps.hlsl.
struct PresentConstants
{
	int outputMode;
	int sdrEncoding;
	float paperWhiteNits;
	float uiNits;
};

double NowSeconds()
{
	static LARGE_INTEGER frequency = []
	{
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		return f;
	}();
	LARGE_INTEGER counter;
	QueryPerformanceCounter(&counter);
	return double(counter.QuadPart) / double(frequency.QuadPart);
}

// Matches the title bar to the window theme and gives it the Mica backdrop. Mica needs Windows 11 22H2; older versions
// ignore the attribute and keep a solid title bar.
void ApplyWindowTheme(HWND window, WindowTheme theme)
{
	const BOOL dark = theme == WindowTheme::Dark;
	DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
	constexpr DWM_SYSTEMBACKDROP_TYPE backdrop = DWMSBT_MAINWINDOW;
	DwmSetWindowAttribute(window, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
}

constexpr const wchar_t* kSettingsKey = L"Software\\ImageComparisonTool";
constexpr const wchar_t* kWindowPlacementValue = L"WindowPlacement";

// Reads the placement the window had when an interactive run last closed. Fails when there is none, or when no monitor
// shows any of its restored rectangle, such as after a display was unplugged.
bool LoadWindowPlacement(WINDOWPLACEMENT& placement)
{
	DWORD size = sizeof(placement);
	if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, kWindowPlacementValue, RRF_RT_REG_BINARY, nullptr, &placement,
	                 &size) != ERROR_SUCCESS)
		return false;
	if (size != sizeof(placement) || placement.length != sizeof(placement))
		return false;
	return MonitorFromRect(&placement.rcNormalPosition, MONITOR_DEFAULTTONULL) != nullptr;
}

void SaveWindowPlacement(const WINDOWPLACEMENT& placement)
{
	RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, kWindowPlacementValue, REG_BINARY, &placement, sizeof(placement));
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
	if (message == WM_NCCREATE)
	{
		const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
	}
	auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	return app ? app->HandleMessage(window, message, wparam, lparam) : DefWindowProcW(window, message, wparam, lparam);
}

std::string OpenFileDialog(HWND owner)
{
	ComPtr<IFileOpenDialog> dialog;
	if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog))))
		return { };
	const COMDLG_FILTERSPEC filters[] = {
		{ L"Images", L"*.png;*.jxr;*.wdp;*.hdp;*.jpg;*.jpeg;*.bmp;*.gif;*.tga;*.tif;*.tiff;*.webp;*.heic;*.heif;*.avif" },
		{ L"All files", L"*.*" } };
	dialog->SetFileTypes(2, filters);
	if (FAILED(dialog->Show(owner)))
		return { };
	ComPtr<IShellItem> item;
	if (FAILED(dialog->GetResult(&item)))
		return { };
	PWSTR path = nullptr;
	if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
		return { };
	const std::string result = PathToUtf8(path);
	CoTaskMemFree(path);
	return result;
}

const char* OutputModeName(OutputMode mode)
{
	return mode == OutputMode::SDR ? "SDR" : mode == OutputMode::scRGB ? "scRGB" : "HDR10";
}

ComPtr<ID3DBlob> CompileShader(const char* source, const char* name, const char* target, std::string& error)
{
	ComPtr<ID3DBlob> code, messages;
	const HRESULT hr = D3DCompile(source, strlen(source), name, nullptr, nullptr, "main", target,
	                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
	if (FAILED(hr))
	{
		error = messages ? std::string(static_cast<const char*>(messages->GetBufferPointer()), messages->GetBufferSize())
		: std::format("{} failed to compile", name);
		return nullptr;
	}
	return code;
}

void CopyMatrix(float out[3][4], const Mat3& m)
{
	for (int i = 0; i < 3; ++i)
	{
		for (int j = 0; j < 3; ++j)
			out[i][j] = m.m[i][j];
		out[i][3] = 0.f;
	}
}

float DecodeSDR(float encoded, SDRTransfer transfer)
{
	switch (transfer)
	{
	case SDRTransfer::sRGB:
		return sRGBToLinear(encoded);
	case SDRTransfer::Gamma22:
		return std::pow(std::abs(encoded), 2.2f);
	case SDRTransfer::Gamma24:
		return std::pow(std::abs(encoded), 2.4f);
	default:
		return encoded;
	}
}

}  // namespace

App::App() = default;

App::~App()
{
	if (m_DropTarget)
		m_DropTarget->Release();
}

// ----- Layout -----

float App::ImageRegionWidth() const
{
	return std::max(float(m_Graphics.Width()) - (m_ShowUI ? m_PanelWidth + m_PanelRightMargin : 0.f), 1.f);
}

float App::SplitX() const
{
	return std::floor(m_Split * ImageRegionWidth());
}

D3D12_RECT App::CellRect(int slot) const
{
	const LONG width = LONG(m_Graphics.Width());
	const LONG height = LONG(m_Graphics.Height());
	if (m_Mode != CompareMode::SideBySide)
		return { 0, 0, width, height };
	// The right cell runs under the panel, so hiding the panel never reveals a gap.
	const LONG half = LONG(ImageRegionWidth() / 2.f);
	return slot == 0 ? D3D12_RECT { 0, 0, half, height } : D3D12_RECT { half, 0, width, height };
}

D3D12_RECT App::ScissorRect(int slot) const
{
	if (m_Mode != CompareMode::Split || LoneSlot())
		return CellRect(slot);
	const LONG x = LONG(SplitX());
	return slot == 0 ? D3D12_RECT { 0, 0, x, LONG(m_Graphics.Height()) }
	: D3D12_RECT { x, 0, LONG(m_Graphics.Width()), LONG(m_Graphics.Height()) };
}

bool App::SlotVisible(int slot) const
{
	if (const std::optional<int> lone = LoneSlot())
		return slot == *lone;
	return m_Mode != CompareMode::Toggle || slot == m_Shown;
}

std::optional<int> App::LoneSlot() const
{
	const bool loadedA = m_Slots[0].image != nullptr;
	if (m_Mode == CompareMode::SideBySide || loadedA == (m_Slots[1].image != nullptr))
		return std::nullopt;
	return loadedA ? 0 : 1;
}

std::optional<std::array<float, 2> > App::ReferenceSize() const
{
	for (const ImageSlot& slot : m_Slots)
	{
		if (slot.image)
			return std::array<float, 2> { float(slot.image->width), float(slot.image->height) };
	}
	return std::nullopt;
}

App::Placement App::ImagePlacement(int slot) const
{
	const auto reference = ReferenceSize();
	const Image& image = *m_Slots[slot].image;
	const float width = (*reference)[0] * m_View.zoom;
	const float height = width * float(image.height) / float(image.width);
	// An image of another aspect ratio is centered vertically on the reference's area.
	const float offsetY = ((*reference)[1] * m_View.zoom - height) * 0.5f;
	const float originX = m_Mode == CompareMode::SideBySide ? float(CellRect(slot).left) : 0.f;
	return { originX + m_View.panX, m_View.panY + offsetY, width, height };
}

int App::SlotAt(float x, float) const
{
	switch (m_Mode)
	{
	case CompareMode::Split:
		return x < SplitX() ? 0 : 1;
	case CompareMode::SideBySide:
		return x < float(CellRect(1).left) ? 0 : 1;
	default:
		return m_Shown;
	}
}

int App::TargetSlot(int target) const
{
	const bool emptyA = !m_Slots[0].image && !m_Slots[0].pending;
	const bool emptyB = !m_Slots[1].image && !m_Slots[1].pending;
	if (emptyA != emptyB)
		return emptyA ? 0 : 1;
	return target;
}

float App::DefaultPeakNits() const
{
	return m_Options.peakNits.value_or(m_Graphics.Display().maxNits.value_or(kDefaultPeakNits));
}

float App::DefaultPaperWhiteNits() const
{
	// The Windows SDR content brightness, so SDR images look like they do on the desktop.
	return m_Options.paperWhiteNits.value_or(m_Graphics.Display().hdrEnabled ? m_Graphics.Display().sdrWhiteNits : kDefaultPaperWhiteNits);
}

float App::PeakNits() const
{
	return m_Graphics.GetOutputMode() == OutputMode::SDR ? m_PaperWhiteNits : m_PeakNits;
}

std::array<float, 3> App::PixelNits(int slot, int x, int y) const
{
	const ImageSlot& s = m_Slots[slot];
	const std::span<const float, 4> pixel = s.image->Pixel(x, y);
	if (s.image->isHDR)
		return { pixel[0] * 80.f, pixel[1] * 80.f, pixel[2] * 80.f };
	const Mat3 toBT709 = ConversionMatrix(GamutChromaticities(s.image->gamut), GamutChromaticities(GamutId::Rec709));
	const Vec3 linear = Transform(toBT709, { .x = DecodeSDR(pixel[0], s.decoding), .y = DecodeSDR(pixel[1], s.decoding),
	                                         .z = DecodeSDR(pixel[2], s.decoding) });
	return { linear.x * m_PaperWhiteNits, linear.y * m_PaperWhiteNits, linear.z * m_PaperWhiteNits };
}

// ----- Setup -----

bool App::CreatePipelines(std::string& error)
{
	D3D12_DESCRIPTOR_RANGE ranges[2] = { };
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = 1;
	ranges[1] = ranges[0];
	ranges[1].BaseShaderRegister = 1;

	D3D12_ROOT_PARAMETER parameters[RootCount] = { };
	parameters[RootConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[RootConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	for (int i = 0; i < 2; ++i)
	{
		parameters[RootTable0 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[RootTable0 + i].DescriptorTable.NumDescriptorRanges = 1;
		parameters[RootTable0 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
		parameters[RootTable0 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	}

	D3D12_STATIC_SAMPLER_DESC samplers[2] = { };
	samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	samplers[0].AddressU = samplers[0].AddressV = samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	samplers[0].MaxLOD = D3D12_FLOAT32_MAX;
	samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	samplers[1] = samplers[0];
	samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	samplers[1].ShaderRegister = 1;

	D3D12_ROOT_SIGNATURE_DESC desc = { };
	desc.NumParameters = RootCount;
	desc.pParameters = parameters;
	desc.NumStaticSamplers = 2;
	desc.pStaticSamplers = samplers;

	ComPtr<ID3DBlob> blob, blobError;
	if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &blobError)))
	{
		error = blobError ? static_cast<const char*>(blobError->GetBufferPointer()) : "Root signature failed";
		return false;
	}
	m_Graphics.Device()->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_RootSignature));

	const ComPtr<ID3DBlob> vs = CompileShader(k_fullscreen_vs, "fullscreen_vs.hlsl", "vs_5_0", error);
	const ComPtr<ID3DBlob> viewPs = vs ? CompileShader(k_view_ps, "view_ps.hlsl", "ps_5_0", error) : nullptr;
	const ComPtr<ID3DBlob> presentPs = viewPs ? CompileShader(k_present_ps, "present_ps.hlsl", "ps_5_0", error) : nullptr;
	if (!presentPs)
		return false;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = { };
	pso.pRootSignature = m_RootSignature.Get();
	pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso.SampleMask = UINT_MAX;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.NumRenderTargets = 1;
	pso.SampleDesc.Count = 1;

	pso.PS = { viewPs->GetBufferPointer(), viewPs->GetBufferSize() };
	pso.RTVFormats[0] = kSceneFormat;
	if (FAILED(m_Graphics.Device()->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_ViewPso))))
	{
		error = "Failed to create the view PSO";
		return false;
	}

	pso.PS = { presentPs->GetBufferPointer(), presentPs->GetBufferSize() };
	constexpr DXGI_FORMAT formats[2] = { DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT };
	for (int i = 0; i < 2; ++i)
	{
		pso.RTVFormats[0] = formats[i];
		if (FAILED(m_Graphics.Device()->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_PresentPso[i]))))
		{
			error = "Failed to create the present PSO";
			return false;
		}
	}
	return true;
}

void App::CreateTargets()
{
	m_Graphics.CreateRenderTarget(m_Scene, m_Graphics.Width(), m_Graphics.Height(), kSceneFormat, 0, L"Scene");
	m_Graphics.CreateRenderTarget(m_UI, m_Graphics.Width(), m_Graphics.Height(), kUIFormat, 1, L"UI");
}

void App::ApplyTheme()
{
	m_Theme = ResolvedTheme::FromSystem(m_Options.theme);
	ApplyWindowTheme(m_Window, m_Theme.GetWindowTheme());
	// The window exists before ImGui does.
	if (ImGui::GetCurrentContext())
		m_Theme.ApplyStyleColors();

	// The class's background brush fills the window before the first frame.
	const std::array<float, 4>& background = m_Theme.GetSceneBackground();
	const auto encode = [](float linear) { return BYTE(std::lround(std::clamp(LinearTosRGB(linear), 0.f, 1.f) * 255.f)); };
	const HBRUSH brush = CreateSolidBrush(RGB(encode(background[0]), encode(background[1]), encode(background[2])));
	SetClassLongPtrW(m_Window, GCLP_HBRBACKGROUND, LONG_PTR(brush));
	if (m_BackgroundBrush)
		DeleteObject(m_BackgroundBrush);
	m_BackgroundBrush = brush;
}

bool App::InitGraphics(std::string& error)
{
	WNDCLASSEXW windowClass = { sizeof(windowClass) };
	windowClass.style = CS_HREDRAW | CS_VREDRAW;
	windowClass.lpfnWndProc = WindowProc;
	windowClass.hInstance = GetModuleHandleW(nullptr);
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.hIcon = LoadIconW(windowClass.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
	windowClass.hIconSm = static_cast<HICON>(LoadImageW(windowClass.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
	                                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
	windowClass.lpszClassName = kWindowClass;
	RegisterClassExW(&windowClass);

	RECT rect = { 0, 0, m_Options.width, m_Options.height };
	AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
	// A scripted run creates its window already minimized, which skips the minimize animation, and never activates it.
	const DWORD style = m_Interactive ? WS_OVERLAPPEDWINDOW : WS_OVERLAPPEDWINDOW | WS_MINIMIZE;
	const DWORD exStyle = m_Interactive ? 0 : WS_EX_NOACTIVATE;
	m_Window = CreateWindowExW(exStyle, kWindowClass, kAppTitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
	                           rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, windowClass.hInstance, this);
	if (!m_Window)
	{
		error = "CreateWindow failed";
		return false;
	}
	if (!m_Interactive)
	{
		constexpr BOOL disable = TRUE;
		DwmSetWindowAttribute(m_Window, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
		// WS_EX_NOACTIVATE keeps the window off the taskbar, so Windows would park it minimized as a caption bar at the
		// bottom left of the screen. Cloaking hides it from the screen while it stays visible to the swap chain.
		constexpr BOOL cloak = TRUE;
		DwmSetWindowAttribute(m_Window, DWMWA_CLOAK, &cloak, sizeof(cloak));
	}

	UINT width = UINT(m_Options.width);
	UINT height = UINT(m_Options.height);
	int showCommand = SW_SHOWDEFAULT;
	WINDOWPLACEMENT placement;
	if (m_Interactive && !m_Options.sizeGiven && LoadWindowPlacement(placement))
	{
		// A window closed while minimized reopens restored.
		showCommand = placement.showCmd == SW_SHOWMAXIMIZED ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
		placement.showCmd = SW_HIDE;
		placement.flags = 0;
		SetWindowPlacement(m_Window, &placement);
	}
	// Chosen once the window is on its monitor but before the device exists, so that the swap chain starts in this mode.
	m_Graphics.QueryDisplay(m_Window);
	ChooseOutputMode(true);
	ApplyTheme();
	if (m_Interactive)
	{
		ShowWindow(m_Window, showCommand);
		UpdateWindow(m_Window);
		RECT client = { };
		if (GetClientRect(m_Window, &client) && client.right > 0 && client.bottom > 0)
		{
			width = UINT(client.right);
			height = UINT(client.bottom);
		}
	}

	if (!m_Graphics.Init(m_Window, width, height, m_Options.debugLayer, error))
		return false;
	if (!CreatePipelines(error))
		return false;

	m_Scene.srv = m_Graphics.AllocSrv();
	m_UI.srv = m_Graphics.AllocSrv();
	for (ImageSlot& slot : m_Slots)
		slot.srv = m_Graphics.AllocSrv();
	CreateTargets();

	// Linear filtering of RGBA32F is optional in D3D12.
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support = { kSourceFormat };
	m_Graphics.Device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
	m_LinearFilterSupported = (support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) != 0;

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	// Keyboard navigation stays off because it would capture the arrow keys and the other view shortcuts.
	ImGui::GetIO().IniFilename = nullptr;
	ApplyTheme();

	const float dpiScale = ImGui_ImplWin32_GetDpiScaleForHwnd(m_Window);
	ImGui::GetStyle().ScaleAllSizes(dpiScale);
	ImGui::GetStyle().FontScaleDpi = dpiScale;
	m_PanelWidth *= dpiScale;
	m_PanelRightMargin *= dpiScale;

	ImGui_ImplWin32_Init(m_Window);
	ImGui_ImplDX12_InitInfo init = { };
	init.Device = m_Graphics.Device();
	init.CommandQueue = m_Graphics.Queue();
	init.NumFramesInFlight = GraphicsCore::kFramesInFlight;
	init.RTVFormat = kUIFormat;
	init.DSVFormat = DXGI_FORMAT_UNKNOWN;
	init.SrvDescriptorHeap = m_Graphics.SrvHeap();
	init.UserData = &m_Graphics;
	init.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
	{
		const SrvSlot slot = static_cast<GraphicsCore*>(info->UserData)->AllocSrv();
		*cpu = slot.cpu;
		*gpu = slot.gpu;
	};
	init.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
	{
		static_cast<GraphicsCore*>(info->UserData)->FreeSrv(cpu);
	};
	ImGui_ImplDX12_Init(&init);
	m_ImguiReady = true;

	if (m_Interactive)
	{
		m_DropTarget = new DropTarget(m_Window, {
			.over = [this](POINT point) { m_DragTarget = SlotAt(float(point.x), float(point.y)); },
			.leave = [this] { m_DragTarget.reset(); },
			.drop = [this](std::vector<std::string> files, POINT point) { LoadFiles(files, SlotAt(float(point.x), float(point.y))); },
		});
		RegisterDragDrop(m_Window, m_DropTarget);
	}
	return true;
}

void App::ChooseOutputMode(bool initial)
{
	const DisplayInfo& display = m_Graphics.Display();
	const OutputMode mode = m_OutputChoice == 0 ? (display.hdrEnabled ? OutputMode::scRGB : OutputMode::SDR)
	: static_cast<OutputMode>(m_OutputChoice - 1);
	const OutputMode previous = m_Graphics.GetOutputMode();
	m_Graphics.SetOutputMode(mode);
	if (initial || mode != previous)
	{
		if (display.hdrEnabled)
		{
			Log("Output: {} on {} (HDR on, display peak {:.0f} nits, SDR white {:.0f} nits)", OutputModeName(mode),
			    display.name, display.maxNits.value_or(kDefaultPeakNits), display.sdrWhiteNits);
		}
		else
			Log("Output: {} on {} (HDR off)", OutputModeName(mode), display.name);
	}
}

bool App::ApplyDisplayOptions()
{
	if (m_Options.output == "sdr")
		m_OutputChoice = 1;
	else if (m_Options.output == "scrgb")
		m_OutputChoice = 2;
	else if (m_Options.output == "hdr10")
		m_OutputChoice = 3;
	else if (m_Options.output != "auto")
	{
		std::println(stderr, "Unknown output mode '{}'", m_Options.output);
		return false;
	}
	m_SDREncoding = m_Options.sdrEncoding;
	m_DefaultDecoding = m_Options.sdrDecoding;
	m_Mode = m_Options.mode;
	m_Shown = m_Options.shown;
	m_Split = std::clamp(m_Options.split, 0.f, 1.f);
	m_Tonemap = m_Options.tonemap;
	m_HighlightOverPeak = m_Options.highlightOverPeak;
	m_ShowUI = !m_Options.hideUI;
	return true;
}

void App::ApplyPendingResize()
{
	if (!m_TargetsNeedResize)
		return;
	m_TargetsNeedResize = false;
	RECT rect;
	GetClientRect(m_Window, &rect);
	const UINT width = std::max<LONG>(rect.right - rect.left, 1);
	const UINT height = std::max<LONG>(rect.bottom - rect.top, 1);
	if (width != m_Graphics.Width() || height != m_Graphics.Height())
	{
		m_Graphics.Resize(width, height);
		CreateTargets();
	}
}

void App::SetFullscreen(bool fullscreen)
{
	if (fullscreen == m_Fullscreen || !m_Interactive)
		return;
	m_Fullscreen = fullscreen;
	const LONG_PTR style = GetWindowLongPtrW(m_Window, GWL_STYLE);
	if (fullscreen)
	{
		// Borderless over the whole monitor, which keeps the flip model swap chain and HDR working as in a window.
		MONITORINFO monitor = { sizeof(monitor) };
		GetWindowPlacement(m_Window, &m_RestorePlacement);
		GetMonitorInfoW(MonitorFromWindow(m_Window, MONITOR_DEFAULTTONEAREST), &monitor);
		SetWindowLongPtrW(m_Window, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
		const RECT& r = monitor.rcMonitor;
		SetWindowPos(m_Window, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
		             SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
	}
	else
	{
		SetWindowLongPtrW(m_Window, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
		SetWindowPlacement(m_Window, &m_RestorePlacement);
		SetWindowPos(m_Window, nullptr, 0, 0, 0, 0,
		             SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
	}
	m_TargetsNeedResize = true;
}

// ----- Images -----

void App::StartLoad(int slot, std::string name, std::string path, std::function<bool(Image&, std::string&)> decode)
{
	ImageSlot& s = m_Slots[slot];
	auto pending = std::make_shared<PendingLoad>();
	s.pending = pending;
	s.pendingName = name;
	s.pendingStart = NowSeconds();
	s.path = std::move(path);
	s.error.clear();
	std::thread([pending, decode = std::move(decode)]
	{
		const double start = NowSeconds();
		auto image = std::make_shared<Image>();
		std::string error;
		if (decode(*image, error))
			pending->image = std::move(image);
		else
			pending->error = error.empty() ? "Could not decode the image" : error;
		pending->milliseconds = (NowSeconds() - start) * 1000.0;
		pending->done = true;
	}).detach();
}

void App::LoadFile(int slot, const std::string& path)
{
	StartLoad(slot, PathToUtf8(Utf8ToPath(path).filename()), path,
	          [path](Image& image, std::string& error) { return LoadImageFile(path, image, error); });
}

void App::LoadFiles(const std::vector<std::string>& files, int target)
{
	if (files.empty())
		return;
	if (files.size() >= 2)
	{
		LoadFile(0, files[0]);
		LoadFile(1, files[1]);
		if (files.size() > 2)
			Log("Loaded the first two of {} files", files.size());
		return;
	}
	LoadFile(TargetSlot(target), files[0]);
}

void App::Paste(int target)
{
	ClipboardImage clipboard = ReadClipboardImage(m_Window);
	if (!clipboard.files.empty())
	{
		LoadFiles(clipboard.files, target);
		return;
	}
	const int slot = TargetSlot(target);
	if (!clipboard.png.empty())
	{
		StartLoad(slot, "Pasted PNG", { }, [bytes = std::move(clipboard.png)](Image& image, std::string& error)
		{
			return LoadImageMemory(bytes, image, error);
		});
	}
	else if (!clipboard.dib.empty())
	{
		StartLoad(slot, "Pasted bitmap", { }, [bytes = std::move(clipboard.dib)](Image& image, std::string& error)
		{
			return LoadDIB(bytes, image, error);
		});
	}
	else
	{
		m_Slots[slot].error = clipboard.error;
		Log("Paste: {}", clipboard.error);
	}
}

void App::PollLoads()
{
	bool changed = false;
	for (int i = 0; i < kImageCount; ++i)
	{
		ImageSlot& slot = m_Slots[i];
		if (!slot.pending || !slot.pending->done)
			continue;
		const std::shared_ptr<PendingLoad> pending = std::move(slot.pending);
		const std::string name = std::move(slot.pendingName);
		if (!pending->image)
		{
			slot.error = std::format("{}: {}", name, pending->error);
			Log("Failed to load {}", slot.error);
			continue;
		}
		// D3D12 can't create a texture larger than this on either side.
		if (constexpr int maxSize = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
			pending->image->width > maxSize || pending->image->height > maxSize)
		{
			slot.error = std::format("{}: {}x{} is larger than the GPU's {}x{} texture limit", name,
			                         pending->image->width, pending->image->height, maxSize, maxSize);
			Log("Failed to load {}", slot.error);
			continue;
		}

		const auto previousReference = ReferenceSize();
		const std::shared_ptr<const Image> previous = slot.image;
		slot.image = pending->image;
		if (!UploadImage(slot))
		{
			slot.image = previous;
			slot.error = std::format("{}: could not create its GPU texture", name);
			Log("Failed to load {}", slot.error);
			UploadImage(slot);
			continue;
		}
		slot.name = name;
		slot.decoding = slot.image->fileTransfer.value_or(m_DefaultDecoding);
		if (ReferenceSize() != previousReference)
			m_View.fit = true;
		changed = true;
		Log("Loaded {} as {}: {}x{}, {} (decoding took {:.0f} ms)", name, kSlotNames[i], slot.image->width,
		    slot.image->height, slot.image->description, pending->milliseconds);
	}
	if (changed)
	{
		const auto label = [&](int i) { return m_Slots[i].image ? m_Slots[i].name : std::string("(empty)"); };
		SetWindowTextW(m_Window, Utf8ToPath(std::format("{} vs {} - Image Comparison Tool", label(0), label(1))).c_str());
	}
}

bool App::UploadImage(ImageSlot& slot)
{
	m_Graphics.WaitIdle();
	slot.texture.Reset();
	if (!slot.image)
		return true;

	D3D12_RESOURCE_DESC desc = { };
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = slot.image->width;
	desc.Height = slot.image->height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = kSourceFormat;
	desc.SampleDesc.Count = 1;
	constexpr D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
	if (FAILED(m_Graphics.Device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.texture))))
	{
		slot.texture.Reset();
		return false;
	}
	slot.texture->SetName(L"Source image");

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
	UINT64 total = 0;
	m_Graphics.Device()->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &total);
	ComPtr<ID3D12Resource> upload = m_Graphics.CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
	if (!upload)
	{
		slot.texture.Reset();
		return false;
	}
	unsigned char* mapped = nullptr;
	upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
	const size_t rowBytes = size_t(slot.image->width) * 4 * sizeof(float);
	for (int y = 0; y < slot.image->height; ++y)
	{
		memcpy(mapped + layout.Offset + size_t(y) * layout.Footprint.RowPitch,
		       &slot.image->rgba[size_t(y) * slot.image->width * 4], rowBytes);
	}
	upload->Unmap(0, nullptr);

	m_Graphics.ExecuteImmediate([&](ID3D12GraphicsCommandList* list)
	{
		D3D12_TEXTURE_COPY_LOCATION dst = { };
		dst.pResource = slot.texture.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		D3D12_TEXTURE_COPY_LOCATION src = { };
		src.pResource = upload.Get();
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint = layout;
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		const auto barrier = Transition(slot.texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		list->ResourceBarrier(1, &barrier);
	});

	m_Graphics.Device()->CreateShaderResourceView(slot.texture.Get(), nullptr, slot.srv.cpu);
	return true;
}

void App::ClearSlot(int slot)
{
	const auto previousReference = ReferenceSize();
	m_Graphics.WaitIdle();
	ImageSlot& s = m_Slots[slot];
	s.image.reset();
	s.texture.Reset();
	s.pending.reset();
	s.name.clear();
	s.path.clear();
	s.error.clear();
	if (ReferenceSize() != previousReference)
		m_View.fit = true;
}

void App::SwapSlots()
{
	m_Graphics.WaitIdle();
	const auto previousReference = ReferenceSize();
	std::swap(m_Slots[0], m_Slots[1]);
	// The descriptors stay with their position, so point them at the swapped textures.
	std::swap(m_Slots[0].srv, m_Slots[1].srv);
	for (ImageSlot& slot : m_Slots)
	{
		if (slot.texture)
			m_Graphics.Device()->CreateShaderResourceView(slot.texture.Get(), nullptr, slot.srv.cpu);
	}
	if (ReferenceSize() != previousReference)
		m_View.fit = true;
}

void App::SetMode(CompareMode mode)
{
	if (mode == m_Mode)
		return;
	m_Mode = mode;
	// Side by side changes the size of the area the image fits.
	m_View.fit = true;
}

void App::Show(int slot)
{
	if (m_Mode == CompareMode::SideBySide)
		m_View.fit = true;
	m_Mode = CompareMode::Toggle;
	m_Shown = slot;
	m_LabelFlashUntil = NowSeconds() + 1.2;
}

// ----- UI -----

void App::DrawImagesSection()
{
	if (!ImGui::CollapsingHeader("Images", ImGuiTreeNodeFlags_DefaultOpen))
		return;
	const std::array<ImU32, kImageCount>& colors = ImageColors(m_Theme.GetWindowTheme());
	for (int i = 0; i < kImageCount; ++i)
	{
		ImageSlot& slot = m_Slots[i];
		ImGui::PushID(i);
		ImGui::PushStyleColor(ImGuiCol_Text, colors[i]);
		ImGui::SeparatorText(std::format("Image {}", kSlotNames[i]).c_str());
		ImGui::PopStyleColor();
		if (slot.image)
		{
			ImGui::TextWrapped("%s", slot.name.c_str());
			if (!slot.path.empty())
				ImGui::SetItemTooltip("%s", slot.path.c_str());
			ImGui::TextDisabled("%dx%d, %s", slot.image->width, slot.image->height, slot.image->description.c_str());
			if (slot.image->isHDR)
			{
				ImGui::TextDisabled("HDR, brightest pixel %.0f nits (maxRGB)", slot.image->maxLevel * 80.f);
			}
			else
			{
				int decoding = int(slot.decoding);
				const char* names[int(SDRTransfer::Count)];
				for (int t = 0; t < int(SDRTransfer::Count); ++t)
					names[t] = SDRTransferName(SDRTransfer(t));
				if (ImGui::Combo("SDR decoding", &decoding, names, int(SDRTransfer::Count)))
					slot.decoding = SDRTransfer(decoding);
				ImGui::SetItemTooltip(slot.image->fileTransfer ? "The file declares %s" : "The file doesn't declare a transfer function",
				                      slot.image->fileTransfer ? SDRTransferName(*slot.image->fileTransfer) : "");
			}
		}
		else if (!slot.pending)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			ImGui::TextWrapped("Empty. Drop a file on the image area, paste (Ctrl+V) or open one.");
			ImGui::PopStyleColor();
		}
		if (slot.pending)
			ImGui::TextDisabled("Loading %s...", slot.pendingName.c_str());
		if (!slot.error.empty())
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ReadableColor(IM_COL32(255, 110, 110, 255)));
			ImGui::TextWrapped("%s", slot.error.c_str());
			ImGui::PopStyleColor();
		}
		if (ImGui::Button("Open..."))
		{
			const std::string path = OpenFileDialog(m_Window);
			if (!path.empty())
				LoadFile(i, path);
		}
		ImGui::SameLine();
		if (ImGui::Button("Paste"))
		{
			// A paste aimed at a slot goes there, even when the other one is empty.
			ClipboardImage clipboard = ReadClipboardImage(m_Window);
			if (!clipboard.files.empty())
				LoadFile(i, clipboard.files[0]);
			else if (!clipboard.png.empty())
				StartLoad(i, "Pasted PNG", { }, [bytes = std::move(clipboard.png)](Image& image, std::string& error) { return LoadImageMemory(bytes, image, error); });
			else if (!clipboard.dib.empty())
				StartLoad(i, "Pasted bitmap", { }, [bytes = std::move(clipboard.dib)](Image& image, std::string& error) { return LoadDIB(bytes, image, error); });
			else
				slot.error = clipboard.error;
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(!slot.image);
		if (ImGui::Button("Clear"))
			ClearSlot(i);
		ImGui::EndDisabled();
		ImGui::PopID();
	}
	ImGui::Spacing();
	if (ImGui::Button("Swap A and B (X)"))
		SwapSlots();
}

void App::DrawCompareSection()
{
	if (!ImGui::CollapsingHeader("Compare", ImGuiTreeNodeFlags_DefaultOpen))
		return;
	int mode = int(m_Mode);
	ImGui::RadioButton("Split (S)", &mode, int(CompareMode::Split));
	ImGui::SameLine();
	ImGui::RadioButton("Side by side (D)", &mode, int(CompareMode::SideBySide));
	ImGui::SameLine();
	ImGui::RadioButton("Toggle (T)", &mode, int(CompareMode::Toggle));
	SetMode(CompareMode(mode));

	if (m_Mode == CompareMode::Split)
		SliderWithReset("Split", m_Split, kDefaultSplit, 0.f, 1.f, "%.3f");
	if (m_Mode == CompareMode::Toggle)
	{
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted("Showing");
		for (int i = 0; i < kImageCount; ++i)
		{
			ImGui::SameLine();
			if (ImGui::RadioButton(kSlotNames[i], m_Shown == i))
				Show(i);
		}
		ImGui::SameLine();
		ImGui::TextDisabled("Left/Right arrow, Space");
	}

	if (ImGui::Button("Fit (F)"))
		m_View.fit = true;
	ImGui::SameLine();
	if (ImGui::Button("1:1 (1)"))
	{
		m_View.fit = false;
		m_View.zoom = 1.f;
	}
	ImGui::SameLine();
	ImGui::Text("Zoom %.1f%%", m_View.zoom * 100.f);
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
	ImGui::TextWrapped("Scroll: zoom. Drag: pan. Left/Right: show A/B. Space: flip. X: swap. Ctrl+V: paste. "
	                   "F1: hide UI. Alt+Enter or F11: fullscreen.");
	ImGui::PopStyleColor();
	const auto reference = ReferenceSize();
	if (reference && m_Slots[0].image && m_Slots[1].image &&
	    (m_Slots[0].image->width != m_Slots[1].image->width || m_Slots[0].image->height != m_Slots[1].image->height))
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ReadableColor(IM_COL32(255, 170, 90, 255)));
		ImGui::TextWrapped("The images differ in size. B is scaled to A's width.");
		ImGui::PopStyleColor();
	}
}

void App::DrawDisplaySection()
{
	if (!ImGui::CollapsingHeader("Display", ImGuiTreeNodeFlags_DefaultOpen))
		return;

	const DisplayInfo& display = m_Graphics.Display();
	const bool sdrOutput = m_Graphics.GetOutputMode() == OutputMode::SDR;
	if (display.hdrEnabled)
	{
		ImGui::TextDisabled("%s: HDR on, peak %.0f nits, output %s", display.name.c_str(),
		                    display.maxNits.value_or(kDefaultPeakNits), OutputModeName(m_Graphics.GetOutputMode()));
	}
	else
	{
		ImGui::TextDisabled("%s: HDR off, output %s", display.name.c_str(), OutputModeName(m_Graphics.GetOutputMode()));
		if (!sdrOutput)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ReadableColor(IM_COL32(255, 170, 90, 255)));
			ImGui::TextWrapped("HDR output on a display without HDR enabled is not accurate. Windows maps it to SDR.");
			ImGui::PopStyleColor();
		}
	}
	const char* const modes[] = { "Auto", "SDR", "HDR scRGB (linear)", "HDR10 (PQ)" };
	if (ImGui::Combo("Output", &m_OutputChoice, modes, 4))
		ChooseOutputMode(false);
	if (sdrOutput)
	{
		const char* const encodings[] = { "sRGB", "Gamma 2.2" };
		ImGui::Combo("SDR encoding", &m_SDREncoding, encodings, 2);
		ImGui::SetItemTooltip("How SDR output encodes the image for the display");
	}

	int decoding = int(m_DefaultDecoding);
	const char* names[int(SDRTransfer::Count)];
	for (int t = 0; t < int(SDRTransfer::Count); ++t)
		names[t] = SDRTransferName(SDRTransfer(t));
	ImGui::Combo("Default SDR decoding", &decoding, names, int(SDRTransfer::Count));
	ImGui::SetItemTooltip("For SDR images loaded from now on that don't declare a transfer function");
	m_DefaultDecoding = SDRTransfer(decoding);

	const float paperWhite = m_PaperWhiteNits;
	SliderWithReset("SDR paper white (nits)", m_PaperWhiteNits, DefaultPaperWhiteNits(), 50.f, 500.f, "%.0f");
	ImGui::SetItemTooltip("The brightness SDR images show white at. In SDR output, the display's white.");
	if (m_PaperWhiteNits != paperWhite)
		m_PaperWhiteTouched = m_PaperWhiteNits != DefaultPaperWhiteNits();
	if (!sdrOutput)
	{
		const float peak = m_PeakNits;
		SliderWithReset("Peak (nits)", m_PeakNits, DefaultPeakNits(), 100.f, 10000.f, "%.0f", ImGuiSliderFlags_Logarithmic);
		ImGui::SetItemTooltip("The display's peak brightness, which the tonemapper and the highlight use");
		if (m_PeakNits != peak)
			m_PeakTouched = m_PeakNits != DefaultPeakNits();
		ImGui::TextDisabled("UI: %.0f nits", display.sdrWhiteNits);
	}

	ImGui::Checkbox("Tonemap above peak", &m_Tonemap);
	ImGui::SetItemTooltip("Roll highlights brighter than %.0f nits off into the display's range (BT.2390). Off shows "
	                      "the image as it is, and the display clips.", PeakNits());
	ImGui::Checkbox("Highlight pixels above peak (H)", &m_HighlightOverPeak);
	ImGui::SetItemTooltip("Paints pixels brighter than %.0f nits red", PeakNits());
	ImGui::Checkbox("Vsync", &m_Vsync);
}

void App::DrawProbeSection()
{
	if (!ImGui::CollapsingHeader("Pixel probe", ImGuiTreeNodeFlags_DefaultOpen))
		return;
	const std::array<ImU32, kImageCount>& colors = ImageColors(m_Theme.GetWindowTheme());
	for (int i = 0; i < kImageCount; ++i)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, colors[i]);
		ImGui::TextUnformatted(kSlotNames[i]);
		ImGui::PopStyleColor();
		ImGui::SameLine();
		if (!m_ProbeActive || !m_ProbePixels[i])
		{
			ImGui::TextDisabled("-");
			ImGui::TextDisabled("  -");
			continue;
		}
		const auto [x, y] = *m_ProbePixels[i];
		const std::array<float, 3> nits = PixelNits(i, x, y);
		ImGui::Text("Pixel %d, %d   Y %.1f nits", x, y, LuminanceBT709(nits));
		TextRGB("  RGB nits", nits, " %8.1f", ChannelColors(m_Theme.GetWindowTheme()));
	}
	ImGui::TextDisabled("Linear Rec.709, before tonemapping");
}

void App::DrawOverlay()
{
	ImDrawList* drawList = ImGui::GetBackgroundDrawList();
	const bool dark = m_Theme.GetWindowTheme() == WindowTheme::Dark;
	const std::array<ImU32, kImageCount>& colors = ImageColors(m_Theme.GetWindowTheme());
	const ImU32 labelBackground = dark ? IM_COL32(0, 0, 0, 170) : IM_COL32(250, 250, 250, 200);
	const float regionWidth = ImageRegionWidth();
	const bool labels = m_ShowUI || NowSeconds() < m_LabelFlashUntil;

	const std::optional<int> lone = LoneSlot();
	if (m_Mode == CompareMode::Split && !lone)
	{
		const float x = SplitX();
		drawList->AddLine(ImVec2(x, 0.f), ImVec2(x, float(m_Graphics.Height())), IM_COL32(255, 255, 255, 160));
	}

	for (int i = 0; i < kImageCount; ++i)
	{
		if (!SlotVisible(i))
			continue;
		const D3D12_RECT rect = ScissorRect(i);
		const float right = std::min(float(rect.right), regionWidth);
		if (float(rect.left) >= right)
			continue;
		const ImageSlot& slot = m_Slots[i];
		if (!slot.image)
		{
			const char* hint = slot.pending ? "Loading..." : "Drop, paste (Ctrl+V) or open an image";
			const std::string text = std::format("{}: {}", kSlotNames[i], hint);
			const ImVec2 size = ImGui::CalcTextSize(text.c_str());
			const ImVec2 position(std::floor((float(rect.left) + right - size.x) * 0.5f),
			                      std::floor((float(m_Graphics.Height()) - size.y) * 0.5f));
			drawList->AddText(position, MutedColor(colors[i]), text.c_str());
		}
		if (labels && slot.image)
		{
			const std::string text = std::format("{}  {}", kSlotNames[i], slot.name);
			const ImVec2 position(float(rect.left) + 10.f, 8.f);
			const ImVec2 size = ImGui::CalcTextSize(text.c_str());
			drawList->AddRectFilled(ImVec2(position.x - 4.f, position.y - 2.f),
			                        ImVec2(position.x + size.x + 4.f, position.y + size.y + 2.f), labelBackground);
			drawList->AddText(position, colors[i], text.c_str());
		}
	}

	if (lone)
	{
		const int missing = 1 - *lone;
		const char* what = m_Slots[missing].pending ? "Loading..." : "Drop, paste (Ctrl+V) or open a second image to compare";
		const std::string text = std::format("{}: {}", kSlotNames[missing], what);
		const ImVec2 size = ImGui::CalcTextSize(text.c_str());
		const ImVec2 position(std::floor((regionWidth - size.x) * 0.5f), float(m_Graphics.Height()) - size.y - 16.f);
		drawList->AddRectFilled(ImVec2(position.x - 6.f, position.y - 3.f), ImVec2(position.x + size.x + 6.f, position.y + size.y + 3.f),
		                        labelBackground);
		drawList->AddText(position, colors[missing], text.c_str());
	}

	if (m_DragTarget)
	{
		// The area that a drop fills, in the slot's color.
		const int target = TargetSlot(*m_DragTarget);
		D3D12_RECT rect = ScissorRect(target);
		if (!SlotVisible(target))
			rect = CellRect(target);
		const float right = std::min(float(rect.right), regionWidth);
		const ImU32 color = colors[target];
		drawList->AddRectFilled(ImVec2(float(rect.left), 0.f), ImVec2(right, float(m_Graphics.Height())),
		                        (color & 0x00FFFFFF) | IM_COL32(0, 0, 0, 50));
		drawList->AddRect(ImVec2(float(rect.left) + 2.f, 2.f), ImVec2(right - 2.f, float(m_Graphics.Height()) - 2.f), color, 0.f, 0, 3.f);
		const std::string text = std::format("Drop as image {}", kSlotNames[target]);
		const ImVec2 size = ImGui::CalcTextSize(text.c_str());
		drawList->AddText(ImVec2(std::floor((float(rect.left) + right - size.x) * 0.5f), std::floor(float(m_Graphics.Height()) * 0.5f + size.y * 2.f)),
		                  color, text.c_str());
	}
}

void App::DrawUI()
{
	if (m_ShowUI)
	{
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		// Anchored to the right edge, so dragging the left edge resizes the panel.
		const float panelRight = viewport->Size.x - m_PanelRightMargin;
		ImGui::SetNextWindowPos(ImVec2(panelRight, 0.f), ImGuiCond_Always, ImVec2(1.f, 0.f));
		ImGui::SetNextWindowSize(ImVec2(m_PanelWidth, viewport->Size.y), ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowSizeConstraints(ImVec2(280.f, viewport->Size.y), ImVec2(std::max(panelRight, 280.f), viewport->Size.y));
		ImGui::Begin("Image Comparison Tool", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
		m_PanelWidth = ImGui::GetWindowSize().x;

		ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
		DrawImagesSection();
		DrawCompareSection();
		DrawDisplaySection();
		DrawProbeSection();
		if (ImGui::CollapsingHeader("Log"))
		{
			ImGui::BeginChild("##log", ImVec2(0, 180), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
			for (const std::string& line : LogLines())
				ImGui::TextUnformatted(line.c_str());
			if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
				ImGui::SetScrollHereY(1.f);
			ImGui::EndChild();
		}
		ImGui::PopItemWidth();
		ImGui::Separator();
		ImGui::TextDisabled("%.1f fps", ImGui::GetIO().Framerate);
		ImGui::End();
	}
	DrawOverlay();
}

void App::UpdateView()
{
	const auto reference = ReferenceSize();
	if (!reference || !m_View.fit)
		return;
	const float regionWidth = m_Mode == CompareMode::SideBySide ? std::floor(ImageRegionWidth() / 2.f) : ImageRegionWidth();
	const float regionHeight = float(m_Graphics.Height());
	m_View.zoom = std::min(regionWidth / (*reference)[0], regionHeight / (*reference)[1]);
	m_View.panX = std::floor((regionWidth - (*reference)[0] * m_View.zoom) * 0.5f);
	m_View.panY = std::floor((regionHeight - (*reference)[1] * m_View.zoom) * 0.5f);
}

void App::HandleInput()
{
	ImGuiIO& io = ImGui::GetIO();
	const bool overImage = !io.WantCaptureMouse && ImGui::IsMousePosValid();
	// Pastes and drops aim at what shows under the cursor, or at the image shown first when it's over the panel.
	const int hovered = overImage ? SlotAt(io.MousePos.x, io.MousePos.y) : m_Mode == CompareMode::Toggle ? m_Shown : 0;

	if (!io.WantTextInput && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V, false))
		Paste(hovered);
	if (!io.WantCaptureKeyboard && !io.KeyCtrl && !io.KeyAlt)
	{
		if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false))
			Show(0);
		if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false))
			Show(1);
		if (ImGui::IsKeyPressed(ImGuiKey_Space, false))
			Show(m_Mode == CompareMode::Toggle ? 1 - m_Shown : m_Shown);
		if (ImGui::IsKeyPressed(ImGuiKey_S, false))
			SetMode(CompareMode::Split);
		if (ImGui::IsKeyPressed(ImGuiKey_D, false))
			SetMode(CompareMode::SideBySide);
		if (ImGui::IsKeyPressed(ImGuiKey_T, false))
			Show(m_Shown);
		if (ImGui::IsKeyPressed(ImGuiKey_X, false))
			SwapSlots();
		if (ImGui::IsKeyPressed(ImGuiKey_H, false))
			m_HighlightOverPeak = !m_HighlightOverPeak;
		if (ImGui::IsKeyPressed(ImGuiKey_F, false))
			m_View.fit = true;
		if (ImGui::IsKeyPressed(ImGuiKey_1, false))
		{
			m_View.fit = false;
			m_View.zoom = 1.f;
		}
		if (ImGui::IsKeyPressed(ImGuiKey_F1, false))
			m_ShowUI = !m_ShowUI;
		if (ImGui::IsKeyPressed(ImGuiKey_F11, false))
			SetFullscreen(!m_Fullscreen);
		if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && m_Fullscreen)
			SetFullscreen(false);
	}

	m_ProbeActive = false;
	const auto reference = ReferenceSize();
	if (!reference)
		return;

	if (overImage)
	{
		if (io.MouseWheel != 0.f)
		{
			// Zooms about the cursor, in the coordinates of the cell under it.
			const float originX = m_Mode == CompareMode::SideBySide ? float(CellRect(hovered).left) : 0.f;
			const ImVec2 mouse(io.MousePos.x - originX, io.MousePos.y);
			const float previous = m_View.zoom;
			m_View.zoom = std::clamp(m_View.zoom * std::pow(1.2f, io.MouseWheel), 0.02f, 64.f);
			m_View.panX = mouse.x - (mouse.x - m_View.panX) * m_View.zoom / previous;
			m_View.panY = mouse.y - (mouse.y - m_View.panY) * m_View.zoom / previous;
			m_View.fit = false;
		}
		if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			m_DraggingSplit = m_Mode == CompareMode::Split && !LoneSlot() && std::abs(io.MousePos.x - SplitX()) < 6.f;
			m_Panning = !m_DraggingSplit;
		}
		if (m_Mode == CompareMode::Split && !LoneSlot() && std::abs(io.MousePos.x - SplitX()) < 6.f)
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
	}
	if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
		m_Panning = m_DraggingSplit = false;
	if (m_DraggingSplit)
	{
		m_Split = std::clamp(io.MousePos.x / ImageRegionWidth(), 0.f, 1.f);
		ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
	}
	if (m_Panning)
	{
		m_View.panX += io.MouseDelta.x;
		m_View.panY += io.MouseDelta.y;
		if (io.MouseDelta.x != 0.f || io.MouseDelta.y != 0.f)
			m_View.fit = false;
	}

	if (overImage)
	{
		// The same spot of both images, wherever the cursor is.
		const float originX = m_Mode == CompareMode::SideBySide ? float(CellRect(hovered).left) : 0.f;
		const float u = (io.MousePos.x - originX - m_View.panX) / ((*reference)[0] * m_View.zoom);
		for (int i = 0; i < kImageCount; ++i)
		{
			m_ProbePixels[i].reset();
			if (!m_Slots[i].image)
				continue;
			const Placement placement = ImagePlacement(i);
			const float v = (io.MousePos.y - placement.y) / placement.height;
			const int x = int(std::floor(u * float(m_Slots[i].image->width)));
			const int y = int(std::floor(v * float(m_Slots[i].image->height)));
			if (x >= 0 && y >= 0 && x < m_Slots[i].image->width && y < m_Slots[i].image->height)
			{
				m_ProbePixels[i] = std::array<int, 2> { x, y };
				m_ProbeActive = true;
			}
		}
	}
}

// ----- Rendering -----

void App::DrawScene(ID3D12GraphicsCommandList* list)
{
	// The theme background is linear Rec.709 at paper white. Scripted captures keep the dark background, so the image
	// files don't depend on the theme.
	static const ResolvedTheme kCaptureTheme(Theme::Dark, std::nullopt);
	const std::array<float, 4>& theme = m_Interactive ? m_Theme.GetSceneBackground() : kCaptureTheme.GetSceneBackground();
	const float scale = m_PaperWhiteNits / 80.f;
	const float background[4] = { theme[0] * scale, theme[1] * scale, theme[2] * scale, 1.f };
	list->ClearRenderTargetView(m_Scene.rtv, background, 0, nullptr);
	list->OMSetRenderTargets(1, &m_Scene.rtv, FALSE, nullptr);

	const D3D12_VIEWPORT viewport = { 0.f, 0.f, float(m_Graphics.Width()), float(m_Graphics.Height()), 0.f, 1.f };
	list->RSSetViewports(1, &viewport);
	list->SetGraphicsRootSignature(m_RootSignature.Get());
	list->SetPipelineState(m_ViewPso.Get());
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->SetGraphicsRootDescriptorTable(RootTable1, m_UI.srv.gpu);

	for (int i = 0; i < kImageCount; ++i)
	{
		const ImageSlot& slot = m_Slots[i];
		const D3D12_RECT scissor = ScissorRect(i);
		if (!slot.image || !slot.texture || !SlotVisible(i) || scissor.left >= scissor.right)
			continue;
		const Placement placement = ImagePlacement(i);
		ViewConstants view = { };
		CopyMatrix(view.toBT709, slot.image->isHDR ? ConversionMatrix(GamutChromaticities(GamutId::Rec709), GamutChromaticities(GamutId::Rec709))
		                         : ConversionMatrix(GamutChromaticities(slot.image->gamut), GamutChromaticities(GamutId::Rec709)));
		view.viewPan[0] = placement.x;
		view.viewPan[1] = placement.y;
		view.viewImageSize[0] = placement.width;
		view.viewImageSize[1] = placement.height;
		view.isHDR = slot.image->isHDR ? 1 : 0;
		view.sdrDecoding = int(slot.decoding);
		view.sdrWhite = m_PaperWhiteNits / 80.f;
		// Point sampling at 1:1 keeps pixel values exact; above 2x it shows individual pixels.
		const float scale = placement.width / float(slot.image->width);
		view.usePointSampling = scale >= 2.f || std::abs(scale - 1.f) < 1e-4f || !m_LinearFilterSupported ? 1 : 0;
		view.tonemap = m_Tonemap ? 1 : 0;
		view.peak = PeakNits() / 80.f;
		view.sourceMax = slot.image->isHDR ? slot.image->maxLevel : view.sdrWhite;
		view.highlightOverPeak = m_HighlightOverPeak ? 1 : 0;

		list->SetGraphicsRootConstantBufferView(RootConstants, m_Graphics.AllocConstants(&view, sizeof(view)));
		list->SetGraphicsRootDescriptorTable(RootTable0, slot.srv.gpu);
		list->RSSetScissorRects(1, &scissor);
		list->DrawInstanced(3, 1, 0, 0);
	}
}

void App::RenderFrame()
{
	ID3D12GraphicsCommandList* list = m_Graphics.BeginFrame();

	D3D12_RESOURCE_BARRIER barriers[3] = {
		Transition(m_Scene.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		Transition(m_UI.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		Transition(m_Graphics.CurrentBackBuffer(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET),
	};
	list->ResourceBarrier(3, barriers);

	DrawScene(list);

	const float clear[4] = { 0.f, 0.f, 0.f, 0.f };
	list->ClearRenderTargetView(m_UI.rtv, clear, 0, nullptr);
	list->OMSetRenderTargets(1, &m_UI.rtv, FALSE, nullptr);
	ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);

	barriers[0] = Transition(m_Scene.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	barriers[1] = Transition(m_UI.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	list->ResourceBarrier(2, barriers);

	// Present: composite and encode.
	const D3D12_CPU_DESCRIPTOR_HANDLE backBuffer = m_Graphics.CurrentBackBufferRtv();
	list->OMSetRenderTargets(1, &backBuffer, FALSE, nullptr);
	const D3D12_VIEWPORT viewport = { 0.f, 0.f, float(m_Graphics.Width()), float(m_Graphics.Height()), 0.f, 1.f };
	const D3D12_RECT scissor = { 0, 0, LONG(m_Graphics.Width()), LONG(m_Graphics.Height()) };
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &scissor);
	list->SetGraphicsRootSignature(m_RootSignature.Get());
	list->SetPipelineState(m_PresentPso[m_Graphics.BackBufferFormat() == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1 : 0].Get());
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->SetGraphicsRootDescriptorTable(RootTable0, m_Scene.srv.gpu);
	list->SetGraphicsRootDescriptorTable(RootTable1, m_UI.srv.gpu);
	const PresentConstants present = {
		.outputMode = int(m_Graphics.GetOutputMode()),
		.sdrEncoding = m_SDREncoding,
		.paperWhiteNits = m_PaperWhiteNits,
		.uiNits = m_Graphics.Display().sdrWhiteNits };
	list->SetGraphicsRootConstantBufferView(RootConstants, m_Graphics.AllocConstants(&present, sizeof(present)));
	list->DrawInstanced(3, 1, 0, 0);

	m_CaptureRecorded = false;
	if (!m_PendingCapture.empty())
	{
		const auto toCopy = Transition(m_Graphics.CurrentBackBuffer(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->ResourceBarrier(1, &toCopy);
		const D3D12_RESOURCE_DESC desc = m_Graphics.CurrentBackBuffer()->GetDesc();
		UINT64 total = 0;
		m_Graphics.Device()->GetCopyableFootprints(&desc, 0, 1, 0, &m_CaptureBackLayout, nullptr, nullptr, &total);
		m_CaptureBack = m_Graphics.CreateBuffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
		D3D12_TEXTURE_COPY_LOCATION src = { };
		src.pResource = m_Graphics.CurrentBackBuffer();
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		D3D12_TEXTURE_COPY_LOCATION dst = { };
		dst.pResource = m_CaptureBack.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint = m_CaptureBackLayout;
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		m_CaptureRecorded = true;
		barriers[0] = Transition(m_Graphics.CurrentBackBuffer(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
	}
	else
		barriers[0] = Transition(m_Graphics.CurrentBackBuffer(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
	list->ResourceBarrier(1, barriers);

	// While the window resizes, a frame that waits for vblank misses the composition at which the window takes the size
	// it was drawn for, and DWM shows the newly exposed part of the window as black. DwmFlush in Tick paces those
	// frames instead.
	m_Graphics.EndFrame(m_Vsync && m_Options.capturePath.empty() && !m_InSizeMove);
}

bool App::WriteCapture()
{
	m_Graphics.WaitIdle();
	const std::string path = m_PendingCapture;
	m_PendingCapture.clear();
	const int width = int(m_Graphics.Width());
	const int height = int(m_Graphics.Height());
	std::string error;
	bool ok = false;

	std::error_code ec;
	const fs::path parent = Utf8ToPath(path).parent_path();
	if (!parent.empty())
		fs::create_directories(parent, ec);

	const OutputMode outputMode = m_Graphics.GetOutputMode();
	unsigned char* mapped = nullptr;
	m_CaptureBack->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
	const auto row = [&](int y) { return mapped + m_CaptureBackLayout.Offset + size_t(y) * m_CaptureBackLayout.Footprint.RowPitch; };
	if (outputMode == OutputMode::HDR10)
	{
		// The back buffer already holds BT.2020 PQ, so the 10-bit samples only need widening to 16 bits.
		std::vector<uint16_t> rgb16(size_t(width) * height * 3);
		for (int y = 0; y < height; ++y)
		{
			const auto* pixels = reinterpret_cast<const uint32_t*>(row(y));
			for (int x = 0; x < width; ++x)
			{
				for (int c = 0; c < 3; ++c)
				{
					const uint32_t value = (pixels[x] >> (10 * c)) & 0x3FF;
					rgb16[(size_t(y) * width + x) * 3 + c] = static_cast<uint16_t>((value << 6) | (value >> 4));
				}
			}
		}
		ok = WriteCICPPng(path, width, height, rgb16.data(), 9, 16, 10, error);
	}
	else if (outputMode == OutputMode::scRGB)
	{
		// Encodes the scRGB back buffer as HDR10 would, where 1.0 = 80 nits.
		const Mat3 toBT2020 = ConversionMatrix(GamutChromaticities(GamutId::Rec709), GamutChromaticities(GamutId::Rec2020));
		std::vector<uint16_t> rgb16(size_t(width) * height * 3);
		for (int y = 0; y < height; ++y)
		{
			const auto* halves = reinterpret_cast<const uint16_t*>(row(y));
			for (int x = 0; x < width; ++x)
			{
				const Vec3 bt2020 = Transform(toBT2020, { .x = HalfToFloat(halves[x * 4]), .y = HalfToFloat(halves[x * 4 + 1]),
				                                          .z = HalfToFloat(halves[x * 4 + 2]) });
				for (int c = 0; c < 3; ++c)
				{
					const float nits = bt2020[c] * 80.f;
					const float pq = LinearToPQ(std::isfinite(nits) ? nits / 10000.f : 0.f);
					rgb16[(size_t(y) * width + x) * 3 + c] = static_cast<uint16_t>(std::lround(pq * 65535.f));
				}
			}
		}
		ok = WriteCICPPng(path, width, height, rgb16.data(), 9, 16, 16, error);
	}
	else
	{
		std::vector<unsigned char> rgba8(size_t(width) * height * 4);
		for (int y = 0; y < height; ++y)
		{
			const auto* pixels = reinterpret_cast<const uint32_t*>(row(y));
			for (int x = 0; x < width; ++x)
			{
				unsigned char* out = &rgba8[(size_t(y) * width + x) * 4];
				for (int c = 0; c < 3; ++c)
					out[c] = static_cast<unsigned char>((((pixels[x] >> (10 * c)) & 0x3FF) * 255 + 511) / 1023);
				out[3] = 255;
			}
		}
		ok = WritePng(path, width, height, rgba8.data(), error);
	}
	m_CaptureBack->Unmap(0, nullptr);
	m_CaptureBack.Reset();
	if (ok)
		Log("Captured {}", path);
	else
		Log("Capture failed: {}", error);
	return ok;
}

LRESULT App::HandleMessage(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
	// Alt+Enter, handled before ImGui so it works wherever the focus is.
	if (message == WM_SYSKEYDOWN && wparam == VK_RETURN && (lparam & (1 << 29)) != 0)
	{
		if ((lparam & (1 << 30)) == 0)
			SetFullscreen(!m_Fullscreen);
		return 0;
	}
	// Without this, Alt+Enter beeps.
	if (message == WM_SYSCHAR && wparam == VK_RETURN)
		return 0;
	if (m_ImguiReady && ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam))
		return 1;
	switch (message)
	{
	case WM_SIZING:
		// Draw as early as possible at target size. Helps prevent black bars when resizing (not always perfect, but better).
		{
			const RECT& next = *reinterpret_cast<const RECT*>(lparam);
			RECT windowRect, client;
			GetWindowRect(window, &windowRect);
			GetClientRect(window, &client);
			const LONG width = (next.right - next.left) - ((windowRect.right - windowRect.left) - client.right);
			const LONG height = (next.bottom - next.top) - ((windowRect.bottom - windowRect.top) - client.bottom);
			if (width >= client.right && height >= client.bottom && (width > client.right || height > client.bottom))
			{
				m_Graphics.Resize(UINT(width), UINT(height));
				CreateTargets();
				m_TargetsNeedResize = false;
				Tick();
			}
		}
		return TRUE;
	case WM_SIZE:
		if (wparam != SIZE_MINIMIZED)
		{
			m_TargetsNeedResize = true;
			// WM_SIZING already drew at this size, so drawing again would only cost another composition per step.
			if (m_InSizeMove && LOWORD(lparam) == m_Graphics.Width() && HIWORD(lparam) == m_Graphics.Height())
				return 0;
			// Draws at the new size before returning, so that the frame is ready when DWM next composes the window at
			// that size. This covers drags, maximize, restore and fullscreen alike. Tick skips it when called from
			// within a frame, as when the UI toggles fullscreen, or before the device exists.
			Tick();
		}
		return 0;
	// Dragging the border or the title bar runs a modal loop inside DefWindowProc, which keeps Run's loop from
	// running until the mouse is released. The timer renders from within that loop.
	case WM_ENTERSIZEMOVE:
		m_InSizeMove = true;
		SetTimer(window, kSizeMoveTimer, 1, nullptr);
		return 0;
	case WM_EXITSIZEMOVE:
		m_InSizeMove = false;
		KillTimer(window, kSizeMoveTimer);
		return 0;
	case WM_TIMER:
		if (wparam == kSizeMoveTimer)
		{
			Tick();
			return 0;
		}
		break;
	case WM_SETTINGCHANGE:
		// Sent with this string when the user switches between the light and dark app themes.
		if (lparam && std::wcscmp(reinterpret_cast<const wchar_t*>(lparam), L"ImmersiveColorSet") == 0)
			ApplyTheme();
		break;
	case WM_MOVE:
	case WM_DISPLAYCHANGE:
		m_NextDisplayPoll = 0.0;
		return 0;
	case WM_SYSCOMMAND:
		if ((wparam & 0xfff0) == SC_KEYMENU)
			return 0;
		break;
	case WM_DESTROY:
		// Only interactive runs remember the window. Scripted runs keep theirs minimized and cloaked.
		if (m_Interactive)
		{
			WINDOWPLACEMENT placement = { sizeof(placement) };
			if (m_Fullscreen)
				placement = m_RestorePlacement;
			else
				GetWindowPlacement(window, &placement);
			SaveWindowPlacement(placement);
		}
		if (m_DropTarget)
			RevokeDragDrop(window);
		m_Running = false;
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(window, message, wparam, lparam);
}

void App::Tick()
{
	// Also reached from the window procedure, which can run before the device exists, after shutdown starts, or from a
	// message sent by a call inside this function (ResizeBuffers, SetWindowPos, the ImGui backend).
	if (m_InTick || !m_ImguiReady || !m_Running)
		return;
	m_InTick = true;

	const bool minimized = IsIconic(m_Window) != FALSE;
	if (!minimized)
		ApplyPendingResize();

	PollLoads();
	const double now = NowSeconds();
	if (now >= m_NextDisplayPoll)
	{
		m_NextDisplayPoll = now + 1.0;
		if (m_Graphics.RefreshDisplayInfo())
		{
			if (m_OutputChoice == 0)
				ChooseOutputMode(false);
			if (!m_PeakTouched)
				m_PeakNits = DefaultPeakNits();
		}
	}
	m_Graphics.RefreshSDRWhiteLevel();
	if (!m_PaperWhiteTouched)
		m_PaperWhiteNits = DefaultPaperWhiteNits();

	ImGui_ImplDX12_NewFrame();
	ImGui_ImplWin32_NewFrame();
	// The backend reads the client area, which is empty while minimized and still the old size during WM_SIZING. The
	// UI lays out for the size it renders at.
	ImGui::GetIO().DisplaySize = ImVec2(float(m_Graphics.Width()), float(m_Graphics.Height()));
	ImGui::NewFrame();
	HandleInput();
	DrawUI();
	// After the UI, so the view fits the area the panel leaves this frame.
	UpdateView();
	ImGui::Render();

	if (!m_Options.capturePath.empty() && m_FrameCount == kCaptureAtFrame)
		m_PendingCapture = m_Options.capturePath;

	RenderFrame();
	// While the window resizes, DWM composes its frame on its own schedule and shows the last presented frame until a
	// new one arrives. Waiting for the composition keeps one frame per composition, at the new size.
	if (m_InSizeMove)
		DwmFlush();
	m_Graphics.PumpDebugMessages();

	if (m_CaptureRecorded)
	{
		if (!WriteCapture())
			m_ExitCode = 1;
		m_Running = false;
	}
	++m_FrameCount;
	if (m_Options.exitAfterFrames > 0 && int(m_FrameCount) >= m_Options.exitAfterFrames)
		m_Running = false;

	m_InTick = false;
}

int App::Run(const AppOptions& options)
{
	m_Options = options;
	m_Interactive = m_Options.capturePath.empty() && m_Options.exitAfterFrames == 0;
	if (!ApplyDisplayOptions())
		return 2;
	std::string error;
	if (!InitGraphics(error))
	{
		std::println(stderr, "Startup failed: {}", error);
		return 1;
	}
	m_PaperWhiteNits = DefaultPaperWhiteNits();
	m_PeakNits = DefaultPeakNits();
	if (m_Options.fullscreen)
		SetFullscreen(true);

	for (int i = 0; i < kImageCount; ++i)
	{
		if (!m_Options.images[i].empty())
			LoadFile(i, PathToUtf8(fs::absolute(Utf8ToPath(m_Options.images[i]))));
	}
	// Captures wait for the images, so they never render without them.
	bool imageFailed = false;
	if (!m_Interactive)
	{
		for (int i = 0; i < kImageCount; ++i)
		{
			while (m_Slots[i].pending && !m_Slots[i].pending->done)
				Sleep(1);
		}
		PollLoads();
		imageFailed = !m_Slots[0].error.empty() || !m_Slots[1].error.empty();
		ShowWindow(m_Window, SW_SHOWMINNOACTIVE);
		UpdateWindow(m_Window);
	}

	m_ExitCode = imageFailed ? 1 : 0;

	MSG msg = { };
	while (m_Running)
	{
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
			if (msg.message == WM_QUIT)
				m_Running = false;
		}
		if (!m_Running)
			break;

		if (m_Interactive && IsIconic(m_Window))
		{
			Sleep(20);
			continue;
		}
		Tick();
	}
	KillTimer(m_Window, kSizeMoveTimer);

	m_Graphics.Shutdown();
	int exitCode = m_ExitCode;
	if (m_Options.debugLayer && m_Graphics.PumpDebugMessages() > 0)
	{
		Log("{} D3D12 validation error(s)", m_Graphics.PumpDebugMessages());
		exitCode = 1;
	}
	m_ImguiReady = false;
	ImGui_ImplDX12_Shutdown();
	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext();
	if (m_Window && IsWindow(m_Window))
		DestroyWindow(m_Window);
	return exitCode;
}
