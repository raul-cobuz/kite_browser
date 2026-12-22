#include "updater_logic.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <jsc/jsc.h>
#include <sodium.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

namespace {

std::string trim_copy(const std::string &s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
        start++;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])))
        end--;
    return s.substr(start, end - start);
}

std::string to_lower_ascii(std::string s) {
    for (char &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool starts_with_ci(const std::string &value, const std::string &prefix) {
    if (value.size() < prefix.size())
        return false;
    return to_lower_ascii(value.substr(0, prefix.size())) == to_lower_ascii(prefix);
}

bool ends_with_ci(const std::string &value, const std::string &suffix) {
    if (value.size() < suffix.size())
        return false;
    std::string tail = to_lower_ascii(value.substr(value.size() - suffix.size()));
    return tail == to_lower_ascii(suffix);
}

bool is_all_digits(const std::string &s) {
    if (s.empty())
        return false;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

bool is_all_hex(const std::string &s) {
    if (s.empty())
        return false;
    for (char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

bool parse_nonneg_int(const std::string &s, int &out) {
    if (!is_all_digits(s))
        return false;
    char *end = nullptr;
    unsigned long val = std::strtoul(s.c_str(), &end, 10);
    if (!end || *end != '\0' || val > static_cast<unsigned long>(INT_MAX))
        return false;
    out = static_cast<int>(val);
    return true;
}

std::vector<std::string> split_char(const std::string &s, char delim) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = s.find(delim, start);
        if (pos == std::string::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

int compare_numeric_strings(const std::string &a, const std::string &b) {
    size_t ia = 0;
    while (ia + 1 < a.size() && a[ia] == '0')
        ia++;
    size_t ib = 0;
    while (ib + 1 < b.size() && b[ib] == '0')
        ib++;
    std::string na = a.substr(ia);
    std::string nb = b.substr(ib);
    if (na.size() != nb.size())
        return na.size() < nb.size() ? -1 : 1;
    if (na == nb)
        return 0;
    return na < nb ? -1 : 1;
}

int compare_prerelease(const std::string &a, const std::string &b) {
    if (a.empty() && b.empty())
        return 0;
    if (a.empty())
        return 1;
    if (b.empty())
        return -1;

    std::vector<std::string> pa = split_char(a, '.');
    std::vector<std::string> pb = split_char(b, '.');
    size_t count = std::min(pa.size(), pb.size());
    for (size_t i = 0; i < count; ++i) {
        bool da = is_all_digits(pa[i]);
        bool db = is_all_digits(pb[i]);
        if (da && db) {
            int cmp = compare_numeric_strings(pa[i], pb[i]);
            if (cmp != 0)
                return cmp;
        } else if (da != db) {
            return da ? -1 : 1;
        } else if (pa[i] != pb[i]) {
            return pa[i] < pb[i] ? -1 : 1;
        }
    }
    if (pa.size() == pb.size())
        return 0;
    return pa.size() < pb.size() ? -1 : 1;
}

std::string jsc_prop_string(JSCValue *obj, const char *prop) {
    if (!obj || !jsc_value_is_object(obj))
        return "";
    JSCValue *val = jsc_value_object_get_property(obj, prop);
    std::string out;
    if (val && jsc_value_is_string(val)) {
        gchar *text = jsc_value_to_string(val);
        if (text) {
            out = text;
            g_free(text);
        }
    }
    if (val)
        g_object_unref(val);
    return out;
}

std::string url_basename(const std::string &url) {
    size_t q = url.find_first_of("?#");
    std::string clean = q == std::string::npos ? url : url.substr(0, q);
    size_t slash = clean.find_last_of('/');
    return slash == std::string::npos ? clean : clean.substr(slash + 1);
}

int sha256sums_sig_priority(const std::string &lower_name) {
    if (lower_name.find("sha256sums") == std::string::npos)
        return 0;
    if (ends_with_ci(lower_name, ".ed25519"))
        return 3;
    if (ends_with_ci(lower_name, ".sig"))
        return 2;
    if (ends_with_ci(lower_name, ".asc"))
        return 1;
    return 0;
}

bool is_sha256sums_manifest_name(const std::string &lower_name) {
    if (lower_name == "sha256sums" || lower_name == "sha256sums.txt")
        return true;
    if (lower_name.find("sha256sums") == std::string::npos)
        return false;
    return !ends_with_ci(lower_name, ".sig") && !ends_with_ci(lower_name, ".ed25519") &&
           !ends_with_ci(lower_name, ".asc") && !ends_with_ci(lower_name, ".gpg") &&
           !ends_with_ci(lower_name, ".minisig");
}

bool is_safe_manifest_filename(const std::string &name) {
    if (name.empty() || name == "." || name == "..")
        return false;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos)
        return false;
    if (name.find("..") != std::string::npos)
        return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7f)
            return false;
    }
    return true;
}

void set_error(std::string *err_out, const std::string &msg) {
    if (err_out)
        *err_out = msg;
}

bool decode_ed25519_pubkey(const std::string &pubkey_hex, unsigned char pk_out[crypto_sign_PUBLICKEYBYTES],
                           std::string *err_out) {
    if (pubkey_hex.size() != crypto_sign_PUBLICKEYBYTES * 2 || !is_all_hex(pubkey_hex)) {
        set_error(err_out, "Invalid release signing public key format.");
        return false;
    }
    size_t bin_len = 0;
    const char *hex_end = nullptr;
    if (sodium_hex2bin(pk_out, crypto_sign_PUBLICKEYBYTES, pubkey_hex.data(), pubkey_hex.size(), nullptr, &bin_len,
                       &hex_end) != 0 ||
        bin_len != crypto_sign_PUBLICKEYBYTES || hex_end != pubkey_hex.data() + pubkey_hex.size()) {
        set_error(err_out, "Failed to decode release signing public key.");
        return false;
    }
    return true;
}

bool decode_ed25519_signature(const std::string &signature_bytes, unsigned char sig_out[crypto_sign_BYTES],
                              std::string *err_out) {
    if (signature_bytes.empty()) {
        set_error(err_out, "SHA256SUMS signature is missing or empty.");
        return false;
    }

    if (signature_bytes.size() == crypto_sign_BYTES) {
        std::copy(signature_bytes.begin(), signature_bytes.end(), sig_out);
        return true;
    }

    std::string trimmed = trim_copy(signature_bytes);
    if (trimmed.size() == crypto_sign_BYTES * 2 && is_all_hex(trimmed)) {
        size_t bin_len = 0;
        const char *hex_end = nullptr;
        if (sodium_hex2bin(sig_out, crypto_sign_BYTES, trimmed.data(), trimmed.size(), nullptr, &bin_len, &hex_end) ==
                0 &&
            bin_len == crypto_sign_BYTES && hex_end == trimmed.data() + trimmed.size()) {
            return true;
        }
    }

    if (trimmed.size() >= 86 && trimmed.size() <= 88) {
        const int variants[] = {
            sodium_base64_VARIANT_ORIGINAL,
            sodium_base64_VARIANT_ORIGINAL_NO_PADDING,
            sodium_base64_VARIANT_URLSAFE,
            sodium_base64_VARIANT_URLSAFE_NO_PADDING,
        };
        for (int variant : variants) {
            size_t bin_len = 0;
            const char *b64_end = nullptr;
            if (sodium_base642bin(sig_out, crypto_sign_BYTES, trimmed.data(), trimmed.size(), nullptr, &bin_len,
                                  &b64_end, variant) == 0 &&
                bin_len == crypto_sign_BYTES && b64_end == trimmed.data() + trimmed.size()) {
                return true;
            }
        }
    }

    set_error(err_out, "Unsupported or malformed Ed25519 signature encoding.");
    return false;
}

void remove_unverified_file(const std::string &path) {
    if (!path.empty() && g_file_test(path.c_str(), G_FILE_TEST_EXISTS))
        g_unlink(path.c_str());
}

bool find_sha256sums_entry(const std::vector<Sha256SumEntry> &entries, const std::string &filename,
                           std::string &hex_out) {
    for (const auto &entry : entries) {
        if (entry.filename == filename) {
            hex_out = entry.sha256_hex;
            return true;
        }
    }
    return false;
}

} // namespace

KiteVersion kite_parse_version(const std::string &text) {
    KiteVersion v;
    std::string s = trim_copy(text);
    if (s.empty())
        return v;
    if (s[0] == 'v' || s[0] == 'V')
        s.erase(0, 1);

    size_t plus = s.find('+');
    if (plus != std::string::npos)
        s = s.substr(0, plus);

    size_t dash = s.find('-');
    std::string core = dash == std::string::npos ? s : s.substr(0, dash);
    std::string pre = dash == std::string::npos ? "" : s.substr(dash + 1);
    if (dash != std::string::npos && pre.empty())
        return v;

    std::vector<std::string> parts = split_char(core, '.');
    if (parts.size() != 3)
        return v;

    int maj = 0, min = 0, pat = 0;
    if (!parse_nonneg_int(parts[0], maj) || !parse_nonneg_int(parts[1], min) || !parse_nonneg_int(parts[2], pat))
        return v;

    v.major = maj;
    v.minor = min;
    v.patch = pat;
    v.prerelease = pre;
    v.valid = true;
    return v;
}

int kite_compare_versions(const std::string &a, const std::string &b) {
    KiteVersion va = kite_parse_version(a);
    KiteVersion vb = kite_parse_version(b);
    if (!va.valid && !vb.valid)
        return 0;
    if (!va.valid)
        return -1;
    if (!vb.valid)
        return 1;

    if (va.major != vb.major)
        return va.major < vb.major ? -1 : 1;
    if (va.minor != vb.minor)
        return va.minor < vb.minor ? -1 : 1;
    if (va.patch != vb.patch)
        return va.patch < vb.patch ? -1 : 1;
    return compare_prerelease(va.prerelease, vb.prerelease);
}

KiteInstallKind kite_detect_install_kind(const char *appimage_env, bool flatpak_info_exists, const char *exe_path) {
    if (appimage_env && *appimage_env)
        return KiteInstallKind::AppImage;
    if (flatpak_info_exists)
        return KiteInstallKind::Flatpak;
    if (exe_path && *exe_path) {
        std::string path(exe_path);
        if (path.rfind("/app/", 0) == 0)
            return KiteInstallKind::Flatpak;
        if (path.rfind("/usr/bin/", 0) == 0)
            return KiteInstallKind::Deb;
    }
    return KiteInstallKind::Source;
}

KiteInstallKind kite_detect_current_install_kind() {
    char exe_buf[PATH_MAX];
    const char *exe = nullptr;
    ssize_t len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (len > 0) {
        exe_buf[len] = '\0';
        exe = exe_buf;
    }
    return kite_detect_install_kind(g_getenv("APPIMAGE"), g_file_test("/.flatpak-info", G_FILE_TEST_EXISTS), exe);
}

const char *kite_install_kind_name(KiteInstallKind kind) {
    switch (kind) {
    case KiteInstallKind::Source:
        return "Source";
    case KiteInstallKind::Deb:
        return "Debian package (.deb)";
    case KiteInstallKind::AppImage:
        return "AppImage";
    case KiteInstallKind::Flatpak:
        return "Flatpak";
    }
    return "Source";
}

bool kite_is_secure_update_url(const std::string &url) {
    if (url.empty())
        return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f)
            return false;
    }

    bool is_https = starts_with_ci(url, "https://");
    bool is_http = !is_https && starts_with_ci(url, "http://");
    if (!is_https && !is_http)
        return false;

    size_t auth_start = is_https ? 8 : 7;
    size_t auth_end = url.find_first_of("/?#", auth_start);
    std::string authority =
        auth_end == std::string::npos ? url.substr(auth_start) : url.substr(auth_start, auth_end - auth_start);
    if (authority.empty() || authority.find('@') != std::string::npos)
        return false;

    std::string host;
    if (authority[0] == '[') {
        size_t close = authority.find(']');
        if (close == std::string::npos)
            return false;
        host = to_lower_ascii(authority.substr(0, close + 1));
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':' || !is_all_digits(authority.substr(close + 2)))
                return false;
        }
    } else {
        size_t colon = authority.find(':');
        if (colon != std::string::npos) {
            std::string port = authority.substr(colon + 1);
            if (!is_all_digits(port))
                return false;
            host = to_lower_ascii(authority.substr(0, colon));
        } else {
            host = to_lower_ascii(authority);
        }
    }

    if (host.empty())
        return false;
    if (is_https)
        return true;

    return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

