#pragma once

#include <span>

// Gamut definitions and conversion matrices. Everything here is plain math so it can be unit tested.

struct Vec3
{
	float x, y, z;

	constexpr float& operator[](int i)
	{
		return i == 0 ? x : i == 1 ? y : z;
	}

	constexpr float operator[](int i) const
	{
		return i == 0 ? x : i == 1 ? y : z;
	}
};

struct Mat3
{
	float m[3][3];
};

// a times the column vector v.
inline Vec3 Transform(const Mat3& a, Vec3 v)
{
	return { .x = a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z,
	         .y = a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z,
	         .z = a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z };
}

Mat3 Multiply(const Mat3& a, const Mat3& b);
Mat3 Inverse(const Mat3& a);

struct Chromaticities
{
	float rx, ry, gx, gy, bx, by, wx, wy;
};

enum class GamutId { Rec709, P3D65, Rec2020, Count };

const char* GamutName(GamutId id);
const Chromaticities & GamutChromaticities(GamutId id);

Mat3 RGBToXYZ(const Chromaticities& c);

// RGB-to-RGB conversion with Bradford adaptation between the two white points.
Mat3 ConversionMatrix(const Chromaticities& source, const Chromaticities& destination);

// The luminance of a linear Rec.709 color, relative to its white.
float LuminanceBT709(std::span<const float, 3> rgb);

// The IEC 61966-2-1 sRGB piecewise transfer function, encoding and decoding. Neither clamps its input.
float LinearTosRGB(float linear);
float sRGBToLinear(float encoded);

// SMPTE ST 2084 inverse EOTF. normalized is linear light divided by 10000 nits and is clamped to [0, 1].
float LinearToPQ(float normalized);

// SMPTE ST 2084 EOTF. Returns linear light divided by 10000 nits. encoded is clamped to [0, 1].
float PQToLinear(float encoded);
