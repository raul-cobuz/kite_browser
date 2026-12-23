#include "extension_zip.h"

#include <archive.h>
#include <archive_entry.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <openssl/evp.h>
#include <openssl/x509.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxExtensionEntries = 2000;
constexpr size_t kMaxExtensionBytes = 50ULL * 1024 * 1024;

constexpr size_t kCrx3FixedHeaderSize = 12;
constexpr size_t kCrx3MaxHeaderSize = 1024 * 1024;
constexpr size_t kCrx3MaxProofs = 32;
constexpr size_t kCrx3MaxPublicKeyBytes = 16384;
constexpr size_t kCrx3MaxSignatureBytes = 16384;
constexpr size_t kCrx3MaxSignedHeaderDataBytes = 65536;
constexpr size_t kCrx3IdBytes = 16;
constexpr uint8_t kCrx3SignedDataPrefix[16] = {
    'C', 'R', 'X', '3', ' ', 'S', 'i', 'g', 'n', 'e', 'd', 'D', 'a', 't', 'a', '\0'
};

struct ByteSlice {
    const uint8_t *data = nullptr;
    size_t size = 0;
};

struct ParsedProof {
    bool is_rsa = false;
    ByteSlice public_key;
    ByteSlice signature;
};

struct ParsedSignedData {
    uint8_t crx_id[kCrx3IdBytes]{};
};

struct ParsedCrxHeader {
    std::vector<ParsedProof> proofs;
    ByteSlice signed_header_data;
};

bool read_varint(const uint8_t *buf, size_t len, size_t &pos, uint64_t &out) {
    out = 0;
    for (int i = 0; i < 10; ++i) {
        if (pos >= len)
            return false;
        uint8_t byte = buf[pos++];
        if (i == 9 && byte > 1)
            return false;
        out |= static_cast<uint64_t>(byte & 0x7fu) << (i * 7);
        if ((byte & 0x80u) == 0)
            return true;
    }
    return false;
}

bool read_tag(const uint8_t *buf, size_t len, size_t &pos, uint32_t &field_num, uint8_t &wire_type) {
    uint64_t tag = 0;
    if (!read_varint(buf, len, pos, tag))
        return false;
    if (tag == 0 || tag > 0xffffffffULL)
        return false;
    field_num = static_cast<uint32_t>(tag >> 3);
    wire_type = static_cast<uint8_t>(tag & 0x7u);
    if (field_num == 0 || field_num > 0x1fffffffu)
        return false;
    return true;
}

bool read_len_delimited(const uint8_t *buf, size_t len, size_t &pos, uint8_t wire_type, ByteSlice &out) {
    if (wire_type != 2)
        return false;
    uint64_t field_len = 0;
    if (!read_varint(buf, len, pos, field_len))
        return false;
    if (field_len > len - pos)
        return false;
    out.data = buf + pos;
    out.size = static_cast<size_t>(field_len);
    pos += static_cast<size_t>(field_len);
    return true;
}

bool parse_asymmetric_key_proof(ByteSlice slice, bool is_rsa, ParsedProof &out, std::string &error) {
    size_t pos = 0;
    bool has_pk = false;
    bool has_sig = false;
    out.is_rsa = is_rsa;

    while (pos < slice.size) {
        uint32_t field_num = 0;
        uint8_t wire_type = 0;
        if (!read_tag(slice.data, slice.size, pos, field_num, wire_type)) {
            error = "Malformed CRX3 proof protobuf.";
            return false;
        }
        ByteSlice val;
        if (!read_len_delimited(slice.data, slice.size, pos, wire_type, val)) {
            error = "Malformed CRX3 proof field.";
            return false;
        }
        if (field_num == 1) {
            if (has_pk || val.size == 0 || val.size > kCrx3MaxPublicKeyBytes) {
                error = "Invalid CRX3 proof public key.";
                return false;
            }
            out.public_key = val;
            has_pk = true;
        } else if (field_num == 2) {
            if (has_sig || val.size == 0 || val.size > kCrx3MaxSignatureBytes) {
                error = "Invalid CRX3 proof signature.";
                return false;
            }
            out.signature = val;
            has_sig = true;
        } else {
            error = "Unsupported field in CRX3 proof.";
            return false;
        }
    }

    if (!has_pk || !has_sig) {
        error = "Incomplete CRX3 asymmetric key proof.";
        return false;
    }
    return true;
}

