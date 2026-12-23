#include "backup_schedule.h"

#include <glib/gstdio.h>
#include <sodium.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "profile.h"
#include "secrets.h"
#include "settings.h"

namespace fs = std::filesystem;

namespace {

constexpr const char *kBackupPrefix = "kite-backup-";
constexpr const char *kBackupExt = ".kitebackup";
constexpr int kMaxCollisionSequence = 999;

bool is_digits(const std::string &s) {
    if (s.empty())
        return false;
    for (unsigned char c : s) {
        if (!std::isdigit(c))
            return false;
    }
    return true;
}

bool valid_id_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

fs::path strip_trailing_empty(const fs::path &p) {
    std::vector<fs::path> parts;
    for (const auto &comp : p) {
        if (comp.empty() || comp == ".")
            continue;
        parts.push_back(comp);
    }
    if (parts.empty() && p.is_absolute())
        return fs::path("/");
    fs::path out;
    for (const auto &comp : parts)
        out /= comp;
    return out;
}

bool is_same_or_inside(const fs::path &parent_raw, const fs::path &candidate_raw) {
    if (parent_raw.empty() || candidate_raw.empty())
        return false;
    fs::path parent = strip_trailing_empty(parent_raw.lexically_normal());
    fs::path candidate = strip_trailing_empty(candidate_raw.lexically_normal());
    auto pit = parent.begin();
    auto cit = candidate.begin();
    for (; pit != parent.end(); ++pit, ++cit) {
        if (cit == candidate.end() || *pit != *cit)
            return false;
    }
    return true;
}

bool resolve_with_missing_tail(const fs::path &raw, fs::path &resolved, std::string &error) {
    std::error_code ec;
    fs::path norm = raw.lexically_normal();
    if (!norm.is_absolute()) {
        error = "Backup destination must be an absolute folder path.";
        return false;
    }

    std::vector<fs::path> tail;
    fs::path cur = norm;
    while (!cur.empty()) {
        fs::file_status st = fs::symlink_status(cur, ec);
        if (!ec) {
            if (fs::is_symlink(st)) {
                error = "Backup destination path must not traverse a symbolic link.";
                return false;
            }
            if (!fs::is_directory(st)) {
                error = "Backup destination path is not a directory.";
                return false;
            }
            fs::path canon = fs::canonical(cur, ec);
            if (ec || canon.empty()) {
                error = "Could not resolve backup destination folder.";
                return false;
            }
            for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
                if (*it == "..") {
                    error = "Invalid backup destination path.";
                    return false;
                }
                if (*it != "." && !it->empty())
                    canon /= *it;
            }
            resolved = strip_trailing_empty(canon);
            return true;
        }
        if (cur == cur.root_path())
            break;
        tail.push_back(cur.filename());
        cur = cur.parent_path();
    }

    error = "Could not resolve backup destination folder.";
    return false;
}

bool canonicalize_existing_dir(const std::string &raw, fs::path &out) {
    if (raw.empty())
        return false;
    std::error_code ec;
    fs::path p(raw);
    if (!p.is_absolute())
        return false;
    if (fs::exists(p, ec)) {
        fs::path c = fs::canonical(p, ec);
        if (!ec && !c.empty()) {
            out = strip_trailing_empty(c);
            return true;
        }
    }
    std::string ignored;
    return resolve_with_missing_tail(p, out, ignored);
}

} // namespace

int backup_normalize_interval_hours(int hours) {
    return (hours >= KITE_BACKUP_INTERVAL_WEEKLY_HOURS)
               ? KITE_BACKUP_INTERVAL_WEEKLY_HOURS
               : KITE_BACKUP_INTERVAL_DAILY_HOURS;
}

int backup_clamp_retention(int count) {
    return CLAMP(count, KITE_BACKUP_MIN_RETENTION, KITE_BACKUP_MAX_RETENTION);
}

std::string backup_sanitize_profile_id(const std::string &profile_id) {
    std::string out;
    out.reserve(profile_id.size());
    for (unsigned char c : profile_id) {
        unsigned char lc = static_cast<unsigned char>(std::tolower(c));
        if (valid_id_char(lc)) {
            out.push_back(static_cast<char>(lc));
        } else if (out.empty() || out.back() != '-') {
            out.push_back('-');
        }
    }
    while (!out.empty() && out.front() == '-')
        out.erase(out.begin());
    while (!out.empty() && out.back() == '-')
        out.pop_back();
    if (out.empty())
        out = "default";
    return out;
}

