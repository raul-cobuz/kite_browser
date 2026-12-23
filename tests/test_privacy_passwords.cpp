#include <glib.h>
#include <glib/gstdio.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "adblock_rules.h"
#include "password_manager.h"
#include "profile.h"
#include "secrets.h"
#include "settings.h"

namespace fs = std::filesystem;

static int failures = 0;

static void check(bool cond, const char *label) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        ++failures;
    }
}

int main() {
    g_autofree gchar *tmp = g_dir_make_tmp("kite-priv-pw-XXXXXX", nullptr);
    check(tmp != nullptr, "create temp dir");
    if (!tmp)
        return 1;

    g_setenv("XDG_CONFIG_HOME", tmp, TRUE);
    g_setenv("XDG_DATA_HOME", tmp, TRUE);
    g_setenv("XDG_CACHE_HOME", tmp, TRUE);

    kite_secrets_reset_for_test();
    kite_secrets_use_mock_keyring_for_test(true);
    check(profile_init(), "profile_init");
    load_settings();

    // 1. HTTPS-only default-on & editable HTTP exception list
    check(https_only(), "HTTPS-only mode defaults to ON for new profiles");
    set_https_only(false);
    save_settings();
    load_settings();
    check(!https_only(), "HTTPS-only false persists");
    check(settings_reset_section("privacy"), "reset privacy section");
    check(https_only(), "resetting privacy section restores HTTPS-only default ON");

    check(!http_allowed("intranet.local"), "plain HTTP not allowed by default");
    set_http_allowed("Intranet.Local", true);
    check(http_allowed("INTRANET.local"), "HTTP exception lookup is case-insensitive");
    {
        auto ex = http_exceptions();
        check(ex.size() == 1 && ex[0] == "intranet.local", "HTTP exception normalized and listed");
    }
    save_settings();
    load_settings();
    check(http_allowed("intranet.local"), "HTTP exception persists across reload");
    set_http_allowed("intranet.local", false);
    check(!http_allowed("intranet.local"), "HTTP exception removed");

    // 2. Tracking protection levels, filter compiler & custom filter-list management
    check(g_strcmp0(settings_tracking_protection_mode(), "standard") == 0,
          "tracking protection defaults to standard");
    settings_set_tracking_protection_mode("STRICT");
    save_settings();
    load_settings();
    check(g_strcmp0(settings_tracking_protection_mode(), "strict") == 0,
          "strict tracking protection persists");
    settings_set_tracking_protection_mode("invalid-mode");
    check(g_strcmp0(settings_tracking_protection_mode(), "standard") == 0,
          "invalid tracking mode falls back to standard");

    const std::string sample_filter =
        "! Title: Test Filter\n"
        "[Adblock Plus 2.0]\n"
        "0.0.0.0 hosts-tracker.example\n"
        "plain-domain.example\n"
        "||abp-tracker.example^$third-party\n"
        "@@||trusted.example^\n"
        "##.sponsored-box\n"
        "news.example##.inline-ad\n"
        "/unsupported-regex-[a-z]+/$script\n";

    CompiledFilterResult std_res = adblock_compile_filter_text(sample_filter, TrackingProtectionLevel::Standard);
    check(std_res.valid, "sample filter compiles in Standard mode");
    check(std_res.block_rules == 3, "compiled 3 block rules");
    check(std_res.allow_rules == 1, "compiled 1 allow rule");
    check(std_res.cosmetic_rules == 2, "compiled 2 cosmetic rules");
    check(std_res.skipped_lines >= 1, "unsupported regex line counted as skipped");
    check(std_res.json_array.find("\"third-party\"") != std::string::npos,
          "Standard mode preserves third-party load-type");

    CompiledFilterResult strict_res = adblock_compile_filter_text(sample_filter, TrackingProtectionLevel::Strict);
    check(strict_res.valid, "sample filter compiles in Strict mode");
    check(strict_res.json_array.find("\"third-party\"") == std::string::npos,
          "Strict mode promotes third-party tracker rule to all-party");

    std::string list_id;
    std::string fl_err;
    check(!filter_list_add("Insecure", "http://evil.example/filters.txt", list_id, fl_err),
          "non-HTTPS remote filter list URL is rejected");
    check(filter_list_add("Custom Privacy", "https://filters.example/privacy.txt", list_id, fl_err) && !list_id.empty(),
          "HTTPS custom filter list added");
    check(filter_list_store_fetched_content(list_id, sample_filter, TrackingProtectionLevel::Standard, fl_err),
          "store and compile fetched custom filter list");

    {
        auto lists = filter_lists_load();
        check(lists.size() == 1 && lists[0].id == list_id && lists[0].enabled && lists[0].rule_count == 6 &&
                  lists[0].last_updated_us > 0,
              "custom filter list metadata and rule count persisted");
    }

    size_t std_total = 0;
    size_t strict_total = 0;
    std::string combined_std = filter_lists_build_combined_webkit_json("[]", TrackingProtectionLevel::Standard, &std_total);
    std::string combined_strict =
        filter_lists_build_combined_webkit_json("[]", TrackingProtectionLevel::Strict, &strict_total);
    check(std_total == 6, "Standard combined JSON includes custom list rules");
    check(strict_total > std_total, "Strict combined JSON adds extra anti-fingerprinting/tracker rules");

    check(filter_list_set_enabled(list_id, false), "disable custom filter list");
    size_t disabled_total = 0;
    filter_lists_build_combined_webkit_json("[]", TrackingProtectionLevel::Standard, &disabled_total);
    check(disabled_total == 0, "disabled custom filter list excluded from combined JSON");

    filter_list_record_error(list_id, "HTTP 503 Service Unavailable");
    {
        auto lists = filter_lists_load();
        check(lists.size() == 1 && lists[0].last_error.find("503") != std::string::npos,
              "filter list fetch error recorded gracefully");
    }
    check(filter_list_remove(list_id) && filter_lists_load().empty(), "remove custom filter list");

    // 3. Permission management: policy presets, per-site rules, and automatic expiry
    check(g_strcmp0(settings_permission_preset(), "balanced") == 0, "permission preset defaults to balanced");
    check(settings_permission_preset_decision("strict", "media", true) == 0 &&
              settings_permission_preset_decision("strict", "geolocation", true) == 0 &&
              settings_permission_preset_decision("strict", "notifications", true) == 0,
          "strict preset auto-denies camera/mic, geolocation, and notifications");
    check(settings_permission_preset_decision("balanced", "media", true) == -1 &&
              settings_permission_preset_decision("balanced", "media-key-system", true) == 1 &&
              settings_permission_preset_decision("balanced", "media-key-system", false) == -1,
          "balanced preset prompts for media and allows DRM only on HTTPS");
    check(settings_permission_preset_decision("permissive", "notifications", true) == 1 &&
              settings_permission_preset_decision("permissive", "media", true) == -1,
          "permissive preset allows notifications on HTTPS while still prompting for camera/mic");

    settings_set_permission_preset("strict");
    settings_set_permission_expiry_hours(24);
    remember_permission_decision_ex("notifications", "https://chat.example", TRUE, false);
    remember_permission_decision_ex("media", "https://meet.example", TRUE, true); // session-only
    save_settings();

    check(get_permission_decision("notifications", "https://chat.example") == 1, "persistent permission allowed");
    check(get_permission_decision("media", "https://meet.example") == 1, "session permission allowed during session");
    check(settings_prune_expired_permissions(false) == 0, "non-session prune keeps fresh permissions");
    check(settings_prune_expired_permissions(true) == 1, "session-end prune expires session-only permission");
    check(get_permission_decision("media", "https://meet.example") == -1, "session permission gone after session end");
    check(get_permission_decision("notifications", "https://chat.example") == 1,
          "persistent permission survives session end");

    // Simulate an aged permission older than 24 hours (e.g. 48 hours ago)
    remember_permission_decision_ex("geolocation", "https://old-map.example", TRUE, false);
    save_settings();
    {
        g_autofree gchar *settings_path = g_build_filename(profile_config_dir(), "settings.ini", nullptr);
        g_autoptr(GKeyFile) kf = g_key_file_new();
        check(g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr), "load settings.ini for age test");
        g_autofree gchar *pkey = permission_key("geolocation", "https://old-map.example");
        gint64 stale_ts = g_get_real_time() - (48LL * 3600LL * G_USEC_PER_SEC);
        std::string meta = std::to_string(stale_ts) + ",persist";
        g_key_file_set_string(kf, "permissions_meta", pkey, meta.c_str());
        check(g_key_file_save_to_file(kf, settings_path, nullptr), "write aged permission metadata");
    }
    load_settings();
    check(get_permission_decision("geolocation", "https://old-map.example") == -1,
          "aged permission older than expiry_hours is automatically expired");
    check(get_permission_decision("notifications", "https://chat.example") == 1,
          "fresh permission within expiry_hours is retained");

    settings_clear_permission_decision("notifications", "https://chat.example");
    check(get_permission_decision("notifications", "https://chat.example") == -1 &&
              settings_list_permissions().empty(),
          "clearing individual permission removes it from list");

    // 4. Password generator, multi-login vault, edit/delete & encrypted import/export
    {
        PasswordGenOptions bad_opts;
        bad_opts.uppercase = false;
        bad_opts.lowercase = false;
        bad_opts.digits = false;
        bad_opts.symbols = false;
        std::string pw, err;
        check(!password_generate(bad_opts, pw, err), "generator rejects empty character-class selection");

        PasswordGenOptions opts;
        opts.length = 28;
        opts.uppercase = true;
        opts.lowercase = true;
        opts.digits = true;
        opts.symbols = true;
        std::string pw1, pw2;
        check(password_generate(opts, pw1, err) && password_generate(opts, pw2, err), "CSPRNG generates passwords");
        check(pw1.size() == 28 && pw2.size() == 28 && pw1 != pw2, "generated passwords match length and differ");
        bool has_u = false, has_l = false, has_d = false, has_s = false;
        for (unsigned char c : pw1) {
            if (std::isupper(c))
                has_u = true;
            else if (std::islower(c))
                has_l = true;
            else if (std::isdigit(c))
                has_d = true;
            else
                has_s = true;
        }
        check(has_u && has_l && has_d && has_s, "generated password includes every enabled character class");
    }

    {
        SavedCredential c1;
        c1.origin = "https://portal.example";
        c1.username = "alice@example.com";
        c1.password = "Alice$ecret123!";
        c1.notes = "Personal account";

        SavedCredential c2;
        c2.origin = "https://portal.example";
        c2.username = "bob@example.com";
        c2.password = "Bob$ecret456!";
        c2.notes = "Work account";

        std::string id1, id2, err;
        check(password_vault_upsert(c1, id1, err) && !id1.empty(), "insert first login for origin");
        check(password_vault_upsert(c2, id2, err) && !id2.empty() && id1 != id2,
              "insert second login for same origin");

        auto origin_creds = password_vault_for_origin("https://portal.example:443/login");
        check(origin_creds.size() == 2, "multiple logins supported and matched per normalized origin");

        // Edit credential 1
        c1.id = id1;
        c1.password = "AliceUpdated#789!";
        c1.notes = "Rotated password";
        std::string updated_id;
        check(password_vault_upsert(c1, updated_id, err) && updated_id == id1, "edit existing credential in place");
        SavedCredential fetched;
        check(password_vault_get(id1, fetched) && fetched.password == "AliceUpdated#789!" &&
                  fetched.notes == "Rotated password",
              "edited credential fields persisted");
        check(password_vault_list("bob").size() == 1, "search query filters credentials");

        // Encrypted export
        fs::path enc_file = fs::path(tmp) / "vault.kitepw";
        size_t exported = 0;
        const char *pass = "MasterPassphrase!2026";
        check(password_vault_export_encrypted(enc_file.c_str(), pass, exported, err) && exported == 2,
              "export encrypted password vault");
        check(password_vault_is_encrypted_file(enc_file.c_str()), "encrypted export magic header recognized");

        // Verify plaintext secrets do not appear anywhere in the exported file
        std::ifstream in(enc_file, std::ios::binary);
        std::string raw_bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check(raw_bytes.find("AliceUpdated") == std::string::npos &&
                  raw_bytes.find("alice@example.com") == std::string::npos,
              "exported file contains no plaintext credentials");

        // Clear vault & test wrong passphrase + tampered ciphertext rejection
        check(password_vault_clear_all() && password_vault_list().empty(), "clear password vault");

        PasswordImportReport bad_pw_rep;
        check(!password_vault_import_encrypted(enc_file.c_str(), "WrongPassphrase", bad_pw_rep) &&
                  password_vault_list().empty(),
              "wrong passphrase rejected during encrypted import");

        fs::path tampered_file = fs::path(tmp) / "tampered.kitepw";
        {
            std::string tampered = raw_bytes;
            tampered.back() ^= 0x5A;
            std::ofstream out(tampered_file, std::ios::binary);
            out.write(tampered.data(), static_cast<std::streamsize>(tampered.size()));
        }
        PasswordImportReport tampered_rep;
        check(!password_vault_import_encrypted(tampered_file.c_str(), pass, tampered_rep) &&
                  password_vault_list().empty(),
              "tampered encrypted file fails AEAD authentication");

        // Valid import round-trip
        PasswordImportReport ok_rep;
        check(password_vault_import_encrypted(enc_file.c_str(), pass, ok_rep) && ok_rep.imported == 2 &&
                  ok_rep.updated == 0,
              "valid passphrase imports encrypted credentials");
        check(password_vault_for_origin("https://portal.example").size() == 2,
              "both multi-login credentials restored after encrypted import");

        // Re-import updates existing credentials rather than duplicating
        PasswordImportReport re_rep;
        check(password_vault_import_encrypted(enc_file.c_str(), pass, re_rep) && re_rep.imported == 0 &&
                  re_rep.updated == 2 && password_vault_list().size() == 2,
              "re-importing encrypted backup updates without duplicating");

        // Delete one credential
        check(password_vault_delete(id2) && password_vault_for_origin("https://portal.example").size() == 1,
              "delete single credential keeps sibling login on same origin");
    }

    // 5. Clear-on-exit categories & per-site clear exceptions
    {
        ClearOnExitConfig cfg;
        cfg.history = true;
        cfg.cookies = true;
        cfg.cache = false;
        cfg.local_storage = true;
        cfg.downloads = true;
        cfg.session_tabs = true;
        settings_set_clear_on_exit(true);
        settings_set_clear_on_exit_config(cfg);
        settings_set_clear_exception_host("Keep-Login.Example", true);
        save_settings();
        load_settings();

        ClearOnExitConfig loaded = settings_clear_on_exit_config();
        check(settings_clear_on_exit(), "clear on exit enabled");
        check(loaded.history && loaded.cookies && !loaded.cache && loaded.local_storage && loaded.downloads &&
                  loaded.session_tabs,
              "all 6 clear-on-exit categories round-trip accurately");
        check(settings_is_clear_exception_host("KEEP-LOGIN.example"),
              "clear-on-exit whitelisted host lookup is case-insensitive");
        auto hosts = settings_clear_exception_hosts();
        check(hosts.size() == 1 && hosts[0] == "keep-login.example",
              "whitelisted host normalized in list");
        settings_set_clear_exception_host("keep-login.example", false);
        check(!settings_is_clear_exception_host("keep-login.example") && settings_clear_exception_hosts().empty(),
              "removing clear-on-exit exception clears whitelist");
    }

    kite_secrets_reset_for_test();
    fs::remove_all(tmp);

    if (failures > 0) {
        std::fprintf(stderr, "%d test(s) failed in test_privacy_passwords.\n", failures);
        return 1;
    }
    std::printf("All privacy & passwords P1 tests passed.\n");
    return 0;
}
