#include "dark_mode.h"

#include "adblock.h"
#include "browser_window.h"
#include "kite_urls.h"
#include "settings.h"
#include "tabs.h"
#include "theme_logic.h"
#include "url_utils.h"

#include <gio/gio.h>
#include <string>

// WebKit gets the native scheme from GTK. The page script checks the authored
// palette, then supplies a dark palette only when the page is light.
static const char *DARK_MODE_JS = R"JS(
(function () {
  'use strict';

  if (location.protocol === 'kite:' || location.protocol === 'about:') return;
  if (document.contentType === 'application/pdf') return;

  if (window.__kiteDarkMode) {
    window.__kiteDarkMode.enable();
    return;
  }

  const root = () => document.documentElement;
  const scheme = window.matchMedia('(prefers-color-scheme: dark)');
  const attribute = 'data-kite-dark-color';
  const base = [25, 26, 29, 1];
  const white = [255, 255, 255, 1];
  const textContrast = 6;
  const media = /^(img|picture|svg|video|canvas|iframe|embed|object)$/;
  const ignored = /^(head|script|style|link|meta|title|base|noscript|template|source|track)$/;
  const borders = ['border-top', 'border-right', 'border-bottom', 'border-left', 'outline'];
  const gradient = /(?:repeating-)?(?:linear|radial|conic)-gradient\(/i;
  const imageURL = /\burl\(/i;
  const colorToken = /url\("(?:\\.|[^"\\])*"\)|(?:rgba?|color|oklch|oklab|lch|lab)\([^()]*\)|#[\da-f]{3,8}\b/gi;
  const colors = new Map();
  const canvas = document.createElement('canvas');
  canvas.width = canvas.height = 1;
  const context = canvas.getContext('2d', { willReadFrequently: true });

  let enabled = false;
  let sheet = null;
  let rules = new Map();
  const pending = new Set();
  let frame = null;
  let themeDirty = false;
  let nativeDark = null;

  function parseColor(value) {
    if (!value || value === 'none' || value === 'transparent') return null;
    if (colors.has(value)) return colors.get(value);
    const match = value.match(/^rgba?\(\s*([\d.]+),\s*([\d.]+),\s*([\d.]+)(?:,\s*([\d.]+))?\)$/i);
    let color = null;
    if (match) {
      color = [+match[1], +match[2], +match[3], match[4] === undefined ? 1 : +match[4]];
    } else if (context && CSS.supports('color', value)) {
      // Normalize modern CSS color spaces to the WebView's sRGB output.
      context.clearRect(0, 0, 1, 1);
      context.fillStyle = value;
      context.fillRect(0, 0, 1, 1);
      const pixel = context.getImageData(0, 0, 1, 1).data;
      color = [pixel[0], pixel[1], pixel[2], pixel[3] / 255];
    }
    if (colors.size >= 2048) colors.clear();
    colors.set(value, color);
    return color;
  }

  function cssColor([r, g, b, a]) {
    return `rgba(${Math.round(r)}, ${Math.round(g)}, ${Math.round(b)}, ${a})`;
  }

  function blend(color, background) {
    const [r, g, b, a] = color;
    return [
      r * a + background[0] * (1 - a),
      g * a + background[1] * (1 - a),
      b * a + background[2] * (1 - a),
      1
    ];
  }

  function linearChannel(channel) {
    const value = channel / 255;
    return value <= 0.04045 ? value / 12.92 : ((value + 0.055) / 1.055) ** 2.4;
  }

  function luminance([r, g, b]) {
    return 0.2126 * linearChannel(r) + 0.7152 * linearChannel(g) + 0.0722 * linearChannel(b);
  }

  function contrast(first, second) {
    return (Math.max(first, second) + 0.05) / (Math.min(first, second) + 0.05);
  }

  function mix(color, target, amount) {
    return [
      color[0] + (target[0] - color[0]) * amount,
      color[1] + (target[1] - color[1]) * amount,
      color[2] + (target[2] - color[2]) * amount,
      color[3]
    ];
  }

  function darkSurface(color) {
    if (!color) return color;
    const brightness = luminance(color);
    if (brightness <= 0.10) return color;
    const [r, g, b, a] = color;
    const spread = Math.max(r, g, b) - Math.min(r, g, b);
    // Keep colored surfaces tinted and retain some separation between cards and canvas.
    const multiplier = 0.11 + 0.28 * spread / 255 + 0.13 * (1 - brightness);
    return [r * multiplier, g * multiplier, b * multiplier, a];
  }

  function readable(color, background, minimum) {
    if (!color || color[3] === 0) return color;
    const brightness = luminance(background);
    const ratio = candidate => contrast(luminance(blend(candidate, background)), brightness);
    if (ratio(color) >= minimum) return color;
    const target = contrast(1, brightness) >= minimum ? white : [0, 0, 0, 1];
    let low = 0, high = 1;
    for (let i = 0; i < 8; ++i) {
      const amount = (low + high) / 2;
      if (ratio(mix(color, target, amount)) < minimum)
        low = amount;
      else
        high = amount;
    }
    const result = mix(color, target, high);
    if (minimum > 3 && ratio(result) < minimum)
      result[3] = 1;
    return result;
  }

  function mapGradient(value, transform) {
    return value.replace(colorToken, token => {
      const color = parseColor(token);
      if (!color) return token;
      const mapped = transform(color);
      return mapped === color ? token : cssColor(mapped);
    });
  }

  function surface(style, parent, convert) {
    const original = parseColor(style.backgroundColor);
    const image = style.backgroundImage;
    const usesImage = imageURL.test(image);
    const textClip = style.backgroundClip.includes('text');
    const changed = convert && !usesImage && !textClip;
    const color = changed ? darkSurface(original) : original;
    let background = color ? blend(color, parent.background) : parent.background;
    let mappedImage = image;
    const stops = [];
    if (!textClip && !usesImage && gradient.test(image)) {
      mappedImage = mapGradient(image, stop => {
        const mapped = changed ? darkSurface(stop) : stop;
        stops.push(blend(mapped, background));
        return mapped;
      });
      if (stops.length) background = stops.reduce((a, b) => luminance(a) > luminance(b) ? a : b);
    }
    const photo = !textClip && (usesImage || (parent.photo && (!color || color[3] < 0.95) && !stops.length));
    return { original, color, background, mappedImage, photo, textClip };
  }

  // Inspect the page with our stylesheet disabled. Large app shells can paint
  // the viewport while both HTML and BODY are transparent.
  function pageIsDark() {
    const width = document.documentElement.clientWidth;
    const height = document.documentElement.clientHeight;
    const schemes = getComputedStyle(root()).colorScheme.split(' ');
    const darkCanvas = schemes.includes('dark') && (scheme.matches || !schemes.includes('light'));
    const defaultSurface = { background: darkCanvas ? base : white, photo: false };
    const cache = new WeakMap();
    function originalSurface(element) {
      if (!element) return defaultSurface;
      if (!cache.has(element))
        cache.set(element, surface(getComputedStyle(element), originalSurface(element.parentElement), false));
      return cache.get(element);
    }

    const canvas = originalSurface(document.body || root()).background;
    let dark = 0, light = 0;
    for (const x of [0.2, 0.5, 0.8]) {
      for (const y of [0.2, 0.5, 0.8]) {
        const hit = document.elementFromPoint(width * x, height * y);
        const painted = originalSurface(hit || document.body || root()).background;
        if (luminance(painted) < 0.12) ++dark;
        else ++light;
      }
    }
    if (dark >= 6) return true;
    return luminance(canvas) < 0.12 && dark >= light;
  }

  function declarations(style, info, pseudo = false) {
    const properties = [];
    const set = (property, value) => properties.push(`${property}:${value}!important`);

    if (info.color !== info.original) set('background-color', cssColor(info.color));
    if (info.mappedImage !== style.backgroundImage) set('background-image', info.mappedImage);

    if (info.photo) return properties.join(';');
    if (info.textClip && gradient.test(style.backgroundImage)) {
      const image = mapGradient(style.backgroundImage, color => readable(color, info.background, textContrast));
      if (image !== style.backgroundImage) set('background-image', image);
    }
    const foreground = parseColor(style.color);
    const text = readable(foreground, info.background, textContrast);
    if (text !== foreground) set('color', cssColor(text));

    const fill = parseColor(style.webkitTextFillColor);
    // The computed value of currentColor already follows the color override.
    if (style.webkitTextFillColor !== style.color) {
      const readableFill = readable(fill, info.background, textContrast);
      if (readableFill !== fill) set('-webkit-text-fill-color', cssColor(readableFill));
    }

    const placeholder = pseudo && style.opacity > 0 && style.opacity < 1;
    if (placeholder && text !== foreground) set('opacity', '1');
    for (const border of borders) {
      if (parseFloat(style.getPropertyValue(border + '-width')) <= 0 ||
          style.getPropertyValue(border + '-style') === 'none') continue;
      const original = parseColor(style.getPropertyValue(border + '-color'));
      const color = readable(original, info.background, border === 'outline' ? 3 : 1.7);
      if (color !== original) set(border + '-color', cssColor(color));
    }
    return properties.join(';');
  }

  function readElement(element, cache) {
    if (!element.isConnected || ignored.test(element.localName) || element.namespaceURI !== 'http://www.w3.org/1999/xhtml')
      return null;

    function convertedSurface(node) {
      if (!node) return { background: base, photo: false };
      if (!cache.has(node)) {
        const parent = convertedSurface(node.parentElement);
        cache.set(node, surface(getComputedStyle(node), parent, !media.test(node.localName)));
      }
      return cache.get(node);
    }

    const style = getComputedStyle(element);
    if (style.display === 'none') return null;
    const info = convertedSurface(element);
    // Media can inherit currentColor from its parent, but keeps its own paint.
    const normal = media.test(element.localName) ? '' : declarations(style, info);
    const pseudos = [];
    if (!media.test(element.localName)) {
      for (const pseudo of ['::before', '::after', '::placeholder']) {
        if (pseudo === '::placeholder' && !element.matches('input[placeholder],textarea[placeholder]')) continue;
        const computed = getComputedStyle(element, pseudo);
        if (pseudo !== '::placeholder' && (computed.content === 'none' || computed.content === 'normal')) continue;
        const css = declarations(computed, surface(computed, info, true), pseudo === '::placeholder');
        if (css) pseudos.push([pseudo, css]);
      }
    }
    return [normal, pseudos];
  }

  function writeElement(element, paint) {
    if (!paint || (!paint[0] && !paint[1].length)) {
      element.removeAttribute(attribute);
      return;
    }
    const [normal, pseudos] = paint;
    const key = JSON.stringify(paint);
    if (!rules.has(key)) {
      const id = String(rules.size);
      // Specificity wins over ordinary site rules while the page retains its
      // inline declarations and can keep updating them through JS.
      const selector = `[${attribute}="${id}"]:not(#kite-dark-specificity#kite-dark-specificity#kite-dark-specificity)`;
      if (normal) sheet.insertRule(`${selector}{${normal}}`, sheet.cssRules.length);
      for (const [pseudo, css] of pseudos)
        sheet.insertRule(`${selector}${pseudo}{${css}}`, sheet.cssRules.length);
      rules.set(key, id);
    }
    const id = rules.get(key);
    if (element.getAttribute(attribute) !== id) element.setAttribute(attribute, id);
  }

  function clearPaint() {
    document.querySelectorAll(`[${attribute}]`).forEach(element => element.removeAttribute(attribute));
    sheet.replaceSync('');
    rules.clear();
    pending.clear();
  }

  function enqueue(element) {
    if (element?.nodeType === Node.ELEMENT_NODE && element.isConnected) pending.add(element);
  }

  function run() {
    frame = null;
    if (!enabled) return;
    sheet.disabled = true;
    const updates = [];
    try {
      if (themeDirty) {
        themeDirty = false;
        const dark = pageIsDark();
        if (nativeDark !== dark) {
          clearPaint();
          nativeDark = dark;
          if (!dark) {
            // Supply a canvas color for transparent documents. Authored root
            // backgrounds are transformed by the same rules as other surfaces.
            sheet.replaceSync(`:root{color-scheme:dark!important;background-color:${cssColor(base)}}`);
            enqueue(root());
          }
        }
      }
      if (!nativeDark) {
        const cache = new WeakMap();
        // Take one snapshot of authored styles and paint it atomically. A
        // partial pass can leave dark text on a newly darkened ancestor.
        for (const subtree of pending) {
          if (!subtree.isConnected) continue;
          let parent = subtree.parentElement;
          while (parent && !pending.has(parent)) parent = parent.parentElement;
          if (parent) continue;
          const walker = document.createTreeWalker(subtree, NodeFilter.SHOW_ELEMENT, {
            acceptNode: element => ignored.test(element.localName) || media.test(element.localName) ||
              element.namespaceURI !== 'http://www.w3.org/1999/xhtml' ? NodeFilter.FILTER_REJECT : NodeFilter.FILTER_ACCEPT
          });
          for (let element = subtree; element; element = walker.nextNode()) {
            updates.push([element, readElement(element, cache)]);
          }
        }
        pending.clear();
      }
    } finally {
      sheet.disabled = nativeDark !== false;
    }
    for (const [element, paint] of updates) writeElement(element, paint);
  }

  function schedule() {
    if (enabled && frame === null) frame = requestAnimationFrame(run);
  }

  function refresh() {
    if (!sheet) return;
    themeDirty = true;
    if (nativeDark === false) enqueue(root());
    schedule();
  }

  function stylesheetLoaded(event) {
    if (event.target.matches?.('link[rel~="stylesheet"]')) refresh();
  }

  const observer = new MutationObserver(mutations => {
    for (const { type, target, attributeName, addedNodes } of mutations) {
      if (attributeName === attribute) continue;
      const element = target.nodeType === Node.ELEMENT_NODE ? target : target.parentElement;
      if (!element) continue;
      if (element.closest('head,style') || element === root() ||
          (element === document.body && type === 'attributes')) {
        refresh();
      } else if (type === 'attributes') {
        if (!/^(class|id|style|hidden|open|data-)/.test(attributeName)) continue;
        if (nativeDark === false) enqueue(element);
        // A theme switch can also be implemented on an outer app wrapper.
        if (element.parentElement === document.body || element.parentElement?.parentElement === document.body)
          themeDirty = true;
      } else {
        for (const node of addedNodes) {
          if (node.nodeType === Node.ELEMENT_NODE && node.matches('style,link[rel~="stylesheet"]')) refresh();
          else if (nativeDark === false) enqueue(node);
        }
        if (element === document.body || element.parentElement === document.body) themeDirty = true;
      }
    }
    if (themeDirty || pending.size) schedule();
  });

  function start() {
    if (!enabled || !root() || !document.body || document.body.localName !== 'body') return;
    sheet = new CSSStyleSheet();
    document.adoptedStyleSheets = [...document.adoptedStyleSheets, sheet];
    observer.observe(root(), { subtree: true, childList: true, attributes: true, characterData: true });
    document.addEventListener('load', stylesheetLoaded, true);
    scheme.addEventListener('change', refresh);
    window.addEventListener('resize', refresh);
    refresh();
  }

  function enable() {
    if (enabled) return;
    enabled = true;
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', start, { once: true });
    else start();
  }

  function disable() {
    enabled = false;
    document.removeEventListener('DOMContentLoaded', start);
    document.removeEventListener('load', stylesheetLoaded, true);
    scheme.removeEventListener('change', refresh);
    window.removeEventListener('resize', refresh);
    observer.disconnect();
    if (frame !== null) cancelAnimationFrame(frame);
    frame = null;
    if (sheet) {
      document.adoptedStyleSheets = document.adoptedStyleSheets.filter(item => item !== sheet);
      clearPaint();
      sheet = null;
    }
    nativeDark = null;
    themeDirty = false;
  }

  window.__kiteDarkMode = { enable, disable };
  enable();
})();
)JS";

