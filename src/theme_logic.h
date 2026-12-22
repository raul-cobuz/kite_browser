#pragma once

#include <string>
#include <vector>

struct ThemeAccentPreset {
    const char *id;
    const char *label;
    const char *light_accent;
    const char *light_strong;
    const char *light_soft;
    const char *light_glow;
    const char *dark_accent;
    const char *dark_strong;
    const char *dark_soft;
    const char *dark_glow;
};

constexpr const char *KITE_DEFAULT_ACCENT = "blue";
constexpr const char *KITE_DEFAULT_THEME_MODE = "light";
constexpr const char *KITE_DEFAULT_UI_DENSITY = "comfortable";

const std::vector<ThemeAccentPreset> &theme_accent_presets();
const char *theme_normalize_accent(const char *accent);
ThemeAccentPreset theme_accent_preset(const std::string &accent);

// Normalizes theme mode to "light", "dark", or "system".
const char *theme_normalize_mode(const char *mode);

// Normalizes UI density to "comfortable" or "compact".
const char *theme_normalize_density(const char *density);

// Generates a GTK3 CSS override layer for the active accent color and UI density.
std::string theme_build_gtk_css(const std::string &accent, const std::string &density);

// Generates a <style> CSS variable override block for kite:// internal pages.
std::string theme_build_page_css(const std::string &accent);
