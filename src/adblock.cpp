#include "adblock.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>

#include <string>
#include <vector>

#include "adblock_rules.h"
#include "ini_store.h"
#include "profile.h"
#include "settings.h"
#include "youtube_adblock.h"

static WebKitUserContentManager *content_manager = nullptr;
static WebKitUserContentManager *private_content_manager = nullptr;
static WebKitUserContentFilterStore *filter_store = nullptr;
static WebKitUserContentFilter *base_filter = nullptr;
static WebKitUserContentFilter *exception_filter = nullptr;
static gboolean base_added = false;
static gboolean private_base_added = false;
static gboolean exception_added = false;
static gboolean private_exception_added = false;
static gboolean adblock_enabled = true;
static guint base_generation = 0;
static guint exception_generation = 0;
static guint exception_reload_id = 0;

static constexpr gsize kMaxFilterDownloadBytes = 8 * 1024 * 1024;

static TrackingProtectionLevel current_tp_level() {
    const gchar *mode = settings_tracking_protection_mode();
    return (mode && g_ascii_strcasecmp(mode, "strict") == 0)
               ? TrackingProtectionLevel::Strict
               : TrackingProtectionLevel::Standard;
}

static bool is_youtube_host(const std::string &host) {
    return host == "youtube.com" || g_str_has_suffix(host.c_str(), ".youtube.com") ||
           host == "youtube-nocookie.com" || g_str_has_suffix(host.c_str(), ".youtube-nocookie.com");
}

static bool youtube_adblocking_allowed() {
    if (!adblock_enabled)
        return false;

    gchar **hosts = settings_adblock_exception_hosts();
    bool allowed = true;
    for (gchar **host = hosts; host && *host; host++) {
        if (is_youtube_host(*host)) {
            allowed = false;
            break;
        }
    }
    g_strfreev(hosts);
    return allowed;
}

static void sync_youtube_adblock() {
    youtube_adblock_set_enabled(youtube_adblocking_allowed());
}

// Look for filters.json next to the binary, in ../share/kite/, CWD, ~/.config/kite/, or /usr/share/kite/
static gchar *find_filters_json_path() {
    gchar *exe_path = g_file_read_link("/proc/self/exe", NULL);
    if (exe_path) {
        gchar *exe_dir = g_path_get_dirname(exe_path);
        const gchar *rel_candidates[] = {"filters.json", "../share/kite/filters.json", nullptr};
        for (int i = 0; rel_candidates[i]; i++) {
            gchar *candidate = g_build_filename(exe_dir, rel_candidates[i], NULL);
            if (g_file_test(candidate, G_FILE_TEST_IS_REGULAR)) {
                g_free(exe_dir);
                g_free(exe_path);
                return candidate;
            }
            g_free(candidate);
        }
        g_free(exe_dir);
        g_free(exe_path);
    }

    if (g_file_test("filters.json", G_FILE_TEST_IS_REGULAR))
        return g_strdup("filters.json");

    gchar *config_path = g_build_filename(profile_config_dir(), "filters.json", nullptr);
    if (g_file_test(config_path, G_FILE_TEST_IS_REGULAR))
        return config_path;
    g_free(config_path);

    if (!profile_is_default()) {
        gchar *legacy_path = g_build_filename(g_get_user_config_dir(), "kite", "filters.json", nullptr);
        if (g_file_test(legacy_path, G_FILE_TEST_IS_REGULAR))
            return legacy_path;
        g_free(legacy_path);
    }

    if (g_file_test("/usr/share/kite/filters.json", G_FILE_TEST_IS_REGULAR))
        return g_strdup("/usr/share/kite/filters.json");

    return nullptr;
}

static void detach_base_filter() {
    if (base_filter) {
        if (base_added && content_manager)
            webkit_user_content_manager_remove_filter(content_manager, base_filter);
        if (private_base_added && private_content_manager)
            webkit_user_content_manager_remove_filter(private_content_manager, base_filter);
        webkit_user_content_filter_unref(base_filter);
        base_filter = nullptr;
    }
    base_added = FALSE;
    private_base_added = FALSE;
}