static const char *DARK_MODE_DISABLE_JS =
    "if (window.__kiteDarkMode) window.__kiteDarkMode.disable();";

static WebKitUserScript *dark_mode_script = nullptr;
static bool dark_script_added = false;

static bool webview_allows_dark_mode(WebKitWebView *web_view) {
    if (!web_view)
        return false;
    const gchar *uri = webkit_web_view_get_uri(web_view);
    if (!uri || !*uri)
        return true;
    std::string host = url_host(uri);
    if (host.empty())
        return true;
    return settings_site_dark_mode_enabled(host.c_str());
}

static void set_webview_dark_mode(WebKitWebView *web_view, bool enable) {
    bool effective = enable && webview_allows_dark_mode(web_view);
    webkit_web_view_evaluate_javascript(web_view, effective ? DARK_MODE_JS : DARK_MODE_DISABLE_JS, -1, NULL, NULL,
                                        NULL, NULL, NULL);
}

bool dark_mode_detect_system_preference() {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    if (source) {
        GSettingsSchema *schema = g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE);
        if (schema) {
            GSettings *iface = g_settings_new("org.gnome.desktop.interface");
            if (g_settings_schema_has_key(schema, "color-scheme")) {
                gchar *scheme = g_settings_get_string(iface, "color-scheme");
                bool prefer_dark = scheme && g_strcmp0(scheme, "prefer-dark") == 0;
                g_free(scheme);
                g_object_unref(iface);
                g_settings_schema_unref(schema);
                return prefer_dark;
            }
            if (g_settings_schema_has_key(schema, "gtk-theme")) {
                gchar *theme = g_settings_get_string(iface, "gtk-theme");
                gchar *lower = theme ? g_ascii_strdown(theme, -1) : nullptr;
                bool prefer_dark = lower && std::string(lower).find("dark") != std::string::npos;
                g_free(lower);
                g_free(theme);
                g_object_unref(iface);
                g_settings_schema_unref(schema);
                return prefer_dark;
            }
            g_object_unref(iface);
            g_settings_schema_unref(schema);
        }
    }
    GtkSettings *gtk_settings = gtk_settings_get_default();
    if (gtk_settings) {
        gboolean prefer_dark = FALSE;
        g_object_get(gtk_settings, "gtk-application-prefer-dark-theme", &prefer_dark, NULL);
        return prefer_dark != FALSE;
    }
    return false;
}

