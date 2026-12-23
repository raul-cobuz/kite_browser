#include "sync.h"
#include "sync_crypto.h"
#include "backup.h"

#include <glib.h>
#include <glib/gstdio.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "history.h"
#include "profile.h"
#include "settings.h"

static int failures = 0;

static void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

namespace {
struct TestZipEntry {
    std::string name;
    std::string data;
    uint32_t unix_mode = 0100644;
};

uint32_t crc32_ieee(const std::string &bytes) {
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char b : bytes) {
        crc ^= b;
        for (int i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return crc ^ 0xFFFFFFFFu;
}

void push_u16(std::string &out, uint16_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
}

void push_u32(std::string &out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

bool write_raw_zip(const std::string &path, const std::vector<TestZipEntry> &entries) {
    std::string archive_bytes;
    std::string central_dir;
    for (const auto &entry : entries) {
        uint32_t offset = static_cast<uint32_t>(archive_bytes.size());
        uint32_t crc = crc32_ieee(entry.data);
        uint32_t sz = static_cast<uint32_t>(entry.data.size());
        uint16_t name_len = static_cast<uint16_t>(entry.name.size());

        push_u32(archive_bytes, 0x04034b50u);
        push_u16(archive_bytes, 20);
        push_u16(archive_bytes, 0);
        push_u16(archive_bytes, 0);
        push_u16(archive_bytes, 0);
        push_u16(archive_bytes, 0);
        push_u32(archive_bytes, crc);
        push_u32(archive_bytes, sz);
        push_u32(archive_bytes, sz);
        push_u16(archive_bytes, name_len);
        push_u16(archive_bytes, 0);
        archive_bytes += entry.name;
        archive_bytes += entry.data;

        push_u32(central_dir, 0x02014b50u);
        push_u16(central_dir, (3u << 8) | 20u);
        push_u16(central_dir, 20);
        push_u16(central_dir, 0);
        push_u16(central_dir, 0);
        push_u16(central_dir, 0);
        push_u16(central_dir, 0);
        push_u32(central_dir, crc);
        push_u32(central_dir, sz);
        push_u32(central_dir, sz);
        push_u16(central_dir, name_len);
        push_u16(central_dir, 0);
        push_u16(central_dir, 0);
        push_u16(central_dir, 0);
        push_u16(central_dir, 0);
        push_u32(central_dir, entry.unix_mode << 16);
        push_u32(central_dir, offset);
        central_dir += entry.name;
    }

    uint32_t cd_offset = static_cast<uint32_t>(archive_bytes.size());
    uint32_t cd_size = static_cast<uint32_t>(central_dir.size());
    archive_bytes += central_dir;
    push_u32(archive_bytes, 0x06054b50u);
    push_u16(archive_bytes, 0);
    push_u16(archive_bytes, 0);
    push_u16(archive_bytes, static_cast<uint16_t>(entries.size()));
    push_u16(archive_bytes, static_cast<uint16_t>(entries.size()));
    push_u32(archive_bytes, cd_size);
    push_u32(archive_bytes, cd_offset);
    push_u16(archive_bytes, 0);

    return g_file_set_contents(path.c_str(), archive_bytes.data(),
                               static_cast<gssize>(archive_bytes.size()), nullptr) != FALSE;
}

std::string read_file_bytes(const std::string &path) {
    g_autofree gchar *buf = nullptr;
    gsize len = 0;
    if (!g_file_get_contents(path.c_str(), &buf, &len, nullptr) || !buf)
        return {};
    return std::string(buf, len);
}
} // namespace

int main() {
    GError *error = nullptr;
    gchar *tmp = g_dir_make_tmp("kite-sync-XXXXXX", &error);
    if (!tmp) {
        std::fprintf(stderr, "Could not create temp dir: %s\n", error ? error->message : "unknown error");
        if (error)
            g_error_free(error);
        return 1;
    }

    gchar *config_home = g_build_filename(tmp, "config", nullptr);
    gchar *data_home = g_build_filename(tmp, "data", nullptr);
    gchar *cache_home = g_build_filename(tmp, "cache", nullptr);
    g_mkdir_with_parents(config_home, 0700);
    g_mkdir_with_parents(data_home, 0700);
    g_mkdir_with_parents(cache_home, 0700);
    g_setenv("XDG_CONFIG_HOME", config_home, TRUE);
    g_setenv("XDG_DATA_HOME", data_home, TRUE);
    g_setenv("XDG_CACHE_HOME", cache_home, TRUE);

    profile_init(nullptr);
    if (!history_init()) {
        std::fprintf(stderr, "Could not open history database\n");
        return 1;
    }
    load_settings();

    history_record_visit("https://local.test/", "Local page");
    bookmark_add("https://local-bookmark.test/", "Local bookmark");
    pinned_link_add("https://local-pin.test/", "Local pin");

    gchar *folder = g_build_filename(tmp, "shared", nullptr);
    g_mkdir_with_parents(folder, 0700);
    gchar *sync_path = g_build_filename(folder, sync_file_name(), nullptr);

    const char *remote = R"JSON({
      "format": 1,
      "bookmarks": [
        {"url": "https://remote-bookmark.test/", "title": "Remote bookmark"},
        {"url": "https://local-bookmark.test/", "title": "Remote title"}
      ],
      "pins": [
        {"url": "https://remote-pin-1.test/", "title": "Remote pin 1"},
        {"url": "https://remote-pin-2.test/", "title": "Remote pin 2"},
        {"url": "https://remote-pin-3.test/", "title": "Remote pin 3"},
        {"url": "https://remote-pin-4.test/", "title": "Remote pin 4"},
        {"url": "https://remote-pin-5.test/", "title": "Remote pin 5"}
      ],
      "history": [
        {"url": "https://remote-history.test/", "title": "Remote history", "last_visit": 5000, "visit_count": 4},
        {"url": "https://local.test/", "title": "Remote local title", "last_visit": 9000, "visit_count": 9}
      ],
      "settings": {
        "homepage": "https://synced.example/",
        "search_engine": "brave",
        "google_fallback": false,
        "dark_mode": true
      }
    })JSON";
    check(g_file_set_contents(sync_path, remote, -1, nullptr), "remote sync file written");

