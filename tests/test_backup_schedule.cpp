#include "backup.h"
#include "backup_schedule.h"
#include "history.h"
#include "profile.h"
#include "secrets.h"
#include "settings.h"
#include "sync.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <sodium.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

void write_dummy_file(const fs::path &p, const std::string &content = "data") {
    std::ofstream f(p, std::ios::binary);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    check(f.good(), "write dummy file");
}

void test_schedule_due_and_clamping() {
    check(backup_normalize_interval_hours(0) == 24, "interval 0 normalizes to daily (24h)");
    check(backup_normalize_interval_hours(24) == 24, "interval 24 stays daily");
    check(backup_normalize_interval_hours(168) == 168, "interval 168 stays weekly");
    check(backup_normalize_interval_hours(999) == 168, "interval >168 clamps to weekly");

    check(backup_clamp_retention(-5) == 1, "negative retention clamps to 1");
    check(backup_clamp_retention(0) == 1, "zero retention clamps to 1");
    check(backup_clamp_retention(7) == 7, "retention 7 unchanged");
    check(backup_clamp_retention(500) == 100, "retention >100 clamps to 100");

    const gint64 hour = 3600LL * G_USEC_PER_SEC;
    const gint64 day = 24LL * hour;
    const gint64 backoff = 15LL * 60LL * G_USEC_PER_SEC;
    const gint64 t0 = 1766500000LL * G_USEC_PER_SEC;

    BackupScheduleState st;
    check(!backup_is_due(st, t0, backoff), "disabled schedule is never due");

    st.enabled = true;
    st.interval_hours = 24;
    st.last_success_us = 0;
    st.last_attempt_us = 0;
    check(backup_is_due(st, t0, backoff), "enabled schedule with no prior backup is due immediately");

    // Multiple missed intervals still only require one catch-up trigger (last_success_us is 10 days ago)
    st.last_success_us = t0 - 10 * day;
    check(backup_is_due(st, t0, backoff), "missed multi-day schedule catches up once");

    // Recent failed attempt triggers backoff
    st.last_attempt_us = t0 - 5 * 60 * G_USEC_PER_SEC;
    check(!backup_is_due(st, t0, backoff), "retry backoff suppresses immediate retry after failure");
    check(backup_next_due_us(st, t0, backoff) == st.last_attempt_us + backoff,
          "next due reflects retry backoff");

    // Once backoff elapses, due again
    check(backup_is_due(st, t0 + 11 * 60 * G_USEC_PER_SEC, backoff),
          "schedule becomes due again after retry backoff expires");

    // Recent success is not due until full interval elapses
    st.last_success_us = t0;
    st.last_attempt_us = t0;
    check(!backup_is_due(st, t0 + 23 * hour, backoff), "daily schedule not due before 24h");
    check(backup_is_due(st, t0 + 24 * hour, backoff), "daily schedule due at 24h");

    st.interval_hours = 168;
    check(!backup_is_due(st, t0 + 6 * day, backoff), "weekly schedule not due at 6 days");
    check(backup_is_due(st, t0 + 7 * day, backoff), "weekly schedule due at 7 days");
}

