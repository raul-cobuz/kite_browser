#include "theme_logic.h"

#include <glib.h>

const std::vector<ThemeAccentPreset> &theme_accent_presets() {
    static const std::vector<ThemeAccentPreset> presets = {
        {
            "blue",
            "Kite Blue",
            "#295ed8",
            "#1557b0",
            "rgba(41, 94, 216, 0.12)",
            "rgba(41, 94, 216, 0.18)",
            "#8bbaff",
            "#a8ccff",
            "rgba(139, 186, 255, 0.18)",
            "rgba(139, 186, 255, 0.22)",
        },
        {
            "violet",
            "Violet",
            "#7c3aed",
            "#6d28d9",
            "rgba(124, 58, 237, 0.12)",
            "rgba(124, 58, 237, 0.18)",
            "#c4b5fd",
            "#ddd6fe",
            "rgba(196, 181, 253, 0.18)",
            "rgba(196, 181, 253, 0.22)",
        },
        {
            "emerald",
            "Emerald",
            "#059669",
            "#047857",
            "rgba(5, 150, 105, 0.12)",
            "rgba(5, 150, 105, 0.18)",
            "#6ee7b7",
            "#a7f3d0",
            "rgba(110, 231, 183, 0.18)",
            "rgba(110, 231, 183, 0.22)",
        },
        {
            "rose",
            "Rose",
            "#e11d48",
            "#be123c",
            "rgba(225, 29, 72, 0.12)",
            "rgba(225, 29, 72, 0.18)",
            "#fda4af",
            "#fecdd3",
            "rgba(253, 164, 175, 0.18)",
            "rgba(253, 164, 175, 0.22)",
        },
        {
            "amber",
            "Amber",
            "#d97706",
            "#b45309",
            "rgba(217, 119, 6, 0.12)",
            "rgba(217, 119, 6, 0.18)",
            "#fcd34d",
            "#fde68a",
            "rgba(252, 211, 77, 0.18)",
            "rgba(252, 211, 77, 0.22)",
        },
        {
            "slate",
            "Slate",
            "#475569",
            "#334155",
            "rgba(71, 85, 105, 0.12)",
            "rgba(71, 85, 105, 0.18)",
            "#cbd5e1",
            "#e2e8f0",
            "rgba(203, 213, 225, 0.18)",
            "rgba(203, 213, 225, 0.22)",
        },
    };
    return presets;
}

const char *theme_normalize_accent(const char *accent) {
    if (accent) {
        for (const auto &preset : theme_accent_presets()) {
            if (g_ascii_strcasecmp(accent, preset.id) == 0)
                return preset.id;
        }
    }
    return KITE_DEFAULT_ACCENT;
}

ThemeAccentPreset theme_accent_preset(const std::string &accent) {
    const char *id = theme_normalize_accent(accent.c_str());
    for (const auto &preset : theme_accent_presets()) {
        if (g_strcmp0(preset.id, id) == 0)
            return preset;
    }
    return theme_accent_presets().front();
}

const char *theme_normalize_mode(const char *mode) {
    if (mode) {
        if (g_ascii_strcasecmp(mode, "dark") == 0)
            return "dark";
        if (g_ascii_strcasecmp(mode, "system") == 0)
            return "system";
        if (g_ascii_strcasecmp(mode, "light") == 0)
            return "light";
    }
    return KITE_DEFAULT_THEME_MODE;
}

const char *theme_normalize_density(const char *density) {
    if (density && g_ascii_strcasecmp(density, "compact") == 0)
        return "compact";
    return KITE_DEFAULT_UI_DENSITY;
}

