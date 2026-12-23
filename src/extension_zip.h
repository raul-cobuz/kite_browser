#pragma once

#include <string>

// Safely extracts an ZIP or local CRX3 payload (signature unchecked) into dest_dir using libarchive.
// Rejects path traversal, symlinks, hardlinks, special files, and oversized
// archives, and flattens single-top-level-directory wrapped archives so
// manifest.json ends up at dest_dir/manifest.json.
bool extract_extension_zip(const char *zip_path, const char *dest_dir, std::string &error);