    SyncResult result;
    std::string sync_error;
    check(sync_merge_file(sync_path, false, &result, &sync_error), "sync file merged");
    check(result.bookmarks_added == 1, "one new bookmark imported");
    check(result.pins_added == 4, "pins imported up to the five-link limit");
    check(bookmark_exists("https://remote-bookmark.test/"), "remote bookmark present");
    check(bookmark_exists("https://local-bookmark.test/"), "local bookmark kept");
    check(history_recent(20).size() == 2, "history merged without duplicates");
    check(pinned_links_count() == KITE_MAX_PINNED_LINKS, "pin limit enforced during sync");
    check(std::string(settings_homepage()) == "kite://newtab", "settings untouched when disabled");

    gchar *export_path = g_build_filename(tmp, "export.json", nullptr);
    check(sync_write_file(export_path, true, &sync_error), "sync export written");
    gchar *contents = nullptr;
    check(g_file_get_contents(export_path, &contents, nullptr, nullptr), "sync export readable");
    if (contents) {
        check(std::string(contents).find("https://local-bookmark.test/") != std::string::npos,
              "export contains local bookmarks");
        check(std::string(contents).find("https://remote-history.test/") != std::string::npos,
              "export contains merged history");
        g_free(contents);
    }

    check(sync_run(folder, true, &result, &sync_error), "folder sync runs");
    check(result.settings_applied, "settings applied when enabled");
    check(std::string(settings_homepage()) == "https://synced.example/", "homepage synced");
    check(std::string(settings_search_engine()) == "brave", "search engine synced");
    check(!settings_google_fallback(), "Google fallback setting synced");
    check(settings_dark_mode(), "dark mode synced");

    check(g_file_get_contents(sync_path, &contents, nullptr, nullptr), "synced file readable");
    if (contents) {
        check(std::string(contents).find("https://remote-bookmark.test/") != std::string::npos,
              "merged file contains imported bookmark");
        g_free(contents);
    }

