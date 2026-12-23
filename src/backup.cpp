#include "backup.h"

#include <archive.h>
#include <archive_entry.h>
#include <glib/gstdio.h>
#include <sodium.h>
#include <sqlite3.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <unistd.h>
#include <vector>

#include "history.h"
#include "profile.h"

#ifndef KITE_VERSION
#define KITE_VERSION "0.1.0"
#endif

namespace fs = std::filesystem;
namespace {

const std::set<std::string> configs = {"settings.ini", "session.ini", "tab-groups.ini", "filters.json"};
const std::set<std::string> trees = {"extensions", "extension-storage"};
constexpr size_t max_file = 512 * 1024 * 1024;
constexpr size_t max_total = 2ULL * 1024 * 1024 * 1024;
constexpr size_t max_archive_entries = 100000;

constexpr char backup_magic[] = "KITE-BACKUP-1\n";
constexpr size_t magic_size = sizeof(backup_magic) - 1;
constexpr size_t salt_offset = magic_size;
constexpr size_t nonce_offset = salt_offset + crypto_pwhash_SALTBYTES;
constexpr size_t header_size = nonce_offset + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr size_t tag_size = crypto_aead_xchacha20poly1305_ietf_ABYTES;

struct SensitiveBuffer {
    std::vector<unsigned char> data;
    ~SensitiveBuffer() {
        if (!data.empty())
            sodium_memzero(data.data(), data.size());
    }
};

struct BackupKey {
    unsigned char data[crypto_aead_xchacha20poly1305_ietf_KEYBYTES];
    ~BackupKey() { sodium_memzero(data, sizeof data); }

    bool derive(const char *passphrase, const unsigned char *salt, std::string &error) {
        if (!passphrase || !*passphrase) {
            error = "Enter the backup passphrase.";
            return false;
        }
        if (crypto_pwhash(data, sizeof data, passphrase, std::char_traits<char>::length(passphrase),
                          salt, 3, 64 * 1024 * 1024, crypto_pwhash_ALG_ARGON2ID13) != 0) {
            error = "Could not derive the backup encryption key.";
            return false;
        }
        return true;
    }
};

struct PendingArchive {
    std::string path;
    int fd;

    explicit PendingArchive(const char *destination) : path(std::string(destination) + ".XXXXXX"),
                                                       fd(g_mkstemp(path.data())) {}
    ~PendingArchive() {
        if (fd >= 0)
            close(fd);
        if (!path.empty() && fd >= 0)
            g_unlink(path.c_str());
    }

