#include <Windows.h>
#include <ole2.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>

#include "App.h"

// Keeps overlays like RivaTuner's from injecting into the window.
extern "C" {
__declspec(dllexport) DWORD RTSSHooksCompatibility = 0x00000000;
}

namespace
{

const char kUsage[] =
"ImageComparisonTool [imageA] [imageB] [options]\n"
"  --mode <m>                 split (default) | side-by-side | toggle\n"
"  --show <a|b>               The image toggle mode shows (default: a)\n"
"  --split <f>                Split position across the image area, 0 to 1 (default: 0.5)\n"
"  --output <mode>            auto | sdr | scrgb | hdr10\n"
"  --paper-white <n>          Nits SDR images show white at (default: the Windows SDR content brightness)\n"
"  --peak-nits <n>            Display peak for the tonemapper and the highlight (default: from the display)\n"
"  --sdr-decoding <t>         For SDR images that don't declare one: srgb (default) | gamma22 | gamma24 | linear\n"
"  --sdr-encoding <t>         SDR output encoding: srgb (default) | gamma22\n"
"  --tonemap                  Roll highlights above peak off into the display's range\n"
"  --highlight-over-peak      Paint pixels above peak red\n"
"  --size <W>x<H>             Window client size (default: where the window was last closed)\n"
"  --fullscreen               Start fullscreen (Alt+Enter toggles it)\n"
"  --no-ui                    Start with the UI hidden (F1 toggles it)\n"
"  --theme <t>                auto (default: follows the Windows app theme) | light | dark\n"
"  --capture <file.png>       Save the rendered frame and exit. PQ BT.2020 with cICP in HDR output\n"
"  --frames <n>               Exit after n frames\n"
"  --debug                    Enable the D3D12 debug layer; exit non-zero on any validation error\n";

}  // namespace

int main(int argc, char** argv)
{
	// Runs as a console program so stdout works for scripts. The manifest asks Windows not to open a console when
	// started from Explorer, but versions without that policy still open one, which nobody reads, so close it.
	FILE* stream = nullptr;
	DWORD consoleProcesses[2];
	if (GetConsoleProcessList(consoleProcesses, 2) == 1)
	{
		FreeConsole();
		freopen_s(&stream, "NUL", "w", stdout);
		freopen_s(&stream, "NUL", "w", stderr);
	}
	if (_fileno(stdout) < 0)
		freopen_s(&stream, "NUL", "w", stdout);
	if (_fileno(stderr) < 0)
		freopen_s(&stream, "NUL", "w", stderr);

	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	AppOptions options;
	int imageCount = 0;
	for (int i = 1; i < argc; ++i)
	{
		const std::string arg = argv[i];
		const auto next = [&]() -> const char*
		{
			if (i + 1 >= argc)
			{
				std::println(stderr, "{} needs a value", arg);
				exit(2);
			}
			return argv[++i];
		};
		if (arg == "--mode")
		{
			const std::string mode = next();
			if (mode == "split")
				options.mode = CompareMode::Split;
			else if (mode == "side-by-side")
				options.mode = CompareMode::SideBySide;
			else if (mode == "toggle")
				options.mode = CompareMode::Toggle;
			else
			{
				std::println(stderr, "--mode expects split, side-by-side or toggle");
				return 2;
			}
		}
		else if (arg == "--show")
		{
			const std::string shown = next();
			if (shown != "a" && shown != "b")
			{
				std::println(stderr, "--show expects a or b");
				return 2;
			}
			options.shown = shown == "a" ? 0 : 1;
		}
		else if (arg == "--split")
			options.split = float(atof(next()));
		else if (arg == "--output")
			options.output = next();
		else if (arg == "--paper-white")
			options.paperWhiteNits = float(atof(next()));
		else if (arg == "--peak-nits")
			options.peakNits = float(atof(next()));
		else if (arg == "--sdr-decoding")
		{
			const std::string name = next();
			const char* const names[] = { "srgb", "gamma22", "gamma24", "linear" };
			int found = -1;
			for (int t = 0; t < 4; ++t)
			{
				if (name == names[t])
					found = t;
			}
			if (found < 0)
			{
				std::println(stderr, "--sdr-decoding expects srgb, gamma22, gamma24 or linear");
				return 2;
			}
			options.sdrDecoding = SDRTransfer(found);
		}
		else if (arg == "--sdr-encoding")
		{
			const std::string name = next();
			if (name != "srgb" && name != "gamma22")
			{
				std::println(stderr, "--sdr-encoding expects srgb or gamma22");
				return 2;
			}
			options.sdrEncoding = name == "srgb" ? 0 : 1;
		}
		else if (arg == "--tonemap")
			options.tonemap = true;
		else if (arg == "--highlight-over-peak")
			options.highlightOverPeak = true;
		else if (arg == "--size")
		{
			if (sscanf_s(next(), "%dx%d", &options.width, &options.height) != 2)
			{
				std::println(stderr, "--size expects WxH");
				return 2;
			}
			options.sizeGiven = true;
		}
		else if (arg == "--fullscreen")
			options.fullscreen = true;
		else if (arg == "--no-ui")
			options.hideUI = true;
		else if (arg == "--theme")
		{
			const std::optional<Theme> theme = ParseTheme(next());
			if (!theme)
			{
				std::println(stderr, "--theme expects auto, light or dark");
				return 2;
			}
			options.theme = theme.value();
		}
		else if (arg == "--capture")
			options.capturePath = next();
		else if (arg == "--frames")
			options.exitAfterFrames = atoi(next());
		else if (arg == "--debug")
			options.debugLayer = true;
		else if (arg == "--help" || arg == "-h")
		{
			std::print("{}", kUsage);
			return 0;
		}
		else if (arg.rfind("--", 0) == 0)
		{
			std::print(stderr, "Unknown option {}\n\n{}", arg, kUsage);
			return 2;
		}
		else if (imageCount < kImageCount)
			options.images[imageCount++] = arg;
		else
		{
			std::println(stderr, "At most two images can be given");
			return 2;
		}
	}

	// OLE, for drag and drop. It also initializes COM for the file dialog.
	OleInitialize(nullptr);
	int code = 0;
	{
		App app;
		code = app.Run(options);
	}
	OleUninitialize();
	return code;
}
