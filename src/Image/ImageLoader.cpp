#include "Image/ImageLoader.h"

#include <Windows.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>

#define STBI_WINDOWS_UTF8
#define STBIW_WINDOWS_UTF8
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image.h>
#include <stb_image_write.h>

#include "Core/PathUtf8.h"

#pragma comment(lib, "shlwapi.lib")

using Microsoft::WRL::ComPtr;

namespace
{

// ITU-T H.273 code points.
constexpr uint8_t kPrimariesBT709 = 1;
constexpr uint8_t kPrimariesBT2020 = 9;
constexpr uint8_t kPrimariesP3D65 = 12;
constexpr uint8_t kTransferBT709 = 1;
constexpr uint8_t kTransferBT601 = 6;
constexpr uint8_t kTransferLinear = 8;
constexpr uint8_t kTransferSRGB = 13;
constexpr uint8_t kTransferBT2020TenBit = 14;
constexpr uint8_t kTransferBT2020TwelveBit = 15;
constexpr uint8_t kTransferPQ = 16;
constexpr uint8_t kTransferHLG = 18;

std::string LowerExtension(const std::string& utf8Path)
{
	std::string extension = PathToUtf8(Utf8ToPath(utf8Path).extension());
	std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return char(std::tolower(c)); });
	return extension;
}

uint32_t ReadBigEndian32(const uint8_t* bytes)
{
	return uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 | uint32_t(bytes[2]) << 8 | uint32_t(bytes[3]);
}

bool StartsWith(std::span<const uint8_t> bytes, std::initializer_list<uint8_t> magic)
{
	return bytes.size() >= magic.size() && std::equal(magic.begin(), magic.end(), bytes.begin());
}

bool IsPNG(std::span<const uint8_t> bytes)
{
	return StartsWith(bytes, { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A });
}

std::optional<GamutId> GamutFromPrimaries(uint8_t primaries)
{
	switch (primaries)
	{
	case kPrimariesBT709:
		return GamutId::Rec709;
	case kPrimariesBT2020:
		return GamutId::Rec2020;
	case kPrimariesP3D65:
		return GamutId::P3D65;
	default:
		return std::nullopt;
	}
}

std::optional<SDRTransfer> SDRTransferFromCode(uint8_t transfer)
{
	switch (transfer)
	{
	case kTransferLinear:
		return SDRTransfer::Linear;
	case kTransferSRGB:
		return SDRTransfer::sRGB;
	// The camera curves of BT.709 and its relatives, which displays show with BT.1886's 2.4 gamma.
	case kTransferBT709:
	case kTransferBT601:
	case kTransferBT2020TenBit:
	case kTransferBT2020TwelveBit:
		return SDRTransfer::Gamma24;
	default:
		return std::nullopt;
	}
}

// The profile's description, from a v2 'desc' (textDescriptionType) or v4 'mluc' (first record, UTF-16BE) tag, and
// the primaries and transfer of an ICC 4.4 'cicp' tag.
void ReadICCProfile(std::span<const uint8_t> icc, PNGColorInfo& out, std::optional<std::array<uint8_t, 2> >& cicp)
{
	if (icc.size() < 132 || std::memcmp(icc.data() + 36, "acsp", 4) != 0)
		return;
	const uint32_t tagCount = ReadBigEndian32(icc.data() + 128);
	for (uint32_t i = 0; i < tagCount && 132 + size_t(i + 1) * 12 <= icc.size(); ++i)
	{
		const uint8_t* entry = icc.data() + 132 + size_t(i) * 12;
		const uint32_t offset = ReadBigEndian32(entry + 4);
		const uint32_t size = ReadBigEndian32(entry + 8);
		if (size < 12 || size_t(offset) + size > icc.size())
			continue;
		const uint8_t* tag = icc.data() + offset;
		if (std::memcmp(entry, "cicp", 4) == 0 && std::memcmp(tag, "cicp", 4) == 0)
		{
			cicp = std::array<uint8_t, 2> { tag[8], tag[9] };
		}
		else if (std::memcmp(entry, "desc", 4) == 0 && std::memcmp(tag, "desc", 4) == 0)
		{
			const uint32_t length = ReadBigEndian32(tag + 8);
			const char* text = reinterpret_cast<const char*>(tag + 12);
			if (size_t(12) + length <= size)
				out.iccName.assign(text, strnlen(text, length));
		}
		else if (std::memcmp(entry, "desc", 4) == 0 && std::memcmp(tag, "mluc", 4) == 0 && size >= 28)
		{
			const uint32_t length = ReadBigEndian32(tag + 20);
			const uint32_t start = ReadBigEndian32(tag + 24);
			if (size_t(start) + length > size)
				continue;
			out.iccName.clear();
			// Keeps ASCII only, which is all the name heuristics need.
			for (uint32_t c = 0; c + 1 < length; c += 2)
			{
				const uint16_t unit = uint16_t(tag[start + c] << 8 | tag[start + c + 1]);
				if (unit == 0)
					break;
				out.iccName.push_back(unit < 128 ? char(unit) : '?');
			}
		}
	}
}