std::string kite_update_asset_filename(const std::string &url) {
    return url_basename(url);
}

UpdateReleaseInfo kite_parse_release_json(const std::string &json) {
    UpdateReleaseInfo info;
    if (json.empty())
        return info;

    JSCContext *ctx = jsc_context_new();
    JSCValue *root = jsc_value_new_from_json(ctx, json.c_str());
    JSCException *exc = jsc_context_get_exception(ctx);
    if (!exc && root && jsc_value_is_object(root)) {
        info.version = trim_copy(jsc_prop_string(root, "tag_name"));
        std::string html_url = trim_copy(jsc_prop_string(root, "html_url"));
        if (kite_is_secure_update_url(html_url))
            info.release_url = html_url;
        info.notes = jsc_prop_string(root, "body");

        int sig_priority = 0;
        JSCValue *assets = jsc_value_object_get_property(root, "assets");
        if (assets && jsc_value_is_array(assets)) {
            JSCValue *len_val = jsc_value_object_get_property(assets, "length");
            int len = len_val && jsc_value_is_number(len_val) ? jsc_value_to_int32(len_val) : 0;
            if (len_val)
                g_object_unref(len_val);

            for (int i = 0; i < len; ++i) {
                JSCValue *asset = jsc_value_object_get_property_at_index(assets, static_cast<guint>(i));
                if (asset && jsc_value_is_object(asset)) {
                    std::string dl = trim_copy(jsc_prop_string(asset, "browser_download_url"));
                    std::string name = trim_copy(jsc_prop_string(asset, "name"));
                    if (!dl.empty() && kite_is_secure_update_url(dl)) {
                        std::string dl_base = url_basename(dl);
                        std::string match_target = name.empty() ? dl_base : name;
                        std::string lower_base = to_lower_ascii(match_target);

                        int prio = sha256sums_sig_priority(lower_base);
                        if (prio == 0 && !dl_base.empty())
                            prio = sha256sums_sig_priority(to_lower_ascii(dl_base));

                        if (prio > 0) {
                            if (prio > sig_priority) {
                                info.sha256_sig_url = dl;
                                sig_priority = prio;
                            }
                        } else if (is_sha256sums_manifest_name(lower_base) ||
                                   is_sha256sums_manifest_name(to_lower_ascii(dl_base))) {
                            info.sha256_url = dl;
                        } else if (ends_with_ci(match_target, ".AppImage.zsync") ||
                                   ends_with_ci(dl_base, ".AppImage.zsync")) {
                            info.appimage_zsync_url = dl;
                        } else if (ends_with_ci(match_target, ".AppImage") || ends_with_ci(dl_base, ".AppImage")) {
                            info.appimage_url = dl;
                        } else if (ends_with_ci(match_target, ".deb") || ends_with_ci(dl_base, ".deb")) {
                            info.deb_url = dl;
                        } else if (ends_with_ci(match_target, ".flatpak") || ends_with_ci(dl_base, ".flatpak")) {
                            info.flatpak_url = dl;
                        }
                    }
                }
                if (asset)
                    g_object_unref(asset);
            }
        }
        if (assets)
            g_object_unref(assets);

        info.valid = !info.version.empty() && kite_parse_version(info.version).valid;
    }
    if (root)
        g_object_unref(root);
    g_object_unref(ctx);
    return info;
}

