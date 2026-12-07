#include "UI/Theme.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <Windows.h>

#include <imgui.h>

#include "Color/ColorSpace.h"

std::optional<Theme> ParseTheme(std::string_view name)
{
	if (name == "auto")
		return Theme::Auto;
	if (name == "light")
		return Theme::Light;
	if (name == "dark")
		return Theme::Dark;
	return std::nullopt;
}

ResolvedTheme ResolvedTheme::FromSystem(Theme theme)
{
	const Theme resolved = ResolveTheme(theme);
	return { resolved, UsesAccentColors(resolved) ? SystemAccentColor() : std::nullopt };
}

ResolvedTheme::ResolvedTheme(Theme theme, const std::optional<std::array<float, 3> >& accent)
	: m_Theme(ResolveTheme(theme))
	  , m_AccentColor(UsesAccentColors(m_Theme) ? accent : std::nullopt)
{
	const std::array<float, 4> baseColor = BackgroundColor(m_Theme);
	m_SceneBackground = m_AccentColor.has_value() ? TintBackground(baseColor, m_AccentColor.value(), BackgroundTint(m_Theme)) : baseColor;
}

Theme ResolvedTheme::GetTheme() const
{
	return m_Theme;
}

WindowTheme ResolvedTheme::GetWindowTheme() const
{
	switch (m_Theme)
	{
	case Theme::Auto:
		assert(false && "theme must be resolved");
		break;
	case Theme::Light:
		return WindowTheme::Light;
	case Theme::Dark:
		return WindowTheme::Dark;
	}

	assert(false && "theme is not implemented");
	return WindowTheme::Dark;
}

const std::optional<std::array<float, 3> > & ResolvedTheme::GetAccentColor() const
{
	return m_AccentColor;
}

const std::array<float, 4> & ResolvedTheme::GetSceneBackground() const
{
	return m_SceneBackground;
}

void ResolvedTheme::ApplyStyleColors() const
{
	switch (m_Theme)
	{
	case Theme::Auto:
		assert(false && "theme must be resolved");
		break;
	case Theme::Light:
		ImGui::StyleColorsLight();
		break;
	case Theme::Dark:
		ImGui::StyleColorsDark();
		break;
	}

	ApplyAccentColor();
	TintUIBackgrounds();
}

WindowTheme ResolvedTheme::SystemWindowTheme()
{
	DWORD lightTheme = 1;
	DWORD size = sizeof(lightTheme);
	RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
				 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &lightTheme, &size);
	return lightTheme == 0 ? WindowTheme::Dark : WindowTheme::Light;
}

std::optional<std::array<float, 3> > ResolvedTheme::SystemAccentColor()
{
	// Undocumented but stable since Windows 10. The DWORD is 0xAABBGGRR.
	DWORD accent = 0;
	DWORD size = sizeof(accent);
	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", RRF_RT_REG_DWORD,
					 nullptr, &accent, &size) != ERROR_SUCCESS)
		return std::nullopt;
	return std::array<float, 3> {
		float(accent & 0xFF) / 255.f,
		float((accent >> 8) & 0xFF) / 255.f,
		float((accent >> 16) & 0xFF) / 255.f,
	};
}

Theme ResolvedTheme::ResolveTheme(Theme theme)
{
	if (theme != Theme::Auto)
		return theme;
	return SystemWindowTheme() == WindowTheme::Dark ? Theme::Dark : Theme::Light;
}

bool ResolvedTheme::UsesAccentColors(Theme theme)
{
	switch (theme)
	{
	case Theme::Auto:
		assert(false && "theme must be resolved");
		break;
	case Theme::Light:
	case Theme::Dark:
		return true;
	}

	return false;
}

std::array<float, 4> ResolvedTheme::BackgroundColor(Theme theme)
{
	switch (theme)
	{
	case Theme::Auto:
		assert(false && "theme must be resolved");
		break;
	case Theme::Light:
		return { 0.888f, 0.880f, 0.839f, 1.f };  // A warm off-white, sRGB (242, 241, 236).
	case Theme::Dark:
		return { 0.018f, 0.018f, 0.018f, 1.f };  // A neutral dark gray, sRGB (36, 36, 36).
	}

	assert(false && "theme is not implemented");
	return { 0.f, 0.f, 0.f, 1.f };
}

float ResolvedTheme::BackgroundTint(Theme theme)
{
	switch (theme)
	{
	case Theme::Auto:
		assert(false && "theme must be resolved");
		break;
	case Theme::Light:
		return 0.06f;
	case Theme::Dark:
		return 0.2f;
	}

	assert(false && "theme is not implemented");
	return 0.f;
}

float ResolvedTheme::UIBackgroundTint(Theme theme)
{
	// Slightly subtler than the viewport tint.
	return 0.9f * BackgroundTint(theme);
}

