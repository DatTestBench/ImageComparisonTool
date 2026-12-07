#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Color/ColorSpace.h"

// How an SDR image's encoded values turn into linear light.
enum class SDRTransfer { sRGB, Gamma22, Gamma24, Linear, Count };

const char* SDRTransferName(SDRTransfer transfer);

struct Image
{
	int width = 0;
	int height = 0;
	// 4 floats per pixel, top row first. An HDR image holds linear Rec.709 in scRGB units, where 1.0 = 80 nits. An SDR
	// image holds its encoded values in [0, 1], which the viewer decodes with the transfer the user picks.
	std::vector<float> rgba;
	bool isHDR = false;
	// The primaries of an SDR image's values. HDR images are already converted to Rec.709.
	GamutId gamut = GamutId::Rec709;
	// The transfer the file declares for its SDR values, when it declares one.
	std::optional<SDRTransfer> fileTransfer;
	// HDR only: the brightest maxRGB in BT.2020, in scRGB units. Ignores NaN and infinity.
	float maxLevel = 0.f;
	std::string description;  // The format and how it was interpreted.

	std::span<const float, 4> Pixel(int x, int y) const
	{
		return std::span<const float, 4>(&rgba[(size_t(y) * width + x) * 4], 4);
	}
};

// The color information a PNG declares, from its cICP, iCCP, gAMA and sRGB chunks.
struct PNGColorInfo
{
	// cICP chunk, or else the ICC profile's cicp tag, or else a PQ or HLG profile recognized by its name.
	std::optional<uint8_t> primaries;
	std::optional<uint8_t> transfer;
	std::string source;   // Where primaries and transfer came from, for the description.
	std::string iccName;  // The ICC profile's description.
	std::optional<float> gamma;  // gAMA, as the decoding exponent.
	bool sRGBChunk = false;
};

// Reads the color chunks of a PNG held in memory. Returns false when the data isn't a PNG.
bool ReadPNGColorInfo(std::span<const uint8_t> bytes, PNGColorInfo& out);

// Decodes PNG (SDR, or HDR with cICP or an ICC profile declaring PQ or HLG), JPEG XR, JPEG, BMP, GIF, TGA, TIFF, and
// whatever else Windows Imaging Component has a codec for.
bool LoadImageMemory(std::span<const uint8_t> bytes, Image& out, std::string& error);
bool LoadImageFile(const std::string& utf8Path, Image& out, std::string& error);

// A device-independent bitmap as the clipboard's CF_DIB holds it: a BITMAPINFOHEADER and what follows.
bool LoadDIB(std::span<const uint8_t> dib, Image& out, std::string& error);

bool IsSupportedImageExtension(const std::string& utf8Path);

bool WritePng(const std::string& utf8Path, int width, int height, const unsigned char* rgba8, std::string& error);

// 16-bit RGB PNG tagged with cICP. rgb16 holds tightly packed samples, top row first. significantBits below 16 writes
// an sBIT chunk recording the source precision.
bool WriteCICPPng(const std::string& utf8Path, int width, int height, const uint16_t* rgb16, uint8_t primaries,
                  uint8_t transfer, int significantBits, std::string& error);