static void apply_base_filter() {
    if (!content_manager || !base_filter)
        return;

    if (adblock_enabled && !base_added) {
        webkit_user_content_manager_add_filter(content_manager, base_filter);
        base_added = TRUE;
        g_print("[Kite] Ad and tracker blocking enabled.\n");
    } else if (!adblock_enabled && base_added) {
        webkit_user_content_manager_remove_filter(content_manager, base_filter);
        base_added = FALSE;
        g_print("[Kite] Ad and tracker blocking disabled.\n");
    }

    if (private_content_manager) {
        if (adblock_enabled && !private_base_added) {
            webkit_user_content_manager_add_filter(private_content_manager, base_filter);
            private_base_added = TRUE;
        } else if (!adblock_enabled && private_base_added) {
            webkit_user_content_manager_remove_filter(private_content_manager, base_filter);
            private_base_added = FALSE;
        }
    }
}

static void remove_exception_filter() {
    if (exception_filter) {
        if (exception_added && content_manager)
            webkit_user_content_manager_remove_filter(content_manager, exception_filter);
        if (private_exception_added && private_content_manager)
            webkit_user_content_manager_remove_filter(private_content_manager, exception_filter);
        webkit_user_content_filter_unref(exception_filter);
        exception_filter = nullptr;
    }
    exception_added = false;
    private_exception_added = false;
}

static void on_exception_saved(GObject *source, GAsyncResult *res, gpointer user_data) {
    guint generation = GPOINTER_TO_UINT(user_data);
    GError *error = nullptr;
    WebKitUserContentFilter *filter =
        webkit_user_content_filter_store_save_finish(WEBKIT_USER_CONTENT_FILTER_STORE(source), res, &error);

    if (error) {
        g_printerr("[Kite] Could not compile site ad-block exceptions: %s\n", error->message);
        g_error_free(error);
    }

    if (generation != exception_generation || !adblock_enabled) {
        if (filter)
            webkit_user_content_filter_unref(filter);
        return;
    }

    remove_exception_filter();
    if (filter) {
        exception_filter = filter;
        webkit_user_content_manager_add_filter(content_manager, filter);
        exception_added = TRUE;
        if (private_content_manager) {
            webkit_user_content_manager_add_filter(private_content_manager, filter);
            private_exception_added = TRUE;
        }
        g_print("[Kite] Per-site ad-block exceptions applied.\n");
    }
}

static gboolean reload_exceptions(gpointer) {
    exception_reload_id = 0;
    gchar **hosts = settings_adblock_exception_hosts();
    std::vector<std::string> exceptions;
    for (gchar **host = hosts; host && *host; host++)
        exceptions.emplace_back(*host);
    g_strfreev(hosts);

    if (exceptions.empty()) {
        remove_exception_filter();
        return G_SOURCE_REMOVE;
    }

    std::string json = adblock_exception_rules_json(exceptions);
    GBytes *bytes = g_bytes_new(json.data(), json.size());
    g_debug("[Kite] Compiling %zu site ad-block exception(s).", exceptions.size());
    webkit_user_content_filter_store_save(filter_store, "kite_exceptions", bytes, nullptr, on_exception_saved,
                                          GUINT_TO_POINTER(exception_generation));
    g_bytes_unref(bytes);
    return G_SOURCE_REMOVE;
}

void adblock_reload_exceptions() {
    exception_generation++;
    sync_youtube_adblock();
    if (exception_reload_id) {
        g_source_remove(exception_reload_id);
        exception_reload_id = 0;
    }

    if (!adblock_enabled || !content_manager || !filter_store) {
        remove_exception_filter();
        return;
    }

    exception_reload_id = g_timeout_add(200, reload_exceptions, nullptr);
}

