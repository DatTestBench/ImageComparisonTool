#pragma once

#include <Windows.h>
#include <shellapi.h>

#include <cstdint>
#include <string>
#include <vector>

// What a paste can load. At most one of files, png and dib is filled, in that order of preference.
struct ClipboardImage
{
	std::vector<std::string> files;  // Copied files (CF_HDROP), or a path copied as text. UTF-8.
	std::vector<uint8_t> png;        // The registered "PNG" format, which keeps HDR PNGs' cICP and ICC chunks.
	std::vector<uint8_t> dib;        // CF_DIB, for screenshots and images copied from most apps. SDR only.
	std::string error;               // Set when there is nothing to paste.
};

ClipboardImage ReadClipboardImage(HWND owner);

// The paths in a file list, as the clipboard and drag and drop give it. UTF-8.
std::vector<std::string> FilesFromHDROP(HDROP drop);
