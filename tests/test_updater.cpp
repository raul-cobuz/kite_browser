#include "updater_logic.h"

#include <glib.h>
#include <glib/gstdio.h>

#include <cstdio>
#include <string>
#include <vector>

extern "C" {
int sodium_init(void);
int crypto_sign_keypair(unsigned char *pk, unsigned char *sk);
int crypto_sign_detached(unsigned char *sig, unsigned long long *siglen_p,
                         const unsigned char *m, unsigned long long mlen,
                         const unsigned char *sk);
int crypto_hash_sha256(unsigned char *out, const unsigned char *in, unsigned long long inlen);
char *sodium_bin2hex(char *const hex, const size_t hex_maxlen,
                     const unsigned char *const bin, const size_t bin_len);
char *sodium_bin2base64(char *const b64, const size_t b64_maxlen,
                        const unsigned char *const bin, const size_t bin_len,
                        const int variant);
}

static constexpr size_t KITE_SIGN_PK_BYTES = 32;
static constexpr size_t KITE_SIGN_SK_BYTES = 64;
static constexpr size_t KITE_SIGN_BYTES = 64;
static constexpr size_t KITE_SHA256_BYTES = 32;
static constexpr int KITE_B64_VARIANT_ORIGINAL = 1;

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

static std::string to_hex(const unsigned char *buf, size_t len) {
    std::string hex(len * 2 + 1, '\0');
    sodium_bin2hex(&hex[0], hex.size(), buf, len);
    hex.resize(len * 2);
    return hex;
}

static std::string to_base64(const unsigned char *buf, size_t len) {
    char out[256] = {};
    sodium_bin2base64(out, sizeof(out), buf, len, KITE_B64_VARIANT_ORIGINAL);
    return std::string(out);
}

static std::string sha256_hex_of(const std::string &data) {
    unsigned char digest[KITE_SHA256_BYTES] = {};
    crypto_hash_sha256(digest, reinterpret_cast<const unsigned char *>(data.data()), data.size());
    return to_hex(digest, KITE_SHA256_BYTES);
}

static std::string sign_detached_raw(const std::string &msg, const unsigned char *sk) {
    unsigned char sig[KITE_SIGN_BYTES] = {};
    unsigned long long sig_len = 0;
    crypto_sign_detached(sig, &sig_len, reinterpret_cast<const unsigned char *>(msg.data()), msg.size(), sk);
    return std::string(reinterpret_cast<const char *>(sig), static_cast<size_t>(sig_len));
}

