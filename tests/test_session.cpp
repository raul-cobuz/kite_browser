#include "session.h"

#include <glib.h>
#include <glib/gstdio.h>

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

static std::vector<std::string> g_session_mig_log;

static bool session_mig_v2a(GKeyFile *kf, std::string &) {
    g_session_mig_log.push_back("v2a");
    g_key_file_set_string(kf, "session", "url0", "https://v2a.session.test/");
    return true;
}

static bool session_mig_v2b(GKeyFile *kf, std::string &) {
    g_session_mig_log.push_back("v2b");
    g_key_file_set_string(kf, "session", "url0", "https://v2b.session.test/");
    return true;
}

static bool session_mig_v3_ok(GKeyFile *kf, std::string &) {
    g_session_mig_log.push_back("v3");
    g_key_file_set_boolean(kf, "session", "pinned0", TRUE);
    return true;
}

static bool session_mig_fail(GKeyFile *, std::string &err) {
    g_session_mig_log.push_back("fail");
    err = "session migration failed";
    return false;
}

static bool session_mig_v4_skip(GKeyFile *, std::string &) {
    g_session_mig_log.push_back("v4");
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
    gchar *tmp = g_dir_make_tmp("kite-session-XXXXXX", &error);
    if (!tmp) {
        std::fprintf(stderr, "Could not create temp dir: %s\n", error ? error->message : "unknown error");
        if (error)
            g_error_free(error);
        return 1;
    }
    g_setenv("XDG_CONFIG_HOME", tmp, TRUE);
    session_clear();

    check(!session_begin(), "clean startup");
    SessionState state;
    check(!session_load(&state), "missing session is not loaded");

    SessionState saved;
    saved.urls = {"https://example.com/", "kite://newtab", "https://other.test/page"};
    saved.pinned = {true, false, true};
    saved.active_index = 2;
    session_save(saved);

    gchar *session_file = g_build_filename(tmp, "kite", "session.ini", NULL);
    check(g_file_test(session_file, G_FILE_TEST_IS_REGULAR), "session file written");

    check(session_begin(), "a saved checkpoint still detects an interrupted process");
    session_end();
    check(!session_begin(), "clean shutdown removes the marker");

    SessionState loaded;
    check(session_load(&loaded), "session loads");
    check(loaded.urls.size() == 3, "tab count restored");
    if (loaded.urls.size() == 3) {
        check(loaded.urls[0] == "https://example.com/", "first tab restored");
        check(loaded.urls[1] == "kite://newtab", "new tab page restored");
        check(loaded.urls[2] == "https://other.test/page", "third tab restored");
    }
    check(loaded.active_index == 2, "active tab restored");
    check(loaded.pinned.size() == 3, "pinned flags restored");
    if (loaded.pinned.size() == 3) {
        check(loaded.pinned[0], "first tab pinned flag restored");
        check(!loaded.pinned[1], "second tab unpinned flag restored");
        check(loaded.pinned[2], "third tab pinned flag restored");
    }

    saved.active_index = 99;
    session_save(saved);
    check(session_load(&loaded), "session reloads");
    check(loaded.active_index == 2, "active tab is clamped");
    check(loaded.pinned.size() == 3 && loaded.pinned[2], "pinned flags survive a resave");

    SessionState many;
    for (int i = 0; i < 120; i++)
        many.urls.push_back("https://example.test/tab" + std::to_string(i));
    many.pinned.assign(many.urls.size(), false);
    many.active_index = 119;
    session_save(many);
    SessionState many_loaded;
    check(session_load(&many_loaded), "large session loads");
    check(many_loaded.urls.size() == 120, "session does not drop tabs past 100");
    check(many_loaded.urls.back() == "https://example.test/tab119", "last large-session tab survives");
    check(many_loaded.active_index == 119, "large-session active tab survives");

    saved.urls.clear();
    session_save(saved);
    check(!g_file_test(session_file, G_FILE_TEST_EXISTS), "empty session removes file");
    check(!session_load(&loaded), "empty session is not loaded");

    SavedTabGroup group{"Research [A/B]", {}, 0, 2};
    group.tabs.urls = {"https://example.test/left;part", "kite://newtab", "https://example.test/right"};
    group.tabs.pinned = {true, false, false};
    group.tabs.active_index = 2;
    std::string group_error;
    check(save_tab_group(group, group_error), "save a named split tab group");
    SavedTabGroup single{"Reading", {}, -1, -1};
    single.tabs.urls = {"https://example.test/"};
    single.tabs.pinned = {false};
    check(save_tab_group(single, group_error), "save a second group without a split");
    check(!save_tab_group(group, group_error), "duplicate name cannot overwrite a group");

    auto groups = saved_tab_groups();
    check(groups.size() == 2, "both named groups survive session clear");
    if (groups.size() == 2) {
        check(groups[0].name == group.name && groups[0].tabs.urls == group.tabs.urls,
              "group name and URLs round trip");
        check(groups[0].tabs.pinned == group.tabs.pinned && groups[0].tabs.active_index == 2,
              "group pin and focus state round trip");
        check(groups[0].left_index == 0 && groups[0].right_index == 2, "split sides round trip");
        check(groups[1].left_index == -1 && groups[1].right_index == -1, "single-pane group round trips");
    }
    group.tabs.groups = {"Work", "", "Work"};
    check(session_save_windows({group, single}), "save two windows");
    auto windows = session_load_windows();
    check(windows.size() == 2, "restore both windows");
    if (windows.size() == 2) {
        check(windows[0].tabs.groups == group.tabs.groups && windows[0].tabs.pinned == group.tabs.pinned,
              "preserve live groups and pins");
        check(windows[0].left_index == 0 && windows[0].right_index == 2 &&
              windows[0].tabs.active_index == 2, "preserve split and focus");
        check(windows[1].tabs.urls == single.tabs.urls && windows[1].right_index == -1,
              "second window has independent tabs and layout");
    }
    check(session_save_windows({single}) && session_load_windows().size() == 1,
          "closed windows stay closed");

    group.right_index = 99;
    check(!save_tab_group(group, group_error), "invalid split index is rejected");
    g_autofree gchar *groups_file = g_build_filename(tmp, "kite", "tab-groups.ini", nullptr);
    GStatBuf file_stat;
    check(g_stat(groups_file, &file_stat) == 0 && (file_stat.st_mode & 0777) == 0600,
          "saved group file is private");
    g_remove(groups_file);

    // 1. Schema version persistence, permissions, and no leftover .tmp files
    check(session_schema_version() == 1, "baseline session schema version is 1");
    saved.urls = {"https://schema.test/"};
    saved.pinned = {false};
    saved.active_index = 0;
    check(session_save(saved), "save session with schema version");
    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, session_file, G_KEY_FILE_NONE, nullptr), "session file readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 1,
              "session_save writes schema_version=1");
        GStatBuf st;
        check(g_stat(session_file, &st) == 0 && (st.st_mode & 0777) == 0600,
              "session.ini has 0600 permissions");
        g_autofree gchar *dir = g_path_get_dirname(session_file);
        bool has_tmp = false;
        for (const auto &entry : list_dir_entries(dir)) {
            if (entry.find(".tmp.") != std::string::npos)
                has_tmp = true;
        }
        check(!has_tmp, "no leftover .tmp files after session write");
    }

    // Legacy session.ini without [meta] upgrades smoothly to v1
    check(g_file_set_contents(session_file,
                              "[session]\ncount=1\nactive=0\nleft=-1\nright=-1\n"
                              "url0=https://legacy-session.test/\npinned0=true\n",
                              -1, nullptr),
          "write legacy v0 session.ini");
    {
        auto restored = session_load_windows();
        check(restored.size() == 1 && restored[0].tabs.urls.size() == 1 &&
              restored[0].tabs.urls[0] == "https://legacy-session.test/",
              "legacy v0 session loads");
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, session_file, G_KEY_FILE_NONE, nullptr), "upgraded session readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 1,
              "legacy v0 session upgraded to schema_version=1");
    }

    // 2. Ordered multi-step session migrations and failed migration stop behavior
    session_reset_migrations_for_test();
    g_session_mig_log.clear();
    session_register_migration(3, "v3", session_mig_v3_ok);
    session_register_migration(2, "v2a", session_mig_v2a);
    session_register_migration(2, "v2b", session_mig_v2b);
    check(session_schema_version() == 3, "session schema version reflects max registered target");
    check(g_file_set_contents(session_file,
                              "[session]\ncount=1\nactive=0\nleft=-1\nright=-1\n"
                              "url0=https://initial.test/\npinned0=false\n",
                              -1, nullptr),
          "write v0 session for multi-step migration");
    {
        auto restored = session_load_windows();
        check(g_session_mig_log.size() == 3 && g_session_mig_log[0] == "v2a" &&
              g_session_mig_log[1] == "v2b" && g_session_mig_log[2] == "v3",
              "session migrations run in ascending version and registration order");
        check(restored.size() == 1 && restored[0].tabs.urls[0] == "https://v2b.session.test/" &&
              restored[0].tabs.pinned[0],
              "migrated session state loaded");
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, session_file, G_KEY_FILE_NONE, nullptr), "migrated session readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 3,
              "migrated session persisted schema_version=3");
    }

    session_reset_migrations_for_test();
    g_session_mig_log.clear();
    session_register_migration(2, "v2a", session_mig_v2a);
    session_register_migration(3, "fail", session_mig_fail);
    session_register_migration(4, "v4", session_mig_v4_skip);
    check(g_file_set_contents(session_file,
                              "[meta]\nschema_version=1\n"
                              "[session]\ncount=1\nactive=0\nleft=-1\nright=-1\n"
                              "url0=https://v1.test/\npinned0=false\n",
                              -1, nullptr),
          "write v1 session for partial failure test");
    {
        auto restored = session_load_windows();
        check(g_session_mig_log.size() == 2 && g_session_mig_log[0] == "v2a" &&
              g_session_mig_log[1] == "fail",
              "failed session migration stops before v4");
        check(restored.size() == 1 && restored[0].tabs.urls[0] == "https://v2a.session.test/",
              "partial session migration still loads cleanly");
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, session_file, G_KEY_FILE_NONE, nullptr), "partial session readable");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 2,
              "session schema_version stopped at last succeeded version (2)");
    }

    session_reset_migrations_for_test();
    check(session_schema_version() == 1, "session reset restores baseline schema version 1");

    // 3. Session field validation (unsafe URLs, invalid UTF-8, count, active/left/right bounds)
    check(g_file_set_contents(
              session_file,
              "[meta]\nschema_version=1\n"
              "[session]\n"
              "count=3\nactive=99\nleft=0\nright=2\n"
              "url0=https://safe-one.test/\npinned0=false\n"
              "url1=javascript:alert(1)\npinned1=false\n"
              "url2=https://safe-two.test/\npinned2=true\n"
              "[window-1]\n"
              "count=2\nactive=0\nleft=-1\nright=-1\n"
              "url0=data:text/html,xss\n"
              "url1=  \n"
              "[window-2]\n"
              "count=-2\nactive=0\nurl0=https://bad-count.test/\n"
              "[window-3]\n"
              "count=2\nactive=-5\nleft=abc\nright=1\n"
              "url0=https://ok1.test/\nurl1=https://ok2.test/\n",
              -1, nullptr),
          "write session with invalid URLs and bounds");
    {
        auto restored = session_load_windows();
        check(restored.size() == 2, "windows with no valid tabs or invalid count are dropped");
        if (restored.size() == 2) {
            check(restored[0].tabs.urls.size() == 2 &&
                  restored[0].tabs.urls[0] == "https://safe-one.test/" &&
                  restored[0].tabs.urls[1] == "https://safe-two.test/",
                  "javascript: tab filtered out while safe tabs kept");
            check(restored[0].tabs.active_index == 1, "active index clamped to remaining tabs");
            check(restored[0].left_index == -1 && restored[0].right_index == -1,
                  "split indices cleared when tab count mismatches");
            check(restored[1].tabs.active_index == 0, "negative active index clamped to 0");
            check(restored[1].left_index == -1 && restored[1].right_index == -1,
                  "non-integer left split index rejected");
        }
    }

    // Invalid UTF-8 URL rejected
    {
        std::string bad_utf8 = "[meta]\nschema_version=1\n[session]\ncount=2\nactive=0\nleft=-1\nright=-1\n"
                               "url0=https://valid.test/\nurl1=https://bad\xFF.test/\n";
        check(g_file_set_contents(session_file, bad_utf8.data(), (gssize)bad_utf8.size(), nullptr),
              "write session with invalid UTF-8 URL");
        auto restored = session_load_windows();
        check(restored.size() == 1 && restored[0].tabs.urls.size() == 1 &&
              restored[0].tabs.urls[0] == "https://valid.test/",
              "invalid UTF-8 URL rejected");
    }

    // 4. Corrupt / truncated session.ini recovery
    g_autofree gchar *kite_config_dir = g_path_get_dirname(session_file);
    remove_corrupt_backups(kite_config_dir);

    const char *truncated_session = "[session\ncount=1\nurl0=https://broken.test";
    check(g_file_set_contents(session_file, truncated_session, -1, nullptr), "write truncated session.ini");
    {
        auto restored = session_load_windows();
        check(restored.empty(), "corrupt session returns empty windows safely");
        check(!g_file_test(session_file, G_FILE_TEST_EXISTS), "corrupt session.ini moved to backup");
        std::string backup_file;
        for (const auto &entry : list_dir_entries(kite_config_dir)) {
            if (entry.rfind("session.ini.corrupt.", 0) == 0)
                backup_file = std::string(kite_config_dir) + "/" + entry;
        }
        check(!backup_file.empty(), "timestamped .corrupt backup created for session.ini");
        if (!backup_file.empty()) {
            g_autofree gchar *preserved = nullptr;
            gsize len = 0;
            check(g_file_get_contents(backup_file.c_str(), &preserved, &len, nullptr), "session backup readable");
            check(len == std::strlen(truncated_session) &&
                  std::memcmp(preserved, truncated_session, len) == 0,
                  "corrupt session backup preserves original bytes");
        }
    }
    remove_corrupt_backups(kite_config_dir);

    const char nul_session[] = "[session]\ncount=1\nurl0=https://a\0b.test/\n";
    check(g_file_set_contents(session_file, nul_session, sizeof(nul_session) - 1, nullptr),
          "write embedded NUL session.ini");
    check(session_load_windows().empty(), "NUL-corrupted session returns empty");
    {
        bool found_backup = false;
        for (const auto &entry : list_dir_entries(kite_config_dir)) {
            if (entry.rfind("session.ini.corrupt.", 0) == 0)
                found_backup = true;
        }
        check(found_backup, "embedded NUL session preserved in .corrupt backup");
    }
    remove_corrupt_backups(kite_config_dir);

    for (const char *bad_ver : {"-1", "bogus"}) {
        std::string content = std::string("[meta]\nschema_version=") + bad_ver +
                              "\n[session]\ncount=1\nurl0=https://badver.test/\n";
        check(g_file_set_contents(session_file, content.c_str(), -1, nullptr),
              "write session with bad schema_version");
        check(session_load_windows().empty(), "bad schema_version session returns empty");
        bool found_backup = false;
        for (const auto &entry : list_dir_entries(kite_config_dir)) {
            if (entry.rfind("session.ini.corrupt.", 0) == 0)
                found_backup = true;
        }
        check(found_backup, "bad schema_version session preserved in .corrupt backup");
        remove_corrupt_backups(kite_config_dir);
    }

    session_clear();
    session_end();
    g_free(session_file);
    gchar *kite_dir = g_build_filename(tmp, "kite", NULL);
    g_rmdir(kite_dir);
    g_free(kite_dir);
    g_rmdir(tmp);
    g_free(tmp);

    if (failures) {
        std::fprintf(stderr, "%d session test(s) failed\n", failures);
        return 1;
    }
    std::printf("session tests passed\n");
    return 0;
}