std::string theme_build_gtk_css(const std::string &accent, const std::string &density) {
    ThemeAccentPreset p = theme_accent_preset(accent);
    bool compact = g_strcmp0(theme_normalize_density(density.c_str()), "compact") == 0;

    std::string css;
    css += ".kite-toolbar button:active, .kite-toolbar button:checked { background-color: ";
    css += p.light_soft;
    css += "; color: ";
    css += p.light_accent;
    css += "; }\n";
    css += ".kite-toolbar entry.kite-omnibox:focus, .kite-command-window .kite-command-entry:focus { border-color: ";
    css += p.light_accent;
    css += "; box-shadow: 0 0 0 2px ";
    css += p.light_glow;
    css += "; }\n";
    css += "notebook.kite-notebook > header > tabs > tab:checked { box-shadow: inset 0 -2px ";
    css += p.light_accent;
    css += ", 0 1px 3px rgba(25, 50, 90, 0.13); }\n";
    css += "notebook.kite-notebook.vertical-tabs > header > tabs > tab:checked { box-shadow: inset 3px 0 ";
    css += p.light_accent;
    css += ", 0 1px 3px rgba(25, 50, 90, 0.12); }\n";
    css += "progressbar.kite-progress progress { background-color: ";
    css += p.light_accent;
    css += "; }\n";
    css += ".kite-command-window .command-list row:selected { background-color: ";
    css += p.light_soft;
    css += "; }\n";
    css += ".kite-toolbar button:focus, .tab-actions button:focus { outline-color: ";
    css += p.light_accent;
    css += "; }\n";
    css += "paned.kite-split-pane > separator:hover, window.kite-dark paned.kite-split-pane > separator:hover { background-color: ";
    css += p.light_accent;
    css += "; }\n";

    css += "window.kite-dark .kite-toolbar button:active, window.kite-dark .kite-toolbar button:checked { background-color: ";
    css += p.dark_soft;
    css += "; color: ";
    css += p.dark_accent;
    css += "; }\n";
    css += "window.kite-dark .kite-toolbar entry.kite-omnibox:focus, window.kite-command-window.kite-dark .kite-command-entry:focus { border-color: ";
    css += p.dark_accent;
    css += "; box-shadow: 0 0 0 2px ";
    css += p.dark_glow;
    css += "; }\n";
    css += "window.kite-dark notebook.kite-notebook > header > tabs > tab:checked { box-shadow: inset 0 -2px ";
    css += p.dark_accent;
    css += "; }\n";
    css += "window.kite-dark notebook.kite-notebook.vertical-tabs > header > tabs > tab:checked { box-shadow: inset 3px 0 ";
    css += p.dark_accent;
    css += "; }\n";
    css += "window.kite-dark progressbar.kite-progress progress { background-color: ";
    css += p.dark_accent;
    css += "; }\n";
    css += "window.kite-command-window.kite-dark .command-list row:selected { background-color: ";
    css += p.dark_soft;
    css += "; }\n";

    if (compact) {
        css += ".kite-toolbar { padding: 4px 8px; }\n";
        css += ".kite-toolbar button { padding: 4px; border-radius: 7px; }\n";
        css += ".kite-toolbar entry.kite-omnibox { min-height: 22px; padding: 3px 10px; border-radius: 8px; }\n";
        css += "notebook.kite-notebook > header > tabs > tab { min-height: 22px; padding: 1px 8px; margin: 2px 1px; border-radius: 7px; }\n";
        css += ".tab-actions { margin: 2px 6px; }\n";
    }

    return css;
}

std::string theme_build_page_css(const std::string &accent) {
    ThemeAccentPreset p = theme_accent_preset(accent);
    std::string css = ":root{--accent:";
    css += p.light_accent;
    css += ";--accent-strong:";
    css += p.light_strong;
    css += ";--accent-soft:";
    css += p.light_soft;
    css += ";--glow:";
    css += p.light_glow;
    css += ";}html[data-theme=\"dark\"]{--accent:";
    css += p.dark_accent;
    css += ";--accent-strong:";
    css += p.dark_strong;
    css += ";--accent-soft:";
    css += p.dark_soft;
    css += ";--glow:";
    css += p.dark_glow;
    css += ";}";
    return css;
}
