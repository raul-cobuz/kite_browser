#include "password_manager.h"

#include <glib/gstdio.h>
#include <jsc/jsc.h>

#include <algorithm>
#include <fstream>

#include "ini_store.h"
#include "secrets.h"
#include "url_utils.h"

namespace {

constexpr const char *kVaultSecretKey = "passwords.vault.v1";
constexpr char kExportMagic[] = "KITE-PASSWORDS-1\n";
constexpr size_t kSaltOffset = sizeof(kExportMagic) - 1;
constexpr size_t kNonceOffset = kSaltOffset + crypto_pwhash_SALTBYTES;
constexpr size_t kHeaderSize = kNonceOffset + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr size_t kTagSize = crypto_aead_xchacha20poly1305_ietf_ABYTES;
constexpr size_t kMaxImportFileSize = 16 * 1024 * 1024;

struct DerivedKey {
    unsigned char bytes[crypto_aead_xchacha20poly1305_ietf_KEYBYTES];
    ~DerivedKey() { sodium_memzero(bytes, sizeof(bytes)); }

    bool derive(const char *passphrase, const unsigned char *salt, std::string &error) {
        if (!passphrase || !*passphrase) {
            error = "Passphrase is required.";
            return false;
        }
        if (crypto_pwhash(bytes, sizeof(bytes), passphrase, std::strlen(passphrase),
                          salt, 3, 64 * 1024 * 1024, crypto_pwhash_ALG_ARGON2ID13) != 0) {
            error = "Could not derive encryption key.";
            return false;
        }
        return true;
    }
};

struct SecureStringGuard {
    std::string &str;
    ~SecureStringGuard() {
        if (!str.empty())
            sodium_memzero(str.data(), str.size());
    }
};

std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                g_snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

std::string jsc_prop_str(JSCValue *obj, const char *prop) {
    if (!obj || !jsc_value_is_object(obj))
        return "";
    g_autoptr(JSCValue) v = jsc_value_object_get_property(obj, prop);
    if (!v || !jsc_value_is_string(v))
        return "";
    g_autofree gchar *raw = jsc_value_to_string(v);
    std::string res = raw ? raw : "";
    if (raw)
        sodium_memzero(raw, std::strlen(raw));
    return res;
}

std::string canonical_https_origin(const std::string &raw) {
    std::string o = url_origin(raw, true);
    if (o.rfind("https://", 0) != 0)
        return "";
    return o;
}

std::string serialize_vault_json(const std::vector<SavedCredential> &items) {
    std::string out = "{\"version\":1,\"credentials\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0)
            out += ",";
        out += "{\"id\":\"" + json_escape(items[i].id) + "\","
               "\"origin\":\"" + json_escape(items[i].origin) + "\","
               "\"username\":\"" + json_escape(items[i].username) + "\","
               "\"password\":\"" + json_escape(items[i].password) + "\","
               "\"notes\":\"" + json_escape(items[i].notes) + "\","
               "\"updated_at\":" + std::to_string(items[i].updated_at) + "}";
    }
    out += "]}";
    return out;
}

bool parse_vault_json(const std::string &json, std::vector<SavedCredential> &out, std::string *err_out = nullptr) {
    out.clear();
    if (json.empty())
        return true;

    g_autoptr(JSCContext) ctx = jsc_context_new();
    g_autoptr(JSCValue) root = jsc_value_new_from_json(ctx, json.c_str());
    if (jsc_context_get_exception(ctx) || !root || !jsc_value_is_object(root)) {
        if (err_out)
            *err_out = "Malformed credential vault JSON.";
        return false;
    }

    g_autoptr(JSCValue) arr = jsc_value_object_get_property(root, "credentials");
    if (!arr || !jsc_value_is_array(arr)) {
        if (err_out)
            *err_out = "Vault JSON missing credentials array.";
        return false;
    }

    g_autoptr(JSCValue) len_val = jsc_value_object_get_property(arr, "length");
    int len = (len_val && jsc_value_is_number(len_val)) ? jsc_value_to_int32(len_val) : 0;
    for (int i = 0; i < len; ++i) {
        g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(arr, static_cast<guint>(i));
        if (!item || !jsc_value_is_object(item))
            continue;
        SavedCredential c;
        c.id = jsc_prop_str(item, "id");
        c.origin = canonical_https_origin(jsc_prop_str(item, "origin"));
        c.username = jsc_prop_str(item, "username");
        c.password = jsc_prop_str(item, "password");
        c.notes = jsc_prop_str(item, "notes");
        g_autoptr(JSCValue) ts = jsc_value_object_get_property(item, "updated_at");
        if (ts && jsc_value_is_number(ts))
            c.updated_at = static_cast<gint64>(jsc_value_to_double(ts));
        if (c.origin.empty() || c.password.empty() ||
            !g_utf8_validate(c.username.c_str(), -1, nullptr) ||
            !g_utf8_validate(c.password.c_str(), -1, nullptr)) {
            continue;
        }
        if (c.id.empty()) {
            g_autofree gchar *u = g_uuid_string_random();
            c.id = u ? u : std::to_string(g_get_real_time() + i);
        }
        out.push_back(std::move(c));
    }
    return true;
}