void dark_mode_sync_webview(WebKitWebView *web_view) {
    if (!web_view || tab_is_suspended(web_view))
        return;
    const gchar *uri = webkit_web_view_get_uri(web_view);
    if (!uri || g_str_has_prefix(uri, "kite:") || g_str_has_prefix(uri, "about:"))
        return;
    if (settings_dark_mode() && !webview_allows_dark_mode(web_view))
        webkit_web_view_evaluate_javascript(web_view, DARK_MODE_DISABLE_JS, -1, NULL, NULL, NULL, NULL, NULL);
    else if (settings_dark_mode() && webview_allows_dark_mode(web_view))
        webkit_web_view_evaluate_javascript(web_view, DARK_MODE_JS, -1, NULL, NULL, NULL, NULL, NULL);
}

static void set_dark_mode_script(bool enable) {
    if (dark_script_added == enable)
        return;

    if (enable) {
        if (!dark_mode_script)
            dark_mode_script = webkit_user_script_new(DARK_MODE_JS, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                                      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
        adblock_add_script_to_all(dark_mode_script);
    } else if (dark_mode_script) {
        adblock_remove_script_from_all(dark_mode_script);
    }
    dark_script_added = enable;
}

// Keep the GTK chrome (toolbar, tabs, menus) in sync with the page theme.
static void sync_native_theme(bool enable) {
    GtkSettings *gtk_settings = gtk_settings_get_default();
    if (gtk_settings) {
        g_object_set(gtk_settings, "gtk-application-prefer-dark-theme", enable, NULL);
    }

    if (browser.main_window) {
        GtkStyleContext *context = gtk_widget_get_style_context(browser.main_window);
        if (enable)
            gtk_style_context_add_class(context, "kite-dark");
        else
            gtk_style_context_remove_class(context, "kite-dark");
    }
}

static bool uri_is_internal(const gchar *uri) {
    return uri && g_str_has_prefix(uri, "kite:");
}

void apply_dark_mode(bool enable) {
    settings_set_dark_mode(enable);
    set_dark_mode_script(enable);
    sync_native_theme(enable);

    auto apply_to_notebook = [&](GtkWidget *notebook_widget) {
        if (!notebook_widget)
            return;
        gint n_pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(notebook_widget));
        for (gint i = 0; i < n_pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(notebook_widget), i);
            if (!child || !WEBKIT_IS_WEB_VIEW(child))
                continue;

            WebKitWebView *web_view = WEBKIT_WEB_VIEW(child);
            if (tab_is_suspended(web_view))
                continue;
            const gchar *uri = webkit_web_view_get_uri(web_view);
            if (!uri)
                uri = (const gchar *)g_object_get_data(G_OBJECT(web_view), "kite_requested_url");

            if (uri_is_internal(uri)) {
                if (uri && g_str_has_prefix(uri, KITE_AI_URL)) {
                    const char *theme_js = enable ? "if (window.__kiteAiSetTheme) window.__kiteAiSetTheme(true);"
                                                  : "if (window.__kiteAiSetTheme) window.__kiteAiSetTheme(false);";
                    webkit_web_view_evaluate_javascript(web_view, theme_js, -1, NULL, NULL, NULL, NULL, NULL);
                } else {
                    // Internal pages generate their palette on the server side.
                    webkit_web_view_reload(web_view);
                }
            } else {
                set_webview_dark_mode(web_view, enable);
            }
        }
    };
    apply_to_notebook(browser.notebook);
    apply_to_notebook(browser.split_notebook);
    if (browser.ai_webview) {
        const char *theme_js = enable ? "if (window.__kiteAiSetTheme) window.__kiteAiSetTheme(true);"
                                      : "if (window.__kiteAiSetTheme) window.__kiteAiSetTheme(false);";
        webkit_web_view_evaluate_javascript(browser.ai_webview, theme_js, -1, NULL, NULL, NULL, NULL, NULL);
    }
    save_settings();
}

