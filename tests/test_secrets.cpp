#include "secrets.h"

#include <glib.h>
#include <glib/gstdio.h>

#include <cstdio>
#include <string>

#include "ai_logic.h"
#include "settings.h"

namespace {

int failures = 0;

void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

void expect_str(const std::string &actual, const std::string &expected, const char *label) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n",
                     label, expected.c_str(), actual.c_str());
        failures++;
    }
}

std::string g_captured_print;
std::string g_captured_printerr;
std::string g_captured_log;

void test_print_capture(const gchar *msg) {
    if (msg)
        g_captured_print += msg;
}

void test_printerr_capture(const gchar *msg) {
    if (msg)
        g_captured_printerr += msg;
}

void test_log_capture(const gchar *, GLogLevelFlags, const gchar *msg, gpointer) {
    if (msg) {
        g_captured_log += msg;
        g_captured_log.push_back('\n');
    }
}

std::string read_file_text(const char *path) {
    g_autofree gchar *contents = nullptr;
    gsize len = 0;
    if (!g_file_get_contents(path, &contents, &len, nullptr) || !contents)
        return {};
    return std::string(contents, len);
}

} // namespace

int main() {
    g_autoptr(GError) error = nullptr;
    gchar *tmp = g_dir_make_tmp("kite-secrets-XXXXXX", &error);
    if (!tmp) {
        std::fprintf(stderr, "Could not create temp dir: %s\n", error ? error->message : "unknown error");
        return 1;
    }
    g_setenv("XDG_CONFIG_HOME", tmp, TRUE);

    g_autofree gchar *kite_dir = g_build_filename(tmp, "kite", nullptr);
    g_mkdir_with_parents(kite_dir, 0700);
    g_autofree gchar *settings_path = g_build_filename(kite_dir, "settings.ini", nullptr);

    // 1. Direct keyring wrapper tests with mock keyring
    kite_secrets_reset_for_test();
    kite_secrets_use_mock_keyring_for_test(true);

    std::string val;
    check(!kite_secret_lookup("ai.api_key", val) && val.empty(),
          "empty keyring lookup returns false");
    check(kite_secret_store("ai.api_key", "gsk_direct_secret_001"),
          "mock keyring store succeeds");
    check(kite_secret_lookup("ai.api_key", val) && val == "gsk_direct_secret_001",
          "mock keyring lookup returns stored secret");
    check(kite_secret_clear("ai.api_key"), "mock keyring clear succeeds");
    check(!kite_secret_lookup("ai.api_key", val) && val.empty(),
          "cleared secret is absent from mock keyring");

    // 2. Legacy settings.ini -> keyring migration removes api_key from disk
    kite_secrets_reset_for_test();
    kite_secrets_use_mock_keyring_for_test(true);

    check(g_file_set_contents(
              settings_path,
              "[meta]\nschema_version=1\n"
              "[general]\nhomepage=https://example.org\n"
              "[ai]\nprovider=groq\nmodel=llama-3.3-70b-versatile\napi_key=gsk_legacy_secret_987\n",
              -1, nullptr),
          "write legacy settings.ini with plaintext api_key");

    load_settings();
    expect_str(settings_ai_api_key(), "gsk_legacy_secret_987",
               "legacy api_key migrated and loaded into settings_ai_api_key");

    {
        std::string disk = read_file_text(settings_path);
        check(disk.find("gsk_legacy_secret_987") == std::string::npos,
              "migrated settings.ini on disk no longer contains secret");
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr),
              "migrated settings.ini loads cleanly");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 2,
              "migrated settings.ini advanced to schema_version=2");
        check(!g_key_file_has_key(kf, "ai", "api_key", nullptr),
              "migrated settings.ini removed [ai] api_key");
    }

    // Reloading settings restores secret from keyring, not from disk
    load_settings();
    expect_str(settings_ai_api_key(), "gsk_legacy_secret_987",
               "subsequent load_settings restores api_key from keyring");

    // Setting a new key and saving never writes [ai] api_key to settings.ini
    settings_set_ai_api_key("sk-updated-key-555");
    save_settings();
    {
        std::string disk = read_file_text(settings_path);
        check(disk.find("sk-updated-key-555") == std::string::npos,
              "save_settings never writes api_key secret to disk");
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr),
              "saved settings.ini loads");
        check(!g_key_file_has_key(kf, "ai", "api_key", nullptr),
              "save_settings omits [ai] api_key");
    }
    load_settings();
    expect_str(settings_ai_api_key(), "sk-updated-key-555",
               "updated api_key persisted in keyring across reload");

    settings_set_ai_api_key("");
    save_settings();
    load_settings();
    expect_str(settings_ai_api_key(), "", "blank api_key clears secret from keyring");

    // 3. Missing-keyring fallback: no crash, works in memory, redacted warning, never writes to settings.ini
    kite_secrets_reset_for_test();
    kite_secrets_set_unavailable_for_test(true);

    // Install capture printerr handler and wrap it with log redaction
    g_captured_printerr.clear();
    GPrintFunc orig_printerr = g_set_printerr_handler(test_printerr_capture);
    kite_install_log_redaction();

    check(g_file_set_contents(
              settings_path,
              "[meta]\nschema_version=1\n"
              "[ai]\nprovider=groq\napi_key=gsk_fallback_secret_456\n",
              -1, nullptr),
          "write v1 settings.ini for unavailable keyring test");

    load_settings();
    expect_str(settings_ai_api_key(), "gsk_fallback_secret_456",
               "unavailable keyring falls back to in-memory session map");
    check(!g_captured_printerr.empty(),
          "unavailable keyring emits warning via g_printerr");
    check(g_captured_printerr.find("gsk_fallback_secret_456") == std::string::npos,
          "unavailable keyring warning does not leak raw secret");

    {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr),
              "settings.ini remains readable after failed migration");
        check(g_key_file_get_integer(kf, "meta", "schema_version", nullptr) == 1,
              "schema_version stays at 1 when keyring migration fails");
        check(g_key_file_has_key(kf, "ai", "api_key", nullptr),
              "unmigrated [ai] api_key preserved on disk when migration fails");
    }

    // Setting a secret and calling save_settings while keyring is unavailable must NEVER write it to disk
    settings_set_ai_api_key("sk-session-only-789");
    expect_str(settings_ai_api_key(), "sk-session-only-789",
               "session fallback stores newly set key in memory");
    save_settings();
    {
        std::string disk = read_file_text(settings_path);
        check(disk.find("sk-session-only-789") == std::string::npos,
              "save_settings never writes session-fallback secret to settings.ini");
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr),
              "settings.ini readable after save during keyring outage");
        check(!g_key_file_has_key(kf, "ai", "api_key", nullptr),
              "save_settings strips [ai] api_key even during keyring outage");
    }

    g_set_printerr_handler(orig_printerr);
    kite_secrets_reset_for_test();

    // 4. Secret redaction helpers
    kite_register_active_secret("custom_key", "my-super-secret-value-42");
    kite_register_active_secret("short_key", "12345");

    std::string raw_redacted = kite_redact_secrets(
        "Active=my-super-secret-value-42 short=12345 "
        "Authorization: Bearer tok_bearer_999 "
        "groq=gsk_abc123XYZ_9 openai=sk-proj-secret_abc123 "
        "api_key=raw_key_val api-key: \"quoted_val\" token=tok123 "
        "secret: sec_val password='my pass' max_tokens=1536 task-123");

    check(raw_redacted.find("my-super-secret-value-42") == std::string::npos,
          "active secret >= 6 chars redacted");
    check(raw_redacted.find("short=12345") != std::string::npos,
          "short string < 6 chars not falsely redacted");
    check(raw_redacted.find("tok_bearer_999") == std::string::npos,
          "Bearer token redacted");
    check(raw_redacted.find("gsk_abc123XYZ_9") == std::string::npos,
          "gsk_ token redacted");
    check(raw_redacted.find("sk-proj-secret_abc123") == std::string::npos,
          "sk- token redacted");
    check(raw_redacted.find("raw_key_val") == std::string::npos,
          "api_key= value redacted");
    check(raw_redacted.find("quoted_val") == std::string::npos,
          "api-key quoted value redacted");
    check(raw_redacted.find("tok123") == std::string::npos,
          "token= value redacted");
    check(raw_redacted.find("sec_val") == std::string::npos,
          "secret: value redacted");
    check(raw_redacted.find("my pass") == std::string::npos,
          "password= single-quoted value redacted");
    check(raw_redacted.find("max_tokens=1536") != std::string::npos,
          "non-secret max_tokens=1536 preserved");
    check(raw_redacted.find("task-123") != std::string::npos,
          "non-secret task-123 preserved");
    check(raw_redacted.find("[REDACTED]") != std::string::npos,
          "[REDACTED] marker present");

    // INI redaction helper
    std::string ini_input =
        "[general]\n"
        "homepage=https://example.org\n"
        "[ai]\n"
        "provider=groq\n"
        "api_key=gsk_ini_secret_111\n"
        "model=llama3.2\n"
        "[sync]\n"
        "passphrase=correct-horse-battery\n"
        "auth_token=tok_sync_222\n"
        "folder=/tmp/sync\n";
    std::string ini_redacted = kite_redact_ini_secrets(ini_input);
    check(ini_redacted.find("gsk_ini_secret_111") == std::string::npos,
          "INI redaction removes api_key value");
    check(ini_redacted.find("api_key=") == std::string::npos,
          "INI redaction strips api_key key");
    check(ini_redacted.find("correct-horse-battery") == std::string::npos,
          "INI redaction strips passphrase");
    check(ini_redacted.find("tok_sync_222") == std::string::npos,
          "INI redaction strips auth_token");
    check(ini_redacted.find("provider=groq") != std::string::npos,
          "INI redaction preserves non-secret AI provider");
    check(ini_redacted.find("homepage=https://example.org") != std::string::npos,
          "INI redaction preserves homepage");
    check(ini_redacted.find("folder=/tmp/sync") != std::string::npos,
          "INI redaction preserves sync folder");

    // ai_format_error redaction
    std::string formatted_err = ai_format_error(
        "groq",
        "https://api.groq.com/openai/v1/chat/completions?api_key=url_secret_333",
        "llama-3.3-70b-versatile",
        401,
        "Invalid API key provided: gsk_err_key_444 (Bearer sk-err-555) using my-super-secret-value-42");
    check(formatted_err.find("gsk_err_key_444") == std::string::npos,
          "ai_format_error redacts gsk_ key");
    check(formatted_err.find("sk-err-555") == std::string::npos,
          "ai_format_error redacts sk- bearer token");
    check(formatted_err.find("my-super-secret-value-42") == std::string::npos,
          "ai_format_error redacts registered active secret");
    check(formatted_err.find("[REDACTED]") != std::string::npos,
          "ai_format_error includes [REDACTED]");

    std::string conn_err = ai_format_error(
        "custom",
        "https://custom.test/v1?api_key=url_secret_333",
        "local",
        0,
        "");
    check(conn_err.find("url_secret_333") == std::string::npos,
          "ai_format_error redacts secret in endpoint URL");

    // GLib print / printerr / log handler redaction
    g_captured_print.clear();
    g_captured_printerr.clear();
    g_captured_log.clear();

    GPrintFunc prev_print = g_set_print_handler(test_print_capture);
    GPrintFunc prev_printerr_2 = g_set_printerr_handler(test_printerr_capture);
    GLogFunc prev_log = g_log_set_default_handler(test_log_capture, nullptr);

    kite_install_log_redaction();

    g_print("print leak gsk_log_print_123 and my-super-secret-value-42\n");
    g_printerr("printerr leak Bearer tok_log_err_456\n");
    g_warning("glog leak api_key=secret_log_789 sk-log-000");

    g_set_print_handler(prev_print);
    g_set_printerr_handler(prev_printerr_2);
    g_log_set_default_handler(prev_log, nullptr);

    check(g_captured_print.find("gsk_log_print_123") == std::string::npos &&
              g_captured_print.find("my-super-secret-value-42") == std::string::npos &&
              g_captured_print.find("[REDACTED]") != std::string::npos,
          "g_print handler redacts secrets");
    check(g_captured_printerr.find("tok_log_err_456") == std::string::npos &&
              g_captured_printerr.find("[REDACTED]") != std::string::npos,
          "g_printerr handler redacts secrets");
    check(g_captured_log.find("secret_log_789") == std::string::npos &&
              g_captured_log.find("sk-log-000") == std::string::npos &&
              g_captured_log.find("[REDACTED]") != std::string::npos,
          "g_log default handler redacts secrets");

    kite_secrets_reset_for_test();
    g_remove(settings_path);
    g_rmdir(kite_dir);
    g_rmdir(tmp);
    g_free(tmp);

    if (failures) {
        std::fprintf(stderr, "%d secrets test(s) failed\n", failures);
        return 1;
    }
    std::printf("secrets tests passed\n");
    return 0;
}