bool parse_signed_data(ByteSlice slice, ParsedSignedData &out, std::string &error) {
    size_t pos = 0;
    bool has_crx_id = false;

    while (pos < slice.size) {
        uint32_t field_num = 0;
        uint8_t wire_type = 0;
        if (!read_tag(slice.data, slice.size, pos, field_num, wire_type)) {
            error = "Malformed CRX3 signed_header_data protobuf.";
            return false;
        }
        ByteSlice val;
        if (!read_len_delimited(slice.data, slice.size, pos, wire_type, val)) {
            error = "Malformed CRX3 signed_header_data field.";
            return false;
        }
        if (field_num == 1) {
            if (has_crx_id || val.size != kCrx3IdBytes) {
                error = "Invalid or wrong-length crx_id in CRX3 header.";
                return false;
            }
            std::memcpy(out.crx_id, val.data, kCrx3IdBytes);
            has_crx_id = true;
        } else {
            error = "Unsupported field in CRX3 signed_header_data.";
            return false;
        }
    }

    if (!has_crx_id) {
        error = "CRX3 signed_header_data is missing crx_id.";
        return false;
    }
    return true;
}

bool parse_crx_file_header(const uint8_t *buf, size_t len, ParsedCrxHeader &out, std::string &error) {
    size_t pos = 0;
    bool has_signed_header_data = false;
    bool has_verified_contents = false;

    while (pos < len) {
        uint32_t field_num = 0;
        uint8_t wire_type = 0;
        if (!read_tag(buf, len, pos, field_num, wire_type)) {
            error = "Malformed CRX3 header protobuf.";
            return false;
        }
        ByteSlice val;
        if (!read_len_delimited(buf, len, pos, wire_type, val)) {
            error = "Unsupported wire type or truncated field in CRX3 header.";
            return false;
        }

        if (field_num == 2 || field_num == 3) {
            if (out.proofs.size() >= kCrx3MaxProofs) {
                error = "Too many signature proofs in CRX3 header.";
                return false;
            }
            ParsedProof proof;
            if (!parse_asymmetric_key_proof(val, field_num == 2, proof, error))
                return false;
            out.proofs.push_back(proof);
        } else if (field_num == 4) {
            if (has_verified_contents) {
                error = "Duplicate verified_contents in CRX3 header.";
                return false;
            }
            has_verified_contents = true;
        } else if (field_num == 10000) {
            if (has_signed_header_data || val.size == 0 || val.size > kCrx3MaxSignedHeaderDataBytes) {
                error = "Invalid or duplicate signed_header_data in CRX3 header.";
                return false;
            }
            out.signed_header_data = val;
            has_signed_header_data = true;
        } else {
            error = "Unsupported field in CRX3 header.";
            return false;
        }
    }

    if (!has_signed_header_data) {
        error = "CRX3 header is missing signed_header_data.";
        return false;
    }
    if (out.proofs.empty()) {
        error = "CRX3 header does not contain any signature proofs.";
        return false;
    }
    return true;
}

bool has_crx_extension(const char *path) {
    if (!path)
        return false;
    size_t len = std::strlen(path);
    return len >= 4 && g_ascii_strcasecmp(path + len - 4, ".crx") == 0;
}

bool file_starts_with_crx_magic(const char *path) {
    if (!path || !*path)
        return false;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    char magic[4]{};
    in.read(magic, sizeof(magic));
    return in.gcount() == 4 && std::memcmp(magic, "Cr24", 4) == 0;
}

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

std::string crx3_id_to_extension_id(const uint8_t crx_id[16]) {
    std::string out;
    out.reserve(32);
    for (size_t i = 0; i < kCrx3IdBytes; ++i) {
        uint8_t byte = crx_id[i];
        out.push_back(static_cast<char>('a' + ((byte >> 4) & 0x0fu)));
        out.push_back(static_cast<char>('a' + (byte & 0x0fu)));
    }
    return out;
}

