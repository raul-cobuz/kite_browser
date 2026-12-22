#include "secrets.h"

#include <glib.h>
#include <libsecret/secret.h>
#include <sodium.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "profile.h"

namespace {

constexpr size_t kMinActiveSecretLength = 6;
constexpr const char *kRedacted = "[REDACTED]";

void zero_and_clear_string(std::string &s) {
    if (!s.empty()) {
        sodium_memzero(s.data(), s.size());
        s.clear();
    }
}

void zero_and_clear_map(std::unordered_map<std::string, std::string> &m) {
    for (auto &kv : m)
        zero_and_clear_string(kv.second);
    m.clear();
}

struct ActiveSecretsRegistry {
    std::mutex mu;
    std::unordered_map<std::string, std::string> entries;

    ~ActiveSecretsRegistry() {
        zero_and_clear_map(entries);
    }
};

ActiveSecretsRegistry &active_secrets_registry() {
    static ActiveSecretsRegistry reg;
    return reg;
}

struct StorageState {
    std::mutex mu;
    std::unordered_map<std::string, std::string> session_fallback;
    std::unordered_map<std::string, std::string> mock_keyring;
    bool use_mock_keyring = false;
    bool unavailable_for_test = false;
    const KiteSecretBackend *custom_backend = nullptr;

    ~StorageState() {
        zero_and_clear_map(session_fallback);
        zero_and_clear_map(mock_keyring);
    }
};

StorageState &storage_state() {
    static StorageState state;
    return state;
}

std::string make_scope_key(const char *profile_id, const char *config_dir, const char *key) {
    std::string out;
    out.reserve(96);
    out += (profile_id ? profile_id : "");
    out.push_back('\n');
    out += (config_dir ? config_dir : "");
    out.push_back('\n');
    out += (key ? key : "");
    return out;
}

const SecretSchema *kite_secret_schema() {
    static SecretSchema *schema = secret_schema_new(
        "org.kite.Browser.Secret", SECRET_SCHEMA_NONE,
        "profile", SECRET_SCHEMA_ATTRIBUTE_STRING,
        "config_dir", SECRET_SCHEMA_ATTRIBUTE_STRING,
        "key", SECRET_SCHEMA_ATTRIBUTE_STRING,
        nullptr);
    return schema;
}

bool libsecret_store(const char *profile_id, const char *config_dir, const char *key,
                     const char *value, bool *unavailable_out, std::string &error) {
    g_autofree gchar *label = g_strdup_printf("Kite Browser (%s: %s)", profile_id, key);
    GError *gerr = nullptr;
    gboolean ok = secret_password_store_sync(
        kite_secret_schema(), SECRET_COLLECTION_DEFAULT, label, value,
        nullptr, &gerr,
        "profile", profile_id,
        "config_dir", config_dir,
        "key", key,
        nullptr);
    if (!ok) {
        if (unavailable_out)
            *unavailable_out = true;
        error = (gerr && gerr->message) ? gerr->message : "Could not store secret in desktop keyring.";
        g_clear_error(&gerr);
        return false;
    }
    return true;
}

bool libsecret_lookup(const char *profile_id, const char *config_dir, const char *key,
                      std::string &value_out, bool &found_out, bool *unavailable_out, std::string &error) {
    GError *gerr = nullptr;
    gchar *secret = secret_password_lookup_sync(
        kite_secret_schema(), nullptr, &gerr,
        "profile", profile_id,
        "config_dir", config_dir,
        "key", key,
        nullptr);
    if (gerr) {
        if (unavailable_out)
            *unavailable_out = true;
        error = gerr->message ? gerr->message : "Could not query desktop keyring.";
        g_clear_error(&gerr);
        if (secret)
            secret_password_free(secret);
        found_out = false;
        zero_and_clear_string(value_out);
        return false;
    }
    if (secret) {
        value_out = secret;
        found_out = true;
        secret_password_free(secret);
    } else {
        zero_and_clear_string(value_out);
        found_out = false;
    }
    return true;
}

bool libsecret_clear(const char *profile_id, const char *config_dir, const char *key,
                     bool *unavailable_out, std::string &error) {
    GError *gerr = nullptr;
    secret_password_clear_sync(
        kite_secret_schema(), nullptr, &gerr,
        "profile", profile_id,
        "config_dir", config_dir,
        "key", key,
        nullptr);
    if (gerr) {
        if (unavailable_out)
            *unavailable_out = true;
        error = gerr->message ? gerr->message : "Could not clear secret from desktop keyring.";
        g_clear_error(&gerr);
        return false;
    }
    return true;
}

void set_map_secret(std::unordered_map<std::string, std::string> &m, const std::string &k, const char *value) {
    auto it = m.find(k);
    if (it != m.end())
        zero_and_clear_string(it->second);
    m[k] = value ? value : "";
}

void erase_map_secret(std::unordered_map<std::string, std::string> &m, const std::string &k) {
    auto it = m.find(k);
    if (it != m.end()) {
        zero_and_clear_string(it->second);
        m.erase(it);
    }
}

void replace_all_literal(std::string &text, const std::string &needle, const std::string &replacement) {
    if (needle.empty())
        return;
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        text.replace(pos, needle.size(), replacement);
        pos += replacement.size();
    }
}