void apply_theme_mode(const char *mode) {
    settings_set_theme_mode(mode);
    const char *normalized = settings_theme_mode();
    bool enable_dark = false;
    if (g_strcmp0(normalized, "dark") == 0)
        enable_dark = true;
    else if (g_strcmp0(normalized, "system") == 0)
        enable_dark = dark_mode_detect_system_preference();

    if (browser.btn_dark && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(browser.btn_dark)) != enable_dark) {
        g_signal_handlers_block_by_func(browser.btn_dark, (gpointer)on_dark_mode_toggled, nullptr);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(browser.btn_dark), enable_dark);
        g_signal_handlers_unblock_by_func(browser.btn_dark, (gpointer)on_dark_mode_toggled, nullptr);
    }
    apply_dark_mode(enable_dark);
}

void init_dark_mode() {
    if (!dark_mode_script)
        dark_mode_script = webkit_user_script_new(DARK_MODE_JS, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                                  WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
    const char *mode = settings_theme_mode();
    bool enabled = settings_dark_mode();
    if (g_strcmp0(mode, "system") == 0) {
        enabled = dark_mode_detect_system_preference();
        settings_set_dark_mode(enabled);
    }
    if (enabled)
        set_dark_mode_script(true);
    sync_native_theme(enabled);
}

void on_dark_mode_toggled(GtkToggleButton *button, gpointer user_data) {
    bool enabled = gtk_toggle_button_get_active(button) != FALSE;
    settings_set_theme_mode(enabled ? "dark" : "light");
    apply_dark_mode(enabled);
}

void toggle_dark_mode() {
    if (!browser.btn_dark) {
        apply_dark_mode(!settings_dark_mode());
        return;
    }
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(browser.btn_dark),
                                 !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(browser.btn_dark)));
}