    bool write_all(const unsigned char *buf, size_t len) {
        size_t offset = 0;
        while (offset < len) {
            ssize_t written = write(fd, buf + offset, len - offset);
            if (written < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            offset += static_cast<size_t>(written);
        }
        return true;
    }

    bool publish(const char *destination, bool no_overwrite = false) {
        if (fsync(fd) != 0)
            return false;
        if (no_overwrite) {
            if (renameat2(AT_FDCWD, path.c_str(), AT_FDCWD, destination, RENAME_NOREPLACE) != 0)
                return false;
        } else if (g_rename(path.c_str(), destination) != 0) {
            return false;
        }
        path.clear();
        return true;
    }
};

struct Staging {
    fs::path root;
    Staging() {
        g_autofree char *dir = g_dir_make_tmp("kite-backup-XXXXXX", nullptr);
        if (dir)
            root = dir;
    }
    ~Staging() {
        std::error_code ec;
        if (!root.empty())
            fs::remove_all(root, ec);
    }
};

int mem_archive_open(struct archive *, void *) {
    return ARCHIVE_OK;
}

la_ssize_t mem_archive_write(struct archive *a, void *client_data, const void *buff, size_t length) {
    auto *out = static_cast<std::vector<unsigned char> *>(client_data);
    if (length > max_total || out->size() + length > max_total + 16 * 1024 * 1024) {
        archive_set_error(a, ENOSPC, "Backup archive exceeds size limit");
        return -1;
    }
    const auto *bytes = static_cast<const unsigned char *>(buff);
    out->insert(out->end(), bytes, bytes + length);
    return static_cast<la_ssize_t>(length);
}

int mem_archive_close(struct archive *, void *) {
    return ARCHIVE_OK;
}

bool allowed(const fs::path &path) {
    if (path.is_absolute() || path.empty())
        return false;
    for (const auto &part : path) {
        if (part.empty() || part == ".." || part == ".")
            return false;
    }
    if (path == "manifest.json" || path == "data/kite.db")
        return true;
    if (path.parent_path() == "config")
        return configs.count(path.filename().string()) > 0;
    auto it = path.begin();
    return *it++ == "data" && it != path.end() && trees.count(it->string()) > 0 && ++it != path.end();
}

bool validate_archive_entry_path(const char *raw, fs::path &clean_rel) {
    if (!raw || !*raw)
        return false;
    std::string s(raw);
    if (s.find('\0') != std::string::npos || s.find('\\') != std::string::npos)
        return false;
    if (s.front() == '/')
        return false;
    if (s.size() >= 2 && g_ascii_isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':')
        return false;
    for (unsigned char ch : s) {
        if (ch < 0x20 || ch == 0x7f)
            return false;
    }

    size_t start = 0;
    fs::path rebuilt;
    while (start <= s.size()) {
        size_t slash = s.find('/', start);
        std::string comp = (slash == std::string::npos) ? s.substr(start) : s.substr(start, slash - start);
        if (comp.empty() || comp == "." || comp == "..")
            return false;
        rebuilt /= comp;
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }

    if (!allowed(rebuilt))
        return false;
    clean_rel = rebuilt;
    return true;
}

bool is_strictly_inside(const fs::path &root, const fs::path &candidate) {
    auto r_it = root.begin();
    auto c_it = candidate.begin();
    for (; r_it != root.end(); ++r_it, ++c_it) {
        if (c_it == candidate.end() || *r_it != *c_it)
            return false;
    }
    return c_it != candidate.end();
}

bool has_symlink_ancestor(const fs::path &root, const fs::path &rel) {
    std::error_code ec;
    fs::path cur = root;
    for (const auto &part : rel) {
        cur /= part;
        if (fs::exists(cur, ec) && fs::is_symlink(cur, ec))
            return true;
        if (ec)
            return true;
    }
    return false;
}

bool is_token_char(unsigned char ch) {
    return g_ascii_isalnum(ch) || ch == '_' || ch == '-' || ch == '.';
}

bool has_token_boundary_before(const std::string &text, size_t pos) {
    if (pos == 0)
        return true;
    unsigned char prev = static_cast<unsigned char>(text[pos - 1]);
    return !g_ascii_isalnum(prev) && prev != '_' && prev != '-';
}

std::string redact_secret_tokens(const std::string &input) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        if (has_token_boundary_before(input, i)) {
            if (input.compare(i, 4, "gsk_") == 0) {
                size_t j = i + 4;
                while (j < input.size() && is_token_char(static_cast<unsigned char>(input[j])))
                    ++j;
                if (j - (i + 4) >= 3) {
                    out += "[REDACTED]";
                    i = j;
                    continue;
                }
            }
            if (input.compare(i, 3, "sk-") == 0) {
                size_t j = i + 3;
                while (j < input.size() && is_token_char(static_cast<unsigned char>(input[j])))
                    ++j;
                if (j - (i + 3) >= 3) {
                    out += "[REDACTED]";
                    i = j;
                    continue;
                }
            }
            if (i + 7 <= input.size() && g_ascii_strncasecmp(input.c_str() + i, "bearer", 6) == 0 &&
                (input[i + 6] == ' ' || input[i + 6] == '\t')) {
                size_t j = i + 6;
                while (j < input.size() && (input[j] == ' ' || input[j] == '\t'))
                    ++j;
                size_t tok_start = j;
                while (j < input.size()) {
                    unsigned char ch = static_cast<unsigned char>(input[j]);
                    if (ch <= ' ' || ch == '"' || ch == '\'' || ch == ',' || ch == ';' ||
                        ch == ')' || ch == ']' || ch == '}')
                        break;
                    ++j;
                }
                if (j > tok_start) {
                    out += "[REDACTED]";
                    i = j;
                    continue;
                }
            }
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

bool is_secret_key_name(const char *key) {
    if (!key)
        return false;
    g_autofree gchar *lower = g_ascii_strdown(key, -1);
    return std::strstr(lower, "api_key") != nullptr ||
           std::strstr(lower, "secret") != nullptr ||
           std::strstr(lower, "token") != nullptr ||
           std::strstr(lower, "password") != nullptr ||
           std::strstr(lower, "passphrase") != nullptr;
}

bool sanitize_ini_file(const fs::path &src, const fs::path &dst) {
    if (g_mkdir_with_parents(dst.parent_path().c_str(), 0700) != 0)
        return false;

    std::string serialized;
    g_autoptr(GKeyFile) kf = g_key_file_new();
    if (g_key_file_load_from_file(kf, src.c_str(), G_KEY_FILE_KEEP_COMMENTS, nullptr)) {
        g_key_file_remove_key(kf, "ai", "api_key", nullptr);
        gsize n_groups = 0;
        g_auto(GStrv) groups = g_key_file_get_groups(kf, &n_groups);
        for (gsize gi = 0; groups && gi < n_groups; ++gi) {
            gsize n_keys = 0;
            g_auto(GStrv) keys = g_key_file_get_keys(kf, groups[gi], &n_keys, nullptr);
            for (gsize ki = 0; keys && ki < n_keys; ++ki) {
                if (is_secret_key_name(keys[ki])) {
                    g_key_file_remove_key(kf, groups[gi], keys[ki], nullptr);
                    continue;
                }
                g_autofree gchar *val = g_key_file_get_value(kf, groups[gi], keys[ki], nullptr);
                if (val) {
                    std::string redacted = redact_secret_tokens(val);
                    if (redacted != val)
                        g_key_file_set_value(kf, groups[gi], keys[ki], redacted.c_str());
                }
            }
        }
        gsize out_len = 0;
        g_autofree gchar *data = g_key_file_to_data(kf, &out_len, nullptr);
        if (!data)
            return false;
        serialized = redact_secret_tokens(std::string(data, out_len));
    } else {
        std::ifstream input(src);
        if (!input)
            return false;
        std::string line;
        while (std::getline(input, line)) {
            size_t eq = line.find('=');
            if (eq != std::string::npos && !line.empty() && line[0] != '#' && line[0] != ';' && line[0] != '[') {
                std::string key = line.substr(0, eq);
                while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
                    key.pop_back();
                while (!key.empty() && (key.front() == ' ' || key.front() == '\t'))
                    key.erase(key.begin());
                if (is_secret_key_name(key.c_str()))
                    continue;
            }
            serialized += redact_secret_tokens(line);
            serialized.push_back('\n');
        }
    }

    if (!g_file_set_contents(dst.c_str(), serialized.data(), static_cast<gssize>(serialized.size()), nullptr))
        return false;
    return g_chmod(dst.c_str(), 0600) == 0;
}

bool query_db_counts(const fs::path &db_path, int &bookmarks, int &history, bool &valid) {
    bookmarks = 0;
    history = 0;
    valid = false;
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }
    sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT quick_check FROM pragma_quick_check WHERE "
                           "(SELECT count(*) FROM sqlite_schema WHERE type='table' AND name IN "
                           "('bookmarks','history'))=2",
                           -1, &stmt, nullptr) == SQLITE_OK) {
        valid = sqlite3_step(stmt) == SQLITE_ROW &&
                g_strcmp0(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)), "ok") == 0;
    }
    sqlite3_finalize(stmt);
    if (valid) {
        if (sqlite3_prepare_v2(db, "SELECT count(*) FROM bookmarks", -1, &stmt, nullptr) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW) {
            bookmarks = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
        if (sqlite3_prepare_v2(db, "SELECT count(*) FROM history", -1, &stmt, nullptr) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW) {
            history = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return valid;
}

int count_extensions_in_dir(const fs::path &ext_dir) {
    std::error_code ec;
    if (!fs::exists(ext_dir, ec) || !fs::is_directory(ext_dir, ec))
        return 0;
    int count = 0;
    for (const auto &entry : fs::directory_iterator(ext_dir, ec)) {
        if (ec)
            break;
        if (entry.is_directory(ec))
            count++;
    }
    return count;
}

bool write_manifest_json(const fs::path &dest, bool encrypted, size_t file_count, bool has_settings,
                         bool has_session, bool has_tab_groups, int bookmarks, int history, int extensions) {
    std::ostringstream out;
    out << "{\n"
        << "  \"format\": 1,\n"
        << "  \"kite_version\": \"" << KITE_VERSION << "\",\n"
        << "  \"created_at\": " << g_get_real_time() << ",\n"
        << "  \"encrypted\": " << (encrypted ? "true" : "false") << ",\n"
        << "  \"file_count\": " << file_count << ",\n"
        << "  \"has_settings\": " << (has_settings ? "true" : "false") << ",\n"
        << "  \"has_session\": " << (has_session ? "true" : "false") << ",\n"
        << "  \"has_tab_groups\": " << (has_tab_groups ? "true" : "false") << ",\n"
        << "  \"bookmark_count\": " << bookmarks << ",\n"
        << "  \"history_count\": " << history << ",\n"
        << "  \"extension_count\": " << extensions << "\n"
        << "}\n";
    std::string text = out.str();
    if (!g_file_set_contents(dest.c_str(), text.data(), static_cast<gssize>(text.size()), nullptr))
        return false;
    return g_chmod(dest.c_str(), 0600) == 0;
}

bool write_archive_entries(archive *writer, const std::vector<std::pair<fs::path, fs::path>> &files,
                           const char *dest_path, std::string &error) {
    std::error_code ec;
    size_t total = 0;
    if (files.size() > max_archive_entries) {
        error = "This profile exceeds the 100,000 file archive limit.";
        return false;
    }
    for (const auto &[name, source] : files) {
        error = "Could not back up " + name.string();
        if (fs::equivalent(source, dest_path, ec)) {
            error = "Choose a destination outside the profile files.";
            return false;
        }
        ec.clear();
        if (fs::is_symlink(source, ec) || ec || !fs::is_regular_file(source, ec))
            return false;
        auto size = fs::file_size(source, ec);
        if (ec || size > max_file || (total += size) > max_total)
            return false;
        std::ifstream input(source, std::ios::binary);
        if (!input)
            return false;
        std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(), archive_entry_free);
        std::string entry_name = name.generic_string();
        archive_entry_set_pathname(entry.get(), entry_name.c_str());
        archive_entry_set_filetype(entry.get(), AE_IFREG);
        archive_entry_set_perm(entry.get(), 0600);
        archive_entry_set_size(entry.get(), static_cast<la_int64_t>(size));
        if (archive_write_header(writer, entry.get()) != ARCHIVE_OK)
            return false;
        char chunk[65536];
        while (input.read(chunk, sizeof chunk) || input.gcount()) {
            auto count = input.gcount();
            if (static_cast<size_t>(count) > size || archive_write_data(writer, chunk, count) != count)
                return false;
            size -= static_cast<size_t>(count);
        }
        if (!input.eof() || size != 0)
            return false;
    }
    return true;
}

bool extract_archive_reader(archive *reader, const fs::path &stage_root, BackupPreview &preview, std::string &error) {
    std::error_code ec;
    fs::path canonical_root = fs::canonical(stage_root, ec);
    if (ec || canonical_root.empty()) {
        error = "Could not prepare staging directory.";
        return false;
    }

    size_t total = 0;
    archive_entry *entry = nullptr;
    std::set<fs::path> seen;
    int status = ARCHIVE_OK;
    while ((status = archive_read_next_header(reader, &entry)) == ARCHIVE_OK) {
        const char *raw = archive_entry_pathname(entry);
        fs::path clean_rel;
        if (!raw || archive_entry_filetype(entry) != AE_IFREG || archive_entry_hardlink(entry) ||
            archive_entry_symlink(entry) || !validate_archive_entry_path(raw, clean_rel)) {
            error = "The backup archive contains an unsafe or unsupported entry.";
            return false;
        }
        if (!seen.insert(clean_rel).second || seen.size() > max_archive_entries) {
            error = "The backup archive contains duplicate or excessive entries.";
            return false;
        }
        auto size = archive_entry_size(entry);
        if (size < 0 || static_cast<size_t>(size) > max_file || total + static_cast<size_t>(size) > max_total) {
            error = "The backup archive exceeds size limits.";
            return false;
        }
        total += static_cast<size_t>(size);

        if (has_symlink_ancestor(stage_root, clean_rel)) {
            error = "Unsafe symlink encountered in staging path.";
            return false;
        }

        fs::path dest = stage_root / clean_rel;
        if (g_mkdir_with_parents(dest.parent_path().c_str(), 0700) != 0) {
            error = "Could not create staging directory.";
            return false;
        }

        fs::path canonical_parent = fs::canonical(dest.parent_path(), ec);
        if (ec) {
            error = "Could not resolve staging directory.";
            return false;
        }
        fs::path canonical_dest = canonical_parent / dest.filename();
        if (!is_strictly_inside(canonical_root, canonical_dest)) {
            error = "Backup entry escapes the staging directory.";
            return false;
        }

        std::unique_ptr<FILE, int (*)(FILE *)> output(g_fopen(dest.c_str(), "wb"), fclose);
        if (!output) {
            error = "Could not write staged backup file.";
            return false;
        }
        char chunk[65536];
        la_ssize_t count = 0;
        la_int64_t remaining = size;
        while ((count = archive_read_data(reader, chunk, sizeof chunk)) > 0) {
            if (count > remaining || fwrite(chunk, 1, static_cast<size_t>(count), output.get()) != static_cast<size_t>(count)) {
                error = "Corrupted backup entry data.";
                return false;
            }
            remaining -= count;
        }
        if (count < 0 || remaining != 0 || fflush(output.get()) != 0 || g_chmod(dest.c_str(), 0600) != 0) {
            error = "Incomplete or corrupted backup entry.";
            return false;
        }

        preview.entries.push_back(clean_rel.generic_string());
        preview.file_count++;
        preview.total_bytes += static_cast<size_t>(size);
    }

    if (status != ARCHIVE_EOF) {
        error = "Invalid or incomplete Kite profile archive.";
        return false;
    }
    return true;
}

bool stage_and_inspect_backup(const char *path, const char *passphrase, const fs::path &stage_root,
                              BackupPreview &preview, std::string &error) {
    preview = BackupPreview{};
    error = "Invalid or incomplete Kite profile archive.";
    if (!path || !*path || stage_root.empty())
        return false;

    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec)
        return false;

    bool encrypted = is_encrypted_backup(path);
    preview.encrypted = encrypted;

    std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(), archive_read_free);
    if (!reader || archive_read_support_format_zip(reader.get()) != ARCHIVE_OK)
        return false;

    SensitiveBuffer plaintext;
    if (encrypted) {
        if (sodium_init() < 0) {
            error = "Could not initialize encryption.";
            return false;
        }
        auto file_size = fs::file_size(path, ec);
        if (ec || file_size < header_size + tag_size ||
            file_size > max_total + 16 * 1024 * 1024 + header_size + tag_size) {
            error = "Invalid or damaged encrypted backup file.";
            return false;
        }
        std::vector<unsigned char> sealed(file_size);
        std::ifstream input(path, std::ios::binary);
        if (!input || !input.read(reinterpret_cast<char *>(sealed.data()), static_cast<std::streamsize>(sealed.size()))) {
            error = "Could not read encrypted backup file.";
            return false;
        }
        if (std::memcmp(sealed.data(), backup_magic, magic_size) != 0) {
            error = "Invalid encrypted backup header.";
            return false;
        }
        BackupKey key;
        if (!key.derive(passphrase, sealed.data() + salt_offset, error))
            return false;

        plaintext.data.resize(sealed.size() - header_size - tag_size);
        if (crypto_aead_xchacha20poly1305_ietf_decrypt(
                plaintext.data.data(), nullptr, nullptr,
                sealed.data() + header_size, sealed.size() - header_size,
                sealed.data(), header_size,
                sealed.data() + nonce_offset, key.data) != 0) {
            error = "Incorrect passphrase or damaged backup archive.";
            return false;
        }
        if (archive_read_open_memory(reader.get(), plaintext.data.data(), plaintext.data.size()) != ARCHIVE_OK) {
            error = "Invalid decrypted backup archive.";
            return false;
        }
    } else {
        if (archive_read_open_filename(reader.get(), path, 65536) != ARCHIVE_OK)
            return false;
    }

    if (!extract_archive_reader(reader.get(), stage_root, preview, error))
        return false;

    preview.has_settings = fs::is_regular_file(stage_root / "config/settings.ini", ec);
    preview.has_session = fs::is_regular_file(stage_root / "config/session.ini", ec);
    preview.has_tab_groups = fs::is_regular_file(stage_root / "config/tab-groups.ini", ec);
    preview.extension_count = count_extensions_in_dir(stage_root / "data/extensions");

    g_autoptr(GKeyFile) settings = g_key_file_new();
    bool settings_ok = g_key_file_load_from_file(settings, (stage_root / "config/settings.ini").c_str(),
                                                 G_KEY_FILE_NONE, nullptr) &&
                       g_key_file_has_group(settings, "general");
    bool db_ok = false;
    if (settings_ok)
        query_db_counts(stage_root / "data/kite.db", preview.bookmark_count, preview.history_count, db_ok);

    preview.valid = settings_ok && db_ok;
    if (!preview.valid) {
        error = "Invalid or incomplete Kite profile archive.";
        return false;
    }
    error.clear();
    return true;
}

