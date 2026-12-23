#pragma once

#include <glib.h>

#include <map>
#include <string>
#include <vector>

struct NewTabLink {
    std::string title;
    std::string url;
};

constexpr int KITE_MAX_NEWTAB_LINKS = 12;

using SettingsMigrationFn = bool (*)(GKeyFile *key_file, std::string &error);
void settings_register_migration(int target_version, const char *name, SettingsMigrationFn fn);
int settings_schema_version();
void settings_reset_migrations_for_test();

void load_settings();
void save_settings();
// Modification time of settings.ini, used to reject stale synced settings.
gint64 settings_saved_at();

gchar *permission_key(const gchar *type, const gchar *origin);
gint get_permission_decision(const gchar *type, const gchar *origin);
void remember_permission_decision(const gchar *type, const gchar *origin, gboolean allow);

bool settings_dark_mode();
void settings_set_dark_mode(bool enabled);
const gchar *settings_theme_mode();
void settings_set_theme_mode(const gchar *mode);
const gchar *settings_accent_color();
void settings_set_accent_color(const gchar *accent);
const gchar *settings_ui_density();
void settings_set_ui_density(const gchar *density);
bool settings_vertical_tabs();
void settings_set_vertical_tabs(bool enabled);
bool settings_site_dark_mode_enabled(const gchar *host);
void settings_set_site_dark_mode_enabled(const gchar *host, bool enabled);
gchar **settings_dark_mode_exception_hosts();
bool settings_toolbar_button_visible(const gchar *name);
void settings_set_toolbar_button_visible(const gchar *name, bool visible);

const gchar *settings_homepage();
void settings_set_homepage(const gchar *url);

const gchar *settings_search_engine();
void settings_set_search_engine(const gchar *engine);
bool settings_google_fallback();
void settings_set_google_fallback(bool enabled);

bool settings_restore_session();
void settings_set_restore_session(bool enabled);

const gchar *settings_download_directory();
void settings_set_download_directory(const gchar *path);

// Site zoom keys are normalized origins (see url_origin).
double settings_site_zoom(const gchar *origin);
void settings_set_site_zoom(const gchar *origin, double level);
void settings_clear_site_zoom(const gchar *origin);

bool settings_block_ads();
void settings_set_block_ads(bool enabled);
bool settings_site_adblock_enabled(const gchar *host);
void settings_set_site_adblock_enabled(const gchar *host, bool enabled);
gchar **settings_adblock_exception_hosts();

bool settings_strip_tracking_params();
void settings_set_strip_tracking_params(bool enabled);

bool settings_clear_on_exit();
void settings_set_clear_on_exit(bool enabled);

const gchar *settings_sync_folder();
void settings_set_sync_folder(const gchar *path);
bool settings_sync_on_startup();
void settings_set_sync_on_startup(bool enabled);
bool settings_sync_settings();
bool sync_category(const char *name);
void set_sync_category(const char *name, bool enabled);
void settings_set_sync_settings(bool enabled);

// Start-page customization. These preferences are separate from the five
// pinned links stored in the SQLite database: they control the presentation of
// kite://newtab and its optional quick-link shelf.
bool settings_newtab_clock();
void settings_set_newtab_clock(bool enabled);
bool settings_newtab_weather();
void settings_set_newtab_weather(bool enabled);
const gchar *settings_newtab_weather_city();
void settings_set_newtab_weather_city(const gchar *city);
const gchar *settings_newtab_weather_units();
void settings_set_newtab_weather_units(const gchar *units);
const gchar *settings_newtab_background();
void settings_set_newtab_background(const gchar *value);
int settings_newtab_bg_opacity();
void settings_set_newtab_bg_opacity(int percent);
int settings_newtab_bg_blur();
void settings_set_newtab_bg_blur(int px);
const gchar *settings_newtab_greeting();
void settings_set_newtab_greeting(const gchar *greeting);
bool settings_newtab_compact();
void settings_set_newtab_compact(bool enabled);
std::vector<NewTabLink> settings_newtab_links();
void settings_set_newtab_links(const std::vector<NewTabLink> &links);
bool settings_newtab_link_add(const gchar *title, const gchar *url);
bool settings_newtab_link_remove(const gchar *url);
bool settings_newtab_links_reorder(const std::vector<std::string> &ordered_urls);

// AI chatbot settings stored under [ai] in settings.ini.
const gchar *settings_ai_provider();
void settings_set_ai_provider(const gchar *provider);
const gchar *settings_ai_endpoint();
void settings_set_ai_endpoint(const gchar *endpoint);
const gchar *settings_ai_model();
void settings_set_ai_model(const gchar *model);
const gchar *settings_ai_api_key();
void settings_set_ai_api_key(const gchar *api_key);
const gchar *settings_ai_persona();
void settings_set_ai_persona(const gchar *persona);
const gchar *settings_ai_font_size();
void settings_set_ai_font_size(const gchar *font_size);

