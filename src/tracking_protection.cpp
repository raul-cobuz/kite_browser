#include "tracking_protection.h"

#include <glib.h>
#include <webkit2/webkit2.h>

#include <string>

#include "adblock.h"
#include "settings.h"
#include "tracking_params.inc"

static std::string build_tracking_script(bool strip_params, bool strict_mode) {
    std::string js = "(function() {\n"
                     "  if (window.__kiteTrackingGuard) return;\n"
                     "  window.__kiteTrackingGuard = true;\n";
    if (strict_mode) {
        js += "  try {\n"
              "    Object.defineProperty(navigator, 'globalPrivacyControl', { value: true, configurable: true });\n"
              "    Object.defineProperty(navigator, 'doNotTrack', { value: '1', configurable: true });\n"
              "  } catch (e) {}\n";
    }
    if (strip_params) {
        js += "  var rules = " + std::string(kTrackingParamsJson) + ";\n"
              "  var names = new Set(rules.exact_names);\n"
              "  var prefixes = rules.prefixes;\n"
              "  function isTracking(name) {\n"
              "    var lower = name.toLowerCase();\n"
              "    if (names.has(lower)) return true;\n"
              "    return prefixes.some(function(prefix) { return lower.indexOf(prefix) === 0; });\n"
              "  }\n"
              "  function clean(value) {\n"
              "    try {\n"
              "      var url = new URL(value, document.baseURI);\n"
              "      if (url.protocol !== 'http:' && url.protocol !== 'https:') return null;\n"
              "      var removed = false;\n"
              "      Array.from(url.searchParams.keys()).forEach(function(name) {\n"
              "        if (isTracking(name)) {\n"
              "          url.searchParams.delete(name);\n"
              "          removed = true;\n"
              "        }\n"
              "      });\n"
              "      return removed ? url.href : null;\n"
              "    } catch (error) {\n"
              "      return null;\n"
              "    }\n"
              "  }\n";
    } else {
        js += "  function clean() { return null; }\n";
    }

    js += "  var strictMode = " + std::string(strict_mode ? "true" : "false") + ";\n"
          "  function hardenAnchor(link) {\n"
          "    var cleaned = clean(link.href);\n"
          "    if (cleaned) link.setAttribute('href', cleaned);\n"
          "    if (strictMode) {\n"
          "      if (link.hasAttribute('ping')) link.removeAttribute('ping');\n"
          "      try {\n"
          "        var u = new URL(link.href, document.baseURI);\n"
          "        if (u.origin !== location.origin && !link.getAttribute('referrerpolicy')) {\n"
          "          link.setAttribute('referrerpolicy', 'strict-origin');\n"
          "        }\n"
          "      } catch (e) {}\n"
          "    }\n"
          "  }\n"
          "  function cleanAnchors(root) {\n"
          "    var links = root.querySelectorAll ? root.querySelectorAll('a[href]') : [];\n"
          "    Array.prototype.forEach.call(links, hardenAnchor);\n"
          "  }\n"
          "  document.addEventListener('click', function(event) {\n"
          "    if (event.defaultPrevented || event.button !== 0) return;\n"
          "    var element = event.target;\n"
          "    while (element && element.tagName !== 'A') element = element.parentElement;\n"
          "    if (!element || !element.href) return;\n"
          "    hardenAnchor(element);\n"
          "  }, true);\n"
          "  if (document.readyState === 'loading')\n"
          "    document.addEventListener('DOMContentLoaded', function() { cleanAnchors(document); });\n"
          "  else\n"
          "    cleanAnchors(document);\n"
          "})();\n";
    return js;
}

static WebKitUserScript *tracking_script_handle = nullptr;

static void remove_tracking_script() {
    if (!tracking_script_handle)
        return;
    adblock_remove_script_from_all(tracking_script_handle);
    webkit_user_script_unref(tracking_script_handle);
    tracking_script_handle = nullptr;
}

void tracking_protection_reload() {
    remove_tracking_script();
    bool strip = settings_strip_tracking_params();
    const gchar *mode = settings_tracking_protection_mode();
    bool strict_mode = mode && g_ascii_strcasecmp(mode, "strict") == 0;
    if (!strip && !strict_mode)
        return;
    std::string script = build_tracking_script(strip, strict_mode);
    tracking_script_handle = webkit_user_script_new(
        script.c_str(), WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        strict_mode ? WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START : WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_END,
        nullptr, nullptr);
    adblock_add_script_to_all(tracking_script_handle);
}

void tracking_protection_init() {
    tracking_protection_reload();
}

void tracking_protection_set_enabled(bool enabled) {
    if (!enabled && g_ascii_strcasecmp(settings_tracking_protection_mode(), "strict") != 0)
        remove_tracking_script();
    else
        tracking_protection_reload();
}