bool kite_is_update_available(const std::string &current_version, const UpdateReleaseInfo &release) {
    if (!release.valid || !kite_parse_version(current_version).valid)
        return false;
    return kite_compare_versions(current_version, release.version) < 0;
}

std::string kite_update_download_url(const UpdateReleaseInfo &release, KiteInstallKind kind) {
    switch (kind) {
    case KiteInstallKind::AppImage:
        if (!release.appimage_url.empty())
            return release.appimage_url;
        break;
    case KiteInstallKind::Deb:
        if (!release.deb_url.empty())
            return release.deb_url;
        break;
    case KiteInstallKind::Flatpak:
        if (!release.flatpak_url.empty())
            return release.flatpak_url;
        break;
    case KiteInstallKind::Source:
        break;
    }
    return release.release_url;
}

std::string kite_update_command_hint(KiteInstallKind kind, const UpdateReleaseInfo &release) {
    switch (kind) {
    case KiteInstallKind::Flatpak:
        return std::string("flatpak update ") + KITE_FLATPAK_APP_ID;
    case KiteInstallKind::AppImage: {
        std::string file = release.appimage_url.empty() ? "Kite.AppImage" : url_basename(release.appimage_url);
        if (file.empty())
            file = "Kite.AppImage";
        return "sha256sum -c --ignore-missing SHA256SUMS && chmod +x \"" + file +
               "\"  # verify SHA256SUMS signature first, or run appimageupdate \"$APPIMAGE\"";
    }
    case KiteInstallKind::Deb:
        if (!release.deb_url.empty()) {
            std::string file = url_basename(release.deb_url);
            if (file.empty())
                file = "kite-browser.deb";
            return "sha256sum -c --ignore-missing SHA256SUMS && sudo apt install ./\"" + file +
                   "\"  # verify SHA256SUMS signature or dpkg-sig --verify first";
        }
        return "sudo apt update && sudo apt upgrade kite-browser";
    case KiteInstallKind::Source:
        if (!release.release_url.empty())
            return "git verify-tag " + release.version + " && cmake --build build/release  # " + release.release_url;
        return "git pull && git verify-tag <tag> && cmake --build build/release";
    }
    return "";
}

