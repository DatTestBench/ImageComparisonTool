// Draws one image into the scene target, which holds linear Rec.709 in scRGB units: 1.0 = 80 nits.
// Must match ViewConstants in src/App.cpp.

Texture2D<float4> SourceImage : register(t0);
SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

cbuffer ViewConstants : register(b0)
{
	row_major float3x4 toBT709;  // The image's primaries to Rec.709, applied after decoding.
	float2 viewPan;              // Window pixel of the image's top-left corner.
	float2 viewImageSize;        // Image size on screen, in window pixels.
	int isHDR;                   // 1: linear, 1.0 = 80 nits. 0: SDR encoded values, decoded here.
	int sdrDecoding;             // 0 = sRGB, 1 = gamma 2.2, 2 = gamma 2.4, 3 = linear.
	float sdrWhite;              // Paper white, in scRGB units. SDR 1.0 decodes to it.
	int usePointSampling;
	int tonemap;                 // Compress highlights above peak into peak.
	float peak;                  // Display peak in scRGB units.
	float sourceMax;             // The image's brightest maxRGB in BT.2020, in scRGB units.
	int highlightOverPeak;       // Paint pixels whose maxRGB ends above peak red.
};

static const float3x3 BT709_TO_BT2020 = float3x3(
	0.6274040f, 0.3292820f, 0.0433136f,
	0.0690970f, 0.9195400f, 0.0113612f,
	0.0163916f, 0.0880132f, 0.8955950f);

float3 sRGBToLinear(float3 x)
{
	return x <= 0.04045f ? x / 12.92f : pow((abs(x) + 0.055f) / 1.055f, 2.4f);
}

float3 Decode(float3 encoded)
{
	if (sdrDecoding == 0)
		return sRGBToLinear(encoded);
	if (sdrDecoding == 1)
		return pow(abs(encoded), 2.2f);
	if (sdrDecoding == 2)
		return pow(abs(encoded), 2.4f);
	return encoded;
}

// Normalized PQ, where 1.0 = 10000 nits. In scRGB units, 10000 nits is 125.
float LinearToPQ(float scRGB)
{
	const float m1 = 2610.f / 16384.f;
	const float m2 = 2523.f / 32.f;
	const float c1 = 3424.f / 4096.f;
	const float c2 = 2413.f / 128.f;
	const float c3 = 2392.f / 128.f;
	float y = pow(saturate(scRGB / 125.f), m1);
	return pow((c1 + c2 * y) / (1.f + c3 * y), m2);
}

float PQToLinear(float encoded)
{
	const float m1 = 2610.f / 16384.f;
	const float m2 = 2523.f / 32.f;
	const float c1 = 3424.f / 4096.f;
	const float c2 = 2413.f / 128.f;
	const float c3 = 2392.f / 128.f;
	float e = pow(saturate(encoded), 1.f / m2);
	return pow(max(e - c1, 0.f) / (c2 - c3 * e), 1.f / m1) * 125.f;
}

// The BT.2390 EETF: a Hermite spline in PQ that rolls levels between a knee and sourceMax off into [knee, peak].
// Levels below the knee are unchanged.
float RollOff(float level)
{
	float sourcePQ = LinearToPQ(sourceMax);
	float e1 = LinearToPQ(level) / sourcePQ;
	float maxLevel = LinearToPQ(peak) / sourcePQ;
	float knee = max(1.5f * maxLevel - 0.5f, 0.f);
	if (e1 < knee)
		return level;
	float t = (min(e1, 1.f) - knee) / (1.f - knee);
	float t2 = t * t;
	float t3 = t2 * t;
	float e2 = (2.f * t3 - 3.f * t2 + 1.f) * knee + (t3 - 2.f * t2 + t) * (1.f - knee) + (-2.f * t3 + 3.f * t2) * maxLevel;
	return PQToLinear(e2 * sourcePQ);
}

float4 main(float4 position : SV_Position) : SV_Target0
{
	float2 uv = (position.xy - viewPan) / viewImageSize;
	// Outside the image, the scene target keeps its clear color, which follows the UI theme.
	if (any(uv < 0.f) || any(uv >= 1.f))
		discard;

	float3 source = usePointSampling != 0
		? SourceImage.SampleLevel(PointClamp, uv, 0.f).rgb
		: SourceImage.SampleLevel(LinearClamp, uv, 0.f).rgb;
	float3 color = isHDR != 0 ? source : Decode(source) * sdrWhite;
	color = mul((float3x3)toBT709, color);

	// The display's channels each top out at peak, so maxRGB in its BT.2020 container is what clips.
	float3 bt2020 = mul(BT709_TO_BT2020, color);
	float level = max(max(bt2020.r, bt2020.g), bt2020.b);
	if (tonemap != 0 && sourceMax > peak && level > 0.f)
	{
		float toned = RollOff(level);
		color *= toned / level;
		level = toned;
	}
	// A small margin keeps values that sit exactly at peak, like SDR white at a peak equal to paper white, unmarked.
	if (highlightOverPeak != 0 && level > peak * 1.001f)
		return float4(sdrWhite, 0.f, 0.f, 1.f);
	return float4(color, 1.f);
}
