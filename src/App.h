#pragma once

#include <Windows.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "Core/GraphicsCore.h"
#include "Image/ImageLoader.h"
#include "UI/Theme.h"
#include "UI/Widgets.h"

class DropTarget;

enum class CompareMode { Split, SideBySide, Toggle };

struct AppOptions
{
	std::array<std::string, kImageCount> images;
	CompareMode mode = CompareMode::Split;
	int shown = 0;  // The image toggle mode shows.
	float split = 0.5f;
	std::string output = "auto";
	std::optional<float> paperWhiteNits;
	std::optional<float> peakNits;
	SDRTransfer sdrDecoding = SDRTransfer::sRGB;
	int sdrEncoding = 0;  // 0 = sRGB, 1 = gamma 2.2
	bool tonemap = false;
	bool highlightOverPeak = false;
	std::string capturePath;
	int width = 1600;
	int height = 900;
	bool sizeGiven = false;  // --size was passed, so the saved window placement is not restored.
	bool fullscreen = false;
	int exitAfterFrames = 0;
	bool hideUI = false;
	Theme theme = Theme::Auto;
	bool debugLayer = false;
};

class App
{
public:

	App();
	~App();

	// Returns the process exit code.
	int Run(const AppOptions& options);

	LRESULT HandleMessage(HWND window, UINT message, WPARAM wparam, LPARAM lparam);

private:

	// The result of a background decode.
	struct PendingLoad
	{
		std::atomic<bool> done = false;
		std::shared_ptr<const Image> image;
		std::string error;
		double milliseconds = 0.0;
	};

	struct ImageSlot
	{
		std::shared_ptr<const Image> image;  // Null while empty.
		std::string name;                    // The file name, or what was pasted.
		std::string path;                    // Empty for pasted images.
		ComPtr<ID3D12Resource> texture;
		SrvSlot srv;
		SDRTransfer decoding = SDRTransfer::sRGB;  // SDR images only.
		std::shared_ptr<PendingLoad> pending;
		std::string pendingName;
		double pendingStart = 0.0;
		std::string error;
	};

	struct View
	{
		float zoom = 1.f;
		float panX = 0.f;
		float panY = 0.f;
		bool fit = true;
	};

	// Where an image goes on screen: its top-left corner and its size, in window pixels.
	struct Placement
	{
		float x, y, width, height;
	};

	void ApplyTheme();
	bool InitGraphics(std::string& error);
	bool CreatePipelines(std::string& error);
	void CreateTargets();
	bool ApplyDisplayOptions();
	void ChooseOutputMode(bool initial);
	void ApplyPendingResize();
	// One frame: input, UI, render. Run's loop calls it, and so does the window procedure during a modal move or
	// resize, when Windows' own message loop keeps Run's from running.
	void Tick();

	// Decodes on a background thread. The slot shows its current image until the new one is ready.
	void StartLoad(int slot, std::string name, std::string path, std::function<bool(Image&, std::string&)> decode);
	void LoadFile(int slot, const std::string& path);
	// Loads dropped or pasted files: two fill A and B, one goes to the empty slot or else to target.
	void LoadFiles(const std::vector<std::string>& files, int target);
	void Paste(int target);
	void PollLoads();
	bool UploadImage(ImageSlot& slot);
	void ClearSlot(int slot);
	void SwapSlots();
	// The slot that a drop or paste at a window position fills, by what shows there.
	int SlotAt(float x, float y) const;
	// The slot that empty-slot rules pick for a single new image: the one empty slot, or else target.
	int TargetSlot(int target) const;

	void SetMode(CompareMode mode);
	void Show(int slot);
	void SetFullscreen(bool fullscreen);

	void DrawUI();
	void DrawImagesSection();
	void DrawCompareSection();
	void DrawDisplaySection();
	void DrawProbeSection();
	void DrawOverlay();
	void HandleInput();
	void UpdateView();

	void RenderFrame();
	void DrawScene(ID3D12GraphicsCommandList* list);
	bool WriteCapture();