bool verify_crx3_bytes(const uint8_t *data, size_t size, Crx3VerificationResult &result, std::string &error) {
    result = Crx3VerificationResult{};
    error.clear();

    if (!data || size < kCrx3FixedHeaderSize + 4) {
        error = "Expected a local CRX3 package.";
        return false;
    }

    if (std::memcmp(data, "Cr24", 4) != 0) {
        error = "Invalid CRX3 magic bytes.";
        return false;
    }

    uint32_t version = 0;
    std::memcpy(&version, data + 4, sizeof(version));
    version = GUINT32_FROM_LE(version);
    if (version != 3) {
        error = "Unsupported CRX package version (expected CRX3).";
        return false;
    }

    uint32_t header_size = 0;
    std::memcpy(&header_size, data + 8, sizeof(header_size));
    header_size = GUINT32_FROM_LE(header_size);
    if (header_size == 0 || header_size > kCrx3MaxHeaderSize ||
        header_size > size - kCrx3FixedHeaderSize) {
        error = "Invalid or oversized CRX3 header length.";
        return false;
    }

    size_t zip_offset = kCrx3FixedHeaderSize + static_cast<size_t>(header_size);
    size_t zip_size = size - zip_offset;
    if (zip_size < 4 || std::memcmp(data + zip_offset, "PK\x03\x04", 4) != 0) {
        error = "Invalid CRX3 header or missing ZIP payload.";
        return false;
    }

    ParsedCrxHeader header;
    if (!parse_crx_file_header(data + kCrx3FixedHeaderSize, header_size, header, error))
        return false;

    ParsedSignedData signed_data;
    if (!parse_signed_data(header.signed_header_data, signed_data, error))
        return false;

    uint32_t le_signed_header_len = GUINT32_TO_LE(static_cast<uint32_t>(header.signed_header_data.size));
    uint8_t le_len_bytes[4];
    std::memcpy(le_len_bytes, &le_signed_header_len, sizeof(le_len_bytes));

    std::set<std::string> seen_pubkeys;
    bool publisher_matched = false;
    std::string publisher_algorithm;

    for (const ParsedProof &proof : header.proofs) {
        std::string pk_bytes(reinterpret_cast<const char *>(proof.public_key.data), proof.public_key.size);
        if (!seen_pubkeys.insert(pk_bytes).second) {
            error = "Duplicate public key proof in CRX3 header.";
            return false;
        }

        const unsigned char *pk_ptr = proof.public_key.data;
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
            d2i_PUBKEY(nullptr, &pk_ptr, static_cast<long>(proof.public_key.size)),
            EVP_PKEY_free);
        if (!pkey || pk_ptr != proof.public_key.data + proof.public_key.size) {
            error = "Invalid DER SubjectPublicKeyInfo in CRX3 proof.";
            return false;
        }

        int key_type = EVP_PKEY_base_id(pkey.get());
        int key_bits = EVP_PKEY_bits(pkey.get());
        if (proof.is_rsa) {
            if (key_type != EVP_PKEY_RSA || key_bits < 2048) {
                error = "CRX3 RSA proof has an unsupported or weak key.";
                return false;
            }
        } else {
            if (key_type != EVP_PKEY_EC || key_bits < 256) {
                error = "CRX3 ECDSA proof has an unsupported or weak key.";
                return false;
            }
        }

        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> md_ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        if (!md_ctx ||
            EVP_DigestVerifyInit(md_ctx.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) != 1 ||
            EVP_DigestVerifyUpdate(md_ctx.get(), kCrx3SignedDataPrefix, sizeof(kCrx3SignedDataPrefix)) != 1 ||
            EVP_DigestVerifyUpdate(md_ctx.get(), le_len_bytes, sizeof(le_len_bytes)) != 1 ||
            EVP_DigestVerifyUpdate(md_ctx.get(), header.signed_header_data.data, header.signed_header_data.size) != 1 ||
            EVP_DigestVerifyUpdate(md_ctx.get(), data + zip_offset, zip_size) != 1 ||
            EVP_DigestVerifyFinal(md_ctx.get(), proof.signature.data, proof.signature.size) != 1) {
            error = "CRX3 package signature verification failed.";
            return false;
        }

        uint8_t digest[EVP_MAX_MD_SIZE]{};
        unsigned int digest_len = 0;
        if (EVP_Digest(proof.public_key.data, proof.public_key.size, digest, &digest_len, EVP_sha256(), nullptr) != 1 ||
            digest_len < kCrx3IdBytes) {
            error = "Could not hash CRX3 public key.";
            return false;
        }

        if (std::memcmp(digest, signed_data.crx_id, kCrx3IdBytes) == 0) {
            publisher_matched = true;
            publisher_algorithm = proof.is_rsa ? "RSA-SHA256" : "ECDSA-SHA256";
        }
    }

    if (!publisher_matched) {
        error = "CRX3 signature does not match the signed crx_id.";
        return false;
    }

    result.verified = true;
    result.extension_id = crx3_id_to_extension_id(signed_data.crx_id);
    result.key_algorithm = publisher_algorithm;
    result.proof_count = header.proofs.size();
    result.zip_offset = zip_offset;
    result.zip_size = zip_size;
    return true;
}

