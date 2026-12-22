#include "backup.h"

#include <archive.h>
#include <archive_entry.h>
#include <glib/gstdio.h>
#include <sqlite3.h>

#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <memory>
#include <set>
#include <vector>

#include "history.h"
#include "profile.h"

namespace fs = std::filesystem;
namespace {
const std::set<std::string> configs = {"settings.ini", "session.ini", "tab-groups.ini", "filters.json"};
const std::set<std::string> trees = {"extensions", "extension-storage"};
constexpr size_t max_file = 512 * 1024 * 1024;
constexpr size_t max_total = 2ULL * 1024 * 1024 * 1024;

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

    bool publish(const char *destination) {
        if (fsync(fd) || g_rename(path.c_str(), destination))
            return false;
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

bool allowed(const fs::path &path) {
    if (path.is_absolute() || path.empty())
        return false;
    for (auto &part : path)
        if (part.empty() || part == ".." || part == ".")
            return false;
    if (path == "data/kite.db")
        return true;
    if (path.parent_path() == "config")
        return configs.count(path.filename().string());
    auto it = path.begin();
    return *it++ == "data" && it != path.end() && trees.count(it->string()) && ++it != path.end();
}

bool valid_snapshot(const fs::path &dir) {
    g_autoptr(GKeyFile) settings = g_key_file_new();
    if (!g_key_file_load_from_file(settings, (dir / "config/settings.ini").c_str(), G_KEY_FILE_NONE, nullptr) ||
        !g_key_file_has_group(settings, "general"))
        return false;
    sqlite3 *db = nullptr;
    bool valid = false;
    if (sqlite3_open_v2((dir / "data/kite.db").c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT quick_check FROM pragma_quick_check WHERE "
                              "(SELECT count(*) FROM sqlite_schema WHERE type='table' AND name IN "
                              "('bookmarks','history'))=2", -1, &stmt, nullptr) == SQLITE_OK)
            valid = sqlite3_step(stmt) == SQLITE_ROW &&
                    g_strcmp0(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)), "ok") == 0;
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return valid;
}
}

bool backup_profile(const char *path, std::string &error) {
    error = "Could not prepare a profile snapshot.";
    Staging stage;
    if (!path || !*path || profile_is_guest() || stage.root.empty() || !history_snapshot((stage.root / "kite.db").c_str()))
        return false;
    std::vector<std::pair<fs::path, fs::path>> files = {{"data/kite.db", stage.root / "kite.db"}};
    std::error_code ec;
    for (auto &name : configs) {
        auto source = fs::path(profile_config_dir()) / name;
        if (fs::exists(source, ec))
            files.emplace_back(fs::path("config") / name, source);
        else if (ec || name == "settings.ini")
            return false;
    }
    for (auto &name : trees) {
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
    if (fs::equivalent(fs::path(profile_data_dir()) / "kite.db", path, ec)) {
        error = "Choose a destination outside the profile database.";
        return false;
    }
    PendingArchive pending(path);
    if (pending.fd < 0) {
        error = "Could not create an archive in this folder.";
        return false;
    }
    std::unique_ptr<archive, decltype(&archive_write_free)> writer(archive_write_new(), archive_write_free);
    if (archive_write_set_format_zip(writer.get()) != ARCHIVE_OK ||
        archive_write_open_fd(writer.get(), pending.fd) != ARCHIVE_OK)
        return false;
    size_t total = 0;
    if (files.size() > 100000) {
        error = "This profile exceeds the 100,000 file archive limit.";
        return false;
    }
    for (const auto &[name, source] : files) {
        error = "Could not back up " + name.string();
        if (fs::equivalent(source, path, ec)) {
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
        archive_entry_set_pathname(entry.get(), name.c_str());
        archive_entry_set_filetype(entry.get(), AE_IFREG);
        archive_entry_set_perm(entry.get(), 0600);
        archive_entry_set_size(entry.get(), size);
        if (archive_write_header(writer.get(), entry.get()) != ARCHIVE_OK)
            return false;
        char chunk[65536];
        while (input.read(chunk, sizeof chunk) || input.gcount()) {
            auto count = input.gcount();
            if (static_cast<size_t>(count) > size || archive_write_data(writer.get(), chunk, count) != count)
                return false;
            size -= count;
        }
        if (!input.eof() || size != 0)
            return false;
    }
    error = "Could not save the backup archive.";
    if (archive_write_close(writer.get()) != ARCHIVE_OK || !pending.publish(path))
        return false;
    error.clear();
    return true;
}

bool restore_profile(const char *path, std::string &name, std::string &error) {
    error = "Invalid or incomplete Kite profile archive.";
    Staging stage;
    std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(), archive_read_free);
    if (!path || !*path || stage.root.empty() || archive_read_support_format_zip(reader.get()) != ARCHIVE_OK ||
        archive_read_open_filename(reader.get(), path, 65536) != ARCHIVE_OK)
        return false;
    size_t total = 0;
    archive_entry *entry = nullptr;
    std::set<fs::path> seen;
    int status;
    while ((status = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK) {
        auto *raw = archive_entry_pathname(entry);
        if (!raw || archive_entry_filetype(entry) != AE_IFREG || archive_entry_hardlink(entry) ||
            archive_entry_symlink(entry) || !allowed(raw) || !seen.insert(raw).second || seen.size() > 100000)
            return false;
        auto size = archive_entry_size(entry);
        if (size < 0 || static_cast<size_t>(size) > max_file || (total += size) > max_total)
            return false;
        auto dest = stage.root / raw;
        if (g_mkdir_with_parents(dest.parent_path().c_str(), 0700))
            return false;
        std::unique_ptr<FILE, int (*)(FILE *)> output(g_fopen(dest.c_str(), "wb"), fclose);
        if (!output)
            return false;
        char chunk[65536];
        la_ssize_t count;
        while ((count = archive_read_data(reader.get(), chunk, sizeof chunk)) > 0) {
            if (count > size || fwrite(chunk, 1, count, output.get()) != static_cast<size_t>(count))
                return false;
            size -= count;
        }
        if (count < 0 || size || fflush(output.get()) || g_chmod(dest.c_str(), 0600))
            return false;
    }
    if (status != ARCHIVE_EOF || !valid_snapshot(stage.root))
        return false;
    return profile_import_files(stage.root.c_str(), name, error);
}