int main() {
    check(sodium_init() >= 0, "sodium_init");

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

    // HTTPS URL enforcement
    check(kite_is_secure_update_url("https://api.github.com/repos/kitebrowser/kite/releases/latest"),
          "https URL allowed");
    check(kite_is_secure_update_url("http://127.0.0.1:8080/releases/latest"),
          "http 127.0.0.1 allowed for local testing");
    check(kite_is_secure_update_url("http://localhost:9000/SHA256SUMS"),
          "http localhost allowed for local testing");
    check(!kite_is_secure_update_url("http://github.com/kitebrowser/kite/releases/latest"),
          "remote plain http URL rejected");
    check(!kite_is_secure_update_url("https://user:pass@github.com/file"),
          "URL with credentials rejected");
    check(!kite_is_secure_update_url("file:///tmp/SHA256SUMS"),
          "file:// URL rejected");
    check(!kite_is_secure_update_url(""), "empty URL rejected");

    // GitHub Release JSON parsing including signature URL and HTTPS enforcement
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
            },
            {
                "name": "SHA256SUMS.sig",
                "browser_download_url": "https://github.com/kitebrowser/kite/releases/download/v0.2.0/SHA256SUMS.sig"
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
    expect_str(rel.sha256_sig_url,
               "https://github.com/kitebrowser/kite/releases/download/v0.2.0/SHA256SUMS.sig",
               "release sha256_sig_url");

    // Insecure remote HTTP asset URLs must be stripped
    const std::string insecure_json = R"JSON({
        "tag_name": "v0.2.0",
        "html_url": "http://example.com/release",
        "assets": [
            {"name": "kite.deb", "browser_download_url": "http://example.com/kite.deb"},
            {"name": "SHA256SUMS", "browser_download_url": "http://example.com/SHA256SUMS"},
            {"name": "SHA256SUMS.ed25519", "browser_download_url": "https://example.com/SHA256SUMS.ed25519"}
        ]
    })JSON";
    UpdateReleaseInfo insecure_rel = kite_parse_release_json(insecure_json);
    check(insecure_rel.valid, "insecure_rel tag parsed");
    check(insecure_rel.release_url.empty(), "insecure html_url stripped");
    check(insecure_rel.deb_url.empty(), "insecure deb_url stripped");
    check(insecure_rel.sha256_url.empty(), "insecure sha256_url stripped");
    expect_str(insecure_rel.sha256_sig_url, "https://example.com/SHA256SUMS.ed25519", "https ed25519 sig kept");

    // Update availability
    check(kite_is_update_available("0.1.0", rel), "0.1.0 -> v0.2.0 update available");
    check(kite_is_update_available("0.2.0-beta.1", rel), "0.2.0-beta.1 -> v0.2.0 update available");
    check(!kite_is_update_available("0.2.0", rel), "0.2.0 -> v0.2.0 no update");
    check(!kite_is_update_available("0.3.0", rel), "0.3.0 -> v0.2.0 no update");

    // Download URL & verified per-package install guidance
    expect_str(kite_update_download_url(rel, KiteInstallKind::AppImage), rel.appimage_url, "AppImage download URL");
    expect_str(kite_update_download_url(rel, KiteInstallKind::Deb), rel.deb_url, "Deb download URL");
    expect_str(kite_update_download_url(rel, KiteInstallKind::Flatpak), rel.flatpak_url, "Flatpak download URL");
    expect_str(kite_update_download_url(rel, KiteInstallKind::Source), rel.release_url, "Source download URL");

    std::string flatpak_hint = kite_update_command_hint(KiteInstallKind::Flatpak, rel);
    std::string flatpak_guide = kite_update_install_guidance(KiteInstallKind::Flatpak, rel);
    check(flatpak_hint.find("flatpak update io.github.kitebrowser.Kite") != std::string::npos, "Flatpak hint");
    check(flatpak_guide.find("flatpak update io.github.kitebrowser.Kite") != std::string::npos &&
              flatpak_guide.find("SHA256SUMS") != std::string::npos,
          "Flatpak verified guidance");

    std::string appimage_hint = kite_update_command_hint(KiteInstallKind::AppImage, rel);
    std::string appimage_guide = kite_update_install_guidance(KiteInstallKind::AppImage, rel);
    check(appimage_hint.find("SHA256SUMS") != std::string::npos &&
              appimage_hint.find("chmod +x") != std::string::npos &&
              appimage_hint.find("appimageupdate") != std::string::npos,
          "AppImage hint requires verification");
    check(appimage_guide.find("SHA256SUMS") != std::string::npos &&
              appimage_guide.find("Ed25519") != std::string::npos &&
              appimage_guide.find("chmod +x") != std::string::npos &&
              appimage_guide.find("appimageupdate") != std::string::npos,
          "AppImage verified guidance");

    std::string deb_hint = kite_update_command_hint(KiteInstallKind::Deb, rel);
    std::string deb_guide = kite_update_install_guidance(KiteInstallKind::Deb, rel);
    check(deb_hint.find("curl -LO") == std::string::npos, "Deb hint must not suggest blind curl -LO");
    check(deb_hint.find("SHA256SUMS") != std::string::npos && deb_hint.find("apt install") != std::string::npos,
          "Deb hint requires verification");
    check(deb_guide.find("curl -LO") == std::string::npos &&
              deb_guide.find("apt upgrade") != std::string::npos &&
              deb_guide.find("dpkg-sig") != std::string::npos &&
              deb_guide.find("SHA256SUMS") != std::string::npos,
          "Deb verified guidance");

    // Invalid JSON handling
    check(!kite_parse_release_json("").valid, "empty json invalid");
    check(!kite_parse_release_json("{bad json").valid, "malformed json invalid");
    check(!kite_parse_release_json(R"({"tag_name":"not-a-version"})").valid, "invalid tag_name invalid");

    // Ed25519 signature + SHA256SUMS verification tests
    unsigned char pk[KITE_SIGN_PK_BYTES] = {};
    unsigned char sk[KITE_SIGN_SK_BYTES] = {};
    crypto_sign_keypair(pk, sk);
    std::string pk_hex = to_hex(pk, KITE_SIGN_PK_BYTES);

    unsigned char other_pk[KITE_SIGN_PK_BYTES] = {};
    unsigned char other_sk[KITE_SIGN_SK_BYTES] = {};
    crypto_sign_keypair(other_pk, other_sk);
    std::string other_pk_hex = to_hex(other_pk, KITE_SIGN_PK_BYTES);

    const std::string artifact_name = "kite-browser_0.2.0_amd64.deb";
    const std::string artifact_bytes = "DEB-PAYLOAD-0.2.0-VERIFIED-BYTES";
    const std::string artifact_sha = sha256_hex_of(artifact_bytes);
    const std::string sha256sums =
        artifact_sha + "  " + artifact_name + "\n" +
        sha256_hex_of("OTHER") + " *Kite-0.2.0-x86_64.AppImage\n";

    const std::string raw_sig = sign_detached_raw(sha256sums, sk);
    const std::string hex_sig = to_hex(reinterpret_cast<const unsigned char *>(raw_sig.data()), raw_sig.size());
    const std::string b64_sig = to_base64(reinterpret_cast<const unsigned char *>(raw_sig.data()), raw_sig.size());

    // Valid raw, hex, and base64 signatures pass
    UpdateVerificationResult res_raw =
        kite_verify_update_artifact(artifact_name, artifact_bytes, sha256sums, raw_sig, pk_hex);
    check(res_raw.verified && res_raw.matched_sha256_hex == artifact_sha, "valid artifact + raw sig passes");

    UpdateVerificationResult res_hex =
        kite_verify_update_artifact(artifact_name, artifact_bytes, sha256sums, hex_sig + "\n", pk_hex);
    check(res_hex.verified && res_hex.matched_sha256_hex == artifact_sha, "valid artifact + hex sig passes");

    UpdateVerificationResult res_b64 =
        kite_verify_update_artifact(artifact_name, artifact_bytes, sha256sums, b64_sig, pk_hex);
    check(res_b64.verified && res_b64.matched_sha256_hex == artifact_sha, "valid artifact + base64 sig passes");

    // Tampered artifact bytes -> fails closed
    std::string tampered_bytes = artifact_bytes;
    tampered_bytes[0] ^= 0x01;
    UpdateVerificationResult res_tampered_art =
        kite_verify_update_artifact(artifact_name, tampered_bytes, sha256sums, raw_sig, pk_hex);
    check(!res_tampered_art.verified && !res_tampered_art.error.empty(), "tampered artifact fails closed");

    // Tampered SHA256SUMS -> fails closed
    std::string tampered_sums = sha256sums;
    tampered_sums[0] = (tampered_sums[0] == 'a') ? 'b' : 'a';
    UpdateVerificationResult res_tampered_sums =
        kite_verify_update_artifact(artifact_name, artifact_bytes, tampered_sums, raw_sig, pk_hex);
    check(!res_tampered_sums.verified && !res_tampered_sums.error.empty(), "tampered SHA256SUMS fails closed");

    // Missing SHA256SUMS / missing signature -> fails closed
    check(!kite_verify_update_artifact(artifact_name, artifact_bytes, "", raw_sig, pk_hex).verified,
          "empty SHA256SUMS fails closed");
    check(!kite_verify_update_artifact(artifact_name, artifact_bytes, sha256sums, "", pk_hex).verified,
          "empty signature fails closed");
    check(!kite_verify_update_artifact(artifact_name, artifact_bytes, sha256sums, "short-sig", pk_hex).verified,
          "malformed signature fails closed");

    // Wrong signing key -> fails closed
    check(!kite_verify_update_artifact(artifact_name, artifact_bytes, sha256sums, raw_sig, other_pk_hex).verified,
          "wrong public key fails closed");

    // Missing artifact entry from signed SHA256SUMS -> fails closed
    check(!kite_verify_update_artifact("missing-file.deb", artifact_bytes, sha256sums, raw_sig, pk_hex).verified,
          "missing artifact entry fails closed");

    // Malformed manifest & path traversal entries -> fail closed even if signed
    const std::string malformed_sums = "not-a-64-hex-digest  " + artifact_name + "\n";
    check(!kite_verify_update_artifact(artifact_name, artifact_bytes, malformed_sums,
                                       sign_detached_raw(malformed_sums, sk), pk_hex)
               .verified,
          "malformed SHA256SUMS line fails closed");

    const std::string traversal_sums_1 = artifact_sha + "  ../" + artifact_name + "\n";
    check(!kite_verify_update_artifact("../" + artifact_name, artifact_bytes, traversal_sums_1,
                                       sign_detached_raw(traversal_sums_1, sk), pk_hex)
               .verified,
          "path traversal .. in SHA256SUMS fails closed");

    const std::string traversal_sums_2 = artifact_sha + "  sub/" + artifact_name + "\n";
    check(!kite_verify_update_artifact("sub/" + artifact_name, artifact_bytes, traversal_sums_2,
                                       sign_detached_raw(traversal_sums_2, sk), pk_hex)
               .verified,
          "slash in SHA256SUMS filename fails closed");

    std::vector<Sha256SumEntry> parsed_entries;
    std::string parse_err;
    check(!kite_parse_sha256sums(artifact_sha + "  ..\\evil.deb\n", &parsed_entries, &parse_err),
          "backslash in SHA256SUMS rejected");
    check(!kite_parse_sha256sums(artifact_sha.substr(0, 63) + "  short.deb\n", &parsed_entries, &parse_err),
          "63-char digest rejected");

    // File-based verification: valid kept, tampered/unverified deleted immediately
    gchar *tmp_dir = g_dir_make_tmp("kite-updater-test-XXXXXX", nullptr);
    check(tmp_dir != nullptr, "temp dir created");
    if (tmp_dir) {
        gchar *valid_path = g_build_filename(tmp_dir, artifact_name.c_str(), nullptr);
        check(g_file_set_contents(valid_path, artifact_bytes.data(), static_cast<gssize>(artifact_bytes.size()),
                                  nullptr),
              "valid artifact file written");
        UpdateVerificationResult file_ok =
            kite_verify_update_artifact_file(valid_path, artifact_name, sha256sums, raw_sig, pk_hex);
        check(file_ok.verified && file_ok.matched_sha256_hex == artifact_sha, "file verification passes");
        check(g_file_test(valid_path, G_FILE_TEST_IS_REGULAR), "verified file kept on disk");
        g_unlink(valid_path);

        // Tampered file must fail closed AND be deleted
        check(g_file_set_contents(valid_path, tampered_bytes.data(), static_cast<gssize>(tampered_bytes.size()),
                                  nullptr),
              "tampered artifact file written");
        UpdateVerificationResult file_bad =
            kite_verify_update_artifact_file(valid_path, artifact_name, sha256sums, raw_sig, pk_hex);
        check(!file_bad.verified && !file_bad.error.empty(), "tampered file fails closed");
        check(!g_file_test(valid_path, G_FILE_TEST_EXISTS), "tampered file deleted immediately");

        // Valid bytes with bad signature must also delete file
        check(g_file_set_contents(valid_path, artifact_bytes.data(), static_cast<gssize>(artifact_bytes.size()),
                                  nullptr),
              "artifact file written for bad sig test");
        UpdateVerificationResult file_bad_sig =
            kite_verify_update_artifact_file(valid_path, artifact_name, sha256sums, raw_sig, other_pk_hex);
        check(!file_bad_sig.verified, "wrong key rejects file");
        check(!g_file_test(valid_path, G_FILE_TEST_EXISTS), "unverified file deleted immediately");

        g_free(valid_path);
        g_rmdir(tmp_dir);
        g_free(tmp_dir);
    }

    if (failures) {
        std::fprintf(stderr, "%d updater test(s) failed\n", failures);
        return 1;
    }
    return 0;
}
