#include "Color/ColorSpace.h"

#include <algorithm>
#include <cmath>

namespace
{

constexpr Chromaticities kGamuts[] = {
	{ 0.640f, 0.330f, 0.300f, 0.600f, 0.150f, 0.060f, 0.3127f, 0.3290f },          // Rec.709
	{ 0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f },          // P3-D65
	{ 0.708f, 0.292f, 0.170f, 0.797f, 0.131f, 0.046f, 0.3127f, 0.3290f },          // Rec.2020
};

constexpr Mat3 kBradford = {
	{ { 0.8951f, 0.2664f, -0.1614f },
	  { -0.7502f, 1.7135f, 0.0367f },
	  { 0.0389f, -0.0685f, 1.0296f } }
};

Vec3 WhiteXYZ(const Chromaticities& c)
{
	return { c.wx / c.wy, 1.f, (1.f - c.wx - c.wy) / c.wy };
}

bool SameWhite(const Chromaticities& a, const Chromaticities& b)
{
	return std::abs(a.wx - b.wx) < 1e-5f && std::abs(a.wy - b.wy) < 1e-5f;
}

// Bradford adaptation of XYZ from one white point to another.
Mat3 BradfordAdaptation(const Chromaticities& from, const Chromaticities& to)
{
	const Vec3 src = Transform(kBradford, WhiteXYZ(from));
	const Vec3 dst = Transform(kBradford, WhiteXYZ(to));
	const Mat3 scale = { { { dst.x / src.x, 0.f, 0.f }, { 0.f, dst.y / src.y, 0.f }, { 0.f, 0.f, dst.z / src.z } } };
	return Multiply(Inverse(kBradford), Multiply(scale, kBradford));
}

}  // namespace

Mat3 Multiply(const Mat3& a, const Mat3& b)
{
	Mat3 r { };
	for (int i = 0; i < 3; ++i)
	{
		for (int j = 0; j < 3; ++j)
		{
			for (int k = 0; k < 3; ++k)
				r.m[i][j] += a.m[i][k] * b.m[k][j];
		}
	}
	return r;
}

Mat3 Inverse(const Mat3& a)
{
	const auto& m = a.m;
	const double c00 = double(m[1][1]) * m[2][2] - double(m[1][2]) * m[2][1];
	const double c01 = double(m[1][2]) * m[2][0] - double(m[1][0]) * m[2][2];
	const double c02 = double(m[1][0]) * m[2][1] - double(m[1][1]) * m[2][0];
	const double invDet = 1.0 / (m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02);

	Mat3 r;
	r.m[0][0] = float(c00 * invDet);
	r.m[0][1] = float((double(m[0][2]) * m[2][1] - double(m[0][1]) * m[2][2]) * invDet);
	r.m[0][2] = float((double(m[0][1]) * m[1][2] - double(m[0][2]) * m[1][1]) * invDet);
	r.m[1][0] = float(c01 * invDet);
	r.m[1][1] = float((double(m[0][0]) * m[2][2] - double(m[0][2]) * m[2][0]) * invDet);
	r.m[1][2] = float((double(m[0][2]) * m[1][0] - double(m[0][0]) * m[1][2]) * invDet);
	r.m[2][0] = float(c02 * invDet);
	r.m[2][1] = float((double(m[0][1]) * m[2][0] - double(m[0][0]) * m[2][1]) * invDet);
	r.m[2][2] = float((double(m[0][0]) * m[1][1] - double(m[0][1]) * m[1][0]) * invDet);
	return r;
}

const char* GamutName(GamutId id)
{
	static const char* const kNames[] = { "Rec.709 / sRGB", "Display P3 (D65)", "Rec.2020" };
	return kNames[int(id)];
}

const Chromaticities & GamutChromaticities(GamutId id) { return kGamuts[int(id)]; }

Mat3 RGBToXYZ(const Chromaticities& c)
{
	const Mat3 primaries = { { { c.rx / c.ry, c.gx / c.gy, c.bx / c.by },
	                           { 1.f, 1.f, 1.f },
	                           { (1.f - c.rx - c.ry) / c.ry, (1.f - c.gx - c.gy) / c.gy,
	                             (1.f - c.bx - c.by) / c.by } } };
	const Vec3 s = Transform(Inverse(primaries), WhiteXYZ(c));
	Mat3 r = primaries;
	for (auto& row : r.m)
	{
		row[0] *= s.x;
		row[1] *= s.y;
		row[2] *= s.z;
	}
	return r;
}

Mat3 ConversionMatrix(const Chromaticities& source, const Chromaticities& destination)
{
	Mat3 toXYZ = RGBToXYZ(source);
	if (!SameWhite(source, destination))
		toXYZ = Multiply(BradfordAdaptation(source, destination), toXYZ);
	return Multiply(Inverse(RGBToXYZ(destination)), toXYZ);
}

float LuminanceBT709(std::span<const float, 3> rgb)
{
	return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}

float LinearTosRGB(float linear)
{
	return linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.f / 2.4f) - 0.055f;
}

float sRGBToLinear(float encoded)
{
	return encoded <= 0.04045f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
}

float LinearToPQ(float normalized)
{
	constexpr float m1 = 2610.f / 16384.f;
	constexpr float m2 = 2523.f / 32.f;
	constexpr float c1 = 3424.f / 4096.f;
	constexpr float c2 = 2413.f / 128.f;
	constexpr float c3 = 2392.f / 128.f;
	const float y = std::pow(std::clamp(normalized, 0.f, 1.f), m1);
	return std::pow((c1 + c2 * y) / (1.f + c3 * y), m2);
}

float PQToLinear(float encoded)
{
	constexpr float m1 = 2610.f / 16384.f;
	constexpr float m2 = 2523.f / 32.f;
	constexpr float c1 = 3424.f / 4096.f;
	constexpr float c2 = 2413.f / 128.f;
	constexpr float c3 = 2392.f / 128.f;
	const float e = std::pow(std::clamp(encoded, 0.f, 1.f), 1.f / m2);
	return std::pow(std::max(e - c1, 0.f) / (c2 - c3 * e), 1.f / m1);
}
