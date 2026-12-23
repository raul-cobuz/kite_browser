#include "browser_importer.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <jsc/jsc.h>
#include <sqlite3.h>

#include <filesystem>
#include <fstream>
#include <unordered_map>

#include "history.h"

namespace fs = std::filesystem;

namespace {

constexpr gint64 kChromeEpochOffsetUs = 11644473600000000LL;

bool is_importable_url(const std::string &url) {
    if (url.empty() || url.find_first_of("\r\n\t") != std::string::npos)
        return false;
    return g_str_has_prefix(url.c_str(), "http://") || g_str_has_prefix(url.c_str(), "https://");
}

// Copies a potentially locked SQLite database (plus WAL/SHM if present) into a
// temporary directory so read-only queries never block on a running browser.
struct TempDbCopy {
    fs::path dir;
    fs::path db_file;

    explicit TempDbCopy(const fs::path &src) {
        g_autofree gchar *tmp = g_dir_make_tmp("kite-import-db-XXXXXX", nullptr);
        if (!tmp)
            return;
        dir = tmp;
        std::error_code ec;
        fs::path target = dir / src.filename();
        if (fs::copy_file(src, target, fs::copy_options::overwrite_existing, ec)) {
            db_file = target;
            for (const char *ext : {"-wal", "-shm"}) {
                fs::path side = src.string() + ext;
                if (fs::exists(side, ec))
                    fs::copy_file(side, target.string() + ext, fs::copy_options::overwrite_existing, ec);
            }
        }
    }

