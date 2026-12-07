// Composites the scene and UI layers and encodes them for the swap chain. Must match PresentConstants in src/App.cpp.

Texture2D<float4> Scene : register(t0);  // Linear Rec.709, 1.0 = 80 nits.
Texture2D<float4> UI : register(t1);     // Premultiplied, sRGB encoded.

cbuffer PresentConstants : register(b0)
{
	int outputMode;        // 0 = SDR, 1 = scRGB, 2 = HDR10
	int sdrEncoding;       // SDR output. 0 = sRGB, 1 = gamma 2.2
	float paperWhiteNits;  // What SDR output shows as white.
	float uiNits;
};

static const float3x3 BT709_TO_BT2020 = float3x3(
	0.6274040f, 0.3292820f, 0.0433136f,
	0.0690970f, 0.9195400f, 0.0113612f,
	0.0163916f, 0.0880132f, 0.8955950f);

float3 sRGBToLinear(float3 x)
{
	return x <= 0.04045f ? x / 12.92f : pow((abs(x) + 0.055f) / 1.055f, 2.4f);
}

float3 LinearTosRGB(float3 x)
{
	return x <= 0.0031308f ? x * 12.92f : 1.055f * pow(abs(x), 1.f / 2.4f) - 0.055f;
}

float3 LinearToPQ(float3 normalized)
{
	const float m1 = 2610.f / 16384.f;
	const float m2 = 2523.f / 32.f;
	const float c1 = 3424.f / 4096.f;
	const float c2 = 2413.f / 128.f;
	const float c3 = 2392.f / 128.f;
	float3 y = pow(saturate(normalized), m1);
	return pow((c1 + c2 * y) / (1.f + c3 * y), m2);
}

float4 main(float4 position : SV_Position) : SV_Target0
{
	int3 pixel = int3(position.xy, 0);
	float3 scene = Scene.Load(pixel).rgb;
	float4 ui = UI.Load(pixel);
	float uiTransmit = 1.f - ui.a;

	if (outputMode == 0)
	{
		// SDR output: paper white is the display's white, and everything brighter clips.
		float3 clipped = saturate(scene * 80.f / paperWhiteNits);
		float3 encoded = sdrEncoding == 0 ? LinearTosRGB(clipped) : pow(clipped, 1.f / 2.2f);
		return float4(ui.rgb + encoded * uiTransmit, 1.f);
	}

	float3 uiStraight = ui.a > 0.f ? saturate(ui.rgb / ui.a) : 0.f.xxx;
	float3 uiLinearNits = sRGBToLinear(uiStraight) * ui.a * uiNits;

	if (outputMode == 1)
		return float4(scene * uiTransmit + uiLinearNits / 80.f, 1.f);

	float3 sceneNits = max(mul(BT709_TO_BT2020, scene), 0.f) * 80.f;
	float3 uiNits2020 = mul(BT709_TO_BT2020, uiLinearNits);
	return float4(LinearToPQ((sceneNits * uiTransmit + uiNits2020) / 10000.f), 1.f);
}
