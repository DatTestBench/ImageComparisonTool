// Checks the image loader's color handling: PQ and SDR PNGs, PQ declared through an ICC profile, and clipboard DIBs.

#include <Windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <format>
#include <print>
#include <string>
#include <vector>

#include "Image/ImageLoader.h"

extern "C" unsigned char* stbi_zlib_compress(unsigned char* data, int dataLength, int* outLength, int quality);

namespace
{

int g_Failures = 0;

void Check(bool condition, const std::string& what)
{
	if (!condition)
	{
		std::println("FAIL: {}", what);
		++g_Failures;
	}
}

bool Near(float a, float b, float tolerance)
{
	return std::abs(a - b) <= tolerance;
}

std::vector<uint8_t> ReadBytes(const std::filesystem::path& path)
{
	std::ifstream file(path, std::ios::binary);
	return { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
}

uint32_t Crc(const uint8_t* bytes, size_t size)
{
	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < size; ++i)
	{
		crc ^= bytes[i];
		for (int bit = 0; bit < 8; ++bit)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0u);
	}
	return ~crc;
}

void PutBigEndian32(std::vector<uint8_t>& out, uint32_t value)
{
	for (int shift = 24; shift >= 0; shift -= 8)
		out.push_back(uint8_t(value >> shift));
}

std::vector<uint8_t> Chunk(const char type[4], const std::vector<uint8_t>& body)
{
	std::vector<uint8_t> out;
	PutBigEndian32(out, uint32_t(body.size()));
	out.insert(out.end(), type, type + 4);
	out.insert(out.end(), body.begin(), body.end());
	PutBigEndian32(out, Crc(out.data() + 4, body.size() + 4));
	return out;
}

// A minimal ICC profile with a v2 'desc' tag and, optionally, a 'cicp' tag.
std::vector<uint8_t> MakeICC(const std::string& name, bool withCICP)
{
	std::vector<uint8_t> icc(128, 0);
	std::memcpy(icc.data() + 36, "acsp", 4);
	const uint32_t tagCount = withCICP ? 2 : 1;
	PutBigEndian32(icc, tagCount);
	const size_t tableEnd = 132 + tagCount * 12;
	std::vector<uint8_t> desc = { 'd', 'e', 's', 'c', 0, 0, 0, 0 };
	PutBigEndian32(desc, uint32_t(name.size() + 1));
	desc.insert(desc.end(), name.begin(), name.end());
	desc.push_back(0);
	while (desc.size() % 4)
		desc.push_back(0);
	const std::vector<uint8_t> cicp = { 'c', 'i', 'c', 'p', 0, 0, 0, 0, 9, 16, 0, 1 };

	const auto entry = [&](const char* signature, size_t offset, size_t size)
	{
		icc.insert(icc.end(), signature, signature + 4);
		PutBigEndian32(icc, uint32_t(offset));
		PutBigEndian32(icc, uint32_t(size));
	};
	entry("desc", tableEnd, desc.size());
	if (withCICP)
		entry("cicp", tableEnd + desc.size(), cicp.size());
	icc.insert(icc.end(), desc.begin(), desc.end());
	if (withCICP)
		icc.insert(icc.end(), cicp.begin(), cicp.end());
	return icc;
}

// Replaces a PNG's cICP chunk with an iCCP chunk holding the profile.
std::vector<uint8_t> ReplaceCICPWithICC(const std::vector<uint8_t>& png, std::vector<uint8_t> icc)
{
	std::vector<uint8_t> out(png.begin(), png.begin() + 8);
	size_t position = 8;
	while (position + 12 <= png.size())
	{
		const uint32_t length = uint32_t(png[position]) << 24 | uint32_t(png[position + 1]) << 16 |
		                        uint32_t(png[position + 2]) << 8 | png[position + 3];
		const size_t end = position + 12 + length;
		if (std::memcmp(&png[position + 4], "cICP", 4) == 0)
		{
			int compressedSize = 0;
			unsigned char* compressed = stbi_zlib_compress(icc.data(), int(icc.size()), &compressedSize, 8);
			std::vector<uint8_t> body = { 'H', 'D', 'R', 0, 0 };
			body.insert(body.end(), compressed, compressed + compressedSize);
			free(compressed);
			const std::vector<uint8_t> chunk = Chunk("iCCP", body);
			out.insert(out.end(), chunk.begin(), chunk.end());
		}
		else
			out.insert(out.end(), png.begin() + position, png.begin() + end);
		position = end;
	}
	return out;
}

}  // namespace