std::vector<SavedCredential> load_vault_raw() {
    std::string json;
    SecureStringGuard guard{json};
    std::vector<SavedCredential> items;
    if (!kite_secret_lookup(kVaultSecretKey, json) || json.empty())
        return items;
    parse_vault_json(json, items);
    return items;
}

bool save_vault_raw(const std::vector<SavedCredential> &items, std::string &error) {
    if (items.empty())
        return kite_secret_clear(kVaultSecretKey, &error);
    std::string json = serialize_vault_json(items);
    SecureStringGuard guard{json};
    std::string err;
    bool ok = kite_secret_store(kVaultSecretKey, json.c_str(), &err);
    // Remember: when keyring is unavailable, kite_secret_store populates the
    // session fallback map and returns false; verify lookup succeeds so the
    // password manager still works in session-fallback mode during tests/WM runs!
    if (!ok) {
        std::string verify;
        SecureStringGuard vguard{verify};
        if (kite_secret_lookup(kVaultSecretKey, verify) && !verify.empty())
            return true;
        error = err.empty() ? "Could not store credentials in desktop keyring." : err;
        return false;
    }
    return true;
}

} // namespace

bool password_generate(const PasswordGenOptions &opts, std::string &out_password, std::string &error) {
    if (sodium_init() < 0) {
        error = "Could not initialize cryptographic RNG.";
        return false;
    }
    if (opts.length < 8 || opts.length > 128) {
        error = "Password length must be between 8 and 128 characters.";
        return false;
    }

    static constexpr const char *kUpper = "ABCDEFGHJKLMNPQRSTUVWXYZ";
    static constexpr const char *kLower = "abcdefghijkmnopqrstuvwxyz";
    static constexpr const char *kDigits = "23456789";
    static constexpr const char *kSymbols = "!@#$%^&*()-_=+[]{};:,.?";

    std::vector<const char *> active_sets;
    std::string pool;
    if (opts.uppercase) { active_sets.push_back(kUpper); pool += kUpper; }
    if (opts.lowercase) { active_sets.push_back(kLower); pool += kLower; }
    if (opts.digits)    { active_sets.push_back(kDigits); pool += kDigits; }
    if (opts.symbols)   { active_sets.push_back(kSymbols); pool += kSymbols; }

    if (active_sets.empty() || pool.empty()) {
        error = "Select at least one character set.";
        return false;
    }

    std::string result;
    result.reserve(static_cast<size_t>(opts.length));

    // Guarantee at least one character from every enabled character class.
    for (const char *charset : active_sets) {
        uint32_t len = static_cast<uint32_t>(std::strlen(charset));
        result.push_back(charset[randombytes_uniform(len)]);
    }
    uint32_t pool_len = static_cast<uint32_t>(pool.size());
    while (static_cast<int>(result.size()) < opts.length) {
        result.push_back(pool[randombytes_uniform(pool_len)]);
    }

    // Fisher-Yates shuffle using unbiased CSPRNG.
    for (size_t i = result.size() - 1; i > 0; --i) {
        size_t j = randombytes_uniform(static_cast<uint32_t>(i + 1));
        std::swap(result[i], result[j]);
    }

    out_password = std::move(result);
    return true;
}

std::vector<SavedCredential> password_vault_list(const std::string &search_query) {
    auto all = load_vault_raw();
    std::string needle = lower_ascii(search_query);
    std::vector<SavedCredential> filtered;
    for (auto &c : all) {
        if (!needle.empty()) {
            std::string hay = lower_ascii(c.origin) + " " + lower_ascii(c.username) + " " + lower_ascii(c.notes);
            if (hay.find(needle) == std::string::npos)
                continue;
        }
        filtered.push_back(std::move(c));
    }
    std::sort(filtered.begin(), filtered.end(), [](const SavedCredential &a, const SavedCredential &b) {
        if (a.origin != b.origin)
            return a.origin < b.origin;
        return a.username < b.username;
    });
    return filtered;
}

