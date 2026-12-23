#include <cstring>
#include "settings.h"

#include <glib/gstdio.h>
#include <sodium.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "ai_logic.h"
#include "history.h"
#include "ini_store.h"
#include "profile.h"
#include "secrets.h"
#include "tab_sleep_logic.h"
#include "theme_logic.h"
#include "url_utils.h"

static GKeyFile *settings = nullptr;
static gchar *settings_file = nullptr;
static GHashTable *permission_decisions = nullptr;
static GHashTable *site_zoom_levels = nullptr;
static GHashTable *adblock_exceptions = nullptr;
static GHashTable *dark_mode_exceptions = nullptr;
static GHashTable *toolbar_visibility = nullptr;
static bool dark_mode = false;
static gchar *theme_mode = nullptr;
static gchar *accent_color = nullptr;
static gchar *ui_density = nullptr;
static bool bookmark_bar = false;
static bool vertical_tabs = false;
static gchar *homepage = nullptr;
static gchar *search_engine = nullptr;
static bool google_fallback = false;
static gchar *download_directory = nullptr;
static bool restore_session = true;
static bool block_ads = true;
static bool strip_tracking_params_enabled = true;
static bool clear_on_exit = false;
static gchar *sync_folder = nullptr;
static bool sync_on_startup = true;
static bool sync_bookmarks = true;
static bool sync_pins = true;
static bool sync_history = true;
static bool sync_settings = true;
static bool newtab_clock = true;
static bool newtab_weather = false;
static gchar *newtab_weather_city = nullptr;
static gchar *newtab_weather_units = nullptr;
static gchar *newtab_background = nullptr;
static int newtab_bg_opacity = 76;
static int newtab_bg_blur = 0;
static gchar *newtab_greeting = nullptr;
static bool newtab_compact = false;
static std::vector<NewTabLink> newtab_links;
static gchar *ai_provider = nullptr;
static gchar *ai_endpoint = nullptr;
static gchar *ai_model = nullptr;
static gchar *ai_api_key = nullptr;
static gchar *ai_persona = nullptr;
static gchar *ai_font_size = nullptr;
static bool lazy_restore = true;
static int tab_sleep_minutes = KITE_DEFAULT_TAB_SLEEP_MINUTES;
static bool onboarding_completed = false;
static bool https_only_enabled = true;
static gchar *tracking_protection_mode = nullptr;
static gchar *permission_preset = nullptr;
static int permission_expiry_hours = 0;
static ClearOnExitConfig clear_exit_cfg;
static bool backup_enabled = false;
static gchar *backup_folder = nullptr;
static int backup_interval_hours = KITE_BACKUP_DEFAULT_INTERVAL_HOURS;
static int backup_retention = KITE_BACKUP_DEFAULT_RETENTION;
static gint64 backup_last_success_us = 0;
static gint64 backup_last_attempt_us = 0;
static gchar *backup_last_status = nullptr;
struct PermMeta {
    gint64 updated_at_us = 0;
    bool session_only = false;
};
static std::unordered_map<std::string, PermMeta> permission_metadata;
static bool settings_migration_failed = false;

static constexpr const char *kAiApiKeySecretName = "ai.api_key";

static void free_secret_cstr(gchar *&ptr) {
    if (ptr) {
        sodium_memzero(ptr, std::strlen(ptr));
        g_free(ptr);
        ptr = nullptr;
    }
}

static bool settings_baseline_v1_migration(GKeyFile *, std::string &) {
    return true;
}

static bool settings_migrate_secrets_v2(GKeyFile *key_file, std::string &error) {
    if (!key_file)
        return true;
    if (!g_key_file_has_group(key_file, "ai") ||
        !g_key_file_has_key(key_file, "ai", "api_key", nullptr))
        return true;

    g_autofree gchar *raw = g_key_file_get_string(key_file, "ai", "api_key", nullptr);
    if (!raw) {
        g_key_file_remove_key(key_file, "ai", "api_key", nullptr);
        return true;
    }
    size_t raw_len = std::strlen(raw);
    gchar *trimmed = g_strstrip(raw);
    if (*trimmed) {
        std::string store_err;
        bool stored = kite_secret_store(kAiApiKeySecretName, trimmed, &store_err);
        sodium_memzero(raw, raw_len);
        if (!stored) {
            error = store_err.empty() ? "Desktop keyring is unavailable." : store_err;
            return false;
        }
    } else {
        sodium_memzero(raw, raw_len);
    }
    g_key_file_remove_key(key_file, "ai", "api_key", nullptr);
    return true;
}

static void register_builtin_migrations(kite_ini::MigrationRegistry &registry) {
    registry.register_migration(2, "migrate_ai_api_key_to_keyring", settings_migrate_secrets_v2);
}

static kite_ini::MigrationRegistry &settings_registry() {
    static kite_ini::MigrationRegistry registry(settings_baseline_v1_migration);
    static bool registered_builtins = false;
    if (!registered_builtins) {
        registered_builtins = true;
        register_builtin_migrations(registry);
    }
    return registry;
}

void settings_register_migration(int target_version, const char *name, SettingsMigrationFn fn) {
    settings_registry().register_migration(target_version, name, fn);
}

int settings_schema_version() {
    return settings_registry().schema_version();
}

void settings_reset_migrations_for_test() {
    settings_registry().reset();
    register_builtin_migrations(settings_registry());
}

static gchar *default_download_directory() {
    const gchar *special = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    if (special && *special)
        return g_strdup(special);
    return g_build_filename(g_get_home_dir(), "Downloads", NULL);
}

static const SearchTemplates default_engines = {
    {"google", "https://www.google.com/search?q=%s"},
    {"duckduckgo", "https://html.duckduckgo.com/html/?q=%s"},
    {"startpage", "https://www.startpage.com/sp/search?query=%s"},
    {"brave", "https://search.brave.com/search?q=%s"}
};
static const SearchTemplates default_bangs = {
    {"yt", "https://www.youtube.com/results?search_query=%s"},
    {"gh", "https://github.com/search?q=%s"},
    {"w", "https://en.wikipedia.org/wiki/Special:Search?search=%s"},
    {"r", "https://www.reddit.com/search/?q=%s"}
};
static SearchTemplates engines = default_engines;
static SearchTemplates bangs = default_bangs;

const SearchTemplates &search_engines() { return engines; }
const SearchTemplates &search_bangs() { return bangs; }

static SearchTemplates load_templates(const char *section, SearchTemplates entries) {
    g_auto(GStrv) keys = g_key_file_get_keys(settings, section, nullptr, nullptr);
    for (int i = 0; keys && keys[i]; ++i) {
        g_autofree char *key = g_ascii_strdown(keys[i], -1);
        if (!*key || strspn(key, "abcdefghijklmnopqrstuvwxyz0123456789_-") != strlen(key))
            continue;
        g_autofree char *value = g_key_file_get_string(settings, section, keys[i], nullptr);
        if (!value)
            continue;
        std::string pattern = g_strstrip(value);
        if (pattern.empty() && (g_str_equal(section, "bangs") || !g_str_equal(key, "google"))) {
            entries.erase(key);
            continue;
        }
        auto pos = pattern.find("%s");
        if (pos == std::string::npos || pattern.rfind("%s") != pos)
            continue;
        auto sample = pattern;
        sample.replace(pos, 2, "query");
        if ((sample.rfind("https://", 0) == 0 || sample.rfind("http://", 0) == 0) &&
            !url_host(sample).empty() && pos >= pattern.find_first_of("/?#", pattern.find("://") + 3))
            entries[key] = pattern;
    }
    return entries;
}

static const char *normalize_search_engine(const gchar *engine) {
    g_autofree char *key = g_ascii_strdown(engine ? engine : "", -1);
    auto it = engines.find(key);
    return it == engines.end() ? "google" : it->first.c_str();
}

std::string input_binding(const char *section, const char *action, const char *fallback) {
    g_autofree char *value = settings ? g_key_file_get_string(settings, section, action, nullptr) : nullptr;
    return value ? value : fallback;
}

bool site_content_enabled(const char *feature, const std::string &host) {
    return host.empty() || !settings || !g_key_file_get_boolean(settings, feature, host.c_str(), nullptr);
}

void set_site_content(const char *feature, const std::string &host, bool enabled) {
    if (enabled)
        g_key_file_remove_key(settings, feature, host.c_str(), nullptr);
    else
        g_key_file_set_boolean(settings, feature, host.c_str(), TRUE);
    save_settings();
}

static gchar *string_setting(const gchar *group, const gchar *key, const gchar *fallback) {
    GError *error = nullptr;
    gchar *value = g_key_file_get_string(settings, group, key, &error);
    if (error || !value || !*value) {
        g_clear_error(&error);
        g_free(value);
        return g_strdup(fallback);
    }
    return value;
}

static double clamp_zoom(double level) {
    if (!std::isfinite(level) || level <= 0.0)
        return 1.0;
    return CLAMP(level, 0.25, 5.0);
}

static gchar *sanitize_homepage(const gchar *url) {
    if (!kite_ini::is_safe_url_value(url))
        return g_strdup("kite://newtab");
    return g_strstrip(g_strdup(url));
}