std::array<float, 4> ResolvedTheme::TintBackground(const std::array<float, 4>& color, const std::array<float, 3>& accent, float tintStrength)
{
	float accentHue = 0.f;
	float accentSaturation = 0.f;
	float accentValue = 0.f;
	ImGui::ColorConvertRGBtoHSV(accent[0], accent[1], accent[2], accentHue, accentSaturation, accentValue);

	float hue = 0.f;
	float saturation = 0.f;
	float value = 0.f;

	ImGui::ColorConvertRGBtoHSV(LinearTosRGB(color[0]), LinearTosRGB(color[1]), LinearTosRGB(color[2]), hue, saturation, value);
	std::array<float, 3> tinted { };
	ImGui::ColorConvertHSVtoRGB(accentHue, tintStrength * accentSaturation, value, tinted[0], tinted[1], tinted[2]);
	return { sRGBToLinear(tinted[0]), sRGBToLinear(tinted[1]), sRGBToLinear(tinted[2]), 1.f };
}

void ResolvedTheme::ApplyAccentColor() const
{
	if (!m_AccentColor.has_value())
		return;
	// Colors less saturated than this count as grays and keep their color.
	constexpr float kGraySaturation = 0.3f;

	float accentHue = 0.f;
	float accentSaturation = 0.f;
	float accentValue = 0.f;
	ImGui::ColorConvertRGBtoHSV(m_AccentColor.value()[0], m_AccentColor.value()[1], m_AccentColor.value()[2], accentHue, accentSaturation, accentValue);

	ImGuiStyle& style = ImGui::GetStyle();
	// Using checkmark as a reference point here, since it seems to be the most reliable to follow the accent in most themes.
	// Could also be changed to something else if we find something more fitting in the future. Although themes with drastically different / very intentional colors should probably be excluded
	// from accent color application in `UsesAccentColors`.
	const ImVec4 reference = style.Colors[ImGuiCol_CheckMark];
	float referenceHue = 0.f;
	float referenceSaturation = 0.f;
	float referenceValue = 0.f;
	ImGui::ColorConvertRGBtoHSV(reference.x, reference.y, reference.z, referenceHue, referenceSaturation,
								referenceValue);
	if (referenceSaturation < kGraySaturation)
		return;

	const float hueShift = accentHue - referenceHue;
	const float saturationScale = accentSaturation / referenceSaturation;
	const float valueScale = accentValue / referenceValue;
	for (ImVec4& color : style.Colors)
	{
		float hue = 0.f;
		float saturation = 0.f;
		float value = 0.f;
		ImGui::ColorConvertRGBtoHSV(color.x, color.y, color.z, hue, saturation, value);
		if (saturation < kGraySaturation)
			continue;
		hue += hueShift;
		hue -= std::floor(hue);
		saturation = std::min(1.f, saturation * saturationScale);
		value = std::min(1.f, value * valueScale);
		ImGui::ColorConvertHSVtoRGB(hue, saturation, value, color.x, color.y, color.z);
	}
}

std::array<float, 4> ResolvedTheme::TintUIBackground(const std::array<float, 4>& color) const
{
	if (!m_AccentColor.has_value())
		return color;
	float accentHue = 0.f;
	float accentSaturation = 0.f;
	float accentValue = 0.f;
	ImGui::ColorConvertRGBtoHSV(m_AccentColor.value()[0], m_AccentColor.value()[1], m_AccentColor.value()[2], accentHue, accentSaturation, accentValue);
	const float saturation = UIBackgroundTint(m_Theme) * accentSaturation;

	float hue = 0.f;
	float currentSaturation = 0.f;
	float value = 0.f;
	ImGui::ColorConvertRGBtoHSV(color[0], color[1], color[2], hue, currentSaturation, value);
	// Colors that are already more colorful than the tint keep their color.
	if (currentSaturation > saturation)
		return color;
	std::array<float, 4> tinted { 0.f, 0.f, 0.f, color[3] };
	ImGui::ColorConvertHSVtoRGB(accentHue, saturation, value, tinted[0], tinted[1], tinted[2]);
	return tinted;
}

void ResolvedTheme::TintUIBackgrounds() const
{
	constexpr std::array kBackgrounds {
		ImGuiCol_WindowBg,
		ImGuiCol_ChildBg,
		ImGuiCol_PopupBg,
		ImGuiCol_MenuBarBg,
		ImGuiCol_TitleBg,
		ImGuiCol_TitleBgActive,
		ImGuiCol_TitleBgCollapsed,
		ImGuiCol_ScrollbarBg,
	};

	ImGuiStyle& style = ImGui::GetStyle();
	for (const ImGuiCol index : kBackgrounds)
	{
		ImVec4& color = style.Colors[index];
		const std::array<float, 4> tinted = TintUIBackground({ color.x, color.y, color.z, color.w });
		color = ImVec4(tinted[0], tinted[1], tinted[2], tinted[3]);
	}
}
