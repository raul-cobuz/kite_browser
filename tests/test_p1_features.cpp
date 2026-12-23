#include <glib.h>
#include <glib/gstdio.h>
#include <sqlite3.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "bookmark_html.h"
#include "browser_importer.h"
#include "history.h"
#include "profile.h"
#include "reader_rules.h"
#include "secrets.h"
#include "session.h"
#include "settings.h"

namespace fs = std::filesystem;

static int failures = 0;

static void check(bool cond, const char *label) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        ++failures;
    }
}

static void create_synthetic_firefox(const fs::path &home) {
    fs::path pdir = home / ".mozilla/firefox/abc123.default-release";
    fs::create_directories(pdir);
    std::ofstream ini(home / ".mozilla/firefox/profiles.ini");
    ini << "[Profile0]\nName=default-release\nIsRelative=1\nPath=abc123.default-release\n";
    ini.close();

    sqlite3 *db = nullptr;
    check(sqlite3_open((pdir / "places.sqlite").c_str(), &db) == SQLITE_OK, "create synthetic firefox places.sqlite");
    const char *sql =
        "CREATE TABLE moz_places(id INTEGER PRIMARY KEY, url TEXT, title TEXT, visit_count INTEGER, hidden INTEGER, last_visit_date INTEGER);"
        "CREATE TABLE moz_bookmarks(id INTEGER PRIMARY KEY, type INTEGER, fk INTEGER, parent INTEGER, title TEXT);"
        "INSERT INTO moz_places VALUES(1, 'https://ff-bm.example/page', 'FF Bookmark', 3, 0, 1700000000000000);"
        "INSERT INTO moz_places VALUES(2, 'https://ff-hist.example/', 'FF History', 5, 0, 1700000010000000);"
        "INSERT INTO moz_places VALUES(3, 'about:config', 'Internal', 1, 0, 1700000020000000);"
        "INSERT INTO moz_bookmarks VALUES(2, 2, NULL, 1, 'Firefox Folder');"
        "INSERT INTO moz_bookmarks VALUES(3, 1, 1, 2, 'FF Bookmark');";
    check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK, "populate firefox places.sqlite");
    sqlite3_close(db);
}

static void create_synthetic_chromium(const fs::path &home) {
    fs::path pdir = home / ".config/chromium/Default";
    fs::create_directories(pdir);
    std::ofstream bm(pdir / "Bookmarks");
    bm << R"JSON({
      "roots": {
        "bookmark_bar": {
          "type": "folder",
          "name": "Bookmarks bar",
          "children": [
            {"type": "url", "name": "Chrome Site", "url": "https://chrome-bm.example/"},
            {"type": "url", "name": "Bad Scheme", "url": "javascript:alert(1)"}
          ]
        }
      }
    })JSON";
    bm.close();

    sqlite3 *db = nullptr;
    check(sqlite3_open((pdir / "History").c_str(), &db) == SQLITE_OK, "create synthetic chromium History");
    const char *sql =
        "CREATE TABLE urls(id INTEGER PRIMARY KEY, url TEXT, title TEXT, visit_count INTEGER, last_visit_time INTEGER);"
        "INSERT INTO urls VALUES(1, 'https://chrome-hist.example/', 'Chrome Hist', 4, 13344473600000000);";
    check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK, "populate chromium History");
    sqlite3_close(db);
}

