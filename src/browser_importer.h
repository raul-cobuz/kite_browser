#pragma once

#include <cstddef>
#include <string>
#include <vector>

enum class ExternalBrowser {
    Firefox,
    Chrome,
    Chromium,
    Brave,
    Edge,
};

struct DetectedBrowserProfile {
    ExternalBrowser browser = ExternalBrowser::Firefox;
    std::string browser_name;
    std::string profile_name;
    std::string profile_dir;
    bool has_bookmarks = false;
    bool has_history = false;
};

struct BrowserImportReport {
    size_t bookmarks_imported = 0;
    size_t bookmarks_skipped = 0;
    size_t history_imported = 0;
    size_t history_skipped = 0;
    size_t folders_created = 0;
    std::vector<std::string> errors;
};

// Scans standard Linux profile locations for Firefox, Chrome, Chromium, Brave, and Edge.
// Pass home_override in tests to scan a synthetic home directory.
std::vector<DetectedBrowserProfile> detect_installed_browser_profiles(const char *home_override = nullptr);

// Imports bookmarks and/or history from a detected external browser profile into Kite's
// currently active SQLite database (history_init must be active).
bool import_from_browser_profile(const DetectedBrowserProfile &profile,
                                 bool import_bookmarks,
                                 bool import_history,
                                 BrowserImportReport &report);
