#include "extension_zip.h"

#include <archive.h>
#include <archive_entry.h>
#include <glib.h>
#include <glib/gstdio.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxExtensionEntries = 2000;
constexpr size_t kMaxExtensionBytes = 50ULL * 1024 * 1024;

bool parse_safe_relative_path(const char *raw, fs::path &out) {
    if (!raw || !*raw)
        return false;
    std::string str(raw);
    if (str.find('\0') != std::string::npos || str.find('\\') != std::string::npos)
        return false;
    if (str.front() == '/')
        return false;

    fs::path p(str);
    if (p.is_absolute())
        return false;

    fs::path clean;
    for (const auto &part : p) {
        std::string s = part.string();
        if (s.empty() || s == ".")
            continue;
        if (s == "..")
            return false;
        clean /= part;
    }

    if (clean.empty())
        return true;
    out = clean;
    return true;
}

bool flatten_if_wrapped(const fs::path &dest_root, std::string &error) {
    std::error_code ec;
    if (fs::is_regular_file(dest_root / "manifest.json", ec))
        return true;
    ec.clear();

    std::vector<fs::path> top_entries;
    for (const auto &entry : fs::directory_iterator(dest_root, ec)) {
        if (ec) {
            error = "Could not inspect extracted extension directory.";
            return false;
        }
        std::string name = entry.path().filename().string();
        if (name == "__MACOSX")
            continue;
        top_entries.push_back(entry.path());
    }

    if (top_entries.size() != 1 || !fs::is_directory(top_entries[0], ec) ||
        !fs::is_regular_file(top_entries[0] / "manifest.json", ec)) {
        error = "The zip archive does not contain a manifest.json file.";
        return false;
    }

    fs::path wrapper = top_entries[0];
    std::vector<fs::path> children;
    for (const auto &entry : fs::directory_iterator(wrapper, ec)) {
        if (ec) {
            error = "Could not flatten wrapped extension directory.";
            return false;
        }
        children.push_back(entry.path());
    }

    for (const auto &child : children) {
        fs::path target = dest_root / child.filename();
        fs::rename(child, target, ec);
        if (ec) {
            error = "Could not move extracted extension files.";
            return false;
        }
    }

    fs::remove(wrapper, ec);
    fs::remove_all(dest_root / "__MACOSX", ec);
    return true;
}

} // namespace

bool extract_extension_zip(const char *zip_path, const char *dest_dir, std::string &error) {
    error.clear();
    if (!zip_path || !*zip_path || !dest_dir || !*dest_dir) {
        error = "Missing zip path or destination directory.";
        return false;
    }

    if (g_mkdir_with_parents(dest_dir, 0700) != 0) {
        error = "Could not create extraction directory.";
        return false;
    }

    g_autoptr(GMappedFile) package = nullptr;
    std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(), archive_read_free);
    if (!reader || archive_read_support_format_zip(reader.get()) != ARCHIVE_OK) {
        error = "Could not initialize ZIP support.";
        return false;
    }
    int opened;
    if (g_str_has_suffix(zip_path, ".crx")) {
        package = g_mapped_file_new(zip_path, FALSE, nullptr);
        auto size = package ? g_mapped_file_get_length(package) : 0;
        auto *bytes = package ? g_mapped_file_get_contents(package) : nullptr;
        if (size < 16 || std::memcmp(bytes, "Cr24\x03\0\0\0", 8)) {
            error = "Expected a local CRX3 package.";
            return false;
        }
        guint32 length;
        std::memcpy(&length, bytes + 8, sizeof(length));
        length = GUINT32_FROM_LE(length);
        if (!length || length > size - 16 || std::memcmp(bytes + 12 + length, "PK\x03\x04", 4)) {
            error = "Invalid CRX3 header or missing ZIP payload.";
            return false;
        }
        opened = archive_read_open_memory(reader.get(), bytes + 12 + length, size - 12 - length);
    } else {
        opened = archive_read_open_filename(reader.get(), zip_path, 65536);
    }
    if (opened != ARCHIVE_OK) {
        error = "Could not open the extension archive.";
        return false;
    }

    fs::path root(dest_dir);
    size_t entry_count = 0;
    size_t total_bytes = 0;
    std::set<fs::path> seen_files;
    archive_entry *entry = nullptr;
    int status = ARCHIVE_OK;

    while ((status = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK) {
        entry_count++;
        if (entry_count > kMaxExtensionEntries) {
            error = "The extension archive exceeds the 2,000 file limit.";
            return false;
        }

        const char *raw_path = archive_entry_pathname(entry);
        if (!raw_path || !*raw_path) {
            error = "The extension archive contains an invalid entry path.";
            return false;
        }

        if (archive_entry_symlink(entry) || archive_entry_hardlink(entry)) {
            error = "The extension archive contains unsupported links.";
            return false;
        }

        mode_t filetype = archive_entry_filetype(entry);
        if (filetype != AE_IFREG && filetype != AE_IFDIR) {
            error = "The extension archive contains an unsupported file type.";
            return false;
        }

        fs::path rel;
        if (!parse_safe_relative_path(raw_path, rel)) {
            error = "The extension archive contains an unsafe path.";
            return false;
        }
        if (rel.empty())
            continue;

        fs::path dest = root / rel;
        if (filetype == AE_IFDIR) {
            if (g_mkdir_with_parents(dest.c_str(), 0700) != 0) {
                error = "Could not create extracted directory.";
                return false;
            }
            continue;
        }

        if (!seen_files.insert(rel).second) {
            error = "The extension archive contains duplicate file entries.";
            return false;
        }

        la_int64_t declared_size = archive_entry_size(entry);
        if (declared_size < 0 || static_cast<size_t>(declared_size) > kMaxExtensionBytes ||
            total_bytes + static_cast<size_t>(declared_size) > kMaxExtensionBytes) {
            error = "The extension archive exceeds the 50 MB uncompressed size limit.";
            return false;
        }

        if (g_mkdir_with_parents(dest.parent_path().c_str(), 0700) != 0) {
            error = "Could not create parent directory for extracted file.";
            return false;
        }

        std::unique_ptr<FILE, int (*)(FILE *)> output(g_fopen(dest.c_str(), "wb"), fclose);
        if (!output) {
            error = "Could not write extracted extension file.";
            return false;
        }

        char chunk[65536];
        la_ssize_t count = 0;
        while ((count = archive_read_data(reader.get(), chunk, sizeof(chunk))) > 0) {
            total_bytes += static_cast<size_t>(count);
            if (total_bytes > kMaxExtensionBytes) {
                error = "The extension archive exceeds the 50 MB uncompressed size limit.";
                return false;
            }
            if (fwrite(chunk, 1, static_cast<size_t>(count), output.get()) != static_cast<size_t>(count)) {
                error = "Could not write extracted extension file.";
                return false;
            }
        }
        if (count < 0 || fflush(output.get()) != 0) {
            error = "Could not read extension archive entry data.";
            return false;
        }
        g_chmod(dest.c_str(), 0644);
    }

    if (status != ARCHIVE_EOF) {
        error = "The extension archive is corrupted or incomplete.";
        return false;
    }

    return flatten_if_wrapped(root, error);
}
