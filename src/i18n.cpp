#include "i18n.h"

#include <glib.h>
#include <libintl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <clocale>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __GLIBC__
extern "C" int _nl_msg_cat_cntr;
#endif

namespace {

using CatalogMap = std::unordered_map<std::string, std::string>;

std::mutex g_i18n_mutex;
bool g_initialized = false;
std::string g_locale_dir;
std::string g_active_locale;
// Keep loaded fallback catalogs alive so const char* pointers remain valid.
std::unordered_map<std::string, CatalogMap> g_catalog_cache;
const CatalogMap *g_active_catalog = nullptr;

std::string to_lower_ascii(std::string s) {
    for (char &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim_ascii(const char *text) {
    if (!text)
        return "";
    std::string s(text);
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
        start++;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])))
        end--;
    return s.substr(start, end - start);
}

std::string extract_lang_code(const std::string &locale) {
    if (locale.empty())
        return "en";
    // Handle colon-separated LANGUAGE lists (e.g. "es:en") by taking the first entry.
    size_t colon = locale.find(':');
    std::string first = colon == std::string::npos ? locale : locale.substr(0, colon);
    size_t cut = first.find_first_of("_.@-");
    std::string lang = to_lower_ascii(cut == std::string::npos ? first : first.substr(0, cut));
    if (lang.empty() || lang == "c" || lang == "posix")
        return "en";
    return lang;
}

std::string extract_locale_base(const std::string &locale) {
    size_t colon = locale.find(':');
    std::string first = colon == std::string::npos ? locale : locale.substr(0, colon);
    size_t cut = first.find_first_of(".@");
    return cut == std::string::npos ? first : first.substr(0, cut);
}

bool dir_has_kite_mo(const std::string &dir) {
    if (dir.empty() || !g_file_test(dir.c_str(), G_FILE_TEST_IS_DIR))
        return false;
    GDir *d = g_dir_open(dir.c_str(), 0, nullptr);
    if (!d)
        return false;
    bool found = false;
    const gchar *name = nullptr;
    while ((name = g_dir_read_name(d)) != nullptr) {
        gchar *mo = g_build_filename(dir.c_str(), name, "LC_MESSAGES", "kite.mo", nullptr);
        if (g_file_test(mo, G_FILE_TEST_IS_REGULAR)) {
            g_free(mo);
            found = true;
            break;
        }
        g_free(mo);
    }
    g_dir_close(d);
    return found;
}

std::string resolve_locale_dir(const char *override_dir) {
    std::vector<std::string> candidates;
    if (override_dir && *override_dir)
        candidates.emplace_back(override_dir);
    if (const char *env_dir = g_getenv("KITE_LOCALE_DIR")) {
        if (*env_dir)
            candidates.emplace_back(env_dir);
    }

    char exe_buf[PATH_MAX];
    ssize_t exe_len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (exe_len > 0) {
        exe_buf[exe_len] = '\0';
        gchar *exe_dir = g_path_get_dirname(exe_buf);
        if (exe_dir) {
            gchar *same_dir = g_build_filename(exe_dir, "locale", nullptr);
            gchar *share_dir = g_build_filename(exe_dir, "..", "share", "locale", nullptr);
            candidates.emplace_back(same_dir);
            candidates.emplace_back(share_dir);
            g_free(same_dir);
            g_free(share_dir);
            g_free(exe_dir);
        }
    }

    candidates.emplace_back("./build/release/locale");
    candidates.emplace_back("/usr/share/locale");

    if (override_dir && *override_dir && g_file_test(override_dir, G_FILE_TEST_IS_DIR))
        return override_dir;

    for (const auto &cand : candidates) {
        if (dir_has_kite_mo(cand))
            return cand;
    }
    for (const auto &cand : candidates) {
        if (g_file_test(cand.c_str(), G_FILE_TEST_IS_DIR))
            return cand;
    }
    return "/usr/share/locale";
}