    check(g_file_set_contents(export_path, R"({"settings":{"google_fallback":true}})", -1, nullptr) &&
          sync_merge_file(export_path, true, &result, &sync_error) && !settings_google_fallback(),
          "old sync files cannot turn on automatic retries");
    check(g_file_set_contents(export_path, R"({"settings":{"google_fallback":true,"google_fallback_opt_in":true}})",
                              -1, nullptr) &&
          sync_merge_file(export_path, true, &result, &sync_error) && settings_google_fallback(),
          "explicit fallback preference syncs");

    // Deletions travel through the sync file instead of being re-imported.
    bookmark_add("https://tombstone-bookmark.test/", "Tombstone bookmark");
    history_record_visit("https://tombstone-history.test/", "Tombstone history");
    bookmark_remove("https://tombstone-bookmark.test/");
    history_delete_url("https://tombstone-history.test/");
    check(sync_write_file(export_path, true, &sync_error), "tombstone export written");
    contents = nullptr;
    check(g_file_get_contents(export_path, &contents, nullptr, nullptr), "tombstone export readable");
    if (contents) {
        std::string exported(contents);
        g_free(contents);
        check(exported.find("\"kind\":\"bookmark\"") != std::string::npos, "bookmark tombstone exported");
        check(exported.find("\"kind\":\"history\"") != std::string::npos, "history tombstone exported");
    }