// Performance settings stored under [performance] in settings.ini.
bool settings_lazy_restore();
void settings_set_lazy_restore(bool enabled);
int settings_tab_sleep_minutes();
void settings_set_tab_sleep_minutes(int minutes);

bool settings_bookmark_bar();
void settings_set_bookmark_bar(bool value);

using SearchTemplates = std::map<std::string, std::string>;
const SearchTemplates &search_engines();
const SearchTemplates &search_bangs();
std::string input_binding(const char *section, const char *action, const char *fallback);
bool site_content_enabled(const char *feature, const std::string &host);
void set_site_content(const char *feature, const std::string &host, bool enabled);
void set_input_binding(const char *section, const char *action, const char *value);

bool https_only();
bool http_allowed(const std::string &host);
void set_https_only(bool enabled);
void set_http_allowed(const std::string &host, bool enabled);
std::vector<std::string> http_exceptions();
bool sync_encryption_enabled();
void set_sync_encryption(bool enabled);
void replace_http_exceptions(const std::vector<std::string> &hosts);

bool settings_onboarding_completed();
void settings_set_onboarding_completed(bool completed);

// Resets a single settings section ("appearance", "search", "newtab", "ai",
// "performance", "privacy") back to defaults without modifying other sections.
bool settings_reset_section(const char *section);

// Tracking protection mode: "standard" (default) or "strict".
const gchar *settings_tracking_protection_mode();
void settings_set_tracking_protection_mode(const gchar *mode);

// Permission policy preset: "strict", "balanced" (default), or "permissive".
const gchar *settings_permission_preset();
void settings_set_permission_preset(const gchar *preset);
// Returns 1 (auto-allow), 0 (auto-deny), or -1 (prompt user) for an undecided site.
int settings_permission_preset_decision(const char *preset, const char *type, bool is_https_origin);

// Permission auto-expiry in hours: 0 = never expire, -1 = expire on session end,
// >0 = expire after N hours (e.g. 24, 168, 720).
int settings_permission_expiry_hours();
void settings_set_permission_expiry_hours(int hours);

struct StoredPermission {
    std::string key;
    std::string type;
    std::string origin;
    bool allow = false;
    gint64 updated_at_us = 0;
    bool session_only = false;
};

std::vector<StoredPermission> settings_list_permissions();
void remember_permission_decision_ex(const gchar *type, const gchar *origin, gboolean allow, bool session_only);
void settings_clear_permission_decision(const gchar *type, const gchar *origin);
void settings_clear_all_permissions();
int settings_prune_expired_permissions(bool session_ending = false);

struct ClearOnExitConfig {
    bool history = false;
    bool cookies = true;
    bool cache = true;
    bool local_storage = true;
    bool downloads = false;
    bool session_tabs = false;
};

ClearOnExitConfig settings_clear_on_exit_config();
void settings_set_clear_on_exit_config(const ClearOnExitConfig &cfg);
std::vector<std::string> settings_clear_exception_hosts();
bool settings_is_clear_exception_host(const std::string &host);
void settings_set_clear_exception_host(const std::string &host, bool keep_data);

// Per-profile scheduled encrypted backup settings under [backup] (local only; never synced).
constexpr int KITE_BACKUP_INTERVAL_DAILY_HOURS = 24;
constexpr int KITE_BACKUP_INTERVAL_WEEKLY_HOURS = 168;
constexpr int KITE_BACKUP_DEFAULT_INTERVAL_HOURS = KITE_BACKUP_INTERVAL_DAILY_HOURS;
constexpr int KITE_BACKUP_MIN_RETENTION = 1;
constexpr int KITE_BACKUP_MAX_RETENTION = 100;
constexpr int KITE_BACKUP_DEFAULT_RETENTION = 7;

bool settings_backup_enabled();
void settings_set_backup_enabled(bool enabled);
const gchar *settings_backup_folder();
void settings_set_backup_folder(const gchar *path);
int settings_backup_interval_hours();
void settings_set_backup_interval_hours(int hours);
int settings_backup_retention();
void settings_set_backup_retention(int count);
gint64 settings_backup_last_success_us();
void settings_set_backup_last_success_us(gint64 utc_us);
gint64 settings_backup_last_attempt_us();
void settings_set_backup_last_attempt_us(gint64 utc_us);
const gchar *settings_backup_last_status();
void settings_set_backup_last_status(const gchar *status);