	float ImageRegionWidth() const;
	float SplitX() const;
	// The area a slot shows in, in window pixels. Split and toggle share one cell, side by side has two.
	D3D12_RECT CellRect(int slot) const;
	D3D12_RECT ScissorRect(int slot) const;
	bool SlotVisible(int slot) const;
	// The one loaded image, which split and toggle show whole until there's a second one to compare it with.
	std::optional<int> LoneSlot() const;
	// The size every image is fit to: the first loaded image's. Others match its width and keep their aspect.
	std::optional<std::array<float, 2> > ReferenceSize() const;
	Placement ImagePlacement(int slot) const;
	// The linear Rec.709 nits a slot's image shows at a pixel, before tonemapping.
	std::array<float, 3> PixelNits(int slot, int x, int y) const;
	float PeakNits() const;  // What clips: paper white in SDR output, the peak setting in HDR.
	float DefaultPeakNits() const;
	float DefaultPaperWhiteNits() const;

	static constexpr float kDefaultSplit = 0.5f;
	static constexpr float kDefaultPeakNits = 1000.f;
	static constexpr float kDefaultPaperWhiteNits = 203.f;

	AppOptions m_Options;
	HWND m_Window = nullptr;
	GraphicsCore m_Graphics;
	DropTarget* m_DropTarget = nullptr;

	ComPtr<ID3D12RootSignature> m_RootSignature;
	ComPtr<ID3D12PipelineState> m_ViewPso;
	ComPtr<ID3D12PipelineState> m_PresentPso[2];  // [0] R10G10B10A2, [1] RGBA16F

	RenderTarget m_Scene;
	RenderTarget m_UI;
	bool m_ImguiReady = false;
	bool m_TargetsNeedResize = false;
	bool m_LinearFilterSupported = false;

	std::array<ImageSlot, kImageCount> m_Slots;
	CompareMode m_Mode = CompareMode::Split;
	int m_Shown = 0;
	float m_Split = kDefaultSplit;
	bool m_DraggingSplit = false;
	bool m_Panning = false;
	View m_View;
	std::optional<int> m_DragTarget;  // The slot files dragged over the window would go to.
	double m_LabelFlashUntil = 0.0;   // Shows the image labels for a moment after a toggle, even without the UI.

	int m_OutputChoice = 0;  // 0 = auto, otherwise OutputMode + 1
	int m_SDREncoding = 0;   // 0 = sRGB, 1 = gamma 2.2
	SDRTransfer m_DefaultDecoding = SDRTransfer::sRGB;
	float m_PaperWhiteNits = kDefaultPaperWhiteNits;
	float m_PeakNits = kDefaultPeakNits;
	bool m_PaperWhiteTouched = false;  // Until the user sets it, paper white follows Windows' SDR content brightness.
	bool m_PeakTouched = false;        // Until the user sets it, peak follows the display.
	bool m_Tonemap = false;
	bool m_HighlightOverPeak = false;
	bool m_Vsync = true;
	bool m_ShowUI = true;
	bool m_Fullscreen = false;
	WINDOWPLACEMENT m_RestorePlacement = { sizeof(WINDOWPLACEMENT) };
	ResolvedTheme m_Theme { Theme::Dark, std::nullopt };
	HBRUSH m_BackgroundBrush = nullptr;
	float m_PanelWidth = 380.f;
	float m_PanelRightMargin = 8.f;

	bool m_ProbeActive = false;
	std::array<std::optional<std::array<int, 2> >, kImageCount> m_ProbePixels;

	ComPtr<ID3D12Resource> m_CaptureBack;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_CaptureBackLayout { };
	std::string m_PendingCapture;
	bool m_CaptureRecorded = false;

	double m_NextDisplayPoll = 0.0;
	uint64_t m_FrameCount = 0;
	bool m_Running = true;
	int m_ExitCode = 0;
	bool m_InTick = false;      // Guards Tick against reentry from messages sent while it runs.
	bool m_InSizeMove = false;  // Between WM_ENTERSIZEMOVE and WM_EXITSIZEMOVE.
	// False for scripted runs (capture, frame count), whose window stays minimized and never takes focus.
	bool m_Interactive = true;
};