void test_filename_formatting_and_parsing(const fs::path &base) {
    // 2026-12-23T12:00:00Z = 1798027200
    const gint64 ts = 1798027200LL * G_USEC_PER_SEC;
    check(backup_sanitize_profile_id("Default") == "default", "sanitize Default -> default");
    check(backup_sanitize_profile_id("Work 2026/Main!") == "work-2026-main", "sanitize spaces/slashes");
    check(backup_sanitize_profile_id("...") == "default", "sanitize empty fallback -> default");

    std::string f1 = backup_format_scheduled_filename("work-2026", ts, 1);
    check(f1 == "kite-backup-work-2026-20261223-120000.kitebackup", "format seq 1 filename");
    std::string f2 = backup_format_scheduled_filename("work-2026", ts, 2);
    check(f2 == "kite-backup-work-2026-20261223-120000-2.kitebackup", "format seq 2 collision filename");

    ScheduledBackupFilenameInfo info;
    check(backup_parse_scheduled_filename(f1, info) &&
              info.profile_id == "work-2026" &&
              info.timestamp_utc == "20261223-120000" &&
              info.sequence == 1,
          "parse hyphenated profile ID seq 1");
    check(backup_parse_scheduled_filename(f2, info) &&
              info.profile_id == "work-2026" &&
              info.timestamp_utc == "20261223-120000" &&
              info.sequence == 2,
          "parse hyphenated profile ID seq 2");

    check(!backup_parse_scheduled_filename("kite-profile.zip", info), "reject manual zip filename");
    check(!backup_parse_scheduled_filename("kite-backup-default-20261301-120000.kitebackup", info),
          "reject invalid month");
    check(!backup_parse_scheduled_filename("kite-backup-default-20261223-120000-1.kitebackup", info),
          "reject invalid collision sequence -1");
    check(!backup_parse_scheduled_filename("kite-backup-default-20261223-120000-02.kitebackup", info),
          "reject leading-zero collision sequence");
    check(!backup_parse_scheduled_filename("kite-backup--20261223-120000.kitebackup", info),
          "reject empty profile ID");

    // Collision-free path generation
    fs::path col_dir = base / "collision";
    fs::create_directories(col_dir);
    std::string err;
    std::string p1 = backup_next_available_path(col_dir.string(), "default", ts, err);
    check(fs::path(p1).filename() == "kite-backup-default-20261223-120000.kitebackup",
          "first path uses seq 1");
    write_dummy_file(p1);
    std::string p2 = backup_next_available_path(col_dir.string(), "default", ts, err);
    check(fs::path(p2).filename() == "kite-backup-default-20261223-120000-2.kitebackup",
          "second same-second path increments to -2");
    std::error_code ec;
    fs::create_symlink("/tmp/nonexistent", col_dir / "kite-backup-default-20261223-120000-2.kitebackup", ec);
    std::string p3 = backup_next_available_path(col_dir.string(), "default", ts, err);
    check(fs::path(p3).filename() == "kite-backup-default-20261223-120000-3.kitebackup",
          "collision check also avoids dangling symlinks");
}