std::vector<SavedCredential> password_vault_for_origin(const std::string &origin) {
    std::string canon = canonical_https_origin(origin);
    std::vector<SavedCredential> matches;
    if (canon.empty())
        return matches;
    for (auto &c : load_vault_raw()) {
        if (c.origin == canon)
            matches.push_back(std::move(c));
    }
    std::sort(matches.begin(), matches.end(), [](const SavedCredential &a, const SavedCredential &b) {
        return a.updated_at > b.updated_at;
    });
    return matches;
}

bool password_vault_get(const std::string &id, SavedCredential &out) {
    if (id.empty())
        return false;
    for (auto &c : load_vault_raw()) {
        if (c.id == id) {
            out = std::move(c);
            return true;
        }
    }
    return false;
}

bool password_vault_upsert(const SavedCredential &cred, std::string &out_id, std::string &error) {
    std::string canon = canonical_https_origin(cred.origin);
    if (canon.empty()) {
        error = "Logins require an https:// origin.";
        return false;
    }
    if (cred.password.empty()) {
        error = "Password cannot be empty.";
        return false;
    }

    auto items = load_vault_raw();
    gint64 now = g_get_real_time();

    if (!cred.id.empty()) {
        for (auto &item : items) {
            if (item.id == cred.id) {
                item.origin = canon;
                item.username = cred.username;
                if (!item.password.empty())
                    sodium_memzero(item.password.data(), item.password.size());
                item.password = cred.password;
                if (!item.notes.empty())
                    sodium_memzero(item.notes.data(), item.notes.size());
                item.notes = cred.notes;
                item.updated_at = now;
                out_id = item.id;
                return save_vault_raw(items, error);
            }
        }
    }

    // Match by (origin, username) so multiple distinct accounts per origin coexist cleanly.
    for (auto &item : items) {
        if (item.origin == canon && item.username == cred.username) {
            if (!item.password.empty())
                sodium_memzero(item.password.data(), item.password.size());
            item.password = cred.password;
            if (!cred.notes.empty()) {
                if (!item.notes.empty())
                    sodium_memzero(item.notes.data(), item.notes.size());
                item.notes = cred.notes;
            }
            item.updated_at = now;
            out_id = item.id;
            return save_vault_raw(items, error);
        }
    }

    SavedCredential added;
    g_autofree gchar *uuid = g_uuid_string_random();
    added.id = !cred.id.empty() ? cred.id : (uuid ? uuid : std::to_string(now));
    added.origin = canon;
    added.username = cred.username;
    added.password = cred.password;
    added.notes = cred.notes;
    added.updated_at = now;
    out_id = added.id;
    items.push_back(std::move(added));
    return save_vault_raw(items, error);
}

bool password_vault_delete(const std::string &id) {
    if (id.empty())
        return false;
    auto items = load_vault_raw();
    size_t before = items.size();
    items.erase(std::remove_if(items.begin(), items.end(),
                               [&](const SavedCredential &c) { return c.id == id; }),
                items.end());
    if (items.size() == before)
        return false;
    std::string err;
    return save_vault_raw(items, err);
}

bool password_vault_clear_all() {
    std::string err;
    return kite_secret_clear(kVaultSecretKey, &err);
}

bool password_vault_is_encrypted_file(const char *path) {
    if (!path || !*path)
        return false;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    char buf[sizeof(kExportMagic) - 1] = {};
    in.read(buf, sizeof(buf));
    return in.gcount() == static_cast<std::streamsize>(sizeof(buf)) &&
           std::memcmp(buf, kExportMagic, sizeof(buf)) == 0;
}

