#pragma once

#include <glib.h>

#include <cstddef>
#include <string>
#include <vector>

inline constexpr const char *KITE_SCHEDULED_BACKUP_SECRET_KEY = "backup.scheduled_passphrase";
inline constexpr gint64 KITE_BACKUP_RETRY_BACKOFF_US = 15LL * 60LL * G_USEC_PER_SEC;

struct ScheduledBackupFilenameInfo {
    std::string profile_id;
    std::string timestamp_utc; // YYYYMMDD-HHMMSS
    int sequence = 1;
};

struct BackupScheduleState {
    bool enabled = false;
    int interval_hours = 24;
    gint64 last_success_us = 0;
    gint64 last_attempt_us = 0;
};

int backup_normalize_interval_hours(int hours);
int backup_clamp_retention(int count);

std::string backup_sanitize_profile_id(const std::string &profile_id);
std::string backup_format_scheduled_filename(const std::string &profile_id, gint64 utc_us, int sequence = 1);
bool backup_parse_scheduled_filename(const std::string &filename, ScheduledBackupFilenameInfo &out);
std::string backup_next_available_path(const std::string &folder, const std::string &profile_id,
                                       gint64 utc_us, std::string &error);

bool backup_is_due(const BackupScheduleState &state, gint64 now_us,
                   gint64 retry_backoff_us = KITE_BACKUP_RETRY_BACKOFF_US);
gint64 backup_next_due_us(const BackupScheduleState &state, gint64 now_us,
                          gint64 retry_backoff_us = KITE_BACKUP_RETRY_BACKOFF_US);

bool backup_validate_destination_dir(const std::string &folder,
                                     const std::string &config_dir,
                                     const std::string &data_dir,
                                     const std::string &cache_dir,
                                     bool create_if_missing,
                                     std::string &normalized_path,
                                     std::string &error);

std::vector<std::string> backup_select_files_to_prune(const std::vector<std::string> &candidate_filenames,
                                                      const std::string &profile_id,
                                                      int retention_count);

size_t backup_prune_old_scheduled(const std::string &folder,
                                  const std::string &profile_id,
                                  int retention_count,
                                  std::string *error = nullptr);

// Desktop keyring helpers for scheduled backup passphrases.
// Never falls back to plaintext or unencrypted scheduled backups.
bool backup_passphrase_store(const char *passphrase, std::string &error);
bool backup_passphrase_lookup(std::string &passphrase_out, bool &keyring_unavailable, std::string &error);
bool backup_passphrase_has(bool *keyring_unavailable = nullptr);
bool backup_passphrase_clear(std::string &error);