static gchar *sanitize_ai_endpoint(const gchar *endpoint, const char *provider) {
    if (!kite_ini::is_valid_http_url(endpoint)) {
        AiProviderPreset preset = ai_provider_preset(provider);
        return g_strdup(preset.default_endpoint);
    }
    return g_strstrip(g_strdup(endpoint));
}

static bool boolean_setting(const gchar *group, const gchar *key, bool fallback) {
    GError *error = nullptr;
    gboolean value = g_key_file_get_boolean(settings, group, key, &error);
    if (error) {
        g_clear_error(&error);
        return fallback;
    }
    return value != FALSE;
}

static const char *normalize_weather_units(const gchar *units) {
    return units && g_ascii_strcasecmp(units, "fahrenheit") == 0 ? "fahrenheit" : "celsius";
}

static void load_newtab_links() {
    newtab_links.clear();
    GError *error = nullptr;
    gint count = g_key_file_get_integer(settings, "newtab", "link_count", &error);
    if (error) {
        g_clear_error(&error);
        return;
    }
    count = CLAMP(count, 0, KITE_MAX_NEWTAB_LINKS);
    for (gint i = 0; i < count; i++) {
        gchar *title_key = g_strdup_printf("link%d_title", i);
        gchar *url_key = g_strdup_printf("link%d_url", i);
        gchar *title = g_key_file_get_string(settings, "newtab", title_key, nullptr);
        gchar *url = g_key_file_get_string(settings, "newtab", url_key, nullptr);
        g_free(title_key);
        g_free(url_key);
        if (kite_ini::is_safe_url_value(url)) {
            g_autofree gchar *trimmed_url = g_strstrip(g_strdup(url));
            NewTabLink link;
            link.title = title ? title : "";
            link.url = trimmed_url;
            newtab_links.push_back(link);
        }
        g_free(title);
        g_free(url);
    }
}

static gchar *normalize_host(const gchar *host) {
    if (!host)
        return nullptr;
    gchar *trimmed = g_strstrip(g_strdup(host));
    gchar *lower = g_ascii_strdown(trimmed, -1);
    g_free(trimmed);
    if (!*lower) {
        g_free(lower);
        return nullptr;
    }
    return lower;
}

static std::string zoom_origin_from_key(const gchar *key) {
    if (!g_str_has_prefix(key, "zoom|"))
        return {};
    std::string origin;
    for (const gchar *p = key + 5; *p; ++p) {
        if (*p != '_') {
            origin += *p;
            continue;
        }
        if (!p[1] || !p[2])
            return {};
        int high = g_ascii_xdigit_value(p[1]);
        int low = g_ascii_xdigit_value(p[2]);
        if (high < 0 || low < 0 || (high == 0 && low == 0))
            return {};
        origin += (char)((high << 4) | low);
        p += 2;
    }
    return origin;
}