static void on_base_filter_saved(GObject *source, GAsyncResult *res, gpointer user_data) {
    guint generation = GPOINTER_TO_UINT(user_data);
    GError *error = nullptr;
    WebKitUserContentFilter *filter =
        webkit_user_content_filter_store_save_finish(WEBKIT_USER_CONTENT_FILTER_STORE(source), res, &error);

    if (error) {
        g_printerr("[Kite] Could not compile ad-block filters: %s\n", error->message);
        g_error_free(error);
        return;
    }
    if (generation != base_generation) {
        if (filter)
            webkit_user_content_filter_unref(filter);
        return;
    }

    detach_base_filter();
    base_filter = filter;
    apply_base_filter();
    if (adblock_enabled)
        adblock_reload_exceptions();
}

void adblock_set_enabled(bool enabled) {
    adblock_enabled = enabled;
    apply_base_filter();
    adblock_reload_exceptions();
}

WebKitUserContentManager *adblock_content_manager() {
    return content_manager;
}

WebKitUserContentManager *adblock_private_content_manager() {
    return private_content_manager;
}

void adblock_add_script_to_all(WebKitUserScript *script) {
    if (!script)
        return;
    if (content_manager)
        webkit_user_content_manager_add_script(content_manager, script);
    if (private_content_manager)
        webkit_user_content_manager_add_script(private_content_manager, script);
}

void adblock_remove_script_from_all(WebKitUserScript *script) {
    if (!script)
        return;
    if (content_manager)
        webkit_user_content_manager_remove_script(content_manager, script);
    if (private_content_manager)
        webkit_user_content_manager_remove_script(private_content_manager, script);
}

void adblock_reload_filters() {
    if (!filter_store)
        return;

    std::string base_json;
    g_autofree gchar *filters_path = find_filters_json_path();
    g_autofree gchar *rules_content = nullptr;
    gsize length = 0;
    if (filters_path && g_file_get_contents(filters_path, &rules_content, &length, nullptr) && rules_content)
        base_json.assign(rules_content, length);

    TrackingProtectionLevel level = current_tp_level();
    size_t rule_count = 0;
    std::string combined = filter_lists_build_combined_webkit_json(base_json, level, &rule_count);
    if (combined == "[]" && base_json.empty()) {
        g_printerr("[Kite] No ad-block or tracking-protection filters available.\n");
        return;
    }

    base_generation++;
    GBytes *bytes = g_bytes_new(combined.data(), combined.size());
    webkit_user_content_filter_store_save(filter_store, "kite_rules", bytes, nullptr, on_base_filter_saved,
                                          GUINT_TO_POINTER(base_generation));
    g_bytes_unref(bytes);
}

static bool fetch_filter_text(SoupSession *session, const std::string &url, std::string &out, std::string &err) {
    if (g_ascii_strncasecmp(url.c_str(), "file:///", 8) == 0) {
        g_autofree gchar *local = g_filename_from_uri(url.c_str(), nullptr, nullptr);
        g_autofree gchar *data = nullptr;
        gsize len = 0;
        g_autoptr(GError) ferr = nullptr;
        if (!local || !g_file_get_contents(local, &data, &len, &ferr)) {
            err = ferr && ferr->message ? ferr->message : "Could not read local filter file.";
            return false;
        }
        if (len > kMaxFilterDownloadBytes) {
            err = "Filter file exceeds 8 MB limit.";
            return false;
        }
        out.assign(data, len);
        return true;
    }

    g_autoptr(SoupMessage) msg = soup_message_new("GET", url.c_str());
    if (!msg) {
        err = "Invalid filter URL.";
        return false;
    }
    g_autoptr(GError) serr = nullptr;
    g_autoptr(GBytes) body = soup_session_send_and_read(session, msg, nullptr, &serr);
    guint status = soup_message_get_status(msg);
    if (!body || serr || status < 200 || status >= 300) {
        err = serr && serr->message ? serr->message : (status ? soup_status_get_phrase(status) : "Network error");
        return false;
    }
    gsize len = 0;
    const char *raw = static_cast<const char *>(g_bytes_get_data(body, &len));
    if (len > kMaxFilterDownloadBytes) {
        err = "Downloaded filter list exceeds 8 MB limit.";
        return false;
    }
    out.assign(raw ? raw : "", len);
    return true;
}