int main()
{
	const std::filesystem::path folder = std::filesystem::temp_directory_path() / "image_comparison_loader_tests";
	std::filesystem::create_directories(folder);

	// PQ BT.2020: 100 nits white, 1000 nits white and 1000 nits of pure BT.2020 red.
	const float levels[3][3] = { { 100.f, 100.f, 100.f }, { 1000.f, 1000.f, 1000.f }, { 1000.f, 0.f, 0.f } };
	std::vector<uint16_t> rgb16;
	for (const auto& pixel : levels)
	{
		for (const float nits : pixel)
			rgb16.push_back(uint16_t(std::lround(LinearToPQ(nits / 10000.f) * 65535.f)));
	}
	const std::string pqPath = (folder / "pq.png").string();
	std::string error;
	Check(WriteCICPPng(pqPath, 3, 1, rgb16.data(), 9, 16, 16, error), "write PQ PNG: " + error);

	Image image;
	Check(LoadImageFile(pqPath, image, error), "load PQ PNG: " + error);
	Check(image.isHDR, "PQ PNG is HDR");
	Check(Near(image.Pixel(0, 0)[1] * 80.f, 100.f, 0.5f), std::format("PQ 100 nits: got {}", image.Pixel(0, 0)[1] * 80.f));
	Check(Near(image.Pixel(1, 0)[0] * 80.f, 1000.f, 3.f), std::format("PQ 1000 nits: got {}", image.Pixel(1, 0)[0] * 80.f));
	// BT.2020 red is outside Rec.709, so it has negative green and blue there, and its luminance stays the same.
	const std::span<const float, 4> red = image.Pixel(2, 0);
	const float redLuminance = (0.2126f * red[0] + 0.7152f * red[1] + 0.0722f * red[2]) * 80.f;
	Check(red[1] < 0.f && Near(redLuminance, 1000.f * 0.2627f, 3.f), std::format("PQ BT.2020 red luminance: got {}", redLuminance));
	Check(Near(image.maxLevel * 80.f, 1000.f, 3.f), std::format("PQ max level: got {}", image.maxLevel * 80.f));

	// The same pixels, declared PQ by an ICC profile's cicp tag, and by a profile name alone.
	const std::vector<uint8_t> pqBytes = ReadBytes(pqPath);
	for (const bool withCICP : { true, false })
	{
		const std::vector<uint8_t> iccPNG = ReplaceCICPWithICC(pqBytes, MakeICC(withCICP ? "Some HDR profile" : "Rec2100 PQ", withCICP));
		PNGColorInfo info;
		Check(ReadPNGColorInfo(iccPNG, info), "read ICC PNG color info");
		Check(info.transfer == 16 && info.primaries == 9, std::format("ICC PQ detection ({}): source '{}'", withCICP ? "cicp tag" : "name", info.source));
		Image iccImage;
		Check(LoadImageMemory(iccPNG, iccImage, error) && iccImage.isHDR && Near(iccImage.Pixel(1, 0)[0] * 80.f, 1000.f, 3.f),
		      "load PQ PNG declared by ICC");
	}
	// A profile whose name only mentions PQ inside another word is SDR.
	{
		PNGColorInfo info;
		ReadPNGColorInfo(ReplaceCICPWithICC(pqBytes, MakeICC("OPQRST display", false)), info);
		Check(!info.transfer, "ICC name without a whole word PQ stays SDR");
	}

	// An SDR PNG keeps its encoded values.
	const unsigned char sdr[8] = { 255, 128, 0, 255, 10, 20, 30, 255 };
	const std::string sdrPath = (folder / "sdr.png").string();
	Check(WritePng(sdrPath, 2, 1, sdr, error), "write SDR PNG");
	Check(LoadImageFile(sdrPath, image, error) && !image.isHDR, "load SDR PNG: " + error);
	Check(Near(image.Pixel(0, 0)[1], 128.f / 255.f, 1e-4f) && Near(image.Pixel(1, 0)[2], 30.f / 255.f, 1e-4f), "SDR PNG values");

	// A 32-bit bottom-up DIB, as the clipboard holds one, with an all-zero alpha channel.
	std::vector<uint8_t> dib(sizeof(BITMAPINFOHEADER) + 2 * 2 * 4);
	BITMAPINFOHEADER header = { sizeof(header), 2, 2, 1, 32, BI_RGB };
	std::memcpy(dib.data(), &header, sizeof(header));
	const uint8_t pixels[16] = { 0, 0, 255, 0, 0, 255, 0, 0,  // Bottom row: red, green (BGRA).
	                             255, 0, 0, 0, 255, 255, 255, 0 };  // Top row: blue, white.
	std::memcpy(dib.data() + sizeof(header), pixels, sizeof(pixels));
	Check(LoadDIB(dib, image, error), "load DIB: " + error);
	Check(image.width == 2 && image.height == 2, "DIB size");
	Check(image.Pixel(0, 0)[2] == 1.f && image.Pixel(0, 0)[0] == 0.f, "DIB top-left is blue");
	Check(image.Pixel(0, 1)[0] == 1.f && image.Pixel(1, 1)[1] == 1.f, "DIB bottom row is red, green");

	std::filesystem::remove_all(folder);
	if (g_Failures == 0)
		std::println("All loader tests passed");
	return g_Failures == 0 ? 0 : 1;
}
