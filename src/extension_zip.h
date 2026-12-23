#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct Crx3VerificationResult {
    bool verified = false;
    std::string extension_id;
    std::string key_algorithm;
    size_t proof_count = 0;
    size_t zip_offset = 0;
    size_t zip_size = 0;
};

struct ExtensionPackageInfo {
    bool is_crx3 = false;
    bool signature_verified = false;
    std::string extension_id;
    std::string key_algorithm;
};

// Maps a 16-byte CRX3 crx_id into the standard 32-character Chrome extension ID (a-p).
std::string crx3_id_to_extension_id(const uint8_t crx_id[16]);

// Parses and cryptographically verifies a CRX3 buffer (RSA-SHA256 / ECDSA-SHA256).
bool verify_crx3_bytes(const uint8_t *data, size_t size, Crx3VerificationResult &result, std::string &error);

// Memory-maps and verifies a local CRX3 file without extracting any payload.
bool verify_crx3_file(const char *crx_path, Crx3VerificationResult &result, std::string &error);

// Safely extracts a ZIP or verified CRX3 payload into dest_dir using libarchive.
// CRX3 packages are verified before any extraction directory or payload file is written.
// Rejects path traversal, symlinks, hardlinks, special files, and oversized
// archives, and flattens single-top-level-directory wrapped archives so
// manifest.json ends up at dest_dir/manifest.json.
bool extract_extension_zip(const char *zip_path, const char *dest_dir, std::string &error,
                           ExtensionPackageInfo *package_info = nullptr);
