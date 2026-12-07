#include "Clipboard.h"

#include <shellapi.h>

#include <filesystem>

#include "Core/PathUtf8.h"

namespace
{

// Another app may hold the clipboard for a moment, so retry briefly.
bool OpenClipboardWithRetry(HWND owner)
{
	for (int attempt = 0; attempt < 8; ++attempt)
	{
		if (OpenClipboard(owner))
			return true;
		Sleep(DWORD(5) << attempt);
	}
	return false;
}

std::vector<uint8_t> GlobalBytes(HANDLE handle)
{
	std::vector<uint8_t> bytes;
	if (!handle)
		return bytes;
	const auto* data = static_cast<const uint8_t*>(GlobalLock(handle));
	if (data)
	{
		bytes.assign(data, data + GlobalSize(handle));
		GlobalUnlock(handle);
	}
	return bytes;
}

std::vector<std::string> DroppedFiles(HDROP drop)
{
	std::vector<std::string> files;
	const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
	for (UINT i = 0; i < count; ++i)
	{
		std::wstring path(DragQueryFileW(drop, i, nullptr, 0), L'\0');
		DragQueryFileW(drop, i, path.data(), UINT(path.size() + 1));
		files.push_back(PathToUtf8(path));
	}
	return files;
}

}  // namespace

std::vector<std::string> FilesFromHDROP(HDROP drop)
{
	return DroppedFiles(drop);
}

ClipboardImage ReadClipboardImage(HWND owner)
{
	ClipboardImage result;
	if (!OpenClipboardWithRetry(owner))
	{
		result.error = "The clipboard is in use by another app";
		return result;
	}
	static const UINT pngFormat = RegisterClipboardFormatW(L"PNG");

	if (HANDLE handle = GetClipboardData(CF_HDROP))
	{
		if (const auto drop = static_cast<HDROP>(GlobalLock(handle)))
		{
			result.files = DroppedFiles(drop);
			GlobalUnlock(handle);
		}
	}
	if (result.files.empty() && IsClipboardFormatAvailable(pngFormat))
		result.png = GlobalBytes(GetClipboardData(pngFormat));
	if (result.files.empty() && result.png.empty() && IsClipboardFormatAvailable(CF_DIB))
		result.dib = GlobalBytes(GetClipboardData(CF_DIB));
	if (result.files.empty() && result.png.empty() && result.dib.empty())
	{
		// A path copied as text, such as from Explorer's "Copy as path", which adds quotes.
		if (HANDLE handle = GetClipboardData(CF_UNICODETEXT))
		{
			if (const auto* text = static_cast<const wchar_t*>(GlobalLock(handle)))
			{
				std::wstring path = text;
				GlobalUnlock(handle);
				std::erase(path, L'"');
				while (!path.empty() && iswspace(path.back()))
					path.pop_back();
				std::error_code ec;
				if (!path.empty() && std::filesystem::is_regular_file(path, ec))
					result.files.push_back(PathToUtf8(path));
			}
		}
	}
	CloseClipboard();

	if (result.files.empty() && result.png.empty() && result.dib.empty())
		result.error = "The clipboard holds no image or image file";
	return result;
}