bool backup_profile_impl(const char *path, const char *passphrase, const char *db_snapshot_path,
                         bool no_overwrite, std::string &error) {
    error = "Could not prepare a profile snapshot.";
    Staging stage;
    if (!path || !*path || profile_is_guest() || stage.root.empty())
        return false;

    std::error_code ec;
    fs::path db_source;
    if (db_snapshot_path && *db_snapshot_path) {
        db_source = fs::path(db_snapshot_path);
        if (fs::is_symlink(db_source, ec) || ec || !fs::is_regular_file(db_source, ec))
            return false;
    } else {
        db_source = stage.root / "kite.db";
        if (!history_snapshot(db_source.c_str()))
            return false;
    }

    const bool encrypt = passphrase && *passphrase;
    std::vector<std::pair<fs::path, fs::path>> files = {{"data/kite.db", db_source}};
    bool has_settings = false;
    bool has_session = false;
    bool has_tab_groups = false;

    for (const auto &name : configs) {
        auto source = fs::path(profile_config_dir()) / name;
        if (fs::exists(source, ec)) {
            if (fs::is_symlink(source, ec) || ec)
                return false;
            if (name.size() > 4 && name.compare(name.size() - 4, 4, ".ini") == 0) {
                auto sanitized = stage.root / "config" / name;
                if (!sanitize_ini_file(source, sanitized))
                    return false;
                files.emplace_back(fs::path("config") / name, sanitized);
            } else {
                files.emplace_back(fs::path("config") / name, source);
            }
            if (name == "settings.ini")
                has_settings = true;
            else if (name == "session.ini")
                has_session = true;
            else if (name == "tab-groups.ini")
                has_tab_groups = true;
        } else if (ec || name == "settings.ini") {
            return false;
        }
    }

    for (const auto &name : trees) {
        auto root = fs::path(profile_data_dir()) / name;
        if (!fs::exists(root, ec)) {
            if (ec)
                return false;
            continue;
        }
        if (fs::is_symlink(root, ec) || ec)
            return false;
        fs::recursive_directory_iterator it(root, ec);
        for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_symlink(ec) || ec)
                return false;
            if (it->is_regular_file(ec))
                files.emplace_back(fs::path("data") / name / it->path().lexically_relative(root), it->path());
            if (ec)
                return false;
        }
        if (ec)
            return false;
    }

    int bookmarks = 0;
    int history = 0;
    bool db_valid = false;
    if (!query_db_counts(db_source, bookmarks, history, db_valid) || !db_valid)
        return false;
    int extensions = count_extensions_in_dir(fs::path(profile_data_dir()) / "extensions");

    fs::path manifest_path = stage.root / "manifest.json";
    if (!write_manifest_json(manifest_path, encrypt, files.size() + 1, has_settings, has_session,
                             has_tab_groups, bookmarks, history, extensions))
        return false;
    files.emplace_back("manifest.json", manifest_path);

    if (fs::equivalent(fs::path(profile_data_dir()) / "kite.db", path, ec)) {
        error = "Choose a destination outside the profile database.";
        return false;
    }

    PendingArchive pending(path);
    if (pending.fd < 0) {
        error = "Could not create an archive in this folder.";
        return false;
    }

    if (encrypt) {
        if (sodium_init() < 0) {
            error = "Could not initialize encryption.";
            return false;
        }
        SensitiveBuffer zip_bytes;
        std::unique_ptr<archive, decltype(&archive_write_free)> writer(archive_write_new(), archive_write_free);
        if (!writer || archive_write_set_format_zip(writer.get()) != ARCHIVE_OK ||
            archive_write_open(writer.get(), &zip_bytes.data, mem_archive_open,
                               mem_archive_write, mem_archive_close) != ARCHIVE_OK)
            return false;
        if (!write_archive_entries(writer.get(), files, path, error))
            return false;
        if (archive_write_close(writer.get()) != ARCHIVE_OK) {
            error = "Could not finalize the backup archive.";
            return false;
        }

        std::vector<unsigned char> sealed(header_size + zip_bytes.data.size() + tag_size);
        std::memcpy(sealed.data(), backup_magic, magic_size);
        randombytes_buf(sealed.data() + salt_offset, header_size - salt_offset);

        BackupKey key;
        if (!key.derive(passphrase, sealed.data() + salt_offset, error))
            return false;

        if (crypto_aead_xchacha20poly1305_ietf_encrypt(
                sealed.data() + header_size, nullptr,
                zip_bytes.data.data(), zip_bytes.data.size(),
                sealed.data(), header_size, nullptr,
                sealed.data() + nonce_offset, key.data) != 0) {
            error = "Could not encrypt the backup archive.";
            return false;
        }
        error = "Could not save the backup archive.";
        if (!pending.write_all(sealed.data(), sealed.size()) || !pending.publish(path, no_overwrite))
            return false;
        error.clear();
        return true;
    }

    std::unique_ptr<archive, decltype(&archive_write_free)> writer(archive_write_new(), archive_write_free);
    if (!writer || archive_write_set_format_zip(writer.get()) != ARCHIVE_OK ||
        archive_write_open_fd(writer.get(), pending.fd) != ARCHIVE_OK)
        return false;
    if (!write_archive_entries(writer.get(), files, path, error))
        return false;
    error = "Could not save the backup archive.";
    if (archive_write_close(writer.get()) != ARCHIVE_OK || !pending.publish(path, no_overwrite))
        return false;
    error.clear();
    return true;
}

} // namespace