void load_settings() {
    kite_install_log_redaction();

    if (permission_decisions)
        g_hash_table_destroy(permission_decisions);
    if (site_zoom_levels)
        g_hash_table_destroy(site_zoom_levels);
    if (adblock_exceptions)
        g_hash_table_destroy(adblock_exceptions);
    if (dark_mode_exceptions)
        g_hash_table_destroy(dark_mode_exceptions);
    if (toolbar_visibility)
        g_hash_table_destroy(toolbar_visibility);
    if (settings)
        g_key_file_free(settings);
    g_free(settings_file);
    g_free(theme_mode);
    g_free(accent_color);
    g_free(ui_density);
    g_free(homepage);
    g_free(search_engine);
    g_free(download_directory);
    g_free(sync_folder);
    g_free(newtab_weather_city);
    g_free(newtab_weather_units);
    g_free(newtab_background);
    g_free(newtab_greeting);
    g_free(ai_provider);
    g_free(ai_endpoint);
    g_free(ai_model);
    free_secret_cstr(ai_api_key);
    g_free(ai_persona);
    g_free(ai_font_size);
    g_free(tracking_protection_mode);
    g_free(permission_preset);
    g_free(backup_folder);
    g_free(backup_last_status);
    permission_metadata.clear();

    permission_decisions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    site_zoom_levels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    adblock_exceptions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    dark_mode_exceptions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    toolbar_visibility = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    settings = g_key_file_new();
    settings_file = g_build_filename(profile_config_dir(), "settings.ini", NULL);
    dark_mode = false;
    theme_mode = g_strdup(KITE_DEFAULT_THEME_MODE);
    accent_color = g_strdup(KITE_DEFAULT_ACCENT);
    ui_density = g_strdup(KITE_DEFAULT_UI_DENSITY);
    bookmark_bar = false;
    vertical_tabs = false;
    homepage = g_strdup("kite://newtab");
    search_engine = g_strdup("google");
    google_fallback = false;
    download_directory = default_download_directory();
    restore_session = true;
    block_ads = true;
    strip_tracking_params_enabled = true;
    clear_on_exit = false;
    sync_folder = g_strdup("");
    sync_on_startup = true;
    sync_bookmarks = true;
    sync_pins = true;
    sync_history = true;
    sync_settings = true;
    newtab_clock = true;
    newtab_weather = false;
    newtab_weather_city = g_strdup("");
    newtab_weather_units = g_strdup("celsius");
    newtab_background = g_strdup("");
    newtab_bg_opacity = 76;
    newtab_bg_blur = 0;
    newtab_greeting = g_strdup("");
    newtab_compact = false;
    newtab_links.clear();
    ai_provider = g_strdup(KITE_DEFAULT_AI_PROVIDER);
    ai_endpoint = g_strdup(KITE_DEFAULT_AI_ENDPOINT);
    ai_model = g_strdup(KITE_DEFAULT_AI_MODEL);
    ai_api_key = g_strdup("");
    ai_persona = g_strdup(KITE_DEFAULT_AI_PERSONA);
    ai_font_size = g_strdup(KITE_DEFAULT_AI_FONT_SIZE);
    lazy_restore = true;
    tab_sleep_minutes = KITE_DEFAULT_TAB_SLEEP_MINUTES;
    onboarding_completed = false;
    https_only_enabled = true;
    tracking_protection_mode = g_strdup("standard");
    permission_preset = g_strdup("balanced");
    permission_expiry_hours = 0;
    clear_exit_cfg = ClearOnExitConfig{};
    backup_enabled = false;
    backup_folder = g_strdup("");
    backup_interval_hours = KITE_BACKUP_DEFAULT_INTERVAL_HOURS;
    backup_retention = KITE_BACKUP_DEFAULT_RETENTION;
    backup_last_success_us = 0;
    backup_last_attempt_us = 0;
    backup_last_status = g_strdup("");
    settings_migration_failed = false;

    int file_version = 0;
    if (kite_ini::load_key_file_with_recovery(settings_file, settings, file_version, "settings") ==
        kite_ini::LoadStatus::Loaded) {
        kite_ini::MigrationOutcome outcome = settings_registry().run(settings, file_version, "settings");
        settings_migration_failed = outcome.failed;
        if (outcome.any_succeeded) {
            std::string save_err;
            if (!kite_ini::atomic_write_key_file(settings_file, settings, save_err))
                g_printerr("[Kite] Could not persist migrated settings: %s\n", save_err.c_str());
        }
    }

    GError *error = nullptr;

    engines = load_templates("engines", default_engines);
    bangs = load_templates("bangs", default_bangs);
    gboolean dark = g_key_file_get_boolean(settings, "appearance", "dark_mode", &error);
    if (error) {
        g_clear_error(&error);
    } else {
        dark_mode = dark;
    }

    g_free(theme_mode);
    {
        gchar *configured_mode = g_key_file_get_string(settings, "appearance", "theme_mode", nullptr);
        if (configured_mode && *configured_mode)
            theme_mode = g_strdup(theme_normalize_mode(configured_mode));
        else
            theme_mode = g_strdup(dark_mode ? "dark" : "light");
        g_free(configured_mode);
    }
    g_free(accent_color);
    {
        gchar *configured_accent = string_setting("appearance", "accent_color", KITE_DEFAULT_ACCENT);
        accent_color = g_strdup(theme_normalize_accent(configured_accent));
        g_free(configured_accent);
    }
    g_free(ui_density);
    {
        gchar *configured_density = string_setting("appearance", "ui_density", KITE_DEFAULT_UI_DENSITY);
        ui_density = g_strdup(theme_normalize_density(configured_density));
        g_free(configured_density);
    }
    bookmark_bar = boolean_setting("appearance", "bookmark_bar", false);
    vertical_tabs = boolean_setting("appearance", "vertical_tabs", false);

    {
        gchar *dm_exceptions = g_key_file_get_string(settings, "appearance", "dark_mode_exceptions", nullptr);
        if (dm_exceptions) {
            gchar **hosts = g_strsplit(dm_exceptions, ";", -1);
            for (gchar **p = hosts; *p; p++) {
                gchar *host = normalize_host(*p);
                if (host)
                    g_hash_table_add(dark_mode_exceptions, host);
            }
            g_strfreev(hosts);
            g_free(dm_exceptions);
        }
    }

    for (const char *btn_name : {"ai", "split", "extensions", "downloads", "tools", "dark", "reader"}) {
        gchar *key = g_strdup_printf("toolbar_show_%s", btn_name);
        bool visible = boolean_setting("appearance", key, true);
        g_free(key);
        g_hash_table_replace(toolbar_visibility, g_strdup(btn_name), GINT_TO_POINTER(visible ? 1 : 0));
    }

    gsize n_keys = 0;
    gchar **keys = g_key_file_get_keys(settings, "permissions", &n_keys, nullptr);
    if (keys) {
        for (gsize i = 0; i < n_keys; i++) {
            gchar *value = g_key_file_get_string(settings, "permissions", keys[i], nullptr);
            if (!value)
                continue;
            bool valid_perm = false;
            if (g_strcmp0(value, "allow") == 0) {
                g_hash_table_replace(permission_decisions, g_strdup(keys[i]), GINT_TO_POINTER(1));
                valid_perm = true;
            } else if (g_strcmp0(value, "deny") == 0) {
                g_hash_table_replace(permission_decisions, g_strdup(keys[i]), GINT_TO_POINTER(0));
                valid_perm = true;
            }
            if (valid_perm) {
                PermMeta meta;
                g_autofree gchar *raw_meta = g_key_file_get_string(settings, "permissions_meta", keys[i], nullptr);
                if (raw_meta && *raw_meta) {
                    const char *comma = std::strchr(raw_meta, ',');
                    meta.updated_at_us = g_ascii_strtoll(raw_meta, nullptr, 10);
                    if (comma && g_strcmp0(comma + 1, "session") == 0)
                        meta.session_only = true;
                }
                permission_metadata[keys[i]] = meta;
            }
            g_free(value);
        }
        g_strfreev(keys);
    }

    g_free(homepage);
    {
        g_autofree gchar *raw_homepage = string_setting("general", "homepage", "kite://newtab");
        homepage = sanitize_homepage(raw_homepage);
    }
    onboarding_completed = boolean_setting("general", "onboarding_completed", false);

    g_free(search_engine);
    gchar *configured_engine = string_setting("search", "engine", "google");
    search_engine = g_strdup(normalize_search_engine(configured_engine));
    g_free(configured_engine);

    // Older versions wrote google_fallback=true on every startup, including
    // profiles whose owners never chose automatic retries.
    google_fallback = g_key_file_get_boolean(settings, "search", "google_fallback", nullptr) &&
                      g_key_file_get_boolean(settings, "search", "google_fallback_opt_in", nullptr);

    g_free(download_directory);
    gchar *default_dir = default_download_directory();
    download_directory = string_setting("downloads", "directory", default_dir);
    g_free(default_dir);

    gboolean restore = g_key_file_get_boolean(settings, "session", "restore", &error);
    if (error) {
        g_clear_error(&error);
    } else {
        restore_session = restore;
    }

    gboolean ads = g_key_file_get_boolean(settings, "privacy", "block_ads", &error);
    if (error) {
        g_clear_error(&error);
    } else {
        block_ads = ads;
    }

    gboolean strip = g_key_file_get_boolean(settings, "privacy", "strip_tracking_params", &error);
    if (error) {
        g_clear_error(&error);
    } else {
        strip_tracking_params_enabled = strip;
    }

    gboolean clear_data = g_key_file_get_boolean(settings, "privacy", "clear_on_exit", &error);
    if (error) {
        g_clear_error(&error);
    } else {
        clear_on_exit = clear_data;
    }

    https_only_enabled = boolean_setting("privacy", "https_only", true);
    g_free(tracking_protection_mode);
    {
        g_autofree gchar *raw_tp = string_setting("privacy", "tracking_protection_mode", "standard");
        tracking_protection_mode = g_strdup(g_ascii_strcasecmp(raw_tp, "strict") == 0 ? "strict" : "standard");
    }
    g_free(permission_preset);
    {
        g_autofree gchar *raw_pp = string_setting("permissions_policy", "preset", "balanced");
        if (g_ascii_strcasecmp(raw_pp, "strict") == 0)
            permission_preset = g_strdup("strict");
        else if (g_ascii_strcasecmp(raw_pp, "permissive") == 0)
            permission_preset = g_strdup("permissive");
        else
            permission_preset = g_strdup("balanced");
    }
    {
        GError *exp_err = nullptr;
        gint hrs = g_key_file_get_integer(settings, "permissions_policy", "expiry_hours", &exp_err);
        if (exp_err) {
            g_clear_error(&exp_err);
            permission_expiry_hours = 0;
        } else {
            permission_expiry_hours = (hrs < 0) ? -1 : CLAMP(hrs, 0, 8760);
        }
    }
    clear_exit_cfg.history = boolean_setting("clear_on_exit", "history", false);
    clear_exit_cfg.cookies = boolean_setting("clear_on_exit", "cookies", true);
    clear_exit_cfg.cache = boolean_setting("clear_on_exit", "cache", true);
    clear_exit_cfg.local_storage = boolean_setting("clear_on_exit", "local_storage", true);
    clear_exit_cfg.downloads = boolean_setting("clear_on_exit", "downloads", false);
    clear_exit_cfg.session_tabs = boolean_setting("clear_on_exit", "session_tabs", false);

    settings_prune_expired_permissions(false);

    g_free(sync_folder);
    sync_folder = string_setting("sync", "folder", "");

    gboolean startup_sync = g_key_file_get_boolean(settings, "sync", "on_startup", &error);
    if (error) {
        g_clear_error(&error);
    } else {
        sync_on_startup = startup_sync;
    }

    sync_bookmarks = !g_key_file_has_key(settings, "sync", "bookmarks", nullptr) ||
        g_key_file_get_boolean(settings, "sync", "bookmarks", nullptr);
    sync_pins = !g_key_file_has_key(settings, "sync", "pins", nullptr) ||
        g_key_file_get_boolean(settings, "sync", "pins", nullptr);
    sync_history = !g_key_file_has_key(settings, "sync", "history", nullptr) ||
        g_key_file_get_boolean(settings, "sync", "history", nullptr);
    gboolean sync_settings_enabled = g_key_file_get_boolean(settings, "sync", "include_settings", &error);
    if (error) {
        g_clear_error(&error);
    } else {
        sync_settings = sync_settings_enabled;
    }

    newtab_clock = boolean_setting("newtab", "clock", true);
    newtab_weather = boolean_setting("newtab", "weather", false);
    newtab_compact = boolean_setting("newtab", "compact", false);
    g_free(newtab_weather_city);
    newtab_weather_city = string_setting("newtab", "weather_city", "");
    g_free(newtab_weather_units);
    {
        gchar *units = string_setting("newtab", "weather_units", "celsius");
        newtab_weather_units = g_strdup(normalize_weather_units(units));
        g_free(units);
    }
    g_free(newtab_background);
    newtab_background = string_setting("newtab", "background", "");
    {
        GError *op_err = nullptr;
        gint op = g_key_file_get_integer(settings, "newtab", "background_opacity", &op_err);
        if (op_err) {
            g_clear_error(&op_err);
            newtab_bg_opacity = 76;
        } else {
            newtab_bg_opacity = CLAMP(op, 0, 100);
        }
        GError *bl_err = nullptr;
        gint bl = g_key_file_get_integer(settings, "newtab", "background_blur", &bl_err);
        if (bl_err) {
            g_clear_error(&bl_err);
            newtab_bg_blur = 0;
        } else {
            newtab_bg_blur = CLAMP(bl, 0, 24);
        }
    }
    g_free(newtab_greeting);
    newtab_greeting = string_setting("newtab", "greeting", "");
    load_newtab_links();

    g_free(ai_provider);
    {
        gchar *configured_provider = string_setting("ai", "provider", KITE_DEFAULT_AI_PROVIDER);
        ai_provider = g_strdup(ai_normalize_provider(configured_provider));
        g_free(configured_provider);
    }
    AiProviderPreset ai_preset = ai_provider_preset(ai_provider);
    g_free(ai_endpoint);
    {
        g_autofree gchar *raw_endpoint = string_setting("ai", "endpoint", ai_preset.default_endpoint);
        ai_endpoint = sanitize_ai_endpoint(raw_endpoint, ai_provider);
    }
    g_free(ai_model);
    ai_model = string_setting("ai", "model", ai_preset.default_model);
    free_secret_cstr(ai_api_key);
    {
        std::string loaded_key;
        if (kite_secret_lookup(kAiApiKeySecretName, loaded_key)) {
            g_autofree gchar *copy = g_strdup(loaded_key.c_str());
            gchar *trimmed = g_strstrip(copy);
            ai_api_key = g_strdup(trimmed);
            sodium_memzero(copy, loaded_key.size());
            if (*ai_api_key)
                kite_register_active_secret(kAiApiKeySecretName, ai_api_key);
            else
                kite_unregister_active_secret(kAiApiKeySecretName);
        } else {
            ai_api_key = g_strdup("");
            kite_unregister_active_secret(kAiApiKeySecretName);
        }
        if (!loaded_key.empty())
            sodium_memzero(loaded_key.data(), loaded_key.size());
    }
    g_free(ai_persona);
    {
        gchar *configured_persona = string_setting("ai", "persona", KITE_DEFAULT_AI_PERSONA);
        ai_persona = g_strdup(ai_normalize_persona(configured_persona));
        g_free(configured_persona);
    }
    g_free(ai_font_size);
    {
        gchar *configured_size = string_setting("ai", "font_size", KITE_DEFAULT_AI_FONT_SIZE);
        ai_font_size = g_strdup(ai_normalize_font_size(configured_size));
        g_free(configured_size);
    }

    lazy_restore = boolean_setting("performance", "lazy_restore", true);
    {
        GError *sleep_error = nullptr;
        gint configured_sleep = g_key_file_get_integer(settings, "performance", "tab_sleep_minutes", &sleep_error);
        if (sleep_error) {
            g_clear_error(&sleep_error);
            tab_sleep_minutes = KITE_DEFAULT_TAB_SLEEP_MINUTES;
        } else {
            tab_sleep_minutes = tab_normalize_sleep_minutes(configured_sleep);
        }
    }

    backup_enabled = boolean_setting("backup", "enabled", false);
    g_free(backup_folder);
    {
        gchar *raw_folder = string_setting("backup", "folder", "");
        backup_folder = g_strstrip(raw_folder);
    }
    {
        GError *b_err = nullptr;
        gint interval = g_key_file_get_integer(settings, "backup", "interval_hours", &b_err);
        if (b_err) {
            g_clear_error(&b_err);
            backup_interval_hours = KITE_BACKUP_DEFAULT_INTERVAL_HOURS;
        } else {
            backup_interval_hours = (interval >= KITE_BACKUP_INTERVAL_WEEKLY_HOURS)
                                        ? KITE_BACKUP_INTERVAL_WEEKLY_HOURS
                                        : KITE_BACKUP_INTERVAL_DAILY_HOURS;
        }
        gint ret = g_key_file_get_integer(settings, "backup", "retention", &b_err);
        if (b_err) {
            g_clear_error(&b_err);
            backup_retention = KITE_BACKUP_DEFAULT_RETENTION;
        } else {
            backup_retention = CLAMP(ret, KITE_BACKUP_MIN_RETENTION, KITE_BACKUP_MAX_RETENTION);
        }
        gint64 ls = g_key_file_get_int64(settings, "backup", "last_success_us", &b_err);
        if (b_err) {
            g_clear_error(&b_err);
            backup_last_success_us = 0;
        } else {
            backup_last_success_us = MAX(0, ls);
        }
        gint64 la = g_key_file_get_int64(settings, "backup", "last_attempt_us", &b_err);
        if (b_err) {
            g_clear_error(&b_err);
            backup_last_attempt_us = 0;
        } else {
            backup_last_attempt_us = MAX(0, la);
        }
    }
    g_free(backup_last_status);
    {
        gchar *raw_status = string_setting("backup", "last_status", "");
        std::string redacted = kite_redact_secrets(raw_status);
        g_free(raw_status);
        backup_last_status = g_strdup(redacted.c_str());
    }

    gchar *exceptions = g_key_file_get_string(settings, "privacy", "adblock_exceptions", nullptr);
    if (exceptions) {
        gchar **hosts = g_strsplit(exceptions, ";", -1);
        for (gchar **p = hosts; *p; p++) {
            gchar *host = normalize_host(*p);
            if (host)
                g_hash_table_add(adblock_exceptions, host);
        }
        g_strfreev(hosts);
        g_free(exceptions);
    }

    keys = g_key_file_get_keys(settings, "zoom", &n_keys, nullptr);
    if (keys) {
        for (gsize i = 0; i < n_keys; i++) {
            GError *zoom_error = nullptr;
            double level = g_key_file_get_double(settings, "zoom", keys[i], &zoom_error);
            if (zoom_error || !std::isfinite(level) || level <= 0.0) {
                g_clear_error(&zoom_error);
                continue;
            }
            level = clamp_zoom(level);
            std::string stored_origin = zoom_origin_from_key(keys[i]);
            std::string origin = url_origin(stored_origin);
            if (origin.empty())
                continue;
            // Prefer a key that is already canonical if both forms exist.
            if (origin == stored_origin || !g_hash_table_contains(site_zoom_levels, origin.c_str()))
                g_hash_table_replace(site_zoom_levels, g_strdup(origin.c_str()), g_memdup2(&level, sizeof(double)));
        }
        g_strfreev(keys);
    }
}