    const char *stale = R"JSON({
      "format": 1,
      "bookmarks": [{"url": "https://tombstone-bookmark.test/", "title": "Stale", "created": 1}],
      "history": [{"url": "https://tombstone-history.test/", "title": "Stale", "last_visit": 1, "visit_count": 1}],
      "deleted": [
        {"kind": "bookmark", "url": "https://tombstone-bookmark.test/", "deleted_at": 9999999999999999},
        {"kind": "history", "url": "https://tombstone-history.test/", "deleted_at": 9999999999999999}
      ]
    })JSON";
    check(g_file_set_contents(export_path, stale, -1, nullptr), "stale sync file written");
    check(sync_merge_file(export_path, false, &result, &sync_error), "stale sync file merged");
    check(!bookmark_exists("https://tombstone-bookmark.test/"), "deleted bookmark not resurrected");
    bool tombstone_history_found = false;
    for (const auto &entry : history_recent(100)) {
        if (entry.url == "https://tombstone-history.test/")
            tombstone_history_found = true;
    }
    check(!tombstone_history_found, "deleted history not resurrected");

    // A newer bookmark is a deliberate re-add and clears the tombstone.
    const char *readded = R"JSON({
      "format": 1,
      "bookmarks": [{"url": "https://readd-bookmark.test/", "title": "Re-added", "created": 2000}],
      "deleted": [{"kind": "bookmark", "url": "https://readd-bookmark.test/", "deleted_at": 1000}]
    })JSON";
    check(g_file_set_contents(export_path, readded, -1, nullptr), "re-add sync file written");
    check(sync_merge_file(export_path, false, &result, &sync_error), "re-add sync file merged");
    check(bookmark_exists("https://readd-bookmark.test/"), "bookmark created after a deletion is accepted");

    // Stale settings are ignored once the local settings file is newer.
    save_settings();
    gint64 fresh_settings = settings_saved_at();
    check(fresh_settings > 0, "settings mtime available");
    std::string current_homepage = settings_homepage();
    std::string stale_settings = "{\"format\":1,\"settings\":{\"homepage\":\"https://stale.example/\","
                                 "\"updated_at\":" +
                                 std::to_string(fresh_settings - 1000000) + "}}";
    check(g_file_set_contents(export_path, stale_settings.c_str(), -1, nullptr), "stale settings written");
    check(sync_merge_file(export_path, true, &result, &sync_error), "stale settings merged");
    check(std::string(settings_homepage()) == current_homepage, "older settings do not overwrite local ones");

    // Opting out of settings sync keeps the existing shared settings block.
    const char *kept_settings = R"JSON({
      "format": 1,
      "settings": {"homepage": "https://keep.example/", "updated_at": 1}
    })JSON";
    check(g_file_set_contents(export_path, kept_settings, -1, nullptr), "kept settings written");
    check(sync_write_file(export_path, false, &sync_error), "settings-opt-out export written");
    contents = nullptr;
    check(g_file_get_contents(export_path, &contents, nullptr, nullptr), "settings-opt-out readable");
    if (contents) {
        std::string exported(contents);
        g_free(contents);
        check(exported.find("https://keep.example/") != std::string::npos, "existing shared settings preserved");
        check(exported.find(current_homepage) == std::string::npos, "local settings not published when disabled");
    }

    struct Progress {
        int calls = 0;
        int done = 0;
    } progress;
    std::string bulk = "{\"history\":[";
    const gint64 visit = g_get_real_time();
    for (int i = 1; i <= 5000; i++) {
        if (i > 1)
            bulk += ',';
        bulk += "{\"url\":\"https://bulk.test/" + std::to_string(i) +
                "\",\"last_visit\":" + std::to_string(visit) + ",\"visit_count\":1}";
    }
    bulk += "]}";
    check(g_file_set_contents(export_path, bulk.c_str(), -1, nullptr), "large sync file written");
    gint64 started = g_get_monotonic_time();
    check(sync_merge_file(export_path, false, &result, &sync_error,
                          [](const gchar *phase, int done, int total, gpointer data) {
                              auto &state = *static_cast<Progress *>(data);
                              check(g_str_equal(phase, "history"), "history phase reported");
                              check(total == 5000 && done - state.done == 500, "batch progress counts");
                              check(history_transaction_begin(), "progress runs outside the batch transaction");
                              history_transaction_rollback();
                              state.calls++;
                              state.done = done;
                          }, &progress), "large sync file merged");
    check(g_get_monotonic_time() - started < 2 * G_USEC_PER_SEC, "large merge takes under two seconds");
    check(progress.calls == 10 && progress.done == 5000 && result.history_added == 5000,
          "all ten committed batches reported");
    check(history_last_visit("https://bulk.test/5000") == visit, "last batch imported");

    SyncOptions encrypted{true, "test-only passphrase", nullptr};
    check(sync_folder(folder, true, &result, &sync_error, encrypted), "convert plaintext sync");
    g_autofree char *raw = nullptr;
    gsize length = 0;
    check(g_file_get_contents(sync_path, &raw, &length, nullptr), "encrypted file saved");
    std::string sealed(raw, length);
    check(encrypted_payload(sealed) && sealed.find("bulk.test") == std::string::npos, "stored ciphertext");
    check(!sync_write_file(sync_path, true, &sync_error), "plaintext export cannot overwrite encrypted file");
    auto wrong = encrypted;
    wrong.password = "incorrect";
    check(!sync_folder(folder, true, &result, &sync_error, wrong), "wrong passphrase rejected");
    check(sync_folder(folder, false, &result, &sync_error, encrypted), "encrypted sync round trip");
    if (!sealed.empty()) {
        sealed.back() ^= 1;
        check(!decrypt_sync(sealed, encrypted.password, sync_error), "tampered payload rejected");
    }
    check(bookmark_add("https://conflict.test/", "Local"), "local conflict");
    const char *change = R"({"bookmarks":[{"url":"https://conflict.test/","title":"Incoming"}]})";
    check(g_file_set_contents(sync_path, change, -1, nullptr), "incoming conflict");
    SyncOptions review;
    review.review = [](std::vector<SyncConflict> &items) {
        check(items.size() == 1 && items.front().local == "Local", "review title before merging");
        return false;
    };
    check(!sync_folder(folder, false, &result, &sync_error, review), "cancel before merge");
    review.review = [](std::vector<SyncConflict> &items) {
        for (auto &item : items)
            item.use_incoming = true;
        return true;
    };
    check(sync_folder(folder, false, &result, &sync_error, review), "apply incoming title");
    bool accepted = false;
    for (auto &entry : bookmarks_list())
        if (entry.url == "https://conflict.test/")
            accepted = entry.title == "Incoming";
    check(accepted, "incoming title saved");
    SyncOptions partial;
    partial.bookmarks = false;
    partial.history = false;
    const char *partial_remote = R"({"bookmarks":[{"url":"https://remote.test/","title":"Remote"}],"deleted":[{"kind":"bookmark","url":"https://conflict.test/","deleted_at":4102444800}]})";
    check(g_file_set_contents(sync_path, partial_remote, -1, nullptr), "prepare selective sync");
    check(sync_folder(folder, false, &result, &sync_error, partial), "selective sync");
    check(!bookmark_exists("https://remote.test/") && bookmark_exists("https://conflict.test/"), "skip excluded rows and deletions");
    g_autofree char *snapshot = nullptr;
    check(g_file_get_contents(sync_path, &snapshot, nullptr, nullptr) && strstr(snapshot, "remote.test") &&
          strstr(snapshot, "4102444800") && !strstr(snapshot, "Incoming"), "preserve excluded remote content");

    save_settings();
    // Inject secrets into settings.ini to verify exclusion and redaction during backup.
    std::string live_settings_path = std::string(profile_config_dir()) + "/settings.ini";
    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, live_settings_path.c_str(), G_KEY_FILE_NONE, nullptr),
              "load settings.ini for secret injection");
        g_key_file_set_string(kf, "ai", "api_key", "gsk_live_secret_12345");
        g_key_file_set_string(kf, "extra", "client_secret", "super-secret-value");
        g_key_file_set_string(kf, "extra", "auth_token", "tok_value_999");
        g_key_file_set_string(kf, "extra", "proxy_password", "hunter2");
        g_key_file_set_string(kf, "extra", "note", "Bearer bearer_secret_abc sk-proj-secret789");
        gsize len = 0;
        g_autofree gchar *data = g_key_file_to_data(kf, &len, nullptr);
        check(data && g_file_set_contents(live_settings_path.c_str(), data, static_cast<gssize>(len), nullptr),
              "write settings.ini with secrets");
    }

    std::string zip = std::string(tmp) + "/backup.zip";
    std::string extension = std::string(profile_data_dir()) + "/extensions/sample";
    g_mkdir_with_parents(extension.c_str(), 0700);
    g_file_set_contents((extension + "/manifest.json").c_str(), "{}", -1, nullptr);
    std::string restored;
    check(backup_profile(zip.c_str(), sync_error), "back up live SQLite profile");
    check(!is_encrypted_backup(zip.c_str()), "plain backup is not marked encrypted");
    check(!backup_profile((std::string(profile_data_dir()) + "/kite.db").c_str(), sync_error),
          "prevent replacing the active database");

    BackupPreview plain_preview;
    check(preview_backup(zip.c_str(), nullptr, plain_preview, sync_error), "preview unencrypted backup");
    check(!plain_preview.encrypted && plain_preview.valid && plain_preview.has_settings,
          "unencrypted preview flags");
    check(plain_preview.bookmark_count >= 1 && plain_preview.history_count >= 1 &&
          plain_preview.extension_count == 1 && plain_preview.file_count == plain_preview.entries.size() &&
          plain_preview.total_bytes > 0,
          "unencrypted preview counts");

    check(restore_profile(zip.c_str(), restored, sync_error), "restore archive into new profile");
    bool restored_ok = false;
    std::string restored_settings;
    for (auto &profile : profile_list()) {
        if (profile.name != restored || profile.current)
            continue;
        auto base = std::string(profile_data_dir()) + "/profiles/" + profile.id;
        auto cfg = std::string(profile_config_dir()) + "/profiles/" + profile.id;
        restored_ok = g_file_test((base + "/kite.db").c_str(), G_FILE_TEST_IS_REGULAR) &&
                      g_file_test((base + "/extensions/sample/manifest.json").c_str(), G_FILE_TEST_IS_REGULAR);
        restored_settings = read_file_bytes(cfg + "/settings.ini");
    }
    check(restored_ok, "restored DB and extensions");
    check(!restored_settings.empty() &&
          restored_settings.find("gsk_live_secret_12345") == std::string::npos &&
          restored_settings.find("super-secret-value") == std::string::npos &&
          restored_settings.find("tok_value_999") == std::string::npos &&
          restored_settings.find("hunter2") == std::string::npos &&
          restored_settings.find("bearer_secret_abc") == std::string::npos &&
          restored_settings.find("sk-proj-secret789") == std::string::npos &&
          restored_settings.find("api_key") == std::string::npos &&
          restored_settings.find("client_secret") == std::string::npos &&
          restored_settings.find("auth_token") == std::string::npos &&
          restored_settings.find("proxy_password") == std::string::npos,
          "secrets stripped and redacted from backed-up settings.ini");
    check(!restore_profile(sync_path, restored, sync_error), "reject non-archive");

    // Encrypted backup/restore round-trip, preview, wrong/empty passphrase, and tamper rejection.
    std::string enc_zip = std::string(tmp) + "/encrypted-backup.kite";
    check(backup_profile(enc_zip.c_str(), "correct-horse-passphrase", sync_error), "create encrypted backup");
    check(is_encrypted_backup(enc_zip.c_str()), "encrypted backup header detected");
    std::string enc_bytes = read_file_bytes(enc_zip);
    check(enc_bytes.find("settings.ini") == std::string::npos && enc_bytes.find("kite.db") == std::string::npos,
          "encrypted backup does not leak archive filenames");

    BackupPreview bad_preview;
    std::string bad_name;
    check(!restore_profile(enc_zip.c_str(), bad_name, sync_error), "3-arg restore rejects encrypted backup");
    check(!restore_profile(enc_zip.c_str(), "", bad_name, sync_error), "empty passphrase rejected on restore");
    check(!restore_profile(enc_zip.c_str(), nullptr, bad_name, sync_error), "null passphrase rejected on restore");
    check(!restore_profile(enc_zip.c_str(), "wrong-pass", bad_name, sync_error), "wrong passphrase rejected on restore");
    check(!preview_backup(enc_zip.c_str(), "", bad_preview, sync_error) && bad_preview.encrypted && !bad_preview.valid,
          "empty passphrase rejected on preview");
    check(!preview_backup(enc_zip.c_str(), "wrong-pass", bad_preview, sync_error) && bad_preview.encrypted && !bad_preview.valid,
          "wrong passphrase rejected on preview");

    std::string tampered_zip = std::string(tmp) + "/tampered.kite";
    if (!enc_bytes.empty()) {
        std::string tampered = enc_bytes;
        tampered.back() ^= 0x55;
        check(g_file_set_contents(tampered_zip.c_str(), tampered.data(), static_cast<gssize>(tampered.size()), nullptr),
              "write tampered encrypted backup");
        check(!preview_backup(tampered_zip.c_str(), "correct-horse-passphrase", bad_preview, sync_error),
              "tampered ciphertext rejected in preview");
        check(!restore_profile(tampered_zip.c_str(), "correct-horse-passphrase", bad_name, sync_error),
              "tampered ciphertext rejected in restore");
    }

    BackupPreview enc_preview;
    check(preview_backup(enc_zip.c_str(), "correct-horse-passphrase", enc_preview, sync_error),
          "preview encrypted backup");
    check(enc_preview.encrypted && enc_preview.valid && enc_preview.has_settings &&
          enc_preview.bookmark_count >= 1 && enc_preview.history_count >= 1 &&
          enc_preview.extension_count == 1 &&
          std::find(enc_preview.entries.begin(), enc_preview.entries.end(), "manifest.json") != enc_preview.entries.end() &&
          std::find(enc_preview.entries.begin(), enc_preview.entries.end(), "config/settings.ini") != enc_preview.entries.end(),
          "encrypted preview metadata and entries accurate");

    std::string enc_restored;
    check(restore_profile(enc_zip.c_str(), "correct-horse-passphrase", enc_restored, sync_error),
          "restore encrypted backup");
    bool enc_restored_ok = false;
    for (auto &profile : profile_list()) {
        if (profile.name != enc_restored || profile.current)
            continue;
        auto base = std::string(profile_data_dir()) + "/profiles/" + profile.id;
        enc_restored_ok = g_file_test((base + "/kite.db").c_str(), G_FILE_TEST_IS_REGULAR) &&
                          g_file_test((base + "/extensions/sample/manifest.json").c_str(), G_FILE_TEST_IS_REGULAR);
    }
    check(enc_restored_ok, "encrypted restore created profile with DB and extensions");

    history_close();

    // Legacy unencrypted ZIP without manifest.json and Zip Slip / path traversal hardening.
    std::string clean_settings = restored_settings;
    std::string clean_db = read_file_bytes(std::string(profile_data_dir()) + "/kite.db");
    check(!clean_settings.empty() && !clean_db.empty(), "read snapshot files for legacy and Zip Slip tests");

    std::string legacy_zip = std::string(tmp) + "/legacy.zip";
    check(write_raw_zip(legacy_zip, {
              {"config/settings.ini", clean_settings, 0100644},
              {"data/kite.db", clean_db, 0100644},
              {"data/extensions/legacy/manifest.json", "{}", 0100644},
          }),
          "write legacy unencrypted ZIP without manifest.json");
    BackupPreview legacy_preview;
    check(preview_backup(legacy_zip.c_str(), nullptr, legacy_preview, sync_error), "preview legacy ZIP without manifest");
    check(!legacy_preview.encrypted && legacy_preview.valid && legacy_preview.file_count == 3 &&
          legacy_preview.extension_count == 1,
          "legacy ZIP preview counts accurate");
    std::string legacy_name;
    check(restore_profile(legacy_zip.c_str(), legacy_name, sync_error), "restore legacy ZIP without manifest");

    std::string traversal_target = std::string(tmp) + "/zipslip-pwned.txt";
    const struct {
        const char *label;
        std::string entry_name;
        uint32_t mode;
    } malicious_cases[] = {
        {"dotdot traversal", "../zipslip-pwned.txt", 0100644},
        {"nested dotdot traversal", "config/../../zipslip-pwned.txt", 0100644},
        {"backslash traversal", "..\\zipslip-pwned.txt", 0100644},
        {"nested backslash traversal", "data\\..\\..\\zipslip-pwned.txt", 0100644},
        {"empty path component", "config//settings.ini", 0100644},
        {"dot path component", "config/./settings.ini", 0100644},
        {"absolute path", traversal_target, 0100644},
        {"windows drive prefix", "C:/evil.txt", 0100644},
        {"symlink entry", "data/extensions/sample/evil-link", 0120777},
    };
    for (size_t i = 0; i < sizeof(malicious_cases) / sizeof(malicious_cases[0]); ++i) {
        std::string bad_zip = std::string(tmp) + "/malicious-" + std::to_string(i) + ".zip";
        check(write_raw_zip(bad_zip, {
                  {"config/settings.ini", clean_settings, 0100644},
                  {"data/kite.db", clean_db, 0100644},
                  {malicious_cases[i].entry_name, "pwned", malicious_cases[i].mode},
              }),
              "write malicious zip");
        BackupPreview evil_preview;
        std::string evil_name;
        check(!preview_backup(bad_zip.c_str(), nullptr, evil_preview, sync_error),
              malicious_cases[i].label);
        check(!restore_profile(bad_zip.c_str(), evil_name, sync_error),
              malicious_cases[i].label);
        check(!g_file_test(traversal_target.c_str(), G_FILE_TEST_EXISTS), "no traversal file written");
        g_remove(bad_zip.c_str());
    }
    g_remove(legacy_zip.c_str());
    g_remove(tampered_zip.c_str());
    g_remove(enc_zip.c_str());
    g_remove(zip.c_str());
    g_remove(sync_path);
    g_remove(export_path);
    g_rmdir(folder);
    g_free(sync_path);
    g_free(export_path);
    g_free(folder);
    g_free(cache_home);
    g_free(data_home);
    g_free(config_home);
    g_rmdir(tmp);
    g_free(tmp);

    if (failures) {
        std::fprintf(stderr, "%d sync test(s) failed\n", failures);
        return 1;
    }
    std::printf("sync tests passed\n");
    return 0;
}