std::string kite_update_install_guidance(KiteInstallKind kind, const UpdateReleaseInfo &release) {
    switch (kind) {
    case KiteInstallKind::Flatpak: {
        std::string file = release.flatpak_url.empty() ? "Kite.flatpak" : url_basename(release.flatpak_url);
        if (file.empty())
            file = "Kite.flatpak";
        return std::string("Recommended (GPG-verified Flatpak remote):\n") + "  flatpak update " +
               KITE_FLATPAK_APP_ID + "\n" +
               "Manual bundle (verify SHA256SUMS + Ed25519 signature before installing):\n" +
               "  sha256sum -c --ignore-missing SHA256SUMS && flatpak install ./\"" + file + "\"";
    }
    case KiteInstallKind::AppImage: {
        std::string file = release.appimage_url.empty() ? "Kite.AppImage" : url_basename(release.appimage_url);
        if (file.empty())
            file = "Kite.AppImage";
        return "Verify SHA256SUMS and its Ed25519 signature BEFORE making the AppImage executable:\n"
               "  sha256sum -c --ignore-missing SHA256SUMS && chmod +x \"" +
               file + "\"\nOr update in place with appimageupdate \"$APPIMAGE\" after verifying the release signature.";
    }
    case KiteInstallKind::Deb: {
        std::string file = release.deb_url.empty() ? "kite-browser.deb" : url_basename(release.deb_url);
        if (file.empty())
            file = "kite-browser.deb";
        return "Recommended (signed APT repository):\n"
               "  sudo apt update && sudo apt upgrade kite-browser\n"
               "Manual .deb install (verify SHA256SUMS + Ed25519 signature or dpkg-sig --verify first):\n"
               "  sha256sum -c --ignore-missing SHA256SUMS && sudo apt install ./\"" +
               file + "\"";
    }
    case KiteInstallKind::Source: {
        std::string out = "Verify the release Ed25519 signature / signed Git tag and SHA256SUMS before building:\n"
                          "  git verify-tag " +
                          (release.version.empty() ? std::string("<tag>") : release.version) +
                          " && cmake --build build/release";
        if (!release.release_url.empty())
            out += "\nRelease page: " + release.release_url;
        return out;
    }
    }
    return "";
}

