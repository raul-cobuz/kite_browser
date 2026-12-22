#pragma once

#include <string>

struct KiteSecretBackend {
    bool (*store)(const char *profile_id, const char *config_dir, const char *key,
                  const char *value, bool *unavailable_out, std::string &error) = nullptr;
    bool (*lookup)(const char *profile_id, const char *config_dir, const char *key,
                   std::string &value_out, bool &found_out, bool *unavailable_out, std::string &error) = nullptr;
    bool (*clear)(const char *profile_id, const char *config_dir, const char *key,
                  bool *unavailable_out, std::string &error) = nullptr;
};

// Stores a secret in the desktop keyring (schema "org.kite.Browser.Secret").
// If the keyring is unavailable or locked, keeps the secret in a process-memory
// session fallback map, emits a redacted warning via g_printerr, and returns false.
// Passing an empty value clears the secret.
bool kite_secret_store(const char *key, const char *value, std::string *error = nullptr);

// Looks up a secret from the desktop keyring, falling back to the process-memory
// session map when the keyring is unavailable or locked.
// Returns true if a non-empty secret was found.
bool kite_secret_lookup(const char *key, std::string &value_out, std::string *error = nullptr);

// Removes a secret from both the desktop keyring and session fallback memory.
bool kite_secret_clear(const char *key, std::string *error = nullptr);

// Registers or unregisters an active in-memory secret (>= 6 chars) for log/error redaction.
void kite_register_active_secret(const std::string &name, const std::string &value);
void kite_unregister_active_secret(const std::string &name);

// Redacts active secrets (>= 6 chars) and common credential patterns to [REDACTED].
std::string kite_redact_secrets(const std::string &text);

// Strips secret keys and redacts secret patterns from INI-formatted text.
std::string kite_redact_ini_secrets(const std::string &ini_text);

// Installs GLib g_print, g_printerr, and g_log default handlers that redact secrets.
void kite_install_log_redaction();

// Test helpers for deterministic headless verification without D-Bus Secret Service.
void kite_secrets_use_mock_keyring_for_test(bool enabled);
void kite_secrets_set_unavailable_for_test(bool unavailable);
void kite_secrets_set_backend_for_test(const KiteSecretBackend *backend);
void kite_secrets_reset_for_test();