void save_settings() {
    if (!settings || !settings_file)
        return;
    if (!settings_migration_failed || !g_key_file_has_key(settings, "meta", "schema_version", nullptr))
        g_key_file_set_integer(settings, "meta", "schema_version", settings_schema_version());
    g_key_file_set_boolean(settings, "appearance", "dark_mode", dark_mode);
    g_key_file_set_string(settings, "appearance", "theme_mode", settings_theme_mode());
    g_key_file_set_string(settings, "appearance", "accent_color", settings_accent_color());
    g_key_file_set_string(settings, "appearance", "ui_density", settings_ui_density());
    g_key_file_set_boolean(settings, "appearance", "bookmark_bar", bookmark_bar);
    g_key_file_set_boolean(settings, "appearance", "vertical_tabs", vertical_tabs);
    g_key_file_remove_key(settings, "appearance", "dark_mode_exceptions", nullptr);
    if (dark_mode_exceptions && g_hash_table_size(dark_mode_exceptions) > 0) {
        gchar **hosts = settings_dark_mode_exception_hosts();
        gchar *joined = g_strjoinv(";", hosts);
        g_key_file_set_string(settings, "appearance", "dark_mode_exceptions", joined);
        g_free(joined);
        g_strfreev(hosts);
    }
    for (const char *btn_name : {"ai", "split", "extensions", "downloads", "tools", "dark", "reader"}) {
        gchar *key = g_strdup_printf("toolbar_show_%s", btn_name);
        g_key_file_set_boolean(settings, "appearance", key, settings_toolbar_button_visible(btn_name));
        g_free(key);
    }
    g_key_file_set_string(settings, "general", "homepage", settings_homepage());
    g_key_file_set_boolean(settings, "general", "onboarding_completed", onboarding_completed);
    g_key_file_set_string(settings, "search", "engine", settings_search_engine());
    g_key_file_set_boolean(settings, "search", "google_fallback", google_fallback);
    g_key_file_set_boolean(settings, "search", "google_fallback_opt_in", google_fallback);
    g_key_file_set_boolean(settings, "session", "restore", restore_session);
    g_key_file_set_string(settings, "downloads", "directory", settings_download_directory());
    // Downloads always prompt now; drop the obsolete automatic-save flag.
    g_key_file_remove_key(settings, "downloads", "ask", nullptr);

    g_key_file_set_boolean(settings, "privacy", "block_ads", block_ads);
    g_key_file_set_boolean(settings, "privacy", "strip_tracking_params", strip_tracking_params_enabled);
    g_key_file_set_boolean(settings, "privacy", "clear_on_exit", clear_on_exit);
    g_key_file_set_boolean(settings, "privacy", "https_only", https_only_enabled);
    g_key_file_set_string(settings, "privacy", "tracking_protection_mode", settings_tracking_protection_mode());

    g_key_file_set_string(settings, "permissions_policy", "preset", settings_permission_preset());
    g_key_file_set_integer(settings, "permissions_policy", "expiry_hours", permission_expiry_hours);

    g_key_file_set_boolean(settings, "clear_on_exit", "history", clear_exit_cfg.history);
    g_key_file_set_boolean(settings, "clear_on_exit", "cookies", clear_exit_cfg.cookies);
    g_key_file_set_boolean(settings, "clear_on_exit", "cache", clear_exit_cfg.cache);
    g_key_file_set_boolean(settings, "clear_on_exit", "local_storage", clear_exit_cfg.local_storage);
    g_key_file_set_boolean(settings, "clear_on_exit", "downloads", clear_exit_cfg.downloads);
    g_key_file_set_boolean(settings, "clear_on_exit", "session_tabs", clear_exit_cfg.session_tabs);

    g_key_file_set_string(settings, "sync", "folder", settings_sync_folder());
    g_key_file_set_boolean(settings, "sync", "on_startup", sync_on_startup);
    g_key_file_set_boolean(settings, "sync", "bookmarks", sync_bookmarks);
    g_key_file_set_boolean(settings, "sync", "pins", sync_pins);
    g_key_file_set_boolean(settings, "sync", "history", sync_history);
    g_key_file_set_boolean(settings, "sync", "include_settings", sync_settings);

    g_key_file_set_string(settings, "ai", "provider", settings_ai_provider());
    g_key_file_set_string(settings, "ai", "endpoint", settings_ai_endpoint());
    g_key_file_set_string(settings, "ai", "model", settings_ai_model());
    g_key_file_remove_key(settings, "ai", "api_key", nullptr);
    g_key_file_set_string(settings, "ai", "persona", settings_ai_persona());
    g_key_file_set_string(settings, "ai", "font_size", settings_ai_font_size());

    g_key_file_set_boolean(settings, "performance", "lazy_restore", lazy_restore);
    g_key_file_set_integer(settings, "performance", "tab_sleep_minutes", tab_sleep_minutes);

    g_key_file_set_boolean(settings, "backup", "enabled", backup_enabled);
    g_key_file_set_string(settings, "backup", "folder", settings_backup_folder());
    g_key_file_set_integer(settings, "backup", "interval_hours", backup_interval_hours);
    g_key_file_set_integer(settings, "backup", "retention", backup_retention);
    g_key_file_set_int64(settings, "backup", "last_success_us", backup_last_success_us);
    g_key_file_set_int64(settings, "backup", "last_attempt_us", backup_last_attempt_us);
    g_key_file_set_string(settings, "backup", "last_status", settings_backup_last_status());
    g_key_file_remove_key(settings, "backup", "passphrase", nullptr);
    g_key_file_remove_key(settings, "backup", "password", nullptr);
    g_key_file_remove_key(settings, "backup", "key", nullptr);

    g_key_file_remove_group(settings, "newtab", nullptr);
    g_key_file_set_boolean(settings, "newtab", "clock", newtab_clock);
    g_key_file_set_boolean(settings, "newtab", "weather", newtab_weather);
    g_key_file_set_string(settings, "newtab", "weather_city", settings_newtab_weather_city());
    g_key_file_set_string(settings, "newtab", "weather_units", settings_newtab_weather_units());
    g_key_file_set_string(settings, "newtab", "background", settings_newtab_background());
    g_key_file_set_integer(settings, "newtab", "background_opacity", newtab_bg_opacity);
    g_key_file_set_integer(settings, "newtab", "background_blur", newtab_bg_blur);
    g_key_file_set_string(settings, "newtab", "greeting", settings_newtab_greeting());
    g_key_file_set_boolean(settings, "newtab", "compact", newtab_compact);
    g_key_file_set_integer(settings, "newtab", "link_count", (gint)newtab_links.size());
    for (size_t i = 0; i < newtab_links.size(); i++) {
        gchar *title_key = g_strdup_printf("link%zu_title", i);
        gchar *url_key = g_strdup_printf("link%zu_url", i);
        g_key_file_set_string(settings, "newtab", title_key, newtab_links[i].title.c_str());
        g_key_file_set_string(settings, "newtab", url_key, newtab_links[i].url.c_str());
        g_free(title_key);
        g_free(url_key);
    }

    g_key_file_remove_key(settings, "privacy", "adblock_exceptions", nullptr);
    if (adblock_exceptions && g_hash_table_size(adblock_exceptions) > 0) {
        gchar **hosts = settings_adblock_exception_hosts();
        gchar *joined = g_strjoinv(";", hosts);
        g_key_file_set_string(settings, "privacy", "adblock_exceptions", joined);
        g_free(joined);
        g_strfreev(hosts);
    }

    g_key_file_remove_group(settings, "permissions", nullptr);
    g_key_file_remove_group(settings, "permissions_meta", nullptr);

    if (permission_decisions) {
        GHashTableIter iter;
        gpointer key = nullptr;
        gpointer value = nullptr;
        g_hash_table_iter_init(&iter, permission_decisions);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            const gchar *k = static_cast<const gchar *>(key);
            g_key_file_set_string(settings, "permissions", k,
                                  GPOINTER_TO_INT(value) ? "allow" : "deny");
            auto it = permission_metadata.find(k);
            if (it != permission_metadata.end() && (it->second.updated_at_us > 0 || it->second.session_only)) {
                g_autofree gchar *m = g_strdup_printf("%" G_GINT64_FORMAT ",%s",
                                                      it->second.updated_at_us,
                                                      it->second.session_only ? "session" : "persist");
                g_key_file_set_string(settings, "permissions_meta", k, m);
            }
        }
    }

    g_key_file_remove_group(settings, "zoom", nullptr);
    if (site_zoom_levels) {
        GHashTableIter iter;
        gpointer key = nullptr;
        gpointer value = nullptr;
        g_hash_table_iter_init(&iter, site_zoom_levels);
        constexpr gint64 max_age = 90LL * 24 * 60 * 60 * G_USEC_PER_SEC;
        const gint64 cutoff = g_get_real_time() - max_age;
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            const gchar *origin = static_cast<const gchar *>(key);
            if (history_is_ready() && history_last_host_visit(url_host(origin).c_str()) < cutoff) {
                g_hash_table_iter_remove(&iter);
                continue;
            }
            gchar *stored_key = permission_key("zoom", origin);
            g_key_file_set_double(settings, "zoom", stored_key, *(double *)value);
            g_free(stored_key);
        }
    }

    std::string write_err;
    if (!kite_ini::atomic_write_key_file(settings_file, settings, write_err))
        g_printerr("[Kite] Could not save settings: %s\n", write_err.c_str());
}