bool kite_parse_sha256sums(const std::string &manifest, std::vector<Sha256SumEntry> *entries_out,
                           std::string *err_out) {
    if (entries_out)
        entries_out->clear();
    if (manifest.empty()) {
        set_error(err_out, "SHA256SUMS manifest is empty.");
        return false;
    }

    std::vector<Sha256SumEntry> parsed;
    std::set<std::string> seen_files;

    std::vector<std::string> lines = split_char(manifest, '\n');
    for (std::string line : lines) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;

        if (line.size() < 67) {
            set_error(err_out, "Malformed line in SHA256SUMS manifest.");
            return false;
        }

        std::string digest = line.substr(0, 64);
        if (!is_all_hex(digest)) {
            set_error(err_out, "Invalid SHA-256 digest in SHA256SUMS manifest.");
            return false;
        }
        digest = to_lower_ascii(digest);

        if (line[64] != ' ' && line[64] != '\t') {
            set_error(err_out, "Malformed separator in SHA256SUMS manifest.");
            return false;
        }

        size_t pos = 65;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t'))
            pos++;
        if (pos < line.size() && line[pos] == '*')
            pos++;

        std::string filename = line.substr(pos);
        if (!is_safe_manifest_filename(filename) || filename != trim_copy(filename)) {
            set_error(err_out, "Unsafe or invalid filename in SHA256SUMS manifest.");
            return false;
        }
        if (!seen_files.insert(filename).second) {
            set_error(err_out, "Duplicate filename entry in SHA256SUMS manifest.");
            return false;
        }

        parsed.push_back(Sha256SumEntry{digest, filename});
    }

    if (parsed.empty()) {
        set_error(err_out, "SHA256SUMS manifest contains no valid entries.");
        return false;
    }

    if (entries_out)
        *entries_out = std::move(parsed);
    return true;
}