void test_destination_validation_and_retention(const fs::path &base) {
    fs::path prof_cfg = base / "prof" / "config" / "kite";
    fs::path prof_data = base / "prof" / "data" / "kite";
    fs::path prof_cache = base / "prof" / "cache" / "kite";
    fs::create_directories(prof_cfg);
    fs::create_directories(prof_data);
    fs::create_directories(prof_cache);

    std::string norm, err;
    check(!backup_validate_destination_dir("relative/path", prof_cfg.string(), prof_data.string(),
                                           prof_cache.string(), true, norm, err),
          "reject relative destination path");
    check(!backup_validate_destination_dir(prof_cfg.string(), prof_cfg.string(), prof_data.string(),
                                           prof_cache.string(), true, norm, err),
          "reject profile config dir itself");
    check(!backup_validate_destination_dir((prof_data / "nested-backups").string(), prof_cfg.string(),
                                           prof_data.string(), prof_cache.string(), true, norm, err),
          "reject folder inside profile data dir");
    check(!backup_validate_destination_dir((prof_cache / "sub").string(), prof_cfg.string(),
                                           prof_data.string(), prof_cache.string(), true, norm, err),
          "reject folder inside profile cache dir");

    // Sibling path sharing prefix must be allowed and created with 0700
    fs::path valid_dir = base / "prof" / "data" / "kite-backups" / "scheduled";
    check(backup_validate_destination_dir(valid_dir.string(), prof_cfg.string(), prof_data.string(),
                                          prof_cache.string(), true, norm, err),
          "allow sibling folder sharing string prefix and create missing directory");
    GStatBuf st{};
    check(g_stat(valid_dir.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700,
          "created backup folder has 0700 permissions");

    // Symlink in destination must be rejected
    std::error_code ec;
    fs::path sym_dir = base / "sym-backups";
    fs::create_directory_symlink(valid_dir, sym_dir, ec);
    check(!backup_validate_destination_dir(sym_dir.string(), prof_cfg.string(), prof_data.string(),
                                          prof_cache.string(), false, norm, err),
          "reject symlink destination directory");

    // Retention selection & filesystem pruning
    std::vector<std::string> candidates = {
        "kite-backup-default-20261220-010000.kitebackup",
        "kite-backup-default-20261221-010000.kitebackup",
        "kite-backup-default-20261222-010000.kitebackup",
        "kite-backup-default-20261222-010000-2.kitebackup",
        "kite-backup-other-20261219-010000.kitebackup",
        "manual-backup.zip",
        "notes.txt",
    };
    auto to_prune = backup_select_files_to_prune(candidates, "default", 2);
    check(to_prune.size() == 2 &&
              to_prune[0] == "kite-backup-default-20261221-010000.kitebackup" &&
              to_prune[1] == "kite-backup-default-20261220-010000.kitebackup",
          "select only older scheduled backups of target profile while keeping newest 2 (including -2)");

    fs::path prune_dir = base / "prune";
    fs::create_directories(prune_dir);
    for (const auto &c : candidates)
        write_dummy_file(prune_dir / c);
    // Add a symlink matching the old scheduled filename pattern; it must NOT be deleted
    fs::create_symlink(prune_dir / "manual-backup.zip",
                       prune_dir / "kite-backup-default-20261218-010000.kitebackup", ec);

    size_t deleted = backup_prune_old_scheduled(prune_dir.string(), "default", 2, &err);
    check(deleted == 2, "pruned exactly 2 old scheduled backups");
    check(fs::is_regular_file(prune_dir / "kite-backup-default-20261222-010000.kitebackup"),
          "kept newer scheduled backup");
    check(fs::is_regular_file(prune_dir / "kite-backup-default-20261222-010000-2.kitebackup"),
          "kept newest collision-sequenced scheduled backup");
    check(!fs::exists(prune_dir / "kite-backup-default-20261221-010000.kitebackup"),
          "deleted older scheduled backup 1");
    check(!fs::exists(prune_dir / "kite-backup-default-20261220-010000.kitebackup"),
          "deleted older scheduled backup 2");
    check(fs::is_regular_file(prune_dir / "kite-backup-other-20261219-010000.kitebackup"),
          "preserved other profile's scheduled backup");
    check(fs::is_regular_file(prune_dir / "manual-backup.zip"), "preserved manual backup");
    check(fs::is_regular_file(prune_dir / "notes.txt"), "preserved unrelated file");
    check(fs::is_symlink(prune_dir / "kite-backup-default-20261218-010000.kitebackup"),
          "preserved symlink even if named like old backup");
}

void test_settings_keyring_and_end_to_end(const fs::path &base) {
    fs::path xdg = base / "xdg";
    fs::path cfg = xdg / "config";
    fs::path data = xdg / "data";
    fs::path cache = xdg / "cache";
    fs::create_directories(cfg);
    fs::create_directories(data);
    fs::create_directories(cache);

    g_setenv("XDG_CONFIG_HOME", cfg.c_str(), TRUE);
    g_setenv("XDG_DATA_HOME", data.c_str(), TRUE);
    g_setenv("XDG_CACHE_HOME", cache.c_str(), TRUE);

    kite_secrets_reset_for_test();
    kite_secrets_use_mock_keyring_for_test(true);

    std::string err;
    check(profile_init(nullptr, &err), "init profile");
    load_settings();
    check(history_init(), "init history");

    // Defaults
    check(!settings_backup_enabled(), "scheduled backup defaults to disabled");
    check(settings_backup_interval_hours() == 24, "default interval is 24h");
    check(settings_backup_retention() == 7, "default retention is 7");

    // Keyring unavailable must refuse store and never silently fall back
    kite_secrets_set_unavailable_for_test(true);
    check(!backup_passphrase_store("secret-passphrase-123", err),
          "refuse storing scheduled passphrase when keyring is unavailable");
    std::string looked_up;
    bool keyring_unavail = false;
    check(!backup_passphrase_lookup(looked_up, keyring_unavail, err) && keyring_unavail,
          "lookup reports keyring unavailable without returning fallback secret");

    // Mock keyring works when available
    kite_secrets_set_unavailable_for_test(false);
    check(backup_passphrase_store("my-super-secret-passphrase", err),
          "store scheduled passphrase in mock keyring");
    check(backup_passphrase_has(&keyring_unavail) && !keyring_unavail,
          "backup_passphrase_has returns true");
    check(backup_passphrase_lookup(looked_up, keyring_unavail, err) &&
              looked_up == "my-super-secret-passphrase" && !keyring_unavail,
          "lookup returns stored scheduled passphrase");

    // Settings persistence, clamping, redaction, and sync exclusion
    fs::path bkp_dir = base / "scheduled-backups";
    std::string norm_bkp;
    check(backup_validate_destination_dir(bkp_dir.string(), profile_config_dir(),
                                          profile_data_dir(), profile_cache_dir(),
                                          true, norm_bkp, err),
          "validate and create backup directory");
    settings_set_backup_enabled(true);
    settings_set_backup_folder(norm_bkp.c_str());
    settings_set_backup_interval_hours(168);
    settings_set_backup_retention(999);
    settings_set_backup_last_success_us(1798027200LL * G_USEC_PER_SEC);
    settings_set_backup_last_attempt_us(1798027200LL * G_USEC_PER_SEC);
    kite_register_active_secret(KITE_SCHEDULED_BACKUP_SECRET_KEY, "my-super-secret-passphrase");
    settings_set_backup_last_status("Error using my-super-secret-passphrase");
    save_settings();

    g_autofree gchar *ini_raw = nullptr;
    g_assert_true(g_file_get_contents((fs::path(profile_config_dir()) / "settings.ini").c_str(),
                                      &ini_raw, nullptr, nullptr));
    std::string ini_text(ini_raw);
    check(ini_text.find("my-super-secret-passphrase") == std::string::npos,
          "settings.ini never contains scheduled backup passphrase");
    check(ini_text.find("[backup]") != std::string::npos, "settings.ini contains [backup] section");
    check(ini_text.find("[REDACTED]") != std::string::npos, "last_status redacts active secrets");

    load_settings();
    check(settings_backup_enabled(), "reloaded backup_enabled");
    check(settings_backup_folder() == norm_bkp, "reloaded backup_folder");
    check(settings_backup_interval_hours() == 168, "reloaded backup_interval_hours");
    check(settings_backup_retention() == 100, "reloaded clamped retention");

    // Sync export must not include [backup] settings
    fs::path sync_file = base / "kite-sync.json";
    check(sync_write_file(sync_file.c_str(), true, &err), "write sync file");
    g_autofree gchar *sync_raw = nullptr;
    g_assert_true(g_file_get_contents(sync_file.c_str(), &sync_raw, nullptr, nullptr));
    std::string sync_text(sync_raw);
    check(sync_text.find("scheduled-backups") == std::string::npos &&
              sync_text.find("backup_folder") == std::string::npos,
          "backup settings are excluded from sync export");

    // End-to-end encrypted scheduled backup via pre-taken snapshot + preview + no-overwrite
    check(bookmark_add("https://example.com/", "Example"), "add bookmark before snapshot");
    fs::path snap_db = base / "snap.db";
    check(history_snapshot(snap_db.c_str()), "take SQLite snapshot");

    std::string archive_path = backup_next_available_path(norm_bkp, profile_current_id(),
                                                          1798027200LL * G_USEC_PER_SEC, err);
    check(!archive_path.empty(), "next available scheduled backup path");

    // Refuses empty passphrase (no plaintext fallback)
    check(!backup_profile_scheduled(archive_path.c_str(), "", snap_db.c_str(), err),
          "scheduled backup refuses empty passphrase");
    check(!fs::exists(archive_path), "refused scheduled backup leaves no output file");

    check(backup_profile_scheduled(archive_path.c_str(), looked_up.c_str(), snap_db.c_str(), err),
          "create scheduled encrypted backup");
    check(is_encrypted_backup(archive_path.c_str()), "scheduled backup uses KITE-BACKUP-1 encryption");

    BackupPreview preview;
    check(preview_backup(archive_path.c_str(), looked_up.c_str(), preview, err) &&
              preview.valid && preview.encrypted && preview.bookmark_count >= 1,
          "preview encrypted scheduled backup succeeds");

    // No overwrite: attempting to write to an existing scheduled archive path fails
    check(!backup_profile_scheduled(archive_path.c_str(), looked_up.c_str(), snap_db.c_str(), err),
          "scheduled backup refuses to overwrite an existing file");

    // Forget passphrase clears keyring entry
    check(backup_passphrase_clear(err) && !backup_passphrase_has(),
          "forgetting passphrase removes keyring entry");

    sodium_memzero(looked_up.data(), looked_up.size());
    kite_unregister_active_secret(KITE_SCHEDULED_BACKUP_SECRET_KEY);
    kite_secrets_reset_for_test();
    history_close();
}

} // namespace

int main() {
    if (sodium_init() < 0)
        return 1;
    g_autofree gchar *tmp = g_dir_make_tmp("kite-backup-sched-test-XXXXXX", nullptr);
    check(tmp != nullptr, "create temp directory");
    fs::path base(tmp ? tmp : "/tmp");

    test_schedule_due_and_clamping();
    test_filename_formatting_and_parsing(base);
    test_destination_validation_and_retention(base);
    test_settings_keyring_and_end_to_end(base);

    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures) {
        std::fprintf(stderr, "%d scheduled backup test(s) failed\n", failures);
        return 1;
    }
    std::printf("scheduled backup tests passed\n");
    return 0;
}
