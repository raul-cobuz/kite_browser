#pragma once

#include <glib.h>
#include <sodium.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

struct SavedCredential {
    std::string id;
    std::string origin;
    std::string username;
    std::string password;
    std::string notes;
    gint64 updated_at = 0;

    SavedCredential() = default;
    SavedCredential(const SavedCredential &) = default;
    SavedCredential &operator=(const SavedCredential &) = default;
    SavedCredential(SavedCredential &&other) noexcept = default;
    SavedCredential &operator=(SavedCredential &&other) noexcept = default;

    ~SavedCredential() {
        if (!password.empty())
            sodium_memzero(password.data(), password.size());
        if (!notes.empty())
            sodium_memzero(notes.data(), notes.size());
    }
};

struct PasswordGenOptions {
    int length = 20;
    bool uppercase = true;
    bool lowercase = true;
    bool digits = true;
    bool symbols = true;
};

struct PasswordImportReport {
    size_t imported = 0;
    size_t updated = 0;
    size_t skipped = 0;
    std::string error;
};

// Cryptographically secure password generator using libsodium CSPRNG.
bool password_generate(const PasswordGenOptions &opts, std::string &out_password, std::string &error);

// Per-profile keyring-backed multi-login credential vault.
std::vector<SavedCredential> password_vault_list(const std::string &search_query = "");
std::vector<SavedCredential> password_vault_for_origin(const std::string &origin);
bool password_vault_get(const std::string &id, SavedCredential &out);
bool password_vault_upsert(const SavedCredential &cred, std::string &out_id, std::string &error);
bool password_vault_delete(const std::string &id);
bool password_vault_clear_all();

// Authenticated encrypted import/export (Argon2id + XChaCha20-Poly1305).
bool password_vault_is_encrypted_file(const char *path);
bool password_vault_export_encrypted(const char *path,
                                     const char *passphrase,
                                     size_t &exported_count,
                                     std::string &error);
bool password_vault_import_encrypted(const char *path,
                                     const char *passphrase,
                                     PasswordImportReport &report);