void ensure_non_c_utf8_locale() {
    const char *cur = setlocale(LC_MESSAGES, nullptr);
    if (!cur || g_strcmp0(cur, "C") == 0 || g_strcmp0(cur, "POSIX") == 0) {
        if (!setlocale(LC_ALL, "C.UTF-8"))
            setlocale(LC_ALL, "C.utf8");
    }
}

uint32_t read_u32(const uint8_t *buf, size_t offset, bool swap_bytes) {
    uint32_t v = 0;
    std::memcpy(&v, buf + offset, sizeof(v));
    if (!swap_bytes)
        return v;
    return ((v & 0x000000ffu) << 24) | ((v & 0x0000ff00u) << 8) | ((v & 0x00ff0000u) >> 8) |
           ((v & 0xff000000u) >> 24);
}

bool parse_mo_file(const std::string &path, CatalogMap &out) {
    gchar *contents = nullptr;
    gsize length = 0;
    if (!g_file_get_contents(path.c_str(), &contents, &length, nullptr))
        return false;
    bool ok = false;
    if (contents && length >= 28) {
        const auto *data = reinterpret_cast<const uint8_t *>(contents);
        uint32_t magic = 0;
        std::memcpy(&magic, data, sizeof(magic));
        bool valid_magic = (magic == 0x950412deu || magic == 0xde120495u);
        bool swap_bytes = (magic == 0xde120495u);
        if (valid_magic) {
            uint32_t num_strings = read_u32(data, 8, swap_bytes);
            uint32_t orig_off = read_u32(data, 12, swap_bytes);
            uint32_t trans_off = read_u32(data, 16, swap_bytes);
            uint64_t orig_end = static_cast<uint64_t>(orig_off) + static_cast<uint64_t>(num_strings) * 8ULL;
            uint64_t trans_end = static_cast<uint64_t>(trans_off) + static_cast<uint64_t>(num_strings) * 8ULL;
            if (orig_end <= length && trans_end <= length) {
                for (uint32_t i = 0; i < num_strings; ++i) {
                    uint32_t o_len = read_u32(data, orig_off + i * 8, swap_bytes);
                    uint32_t o_pos = read_u32(data, orig_off + i * 8 + 4, swap_bytes);
                    uint32_t t_len = read_u32(data, trans_off + i * 8, swap_bytes);
                    uint32_t t_pos = read_u32(data, trans_off + i * 8 + 4, swap_bytes);
                    if (static_cast<uint64_t>(o_pos) + o_len > length ||
                        static_cast<uint64_t>(t_pos) + t_len > length)
                        continue;
                    if (o_len == 0)
                        continue;
                    const char *o_ptr = contents + o_pos;
                    const char *t_ptr = contents + t_pos;
                    size_t o_actual = strnlen(o_ptr, o_len);
                    size_t t_actual = strnlen(t_ptr, t_len);
                    if (o_actual > 0 && t_actual > 0)
                        out.emplace(std::string(o_ptr, o_actual), std::string(t_ptr, t_actual));
                }
                ok = true;
            }
        }
    }
    g_free(contents);
    return ok;
}

const CatalogMap *load_catalog_for_locale(const std::string &locale) {
    if (g_locale_dir.empty() || locale.empty())
        return nullptr;
    std::string base = extract_locale_base(locale);
    std::string lang = extract_lang_code(locale);
    if (base.empty() || to_lower_ascii(base) == "c" || to_lower_ascii(base) == "posix")
        return nullptr;

    std::vector<std::string> tags;
    tags.push_back(base);
    if (lang != to_lower_ascii(base))
        tags.push_back(lang);

    for (const auto &tag : tags) {
        gchar *mo_path = g_build_filename(g_locale_dir.c_str(), tag.c_str(), "LC_MESSAGES", "kite.mo", nullptr);
        std::string path_str(mo_path);
        g_free(mo_path);
        auto cached = g_catalog_cache.find(path_str);
        if (cached != g_catalog_cache.end())
            return &cached->second;
        if (g_file_test(path_str.c_str(), G_FILE_TEST_IS_REGULAR)) {
            CatalogMap map;
            if (parse_mo_file(path_str, map)) {
                auto [it, inserted] = g_catalog_cache.emplace(path_str, std::move(map));
                (void)inserted;
                return &it->second;
            }
        }
    }
    return nullptr;
}