bool is_encrypted_backup(const char *path) {
    if (!path || !*path)
        return false;
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return false;
    char prefix[magic_size] = {};
    input.read(prefix, sizeof prefix);
    return input.gcount() == static_cast<std::streamsize>(magic_size) &&
           std::memcmp(prefix, backup_magic, magic_size) == 0;
}

bool backup_profile(const char *path, std::string &error) {
    return backup_profile(path, nullptr, error);
}

bool backup_profile(const char *path, const char *passphrase, std::string &error) {
    return backup_profile_impl(path, passphrase, nullptr, false, error);
}

bool backup_profile_scheduled(const char *path, const char *passphrase,
                              const char *db_snapshot_path, std::string &error) {
    if (!passphrase || !*passphrase) {
        error = "Scheduled backups require an encryption passphrase.";
        return false;
    }
    return backup_profile_impl(path, passphrase, db_snapshot_path, true, error);
}

bool preview_backup(const char *path, const char *passphrase, BackupPreview &preview, std::string &error) {
    Staging stage;
    return stage_and_inspect_backup(path, passphrase, stage.root, preview, error);
}

bool restore_profile(const char *path, std::string &name, std::string &error) {
    return restore_profile(path, nullptr, name, error);
}

bool restore_profile(const char *path, const char *passphrase, std::string &name, std::string &error) {
    Staging stage;
    BackupPreview preview;
    if (!stage_and_inspect_backup(path, passphrase, stage.root, preview, error))
        return false;
    return profile_import_files(stage.root.c_str(), name, error);
}