gint64 settings_saved_at() {
    if (!settings_file)
        return 0;
    GStatBuf info;
    if (g_stat(settings_file, &info) != 0)
        return 0;
    return (gint64)info.st_mtim.tv_sec * G_USEC_PER_SEC + (gint64)info.st_mtim.tv_nsec / 1000;
}

// GKeyFile keys only allow alphanumerics, '-', '_', '.', '|' and ':'. Origins can
// contain characters outside that set (IPv6 brackets, spaces, zone ids), so escape
// them. '_' is escaped too, keeping the mapping unambiguous.
gchar *permission_key(const gchar *type, const gchar *origin) {
    GString *escaped = g_string_new(type);
    g_string_append_c(escaped, '|');
    for (const guchar *p = (const guchar *)origin; *p; p++) {
        guchar c = *p;
        if (g_ascii_isalnum(c) || c == '-' || c == '.' || c == '|' || c == ':')
            g_string_append_c(escaped, (gchar)c);
        else
            g_string_append_printf(escaped, "_%02X", c);
    }
    return g_string_free(escaped, FALSE);
}

static bool is_permission_expired(const std::string &key_str) {
    auto it = permission_metadata.find(key_str);
    if (it == permission_metadata.end())
        return false;
    if (permission_expiry_hours > 0 && it->second.updated_at_us > 0) {
        gint64 cutoff = g_get_real_time() - static_cast<gint64>(permission_expiry_hours) * 3600LL * G_USEC_PER_SEC;
        if (it->second.updated_at_us < cutoff)
            return true;
    }
    return false;
}

static bool decode_permission_key_str(const char *raw_key, std::string &type_out, std::string &origin_out) {
    if (!raw_key)
        return false;
    const char *bar = std::strchr(raw_key, '|');
    if (!bar || bar == raw_key)
        return false;
    type_out.assign(raw_key, static_cast<size_t>(bar - raw_key));
    origin_out.clear();
    for (const char *p = bar + 1; *p; ++p) {
        if (*p != '_') {
            origin_out.push_back(*p);
            continue;
        }
        if (!p[1] || !p[2])
            return false;
        int hi = g_ascii_xdigit_value(p[1]);
        int lo = g_ascii_xdigit_value(p[2]);
        if (hi < 0 || lo < 0 || (hi == 0 && lo == 0))
            return false;
        origin_out.push_back(static_cast<char>((hi << 4) | lo));
        p += 2;
    }
    return !origin_out.empty();
}

gint get_permission_decision(const gchar *type, const gchar *origin) {
    if (!permission_decisions || !type || !origin)
        return -1;

    gchar *key = permission_key(type, origin);
    if (is_permission_expired(key)) {
        g_hash_table_remove(permission_decisions, key);
        permission_metadata.erase(key);
        g_free(key);
        save_settings();
        return -1;
    }
    gpointer value = nullptr;
    gboolean found = g_hash_table_lookup_extended(permission_decisions, key, nullptr, &value);
    g_free(key);
    return found ? (GPOINTER_TO_INT(value) ? 1 : 0) : -1;
}

void remember_permission_decision_ex(const gchar *type, const gchar *origin, gboolean allow, bool session_only) {
    if (!permission_decisions || !type || !origin)
        return;

    gchar *key = permission_key(type, origin);
    std::string key_str(key);
    g_hash_table_replace(permission_decisions, key, GINT_TO_POINTER(allow ? 1 : 0));
    permission_metadata[key_str] = PermMeta{g_get_real_time(), session_only || permission_expiry_hours == -1};
    save_settings();
}

void remember_permission_decision(const gchar *type, const gchar *origin, gboolean allow) {
    remember_permission_decision_ex(type, origin, allow, permission_expiry_hours == -1);
}

void settings_clear_permission_decision(const gchar *type, const gchar *origin) {
    if (!permission_decisions || !type || !origin)
        return;
    g_autofree gchar *key = permission_key(type, origin);
    g_hash_table_remove(permission_decisions, key);
    permission_metadata.erase(key);
    save_settings();
}

void settings_clear_all_permissions() {
    if (permission_decisions)
        g_hash_table_remove_all(permission_decisions);
    permission_metadata.clear();
    save_settings();
}

int settings_prune_expired_permissions(bool session_ending) {
    if (!permission_decisions)
        return 0;
    std::vector<std::string> to_remove;
    GHashTableIter iter;
    gpointer key = nullptr;
    g_hash_table_iter_init(&iter, permission_decisions);
    while (g_hash_table_iter_next(&iter, &key, nullptr)) {
        std::string k(static_cast<const char *>(key));
        auto it = permission_metadata.find(k);
        bool session_perm = (it != permission_metadata.end() && it->second.session_only) ||
                            (permission_expiry_hours == -1);
        if ((session_ending && session_perm) || is_permission_expired(k))
            to_remove.push_back(std::move(k));
    }
    for (const auto &k : to_remove) {
        g_hash_table_remove(permission_decisions, k.c_str());
        permission_metadata.erase(k);
    }
    if (!to_remove.empty() && settings && settings_file)
        save_settings();
    return static_cast<int>(to_remove.size());
}