gboolean eval_key_value_redaction(const GMatchInfo *match_info, GString *result, gpointer) {
    g_autofree gchar *prefix = g_match_info_fetch(match_info, 1);
    g_autofree gchar *key_sep = g_match_info_fetch(match_info, 2);
    g_autofree gchar *dq = g_match_info_fetch(match_info, 3);
    g_autofree gchar *sq = g_match_info_fetch(match_info, 4);

    if (prefix)
        g_string_append(result, prefix);
    if (key_sep)
        g_string_append(result, key_sep);
    if (dq && *dq) {
        g_string_append(result, "\"[REDACTED]\"");
    } else if (sq && *sq) {
        g_string_append(result, "'[REDACTED]'");
    } else {
        g_string_append(result, kRedacted);
    }
    return FALSE;
}

std::string regex_replace_simple(GRegex *re, const std::string &input, const char *replacement) {
    if (!re || input.empty())
        return input;
    g_autofree gchar *replaced = g_regex_replace(re, input.c_str(), static_cast<gssize>(input.size()), 0,
                                                 replacement, static_cast<GRegexMatchFlags>(0), nullptr);
    return replaced ? std::string(replaced) : input;
}

GRegex *bearer_regex() {
    static GRegex *re = g_regex_new(
        "(^|[^A-Za-z0-9_])Bearer[ \\t]+(?:\"[^\"\\r\\n]*\"|'[^'\\r\\n]*'|[^\\s\"',;}\\])]+)",
        static_cast<GRegexCompileFlags>(G_REGEX_CASELESS | G_REGEX_OPTIMIZE),
        static_cast<GRegexMatchFlags>(0),
        nullptr);
    return re;
}

GRegex *prefix_token_regex() {
    static GRegex *re = g_regex_new(
        "(^|[^A-Za-z0-9_-])(?:gsk_[A-Za-z0-9_-]+|sk-[A-Za-z0-9_-]+)",
        G_REGEX_OPTIMIZE,
        static_cast<GRegexMatchFlags>(0),
        nullptr);
    return re;
}

GRegex *key_value_secret_regex() {
    static GRegex *re = g_regex_new(
        "(^|[^A-Za-z0-9_])([A-Za-z0-9_-]*(?:api[_-]?key|token|secret|password)[\"']?[ \\t]*[:=][ \\t]*)"
        "(?:(\"[^\"\\r\\n]*\")|('[^'\\r\\n]*')|([^\\s,;}\\])\"'&]+))",
        static_cast<GRegexCompileFlags>(G_REGEX_CASELESS | G_REGEX_OPTIMIZE),
        static_cast<GRegexMatchFlags>(0),
        nullptr);
    return re;
}

bool is_secret_ini_key(const std::string &raw_key) {
    g_autofree gchar *lower_c = g_ascii_strdown(raw_key.c_str(), -1);
    std::string k = lower_c ? lower_c : "";
    auto has_suffix = [&](const char *suffix) -> bool {
        size_t slen = std::strlen(suffix);
        if (k == suffix)
            return true;
        if (k.size() > slen && k.compare(k.size() - slen, slen, suffix) == 0) {
            char prev = k[k.size() - slen - 1];
            return prev == '_' || prev == '-' || prev == '.';
        }
        return false;
    };
    return has_suffix("api_key") || has_suffix("api-key") || has_suffix("apikey") ||
           has_suffix("secret") || has_suffix("token") || has_suffix("password") ||
           has_suffix("passphrase") || has_suffix("private_key") || has_suffix("auth_key") ||
           has_suffix("credential");
}