    ~TempDbCopy() {
        if (!dir.empty()) {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    }
};

std::string jsc_str(JSCValue *obj, const char *prop) {
    if (!obj || !jsc_value_is_object(obj))
        return "";
    g_autoptr(JSCValue) val = jsc_value_object_get_property(obj, prop);
    if (!val || !jsc_value_is_string(val))
        return "";
    g_autofree gchar *s = jsc_value_to_string(val);
    return s ? s : "";
}

void import_chromium_bookmark_node(JSCValue *node, gint64 folder_id, BrowserImportReport &report) {
    if (!node || !jsc_value_is_object(node))
        return;
    std::string type = jsc_str(node, "type");
    std::string name = jsc_str(node, "name");
    if (type == "url") {
        std::string url = jsc_str(node, "url");
        if (!is_importable_url(url) || bookmark_exists(url.c_str())) {
            ++report.bookmarks_skipped;
            return;
        }
        if (bookmark_add(url.c_str(), name.empty() ? url.c_str() : name.c_str(), folder_id))
            ++report.bookmarks_imported;
        else
            ++report.bookmarks_skipped;
        return;
    }

    gint64 next_folder = folder_id;
    if (type == "folder" && !name.empty()) {
        gint64 id = bookmark_folder_ensure(folder_id, name, 0);
        if (id > 0) {
            next_folder = id;
            ++report.folders_created;
        }
    }

    g_autoptr(JSCValue) children = jsc_value_object_get_property(node, "children");
    if (children && jsc_value_is_array(children)) {
        g_autoptr(JSCValue) len_val = jsc_value_object_get_property(children, "length");
        int len = (len_val && jsc_value_is_number(len_val)) ? jsc_value_to_int32(len_val) : 0;
        for (int i = 0; i < len; ++i) {
            g_autoptr(JSCValue) child = jsc_value_object_get_property_at_index(children, static_cast<guint>(i));
            import_chromium_bookmark_node(child, next_folder, report);
        }
    }
}

void import_chromium_bookmarks(const fs::path &bm_path, BrowserImportReport &report) {
    std::ifstream in(bm_path, std::ios::binary);
    if (!in) {
        report.errors.push_back("Could not open Chromium Bookmarks file.");
        return;
    }
    std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (json.empty())
        return;

    g_autoptr(JSCContext) ctx = jsc_context_new();
    g_autoptr(JSCValue) root = jsc_value_new_from_json(ctx, json.c_str());
    if (jsc_context_get_exception(ctx) || !root || !jsc_value_is_object(root)) {
        report.errors.push_back("Could not parse Chromium Bookmarks JSON.");
        return;
    }
    g_autoptr(JSCValue) roots = jsc_value_object_get_property(root, "roots");
    if (!roots || !jsc_value_is_object(roots))
        return;

    for (const char *section : {"bookmark_bar", "other", "synced"}) {
        g_autoptr(JSCValue) branch = jsc_value_object_get_property(roots, section);
        if (branch && jsc_value_is_object(branch))
            import_chromium_bookmark_node(branch, 0, report);
    }
}

void import_chromium_history(const fs::path &hist_path, BrowserImportReport &report) {
    TempDbCopy copy(hist_path);
    if (copy.db_file.empty()) {
        report.errors.push_back("Could not stage Chromium History database.");
        return;
    }
    sqlite3 *src = nullptr;
    if (sqlite3_open_v2(copy.db_file.c_str(), &src, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        report.errors.push_back("Could not open Chromium History database.");
        if (src)
            sqlite3_close(src);
        return;
    }
    sqlite3_stmt *stmt = nullptr;
    const char *sql =
        "SELECT url, title, visit_count, last_visit_time FROM urls ORDER BY last_visit_time DESC LIMIT 10000;";
    if (sqlite3_prepare_v2(src, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto *u = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            const auto *t = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
            int visits = sqlite3_column_int(stmt, 2);
            gint64 chrome_ts = sqlite3_column_int64(stmt, 3);
            std::string url = u ? u : "";
            if (!is_importable_url(url)) {
                ++report.history_skipped;
                continue;
            }
            gint64 unix_us = chrome_ts > kChromeEpochOffsetUs ? (chrome_ts - kChromeEpochOffsetUs) : 0;
            if (history_import_entry(url.c_str(), t ? t : "", unix_us, visits > 0 ? visits : 1))
                ++report.history_imported;
            else
                ++report.history_skipped;
        }
        sqlite3_finalize(stmt);
    } else {
        report.errors.push_back("Unexpected Chromium History schema.");
    }
    sqlite3_close(src);
}

void import_firefox_places(const fs::path &places_path, bool do_bookmarks, bool do_history,
                           BrowserImportReport &report) {
    TempDbCopy copy(places_path);
    if (copy.db_file.empty()) {
        report.errors.push_back("Could not stage Firefox places.sqlite.");
        return;
    }
    sqlite3 *src = nullptr;
    if (sqlite3_open_v2(copy.db_file.c_str(), &src, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        report.errors.push_back("Could not open Firefox places.sqlite.");
        if (src)
            sqlite3_close(src);
        return;
    }

    if (do_bookmarks) {
        std::unordered_map<gint64, gint64> folder_map;
        sqlite3_stmt *fstmt = nullptr;
        const char *fsql =
            "SELECT id, parent, title FROM moz_bookmarks WHERE type = 2 ORDER BY id ASC;";
        if (sqlite3_prepare_v2(src, fsql, -1, &fstmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(fstmt) == SQLITE_ROW) {
                gint64 fid = sqlite3_column_int64(fstmt, 0);
                gint64 parent = sqlite3_column_int64(fstmt, 1);
                const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(fstmt, 2));
                if (!title || !*title || fid <= 1)
                    continue;
                gint64 kite_parent = folder_map.count(parent) ? folder_map[parent] : 0;
                gint64 kite_id = bookmark_folder_ensure(kite_parent, title, 0);
                if (kite_id > 0) {
                    folder_map[fid] = kite_id;
                    ++report.folders_created;
                }
            }
            sqlite3_finalize(fstmt);
        }

        sqlite3_stmt *bstmt = nullptr;
        const char *bsql =
            "SELECT b.parent, b.title, p.url FROM moz_bookmarks b "
            "JOIN moz_places p ON b.fk = p.id WHERE b.type = 1;";
        if (sqlite3_prepare_v2(src, bsql, -1, &bstmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(bstmt) == SQLITE_ROW) {
                gint64 parent = sqlite3_column_int64(bstmt, 0);
                const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(bstmt, 1));
                const auto *u = reinterpret_cast<const char *>(sqlite3_column_text(bstmt, 2));
                std::string url = u ? u : "";
                if (!is_importable_url(url) || bookmark_exists(url.c_str())) {
                    ++report.bookmarks_skipped;
                    continue;
                }
                gint64 kite_folder = folder_map.count(parent) ? folder_map[parent] : 0;
                if (bookmark_add(url.c_str(), (title && *title) ? title : url.c_str(), kite_folder))
                    ++report.bookmarks_imported;
                else
                    ++report.bookmarks_skipped;
            }
            sqlite3_finalize(bstmt);
        } else {
            report.errors.push_back("Could not read Firefox bookmarks table.");
        }
    }

    if (do_history) {
        sqlite3_stmt *hstmt = nullptr;
        const char *hsql =
            "SELECT url, title, visit_count, last_visit_date FROM moz_places "
            "WHERE hidden = 0 AND visit_count > 0 ORDER BY last_visit_date DESC LIMIT 10000;";
        if (sqlite3_prepare_v2(src, hsql, -1, &hstmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(hstmt) == SQLITE_ROW) {
                const auto *u = reinterpret_cast<const char *>(sqlite3_column_text(hstmt, 0));
                const auto *t = reinterpret_cast<const char *>(sqlite3_column_text(hstmt, 1));
                int visits = sqlite3_column_int(hstmt, 2);
                gint64 last_us = sqlite3_column_int64(hstmt, 3);
                std::string url = u ? u : "";
                if (!is_importable_url(url)) {
                    ++report.history_skipped;
                    continue;
                }
                if (history_import_entry(url.c_str(), t ? t : "", last_us, visits > 0 ? visits : 1))
                    ++report.history_imported;
                else
                    ++report.history_skipped;
            }
            sqlite3_finalize(hstmt);
        } else {
            report.errors.push_back("Could not read Firefox history table.");
        }
    }

    sqlite3_close(src);
}

void scan_firefox(const fs::path &home, std::vector<DetectedBrowserProfile> &out) {
    fs::path ff_root = home / ".mozilla/firefox";
    std::error_code ec;
    if (!fs::is_directory(ff_root, ec))
        return;

    fs::path ini_path = ff_root / "profiles.ini";
    g_autoptr(GKeyFile) kf = g_key_file_new();
    if (g_key_file_load_from_file(kf, ini_path.c_str(), G_KEY_FILE_NONE, nullptr)) {
        g_auto(GStrv) groups = g_key_file_get_groups(kf, nullptr);
        for (int i = 0; groups && groups[i]; ++i) {
            if (!g_str_has_prefix(groups[i], "Profile"))
                continue;
            g_autofree gchar *rel = g_key_file_get_string(kf, groups[i], "Path", nullptr);
            if (!rel || !*rel)
                continue;
            gboolean is_rel = g_key_file_get_boolean(kf, groups[i], "IsRelative", nullptr);
            fs::path pdir = is_rel ? (ff_root / rel) : fs::path(rel);
            fs::path places = pdir / "places.sqlite";
            if (!fs::is_regular_file(places, ec))
                continue;
            g_autofree gchar *name = g_key_file_get_string(kf, groups[i], "Name", nullptr);
            DetectedBrowserProfile prof;
            prof.browser = ExternalBrowser::Firefox;
            prof.browser_name = "Firefox";
            prof.profile_name = (name && *name) ? name : pdir.filename().string();
            prof.profile_dir = pdir.string();
            prof.has_bookmarks = true;
            prof.has_history = true;
            out.push_back(std::move(prof));
        }
    }
}

void scan_chromium_family(const fs::path &home, ExternalBrowser kind, const char *label, const char *rel_base,
                          std::vector<DetectedBrowserProfile> &out) {
    fs::path base = home / rel_base;
    std::error_code ec;
    if (!fs::is_directory(base, ec))
        return;

    for (const auto &entry : fs::directory_iterator(base, ec)) {
        if (!entry.is_directory(ec))
            continue;
        std::string pname = entry.path().filename().string();
        if (pname != "Default" && pname.rfind("Profile ", 0) != 0)
            continue;
        bool has_bm = fs::is_regular_file(entry.path() / "Bookmarks", ec);
        bool has_hist = fs::is_regular_file(entry.path() / "History", ec);
        if (!has_bm && !has_hist)
            continue;
        DetectedBrowserProfile prof;
        prof.browser = kind;
        prof.browser_name = label;
        prof.profile_name = pname;
        prof.profile_dir = entry.path().string();
        prof.has_bookmarks = has_bm;
        prof.has_history = has_hist;
        out.push_back(std::move(prof));
    }
}

} // namespace

std::vector<DetectedBrowserProfile> detect_installed_browser_profiles(const char *home_override) {
    std::vector<DetectedBrowserProfile> out;
    const char *home_c = (home_override && *home_override) ? home_override : g_get_home_dir();
    if (!home_c || !*home_c)
        return out;
    fs::path home(home_c);

    scan_firefox(home, out);
    scan_chromium_family(home, ExternalBrowser::Chrome, "Google Chrome", ".config/google-chrome", out);
    scan_chromium_family(home, ExternalBrowser::Chromium, "Chromium", ".config/chromium", out);
    scan_chromium_family(home, ExternalBrowser::Brave, "Brave", ".config/BraveSoftware/Brave-Browser", out);
    scan_chromium_family(home, ExternalBrowser::Edge, "Microsoft Edge", ".config/microsoft-edge", out);
    return out;
}

bool import_from_browser_profile(const DetectedBrowserProfile &profile,
                                 bool import_bookmarks,
                                 bool import_history,
                                 BrowserImportReport &report) {
    report = {};
    if (!history_is_ready()) {
        report.errors.push_back("Kite profile database is not ready.");
        return false;
    }
    if (!import_bookmarks && !import_history)
        return true;

    fs::path pdir(profile.profile_dir);
    std::error_code ec;
    if (!fs::is_directory(pdir, ec)) {
        report.errors.push_back("Browser profile directory does not exist.");
        return false;
    }

    bool in_tx = history_transaction_begin();
    if (profile.browser == ExternalBrowser::Firefox) {
        fs::path places = pdir / "places.sqlite";
        if (fs::is_regular_file(places, ec))
            import_firefox_places(places, import_bookmarks, import_history, report);
        else
            report.errors.push_back("Firefox places.sqlite not found.");
    } else {
        if (import_bookmarks) {
            fs::path bm = pdir / "Bookmarks";
            if (fs::is_regular_file(bm, ec))
                import_chromium_bookmarks(bm, report);
        }
        if (import_history) {
            fs::path hist = pdir / "History";
            if (fs::is_regular_file(hist, ec))
                import_chromium_history(hist, report);
        }
    }
    if (in_tx)
        history_transaction_commit();
    return report.errors.empty() || report.bookmarks_imported > 0 || report.history_imported > 0;
}