std::vector<StoredPermission> settings_list_permissions() {
    std::vector<StoredPermission> out;
    if (!permission_decisions)
        return out;
    settings_prune_expired_permissions(false);
    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, permission_decisions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const char *k = static_cast<const char *>(key);
        StoredPermission sp;
        sp.key = k;
        if (!decode_permission_key_str(k, sp.type, sp.origin))
            continue;
        sp.allow = GPOINTER_TO_INT(value) != 0;
        auto it = permission_metadata.find(sp.key);
        if (it != permission_metadata.end()) {
            sp.updated_at_us = it->second.updated_at_us;
            sp.session_only = it->second.session_only;
        }
        out.push_back(std::move(sp));
    }
    std::sort(out.begin(), out.end(), [](const StoredPermission &a, const StoredPermission &b) {
        if (a.origin != b.origin)
            return a.origin < b.origin;
        return a.type < b.type;
    });
    return out;
}

bool settings_dark_mode() {
    return dark_mode;
}

void settings_set_dark_mode(bool enabled) {
    dark_mode = enabled;
}

const gchar *settings_theme_mode() {
    return theme_mode ? theme_mode : KITE_DEFAULT_THEME_MODE;
}

void settings_set_theme_mode(const gchar *mode) {
    g_free(theme_mode);
    theme_mode = g_strdup(theme_normalize_mode(mode));
}

const gchar *settings_accent_color() {
    return accent_color ? accent_color : KITE_DEFAULT_ACCENT;
}

void settings_set_accent_color(const gchar *accent) {
    g_free(accent_color);
    accent_color = g_strdup(theme_normalize_accent(accent));
}

const gchar *settings_ui_density() {
    return ui_density ? ui_density : KITE_DEFAULT_UI_DENSITY;
}

void settings_set_ui_density(const gchar *density) {
    g_free(ui_density);
    ui_density = g_strdup(theme_normalize_density(density));
}

bool settings_vertical_tabs() {
    return vertical_tabs;
}

void settings_set_vertical_tabs(bool enabled) {
    vertical_tabs = enabled;
}

bool settings_site_dark_mode_enabled(const gchar *host) {
    if (!dark_mode_exceptions || !host || !*host)
        return true;
    gchar *normalized = normalize_host(host);
    if (!normalized)
        return true;
    bool enabled = !g_hash_table_contains(dark_mode_exceptions, normalized);
    g_free(normalized);
    return enabled;
}

void settings_set_site_dark_mode_enabled(const gchar *host, bool enabled) {
    if (!dark_mode_exceptions)
        return;
    gchar *normalized = normalize_host(host);
    if (!normalized)
        return;
    if (enabled) {
        g_hash_table_remove(dark_mode_exceptions, normalized);
        g_free(normalized);
    } else {
        g_hash_table_add(dark_mode_exceptions, normalized);
    }
}

static gint compare_hosts(gconstpointer a, gconstpointer b);

gchar **settings_dark_mode_exception_hosts() {
    GPtrArray *hosts = g_ptr_array_new_with_free_func(g_free);
    if (dark_mode_exceptions) {
        GHashTableIter iter;
        gpointer key = nullptr;
        g_hash_table_iter_init(&iter, dark_mode_exceptions);
        while (g_hash_table_iter_next(&iter, &key, nullptr))
            g_ptr_array_add(hosts, g_strdup((const gchar *)key));
    }
    g_ptr_array_sort(hosts, compare_hosts);
    g_ptr_array_add(hosts, nullptr);
    return (gchar **)g_ptr_array_free(hosts, FALSE);
}

bool settings_toolbar_button_visible(const gchar *name) {
    if (!toolbar_visibility || !name || !*name)
        return true;
    gpointer value = nullptr;
    if (!g_hash_table_lookup_extended(toolbar_visibility, name, nullptr, &value))
        return true;
    return GPOINTER_TO_INT(value) != 0;
}

void settings_set_toolbar_button_visible(const gchar *name, bool visible) {
    if (!toolbar_visibility || !name || !*name)
        return;
    g_hash_table_replace(toolbar_visibility, g_strdup(name), GINT_TO_POINTER(visible ? 1 : 0));
}

const gchar *settings_homepage() {
    return homepage ? homepage : "kite://newtab";
}

void settings_set_homepage(const gchar *url) {
    if (!url || !*url)
        return;
    g_free(homepage);
    homepage = sanitize_homepage(url);
}

const gchar *settings_search_engine() {
    return search_engine ? search_engine : "google";
}

void settings_set_search_engine(const gchar *engine) {
    g_free(search_engine);
    search_engine = g_strdup(normalize_search_engine(engine));
}

bool settings_google_fallback() {
    return google_fallback;
}

void settings_set_google_fallback(bool enabled) {
    google_fallback = enabled;
}

bool settings_restore_session() {
    return restore_session;
}

void settings_set_restore_session(bool enabled) {
    restore_session = enabled;
}

const gchar *settings_download_directory() {
    return download_directory ? download_directory : "";
}

void settings_set_download_directory(const gchar *path) {
    if (!path || !*path)
        return;
    g_free(download_directory);
    download_directory = g_strdup(path);
}

double settings_site_zoom(const gchar *origin) {
    if (!site_zoom_levels || !origin || !*origin)
        return 1.0;
    std::string key = url_origin(origin);
    gpointer value = g_hash_table_lookup(site_zoom_levels, key.c_str());
    return value ? *(double *)value : 1.0;
}

void settings_set_site_zoom(const gchar *origin, double level) {
    if (!site_zoom_levels || !origin || !*origin)
        return;
    std::string key = url_origin(origin);
    if (key.empty())
        return;
    double *stored = g_new(double, 1);
    *stored = std::round(clamp_zoom(level) * 100.0) / 100.0;
    g_hash_table_replace(site_zoom_levels, g_strdup(key.c_str()), stored);
}

void settings_clear_site_zoom(const gchar *origin) {
    if (!site_zoom_levels || !origin || !*origin)
        return;
    std::string key = url_origin(origin);
    g_hash_table_remove(site_zoom_levels, key.c_str());
}

bool settings_block_ads() {
    return block_ads;
}

void settings_set_block_ads(bool enabled) {
    block_ads = enabled;
}

bool settings_site_adblock_enabled(const gchar *host) {
    if (!adblock_exceptions || !host || !*host)
        return true;
    gchar *normalized = normalize_host(host);
    if (!normalized)
        return true;
    bool enabled = !g_hash_table_contains(adblock_exceptions, normalized);
    g_free(normalized);
    return enabled;
}

void settings_set_site_adblock_enabled(const gchar *host, bool enabled) {
    if (!adblock_exceptions)
        return;
    gchar *normalized = normalize_host(host);
    if (!normalized)
        return;
    if (enabled) {
        g_hash_table_remove(adblock_exceptions, normalized);
        g_free(normalized);
    } else {
        g_hash_table_add(adblock_exceptions, normalized);
    }
}

static gint compare_hosts(gconstpointer a, gconstpointer b) {
    const gchar *left = *(const gchar *const *)a;
    const gchar *right = *(const gchar *const *)b;
    return g_strcmp0(left, right);
}

gchar **settings_adblock_exception_hosts() {
    GPtrArray *hosts = g_ptr_array_new_with_free_func(g_free);
    if (adblock_exceptions) {
        GHashTableIter iter;
        gpointer key = nullptr;
        g_hash_table_iter_init(&iter, adblock_exceptions);
        while (g_hash_table_iter_next(&iter, &key, nullptr))
            g_ptr_array_add(hosts, g_strdup((const gchar *)key));
    }
    g_ptr_array_sort(hosts, compare_hosts);
    g_ptr_array_add(hosts, nullptr);
    return (gchar **)g_ptr_array_free(hosts, FALSE);
}

bool settings_strip_tracking_params() {
    return strip_tracking_params_enabled;
}

void settings_set_strip_tracking_params(bool enabled) {
    strip_tracking_params_enabled = enabled;
}

bool settings_clear_on_exit() {
    return clear_on_exit;
}

void settings_set_clear_on_exit(bool enabled) {
    clear_on_exit = enabled;
}

const gchar *settings_sync_folder() {
    return sync_folder ? sync_folder : "";
}

void settings_set_sync_folder(const gchar *path) {
    g_free(sync_folder);
    sync_folder = g_strdup(path ? path : "");
}

bool settings_sync_on_startup() {
    return sync_on_startup;
}

void settings_set_sync_on_startup(bool enabled) {
    sync_on_startup = enabled;
}

bool sync_category(const char *name) {
    if (g_str_equal(name, "bookmarks")) return sync_bookmarks;
    if (g_str_equal(name, "pins")) return sync_pins;
    return sync_history;
}

void set_sync_category(const char *name, bool enabled) {
    if (g_str_equal(name, "bookmarks")) sync_bookmarks = enabled;
    else if (g_str_equal(name, "pins")) sync_pins = enabled;
    else if (g_str_equal(name, "history")) sync_history = enabled;
}

bool settings_sync_settings() {
    return sync_settings;
}

