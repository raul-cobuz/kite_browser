#pragma once

#include <fcntl.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace kite_ini {

inline bool has_control_chars(const char *str) {
    if (!str)
        return false;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(str); *p; ++p) {
        if (*p < 0x20 || *p == 0x7f)
            return true;
    }
    return false;
}

inline bool has_unsafe_scheme(const char *url) {
    if (!url)
        return false;
    const char *p = url;
    while (*p && g_ascii_isspace(*p))
        ++p;
    return g_ascii_strncasecmp(p, "javascript:", 11) == 0 ||
           g_ascii_strncasecmp(p, "data:", 5) == 0;
}

inline bool is_safe_url_value(const char *url) {
    if (!url || !*url)
        return false;
    if (!g_utf8_validate(url, -1, nullptr) || has_control_chars(url) || has_unsafe_scheme(url))
        return false;
    const char *p = url;
    while (*p && g_ascii_isspace(*p))
        ++p;
    return *p != '\0';
}

inline bool is_valid_http_url(const char *url) {
    if (!url || !*url)
        return false;
    if (!g_utf8_validate(url, -1, nullptr) || has_control_chars(url))
        return false;
    g_autofree gchar *trimmed = g_strstrip(g_strdup(url));
    if (!trimmed || !*trimmed)
        return false;
    if (g_ascii_strncasecmp(trimmed, "http://", 7) != 0 &&
        g_ascii_strncasecmp(trimmed, "https://", 8) != 0)
        return false;
    g_autoptr(GUri) uri = g_uri_parse(trimmed, G_URI_FLAGS_NONE, nullptr);
    return uri && g_uri_get_host(uri) && *g_uri_get_host(uri);
}

inline void fsync_dir_best_effort(const char *dir) {
    if (!dir || !*dir)
        return;
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    int dir_fd = ::open(dir, flags);
    if (dir_fd >= 0) {
        (void)::fsync(dir_fd);
        ::close(dir_fd);
    }
}

inline bool atomic_write_file(const char *dest_path, const char *data, gsize length, std::string &error) {
    if (!dest_path || !*dest_path) {
        error = "Destination path is empty.";
        return false;
    }

    g_autofree gchar *dir = g_path_get_dirname(dest_path);
    if (g_mkdir_with_parents(dir, 0700) != 0) {
        error = g_strerror(errno);
        return false;
    }

    g_autofree gchar *tmp_path = g_strdup_printf("%s.tmp.XXXXXX", dest_path);
    int fd = g_mkstemp(tmp_path);
    if (fd < 0) {
        error = g_strerror(errno);
        return false;
    }

    auto cleanup_fd_and_tmp = [&](int err_num) -> bool {
        error = g_strerror(err_num);
        ::close(fd);
        g_remove(tmp_path);
        return false;
    };

    if (::fchmod(fd, 0600) != 0)
        return cleanup_fd_and_tmp(errno);

    gsize offset = 0;
    while (offset < length) {
        ssize_t written = ::write(fd, data + offset, length - offset);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return cleanup_fd_and_tmp(errno);
        }
        offset += static_cast<gsize>(written);
    }

    while (::fsync(fd) != 0) {
        if (errno == EINTR)
            continue;
        return cleanup_fd_and_tmp(errno);
    }

    if (::close(fd) != 0) {
        error = g_strerror(errno);
        g_remove(tmp_path);
        return false;
    }

    if (g_rename(tmp_path, dest_path) != 0) {
        error = g_strerror(errno);
        g_remove(tmp_path);
        return false;
    }

    fsync_dir_best_effort(dir);
    return true;
}

inline bool atomic_write_key_file(const char *dest_path, GKeyFile *key_file, std::string &error) {
    if (!key_file) {
        error = "Key file is null.";
        return false;
    }
    gsize length = 0;
    g_autofree gchar *data = g_key_file_to_data(key_file, &length, nullptr);
    if (!data) {
        error = "Failed to serialize key file.";
        return false;
    }
    return atomic_write_file(dest_path, data, length, error);
}

enum class LoadStatus {
    Loaded,
    Missing,
    Corrupt,
};

inline bool parse_non_negative_int(const char *raw, int &value_out) {
    if (!raw)
        return false;
    g_autofree gchar *trimmed = g_strstrip(g_strdup(raw));
    if (!trimmed || !*trimmed)
        return false;
    for (const char *p = trimmed; *p; ++p) {
        if (!g_ascii_isdigit(static_cast<guchar>(*p)))
            return false;
    }
    errno = 0;
    char *endptr = nullptr;
    gint64 parsed = g_ascii_strtoll(trimmed, &endptr, 10);
    if (errno != 0 || endptr == trimmed || *endptr != '\0' ||
        parsed < 0 || parsed > std::numeric_limits<int>::max()) {
        return false;
    }
    value_out = static_cast<int>(parsed);
    return true;
}