std::string backup_format_scheduled_filename(const std::string &profile_id, gint64 utc_us, int sequence) {
    std::string safe_id = backup_sanitize_profile_id(profile_id);
    gint64 secs = utc_us > 0 ? (utc_us / G_USEC_PER_SEC) : 0;
    g_autoptr(GDateTime) dt = g_date_time_new_from_unix_utc(secs);
    g_autofree gchar *stamp = dt ? g_date_time_format(dt, "%Y%m%d-%H%M%S") : g_strdup("19700101-000000");

    std::string name = std::string(kBackupPrefix) + safe_id + "-" + stamp;
    if (sequence >= 2)
        name += "-" + std::to_string(sequence);
    name += kBackupExt;
    return name;
}

bool backup_parse_scheduled_filename(const std::string &filename, ScheduledBackupFilenameInfo &out) {
    out = ScheduledBackupFilenameInfo{};
    const size_t prefix_len = std::strlen(kBackupPrefix);
    const size_t ext_len = std::strlen(kBackupExt);
    if (filename.size() <= prefix_len + ext_len)
        return false;
    if (filename.compare(0, prefix_len, kBackupPrefix) != 0)
        return false;
    if (filename.compare(filename.size() - ext_len, ext_len, kBackupExt) != 0)
        return false;

    std::string core = filename.substr(prefix_len, filename.size() - prefix_len - ext_len);
    int sequence = 1;

    // Optional -<seq> suffix (2..999, 1-3 digits without leading zeros).
    size_t last_dash = core.rfind('-');
    if (last_dash != std::string::npos) {
        std::string tail = core.substr(last_dash + 1);
        if (!tail.empty() && tail.size() <= 3 && tail[0] != '0' && is_digits(tail)) {
            int parsed = std::stoi(tail);
            if (parsed < 2 || parsed > kMaxCollisionSequence)
                return false;
            sequence = parsed;
            core.erase(last_dash);
        }
    }

    // Core must end with "-YYYYMMDD-HHMMSS" (16 chars) preceded by a non-empty profile ID.
    if (core.size() < 17)
        return false;
    size_t ts_start = core.size() - 15;
    if (core[ts_start - 1] != '-' || core[ts_start + 8] != '-')
        return false;

    std::string date_part = core.substr(ts_start, 8);
    std::string time_part = core.substr(ts_start + 9, 6);
    if (!is_digits(date_part) || !is_digits(time_part))
        return false;

    int month = std::stoi(date_part.substr(4, 2));
    int day = std::stoi(date_part.substr(6, 2));
    int hour = std::stoi(time_part.substr(0, 2));
    int minute = std::stoi(time_part.substr(2, 2));
    int second = std::stoi(time_part.substr(4, 2));
    if (month < 1 || month > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        return false;
    }

    std::string profile_part = core.substr(0, ts_start - 1);
    if (profile_part.empty())
        return false;
    for (unsigned char c : profile_part) {
        if (!valid_id_char(c))
            return false;
    }

    out.profile_id = profile_part;
    out.timestamp_utc = date_part + "-" + time_part;
    out.sequence = sequence;
    return true;
}

std::string backup_next_available_path(const std::string &folder, const std::string &profile_id,
                                       gint64 utc_us, std::string &error) {
    error.clear();
    if (folder.empty()) {
        error = "Backup destination folder is not configured.";
        return "";
    }
    std::error_code ec;
    for (int seq = 1; seq <= kMaxCollisionSequence; ++seq) {
        std::string fname = backup_format_scheduled_filename(profile_id, utc_us, seq);
        fs::path candidate = fs::path(folder) / fname;
        fs::file_status st = fs::symlink_status(candidate, ec);
        if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(st)))
            return candidate.string();
        if (ec) {
            error = "Could not inspect backup destination folder.";
            return "";
        }
    }
    error = "Too many scheduled backups created within the same second.";
    return "";
}

bool backup_is_due(const BackupScheduleState &state, gint64 now_us, gint64 retry_backoff_us) {
    if (!state.enabled)
        return false;

    const gint64 interval_us = static_cast<gint64>(backup_normalize_interval_hours(state.interval_hours)) *
                               3600LL * G_USEC_PER_SEC;

    bool interval_due = false;
    if (state.last_success_us <= 0) {
        interval_due = true;
    } else if (now_us >= state.last_success_us && (now_us - state.last_success_us) >= interval_us) {
        interval_due = true;
    }
    if (!interval_due)
        return false;

    if (retry_backoff_us > 0 && state.last_attempt_us > state.last_success_us &&
        now_us >= state.last_attempt_us && (now_us - state.last_attempt_us) < retry_backoff_us) {
        return false;
    }
    return true;
}