// Profiles without a cicp tag, like older HDR screenshot profiles, are recognized by a whole word "PQ" or "PeQ", or
// "2084" anywhere in their description. "HLG" works the same way.
std::optional<uint8_t> TransferFromICCName(const std::string& name)
{
	if (name.find("2084") != std::string::npos)
		return kTransferPQ;
	std::string word;
	for (size_t i = 0; i <= name.size(); ++i)
	{
		const char c = i < name.size() ? name[i] : ' ';
		if (std::isalnum(static_cast<unsigned char>(c)))
		{
			word.push_back(c);
			continue;
		}
		if (word == "PQ" || word == "PeQ")
			return kTransferPQ;
		if (word == "HLG")
			return kTransferHLG;
		word.clear();
	}
	return std::nullopt;
}

// HLG's inverse OETF, then its OOTF for a 1000 nit display with the system gamma of 1.2. Returns nits.
std::array<float, 3> HLGToNits(std::array<float, 3> signal)
{
	constexpr float a = 0.17883277f;
	constexpr float b = 0.28466892f;
	constexpr float c = 0.55991073f;
	for (float& e : signal)
	{
		e = std::clamp(e, 0.f, 1.f);
		e = e <= 0.5f ? e * e / 3.f : (std::exp((e - c) / a) + b) / 12.f;
	}
	const float luminance = 0.2627f * signal[0] + 0.6780f * signal[1] + 0.0593f * signal[2];
	const float scale = 1000.f * std::pow(std::max(luminance, 1e-9f), 0.2f);
	return { signal[0] * scale, signal[1] * scale, signal[2] * scale };
}

void ComputeMaxLevel(Image& image)
{
	const Mat3 toBT2020 = ConversionMatrix(GamutChromaticities(GamutId::Rec709), GamutChromaticities(GamutId::Rec2020));
	float maxLevel = 0.f;
	for (size_t i = 0; i < size_t(image.width) * image.height; ++i)
	{
		const float* p = &image.rgba[i * 4];
		const Vec3 v = Transform(toBT2020, { .x = p[0], .y = p[1], .z = p[2] });
		const float level = std::max({ v.x, v.y, v.z });
		if (std::isfinite(level))
			maxLevel = std::max(maxLevel, level);
	}
	image.maxLevel = maxLevel;
}