void settings_set_sync_settings(bool enabled) {
    sync_settings = enabled;
}

bool settings_newtab_clock() {
    return newtab_clock;
}

void settings_set_newtab_clock(bool enabled) {
    newtab_clock = enabled;
}

bool settings_newtab_weather() {
    return newtab_weather;
}

void settings_set_newtab_weather(bool enabled) {
    newtab_weather = enabled;
}

const gchar *settings_newtab_weather_city() {
    return newtab_weather_city ? newtab_weather_city : "";
}

void settings_set_newtab_weather_city(const gchar *city) {
    g_free(newtab_weather_city);
    gchar *trimmed = city ? g_strstrip(g_strdup(city)) : g_strdup("");
    newtab_weather_city = trimmed;
}

const gchar *settings_newtab_weather_units() {
    return newtab_weather_units ? newtab_weather_units : "celsius";
}

void settings_set_newtab_weather_units(const gchar *units) {
    g_free(newtab_weather_units);
    newtab_weather_units = g_strdup(normalize_weather_units(units));
}

const gchar *settings_newtab_background() {
    return newtab_background ? newtab_background : "";
}

void settings_set_newtab_background(const gchar *value) {
    g_free(newtab_background);
    gchar *trimmed = value ? g_strstrip(g_strdup(value)) : g_strdup("");
    newtab_background = trimmed;
}

int settings_newtab_bg_opacity() {
    return newtab_bg_opacity;
}

void settings_set_newtab_bg_opacity(int percent) {
    newtab_bg_opacity = CLAMP(percent, 0, 100);
}

int settings_newtab_bg_blur() {
    return newtab_bg_blur;
}

void settings_set_newtab_bg_blur(int px) {
    newtab_bg_blur = CLAMP(px, 0, 24);
}

const gchar *settings_newtab_greeting() {
    return newtab_greeting ? newtab_greeting : "";
}

void settings_set_newtab_greeting(const gchar *greeting) {
    g_free(newtab_greeting);
    newtab_greeting = greeting ? g_strstrip(g_strdup(greeting)) : g_strdup("");
}

bool settings_newtab_compact() {
    return newtab_compact;
}

void settings_set_newtab_compact(bool enabled) {
    newtab_compact = enabled;
}

std::vector<NewTabLink> settings_newtab_links() {
    return newtab_links;
}

void settings_set_newtab_links(const std::vector<NewTabLink> &links) {
    newtab_links.clear();
    for (const auto &link : links) {
        if (!kite_ini::is_safe_url_value(link.url.c_str()))
            continue;
        g_autofree gchar *trimmed_url = g_strstrip(g_strdup(link.url.c_str()));
        NewTabLink sanitized = link;
        sanitized.url = trimmed_url;
        newtab_links.push_back(std::move(sanitized));
        if ((int)newtab_links.size() >= KITE_MAX_NEWTAB_LINKS)
            break;
    }
}

bool settings_newtab_link_add(const gchar *title, const gchar *url) {
    if (!kite_ini::is_safe_url_value(url))
        return false;
    g_autofree gchar *trimmed_url = g_strstrip(g_strdup(url));
    for (const auto &link : newtab_links) {
        if (link.url == trimmed_url) {
            if (title && *title) {
                for (auto &existing : newtab_links) {
                    if (existing.url == trimmed_url) {
                        existing.title = title;
                        break;
                    }
                }
                return true;
            }
            return false;
        }
    }
    if ((int)newtab_links.size() >= KITE_MAX_NEWTAB_LINKS)
        return false;
    NewTabLink link;
    link.title = title ? title : "";
    link.url = trimmed_url;
    newtab_links.push_back(link);
    return true;
}

bool settings_newtab_link_remove(const gchar *url) {
    if (!url || !*url)
        return false;
    auto end = std::remove_if(newtab_links.begin(), newtab_links.end(),
                              [url](const NewTabLink &link) { return link.url == url; });
    bool removed = end != newtab_links.end();
    newtab_links.erase(end, newtab_links.end());
    return removed;
}

