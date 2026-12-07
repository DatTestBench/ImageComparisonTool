#include "UI/Widgets.h"

#include <algorithm>
#include <cmath>
#include <ranges>

const std::array<ImU32, kImageCount>& ImageColors(WindowTheme theme)
{
	// The light colors trade some contrast for saturation, and keep at least 3.5:1 against the light window background.
	static constexpr std::array kDark = { IM_COL32(255, 170, 60, 255), IM_COL32(90, 190, 255, 255) };
	static constexpr std::array kLight = { IM_COL32(206, 92, 0, 255), IM_COL32(0, 108, 232, 255) };
	return theme == WindowTheme::Dark ? kDark : kLight;
}

const std::array<ImU32, 3>& ChannelColors(WindowTheme theme)
{
	static constexpr std::array kDark = { IM_COL32(255, 80, 80, 255), IM_COL32(80, 230, 80, 255),
	                                                IM_COL32(100, 140, 255, 255) };
	static constexpr std::array kLight = { IM_COL32(224, 24, 24, 255), IM_COL32(0, 146, 0, 255),
	                                                 IM_COL32(36, 80, 255, 255) };
	return theme == WindowTheme::Dark ? kDark : kLight;
}

ImU32 MutedColor(ImU32 color)
{
	const ImVec4 base = ImGui::ColorConvertU32ToFloat4(color);
	const ImVec4 disabled = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
	constexpr float grayOutPercentage = 0.67f;
	return ImGui::GetColorU32(ImVec4(std::lerp(base.x, disabled.x, grayOutPercentage), std::lerp(base.y, disabled.y, grayOutPercentage),
	                                 std::lerp(base.z, disabled.z, grayOutPercentage), base.w));
}

ImVec4 ReadableColor(const ImVec4& color)
{
	// Luma of the encoded values, which is close enough to judge contrast against the window background.
	const auto luma = [](const ImVec4& c)
	{
		return 0.299f * c.x + 0.587f * c.y + 0.114f * c.z;
	};
	if (luma(ImGui::GetStyleColorVec4(ImGuiCol_WindowBg)) < 0.5f)
		return color;
	constexpr float maxLuma = 0.45f;
	const float scale = std::min(maxLuma / std::max(luma(color), 1e-4f), 1.f);
	return ImVec4(color.x * scale, color.y * scale, color.z * scale, color.w);
}

ImU32 ReadableColor(ImU32 color)
{
	return ImGui::GetColorU32(ReadableColor(ImGui::ColorConvertU32ToFloat4(color)));
}

void TextRGB(const char* label, std::span<const float, 3> rgb, const char* format, const std::array<ImU32, 3>& colors)
{
	ImGui::TextUnformatted(label);
	for (const int channel : std::views::iota(0, 3))
	{
		ImGui::SameLine(0.f, 0.f);
		ImGui::PushStyleColor(ImGuiCol_Text, colors[channel]);
		ImGui::Text(format, rgb[channel]);
		ImGui::PopStyleColor();
	}
}

void ResetOnRightClick(float& value, float defaultValue)
{
	if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
		value = defaultValue;
}

void SliderResetAndLabel(const char* label, float& value, float defaultValue)
{
	ResetOnRightClick(value, defaultValue); // Reset when hovering the slider just before this
	ImGui::SameLine(0.f, ImGui::GetStyle().ItemInnerSpacing.x);
	ImGui::BeginDisabled(value == defaultValue);
	if (ImGui::SmallButton("R"))
		value = defaultValue;
	ImGui::SetItemTooltip("Reset to default (%g)", defaultValue);
	ImGui::EndDisabled();
	ImGui::SameLine(0.f, ImGui::GetStyle().ItemInnerSpacing.x);
	ImGui::TextUnformatted(label);
	ResetOnRightClick(value, defaultValue); // Reset when hovering the label
}

void SliderWithReset(const char* label, float& value, float defaultValue, float minValue, float maxValue,
                     const char* format, ImGuiSliderFlags flags)
{
	ImGui::PushID(label);
	ImGui::SliderFloat("##slider", &value, minValue, maxValue, format, flags);
	SliderResetAndLabel(label, value, defaultValue);
	ImGui::PopID();
}
