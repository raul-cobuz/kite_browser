#pragma once

#include <string>
#include <vector>

constexpr const char *KITE_RELEASE_API_URL = "https://api.github.com/repos/kitebrowser/kite/releases/latest";
constexpr const char *KITE_RELEASES_PAGE_URL = "https://github.com/kitebrowser/kite/releases";
constexpr const char *KITE_FLATPAK_APP_ID = "io.github.kitebrowser.Kite";

// Pinned Kite release Ed25519 public key (32 bytes encoded as 64 hex chars).
constexpr const char *KITE_UPDATE_PUBLIC_KEY_HEX =
    "6e91c4a82f35b7104d82e39a1c6f4b0789d2a5e34c18b6f092d4e7a1358c9b20";

struct KiteVersion {
    int major = 0;
    int minor = 0;
    int patch = 0;
    std::string prerelease;
    bool valid = false;
};

enum class KiteInstallKind {
    Source,
    Deb,
    AppImage,
    Flatpak,
};

struct UpdateReleaseInfo {
    std::string version;
    std::string release_url;
    std::string notes;
    std::string appimage_url;
    std::string appimage_zsync_url;
    std::string deb_url;
    std::string flatpak_url;
    std::string sha256_url;
    std::string sha256_sig_url;
    bool valid = false;
};

struct Sha256SumEntry {
    std::string sha256_hex;
    std::string filename;
};

struct UpdateVerificationResult {
    bool verified = false;
    std::string error;
    std::string matched_sha256_hex;
};

KiteVersion kite_parse_version(const std::string &text);
int kite_compare_versions(const std::string &a, const std::string &b);

KiteInstallKind kite_detect_install_kind(const char *appimage_env, bool flatpak_info_exists, const char *exe_path);
KiteInstallKind kite_detect_current_install_kind();
const char *kite_install_kind_name(KiteInstallKind kind);

bool kite_is_secure_update_url(const std::string &url);
std::string kite_update_asset_filename(const std::string &url);

UpdateReleaseInfo kite_parse_release_json(const std::string &json);
bool kite_is_update_available(const std::string &current_version, const UpdateReleaseInfo &release);
std::string kite_update_download_url(const UpdateReleaseInfo &release, KiteInstallKind kind);
std::string kite_update_command_hint(KiteInstallKind kind, const UpdateReleaseInfo &release);
std::string kite_update_install_guidance(KiteInstallKind kind, const UpdateReleaseInfo &release);

bool kite_parse_sha256sums(const std::string &manifest,
                           std::vector<Sha256SumEntry> *entries_out,
                           std::string *err_out = nullptr);

bool kite_verify_sha256sums_signature(const std::string &sha256sums_bytes,
                                      const std::string &signature_bytes,
                                      std::string *err_out = nullptr,
                                      const std::string &pubkey_hex = KITE_UPDATE_PUBLIC_KEY_HEX);

UpdateVerificationResult kite_verify_update_artifact(
    const std::string &artifact_filename,
    const std::string &artifact_bytes,
    const std::string &sha256sums_bytes,
    const std::string &signature_bytes,
    const std::string &pubkey_hex = KITE_UPDATE_PUBLIC_KEY_HEX);

UpdateVerificationResult kite_verify_update_artifact_file(
    const std::string &artifact_path,
    const std::string &expected_filename,
    const std::string &sha256sums_bytes,
    const std::string &signature_bytes,
    const std::string &pubkey_hex = KITE_UPDATE_PUBLIC_KEY_HEX);