bool LoadPNG(std::span<const uint8_t> bytes, Image& out, std::string& error)
{
	PNGColorInfo color;
	ReadPNGColorInfo(bytes, color);

	int width = 0, height = 0, components = 0;
	stbi_us* pixels = stbi_load_16_from_memory(bytes.data(), int(bytes.size()), &width, &height, &components, 4);
	if (!pixels)
	{
		error = std::format("PNG decode failed: {}", stbi_failure_reason());
		return false;
	}
	const int bits = stbi_is_16_bit_from_memory(bytes.data(), int(bytes.size())) ? 16 : 8;
	out.width = width;
	out.height = height;
	out.rgba.resize(size_t(width) * height * 4);

	const GamutId gamut = color.primaries ? GamutFromPrimaries(*color.primaries).value_or(GamutId::Rec709) : GamutId::Rec709;
	const bool pq = color.transfer == kTransferPQ;
	const bool hlg = color.transfer == kTransferHLG;
	const std::string sourceNote = color.source.empty() ? std::string() : std::format(" from {}", color.source);
	if (pq || hlg)
	{
		// To linear Rec.709 in scRGB units.
		const Mat3 toBT709 = ConversionMatrix(GamutChromaticities(gamut), GamutChromaticities(GamutId::Rec709));
		for (size_t i = 0; i < size_t(width) * height; ++i)
		{
			std::array<float, 3> nits;
			if (pq)
			{
				for (int c = 0; c < 3; ++c)
					nits[c] = PQToLinear(pixels[i * 4 + c] / 65535.f) * 10000.f;
			}
			else
			{
				nits = HLGToNits({ pixels[i * 4] / 65535.f, pixels[i * 4 + 1] / 65535.f, pixels[i * 4 + 2] / 65535.f });
			}
			const Vec3 linear = Transform(toBT709, { .x = nits[0] / 80.f, .y = nits[1] / 80.f, .z = nits[2] / 80.f });
			float* p = &out.rgba[i * 4];
			p[0] = linear.x;
			p[1] = linear.y;
			p[2] = linear.z;
			p[3] = pixels[i * 4 + 3] / 65535.f;
		}
		out.isHDR = true;
		ComputeMaxLevel(out);
		out.description = std::format("{}-bit PNG, {} {}{}", bits, GamutName(gamut), pq ? "PQ" : "HLG (1000 nits)", sourceNote);
	}
	else
	{
		for (size_t i = 0; i < size_t(width) * height * 4; ++i)
			out.rgba[i] = pixels[i] / 65535.f;
		out.gamut = gamut;
		if (color.transfer)
			out.fileTransfer = SDRTransferFromCode(*color.transfer);
		else if (color.sRGBChunk)
			out.fileTransfer = SDRTransfer::sRGB;
		else if (color.gamma && std::abs(*color.gamma - 1.f) < 0.01f)
			out.fileTransfer = SDRTransfer::Linear;
		out.description = std::format("{}-bit PNG, SDR{}", bits, color.primaries ? std::format(", {}{}", GamutName(gamut), sourceNote) : std::string());
	}
	if (!color.iccName.empty())
		out.description += std::format(", ICC \"{}\"", color.iccName);
	stbi_image_free(pixels);
	return true;
}

bool LoadWithStb(std::span<const uint8_t> bytes, Image& out, std::string& error, const char* format)
{
	int width = 0, height = 0, components = 0;
	stbi_uc* pixels = stbi_load_from_memory(bytes.data(), int(bytes.size()), &width, &height, &components, 4);
	if (!pixels)
	{
		error = std::format("{} decode failed: {}", format, stbi_failure_reason());
		return false;
	}
	out.width = width;
	out.height = height;
	out.rgba.resize(size_t(width) * height * 4);
	for (size_t i = 0; i < out.rgba.size(); ++i)
		out.rgba[i] = pixels[i] / 255.f;
	stbi_image_free(pixels);
	out.description = std::format("8-bit {}, SDR", format);
	return true;
}

IWICImagingFactory* WICFactory()
{
	thread_local ComPtr<IWICImagingFactory> factory;
	if (!factory)
		CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
	return factory.Get();
}

