#pragma once

#include <string>

// Initialize localization, searching for compiled .mo catalogs in:
// locale_dir_override, $KITE_LOCALE_DIR, <exe_dir>/locale,
// <exe_dir>/../share/locale, ./build/release/locale, /usr/share/locale.
void kite_i18n_init(const char *locale_dir_override = nullptr);

// Translate msgid in the "kite" domain. Null-safe; returns msgid when untranslated.
const char *kite_tr(const char *msgid);

// Convenience std::string wrapper around kite_tr().
std::string kite_tr_s(const char *msgid);

// Switch active locale at runtime (e.g. "en", "es", "fr", "de", "es_ES.UTF-8").
void kite_set_locale(const char *locale);

// Return the active HTML language code (e.g. "en", "es", "fr", "de").
std::string kite_html_lang();
