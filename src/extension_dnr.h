#pragma once

#include <cstddef>
#include <string>
#include <vector>

struct ExtensionShortcut {
    unsigned int keyval = 0;
    unsigned int modifiers = 0;
    bool valid = false;
};

// Translates a Chrome declarativeNetRequest urlFilter pattern into a WebKit
// content blocker url-filter regular expression.
std::string dnr_url_filter_to_webkit_regex(const std::string &url_filter);

// Translates a Chrome declarativeNetRequest JSON rule array into a WebKit
// content blocker JSON rule array sorted by ascending priority (with allow
// rules ordered after equal-priority rules so ignore-previous-rules overrides).
std::string dnr_rules_to_webkit_json(const std::string &rules_json, size_t *translated_count = nullptr,
                                     std::string *error = nullptr);

// Merges multiple Chrome declarativeNetRequest JSON rule arrays and translates
// them into a single priority-sorted WebKit content blocker JSON rule array.
std::string dnr_merge_and_translate(const std::vector<std::string> &rulesets_json,
                                    size_t *translated_count = nullptr, std::string *error = nullptr);

// Parses a Chrome extension command shortcut string (e.g. "Ctrl+Shift+Y",
// "Alt+Shift+P", "Command+Shift+K", "MacCtrl+M") into GDK-compatible keyval
// and modifier mask values without requiring GTK.
ExtensionShortcut parse_extension_shortcut(const std::string &shortcut);