// JPEG XR and anything stb_image can't read. Float and fixed point pixels are scRGB, as WIC defines them. Integer
// pixels are SDR.
bool LoadWithWIC(std::span<const uint8_t> bytes, Image& out, std::string& error)
{
	// Each worker thread initializes COM for itself. Repeat calls only add a reference.
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	IWICImagingFactory* factory = WICFactory();
	if (!factory)
	{
		error = "Windows Imaging Component is unavailable";
		return false;
	}
	ComPtr<IStream> stream;
	stream.Attach(SHCreateMemStream(bytes.data(), UINT(bytes.size())));
	ComPtr<IWICBitmapDecoder> decoder;
	if (!stream || FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)))
	{
		error = "Unrecognized image format";
		return false;
	}
	ComPtr<IWICBitmapFrameDecode> frame;
	WICPixelFormatGUID sourceFormat { };
	UINT width = 0, height = 0;
	if (FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetPixelFormat(&sourceFormat)) ||
	    FAILED(frame->GetSize(&width, &height)))
	{
		error = "Could not read the image's first frame";
		return false;
	}

	WICPixelFormatNumericRepresentation representation = WICPixelFormatNumericRepresentationUnspecified;
	UINT bitsPerPixel = 0;
	ComPtr<IWICComponentInfo> componentInfo;
	ComPtr<IWICPixelFormatInfo2> formatInfo;
	if (SUCCEEDED(factory->CreateComponentInfo(sourceFormat, &componentInfo)) && SUCCEEDED(componentInfo.As(&formatInfo)))
	{
		formatInfo->GetNumericRepresentation(&representation);
		formatInfo->GetBitsPerPixel(&bitsPerPixel);
	}
	const bool hdr = representation == WICPixelFormatNumericRepresentationFloat ||
	                 representation == WICPixelFormatNumericRepresentationFixed;

	GUID container { };
	decoder->GetContainerFormat(&container);
	const char* formatName = container == GUID_ContainerFormatWmp ? "JPEG XR" : container == GUID_ContainerFormatTiff ? "TIFF"
	                       : container == GUID_ContainerFormatWebp ? "WebP" : container == GUID_ContainerFormatHeif ? "HEIF" : "image";

	ComPtr<IWICFormatConverter> converter;
	const WICPixelFormatGUID targetFormat = hdr ? GUID_WICPixelFormat128bppRGBAFloat : GUID_WICPixelFormat32bppRGBA;
	if (FAILED(factory->CreateFormatConverter(&converter)) ||
	    FAILED(converter->Initialize(frame.Get(), targetFormat, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
	{
		error = std::format("Could not convert the {}'s pixels", formatName);
		return false;
	}

	out.width = int(width);
	out.height = int(height);
	out.rgba.resize(size_t(width) * height * 4);
	if (hdr)
	{
		const UINT stride = width * 16;
		if (FAILED(converter->CopyPixels(nullptr, stride, stride * height, reinterpret_cast<BYTE*>(out.rgba.data()))))
		{
			error = "Could not decode the pixels";
			return false;
		}
		out.isHDR = true;
		ComputeMaxLevel(out);
		out.description = std::format("{} bpp {}, scRGB (linear Rec.709)", bitsPerPixel, formatName);
	}
	else
	{
		std::vector<uint8_t> pixels(size_t(width) * height * 4);
		if (FAILED(converter->CopyPixels(nullptr, width * 4, UINT(pixels.size()), pixels.data())))
		{
			error = "Could not decode the pixels";
			return false;
		}
		for (size_t i = 0; i < pixels.size(); ++i)
			out.rgba[i] = pixels[i] / 255.f;
		out.description = std::format("{} bpp {}, SDR", bitsPerPixel, formatName);
	}
	return true;
}

std::vector<uint8_t> ReadFileBytes(const std::string& utf8Path, std::string& error)
{
	std::ifstream file(Utf8ToPath(utf8Path), std::ios::binary);
	if (!file)
	{
		error = "Could not open the file";
		return { };
	}
	std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	if (bytes.empty())
		error = "The file is empty";
	return bytes;
}

}  // namespace

const char* SDRTransferName(SDRTransfer transfer)
{
	static const char* const kNames[] = { "sRGB", "Gamma 2.2", "Gamma 2.4", "Linear" };
	return kNames[int(transfer)];
}

bool ReadPNGColorInfo(std::span<const uint8_t> bytes, PNGColorInfo& out)
{
	out = { };
	if (!IsPNG(bytes))
		return false;
	std::optional<std::array<uint8_t, 4> > cicpChunk;
	std::optional<std::array<uint8_t, 2> > iccCICP;
	size_t position = 8;
	while (position + 12 <= bytes.size())
	{
		const uint32_t length = ReadBigEndian32(bytes.data() + position);
		const uint8_t* type = bytes.data() + position + 4;
		const uint8_t* body = type + 4;
		if (position + 12 + size_t(length) > bytes.size() || std::memcmp(type, "IDAT", 4) == 0)
			break;
		if (std::memcmp(type, "cICP", 4) == 0 && length == 4)
		{
			cicpChunk = std::array<uint8_t, 4> { body[0], body[1], body[2], body[3] };
		}
		else if (std::memcmp(type, "iCCP", 4) == 0)
		{
			// A profile name of up to 79 bytes and its terminator, a compression method byte, then zlib data.
			const uint8_t* nameEnd = static_cast<const uint8_t*>(std::memchr(body, 0, std::min<size_t>(length, 80)));
			if (nameEnd && size_t(nameEnd - body) + 2 < length)
			{
				const uint8_t* compressed = nameEnd + 2;
				const int compressedSize = int(length - (compressed - body));
				int iccSize = 0;
				char* icc = stbi_zlib_decode_malloc_guesssize_headerflag(reinterpret_cast<const char*>(compressed),
				                                                         compressedSize, 4096, &iccSize, 1);
				if (icc)
				{
					ReadICCProfile({ reinterpret_cast<const uint8_t*>(icc), size_t(iccSize) }, out, iccCICP);
					STBI_FREE(icc);
				}
			}
		}
		else if (std::memcmp(type, "gAMA", 4) == 0 && length == 4)
		{
			// The file gamma times 100000: 45455 is a 1/2.2 encoding.
			const uint32_t gamma = ReadBigEndian32(body);
			if (gamma > 0)
				out.gamma = 100000.f / float(gamma);
		}
		else if (std::memcmp(type, "sRGB", 4) == 0)
		{
			out.sRGBChunk = true;
		}
		position += 12 + size_t(length);
	}

	// cICP takes precedence over iCCP, as the PNG specification says.
	if (cicpChunk)
	{
		out.primaries = (*cicpChunk)[0];
		out.transfer = (*cicpChunk)[1];
		out.source = "cICP";
	}
	else if (iccCICP)
	{
		out.primaries = (*iccCICP)[0];
		out.transfer = (*iccCICP)[1];
		out.source = "ICC cicp tag";
	}
	else if (const std::optional<uint8_t> transfer = TransferFromICCName(out.iccName))
	{
		out.primaries = kPrimariesBT2020;
		out.transfer = transfer;
		out.source = "ICC profile name";
	}
	return true;
}

bool LoadImageMemory(std::span<const uint8_t> bytes, Image& out, std::string& error)
{
	out = Image { };
	if (bytes.size() < 8)
	{
		error = "Not an image";
		return false;
	}
	if (IsPNG(bytes))
		return LoadPNG(bytes, out, error);
	if (StartsWith(bytes, { 0xFF, 0xD8, 0xFF }))
		return LoadWithStb(bytes, out, error, "JPEG");
	if (StartsWith(bytes, { 'B', 'M' }))
		return LoadWithStb(bytes, out, error, "BMP");
	if (StartsWith(bytes, { 'G', 'I', 'F' }))
		return LoadWithStb(bytes, out, error, "GIF");
	return LoadWithWIC(bytes, out, error);
}

bool LoadImageFile(const std::string& utf8Path, Image& out, std::string& error)
{
	const std::vector<uint8_t> bytes = ReadFileBytes(utf8Path, error);
	if (bytes.empty())
		return false;
	// TGA has no signature, so the extension decides.
	if (LowerExtension(utf8Path) == ".tga")
	{
		out = Image { };
		return LoadWithStb(bytes, out, error, "TGA");
	}
	return LoadImageMemory(bytes, out, error);
}

bool LoadDIB(std::span<const uint8_t> dib, Image& out, std::string& error)
{
	out = Image { };
	if (dib.size() < sizeof(BITMAPINFOHEADER))
	{
		error = "The bitmap is truncated";
		return false;
	}
	BITMAPINFOHEADER header;
	std::memcpy(&header, dib.data(), sizeof(header));
	// stb_image reads BMP files, which are the DIB behind a file header that says where the pixels start.
	size_t pixelOffset = header.biSize;
	if (header.biCompression == BI_BITFIELDS && header.biSize == sizeof(BITMAPINFOHEADER))
		pixelOffset += 3 * sizeof(DWORD);
	const size_t colors = header.biClrUsed != 0 ? header.biClrUsed : header.biBitCount <= 8 ? size_t(1) << header.biBitCount : 0;
	pixelOffset += colors * sizeof(RGBQUAD);

	BITMAPFILEHEADER fileHeader = { };
	fileHeader.bfType = 'B' | ('M' << 8);
	fileHeader.bfSize = DWORD(sizeof(fileHeader) + dib.size());
	fileHeader.bfOffBits = DWORD(sizeof(fileHeader) + pixelOffset);
	std::vector<uint8_t> file(sizeof(fileHeader) + dib.size());
	std::memcpy(file.data(), &fileHeader, sizeof(fileHeader));
	std::memcpy(file.data() + sizeof(fileHeader), dib.data(), dib.size());
	if (!LoadWithStb(file, out, error, "bitmap"))
		return false;
	out.description = "8-bit bitmap, SDR";
	return true;
}

bool IsSupportedImageExtension(const std::string& utf8Path)
{
	const std::string extension = LowerExtension(utf8Path);
	for (const char* supported : { ".png", ".jxr", ".wdp", ".hdp", ".jpg", ".jpeg", ".bmp", ".gif", ".tga", ".tif", ".tiff",
	                               ".webp", ".heic", ".heif", ".avif" })
	{
		if (extension == supported)
			return true;
	}
	return false;
}

bool WritePng(const std::string& utf8Path, int width, int height, const unsigned char* rgba8, std::string& error)
{
	if (!stbi_write_png(utf8Path.c_str(), width, height, 4, rgba8, width * 4))
	{
		error = "stbi_write_png failed";
		return false;
	}
	return true;
}

namespace
{

uint32_t UpdatePngCrc(uint32_t crc, const unsigned char* bytes, size_t size)
{
	for (size_t i = 0; i < size; ++i)
	{
		crc ^= bytes[i];
		for (int bit = 0; bit < 8; ++bit)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0u);
	}
	return crc;
}

void AppendBigEndian32(std::vector<unsigned char>& out, uint32_t value)
{
	for (int shift = 24; shift >= 0; shift -= 8)
		out.push_back(static_cast<unsigned char>(value >> shift));
}

void AppendPngChunk(std::vector<unsigned char>& out, const char type[4], const unsigned char* data, size_t size)
{
	AppendBigEndian32(out, uint32_t(size));
	const size_t typeStart = out.size();
	out.insert(out.end(), type, type + 4);
	out.insert(out.end(), data, data + size);
	AppendBigEndian32(out, ~UpdatePngCrc(0xFFFFFFFFu, out.data() + typeStart, size + 4));
}

}  // namespace