gint64 backup_next_due_us(const BackupScheduleState &state, gint64 now_us, gint64 retry_backoff_us) {
    if (!state.enabled)
        return 0;
    const gint64 interval_us = static_cast<gint64>(backup_normalize_interval_hours(state.interval_hours)) *
                               3600LL * G_USEC_PER_SEC;
    gint64 base_due = state.last_success_us > 0 ? (state.last_success_us + interval_us) : now_us;
    if (retry_backoff_us > 0 && state.last_attempt_us > state.last_success_us) {
        gint64 retry_due = state.last_attempt_us + retry_backoff_us;
        if (retry_due > base_due)
            base_due = retry_due;
    }
    return base_due;
}

bool backup_validate_destination_dir(const std::string &folder,
                                     const std::string &config_dir,
                                     const std::string &data_dir,
                                     const std::string &cache_dir,
                                     bool create_if_missing,
                                     std::string &normalized_path,
                                     std::string &error) {
    normalized_path.clear();
    error.clear();

    std::string trimmed = folder;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back())))
        trimmed.pop_back();
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front())))
        trimmed.erase(trimmed.begin());

    if (trimmed.empty()) {
        error = "Choose a backup destination folder.";
        return false;
    }

    fs::path resolved;
    if (!resolve_with_missing_tail(fs::path(trimmed), resolved, error))
        return false;

    for (const std::string &profile_dir : {config_dir, data_dir, cache_dir}) {
        fs::path canon_profile;
        if (canonicalize_existing_dir(profile_dir, canon_profile) &&
            is_same_or_inside(canon_profile, resolved)) {
            error = "Choose a backup folder outside the profile's config, data, and cache directories.";
            return false;
        }
    }

    std::error_code ec;
    if (!fs::exists(resolved, ec)) {
        if (ec) {
            error = "Could not inspect backup destination folder.";
            return false;
        }
        if (!create_if_missing) {
            normalized_path = resolved.string();
            return true;
        }
        if (g_mkdir_with_parents(resolved.c_str(), 0700) != 0) {
            error = "Could not create the backup destination folder.";
            return false;
        }
    }

    fs::file_status st = fs::symlink_status(resolved, ec);
    if (ec || fs::is_symlink(st) || !fs::is_directory(st)) {
        error = "Backup destination must be a real directory (not a symlink or file).";
        return false;
    }

    fs::path canon_final = fs::canonical(resolved, ec);
    if (ec || canon_final.empty()) {
        error = "Could not verify the backup destination folder.";
        return false;
    }
    canon_final = strip_trailing_empty(canon_final);

    for (const std::string &profile_dir : {config_dir, data_dir, cache_dir}) {
        fs::path canon_profile;
        if (canonicalize_existing_dir(profile_dir, canon_profile) &&
            is_same_or_inside(canon_profile, canon_final)) {
            error = "Choose a backup folder outside the profile's config, data, and cache directories.";
            return false;
        }
    }

    if (g_access(canon_final.c_str(), R_OK | W_OK | X_OK) != 0) {
        error = "Backup destination folder is not writable.";
        return false;
    }

    normalized_path = canon_final.string();
    return true;
}

std::vector<std::string> backup_select_files_to_prune(const std::vector<std::string> &candidate_filenames,
                                                      const std::string &profile_id,
                                                      int retention_count) {
    struct Entry {
        std::string filename;
        ScheduledBackupFilenameInfo info;
    };

    const std::string target_id = backup_sanitize_profile_id(profile_id);
    std::vector<Entry> owned;
    for (const auto &name : candidate_filenames) {
        ScheduledBackupFilenameInfo info;
        if (!backup_parse_scheduled_filename(name, info))
            continue;
        if (info.profile_id != target_id)
            continue;
        owned.push_back({name, std::move(info)});
    }

    std::sort(owned.begin(), owned.end(), [](const Entry &a, const Entry &b) {
        if (a.info.timestamp_utc != b.info.timestamp_utc)
            return a.info.timestamp_utc > b.info.timestamp_utc;
        if (a.info.sequence != b.info.sequence)
            return a.info.sequence > b.info.sequence;
        return a.filename > b.filename;
    });

    const size_t keep = static_cast<size_t>(backup_clamp_retention(retention_count));
    std::vector<std::string> to_prune;
    if (owned.size() <= keep)
        return to_prune;
    to_prune.reserve(owned.size() - keep);
    for (size_t i = keep; i < owned.size(); ++i)
        to_prune.push_back(owned[i].filename);
    return to_prune;
}