GPrintFunc g_prev_print_handler = nullptr;
GPrintFunc g_prev_printerr_handler = nullptr;
GLogFunc g_prev_log_handler = nullptr;

void redacting_print_handler(const gchar *string) {
    if (!string)
        return;
    thread_local bool in_handler = false;
    if (in_handler) {
        std::fwrite(string, 1, std::strlen(string), stdout);
        std::fflush(stdout);
        return;
    }
    in_handler = true;
    std::string redacted = kite_redact_secrets(string);
    if (g_prev_print_handler) {
        g_prev_print_handler(redacted.c_str());
    } else {
        std::fwrite(redacted.data(), 1, redacted.size(), stdout);
        std::fflush(stdout);
    }
    in_handler = false;
}

void redacting_printerr_handler(const gchar *string) {
    if (!string)
        return;
    thread_local bool in_handler = false;
    if (in_handler) {
        std::fwrite(string, 1, std::strlen(string), stderr);
        std::fflush(stderr);
        return;
    }
    in_handler = true;
    std::string redacted = kite_redact_secrets(string);
    if (g_prev_printerr_handler) {
        g_prev_printerr_handler(redacted.c_str());
    } else {
        std::fwrite(redacted.data(), 1, redacted.size(), stderr);
        std::fflush(stderr);
    }
    in_handler = false;
}

void redacting_log_handler(const gchar *log_domain, GLogLevelFlags log_level,
                           const gchar *message, gpointer user_data) {
    thread_local bool in_handler = false;
    if (in_handler) {
        g_log_default_handler(log_domain, log_level, message, user_data);
        return;
    }
    in_handler = true;
    std::string redacted = message ? kite_redact_secrets(message) : std::string();
    const gchar *out_msg = message ? redacted.c_str() : nullptr;
    if (g_prev_log_handler)
        g_prev_log_handler(log_domain, log_level, out_msg, user_data);
    else
        g_log_default_handler(log_domain, log_level, out_msg, user_data);
    in_handler = false;
}

void current_scope(const char *&profile_id, const char *&config_dir) {
    profile_id = profile_current_id();
    if (!profile_id || !*profile_id)
        profile_id = "default";
    config_dir = profile_config_dir();
    if (!config_dir)
        config_dir = "";
}

} // namespace

bool kite_secret_store(const char *key, const char *value, std::string *error) {
    if (!key || !*key) {
        if (error)
            *error = "Secret key is empty.";
        return false;
    }
    if (!value || !*value)
        return kite_secret_clear(key, error);

    if (sodium_init() < 0) {
        if (error)
            *error = "Could not initialize libsodium.";
        return false;
    }
    kite_register_active_secret(key, value);

    const char *profile_id = nullptr;
    const char *config_dir = nullptr;
    current_scope(profile_id, config_dir);
    std::string scope = make_scope_key(profile_id, config_dir, key);

    if (profile_is_guest()) {
        StorageState &st = storage_state();
        std::lock_guard<std::mutex> lock(st.mu);
        set_map_secret(st.session_fallback, scope, value);
        return true;
    }

    bool unavailable = false;
    std::string err;
    bool ok = false;

    {
        StorageState &st = storage_state();
        std::lock_guard<std::mutex> lock(st.mu);

        if (st.unavailable_for_test) {
            unavailable = true;
            err = "Desktop keyring is unavailable.";
        } else if (st.custom_backend && st.custom_backend->store) {
            ok = st.custom_backend->store(profile_id, config_dir, key, value, &unavailable, err);
        } else if (st.use_mock_keyring) {
            set_map_secret(st.mock_keyring, scope, value);
            ok = true;
        } else {
            ok = libsecret_store(profile_id, config_dir, key, value, &unavailable, err);
        }

        if (ok) {
            erase_map_secret(st.session_fallback, scope);
        } else {
            set_map_secret(st.session_fallback, scope, value);
        }
    }

    if (!ok) {
        std::string safe_err = kite_redact_secrets(err);
        if (error)
            *error = safe_err;
        g_printerr("[Kite] Desktop keyring unavailable (%s); storing '%s' in session memory only.\n",
                   safe_err.c_str(), key);
        return false;
    }
    return true;
}

