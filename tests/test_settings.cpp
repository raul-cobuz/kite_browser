#include "settings.h"

#include "history.h"
#include "secrets.h"
#include "url_utils.h"

#include <glib.h>
#include <glib/gstdio.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;

static void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

static void expect_str(const gchar *actual, const char *expected, const char *label) {
    if (g_strcmp0(actual, expected) != 0) {
        std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n", label, expected, actual ? actual : "(null)");
        failures++;
    }
}

static std::vector<std::string> g_mig_log;

static bool mig_v2a(GKeyFile *kf, std::string &) {
    g_mig_log.push_back("v2a");
    g_key_file_set_string(kf, "general", "homepage", "https://v2a.example");
    return true;
}

static bool mig_v2b(GKeyFile *kf, std::string &) {
    g_mig_log.push_back("v2b");
    g_key_file_set_string(kf, "general", "homepage", "https://v2b.example");
    return true;
}

static bool mig_v3_ok(GKeyFile *kf, std::string &) {
    g_mig_log.push_back("v3");
    g_key_file_set_boolean(kf, "appearance", "dark_mode", TRUE);
    return true;
}

static bool mig_v3_fail(GKeyFile *, std::string &err) {
    g_mig_log.push_back("v3_fail");
    err = "intentional failure";
    return false;
}

static bool mig_v4_should_not_run(GKeyFile *, std::string &) {
    g_mig_log.push_back("v4");
    return true;
}

static std::vector<std::string> list_dir_entries(const char *dir) {
    std::vector<std::string> entries;
    GDir *d = g_dir_open(dir, 0, nullptr);
    if (!d)
        return entries;
    while (const char *name = g_dir_read_name(d))
        entries.emplace_back(name);
    g_dir_close(d);
    return entries;
}

static void remove_corrupt_backups(const char *dir) {
    for (const auto &name : list_dir_entries(dir)) {
        if (name.find(".corrupt.") != std::string::npos) {
            g_autofree gchar *full = g_build_filename(dir, name.c_str(), nullptr);
            g_remove(full);
        }
    }
}

