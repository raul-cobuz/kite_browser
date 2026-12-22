#include "updater_logic.h"

#include <cstdio>
#include <string>

static int failures = 0;

static void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

static void expect_str(const std::string &actual, const std::string &expected, const char *label) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n", label, expected.c_str(), actual.c_str());
        failures++;
    }
}

static void expect_int(int actual, int expected, const char *label) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected: %d\n  actual:   %d\n", label, expected, actual);
        failures++;
    }
}

int main() {
    // Version parsing
    KiteVersion v1 = kite_parse_version("0.1.0");
    check(v1.valid && v1.major == 0 && v1.minor == 1 && v1.patch == 0 && v1.prerelease.empty(),
          "parse 0.1.0");

    KiteVersion v2 = kite_parse_version("v0.2.0");
    check(v2.valid && v2.major == 0 && v2.minor == 2 && v2.patch == 0 && v2.prerelease.empty(),
          "parse v0.2.0");

    KiteVersion v3 = kite_parse_version("  V1.12.3-beta.1+build.9 ");
    check(v3.valid && v3.major == 1 && v3.minor == 12 && v3.patch == 3 && v3.prerelease == "beta.1",
          "parse V1.12.3-beta.1+build.9");

    check(!kite_parse_version("").valid, "empty version invalid");
    check(!kite_parse_version("abc").valid, "non-numeric version invalid");
    check(!kite_parse_version("0.2").valid, "two-part version invalid");
    check(!kite_parse_version("0.2.0-").valid, "trailing dash invalid");
    check(!kite_parse_version("1.2.3.4").valid, "four-part version invalid");

    // Version comparisons
    expect_int(kite_compare_versions("0.1.0", "0.2.0"), -1, "0.1.0 < 0.2.0");
    expect_int(kite_compare_versions("v0.2.0", "0.2.0"), 0, "v0.2.0 == 0.2.0");
    expect_int(kite_compare_versions("0.10.0", "0.2.0"), 1, "0.10.0 > 0.2.0");
    expect_int(kite_compare_versions("0.2.0-beta.1", "0.2.0"), -1, "prerelease < release");
    expect_int(kite_compare_versions("0.2.0", "0.2.0-beta.1"), 1, "release > prerelease");
    expect_int(kite_compare_versions("0.2.0-alpha.2", "0.2.0-alpha.10"), -1, "numeric prerelease segment");
    expect_int(kite_compare_versions("0.2.0-1", "0.2.0-alpha"), -1, "numeric prerelease < alpha");
    expect_int(kite_compare_versions("0.2.0-beta", "0.2.0-beta.1"), -1, "shorter prerelease < longer");

    // Install kind detection
    check(kite_detect_install_kind("/tmp/Kite.AppImage", false, "/tmp/.mount_Kite/usr/bin/kite") ==
              KiteInstallKind::AppImage,
          "detect AppImage via env");
    check(kite_detect_install_kind(nullptr, true, "/app/bin/kite") == KiteInstallKind::Flatpak,
          "detect Flatpak via /.flatpak-info");
    check(kite_detect_install_kind("", false, "/app/bin/kite") == KiteInstallKind::Flatpak,
          "detect Flatpak via /app/ path");
    check(kite_detect_install_kind(nullptr, false, "/usr/bin/kite") == KiteInstallKind::Deb,
          "detect Deb via /usr/bin/kite");
    check(kite_detect_install_kind(nullptr, false, "/home/user/.local/bin/kite") == KiteInstallKind::Source,
          "detect Source via ~/.local/bin");
    check(kite_detect_install_kind(nullptr, false, nullptr) == KiteInstallKind::Source,
          "detect Source on null path");

    // GitHub Release JSON parsing
    const std::string release_json = R"JSON({
        "tag_name": "v0.2.0",
        "html_url": "https://github.com/kitebrowser/kite/releases/tag/v0.2.0",
        "body": "Bug fixes and localization.",
        "assets": [
            {
                "name": "Kite-0.2.0-x86_64.AppImage.zsync",
                "browser_download_url": "https://github.com/kitebrowser/kite/releases/download/v0.2.0/Kite-0.2.0-x86_64.AppImage.zsync"
            },
            {
                "name": "Kite-0.2.0-x86_64.AppImage",
                "browser_download_url": "https://github.com/kitebrowser/kite/releases/download/v0.2.0/Kite-0.2.0-x86_64.AppImage"
            },
            {
                "name": "kite-browser_0.2.0_amd64.deb",
                "browser_download_url": "https://github.com/kitebrowser/kite/releases/download/v0.2.0/kite-browser_0.2.0_amd64.deb"
            },
            {
                "name": "Kite-0.2.0.flatpak",
                "browser_download_url": "https://github.com/kitebrowser/kite/releases/download/v0.2.0/Kite-0.2.0.flatpak"
            },
            {
                "name": "SHA256SUMS",
                "browser_download_url": "https://github.com/kitebrowser/kite/releases/download/v0.2.0/SHA256SUMS"
            }
        ]
    })JSON";

    UpdateReleaseInfo rel = kite_parse_release_json(release_json);
    check(rel.valid, "release json valid");
    expect_str(rel.version, "v0.2.0", "release tag_name");
    expect_str(rel.release_url, "https://github.com/kitebrowser/kite/releases/tag/v0.2.0", "release html_url");
    expect_str(rel.notes, "Bug fixes and localization.", "release notes");
    expect_str(rel.appimage_url,
               "https://github.com/kitebrowser/kite/releases/download/v0.2.0/Kite-0.2.0-x86_64.AppImage",
               "release appimage_url");
    expect_str(rel.appimage_zsync_url,
               "https://github.com/kitebrowser/kite/releases/download/v0.2.0/Kite-0.2.0-x86_64.AppImage.zsync",
               "release appimage_zsync_url");
    expect_str(rel.deb_url,
               "https://github.com/kitebrowser/kite/releases/download/v0.2.0/kite-browser_0.2.0_amd64.deb",
               "release deb_url");
    expect_str(rel.flatpak_url,
               "https://github.com/kitebrowser/kite/releases/download/v0.2.0/Kite-0.2.0.flatpak",
               "release flatpak_url");
    expect_str(rel.sha256_url,
               "https://github.com/kitebrowser/kite/releases/download/v0.2.0/SHA256SUMS",
               "release sha256_url");

    // Update availability
    check(kite_is_update_available("0.1.0", rel), "0.1.0 -> v0.2.0 update available");
    check(kite_is_update_available("0.2.0-beta.1", rel), "0.2.0-beta.1 -> v0.2.0 update available");
    check(!kite_is_update_available("0.2.0", rel), "0.2.0 -> v0.2.0 no update");
    check(!kite_is_update_available("0.3.0", rel), "0.3.0 -> v0.2.0 no update");

    // Download URL & command hints per install kind
    expect_str(kite_update_download_url(rel, KiteInstallKind::AppImage), rel.appimage_url, "AppImage download URL");
    expect_str(kite_update_download_url(rel, KiteInstallKind::Deb), rel.deb_url, "Deb download URL");
    expect_str(kite_update_download_url(rel, KiteInstallKind::Flatpak), rel.flatpak_url, "Flatpak download URL");
    expect_str(kite_update_download_url(rel, KiteInstallKind::Source), rel.release_url, "Source download URL");

    check(kite_update_command_hint(KiteInstallKind::Flatpak, rel).find("flatpak update io.github.kitebrowser.Kite") !=
              std::string::npos,
          "Flatpak hint");
    check(kite_update_command_hint(KiteInstallKind::AppImage, rel).find("appimageupdate") != std::string::npos,
          "AppImage hint");
    std::string deb_hint = kite_update_command_hint(KiteInstallKind::Deb, rel);
    check(deb_hint.find("curl -LO") != std::string::npos && deb_hint.find("apt install") != std::string::npos,
          "Deb hint");

    // Invalid JSON handling
    check(!kite_parse_release_json("").valid, "empty json invalid");
    check(!kite_parse_release_json("{bad json").valid, "malformed json invalid");
    check(!kite_parse_release_json(R"({"tag_name":"not-a-version"})").valid, "invalid tag_name invalid");

    if (failures) {
        std::fprintf(stderr, "%d updater test(s) failed\n", failures);
        return 1;
    }
    return 0;
}