bool kite_secret_lookup(const char *key, std::string &value_out, std::string *error) {
    zero_and_clear_string(value_out);
    if (!key || !*key) {
        if (error)
            *error = "Secret key is empty.";
        return false;
    }

    const char *profile_id = nullptr;
    const char *config_dir = nullptr;
    current_scope(profile_id, config_dir);
    std::string scope = make_scope_key(profile_id, config_dir, key);

    bool found = false;
    bool ok = false;
    bool unavailable = false;
    std::string err;

    {
        StorageState &st = storage_state();
        std::lock_guard<std::mutex> lock(st.mu);

        if (profile_is_guest()) {
            auto it = st.session_fallback.find(scope);
            if (it != st.session_fallback.end() && !it->second.empty()) {
                value_out = it->second;
                found = true;
            }
            ok = true;
        } else if (st.unavailable_for_test) {
            unavailable = true;
            err = "Desktop keyring is unavailable.";
        } else if (st.custom_backend && st.custom_backend->lookup) {
            ok = st.custom_backend->lookup(profile_id, config_dir, key, value_out, found, &unavailable, err);
        } else if (st.use_mock_keyring) {
            auto it = st.mock_keyring.find(scope);
            if (it != st.mock_keyring.end() && !it->second.empty()) {
                value_out = it->second;
                found = true;
            }
            ok = true;
        } else {
            ok = libsecret_lookup(profile_id, config_dir, key, value_out, found, &unavailable, err);
        }

        if (!ok) {
            auto it = st.session_fallback.find(scope);
            if (it != st.session_fallback.end() && !it->second.empty()) {
                value_out = it->second;
                found = true;
            }
        }
    }

    if (!ok && error)
        *error = kite_redact_secrets(err);

    if (found && !value_out.empty()) {
        kite_register_active_secret(key, value_out);
        return true;
    }

    zero_and_clear_string(value_out);
    return false;
}

bool kite_secret_clear(const char *key, std::string *error) {
    if (!key || !*key) {
        if (error)
            *error = "Secret key is empty.";
        return false;
    }

    kite_unregister_active_secret(key);

    const char *profile_id = nullptr;
    const char *config_dir = nullptr;
    current_scope(profile_id, config_dir);
    std::string scope = make_scope_key(profile_id, config_dir, key);

    bool had_fallback = false;
    bool unavailable = false;
    bool ok = false;
    std::string err;

    {
        StorageState &st = storage_state();
        std::lock_guard<std::mutex> lock(st.mu);
        had_fallback = st.session_fallback.find(scope) != st.session_fallback.end();
        erase_map_secret(st.session_fallback, scope);

        if (profile_is_guest()) {
            ok = true;
        } else if (st.unavailable_for_test) {
            unavailable = true;
            err = "Desktop keyring is unavailable.";
        } else if (st.custom_backend && st.custom_backend->clear) {
            ok = st.custom_backend->clear(profile_id, config_dir, key, &unavailable, err);
        } else if (st.use_mock_keyring) {
            erase_map_secret(st.mock_keyring, scope);
            ok = true;
        } else {
            ok = libsecret_clear(profile_id, config_dir, key, &unavailable, err);
        }
    }

    if (!ok) {
        std::string safe_err = kite_redact_secrets(err);
        if (error)
            *error = safe_err;
        if (had_fallback || unavailable) {
            g_printerr("[Kite] Desktop keyring unavailable while clearing '%s' (%s).\n",
                       key, safe_err.c_str());
        }
        return false;
    }
    return true;
}

void kite_register_active_secret(const std::string &name, const std::string &value) {
    if (name.empty())
        return;
    if (value.size() < kMinActiveSecretLength) {
        kite_unregister_active_secret(name);
        return;
    }
    ActiveSecretsRegistry &reg = active_secrets_registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    set_map_secret(reg.entries, name, value.c_str());
}

void kite_unregister_active_secret(const std::string &name) {
    if (name.empty())
        return;
    ActiveSecretsRegistry &reg = active_secrets_registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    erase_map_secret(reg.entries, name);
}

