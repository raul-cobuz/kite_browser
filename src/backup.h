#pragma once

#include <cstddef>
#include <string>
#include <vector>

struct BackupPreview {
    bool encrypted = false;
    bool valid = false;
    size_t file_count = 0;
    size_t total_bytes = 0;
    bool has_settings = false;
    bool has_session = false;
    bool has_tab_groups = false;
    int bookmark_count = 0;
    int history_count = 0;
    int extension_count = 0;
    std::vector<std::string> entries;
};

bool is_encrypted_backup(const char *path);

bool backup_profile(const char *path, std::string &error);
bool backup_profile(const char *path, const char *passphrase, std::string &error);

// Mandatory-encrypted, no-overwrite backup using an optional pre-snapshotted
// SQLite database file (for off-main-thread scheduled backups).
bool backup_profile_scheduled(const char *path, const char *passphrase,
                              const char *db_snapshot_path, std::string &error);

bool preview_backup(const char *path, const char *passphrase, BackupPreview &preview, std::string &error);

bool restore_profile(const char *path, std::string &name, std::string &error);
bool restore_profile(const char *path, const char *passphrase, std::string &name, std::string &error);