bool settings_newtab_links_reorder(const std::vector<std::string> &ordered_urls) {
    if (ordered_urls.empty() || newtab_links.size() < 2)
        return false;
    std::vector<NewTabLink> reordered;
    reordered.reserve(newtab_links.size());
    std::vector<bool> used(newtab_links.size(), false);
    for (const auto &url : ordered_urls) {
        for (size_t i = 0; i < newtab_links.size(); ++i) {
            if (!used[i] && newtab_links[i].url == url) {
                reordered.push_back(newtab_links[i]);
                used[i] = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < newtab_links.size(); ++i) {
        if (!used[i])
            reordered.push_back(newtab_links[i]);
    }
    bool changed = false;
    for (size_t i = 0; i < newtab_links.size(); ++i) {
        if (newtab_links[i].url != reordered[i].url) {
            changed = true;
            break;
        }
    }
    if (changed)
        newtab_links = std::move(reordered);
    return changed;
}

const gchar *settings_ai_provider() {
    return ai_provider ? ai_provider : KITE_DEFAULT_AI_PROVIDER;
}

void settings_set_ai_provider(const gchar *provider) {
    g_free(ai_provider);
    ai_provider = g_strdup(ai_normalize_provider(provider));
}

const gchar *settings_ai_endpoint() {
    return ai_endpoint ? ai_endpoint : KITE_DEFAULT_AI_ENDPOINT;
}

void settings_set_ai_endpoint(const gchar *endpoint) {
    g_free(ai_endpoint);
    ai_endpoint = sanitize_ai_endpoint(endpoint, settings_ai_provider());
}

const gchar *settings_ai_model() {
    return ai_model ? ai_model : KITE_DEFAULT_AI_MODEL;
}

void settings_set_ai_model(const gchar *model) {
    gchar *trimmed = model ? g_strstrip(g_strdup(model)) : g_strdup("");
    if (!*trimmed) {
        g_free(trimmed);
        AiProviderPreset preset = ai_provider_preset(settings_ai_provider());
        trimmed = g_strdup(preset.default_model);
    }
    g_free(ai_model);
    ai_model = trimmed;
}

const gchar *settings_ai_api_key() {
    return ai_api_key ? ai_api_key : "";
}

void settings_set_ai_api_key(const gchar *api_key) {
    free_secret_cstr(ai_api_key);
    ai_api_key = api_key ? g_strstrip(g_strdup(api_key)) : g_strdup("");
    if (*ai_api_key) {
        kite_register_active_secret(kAiApiKeySecretName, ai_api_key);
        kite_secret_store(kAiApiKeySecretName, ai_api_key);
    } else {
        kite_unregister_active_secret(kAiApiKeySecretName);
        kite_secret_clear(kAiApiKeySecretName);
        if (settings)
            g_key_file_remove_key(settings, "ai", "api_key", nullptr);
    }
}

const gchar *settings_ai_persona() {
    return ai_persona ? ai_persona : KITE_DEFAULT_AI_PERSONA;
}

void settings_set_ai_persona(const gchar *persona) {
    g_free(ai_persona);
    ai_persona = g_strdup(ai_normalize_persona(persona));
}

const gchar *settings_ai_font_size() {
    return ai_font_size ? ai_font_size : KITE_DEFAULT_AI_FONT_SIZE;
}

void settings_set_ai_font_size(const gchar *font_size) {
    g_free(ai_font_size);
    ai_font_size = g_strdup(ai_normalize_font_size(font_size));
}

bool settings_lazy_restore() {
    return lazy_restore;
}

void settings_set_lazy_restore(bool enabled) {
    lazy_restore = enabled;
}

int settings_tab_sleep_minutes() {
    return tab_sleep_minutes;
}

void settings_set_tab_sleep_minutes(int minutes) {
    tab_sleep_minutes = tab_normalize_sleep_minutes(minutes);
}

bool settings_bookmark_bar() { return bookmark_bar; }
void settings_set_bookmark_bar(bool value) { bookmark_bar = value; }

void set_input_binding(const char *section, const char *action, const char *value) {
    g_key_file_set_string(settings, section, action, value);
}

bool https_only() {
    return https_only_enabled;
}

bool http_allowed(const std::string &host) {
    if (host.empty())
        return false;
    g_autofree gchar *norm = normalize_host(host.c_str());
    return settings && norm && g_key_file_get_boolean(settings, "http_exceptions", norm, nullptr);
}

void set_https_only(bool enabled) {
    https_only_enabled = enabled;
    if (settings)
        g_key_file_set_boolean(settings, "privacy", "https_only", enabled);
    save_settings();
}

void set_http_allowed(const std::string &host, bool enabled) {
    g_autofree gchar *norm = normalize_host(host.c_str());
    if (!norm || !settings)
        return;
    if (enabled)
        g_key_file_set_boolean(settings, "http_exceptions", norm, TRUE);
    else
        g_key_file_remove_key(settings, "http_exceptions", norm, nullptr);
    save_settings();
}

std::vector<std::string> http_exceptions() {
    std::vector<std::string> result;
    g_auto(GStrv) keys = g_key_file_get_keys(settings, "http_exceptions", nullptr, nullptr);
    for (int i = 0; keys && keys[i]; ++i)
        if (http_allowed(keys[i]))
            result.emplace_back(keys[i]);
    return result;
}

bool sync_encryption_enabled() {
    return settings && g_key_file_get_boolean(settings, "sync", "encrypted", nullptr);
}

void set_sync_encryption(bool enabled) {
    g_key_file_set_boolean(settings, "sync", "encrypted", enabled);
    save_settings();
}

void replace_http_exceptions(const std::vector<std::string> &hosts) {
    g_key_file_remove_group(settings, "http_exceptions", nullptr);
    for (const auto &host : hosts)
        g_key_file_set_boolean(settings, "http_exceptions", host.c_str(), TRUE);
    save_settings();
}

bool settings_onboarding_completed() {
    return onboarding_completed;
}

void settings_set_onboarding_completed(bool completed) {
    onboarding_completed = completed;
}

bool settings_reset_section(const char *section) {
    if (!section || !*section)
        return false;
    std::string sec(section);
    if (sec == "appearance") {
        dark_mode = false;
        settings_set_theme_mode(KITE_DEFAULT_THEME_MODE);
        settings_set_accent_color(KITE_DEFAULT_ACCENT);
        settings_set_ui_density(KITE_DEFAULT_UI_DENSITY);
        bookmark_bar = false;
        vertical_tabs = false;
        if (dark_mode_exceptions)
            g_hash_table_remove_all(dark_mode_exceptions);
        for (const char *btn_name : {"ai", "split", "extensions", "downloads", "tools", "dark", "reader"})
            settings_set_toolbar_button_visible(btn_name, true);
        return true;
    }
    if (sec == "search") {
        engines = default_engines;
        bangs = default_bangs;
        settings_set_search_engine("google");
        google_fallback = false;
        if (settings) {
            g_key_file_remove_group(settings, "engines", nullptr);
            g_key_file_remove_group(settings, "bangs", nullptr);
        }
        return true;
    }
    if (sec == "newtab") {
        newtab_clock = true;
        newtab_weather = false;
        settings_set_newtab_weather_city("");
        settings_set_newtab_weather_units("celsius");
        settings_set_newtab_background("");
        newtab_bg_opacity = 76;
        newtab_bg_blur = 0;
        settings_set_newtab_greeting("");
        newtab_compact = false;
        newtab_links.clear();
        return true;
    }
    if (sec == "ai") {
        settings_set_ai_provider(KITE_DEFAULT_AI_PROVIDER);
        settings_set_ai_endpoint(KITE_DEFAULT_AI_ENDPOINT);
        settings_set_ai_model(KITE_DEFAULT_AI_MODEL);
        settings_set_ai_api_key("");
        settings_set_ai_persona(KITE_DEFAULT_AI_PERSONA);
        settings_set_ai_font_size(KITE_DEFAULT_AI_FONT_SIZE);
        return true;
    }
    if (sec == "performance") {
        lazy_restore = true;
        tab_sleep_minutes = KITE_DEFAULT_TAB_SLEEP_MINUTES;
        return true;
    }
    if (sec == "privacy") {
        block_ads = true;
        strip_tracking_params_enabled = true;
        clear_on_exit = false;
        https_only_enabled = true;
        settings_set_tracking_protection_mode("standard");
        settings_set_permission_preset("balanced");
        permission_expiry_hours = 0;
        clear_exit_cfg = ClearOnExitConfig{};
        if (adblock_exceptions)
            g_hash_table_remove_all(adblock_exceptions);
        if (settings) {
            g_key_file_set_boolean(settings, "privacy", "https_only", TRUE);
            g_key_file_remove_group(settings, "http_exceptions", nullptr);
            g_key_file_remove_group(settings, "clear_exceptions", nullptr);
        }
        return true;
    }
    return false;
}

const gchar *settings_tracking_protection_mode() {
    return (tracking_protection_mode && *tracking_protection_mode) ? tracking_protection_mode : "standard";
}

void settings_set_tracking_protection_mode(const gchar *mode) {
    g_free(tracking_protection_mode);
    tracking_protection_mode = g_strdup((mode && g_ascii_strcasecmp(mode, "strict") == 0) ? "strict" : "standard");
}

const gchar *settings_permission_preset() {
    return (permission_preset && *permission_preset) ? permission_preset : "balanced";
}

void settings_set_permission_preset(const gchar *preset) {
    g_free(permission_preset);
    if (preset && g_ascii_strcasecmp(preset, "strict") == 0)
        permission_preset = g_strdup("strict");
    else if (preset && g_ascii_strcasecmp(preset, "permissive") == 0)
        permission_preset = g_strdup("permissive");
    else
        permission_preset = g_strdup("balanced");
}

int settings_permission_preset_decision(const char *preset, const char *type, bool is_https_origin) {
    if (!preset || !type)
        return -1;
    bool is_drm = (g_strcmp0(type, "drm") == 0 || g_strcmp0(type, "media-key-system") == 0);
    if (g_ascii_strcasecmp(preset, "strict") == 0) {
        if (g_strcmp0(type, "media") == 0 || g_strcmp0(type, "geolocation") == 0 ||
            g_strcmp0(type, "notifications") == 0 || g_strcmp0(type, "device-info") == 0 ||
            g_strcmp0(type, "xr") == 0 || g_strcmp0(type, "website-data") == 0 ||
            g_strcmp0(type, "pointer-lock") == 0 || g_strcmp0(type, "clipboard") == 0) {
            return 0;
        }
        return -1;
    }
    if (g_ascii_strcasecmp(preset, "balanced") == 0) {
        if (is_https_origin && (is_drm || g_strcmp0(type, "clipboard") == 0))
            return 1;
        return -1;
    }
    if (g_ascii_strcasecmp(preset, "permissive") == 0 && is_https_origin) {
        if (g_strcmp0(type, "notifications") == 0 || g_strcmp0(type, "clipboard") == 0 ||
            is_drm || g_strcmp0(type, "pointer-lock") == 0 || g_strcmp0(type, "device-info") == 0) {
            return 1;
        }
    }
    return -1;
}

int settings_permission_expiry_hours() {
    return permission_expiry_hours;
}

void settings_set_permission_expiry_hours(int hours) {
    permission_expiry_hours = (hours < 0) ? -1 : CLAMP(hours, 0, 8760);
}

ClearOnExitConfig settings_clear_on_exit_config() {
    return clear_exit_cfg;
}

void settings_set_clear_on_exit_config(const ClearOnExitConfig &cfg) {
    clear_exit_cfg = cfg;
}

std::vector<std::string> settings_clear_exception_hosts() {
    std::vector<std::string> out;
    if (!settings)
        return out;
    g_auto(GStrv) keys = g_key_file_get_keys(settings, "clear_exceptions", nullptr, nullptr);
    for (int i = 0; keys && keys[i]; ++i) {
        if (g_key_file_get_boolean(settings, "clear_exceptions", keys[i], nullptr))
            out.emplace_back(keys[i]);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool settings_is_clear_exception_host(const std::string &host) {
    g_autofree gchar *norm = normalize_host(host.c_str());
    return settings && norm && g_key_file_get_boolean(settings, "clear_exceptions", norm, nullptr);
}

void settings_set_clear_exception_host(const std::string &host, bool keep_data) {
    g_autofree gchar *norm = normalize_host(host.c_str());
    if (!norm || !settings)
        return;
    if (keep_data)
        g_key_file_set_boolean(settings, "clear_exceptions", norm, TRUE);
    else
        g_key_file_remove_key(settings, "clear_exceptions", norm, nullptr);
    save_settings();
}

bool settings_backup_enabled() {
    return backup_enabled;
}

void settings_set_backup_enabled(bool enabled) {
    backup_enabled = enabled;
}

const gchar *settings_backup_folder() {
    return backup_folder ? backup_folder : "";
}

void settings_set_backup_folder(const gchar *path) {
    g_free(backup_folder);
    backup_folder = path ? g_strstrip(g_strdup(path)) : g_strdup("");
}

int settings_backup_interval_hours() {
    return backup_interval_hours;
}

void settings_set_backup_interval_hours(int hours) {
    backup_interval_hours = (hours >= KITE_BACKUP_INTERVAL_WEEKLY_HOURS)
                                ? KITE_BACKUP_INTERVAL_WEEKLY_HOURS
                                : KITE_BACKUP_INTERVAL_DAILY_HOURS;
}

int settings_backup_retention() {
    return backup_retention;
}

void settings_set_backup_retention(int count) {
    backup_retention = CLAMP(count, KITE_BACKUP_MIN_RETENTION, KITE_BACKUP_MAX_RETENTION);
}

gint64 settings_backup_last_success_us() {
    return backup_last_success_us;
}

void settings_set_backup_last_success_us(gint64 utc_us) {
    backup_last_success_us = MAX(0, utc_us);
}

gint64 settings_backup_last_attempt_us() {
    return backup_last_attempt_us;
}

void settings_set_backup_last_attempt_us(gint64 utc_us) {
    backup_last_attempt_us = MAX(0, utc_us);
}

const gchar *settings_backup_last_status() {
    return backup_last_status ? backup_last_status : "";
}

void settings_set_backup_last_status(const gchar *status) {
    g_free(backup_last_status);
    std::string redacted = kite_redact_secrets(status ? status : "");
    backup_last_status = g_strdup(redacted.c_str());
}