int main() {
    GError *error = nullptr;
    gchar *tmp = g_dir_make_tmp("kite-settings-XXXXXX", &error);
    if (!tmp) {
        std::fprintf(stderr, "Could not create temp dir: %s\n", error ? error->message : "unknown error");
        if (error)
            g_error_free(error);
        return 1;
    }
    g_setenv("XDG_CONFIG_HOME", tmp, TRUE);
    kite_secrets_reset_for_test();
    kite_secrets_use_mock_keyring_for_test(true);

    load_settings();
    check(!settings_dark_mode(), "dark mode defaults to off");
    check(get_permission_decision("media", "https://example.com:443") == -1, "unknown permission decision");
    expect_str(settings_homepage(), "kite://newtab", "homepage defaults to new tab");
    expect_str(settings_search_engine(), "google", "search engine defaults to Google");
    check(!settings_google_fallback(), "Google fallback defaults to off");
    std::string legacy_dir = std::string(tmp) + "/kite";
    g_mkdir_with_parents(legacy_dir.c_str(), 0700);
    check(g_file_set_contents((legacy_dir + "/settings.ini").c_str(),
                              "[search]\ngoogle_fallback=true\nengine=docs\n"
                              "[engines]\ndocs=https://docs.test/?q=%s&view=full\nbad=javascript:%s\n"
                              "[bangs]\nyt=\nlib=https://lib.test/%s\n", -1, nullptr),
          "legacy fallback default written");
    load_settings();
    check(!settings_google_fallback(), "a saved legacy default is not consent");
    check(search_url("a & b") == "https://docs.test/?q=a%20%26%20b&view=full", "custom search template");
    check(!search_engines().count("bad"), "unsafe search scheme ignored");
    check(resolve_url_input("!LIB c++") == "https://lib.test/c%2B%2B", "custom bang");
    check(!search_bangs().count("yt"), "disable default bang");
    set_site_content("disable_images", "images.test", false);
    load_settings();
    check(!site_content_enabled("disable_images", "images.test") &&
          site_content_enabled("disable_images", "other.test"), "site preferences persist by host");
    check(settings_restore_session(), "session restore defaults to on");
    check(settings_download_directory() && *settings_download_directory(), "download directory has a default");
    check(settings_site_zoom("https://example.com:443") == 1.0, "site zoom defaults to 100%");
    check(settings_block_ads(), "ad blocking defaults to on");
    check(settings_strip_tracking_params(), "tracking parameter removal defaults to on");
    check(!settings_clear_on_exit(), "clear on exit defaults to off");
    check(settings_site_adblock_enabled("example.com"), "site ad blocking defaults to on");
    check(settings_newtab_clock(), "start-page clock defaults to on");
    check(!settings_newtab_weather(), "weather widget defaults to off");
    check(!settings_newtab_compact(), "start page defaults to expanded layout");
    expect_str(settings_newtab_background(), "", "start page has no background by default");
    expect_str(settings_newtab_weather_units(), "celsius", "weather units default to Celsius");
    check(settings_newtab_links().empty(), "custom quick links start empty");
    expect_str(settings_ai_provider(), "groq", "AI provider defaults to Groq");
    expect_str(settings_ai_endpoint(), "https://api.groq.com/openai/v1/chat/completions",
               "AI endpoint defaults to Groq");
    expect_str(settings_ai_model(), "openai/gpt-oss-20b", "AI model defaults to openai/gpt-oss-20b");
    expect_str(settings_ai_api_key(), "", "AI API key defaults to empty");
    expect_str(settings_ai_persona(), "concise", "AI persona defaults to concise");
    expect_str(settings_ai_font_size(), "medium", "AI font size defaults to medium");
    expect_str(settings_theme_mode(), "light", "theme mode defaults to light");
    expect_str(settings_accent_color(), "blue", "accent color defaults to blue");
    expect_str(settings_ui_density(), "comfortable", "UI density defaults to comfortable");
    check(!settings_vertical_tabs(), "vertical tabs default to off");
    check(settings_site_dark_mode_enabled("example.com"), "site dark mode defaults to on");
    check(settings_toolbar_button_visible("ai"), "toolbar buttons default to visible");
    check(settings_newtab_bg_opacity() == 76, "newtab bg opacity defaults to 76");
    check(settings_newtab_bg_blur() == 0, "newtab bg blur defaults to 0");
    expect_str(settings_newtab_greeting(), "", "newtab greeting defaults to empty");
    check(settings_lazy_restore(), "lazy session restore defaults to on");
    check(settings_tab_sleep_minutes() == 30, "tab sleep timeout defaults to 30 minutes");

    settings_set_dark_mode(true);
    remember_permission_decision("media", "https://example.com:443", TRUE);
    remember_permission_decision("geolocation", "fe80::1%eth0", FALSE);

    check(get_permission_decision("media", "https://example.com:443") == 1, "allow decision in memory");
    check(get_permission_decision("media", "http://example.com:80") == -1, "scheme and port isolate decisions");
    check(get_permission_decision("geolocation", "fe80::1%eth0") == 0, "deny decision in memory");

    gchar *key = permission_key("media", "https://example.com:443");
    expect_str(key, "media|https:_2F_2Fexample.com:443", "origin key keeps scheme and port");
    g_free(key);

    key = permission_key("geolocation", "fe80::1%eth0");
    expect_str(key, "geolocation|fe80::1_25eth0", "percent in origin is escaped");
    g_free(key);

    key = permission_key("notifications", "local files");
    expect_str(key, "notifications|local_20files", "space in origin is escaped");
    g_free(key);

    key = permission_key("clipboard", "a_b");
    expect_str(key, "clipboard|a_5Fb", "underscore in origin is escaped");
    g_free(key);

    settings_set_homepage("https://example.org");
    settings_set_search_engine("not-a-search-engine");
    expect_str(settings_search_engine(), "google", "unknown search engine falls back to Google");
    settings_set_search_engine("brave");
    settings_set_google_fallback(true);
    check(settings_google_fallback(), "Google fallback enabled in memory");
    settings_set_restore_session(false);
    settings_set_download_directory("/tmp/kite-downloads");
    gchar *db_path = g_build_filename(tmp, "history.db", nullptr);
    check(history_init(db_path), "history opens for zoom cleanup");
    const gint64 now = g_get_real_time();
    constexpr gint64 day = 24LL * 60 * 60 * G_USEC_PER_SEC;
    history_import_entry("https://example.com:443/article", "", now - 89 * day, 1);
    history_import_entry("https://a_b.test/page", "", now, 1);
    history_import_entry("https://stale.test/old-page", "", now - 91 * day, 1);
    settings_set_site_zoom("https://example.com:443", 1.15);
    settings_set_site_zoom("https://example.com", 1.25);
    settings_set_site_zoom("https://example.com:8080", 1.5);
    settings_set_site_zoom("https://a_b.test:443", 2.0);
    settings_set_site_zoom("https://stale.test", 1.75);
    check(settings_site_zoom("https://example.com:443") == 1.25, "default port shares the site zoom key");
    check(settings_site_zoom("https://example.com:8080") == 1.5, "non-default port keeps its own zoom");

    settings_set_block_ads(false);
    settings_set_strip_tracking_params(false);
    settings_set_clear_on_exit(true);
    settings_set_site_adblock_enabled("Example.COM", false);
    settings_set_site_adblock_enabled("news.test", false);
    check(!settings_block_ads(), "ad blocking disabled in memory");
    check(!settings_strip_tracking_params(), "tracking removal disabled in memory");
    check(settings_clear_on_exit(), "clear on exit enabled in memory");
    check(!settings_site_adblock_enabled("example.com"), "host exception disables site blocking");
    check(!settings_site_adblock_enabled("EXAMPLE.com"), "host exception lookup is case-insensitive");
    check(settings_site_adblock_enabled("other.test"), "other sites keep blocking");

    settings_set_newtab_clock(false);
    settings_set_newtab_weather(true);
    settings_set_newtab_weather_city("  Lisbon  ");
    settings_set_newtab_weather_units("fahrenheit");
    settings_set_newtab_background("file:///tmp/kite wallpaper.png");
    settings_set_newtab_compact(true);
    check(!settings_newtab_clock(), "start-page clock disabled in memory");
    check(settings_newtab_weather(), "weather widget enabled in memory");
    expect_str(settings_newtab_weather_city(), "Lisbon", "weather city is trimmed");
    expect_str(settings_newtab_weather_units(), "fahrenheit", "weather units normalized to Fahrenheit");
    expect_str(settings_newtab_background(), "file:///tmp/kite wallpaper.png", "background stored in memory");
    check(settings_newtab_compact(), "compact layout enabled in memory");
    check(settings_newtab_link_add("Docs", "https://example.com/docs"), "custom quick link added");
    check(settings_newtab_link_add("", "https://news.test"), "untitled custom quick link added");
    check(!settings_newtab_link_add("", "https://example.com/docs"), "duplicate quick link rejected");
    check(settings_newtab_link_add("Documentation", "https://example.com/docs"),
          "duplicate quick link title updated");
    check(!settings_newtab_link_remove("https://missing.test"), "missing quick link not removed");
    std::vector<NewTabLink> newtab_links = settings_newtab_links();
    check(newtab_links.size() == 2, "two custom quick links stored");
    if (newtab_links.size() == 2) {
        expect_str(newtab_links[0].title.c_str(), "Documentation", "quick link title updated");
        expect_str(newtab_links[0].url.c_str(), "https://example.com/docs", "quick link URL retained");
        expect_str(newtab_links[1].url.c_str(), "https://news.test", "second quick link retained");
    }
    gchar **exceptions = settings_adblock_exception_hosts();
    check(g_strv_length(exceptions) == 2, "two ad-block exceptions listed");
    expect_str(exceptions[0], "example.com", "exceptions are normalized and sorted");
    expect_str(exceptions[1], "news.test", "second exception listed");
    g_strfreev(exceptions);

    settings_set_ai_provider("unknown-provider");
    expect_str(settings_ai_provider(), "groq", "unknown AI provider falls back to Groq");
    settings_set_ai_provider("Groq");
    expect_str(settings_ai_provider(), "groq", "AI provider normalized case-insensitively");
    settings_set_ai_endpoint("  https://api.groq.com/openai/v1/chat/completions  ");
    settings_set_ai_model("  llama-3.3-70b-versatile  ");
    settings_set_ai_api_key("  gsk_test_key_123  ");
    expect_str(settings_ai_endpoint(), "https://api.groq.com/openai/v1/chat/completions", "AI endpoint is trimmed");
    expect_str(settings_ai_model(), "llama-3.3-70b-versatile", "AI model is trimmed");
    expect_str(settings_ai_api_key(), "gsk_test_key_123", "AI API key is trimmed");
    settings_set_lazy_restore(false);
    settings_set_tab_sleep_minutes(15);
    settings_set_theme_mode("system");
    settings_set_accent_color("violet");
    settings_set_ui_density("compact");
    settings_set_vertical_tabs(true);
    settings_set_site_dark_mode_enabled("Bright.Example", false);
    settings_set_toolbar_button_visible("tools", false);
    settings_set_newtab_bg_opacity(50);
    settings_set_newtab_bg_blur(12);
    settings_set_newtab_greeting("  Hello Raul  ");
    settings_set_ai_persona("developer");
    settings_set_ai_font_size("large");
    check(!settings_site_dark_mode_enabled("bright.example"), "site dark mode exception stored case-insensitively");
    check(!settings_toolbar_button_visible("tools"), "toolbar button hidden in memory");
    expect_str(settings_newtab_greeting(), "Hello Raul", "newtab greeting trimmed");
    check(settings_newtab_links_reorder({"https://news.test", "https://example.com/docs"}),
          "quick links reordered");
    check(settings_newtab_links()[0].url == "https://news.test", "reordered quick link moved first");
    check(settings_newtab_links_reorder({"https://example.com/docs", "https://news.test"}),
          "quick links reordered back");
    check(!settings_lazy_restore(), "lazy session restore updated in memory");
    check(settings_tab_sleep_minutes() == 15, "tab sleep timeout updated in memory");

    save_settings();

    gchar *settings_path = g_build_filename(tmp, "kite", "settings.ini", NULL);
    check(g_file_test(settings_path, G_FILE_TEST_IS_REGULAR), "settings file written");

    GKeyFile *file = g_key_file_new();
    check(g_key_file_load_from_file(file, settings_path, G_KEY_FILE_NONE, nullptr), "settings file loads");
    check(g_key_file_get_boolean(file, "appearance", "dark_mode", nullptr), "dark mode persisted");

    gchar *value = g_key_file_get_string(file, "permissions", "media|https:_2F_2Fexample.com:443", nullptr);
    expect_str(value, "allow", "allow persisted");
    g_free(value);

    value = g_key_file_get_string(file, "permissions", "geolocation|fe80::1_25eth0", nullptr);
    expect_str(value, "deny", "deny persisted under escaped key");
    g_free(value);

    value = g_key_file_get_string(file, "general", "homepage", nullptr);
    expect_str(value, "https://example.org", "homepage persisted");
    g_free(value);
    value = g_key_file_get_string(file, "search", "engine", nullptr);
    expect_str(value, "brave", "search engine persisted");
    g_free(value);
    check(g_key_file_get_boolean(file, "search", "google_fallback", nullptr), "fallback preference persisted");
    check(!g_key_file_get_boolean(file, "session", "restore", nullptr), "session restore persisted");
    value = g_key_file_get_string(file, "downloads", "directory", nullptr);
    expect_str(value, "/tmp/kite-downloads", "download directory persisted");
    g_free(value);
    check(!g_key_file_has_key(file, "downloads", "ask", nullptr), "obsolete ask flag is removed");
    check(!g_key_file_get_boolean(file, "privacy", "block_ads", nullptr), "ad blocking persisted");
    check(!g_key_file_get_boolean(file, "privacy", "strip_tracking_params", nullptr),
          "tracking removal persisted");
    check(g_key_file_get_boolean(file, "privacy", "clear_on_exit", nullptr), "clear on exit persisted");
    value = g_key_file_get_string(file, "privacy", "adblock_exceptions", nullptr);
    expect_str(value, "example.com;news.test", "ad-block exceptions persisted");
    g_free(value);
    check(!g_key_file_get_boolean(file, "newtab", "clock", nullptr), "start-page clock persisted");
    check(g_key_file_get_boolean(file, "newtab", "weather", nullptr), "weather widget persisted");
    value = g_key_file_get_string(file, "newtab", "weather_city", nullptr);
    expect_str(value, "Lisbon", "weather city persisted");
    g_free(value);
    value = g_key_file_get_string(file, "newtab", "weather_units", nullptr);
    expect_str(value, "fahrenheit", "weather units persisted");
    g_free(value);
    value = g_key_file_get_string(file, "newtab", "background", nullptr);
    expect_str(value, "file:///tmp/kite wallpaper.png", "start-page background persisted");
    g_free(value);
    check(g_key_file_get_boolean(file, "newtab", "compact", nullptr), "compact layout persisted");
    check(g_key_file_get_integer(file, "newtab", "link_count", nullptr) == 2, "quick link count persisted");
    value = g_key_file_get_string(file, "newtab", "link0_title", nullptr);
    expect_str(value, "Documentation", "quick link title persisted");
    g_free(value);
    value = g_key_file_get_string(file, "newtab", "link0_url", nullptr);
    expect_str(value, "https://example.com/docs", "quick link URL persisted");
    g_free(value);
    value = g_key_file_get_string(file, "ai", "provider", nullptr);
    expect_str(value, "groq", "AI provider persisted");
    g_free(value);
    value = g_key_file_get_string(file, "ai", "endpoint", nullptr);
    expect_str(value, "https://api.groq.com/openai/v1/chat/completions", "AI endpoint persisted");
    g_free(value);
    value = g_key_file_get_string(file, "ai", "model", nullptr);
    expect_str(value, "llama-3.3-70b-versatile", "AI model persisted");
    g_free(value);
    check(!g_key_file_has_key(file, "ai", "api_key", nullptr),
          "AI API key is absent from settings.ini on disk");
    check(!g_key_file_get_boolean(file, "performance", "lazy_restore", nullptr), "lazy restore persisted");
    check(g_key_file_get_integer(file, "performance", "tab_sleep_minutes", nullptr) == 15,
          "tab sleep minutes persisted");
    check(g_key_file_get_double(file, "zoom", "zoom|https:_2F_2Fexample.com", nullptr) == 1.25,
          "site zoom persisted");
    check(g_key_file_get_double(file, "zoom", "zoom|https:_2F_2Fa_5Fb.test", nullptr) == 2.0,
          "site zoom key escapes origin");
    check(!g_key_file_has_key(file, "zoom", "zoom|https:_2F_2Fexample.com:443", nullptr),
          "no duplicate default port key");
    check(!g_key_file_has_key(file, "zoom", "zoom|https:_2F_2Fstale.test", nullptr),
          "90-day cleanup drops stale zoom from disk");
    check(settings_site_zoom("https://stale.test") == 1.0, "stale zoom removed from memory");

    // Simulate a settings file written before origin normalization.
    g_key_file_remove_key(file, "zoom", "zoom|https:_2F_2Fexample.com", nullptr);
    g_key_file_set_double(file, "zoom", "zoom|https:_2F_2Fexample.com:443", 1.25);
    check(g_key_file_save_to_file(file, settings_path, nullptr), "write legacy zoom key");
    g_key_file_free(file);

    // Reload from disk into a fresh in-memory state.
    load_settings();
    check(settings_dark_mode(), "dark mode restored");
    check(get_permission_decision("media", "https://example.com:443") == 1, "allow restored");
    check(get_permission_decision("geolocation", "fe80::1%eth0") == 0, "deny restored");
    expect_str(settings_homepage(), "https://example.org", "homepage restored");
    expect_str(settings_search_engine(), "brave", "search engine restored");
    check(settings_google_fallback(), "fallback preference restored");
    check(!settings_restore_session(), "session restore restored");
    expect_str(settings_download_directory(), "/tmp/kite-downloads", "download directory restored");
    check(settings_site_zoom("https://example.com:443") == 1.25, "site zoom restored");
    check(settings_site_zoom("https://a_b.test:443") == 2.0, "escaped site zoom restored");
    check(!settings_block_ads(), "ad blocking restored");
    check(!settings_strip_tracking_params(), "tracking removal restored");
    check(settings_clear_on_exit(), "clear on exit restored");
    check(!settings_site_adblock_enabled("example.com"), "ad-block exception restored");
    check(!settings_newtab_clock(), "start-page clock restored");
    check(settings_newtab_weather(), "weather widget restored");
    expect_str(settings_newtab_weather_city(), "Lisbon", "weather city restored");
    expect_str(settings_newtab_weather_units(), "fahrenheit", "weather units restored");
    expect_str(settings_newtab_background(), "file:///tmp/kite wallpaper.png", "background restored");
    check(settings_newtab_compact(), "compact layout restored");
    newtab_links = settings_newtab_links();
    check(newtab_links.size() == 2, "quick links restored");
    if (newtab_links.size() == 2) {
        expect_str(newtab_links[0].title.c_str(), "Documentation", "quick link title restored");
        expect_str(newtab_links[1].url.c_str(), "https://news.test", "quick link URL restored");
    }
    exceptions = settings_adblock_exception_hosts();
    check(g_strv_length(exceptions) == 2, "restored exception count");
    g_strfreev(exceptions);
    expect_str(settings_ai_provider(), "groq", "AI provider restored");
    expect_str(settings_ai_endpoint(), "https://api.groq.com/openai/v1/chat/completions", "AI endpoint restored");
    expect_str(settings_ai_model(), "llama-3.3-70b-versatile", "AI model restored");
    expect_str(settings_ai_api_key(), "gsk_test_key_123", "AI API key restored");
    check(!settings_lazy_restore(), "lazy restore restored");
    check(settings_tab_sleep_minutes() == 15, "tab sleep minutes restored");
    expect_str(settings_theme_mode(), "system", "theme mode restored");
    expect_str(settings_accent_color(), "violet", "accent color restored");
    expect_str(settings_ui_density(), "compact", "UI density restored");
    check(settings_vertical_tabs(), "vertical tabs restored");
    check(!settings_site_dark_mode_enabled("bright.example"), "site dark mode exception restored");
    check(!settings_toolbar_button_visible("tools"), "toolbar button visibility restored");
    check(settings_newtab_bg_opacity() == 50, "newtab bg opacity restored");
    check(settings_newtab_bg_blur() == 12, "newtab bg blur restored");
    expect_str(settings_newtab_greeting(), "Hello Raul", "newtab greeting restored");
    expect_str(settings_ai_persona(), "developer", "AI persona restored");
    expect_str(settings_ai_font_size(), "large", "AI font size restored");
    settings_set_tab_sleep_minutes(-5);
    check(settings_tab_sleep_minutes() == 0, "negative sleep minutes normalized to 0");

    settings_set_ai_provider("ollama");
    settings_set_ai_endpoint("   ");
    settings_set_ai_model("");
    settings_set_ai_api_key("   ");
    expect_str(settings_ai_endpoint(), "http://localhost:11434/v1/chat/completions",
               "blank AI endpoint falls back to Ollama preset");
    expect_str(settings_ai_model(), "llama3.2", "blank AI model falls back to Ollama preset");
    expect_str(settings_ai_api_key(), "", "blank AI API key clears stored key");

    settings_set_ai_provider("groq");
    settings_set_ai_endpoint("");
    settings_set_ai_model("");
    expect_str(settings_ai_endpoint(), "https://api.groq.com/openai/v1/chat/completions",
               "blank AI endpoint falls back to Groq preset");
    expect_str(settings_ai_model(), "openai/gpt-oss-20b", "blank AI model falls back to Groq preset");

    settings_set_site_adblock_enabled("example.com", true);
    settings_set_site_adblock_enabled("news.test", true);
    save_settings();
    load_settings();
    exceptions = settings_adblock_exception_hosts();
    check(g_strv_length(exceptions) == 0, "enabling sites clears exceptions");
    g_strfreev(exceptions);
    file = g_key_file_new();
    g_key_file_load_from_file(file, settings_path, G_KEY_FILE_NONE, nullptr);
    check(!g_key_file_has_key(file, "privacy", "adblock_exceptions", nullptr),
          "empty exception list removes key");
    g_key_file_free(file);

    settings_clear_site_zoom("https://example.com:443");
    save_settings();
    load_settings();
    check(settings_site_zoom("https://example.com:443") == 1.0, "cleared site zoom defaults to 100%");

    std::vector<NewTabLink> many_links;
    for (int i = 0; i < KITE_MAX_NEWTAB_LINKS + 5; i++) {
        NewTabLink link;
        link.title = "Link " + std::to_string(i);
        link.url = "https://example.test/" + std::to_string(i);
        many_links.push_back(link);
    }
    settings_set_newtab_links(many_links);
    check((int)settings_newtab_links().size() == KITE_MAX_NEWTAB_LINKS, "quick links capped at the maximum");
    check(!settings_newtab_link_add("Overflow", "https://overflow.test"), "quick link limit enforced");
    check(settings_newtab_link_remove("https://example.test/0"), "quick link can be removed");
    check(settings_newtab_link_add("Overflow", "https://overflow.test"), "removed slot can be reused");

    // 1. Schema version persistence and legacy v0 upgrade
    check(settings_schema_version() == 2, "baseline settings schema version is 2");
    save_settings();
    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr), "saved settings readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 2,
              "save_settings persists schema_version=2");
    }

    // Legacy file without [meta] upgrades to v2 automatically and persists
    check(g_file_set_contents(settings_path, "[general]\nhomepage=https://legacy.test\n", -1, nullptr),
          "write legacy v0 settings");
    load_settings();
    expect_str(settings_homepage(), "https://legacy.test", "legacy settings loaded");
    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr), "upgraded settings readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 2,
              "legacy settings upgraded to schema_version=2 on disk");
    }

    // 2. Atomic write permissions & no leftover .tmp files
    {
        GStatBuf st;
        check(g_stat(settings_path, &st) == 0 && (st.st_mode & 0777) == 0600,
              "settings.ini has 0600 permissions");
        g_autofree gchar *dir = g_path_get_dirname(settings_path);
        bool has_tmp = false;
        for (const auto &entry : list_dir_entries(dir)) {
            if (entry.find(".tmp.") != std::string::npos)
                has_tmp = true;
        }
        check(!has_tmp, "no leftover .tmp files after settings write");
    }

    // 3. Multi-step ordered migrations (out-of-order registration + same-version tie-break)
    settings_reset_migrations_for_test();
    g_mig_log.clear();
    settings_register_migration(3, "v3", mig_v3_ok);
    settings_register_migration(2, "v2a", mig_v2a);
    settings_register_migration(2, "v2b", mig_v2b);
    check(settings_schema_version() == 3, "schema version reflects highest registered migration");
    check(g_file_set_contents(settings_path, "[appearance]\ndark_mode=false\n", -1, nullptr),
          "write v0 file for multi-step migration");
    load_settings();
    check(g_mig_log.size() == 3 && g_mig_log[0] == "v2a" && g_mig_log[1] == "v2b" && g_mig_log[2] == "v3",
          "migrations execute in ascending version and registration order");
    expect_str(settings_homepage(), "https://v2b.example", "v2b migration persisted after v2a");
    check(settings_dark_mode(), "v3 migration ran after v2");
    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr), "migrated file loads");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 3,
              "migrated file persisted schema_version=3");
    }

    // Failed migration stops further hooks and persists up to last succeeded version
    settings_reset_migrations_for_test();
    g_mig_log.clear();
    settings_register_migration(2, "v2a", mig_v2a);
    settings_register_migration(3, "v3_fail", mig_v3_fail);
    settings_register_migration(4, "v4", mig_v4_should_not_run);
    check(g_file_set_contents(settings_path, "[meta]\nschema_version=1\n[general]\nhomepage=https://before.test\n",
                              -1, nullptr),
          "write v1 file for failing migration test");
    load_settings();
    check(g_mig_log.size() == 2 && g_mig_log[0] == "v2a" && g_mig_log[1] == "v3_fail",
          "failed migration stops advancing before v4");
    expect_str(settings_homepage(), "https://v2a.example", "successful v2a migration kept");
    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr), "partial migration readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 2,
              "schema_version stopped at last succeeded migration (2)");
    }

    // Failing migration from current version without any prior success leaves file untouched
    g_mig_log.clear();
    settings_reset_migrations_for_test();
    settings_register_migration(3, "v3_fail", mig_v3_fail);
    check(g_file_set_contents(settings_path, "[meta]\nschema_version=2\n[general]\nhomepage=https://untouched.test\n",
                              -1, nullptr),
          "write v2 file for immediate failure");
    load_settings();
    check(g_mig_log.size() == 1 && g_mig_log[0] == "v3_fail", "failing v3 migration ran");
    expect_str(settings_homepage(), "https://untouched.test", "settings still loaded when migration fails");
    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr), "untouched file readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 2,
              "schema_version stayed 2 when no migration succeeded");
    }

    settings_reset_migrations_for_test();
    check(settings_schema_version() == 2, "reset restores built-in schema version 2");
    check(g_file_set_contents(settings_path, "[general]\nhomepage=https://reset-check.test\n", -1, nullptr),
          "write v0 file after reset");
    load_settings();
    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr), "reset upgraded file readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 2,
              "built-in v1/v2 migrations re-registered after reset");
    }

    // 4. Value validation & sanitization on load
    check(g_file_set_contents(
              settings_path,
              "[meta]\nschema_version=1\n"
              "[general]\nhomepage=javascript:alert(1)\n"
              "[ai]\nprovider=groq\nendpoint=file:///etc/passwd\n"
              "[newtab]\nbackground_opacity=250\nbackground_blur=-8\nlink_count=99\n"
              "link0_title=BadJS\nlink0_url=javascript:alert(1)\n"
              "link1_title=BadData\nlink1_url=data:text/html,hi\n"
              "link2_title=Good\nlink2_url=https://valid.test/\n"
              "[permissions]\n"
              "media|https:_2F_2Fa.test=allow\n"
              "media|https:_2F_2Fb.test=deny\n"
              "media|https:_2F_2Fc.test=maybe\n"
              "[performance]\ntab_sleep_minutes=-42\n"
              "[zoom]\n"
              "zoom|https:_2F_2Flow.test=0.05\n"
              "zoom|https:_2F_2Fhigh.test=9.9\n"
              "zoom|https:_2F_2Fnan.test=NaN\n"
              "zoom|https:_2F_2Finf.test=Inf\n",
              -1, nullptr),
          "write settings with invalid values");
    load_settings();
    expect_str(settings_homepage(), "kite://newtab", "javascript: homepage falls back to newtab");
    expect_str(settings_ai_endpoint(), "https://api.groq.com/openai/v1/chat/completions",
               "non-http(s) AI endpoint falls back to provider preset");
    check(settings_newtab_bg_opacity() == 100, "background_opacity clamped to 100");
    check(settings_newtab_bg_blur() == 0, "background_blur clamped to 0");
    {
        auto links = settings_newtab_links();
        check(links.size() == 1 && links[0].url == "https://valid.test/",
              "javascript:/data: quick links rejected");
    }
    check(get_permission_decision("media", "https://a.test") == 1, "valid allow permission accepted");
    check(get_permission_decision("media", "https://b.test") == 0, "valid deny permission accepted");
    check(get_permission_decision("media", "https://c.test") == -1, "invalid permission value ignored");
    check(settings_tab_sleep_minutes() == 0, "negative tab_sleep_minutes normalized to 0");
    check(settings_site_zoom("https://low.test") == 0.25, "low zoom clamped to 0.25");
    check(settings_site_zoom("https://high.test") == 5.0, "high zoom clamped to 5.0");
    check(settings_site_zoom("https://nan.test") == 1.0, "NaN zoom rejected to 1.0");
    check(settings_site_zoom("https://inf.test") == 1.0, "Inf zoom rejected to 1.0");

    // Also verify data: and control-char homepage + setter NaN/Inf zoom + setter unsafe quick-links
    check(g_file_set_contents(settings_path,
                              "[meta]\nschema_version=1\n"
                              "[general]\nhomepage=data:text/html,<script>1</script>\n",
                              -1, nullptr),
          "write data: homepage");
    load_settings();
    expect_str(settings_homepage(), "kite://newtab", "data: homepage falls back to newtab");
    check(g_file_set_contents(settings_path,
                              "[meta]\nschema_version=1\n"
                              "[general]\nhomepage=https://ok.test\\n\n",
                              -1, nullptr),
          "write control-char homepage");
    load_settings();
    expect_str(settings_homepage(), "kite://newtab", "control-char homepage falls back to newtab");
    settings_set_site_zoom("https://nan-setter.test", std::nan(""));
    settings_set_site_zoom("https://inf-setter.test", INFINITY);
    check(settings_site_zoom("https://nan-setter.test") == 1.0, "setter rejects NaN zoom");
    check(settings_site_zoom("https://inf-setter.test") == 1.0, "setter rejects Inf zoom");
    check(!settings_newtab_link_add("XSS", "javascript:alert(1)"), "setter rejects javascript: quick link");

    // 5. Corrupt / truncated file recovery
    g_autofree gchar *kite_config_dir = g_path_get_dirname(settings_path);
    remove_corrupt_backups(kite_config_dir);

    const char *truncated_payload = "[general\nhomepage=https://broken.test";
    check(g_file_set_contents(settings_path, truncated_payload, -1, nullptr), "write truncated settings.ini");
    load_settings();
    expect_str(settings_homepage(), "kite://newtab", "corrupt settings falls back to safe default homepage");
    check(!g_file_test(settings_path, G_FILE_TEST_EXISTS), "corrupt settings.ini moved to backup");
    {
        std::string backup_file;
        for (const auto &entry : list_dir_entries(kite_config_dir)) {
            if (entry.rfind("settings.ini.corrupt.", 0) == 0)
                backup_file = std::string(kite_config_dir) + "/" + entry;
        }
        check(!backup_file.empty(), "timestamped .corrupt backup created for truncated settings");
        if (!backup_file.empty()) {
            g_autofree gchar *preserved = nullptr;
            gsize len = 0;
            check(g_file_get_contents(backup_file.c_str(), &preserved, &len, nullptr), "backup readable");
            check(len == std::strlen(truncated_payload) &&
                  std::memcmp(preserved, truncated_payload, len) == 0,
                  "corrupt backup preserves original bytes untouched");
        }
    }
    remove_corrupt_backups(kite_config_dir);

    // Embedded NUL byte detection
    const char nul_payload[] = "[general]\nhomepage=https://a\0b.test\n";
    check(g_file_set_contents(settings_path, nul_payload, sizeof(nul_payload) - 1, nullptr),
          "write embedded NUL settings.ini");
    load_settings();
    expect_str(settings_homepage(), "kite://newtab", "NUL-corrupted settings falls back to defaults");
    {
        bool found_backup = false;
        for (const auto &entry : list_dir_entries(kite_config_dir)) {
            if (entry.rfind("settings.ini.corrupt.", 0) == 0)
                found_backup = true;
        }
        check(found_backup, "embedded NUL settings preserved in .corrupt backup");
    }
    remove_corrupt_backups(kite_config_dir);

    // Negative / non-integer schema_version treated as corrupt
    for (const char *bad_ver : {"-1", "abc", "1.5", ""}) {
        std::string content = std::string("[meta]\nschema_version=") + bad_ver +
                              "\n[general]\nhomepage=https://badver.test\n";
        check(g_file_set_contents(settings_path, content.c_str(), -1, nullptr), "write bad schema_version");
        load_settings();
        expect_str(settings_homepage(), "kite://newtab", "bad schema_version falls back to defaults");
        bool found_backup = false;
        for (const auto &entry : list_dir_entries(kite_config_dir)) {
            if (entry.rfind("settings.ini.corrupt.", 0) == 0)
                found_backup = true;
        }
        check(found_backup, "bad schema_version preserved in .corrupt backup");
        remove_corrupt_backups(kite_config_dir);
    }

    kite_secrets_reset_for_test();
    history_close();
    g_remove(db_path);
    g_free(db_path);
    g_remove(settings_path);
    gchar *kite_dir = g_path_get_dirname(settings_path);
    g_rmdir(kite_dir);
    g_rmdir(tmp);
    g_free(kite_dir);
    g_free(settings_path);
    g_free(tmp);

    if (failures) {
        std::fprintf(stderr, "%d settings test(s) failed\n", failures);
        return 1;
    }
    std::printf("settings tests passed\n");
    return 0;
}
