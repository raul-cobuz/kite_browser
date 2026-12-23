#pragma once

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <string>
#include <utility>
#include <vector>

struct SitePermissionEntry {
    std::string type;
    std::string origin;
    bool allow = false;
    bool session_only = false;
};

struct SiteDataEntry {
    std::string host;
    std::vector<std::string> origins;
    int cookie_count = 0;
    bool has_webkit_cookies = false;
    guint64 cookie_bytes = 0;
    guint64 storage_bytes = 0;
    std::vector<std::string> data_types;
    std::vector<SitePermissionEntry> permissions;
    std::vector<std::pair<std::string, double>> zoom_entries;
    bool adblock_disabled = false;
    bool dark_mode_disabled = false;
    bool http_allowed = false;
    bool js_disabled = false;
    bool images_disabled = false;
    bool keep_on_exit = false;
};

enum class SiteClearRange {
    Hour,
    Day,
    Week,
    Month,
    All,
};

struct SiteClearOptions {
    bool cookies = false;
    bool storage = false;
    bool permissions = false;
    bool zoom = false;
    bool content_exceptions = false;
    SiteClearRange range = SiteClearRange::All;
    std::string host;
};

struct SiteClearResult {
    bool ok = true;
    std::string error;
    std::string summary;
    size_t categories_cleared = 0;
};

// Applies cookie and tracking-protection policies to a WebKit context.
void privacy_apply_context(WebKitWebContext *context);

// Clears cookies, caches and site storage at shutdown when enabled in settings.
void privacy_clear_on_exit();

// Returns the toolbar privacy button; creates the popover on first call.
GtkWidget *create_privacy_button();
void update_privacy_button(WebKitWebView *web_view);

void apply_site_content(WebKitWebView *view, const char *uri);

// Enumerates per-host cookies, storage, permissions, zoom levels, and content exceptions.
std::vector<SiteDataEntry> site_data_collect();

// Clears selected site data categories globally or for a single host/origin.
SiteClearResult site_data_clear(const SiteClearOptions &options);

// Parses a time-range string ("hour", "day", "week", "month", "all").
SiteClearRange site_clear_range_from_string(const std::string &value);
