#include "theme_logic.h"

#include <cstdio>
#include <string>

static int failures = 0;

static void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

static void expect_str(const std::string &actual, const std::string &expected, const char *label) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n", label, expected.c_str(), actual.c_str());
        failures++;
    }
}

int main() {
    check(theme_accent_presets().size() >= 6, "at least 6 accent presets exist");
    expect_str(theme_normalize_accent(nullptr), "blue", "null accent defaults to blue");
    expect_str(theme_normalize_accent("neon-pink"), "blue", "unknown accent falls back to blue");
    expect_str(theme_normalize_accent("VIOLET"), "violet", "accent normalized case-insensitively");
    expect_str(theme_normalize_accent("emerald"), "emerald", "emerald accent recognized");
    expect_str(theme_normalize_accent("rose"), "rose", "rose accent recognized");
    expect_str(theme_normalize_accent("amber"), "amber", "amber accent recognized");
    expect_str(theme_normalize_accent("slate"), "slate", "slate accent recognized");

    expect_str(theme_normalize_mode(nullptr), "light", "null theme mode defaults to light");
    expect_str(theme_normalize_mode("DARK"), "dark", "dark mode normalized");
    expect_str(theme_normalize_mode("System"), "system", "system mode normalized");
    expect_str(theme_normalize_mode("weird"), "light", "unknown mode falls back to light");

    expect_str(theme_normalize_density(nullptr), "comfortable", "null density defaults to comfortable");
    expect_str(theme_normalize_density("COMPACT"), "compact", "compact density normalized");
    expect_str(theme_normalize_density("giant"), "comfortable", "unknown density defaults to comfortable");

    ThemeAccentPreset violet = theme_accent_preset("violet");
    std::string gtk_css = theme_build_gtk_css("violet", "compact");
    check(gtk_css.find(violet.light_accent) != std::string::npos, "GTK CSS includes light accent color");
    check(gtk_css.find(violet.dark_accent) != std::string::npos, "GTK CSS includes dark accent color");
    check(gtk_css.find("vertical-tabs") != std::string::npos, "GTK CSS styles vertical tabs");
    check(gtk_css.find("padding: 4px 8px") != std::string::npos, "compact density tightens toolbar padding");

    std::string comfortable_css = theme_build_gtk_css("emerald", "comfortable");
    check(comfortable_css.find("padding: 4px 8px") == std::string::npos, "comfortable density omits compact override");

    std::string page_css = theme_build_page_css("rose");
    ThemeAccentPreset rose = theme_accent_preset("rose");
    check(page_css.find(rose.light_accent) != std::string::npos, "page CSS includes light accent");
    check(page_css.find(rose.dark_accent) != std::string::npos, "page CSS includes dark accent");

    if (failures) {
        std::fprintf(stderr, "%d theme logic test(s) failed\n", failures);
        return 1;
    }
    return 0;
}