std::string kite_redact_secrets(const std::string &text) {
    if (text.empty())
        return text;

    std::vector<std::string> secrets;
    {
        ActiveSecretsRegistry &reg = active_secrets_registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        secrets.reserve(reg.entries.size());
        for (const auto &kv : reg.entries) {
            if (kv.second.size() >= kMinActiveSecretLength)
                secrets.push_back(kv.second);
        }
    }

    std::sort(secrets.begin(), secrets.end(),
              [](const std::string &a, const std::string &b) {
                  return a.size() > b.size();
              });

    std::string out = text;
    for (auto &secret : secrets) {
        replace_all_literal(out, secret, kRedacted);
        zero_and_clear_string(secret);
    }

    out = regex_replace_simple(bearer_regex(), out, "\\1Bearer [REDACTED]");
    out = regex_replace_simple(prefix_token_regex(), out, "\\1[REDACTED]");

    if (GRegex *kv_re = key_value_secret_regex()) {
        g_autofree gchar *kv_redacted = g_regex_replace_eval(
            kv_re, out.c_str(), static_cast<gssize>(out.size()), 0,
            static_cast<GRegexMatchFlags>(0), eval_key_value_redaction, nullptr, nullptr);
        if (kv_redacted)
            out = kv_redacted;
    }

    return out;
}

std::string kite_redact_ini_secrets(const std::string &ini_text) {
    if (ini_text.empty())
        return ini_text;

    std::string out;
    out.reserve(ini_text.size());

    size_t pos = 0;
    while (pos < ini_text.size()) {
        size_t nl = ini_text.find('\n', pos);
        bool has_nl = (nl != std::string::npos);
        size_t line_end = has_nl ? nl : ini_text.size();
        std::string line = ini_text.substr(pos, line_end - pos);
        pos = has_nl ? (nl + 1) : ini_text.size();

        bool has_cr = !line.empty() && line.back() == '\r';
        std::string content = has_cr ? line.substr(0, line.size() - 1) : line;

        size_t first_non_ws = 0;
        while (first_non_ws < content.size() &&
               (content[first_non_ws] == ' ' || content[first_non_ws] == '\t')) {
            first_non_ws++;
        }

        bool strip_line = false;
        if (first_non_ws < content.size()) {
            char first_c = content[first_non_ws];
            if (first_c != '#' && first_c != ';' && first_c != '[') {
                size_t eq = content.find('=', first_non_ws);
                if (eq != std::string::npos) {
                    size_t key_end = eq;
                    while (key_end > first_non_ws &&
                           (content[key_end - 1] == ' ' || content[key_end - 1] == '\t')) {
                        key_end--;
                    }
                    std::string key = content.substr(first_non_ws, key_end - first_non_ws);
                    if (is_secret_ini_key(key))
                        strip_line = true;
                }
            }
        }

        if (strip_line)
            continue;

        out += kite_redact_secrets(content);
        if (has_cr)
            out.push_back('\r');
        if (has_nl)
            out.push_back('\n');
    }

    return out;
}

void kite_install_log_redaction() {
    GPrintFunc prev_print = g_set_print_handler(redacting_print_handler);
    if (prev_print != redacting_print_handler)
        g_prev_print_handler = prev_print;

    GPrintFunc prev_printerr = g_set_printerr_handler(redacting_printerr_handler);
    if (prev_printerr != redacting_printerr_handler)
        g_prev_printerr_handler = prev_printerr;

    GLogFunc prev_log = g_log_set_default_handler(redacting_log_handler, nullptr);
    if (prev_log != redacting_log_handler)
        g_prev_log_handler = prev_log;
}

void kite_secrets_use_mock_keyring_for_test(bool enabled) {
    StorageState &st = storage_state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.use_mock_keyring = enabled;
}

void kite_secrets_set_unavailable_for_test(bool unavailable) {
    StorageState &st = storage_state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.unavailable_for_test = unavailable;
}

void kite_secrets_set_backend_for_test(const KiteSecretBackend *backend) {
    StorageState &st = storage_state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.custom_backend = backend;
}

void kite_secrets_reset_for_test() {
    {
        ActiveSecretsRegistry &reg = active_secrets_registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        zero_and_clear_map(reg.entries);
    }
    {
        StorageState &st = storage_state();
        std::lock_guard<std::mutex> lock(st.mu);
        zero_and_clear_map(st.session_fallback);
        zero_and_clear_map(st.mock_keyring);
        st.use_mock_keyring = false;
        st.unavailable_for_test = false;
        st.custom_backend = nullptr;
    }
}
