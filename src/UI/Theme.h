#pragma once

#include <array>
#include <optional>
#include <string_view>

// Requested UI theme, Auto follows the Windows app theme (Settings > Personalization > Colors)
// Will be resolved later into the ResolvedTheme actually used internally.
enum class Theme
{
	Auto,
	Light,
	Dark,
};

// Whether a theme dresses the window as light or dark: the title bar, and the base that the rest of the UI styling
// builds on. Every theme is one or the other.
enum class WindowTheme
{
	Light,
	Dark,
};

// The command-line names: auto, light and dark.
std::optional<Theme> ParseTheme(std::string_view name);

// Finalized theme we use internally, with accent color, background color, and titlebar color resolved.
class ResolvedTheme
{
public:

	// Resolves Auto from the Windows app theme and reads the Windows accent color.
	static ResolvedTheme FromSystem(Theme theme);

	// Resolves Auto from the Windows app theme. accent is sRGB-encoded RGB in [0, 1], and is dropped when the theme
	// doesn't take accent colors.
	ResolvedTheme(Theme theme, const std::optional<std::array<float, 3> >& accent);

	// Never Auto.
	Theme GetTheme() const;
	WindowTheme GetWindowTheme() const;
	// Empty when the theme doesn't take accent colors or the setting couldn't be read.
	const std::optional<std::array<float, 3> > & GetAccentColor() const;
	// The scene background behind the image, tinted with the accent's hue when there is one. Linear Rec.709 RGBA.
	const std::array<float, 4> & GetSceneBackground() const;

	// Sets the ImGui style colors, recolored with the accent when there is one. Sizes are left alone, so they keep
	// their DPI scaling. Needs a current ImGui context.
	void ApplyStyleColors() const;
	// Gives a near-gray UI background the accent's hue at UIBackgroundTint times the accent's saturation, keeping its
	// value and alpha. For UI that has its own colors outside the ImGui style.
	// color is sRGB-encoded RGBA in [0, 1]. Comes back unchanged when there's no accent, or when color is already more
	// saturated than the tint.
	std::array<float, 4> TintUIBackground(const std::array<float, 4>& color) const;

private:

	// Light when the setting can't be read, as in Windows.
	static WindowTheme SystemWindowTheme();
	// The Windows accent color (Settings > Personalization > Colors) as sRGB-encoded RGB in [0, 1]. Empty when the
	// setting can't be read.
	static std::optional<std::array<float, 3> > SystemAccentColor();
	// Auto becomes the theme that matches the Windows app theme. Other themes come back unchanged.
	static Theme ResolveTheme(Theme theme);
	// Whether a theme takes the Windows accent color, in the UI's highlights and a slight tint of the scene background.
	// theme is resolved. Themes with deliberate colors of their own should return false.
	static bool UsesAccentColors(Theme theme);
	// The scene background before any accent tint, as linear Rec.709 RGBA. theme is resolved.
	static std::array<float, 4> BackgroundColor(Theme theme);
	// Control how strong the background tint should be. Generally dark themes should have a stronger tint than light
	// themes, to be equally visible.
	static float BackgroundTint(Theme theme);
	// How strong the tint of the UI's own backgrounds (windows, popups, title bars) is.
	static float UIBackgroundTint(Theme theme);
	// Gives a background color the accent's hue at a low saturation, tint times the accent's, keeping its value.
	// Expects and returns linear Rec.709.
	static std::array<float, 4> TintBackground(const std::array<float, 4>& color, const std::array<float, 3>& accent,
											   float tintStrength);

	// Recolors the current ImGui style with the Windows accent. The style's own accent (currently using checkmark as an arbitrary choice),
	// is the reference: every colored entry turns its hue by the same amount that takes the reference to the accent, so entries
	// keep their hue differences, and scales its saturation and value by the accent's relative to the reference. 
	// Alpha is kept and grays are left alone. Call it on a freshly applied stock style.
	void ApplyAccentColor() const;
	// Applies TintUIBackground to the style's backgrounds: windows, popups, menu and title bars, and scrollbar tracks.
	// Call it after ApplyAccentColor.
	void TintUIBackgrounds() const;

	Theme m_Theme;
	std::optional<std::array<float, 3> > m_AccentColor;
	std::array<float, 4> m_SceneBackground;
};