bool adblock_update_filters_sync(std::string &summary_out, std::string &error_out) {
    summary_out.clear();
    error_out.clear();

    auto lists = filter_lists_load();
    TrackingProtectionLevel level = current_tp_level();

    g_autoptr(SoupSession) session = soup_session_new();
    soup_session_set_timeout(session, 15);
    soup_session_set_user_agent(session, "KiteBrowser/" KITE_VERSION);

    size_t updated = 0;
    size_t failed = 0;
    for (const auto &list : lists) {
        if (!list.enabled)
            continue;
        std::string raw;
        std::string err;
        if (!fetch_filter_text(session, list.url, raw, err)) {
            filter_list_record_error(list.id, err);
            if (error_out.empty())
                error_out = list.name + ": " + err;
            ++failed;
            continue;
        }
        if (!filter_list_store_fetched_content(list.id, raw, level, err)) {
            if (error_out.empty())
                error_out = list.name + ": " + err;
            ++failed;
            continue;
        }
        ++updated;
    }

    // Also persist compiled built-in + custom snapshot in profile config dir so
    // fresh profiles work even without an external filters.json file.
    std::string base_json;
    g_autofree gchar *filters_path = find_filters_json_path();
    g_autofree gchar *rules_content = nullptr;
    gsize length = 0;
    if (filters_path && g_file_get_contents(filters_path, &rules_content, &length, nullptr) && rules_content)
        base_json.assign(rules_content, length);
    size_t total_rules = 0;
    std::string combined = filter_lists_build_combined_webkit_json(base_json, level, &total_rules);
    if (!profile_is_guest() && combined != "[]") {
        g_autofree gchar *dest = g_build_filename(profile_config_dir(), "filters.json", nullptr);
        // Only write profile filters.json if no repo/system filters.json was present.
        if (!filters_path) {
            std::string werr;
            kite_ini::atomic_write_file(dest, combined.data(), combined.size(), werr);
        }
    }
    filter_lists_note_global_update();
    adblock_reload_filters();

    std::string summary = "Active rules: " + std::to_string(total_rules) + " (" +
                          (level == TrackingProtectionLevel::Strict ? "Strict" : "Standard") + " mode)";
    if (!lists.empty()) {
        summary += " · " + std::to_string(updated) + " custom list(s) updated";
        if (failed > 0)
            summary += ", " + std::to_string(failed) + " failed";
    }
    summary_out = std::move(summary);
    return failed == 0;
}

void init_adblocker() {
    if (!content_manager)
        content_manager = webkit_user_content_manager_new();
    if (!private_content_manager)
        private_content_manager = webkit_user_content_manager_new();

    adblock_enabled = settings_block_ads();
    sync_youtube_adblock();

    gchar *filter_cache_dir = g_build_filename(profile_cache_dir(), "adblock", nullptr);
    g_mkdir_with_parents(filter_cache_dir, 0700);
    filter_store = webkit_user_content_filter_store_new(filter_cache_dir);
    g_free(filter_cache_dir);

    gchar *filters_path = find_filters_json_path();
    if (filters_path) {
        GStatBuf st{};
        gsize sz = (g_stat(filters_path, &st) == 0) ? static_cast<gsize>(st.st_size) : 0;
        g_print("[Kite] Loading %s (%lu bytes)...\n", filters_path, static_cast<unsigned long>(sz));
        g_free(filters_path);
    }
    adblock_reload_filters();
}