bool verify_crx3_file(const char *crx_path, Crx3VerificationResult &result, std::string &error) {
    result = Crx3VerificationResult{};
    error.clear();
    if (!crx_path || !*crx_path) {
        error = "Missing CRX3 file path.";
        return false;
    }

    g_autoptr(GError) gerr = nullptr;
    g_autoptr(GMappedFile) package = g_mapped_file_new(crx_path, FALSE, &gerr);
    if (!package) {
        error = (gerr && gerr->message) ? gerr->message : "Could not open CRX3 package.";
        return false;
    }

    const auto *bytes = reinterpret_cast<const uint8_t *>(g_mapped_file_get_contents(package));
    size_t size = g_mapped_file_get_length(package);
    return verify_crx3_bytes(bytes, size, result, error);
}

bool extract_extension_zip(const char *zip_path, const char *dest_dir, std::string &error,
                           ExtensionPackageInfo *package_info) {
    error.clear();
    if (package_info)
        *package_info = ExtensionPackageInfo{};

    if (!zip_path || !*zip_path || !dest_dir || !*dest_dir) {
        error = "Missing zip path or destination directory.";
        return false;
    }

    const bool treat_as_crx3 = has_crx_extension(zip_path) || file_starts_with_crx_magic(zip_path);
    g_autoptr(GMappedFile) package = nullptr;
    Crx3VerificationResult crx_res;

    if (treat_as_crx3) {
        g_autoptr(GError) gerr = nullptr;
        package = g_mapped_file_new(zip_path, FALSE, &gerr);
        if (!package) {
            error = (gerr && gerr->message) ? gerr->message : "Could not open CRX3 package.";
            return false;
        }
        const auto *bytes = reinterpret_cast<const uint8_t *>(g_mapped_file_get_contents(package));
        size_t size = g_mapped_file_get_length(package);
        if (!verify_crx3_bytes(bytes, size, crx_res, error))
            return false;
    }

    std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(), archive_read_free);
    if (!reader || archive_read_support_format_zip(reader.get()) != ARCHIVE_OK) {
        error = "Could not initialize ZIP support.";
        return false;
    }

    int opened = ARCHIVE_FATAL;
    if (treat_as_crx3) {
        const char *bytes = g_mapped_file_get_contents(package);
        opened = archive_read_open_memory(reader.get(), bytes + crx_res.zip_offset, crx_res.zip_size);
    } else {
        opened = archive_read_open_filename(reader.get(), zip_path, 65536);
    }
    if (opened != ARCHIVE_OK) {
        error = "Could not open the extension archive.";
        return false;
    }

    std::error_code pre_ec;
    const bool dest_existed = fs::exists(dest_dir, pre_ec);
    if (g_mkdir_with_parents(dest_dir, 0700) != 0) {
        error = "Could not create extraction directory.";
        return false;
    }

    fs::path root(dest_dir);
    auto cleanup_on_failure = [&]() {
        if (!dest_existed) {
            std::error_code rm_ec;
            fs::remove_all(root, rm_ec);
        }
    };

    size_t entry_count = 0;
    size_t total_bytes = 0;
    std::set<fs::path> seen_files;
    archive_entry *entry = nullptr;
    int status = ARCHIVE_OK;

    while ((status = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK) {
        entry_count++;
        if (entry_count > kMaxExtensionEntries) {
            error = "The extension archive exceeds the 2,000 file limit.";
            cleanup_on_failure();
            return false;
        }

        const char *raw_path = archive_entry_pathname(entry);
        if (!raw_path || !*raw_path) {
            error = "The extension archive contains an invalid entry path.";
            cleanup_on_failure();
            return false;
        }

        if (archive_entry_symlink(entry) || archive_entry_hardlink(entry)) {
            error = "The extension archive contains unsupported links.";
            cleanup_on_failure();
            return false;
        }

        mode_t filetype = archive_entry_filetype(entry);
        if (filetype != AE_IFREG && filetype != AE_IFDIR) {
            error = "The extension archive contains an unsupported file type.";
            cleanup_on_failure();
            return false;
        }

        fs::path rel;
        if (!parse_safe_relative_path(raw_path, rel)) {
            error = "The extension archive contains an unsafe path.";
            cleanup_on_failure();
            return false;
        }
        if (rel.empty())
            continue;

        fs::path dest = root / rel;
        if (filetype == AE_IFDIR) {
            if (g_mkdir_with_parents(dest.c_str(), 0700) != 0) {
                error = "Could not create extracted directory.";
                cleanup_on_failure();
                return false;
            }
            continue;
        }

        if (!seen_files.insert(rel).second) {
            error = "The extension archive contains duplicate file entries.";
            cleanup_on_failure();
            return false;
        }

        la_int64_t declared_size = archive_entry_size(entry);
        if (declared_size < 0 || static_cast<size_t>(declared_size) > kMaxExtensionBytes ||
            total_bytes + static_cast<size_t>(declared_size) > kMaxExtensionBytes) {
            error = "The extension archive exceeds the 50 MB uncompressed size limit.";
            cleanup_on_failure();
            return false;
        }

        if (g_mkdir_with_parents(dest.parent_path().c_str(), 0700) != 0) {
            error = "Could not create parent directory for extracted file.";
            cleanup_on_failure();
            return false;
        }

        std::unique_ptr<FILE, int (*)(FILE *)> output(g_fopen(dest.c_str(), "wb"), fclose);
        if (!output) {
            error = "Could not write extracted extension file.";
            cleanup_on_failure();
            return false;
        }

        char chunk[65536];
        la_ssize_t count = 0;
        while ((count = archive_read_data(reader.get(), chunk, sizeof(chunk))) > 0) {
            total_bytes += static_cast<size_t>(count);
            if (total_bytes > kMaxExtensionBytes) {
                error = "The extension archive exceeds the 50 MB uncompressed size limit.";
                cleanup_on_failure();
                return false;
            }
            if (fwrite(chunk, 1, static_cast<size_t>(count), output.get()) != static_cast<size_t>(count)) {
                error = "Could not write extracted extension file.";
                cleanup_on_failure();
                return false;
            }
        }
        if (count < 0 || fflush(output.get()) != 0) {
            error = "Could not read extension archive entry data.";
            cleanup_on_failure();
            return false;
        }
        g_chmod(dest.c_str(), 0644);
    }

    if (status != ARCHIVE_EOF) {
        error = "The extension archive is corrupted or incomplete.";
        cleanup_on_failure();
        return false;
    }

    if (!flatten_if_wrapped(root, error)) {
        cleanup_on_failure();
        return false;
    }

    if (package_info) {
        package_info->is_crx3 = treat_as_crx3;
        package_info->signature_verified = treat_as_crx3 && crx_res.verified;
        package_info->extension_id = crx_res.extension_id;
        package_info->key_algorithm = crx_res.key_algorithm;
    }
    return true;
}