bool password_vault_export_encrypted(const char *path,
                                     const char *passphrase,
                                     size_t &exported_count,
                                     std::string &error) {
    exported_count = 0;
    if (!path || !*path) {
        error = "Choose a destination file path.";
        return false;
    }
    if (!passphrase || std::strlen(passphrase) < 8) {
        error = "Choose a passphrase of at least 8 characters to encrypt exported passwords.";
        return false;
    }
    if (sodium_init() < 0) {
        error = "Could not initialize encryption.";
        return false;
    }

    auto items = load_vault_raw();
    std::string plaintext = serialize_vault_json(items);
    SecureStringGuard plain_guard{plaintext};

    std::string envelope(kExportMagic, sizeof(kExportMagic) - 1);
    envelope.resize(kHeaderSize + plaintext.size() + kTagSize);
    auto *hdr = reinterpret_cast<unsigned char *>(envelope.data());
    randombytes_buf(hdr + kSaltOffset, kHeaderSize - kSaltOffset);

    DerivedKey key;
    if (!key.derive(passphrase, hdr + kSaltOffset, error))
        return false;

    if (crypto_aead_xchacha20poly1305_ietf_encrypt(
            hdr + kHeaderSize, nullptr,
            reinterpret_cast<const unsigned char *>(plaintext.data()), plaintext.size(),
            hdr, kHeaderSize, nullptr, hdr + kNonceOffset, key.bytes) != 0) {
        error = "Failed to encrypt password export.";
        return false;
    }

    if (!kite_ini::atomic_write_file(path, envelope.data(), envelope.size(), error))
        return false;

    exported_count = items.size();
    return true;
}

bool password_vault_import_encrypted(const char *path,
                                     const char *passphrase,
                                     PasswordImportReport &report) {
    report = {};
    if (!path || !*path) {
        report.error = "Choose a password export file.";
        return false;
    }
    if (!passphrase || !*passphrase) {
        report.error = "Enter the passphrase for this encrypted password file.";
        return false;
    }
    if (sodium_init() < 0) {
        report.error = "Could not initialize decryption.";
        return false;
    }

    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        report.error = "Could not open password file.";
        return false;
    }
    auto fsize = in.tellg();
    if (fsize < static_cast<std::streamoff>(kHeaderSize + kTagSize) ||
        static_cast<size_t>(fsize) > kMaxImportFileSize) {
        report.error = "Invalid or unsupported encrypted password file.";
        return false;
    }
    in.seekg(0);
    std::string envelope(static_cast<size_t>(fsize), '\0');
    if (!in.read(envelope.data(), fsize)) {
        report.error = "Could not read encrypted password file.";
        return false;
    }
    if (envelope.rfind(kExportMagic, 0) != 0) {
        report.error = "Unrecognized file header (expected encrypted Kite password export).";
        return false;
    }

    const auto *hdr = reinterpret_cast<const unsigned char *>(envelope.data());
    DerivedKey key;
    if (!key.derive(passphrase, hdr + kSaltOffset, report.error))
        return false;

    std::string plaintext(envelope.size() - kHeaderSize - kTagSize, '\0');
    SecureStringGuard plain_guard{plaintext};

    if (crypto_aead_xchacha20poly1305_ietf_decrypt(
            reinterpret_cast<unsigned char *>(plaintext.data()), nullptr, nullptr,
            hdr + kHeaderSize, envelope.size() - kHeaderSize,
            hdr, kHeaderSize, hdr + kNonceOffset, key.bytes) != 0) {
        report.error = "Incorrect passphrase or tampered password file.";
        return false;
    }

    std::vector<SavedCredential> incoming;
    if (!parse_vault_json(plaintext, incoming, &report.error))
        return false;

    auto current = load_vault_raw();
    for (const auto &inc : incoming) {
        if (inc.origin.empty() || inc.password.empty()) {
            ++report.skipped;
            continue;
        }
        bool matched = false;
        for (auto &cur : current) {
            if (cur.origin == inc.origin && cur.username == inc.username) {
                matched = true;
                if (inc.updated_at >= cur.updated_at) {
                    if (!cur.password.empty())
                        sodium_memzero(cur.password.data(), cur.password.size());
                    cur.password = inc.password;
                    if (!inc.notes.empty())
                        cur.notes = inc.notes;
                    cur.updated_at = inc.updated_at > 0 ? inc.updated_at : g_get_real_time();
                    ++report.updated;
                } else {
                    ++report.skipped;
                }
                break;
            }
        }
        if (!matched) {
            SavedCredential copy = inc;
            bool id_taken = copy.id.empty() ||
                            std::any_of(current.begin(), current.end(),
                                        [&](const SavedCredential &ex) { return ex.id == copy.id; });
            if (id_taken) {
                g_autofree gchar *u = g_uuid_string_random();
                if (u)
                    copy.id = u;
            }
            if (copy.updated_at <= 0)
                copy.updated_at = g_get_real_time();
            current.push_back(std::move(copy));
            ++report.imported;
        }
    }

    if (!save_vault_raw(current, report.error))
        return false;
    return true;
}