bool WriteCICPPng(const std::string& utf8Path, int width, int height, const uint16_t* rgb16, uint8_t primaries,
                  uint8_t transfer, int significantBits, std::string& error)
{
	std::vector<unsigned char> out = { 137, 80, 78, 71, 13, 10, 26, 10 };

	unsigned char ihdr[13] = { };
	for (int i = 0; i < 4; ++i)
	{
		ihdr[i] = static_cast<unsigned char>(uint32_t(width) >> (24 - 8 * i));
		ihdr[4 + i] = static_cast<unsigned char>(uint32_t(height) >> (24 - 8 * i));
	}
	ihdr[8] = 16;  // Bit depth.
	ihdr[9] = 2;   // Colour type RGB.
	AppendPngChunk(out, "IHDR", ihdr, sizeof(ihdr));

	// RGB (identity matrix), full range. Decoders give cICP precedence over the other colour chunks.
	const unsigned char cicp[4] = { primaries, transfer, 0, 1 };
	AppendPngChunk(out, "cICP", cicp, sizeof(cicp));

	if (significantBits > 0 && significantBits < 16)
	{
		const unsigned char sbit[3] = { (unsigned char)significantBits, (unsigned char)significantBits,
		                                (unsigned char)significantBits };
		AppendPngChunk(out, "sBIT", sbit, sizeof(sbit));
	}

	// Each row is filter type 0 followed by big-endian samples.
	const size_t rowBytes = size_t(width) * 6 + 1;
	std::vector<unsigned char> raw(rowBytes * height);
	for (int y = 0; y < height; ++y)
	{
		unsigned char* row = &raw[rowBytes * y];
		row[0] = 0;
		const uint16_t* source = rgb16 + size_t(y) * width * 3;
		for (size_t i = 0; i < size_t(width) * 3; ++i)
		{
			row[1 + 2 * i] = static_cast<unsigned char>(source[i] >> 8);
			row[2 + 2 * i] = static_cast<unsigned char>(source[i] & 0xFF);
		}
	}

	int compressedSize = 0;
	unsigned char* compressed = stbi_zlib_compress(raw.data(), int(raw.size()), &compressedSize,
	                                               stbi_write_png_compression_level);
	if (!compressed)
	{
		error = "stbi_zlib_compress failed";
		return false;
	}
	AppendPngChunk(out, "IDAT", compressed, size_t(compressedSize));
	STBIW_FREE(compressed);
	AppendPngChunk(out, "IEND", nullptr, 0);

	std::ofstream file(Utf8ToPath(utf8Path), std::ios::binary);
	file.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
	file.close();
	if (!file)
	{
		error = "Could not write the file";
		return false;
	}
	return true;
}