size_t backup_prune_old_scheduled(const std::string &folder,
                                  const std::string &profile_id,
                                  int retention_count,
                                  std::string *error) {
    if (error)
        error->clear();
    if (folder.empty())
        return 0;

    std::error_code ec;
    fs::path dir(folder);
    fs::file_status st = fs::symlink_status(dir, ec);
    if (ec || fs::is_symlink(st) || !fs::is_directory(st)) {
        if (error)
            *error = "Backup folder is unavailable for retention cleanup.";
        return 0;
    }

    std::vector<std::string> regular_names;
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        if (ec)
            break;
        fs::file_status est = entry.symlink_status(ec);
        if (ec) {
            ec.clear();
            continue;
        }
        if (fs::is_symlink(est) || !fs::is_regular_file(est))
            continue;
        regular_names.push_back(entry.path().filename().string());
    }

    std::vector<std::string> prune_list = backup_select_files_to_prune(regular_names, profile_id, retention_count);
    size_t deleted = 0;
    for (const auto &name : prune_list) {
        fs::path target = dir / name;
        fs::file_status tst = fs::symlink_status(target, ec);
        if (ec || fs::is_symlink(tst) || !fs::is_regular_file(tst)) {
            ec.clear();
            continue;
        }
        if (fs::remove(target, ec) && !ec) {
            deleted++;
        } else if (error && error->empty()) {
            *error = "Could not prune an older scheduled backup.";
        }
        ec.clear();
    }
    return deleted;
}

bool backup_passphrase_store(const char *passphrase, std::string &error) {
    error.clear();
    if (profile_is_guest()) {
        error = "Scheduled backups are unavailable in Guest profiles.";
        return false;
    }
    if (!passphrase || !*passphrase) {
        error = "Enter a backup passphrase.";
        return false;
    }
    if (sodium_init() < 0) {
        error = "Could not initialize cryptographic memory protection.";
        return false;
    }

    std::string store_err;
    bool ok = kite_secret_store(KITE_SCHEDULED_BACKUP_SECRET_KEY, passphrase, &store_err);
    if (!ok) {
        // Never leave a session-only fallback copy behind when the keyring is unavailable.
        kite_secret_clear(KITE_SCHEDULED_BACKUP_SECRET_KEY, nullptr);
        error = store_err.empty()
                    ? "Desktop keyring is unavailable; scheduled backups require keyring storage and cannot run unencrypted."
                    : kite_redact_secrets(store_err);
        return false;
    }
    return true;
}

bool backup_passphrase_lookup(std::string &passphrase_out, bool &keyring_unavailable, std::string &error) {
    if (!passphrase_out.empty()) {
        sodium_memzero(passphrase_out.data(), passphrase_out.size());
        passphrase_out.clear();
    }
    keyring_unavailable = false;
    error.clear();

    if (profile_is_guest()) {
        error = "Scheduled backups are unavailable in Guest profiles.";
        return false;
    }

    std::string raw;
    std::string lookup_err;
    bool found = kite_secret_lookup(KITE_SCHEDULED_BACKUP_SECRET_KEY, raw, &lookup_err);
    if (!lookup_err.empty()) {
        if (!raw.empty()) {
            sodium_memzero(raw.data(), raw.size());
            raw.clear();
        }
        keyring_unavailable = true;
        error = kite_redact_secrets(lookup_err);
        return false;
    }
    if (!found || raw.empty()) {
        if (!raw.empty()) {
            sodium_memzero(raw.data(), raw.size());
            raw.clear();
        }
        error = "No scheduled backup passphrase is stored in the desktop keyring.";
        return false;
    }

    passphrase_out = std::move(raw);
    return true;
}

bool backup_passphrase_has(bool *keyring_unavailable) {
    std::string tmp;
    bool unavailable = false;
    std::string ignored;
    bool ok = backup_passphrase_lookup(tmp, unavailable, ignored);
    if (!tmp.empty()) {
        sodium_memzero(tmp.data(), tmp.size());
        tmp.clear();
    }
    if (keyring_unavailable)
        *keyring_unavailable = unavailable;
    return ok;
}

bool backup_passphrase_clear(std::string &error) {
    error.clear();
    std::string clear_err;
    bool ok = kite_secret_clear(KITE_SCHEDULED_BACKUP_SECRET_KEY, &clear_err);
    if (!ok)
        error = kite_redact_secrets(clear_err);
    return ok;
}
