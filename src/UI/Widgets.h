#pragma once

#include <array>
#include <span>

#include <imgui.h>

#include "UI/Theme.h"

// The images being compared: A and B.
constexpr int kImageCount = 2;

// Colors for anything that refers to image A or B, with different sets for the light and dark themes.
const std::array<ImU32, kImageCount>& ImageColors(WindowTheme theme);

// Colors for everything that need to display R G B channels. For now we just have different sets for light / dark themes.
const std::array<ImU32, 3>& ChannelColors(WindowTheme theme);

// A grayed-out version of a color, for hidden or inactive entries.
ImU32 MutedColor(ImU32 color);

// Make a color more readable for a given theme type. Should only be used for one-off hardcoded colors, everything else should be handled by the themes.
ImU32 ReadableColor(ImU32 color);
ImVec4 ReadableColor(const ImVec4& color);

// A label followed by three values, each in its channel's color. format applies to one value.
void TextRGB(const char* label, std::span<const float, 3> rgb, const char* format, const std::array<ImU32, 3>& colors);

void ResetOnRightClick(float& value, float defaultValue);

// Call right after a slider drawn with a hidden label. The label goes after the button, so the button stays next to
// the slider and the sliders stay aligned.
void SliderResetAndLabel(const char* label, float& value, float defaultValue);

void SliderWithReset(const char* label, float& value, float defaultValue, float minValue, float maxValue,
                     const char* format, ImGuiSliderFlags flags = ImGuiSliderFlags_None);
