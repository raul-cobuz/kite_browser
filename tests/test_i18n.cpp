#include "i18n.h"

#include <glib.h>
#include <glib/gstdio.h>

#include <cstdio>
#include <cstring>
#include <string>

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

int main() {
    kite_i18n_init();

    // Null and empty string safety (must never return gettext PO header).
    expect_str(kite_tr(nullptr), "", "kite_tr(nullptr) returns empty string");
    expect_str(kite_tr(""), "", "kite_tr(\"\") returns empty string");
    expect_str(kite_tr_s(nullptr), "", "kite_tr_s(nullptr) returns empty string");

    // English / default
    kite_set_locale("en");
    expect_str(kite_html_lang(), "en", "html lang for en");
    expect_str(kite_tr("Reload"), "Reload", "English Reload");
    expect_str(kite_tr_s("History"), "History", "English History");

    // Spanish
    kite_set_locale("es");
    expect_str(kite_html_lang(), "es", "html lang for es");
    expect_str(kite_tr("Reload"), "Recargar", "Spanish Reload");
    expect_str(kite_tr("History"), "Historial", "Spanish History");
    expect_str(kite_tr("New tab"), "Nueva pestaña", "Spanish New tab UTF-8");
    expect_str(kite_tr("Bookmarks"), "Marcadores", "Spanish Bookmarks");

    // French
    kite_set_locale("fr");
    expect_str(kite_html_lang(), "fr", "html lang for fr");
    expect_str(kite_tr("Reload"), "Actualiser", "French Reload");
    expect_str(kite_tr("Bookmarks"), "Marque-pages", "French Bookmarks");
    expect_str(kite_tr("Settings"), "Paramètres", "French Settings UTF-8");

    // German
    kite_set_locale("de");
    expect_str(kite_html_lang(), "de", "html lang for de");
    expect_str(kite_tr("Reload"), "Neu laden", "German Reload");
    expect_str(kite_tr("Settings"), "Einstellungen", "German Settings");
    expect_str(kite_tr("New tab"), "Neuer Tab", "German New tab");

    // Full locale tag with region & encoding even if system locale is not generated
    kite_set_locale("es_ES.UTF-8");
    expect_str(kite_html_lang(), "es", "html lang for es_ES.UTF-8");
    expect_str(kite_tr("Reload"), "Recargar", "es_ES.UTF-8 translates Reload");

    // Untranslated key falls back to msgid
    expect_str(kite_tr("UntranslatedString_XYZ_987"), "UntranslatedString_XYZ_987",
               "untranslated msgid falls back to itself");

    // Switching back to C / en resets translations
    kite_set_locale("C");
    expect_str(kite_html_lang(), "en", "html lang for C defaults to en");
    expect_str(kite_tr("Reload"), "Reload", "C locale returns msgid");

    // Verify override directory & KITE_LOCALE_DIR discovery
    gchar *tmp = g_dir_make_tmp("kite-i18n-test-XXXXXX", nullptr);
    check(tmp != nullptr, "created temp dir");
    if (tmp) {
        kite_i18n_init(tmp);
        kite_set_locale("es");
        // Empty override dir has no .mo, so returns msgid unless dgettext finds another domain (it won't).
        expect_str(kite_tr("Kite_Missing_In_Empty_Override"), "Kite_Missing_In_Empty_Override",
                   "empty override dir returns msgid");

        // Copy es/LC_MESSAGES/kite.mo into tmp to verify explicit override loading
        gchar *src_mo = nullptr;
        for (const char *cand : {"./locale/es/LC_MESSAGES/kite.mo", "./build/release/locale/es/LC_MESSAGES/kite.mo"}) {
            if (g_file_test(cand, G_FILE_TEST_IS_REGULAR)) {
                src_mo = g_strdup(cand);
                break;
            }
        }
        if (src_mo) {
            gchar *contents = nullptr;
            gsize len = 0;
            if (g_file_get_contents(src_mo, &contents, &len, nullptr)) {
                gchar *dst_dir = g_build_filename(tmp, "es", "LC_MESSAGES", nullptr);
                g_mkdir_with_parents(dst_dir, 0755);
                gchar *dst_mo = g_build_filename(dst_dir, "kite.mo", nullptr);
                g_file_set_contents(dst_mo, contents, static_cast<gssize>(len), nullptr);

                kite_i18n_init(tmp);
                kite_set_locale("es");
                expect_str(kite_tr("Reload"), "Recargar", "explicit override loads kite.mo");

                g_setenv("KITE_LOCALE_DIR", tmp, TRUE);
                kite_i18n_init(nullptr);
                kite_set_locale("es");
                expect_str(kite_tr("History"), "Historial", "KITE_LOCALE_DIR env var loads kite.mo");
                g_unsetenv("KITE_LOCALE_DIR");

                g_remove(dst_mo);
                g_rmdir(dst_dir);
                gchar *es_dir = g_build_filename(tmp, "es", nullptr);
                g_rmdir(es_dir);
                g_free(es_dir);
                g_free(dst_mo);
                g_free(dst_dir);
                g_free(contents);
            }
            g_free(src_mo);
        }
        g_rmdir(tmp);
        g_free(tmp);
    }

    if (failures) {
        std::fprintf(stderr, "%d i18n test(s) failed\n", failures);
        return 1;
    }
    return 0;
}