inline void preserve_corrupt_file(const char *path, const char *contents, gsize length,
                                  const char *log_label, const char *reason) {
    gint64 now_us = g_get_real_time();
    g_autoptr(GDateTime) dt = g_date_time_new_from_unix_local(now_us / G_USEC_PER_SEC);
    int usec = static_cast<int>(now_us % G_USEC_PER_SEC);
    if (usec < 0)
        usec += G_USEC_PER_SEC;
    g_autofree gchar *stamp = dt ? g_date_time_format(dt, "%Y%m%d-%H%M%S") : g_strdup("00000000-000000");

    g_autofree gchar *backup_path = g_strdup_printf("%s.corrupt.%s-%06d", path, stamp, usec);
    for (int attempt = 1; g_file_test(backup_path, G_FILE_TEST_EXISTS) && attempt < 1000; ++attempt) {
        g_free(backup_path);
        backup_path = g_strdup_printf("%s.corrupt.%s-%06d.%d", path, stamp, usec, attempt);
    }

    bool preserved = (g_rename(path, backup_path) == 0);
    if (preserved) {
        g_autofree gchar *dir = g_path_get_dirname(backup_path);
        fsync_dir_best_effort(dir);
    } else if (contents != nullptr) {
        std::string write_err;
        preserved = atomic_write_file(backup_path, contents, length, write_err);
        if (preserved)
            g_remove(path);
    }

    g_printerr("[Kite] Corrupt %s detected (%s); %s to %s\n",
               log_label,
               reason ? reason : "invalid format",
               preserved ? "preserved backup" : "failed to preserve backup",
               backup_path);
}

inline LoadStatus load_key_file_with_recovery(const char *path, GKeyFile *key_file, int &file_version,
                                              const char *log_label) {
    file_version = 0;
    if (!path || !*path || !key_file)
        return LoadStatus::Missing;

    g_autofree gchar *contents = nullptr;
    gsize length = 0;
    g_autoptr(GError) read_error = nullptr;
    if (!g_file_get_contents(path, &contents, &length, &read_error)) {
        if (read_error && g_error_matches(read_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            return LoadStatus::Missing;
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
            preserve_corrupt_file(path, nullptr, 0, log_label,
                                  read_error ? read_error->message : "unreadable file");
        } else {
            g_printerr("[Kite] Could not load %s: %s\n",
                       log_label, read_error ? read_error->message : "unknown error");
        }
        return LoadStatus::Corrupt;
    }

    auto fail_corrupt = [&](const char *reason) -> LoadStatus {
        preserve_corrupt_file(path, contents, length, log_label, reason);
        g_key_file_load_from_data(key_file, "", 0, G_KEY_FILE_NONE, nullptr);
        return LoadStatus::Corrupt;
    };

    if (length > 0 && std::memchr(contents, '\0', length) != nullptr)
        return fail_corrupt("embedded NUL byte");

    g_autoptr(GError) parse_error = nullptr;
    if (!g_key_file_load_from_data(key_file, contents, length, G_KEY_FILE_NONE, &parse_error))
        return fail_corrupt(parse_error ? parse_error->message : "key file parse error");

    if (g_key_file_has_group(key_file, "meta") &&
        g_key_file_has_key(key_file, "meta", "schema_version", nullptr)) {
        g_autoptr(GError) ver_error = nullptr;
        g_autofree gchar *ver_str = g_key_file_get_value(key_file, "meta", "schema_version", &ver_error);
        if (ver_error || !parse_non_negative_int(ver_str, file_version))
            return fail_corrupt("invalid [meta] schema_version");
    }

    return LoadStatus::Loaded;
}

using MigrationFn = bool (*)(GKeyFile *key_file, std::string &error);

struct MigrationHook {
    int target_version = 0;
    std::string name;
    MigrationFn fn = nullptr;
    size_t order = 0;
};

struct MigrationOutcome {
    bool any_succeeded = false;
    bool failed = false;
};

class MigrationRegistry {
public:
    explicit MigrationRegistry(MigrationFn baseline_v1_fn)
        : baseline_v1_fn_(baseline_v1_fn) {
        reset();
    }

    void register_migration(int target_version, const char *name, MigrationFn fn) {
        if (!fn || target_version < 1)
            return;
        hooks_.push_back(MigrationHook{
            target_version,
            name ? name : "",
            fn,
            next_order_++,
        });
    }

    int schema_version() const {
        int max_version = 1;
        for (const auto &hook : hooks_) {
            if (hook.target_version > max_version)
                max_version = hook.target_version;
        }
        return max_version;
    }

    void reset() {
        hooks_.clear();
        next_order_ = 0;
        if (baseline_v1_fn_)
            register_migration(1, "baseline_v1", baseline_v1_fn_);
    }

    MigrationOutcome run(GKeyFile *key_file, int file_version, const char *log_label) const {
        MigrationOutcome outcome;
        if (!key_file)
            return outcome;

        std::vector<MigrationHook> pending;
        for (const auto &hook : hooks_) {
            if (hook.target_version > file_version)
                pending.push_back(hook);
        }

        std::stable_sort(pending.begin(), pending.end(),
                         [](const MigrationHook &a, const MigrationHook &b) {
                             if (a.target_version != b.target_version)
                                 return a.target_version < b.target_version;
                             return a.order < b.order;
                         });

        for (const auto &hook : pending) {
            std::string err;
            if (!hook.fn(key_file, err)) {
                g_printerr("[Kite] %s migration '%s' (target v%d) failed: %s\n",
                           log_label,
                           hook.name.empty() ? "unnamed" : hook.name.c_str(),
                           hook.target_version,
                           err.empty() ? "unknown error" : err.c_str());
                outcome.failed = true;
                break;
            }
            g_key_file_set_integer(key_file, "meta", "schema_version", hook.target_version);
            outcome.any_succeeded = true;
        }
        return outcome;
    }

private:
    MigrationFn baseline_v1_fn_ = nullptr;
    std::vector<MigrationHook> hooks_;
    size_t next_order_ = 0;
};

} // namespace kite_ini