int main() {
    g_autofree gchar *tmp = g_dir_make_tmp("kite-p1-test-XXXXXX", nullptr);
    check(tmp != nullptr, "create temp dir");
    g_setenv("XDG_CONFIG_HOME", tmp, TRUE);
    g_setenv("XDG_DATA_HOME", tmp, TRUE);
    g_setenv("XDG_CACHE_HOME", tmp, TRUE);

    kite_secrets_use_mock_keyring_for_test(true);
    check(profile_init(), "profile_init");
    load_settings();
    check(history_init(), "history_init");

    // 1. Closed tabs & windows persistence
    session_clear_closed_history();
    session_record_closed_tab("https://closed1.example/", "Closed One");
    session_record_closed_tab("https://closed2.example/", "Closed Two");
    auto ctabs = session_closed_tabs();
    check(ctabs.size() == 2 && ctabs[0].url == "https://closed2.example/", "closed tabs LIFO persisted");
    ClosedTabEntry popped_tab;
    check(session_pop_closed_tab(0, popped_tab) && popped_tab.url == "https://closed2.example/", "pop closed tab");

    SavedTabGroup win;
    win.tabs.urls = {"https://w1.example/", "https://w2.example/"};
    win.tabs.pinned = {true, false};
    win.tabs.active_index = 1;
    session_record_closed_window(win);
    auto cwins = session_closed_windows();
    check(cwins.size() == 1 && cwins[0].window.tabs.urls.size() == 2, "closed window persisted");
    ClosedWindowEntry popped_win;
    check(session_pop_closed_window(0, popped_win) && popped_win.window.tabs.active_index == 1, "pop closed window");

    // 2. Persistent downloads store
    DownloadRecord d1;
    d1.filename = "archive.tar.gz";
    d1.url = "https://files.example/archive.tar.gz";
    d1.destination = std::string(tmp) + "/archive.tar.gz";
    d1.total_bytes = 2048;
    d1.state = "in_progress";
    gint64 id1 = download_db_insert(d1);
    check(id1 > 0, "download_db_insert");
    download_db_mark_interrupted_on_startup();
    DownloadRecord loaded_d1;
    check(download_db_get(id1, loaded_d1) && loaded_d1.state == "paused", "interrupted download marked paused");
    loaded_d1.state = "completed";
    loaded_d1.received_bytes = 2048;
    check(download_db_update(loaded_d1), "download_db_update");
    check(download_db_list("archive").size() == 1, "download_db_list search");
    download_db_clear_finished();
    check(download_db_list().empty(), "download_db_clear_finished");

    // 3. History & bookmarks filtering, bulk ops, duplicates, folders, export report
    gint64 now = g_get_real_time();
    history_import_entry("https://dup.example/", "Dup A", now - 1000, 1);
    history_import_entry("https://DUP.example", "Dup B", now, 2);
    history_import_entry("https://old.example/", "Old", now - 10LL * 86400 * G_USEC_PER_SEC, 1);
    check(history_query("dup", 0, 0).size() == 2, "history_query text search");
    check(history_query("", now - 86400LL * G_USEC_PER_SEC, now + 1000).size() == 2, "history_query date range");
    auto hdup = history_preview_duplicates();
    check(hdup.duplicate_entries == 1, "history_preview_duplicates detects canonical duplicate");
    check(history_deduplicate() == 1, "history_deduplicate removes 1 duplicate");
    check(history_delete_urls({"https://old.example/"}) == 1, "history_delete_urls bulk delete");

    gint64 f_parent = bookmark_folder_create(0, "Work");
    gint64 f_child = bookmark_folder_create(f_parent, "Docs");
    check(f_parent > 0 && f_child > 0, "bookmark_folder_create");
    check(bookmark_folder_rename(f_child, "Reference"), "bookmark_folder_rename");
    check(!bookmark_folder_move(f_parent, f_child), "bookmark_folder_move rejects cycle");
    check(bookmark_add("https://bm1.example/", "BM1", f_child), "bookmark_add in folder");
    check(bookmark_add("https://bm1.example", "BM1 Dup", f_child), "bookmark_add dup");
    check(bookmarks_preview_duplicates().duplicate_entries == 1, "bookmarks_preview_duplicates");
    check(bookmarks_deduplicate() == 1, "bookmarks_deduplicate");
    check(bookmarks_move_urls({"https://bm1.example/"}, f_parent) == 1 ||
          bookmarks_move_urls({"https://bm1.example"}, f_parent) == 1, "bookmarks_move_urls");
    check(bookmark_folder_delete(f_child, false), "bookmark_folder_delete moves children to parent");

    BookmarkExportReport exp_report;
    std::string exp_err;
    std::string exp_path = std::string(tmp) + "/out.html";
    check(bookmark_html_export(exp_path.c_str(), exp_report, exp_err) && exp_report.exported_bookmarks >= 1,
          "bookmark_html_export report");

    // 4. Reader Mode site-specific rules
    check(reader_match_rule("en.wikipedia.org") != nullptr, "reader rule matches wikipedia subdomain");
    check(reader_match_rule("github.com") != nullptr, "reader rule matches github exact");
    check(reader_match_rule("unknown-site-xyz.invalid") == nullptr, "reader rule nullptr for unknown");
    check(reader_rules_to_js_array().find("wikipedia.org") != std::string::npos, "reader_rules_to_js_array");

    // 5. Settings section reset & onboarding flag
    settings_set_search_engine("duckduckgo");
    settings_set_theme_mode("dark");
    settings_set_onboarding_completed(true);
    save_settings();
    check(settings_reset_section("appearance"), "settings_reset_section appearance");
    check(std::string(settings_theme_mode()) == "light", "appearance reset to light");
    check(std::string(settings_search_engine()) == "duckduckgo", "search section untouched by appearance reset");
    check(settings_onboarding_completed(), "onboarding_completed preserved");

    // 6. Browser importer (Firefox + Chromium)
    fs::path fake_home = fs::path(tmp) / "fake_home";
    create_synthetic_firefox(fake_home);
    create_synthetic_chromium(fake_home);
    auto detected = detect_installed_browser_profiles(fake_home.c_str());
    check(detected.size() == 2, "detected both Firefox and Chromium synthetic profiles");
    for (const auto &prof : detected) {
        BrowserImportReport rep;
        check(import_from_browser_profile(prof, true, true, rep), "import_from_browser_profile succeeds");
        check(rep.bookmarks_imported == 1, "imported 1 bookmark from profile");
        check(rep.history_imported >= 1, "imported history from profile");
    }

    history_close();
    std::error_code ec;
    fs::remove_all(tmp, ec);

    if (failures) {
        std::fprintf(stderr, "%d P1 feature test(s) failed\n", failures);
        return 1;
    }
    std::printf("P1 feature tests passed\n");
    return 0;
}