std::string detect_env_locale() {
    for (const char *var : {"LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char *val = g_getenv(var);
        if (val && *val)
            return trim_ascii(val);
    }
    const char *cur = setlocale(LC_MESSAGES, nullptr);
    return cur ? trim_ascii(cur) : "";
}

void apply_locale_locked(const std::string &loc) {
    g_active_locale = loc;
    if (loc.empty()) {
        g_unsetenv("LANGUAGE");
        g_unsetenv("LC_MESSAGES");
    } else {
        g_setenv("LANGUAGE", loc.c_str(), TRUE);
        g_setenv("LC_MESSAGES", loc.c_str(), TRUE);
    }

    if (loc.empty() || !setlocale(LC_ALL, loc.c_str())) {
        if (!setlocale(LC_ALL, ""))
            ensure_non_c_utf8_locale();
    }
    ensure_non_c_utf8_locale();

    if (!g_locale_dir.empty()) {
        bindtextdomain("kite", g_locale_dir.c_str());
        bind_textdomain_codeset("kite", "UTF-8");
        textdomain("kite");
    }
#ifdef __GLIBC__
    ++_nl_msg_cat_cntr;
#endif
    g_active_catalog = load_catalog_for_locale(g_active_locale);
}

} // namespace

void kite_i18n_init(const char *locale_dir_override) {
    std::lock_guard<std::mutex> lock(g_i18n_mutex);
    g_locale_dir = resolve_locale_dir(locale_dir_override);
    if (!setlocale(LC_ALL, ""))
        ensure_non_c_utf8_locale();
    ensure_non_c_utf8_locale();

    bindtextdomain("kite", g_locale_dir.c_str());
    bind_textdomain_codeset("kite", "UTF-8");
    textdomain("kite");

    g_active_locale = detect_env_locale();
    g_active_catalog = load_catalog_for_locale(g_active_locale);
    g_initialized = true;
}

void kite_set_locale(const char *locale) {
    std::lock_guard<std::mutex> lock(g_i18n_mutex);
    if (!g_initialized)
        g_locale_dir = resolve_locale_dir(nullptr);
    g_initialized = true;
    apply_locale_locked(trim_ascii(locale));
}

const char *kite_tr(const char *msgid) {
    if (!msgid)
        return "";
    if (!*msgid)
        return msgid;

    std::lock_guard<std::mutex> lock(g_i18n_mutex);
    if (!g_initialized) {
        g_locale_dir = resolve_locale_dir(nullptr);
        if (!setlocale(LC_ALL, ""))
            ensure_non_c_utf8_locale();
        ensure_non_c_utf8_locale();
        bindtextdomain("kite", g_locale_dir.c_str());
        bind_textdomain_codeset("kite", "UTF-8");
        textdomain("kite");
        g_active_locale = detect_env_locale();
        g_active_catalog = load_catalog_for_locale(g_active_locale);
        g_initialized = true;
    }

    std::string lang = extract_lang_code(g_active_locale);
    if (lang == "en" && !g_active_catalog)
        return msgid;

    if (g_active_catalog) {
        auto it = g_active_catalog->find(msgid);
        if (it != g_active_catalog->end())
            return it->second.c_str();
    }

    const char *translated = dgettext("kite", msgid);
    if (translated && translated != msgid && std::strcmp(translated, msgid) != 0)
        return translated;

    return msgid;
}

std::string kite_tr_s(const char *msgid) {
    return std::string(kite_tr(msgid));
}

std::string kite_html_lang() {
    std::lock_guard<std::mutex> lock(g_i18n_mutex);
    return extract_lang_code(g_active_locale);
}
