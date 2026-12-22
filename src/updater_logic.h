#pragma once

#include <string>

constexpr const char *KITE_RELEASE_API_URL = "https://api.github.com/repos/kitebrowser/kite/releases/latest";
constexpr const char *KITE_RELEASES_PAGE_URL = "https://github.com/kitebrowser/kite/releases";
constexpr const char *KITE_FLATPAK_APP_ID = "io.github.kitebrowser.Kite";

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
    bool valid = false;
};

KiteVersion kite_parse_version(const std::string &text);
int kite_compare_versions(const std::string &a, const std::string &b);

KiteInstallKind kite_detect_install_kind(const char *appimage_env, bool flatpak_info_exists, const char *exe_path);
KiteInstallKind kite_detect_current_install_kind();
const char *kite_install_kind_name(KiteInstallKind kind);

UpdateReleaseInfo kite_parse_release_json(const std::string &json);
bool kite_is_update_available(const std::string &current_version, const UpdateReleaseInfo &release);
std::string kite_update_download_url(const UpdateReleaseInfo &release, KiteInstallKind kind);
std::string kite_update_command_hint(KiteInstallKind kind, const UpdateReleaseInfo &release);