bool kite_verify_sha256sums_signature(const std::string &sha256sums_bytes, const std::string &signature_bytes,
                                      std::string *err_out, const std::string &pubkey_hex) {
    if (sodium_init() < 0) {
        set_error(err_out, "Cryptographic verification library failed to initialize.");
        return false;
    }
    if (sha256sums_bytes.empty()) {
        set_error(err_out, "SHA256SUMS manifest is missing or empty.");
        return false;
    }

    unsigned char pk[crypto_sign_PUBLICKEYBYTES];
    if (!decode_ed25519_pubkey(pubkey_hex, pk, err_out))
        return false;

    unsigned char sig[crypto_sign_BYTES];
    if (!decode_ed25519_signature(signature_bytes, sig, err_out))
        return false;

    if (crypto_sign_verify_detached(sig, reinterpret_cast<const unsigned char *>(sha256sums_bytes.data()),
                                    sha256sums_bytes.size(), pk) != 0) {
        set_error(err_out, "Ed25519 signature verification failed for SHA256SUMS.");
        return false;
    }
    return true;
}

UpdateVerificationResult kite_verify_update_artifact(const std::string &artifact_filename,
                                                     const std::string &artifact_bytes,
                                                     const std::string &sha256sums_bytes,
                                                     const std::string &signature_bytes,
                                                     const std::string &pubkey_hex) {
    UpdateVerificationResult result;
    if (!kite_verify_sha256sums_signature(sha256sums_bytes, signature_bytes, &result.error, pubkey_hex))
        return result;

    if (!is_safe_manifest_filename(artifact_filename)) {
        result.error = "Invalid artifact filename.";
        return result;
    }

    std::vector<Sha256SumEntry> entries;
    if (!kite_parse_sha256sums(sha256sums_bytes, &entries, &result.error))
        return result;

    std::string expected_hex;
    if (!find_sha256sums_entry(entries, artifact_filename, expected_hex)) {
        result.error = "Artifact '" + artifact_filename + "' is missing from signed SHA256SUMS.";
        return result;
    }

    unsigned char expected_hash[crypto_hash_sha256_BYTES];
    size_t bin_len = 0;
    if (sodium_hex2bin(expected_hash, sizeof(expected_hash), expected_hex.data(), expected_hex.size(), nullptr,
                       &bin_len, nullptr) != 0 ||
        bin_len != crypto_hash_sha256_BYTES) {
        result.error = "Invalid expected SHA-256 digest.";
        return result;
    }

    unsigned char actual_hash[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(actual_hash, reinterpret_cast<const unsigned char *>(artifact_bytes.data()),
                       artifact_bytes.size());

    if (sodium_memcmp(actual_hash, expected_hash, crypto_hash_sha256_BYTES) != 0) {
        result.error = "SHA-256 checksum mismatch for '" + artifact_filename + "'.";
        return result;
    }

    result.verified = true;
    result.matched_sha256_hex = expected_hex;
    return result;
}

UpdateVerificationResult kite_verify_update_artifact_file(const std::string &artifact_path,
                                                          const std::string &expected_filename,
                                                          const std::string &sha256sums_bytes,
                                                          const std::string &signature_bytes,
                                                          const std::string &pubkey_hex) {
    UpdateVerificationResult result;

    if (!kite_verify_sha256sums_signature(sha256sums_bytes, signature_bytes, &result.error, pubkey_hex)) {
        remove_unverified_file(artifact_path);
        return result;
    }

    std::string lookup_name = expected_filename;
    if (lookup_name.empty() && !artifact_path.empty()) {
        gchar *base = g_path_get_basename(artifact_path.c_str());
        if (base) {
            lookup_name = base;
            g_free(base);
        }
    }
    if (!is_safe_manifest_filename(lookup_name)) {
        remove_unverified_file(artifact_path);
        result.error = "Invalid artifact filename.";
        return result;
    }

    std::vector<Sha256SumEntry> entries;
    if (!kite_parse_sha256sums(sha256sums_bytes, &entries, &result.error)) {
        remove_unverified_file(artifact_path);
        return result;
    }

    std::string expected_hex;
    if (!find_sha256sums_entry(entries, lookup_name, expected_hex)) {
        remove_unverified_file(artifact_path);
        result.error = "Artifact '" + lookup_name + "' is missing from signed SHA256SUMS.";
        return result;
    }

    unsigned char expected_hash[crypto_hash_sha256_BYTES];
    size_t bin_len = 0;
    if (sodium_hex2bin(expected_hash, sizeof(expected_hash), expected_hex.data(), expected_hex.size(), nullptr,
                       &bin_len, nullptr) != 0 ||
        bin_len != crypto_hash_sha256_BYTES) {
        remove_unverified_file(artifact_path);
        result.error = "Invalid expected SHA-256 digest.";
        return result;
    }

    FILE *fp = std::fopen(artifact_path.c_str(), "rb");
    if (!fp) {
        remove_unverified_file(artifact_path);
        result.error = "Could not open downloaded artifact for verification.";
        return result;
    }

    crypto_hash_sha256_state state;
    crypto_hash_sha256_init(&state);
    unsigned char buf[65536];
    bool read_ok = true;
    while (true) {
        size_t n = std::fread(buf, 1, sizeof(buf), fp);
        if (n > 0)
            crypto_hash_sha256_update(&state, buf, n);
        if (n < sizeof(buf)) {
            if (std::ferror(fp))
                read_ok = false;
            break;
        }
    }
    std::fclose(fp);

    if (!read_ok) {
        remove_unverified_file(artifact_path);
        result.error = "Failed reading downloaded artifact during verification.";
        return result;
    }

    unsigned char actual_hash[crypto_hash_sha256_BYTES];
    crypto_hash_sha256_final(&state, actual_hash);
    if (sodium_memcmp(actual_hash, expected_hash, crypto_hash_sha256_BYTES) != 0) {
        remove_unverified_file(artifact_path);
        result.error = "SHA-256 checksum mismatch for '" + lookup_name + "'; deleted unverified file.";
        return result;
    }

    result.verified = true;
    result.matched_sha256_hex = expected_hex;
    return result;
}
