#include "updater_logic.h"

#include <glib.h>
#include <jsc/jsc.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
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

UpdateReleaseInfo kite_parse_release_json(const std::string &json) {
    UpdateReleaseInfo info;
    if (json.empty())
        return info;

    JSCContext *ctx = jsc_context_new();
    JSCValue *root = jsc_value_new_from_json(ctx, json.c_str());
    JSCException *exc = jsc_context_get_exception(ctx);
    if (!exc && root && jsc_value_is_object(root)) {
        info.version = trim_copy(jsc_prop_string(root, "tag_name"));
        info.release_url = trim_copy(jsc_prop_string(root, "html_url"));
        info.notes = jsc_prop_string(root, "body");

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
                    std::string match_target = dl.empty() ? name : dl;
                    if (!dl.empty()) {
                        if (ends_with_ci(match_target, ".AppImage.zsync"))
                            info.appimage_zsync_url = dl;
                        else if (ends_with_ci(match_target, ".AppImage"))
                            info.appimage_url = dl;
                        else if (ends_with_ci(match_target, ".deb"))
                            info.deb_url = dl;
                        else if (ends_with_ci(match_target, ".flatpak"))
                            info.flatpak_url = dl;
                        else {
                            std::string base = to_lower_ascii(name.empty() ? url_basename(dl) : name);
                            if (base.find("sha256sums") != std::string::npos)
                                info.sha256_url = dl;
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
    case KiteInstallKind::AppImage:
        return "appimageupdate \"$APPIMAGE\"";
    case KiteInstallKind::Deb:
        if (!release.deb_url.empty()) {
            std::string file = url_basename(release.deb_url);
            if (file.empty())
                file = "kite-browser.deb";
            return "curl -LO \"" + release.deb_url + "\" && sudo apt install ./" + file;
        }
        return "sudo apt update && sudo apt upgrade kite-browser";
    case KiteInstallKind::Source:
        if (!release.release_url.empty())
            return "git pull && make && make install  # or download from " + release.release_url;
        return "git pull && make && make install";
    }
    return "";
}
