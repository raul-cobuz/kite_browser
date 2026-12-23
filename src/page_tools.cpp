#include "page_tools.h"

#include <cairo.h>
#include <gtk/gtk.h>
#include <jsc/jsc.h>
#include <webkit2/webkit2.h>

#include <algorithm>
#include <string>
#include <vector>

#include "adblock.h"
#include "browser_window.h"
#include "history.h"
#include "i18n.h"
#include "reader_rules.h"
#include "settings.h"
#include "tabs.h"

namespace {

struct ScreenshotRequest {
    WebKitWebView *view = nullptr;
    gchar *path = nullptr;
};

std::string screenshot_directory() {
    const gchar *pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    if (pictures && *pictures)
        return pictures;
    return g_get_home_dir();
}

std::string export_directory() {
    const gchar *docs = g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS);
    if (docs && *docs && g_file_test(docs, G_FILE_TEST_IS_DIR))
        return docs;
    const gchar *dl = settings_download_directory();
    if (dl && *dl && g_file_test(dl, G_FILE_TEST_IS_DIR))
        return dl;
    return g_get_home_dir();
}

std::string safe_filename(const gchar *title, const char *fallback = "Screenshot") {
    std::string name = title && *title ? title : fallback;
    for (char &c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|' || (unsigned char)c < 32)
            c = '-';
    }
    if (name.size() > 90)
        name.resize(90);
    if (name.empty())
        name = fallback;
    return name;
}

void show_result_dialog(GtkMessageType type, const gchar *message) {
    GtkWidget *dialog = gtk_message_dialog_new(
        browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr, GTK_DIALOG_DESTROY_WITH_PARENT, type,
        GTK_BUTTONS_OK, "%s", message);
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

void on_snapshot_ready(GObject *source, GAsyncResult *result, gpointer user_data) {
    ScreenshotRequest *request = static_cast<ScreenshotRequest *>(user_data);
    GError *error = nullptr;
    cairo_surface_t *surface =
        webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), result, &error);

    bool saved = false;
    if (surface) {
        saved = cairo_surface_write_to_png(surface, request->path) == CAIRO_STATUS_SUCCESS;
        cairo_surface_destroy(surface);
    }

    if (saved) {
        gchar *message =
            g_strdup_printf("Screenshot saved to\n%s", request->path);
        show_result_dialog(GTK_MESSAGE_INFO, message);
        g_free(message);
    } else {
        gchar *message = g_strdup_printf("Could not save the screenshot%s%s.",
                                         error && error->message ? ": " : "",
                                         error && error->message ? error->message : "");
        show_result_dialog(GTK_MESSAGE_ERROR, message);
        g_free(message);
    }

    g_clear_error(&error);
    if (request->view)
        g_object_unref(request->view);
    g_free(request->path);
    g_free(request);
}

std::string json_escape_str(const std::string &in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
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

std::string highlights_json_for_url(const char *uri) {
    std::string js = "[";
    if (uri && *uri) {
        auto items = reading_list(uri);
        if (!items.empty()) {
            const auto &hs = items.front().highlights;
            for (size_t i = 0; i < hs.size(); ++i) {
                if (i > 0)
                    js += ",";
                js += "\"" + json_escape_str(hs[i]) + "\"";
            }
        }
    }
    js += "]";
    return js;
}

void save_markdown_dialog(const std::string &title, const std::string &markdown) {
    std::string suggested = safe_filename(title.c_str(), "Article") + ".md";
    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        kite_tr("Export article as Markdown"),
        browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
        GTK_FILE_CHOOSER_ACTION_SAVE, kite_tr("Cancel"), GTK_RESPONSE_CANCEL, kite_tr("Save"),
        GTK_RESPONSE_ACCEPT, nullptr);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), export_directory().c_str());
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), suggested.c_str());

    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Markdown files (*.md)");
    gtk_file_filter_add_pattern(filter, "*.md");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        g_autofree gchar *selected = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        gtk_widget_destroy(dialog);
        if (selected && *selected) {
            std::string path = selected;
            if (path.size() < 3 || g_ascii_strcasecmp(path.c_str() + path.size() - 3, ".md") != 0)
                path += ".md";
            g_autoptr(GError) err = nullptr;
            if (g_file_set_contents(path.c_str(), markdown.data(), static_cast<gssize>(markdown.size()), &err)) {
                g_autofree gchar *msg = g_strdup_printf("Markdown saved to\n%s", path.c_str());
                show_result_dialog(GTK_MESSAGE_INFO, msg);
            } else {
                g_autofree gchar *msg = g_strdup_printf("Could not save Markdown: %s",
                                                        err && err->message ? err->message : "unknown error");
                show_result_dialog(GTK_MESSAGE_ERROR, msg);
            }
        }
        return;
    }
    gtk_widget_destroy(dialog);
}

std::string jsc_prop(JSCValue *obj, const char *name) {
    if (!obj || !jsc_value_is_object(obj))
        return "";
    g_autoptr(JSCValue) val = jsc_value_object_get_property(obj, name);
    if (!val || !jsc_value_is_string(val))
        return "";
    g_autofree gchar *raw = jsc_value_to_string(val);
    return raw ? raw : "";
}

void on_reader_bridge_message(WebKitUserContentManager *, WebKitJavascriptResult *result, gpointer) {
    JSCValue *val = webkit_javascript_result_get_js_value(result);
    if (!val || !jsc_value_is_object(val))
        return;
    std::string action = jsc_prop(val, "action");
    if (action == "export_pdf") {
        save_active_page_as_pdf();
    } else if (action == "export_md") {
        std::string title = jsc_prop(val, "title");
        std::string md = jsc_prop(val, "markdown");
        if (!md.empty())
            save_markdown_dialog(title, md);
    } else if (action == "add_highlight" || action == "remove_highlight") {
        WebKitWebView *view = get_active_webview();
        if (!view || webview_is_incognito(view))
            return;
        const char *url = webkit_web_view_get_uri(view);
        if (!url || !*url)
            return;
        std::string quote = jsc_prop(val, "quote");
        if (quote.empty())
            return;
        auto items = reading_list(url);
        ReadingItem item = items.empty() ? ReadingItem{} : items.front();
        item.url = url;
        if (item.title.empty()) {
            const char *t = webkit_web_view_get_title(view);
            item.title = t && *t ? t : url;
        }
        if (action == "add_highlight") {
            if (std::find(item.highlights.begin(), item.highlights.end(), quote) == item.highlights.end())
                item.highlights.push_back(quote);
        } else {
            item.highlights.erase(std::remove(item.highlights.begin(), item.highlights.end(), quote),
                                  item.highlights.end());
        }
        reading_save(item);
        restore_highlights(view);
    }
}

void ensure_reader_bridge_registered() {
    static bool registered = false;
    if (registered)
        return;
    registered = true;
    for (WebKitUserContentManager *ucm : {adblock_content_manager(), adblock_private_content_manager()}) {
        if (!ucm)
            continue;
        g_signal_connect(ucm, "script-message-received::kiteReaderBridge",
                         G_CALLBACK(on_reader_bridge_message), nullptr);
        webkit_user_content_manager_register_script_message_handler(ucm, "kiteReaderBridge");
    }
}

} // namespace

void print_active_page() {
    WebKitWebView *web_view = get_active_webview();
    if (!web_view) {
        g_printerr("[Kite] There is no active page to print.\n");
        return;
    }

    WebKitPrintOperation *operation = webkit_print_operation_new(web_view);
    if (!operation)
        return;
    webkit_print_operation_run_dialog(operation, browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr);
    g_object_unref(operation);
}

void save_active_page_as_pdf() {
    WebKitWebView *web_view = get_active_webview();
    if (!web_view) {
        show_result_dialog(GTK_MESSAGE_WARNING, kite_tr("There is no active page to export as PDF."));
        return;
    }

    const gchar *title = webkit_web_view_get_title(web_view);
    std::string suggested = safe_filename(title, "Page") + ".pdf";

    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        kite_tr("Save page as PDF"),
        browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
        GTK_FILE_CHOOSER_ACTION_SAVE, kite_tr("Cancel"), GTK_RESPONSE_CANCEL, kite_tr("Save PDF"),
        GTK_RESPONSE_ACCEPT, nullptr);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), export_directory().c_str());
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), suggested.c_str());

    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "PDF documents (*.pdf)");
    gtk_file_filter_add_pattern(filter, "*.pdf");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) != GTK_RESPONSE_ACCEPT) {
        gtk_widget_destroy(dialog);
        return;
    }
    g_autofree gchar *selected = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
    gtk_widget_destroy(dialog);
    if (!selected || !*selected)
        return;

    std::string path = selected;
    if (path.size() < 4 || g_ascii_strcasecmp(path.c_str() + path.size() - 4, ".pdf") != 0)
        path += ".pdf";

    g_autofree gchar *uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
    if (!uri) {
        show_result_dialog(GTK_MESSAGE_ERROR, kite_tr("Invalid PDF destination path."));
        return;
    }

    WebKitPrintOperation *op = webkit_print_operation_new(web_view);
    if (!op)
        return;

    GtkPrintSettings *ps = gtk_print_settings_new();
    gtk_print_settings_set(ps, GTK_PRINT_SETTINGS_PRINTER, "Print to File");
    gtk_print_settings_set(ps, GTK_PRINT_SETTINGS_OUTPUT_FILE_FORMAT, "pdf");
    gtk_print_settings_set(ps, GTK_PRINT_SETTINGS_OUTPUT_URI, uri);
    webkit_print_operation_set_print_settings(op, ps);
    g_object_unref(ps);

    struct PdfJob {
        std::string path;
        bool failed = false;
    };
    auto *job = new PdfJob{path, false};
    g_object_set_data_full(G_OBJECT(op), "kite-pdf-job", job, [](gpointer p) { delete static_cast<PdfJob *>(p); });

    g_signal_connect(op, "failed", G_CALLBACK(+[](WebKitPrintOperation *operation, GError *err, gpointer) {
        auto *j = static_cast<PdfJob *>(g_object_get_data(G_OBJECT(operation), "kite-pdf-job"));
        if (j)
            j->failed = true;
        g_autofree gchar *msg = g_strdup_printf("Could not save PDF: %s",
                                                err && err->message ? err->message : "unknown error");
        show_result_dialog(GTK_MESSAGE_ERROR, msg);
    }), nullptr);

    g_signal_connect(op, "finished", G_CALLBACK(+[](WebKitPrintOperation *operation, gpointer) {
        auto *j = static_cast<PdfJob *>(g_object_get_data(G_OBJECT(operation), "kite-pdf-job"));
        if (j && !j->failed) {
            g_autofree gchar *msg = g_strdup_printf("PDF saved to\n%s", j->path.c_str());
            show_result_dialog(GTK_MESSAGE_INFO, msg);
        }
        g_object_unref(operation);
    }), nullptr);

    webkit_print_operation_print(op);
}

void screenshot_active_page(bool full_page) {
    WebKitWebView *web_view = get_active_webview();
    if (!web_view) {
        show_result_dialog(GTK_MESSAGE_WARNING, "There is no active page to capture.");
        return;
    }

    GDateTime *now = g_date_time_new_now_local();
    gchar *stamp = now ? g_date_time_format(now, "%Y-%m-%d %H-%M-%S") : g_strdup("");
    if (now)
        g_date_time_unref(now);

    const gchar *title = webkit_web_view_get_title(web_view);
    std::string name = safe_filename(title);
    gchar *suggested = g_strdup_printf("%s %s.png", name.c_str(), stamp && *stamp ? stamp : "screenshot");
    g_free(stamp);

    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        full_page ? "Save full-page screenshot" : "Save screenshot",
        browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr, GTK_FILE_CHOOSER_ACTION_SAVE, "Cancel",
        GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, nullptr);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    std::string directory = screenshot_directory();
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), directory.c_str());
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), suggested);
    g_free(suggested);

    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "PNG images");
    gtk_file_filter_add_pattern(filter, "*.png");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) != GTK_RESPONSE_ACCEPT) {
        gtk_widget_destroy(dialog);
        return;
    }

    gchar *selected = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
    gtk_widget_destroy(dialog);
    if (!selected || !*selected) {
        g_free(selected);
        return;
    }

    std::string path = selected;
    g_free(selected);
    if (path.size() < 4 || g_ascii_strcasecmp(path.c_str() + path.size() - 4, ".png") != 0)
        path += ".png";

    ScreenshotRequest *request = g_new0(ScreenshotRequest, 1);
    request->view = WEBKIT_WEB_VIEW(g_object_ref(web_view));
    request->path = g_strdup(path.c_str());

    webkit_web_view_get_snapshot(
        web_view, full_page ? WEBKIT_SNAPSHOT_REGION_FULL_DOCUMENT : WEBKIT_SNAPSHOT_REGION_VISIBLE,
        WEBKIT_SNAPSHOT_OPTIONS_NONE, nullptr, on_snapshot_ready, request);
}

void toggle_reader_mode() {
    WebKitWebView *web_view = get_active_webview();
    if (!web_view || tab_is_suspended(web_view))
        return;

    const gchar *uri = webkit_web_view_get_uri(web_view);
    if (!uri || !(g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://") ||
                  g_str_has_prefix(uri, "file://"))) {
        return;
    }

    ensure_reader_bridge_registered();

    const char *default_theme = settings_dark_mode() ? "dark" : "light";
    std::string rules_js = reader_rules_to_js_array();
    std::string highlights_js = webview_is_incognito(web_view) ? "[]" : highlights_json_for_url(uri);

    std::string script = std::string("(function(DEFAULT_THEME, SITE_RULES, INITIAL_HIGHLIGHTS){\n") + R"JS(
  'use strict';
  const OVERLAY_ID = '__kite_reader_overlay';
  const existing = document.getElementById(OVERLAY_ID);
  if (existing) {
    existing.remove();
    if (document.documentElement.dataset.kitePrevOverflow !== undefined) {
      document.documentElement.style.overflow = document.documentElement.dataset.kitePrevOverflow;
      delete document.documentElement.dataset.kitePrevOverflow;
    }
    return;
  }

  function matchSiteRule(hostname) {
    const h = (hostname || '').toLowerCase();
    for (const r of SITE_RULES) {
      if (h === r.host || h.endsWith('.' + r.host)) return r;
    }
    return null;
  }

  const siteRule = matchSiteRule(location.hostname);

  function pickRoot() {
    if (siteRule && siteRule.content) {
      const matched = document.querySelector(siteRule.content);
      if (matched && (matched.innerText || '').trim().length > 80) return matched;
    }
    const preferred = document.querySelector('article, [role="main"], main');
    if (preferred && (preferred.innerText || '').trim().length > 200) return preferred;
    let best = document.body;
    let bestScore = 0;
    const candidates = document.querySelectorAll('article, main, section, div');
    for (let i = 0; i < candidates.length && i < 400; i++) {
      const el = candidates[i];
      if (/^(NAV|HEADER|FOOTER|ASIDE)$/i.test(el.tagName)) continue;
      const pCount = el.querySelectorAll('p').length;
      if (pCount < 2) continue;
      const textLen = (el.innerText || '').trim().length;
      const linkLen = Array.from(el.querySelectorAll('a')).reduce((a, b) => a + (b.innerText || '').length, 0);
      const density = textLen > 0 ? 1 - Math.min(1, linkLen / textLen) : 0;
      const score = textLen * density + pCount * 40;
      if (score > bestScore) {
        bestScore = score;
        best = el;
      }
    }
    return best || document.body;
  }

  function cleanClone(node) {
    const clone = node.cloneNode(true);
    let rm = 'script,style,noscript,iframe,nav,aside,footer,form,button,input,select,textarea,svg,[role="navigation"],[aria-hidden="true"]';
    if (siteRule && siteRule.remove) rm += ', ' + siteRule.remove;
    try { clone.querySelectorAll(rm).forEach(el => el.remove()); } catch (e) {}
    clone.querySelectorAll('*').forEach(el => {
      el.removeAttribute('style');
      el.removeAttribute('class');
      el.removeAttribute('width');
      el.removeAttribute('height');
    });
    return clone;
  }

  function toMarkdown(rootNode, pageTitle) {
    let out = '# ' + pageTitle + '\n\nSource: ' + location.href + '\n\n';
    function walk(node) {
      if (!node) return '';
      if (node.nodeType === Node.TEXT_NODE) return node.data.replace(/\s+/g, ' ');
      if (node.nodeType !== Node.ELEMENT_NODE) return '';
      const tag = node.tagName.toUpperCase();
      const inner = () => Array.from(node.childNodes).map(walk).join('');
      if (tag === 'H1') return '\n# ' + inner().trim() + '\n\n';
      if (tag === 'H2') return '\n## ' + inner().trim() + '\n\n';
      if (tag === 'H3') return '\n### ' + inner().trim() + '\n\n';
      if (tag === 'H4' || tag === 'H5' || tag === 'H6') return '\n#### ' + inner().trim() + '\n\n';
      if (tag === 'P') { const t = inner().trim(); return t ? t + '\n\n' : ''; }
      if (tag === 'BR') return '  \n';
      if (tag === 'STRONG' || tag === 'B') { const t = inner().trim(); return t ? '**' + t + '**' : ''; }
      if (tag === 'EM' || tag === 'I') { const t = inner().trim(); return t ? '*' + t + '*' : ''; }
      if (tag === 'CODE') {
        if (node.parentElement && node.parentElement.tagName === 'PRE') return node.textContent || '';
        return '`' + (node.textContent || '').replace(/`/g, '\\`') + '`';
      }
      if (tag === 'PRE') return '\n```\n' + (node.textContent || '').trim() + '\n```\n\n';
      if (tag === 'BLOCKQUOTE') return '\n> ' + inner().trim().replace(/\n+/g, '\n> ') + '\n\n';
      if (tag === 'LI') return '- ' + inner().trim() + '\n';
      if (tag === 'UL' || tag === 'OL') return '\n' + inner() + '\n';
      if (tag === 'A') {
        const href = node.getAttribute('href') || '';
        const txt = inner().trim() || href;
        return href ? '[' + txt + '](' + href + ')' : txt;
      }
      if (tag === 'IMG') {
        const src = node.getAttribute('src') || '';
        const alt = node.getAttribute('alt') || 'image';
        return src ? '\n![' + alt + '](' + src + ')\n\n' : '';
      }
      return inner();
    }
    out += walk(rootNode);
    return out.replace(/\n{3,}/g, '\n\n').trim() + '\n';
  }

  const root = pickRoot();
  const content = cleanClone(root);
  let title = document.title || location.hostname || 'Reader';
  if (siteRule && siteRule.title) {
    const tEl = document.querySelector(siteRule.title);
    if (tEl && (tEl.innerText || '').trim()) title = tEl.innerText.trim();
  }
  const host = location.hostname || '';

  let state = { theme: DEFAULT_THEME, font: 'serif', size: 19, lh: 1.72, width: 68 };
  try {
    const saved = JSON.parse(localStorage.getItem('__kite_reader_prefs') || '{}');
    if (saved.theme) state.theme = saved.theme;
    if (saved.font) state.font = saved.font;
    if (saved.size) state.size = Math.max(14, Math.min(30, Number(saved.size) || 19));
    if (saved.lh) state.lh = Math.max(1.3, Math.min(2.2, Number(saved.lh) || 1.72));
    if (saved.width) state.width = Math.max(52, Math.min(86, Number(saved.width) || 68));
  } catch (e) {}

  let highlights = Array.isArray(INITIAL_HIGHLIGHTS) ? INITIAL_HIGHLIGHTS.slice() : [];

  const overlay = document.createElement('div');
  overlay.id = OVERLAY_ID;
  const shadow = overlay.attachShadow({ mode: 'open' });

  const style = document.createElement('style');
  style.textContent = `
    :host { all: initial; position: fixed; inset: 0; z-index: 2147483647; display: block; }
    .wrap { position: fixed; inset: 0; overflow-y: auto; font-family: Georgia, "Times New Roman", serif;
            transition: background .15s, color .15s; }
    .wrap[data-theme="light"]    { background: #fbfbfd; color: #1f2430; --bar: #f1f4f9; --border: #dce3ee; --muted: #5f6675; --link: #295ed8; --code: #eef2f8; }
    .wrap[data-theme="sepia"]    { background: #f6efe2; color: #36291a; --bar: #ede2cf; --border: #d9c8ad; --muted: #6e5a44; --link: #8f4f12; --code: #eadcc5; }
    .wrap[data-theme="dark"]     { background: #141821; color: #e4e8f0; --bar: #1c2230; --border: #2f3a50; --muted: #9aa7bd; --link: #8bbaff; --code: #1f2736; }
    .wrap[data-theme="contrast"] { background: #000000; color: #ffffff; --bar: #111111; --border: #666666; --muted: #cccccc; --link: #ffd400; --code: #1a1a1a; }
    .wrap[data-font="sans"]     article { font-family: system-ui, -apple-system, "Segoe UI", sans-serif; }
    .wrap[data-font="serif"]    article { font-family: Georgia, "Liberation Serif", serif; }
    .wrap[data-font="mono"]     article { font-family: ui-monospace, SFMono-Regular, Menlo, monospace; }
    .wrap[data-font="readable"] article { font-family: "Atkinson Hyperlegible", Verdana, sans-serif; letter-spacing: 0.025em; word-spacing: 0.08em; }
    .bar { position: sticky; top: 0; display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between;
           gap: 8px; padding: 10px 18px; background: var(--bar); border-bottom: 1px solid var(--border);
           font-family: system-ui, -apple-system, sans-serif; font-size: 12.5px; z-index: 2; }
    .controls { display: flex; align-items: center; gap: 5px; flex-wrap: wrap; }
    .sep { width: 1px; height: 18px; background: var(--border); margin: 0 3px; }
    .btn { appearance: none; border: 1px solid var(--border); background: transparent; color: inherit;
           border-radius: 7px; padding: 4px 8px; font: inherit; cursor: pointer; }
    .btn:hover, .btn.active { background: var(--border); font-weight: 600; }
    .hl-drawer { max-width: 72ch; margin: 14px auto 0; padding: 12px 16px; border: 1px solid var(--border);
                 border-radius: 10px; background: var(--bar); font-family: system-ui, sans-serif; font-size: 13px; }
    .hl-drawer[hidden] { display: none; }
    .hl-item { display: flex; align-items: center; justify-content: space-between; gap: 8px;
               padding: 6px 8px; border-radius: 6px; margin-top: 6px; background: var(--code); }
    .hl-jump { background: none; border: none; color: inherit; text-align: left; cursor: pointer; flex: 1; font: inherit; }
    .hl-jump:hover { text-decoration: underline; }
    article { margin: 32px auto 80px; padding: 0 24px; }
    .meta { font-family: system-ui, -apple-system, sans-serif; color: var(--muted); font-size: 13px; margin-bottom: 10px; }
    h1.reader-title { font-size: 1.9em; line-height: 1.25; margin: 0 0 24px; }
    article h1, article h2, article h3 { line-height: 1.3; margin: 1.5em 0 .6em; }
    article p { margin: 0 0 1.05em; }
    article a { color: var(--link); }
    article img { max-width: 100%; height: auto; border-radius: 8px; margin: 16px 0; display: block; }
    article blockquote { margin: 16px 0; padding: 8px 16px; border-left: 3px solid var(--border); color: var(--muted); }
    article pre { padding: 12px 14px; border-radius: 8px; background: var(--code); overflow-x: auto; font-size: 0.85em; }
    article code { background: var(--code); padding: 1px 4px; border-radius: 4px; font-size: 0.9em; }
    article pre code { background: transparent; padding: 0; }
    @media print { .bar, .hl-drawer { display: none !important; } .wrap { position: static; overflow: visible; } }
  `;

  const wrap = document.createElement('div');
  wrap.className = 'wrap';
  const bar = document.createElement('div');
  bar.className = 'bar';

  const left = document.createElement('div');
  left.className = 'controls';
  const label = document.createElement('strong');
  label.textContent = 'Kite Reader';
  left.appendChild(label);
  if (siteRule) {
    const badge = document.createElement('span');
    badge.style.opacity = '0.7';
    badge.textContent = '· ' + siteRule.host;
    left.appendChild(badge);
  }

  const controls = document.createElement('div');
  controls.className = 'controls';

  function addSep() {
    const s = document.createElement('span');
    s.className = 'sep';
    controls.appendChild(s);
  }
  function makeBtn(text, onClick, titleAttr) {
    const b = document.createElement('button');
    b.type = 'button';
    b.className = 'btn';
    b.textContent = text;
    if (titleAttr) b.title = titleAttr;
    b.addEventListener('click', onClick);
    controls.appendChild(b);
    return b;
  }

  const art = document.createElement('article');
  const meta = document.createElement('div');
  meta.className = 'meta';
  meta.textContent = host;
  const h1 = document.createElement('h1');
  h1.className = 'reader-title';
  h1.textContent = title;
  art.appendChild(meta);
  art.appendChild(h1);
  while (content.firstChild) art.appendChild(content.firstChild);

  const hlDrawer = document.createElement('div');
  hlDrawer.className = 'hl-drawer';
  hlDrawer.hidden = highlights.length === 0;

  function postBridge(payload) {
    try {
      if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.kiteReaderBridge) {
        window.webkit.messageHandlers.kiteReaderBridge.postMessage(payload);
      }
    } catch (e) {}
  }

  function jumpToQuote(quote) {
    const walker = document.createTreeWalker(art, NodeFilter.SHOW_TEXT);
    let text = '';
    const nodes = [];
    while (walker.nextNode()) {
      nodes.push({ node: walker.currentNode, offset: text.length });
      text += walker.currentNode.data;
    }
    const idx = text.indexOf(quote);
    if (idx < 0) return;
    const hit = nodes.find(n => n.offset + n.node.length > idx);
    if (hit && hit.node.parentElement) {
      hit.node.parentElement.scrollIntoView({ behavior: 'smooth', block: 'center' });
    }
  }

  const hlToggleBtn = makeBtn('Highlights (' + highlights.length + ')', () => {
    hlDrawer.hidden = !hlDrawer.hidden;
  }, 'Show or hide saved reading-list highlights');

  function renderHighlightsDrawer() {
    hlToggleBtn.textContent = 'Highlights (' + highlights.length + ')';
    hlDrawer.innerHTML = '';
    const hdr = document.createElement('div');
    hdr.style.display = 'flex';
    hdr.style.justifyContent = 'space-between';
    hdr.style.alignItems = 'center';
    const titleEl = document.createElement('strong');
    titleEl.textContent = 'Reading-list highlights (' + highlights.length + ')';
    hdr.appendChild(titleEl);
    hlDrawer.appendChild(hdr);
    if (!highlights.length) {
      const empty = document.createElement('div');
      empty.style.marginTop = '6px';
      empty.style.opacity = '0.75';
      empty.textContent = 'Select text in the article and click "+ Highlight" to save a quote.';
      hlDrawer.appendChild(empty);
      return;
    }
    highlights.forEach(q => {
      const row = document.createElement('div');
      row.className = 'hl-item';
      const jump = document.createElement('button');
      jump.type = 'button';
      jump.className = 'hl-jump';
      jump.textContent = '“' + (q.length > 140 ? q.slice(0, 137) + '…' : q) + '”';
      jump.addEventListener('click', () => jumpToQuote(q));
      const del = document.createElement('button');
      del.type = 'button';
      del.className = 'btn';
      del.textContent = '×';
      del.title = 'Remove highlight';
      del.addEventListener('click', () => {
        highlights = highlights.filter(x => x !== q);
        postBridge({ action: 'remove_highlight', quote: q });
        renderHighlightsDrawer();
      });
      row.appendChild(jump);
      row.appendChild(del);
      hlDrawer.appendChild(row);
    });
  }

  makeBtn('+ Highlight', () => {
    const sel = (shadow.getSelection ? shadow.getSelection() : window.getSelection());
    const quote = sel ? sel.toString().trim() : '';
    if (!quote) return;
    if (!highlights.includes(quote)) {
      highlights.push(quote);
      postBridge({ action: 'add_highlight', quote });
      hlDrawer.hidden = false;
      renderHighlightsDrawer();
    }
  }, 'Save selected text to reading-list highlights');

  addSep();
  function saveAndApply() {
    wrap.dataset.theme = state.theme;
    wrap.dataset.font = state.font;
    art.style.fontSize = state.size + 'px';
    art.style.lineHeight = String(state.lh);
    art.style.maxWidth = state.width + 'ch';
    try { localStorage.setItem('__kite_reader_prefs', JSON.stringify(state)); } catch (e) {}
  }

  makeBtn('A-', () => { state.size = Math.max(14, state.size - 2); saveAndApply(); }, 'Decrease font size');
  makeBtn('A+', () => { state.size = Math.min(30, state.size + 2); saveAndApply(); }, 'Increase font size');
  makeBtn('LH', () => {
    state.lh = state.lh < 1.6 ? 1.72 : (state.lh < 1.9 ? 2.05 : 1.45);
    saveAndApply();
  }, 'Cycle line height (Tight / Normal / Relaxed)');
  makeBtn('Width', () => {
    state.width = state.width < 60 ? 68 : (state.width < 76 ? 84 : 54);
    saveAndApply();
  }, 'Cycle content width (Narrow / Medium / Wide)');
  addSep();
  makeBtn('Serif', () => { state.font = 'serif'; saveAndApply(); });
  makeBtn('Sans', () => { state.font = 'sans'; saveAndApply(); });
  makeBtn('Mono', () => { state.font = 'mono'; saveAndApply(); });
  makeBtn('Readable', () => { state.font = 'readable'; saveAndApply(); });
  addSep();
  makeBtn('Light', () => { state.theme = 'light'; saveAndApply(); });
  makeBtn('Sepia', () => { state.theme = 'sepia'; saveAndApply(); });
  makeBtn('Dark', () => { state.theme = 'dark'; saveAndApply(); });
  makeBtn('High Contrast', () => { state.theme = 'contrast'; saveAndApply(); });
  addSep();
  makeBtn('Export MD', () => {
    postBridge({ action: 'export_md', title: title, markdown: toMarkdown(art, title) });
  }, 'Export article as Markdown');
  makeBtn('Export PDF', () => {
    postBridge({ action: 'export_pdf' });
  }, 'Export article as PDF');
  makeBtn('Exit', () => {
    overlay.remove();
    if (document.documentElement.dataset.kitePrevOverflow !== undefined) {
      document.documentElement.style.overflow = document.documentElement.dataset.kitePrevOverflow;
      delete document.documentElement.dataset.kitePrevOverflow;
    }
  });

  renderHighlightsDrawer();
  bar.appendChild(left);
  bar.appendChild(controls);
  wrap.appendChild(bar);
  wrap.appendChild(hlDrawer);
  wrap.appendChild(art);
  shadow.appendChild(style);
  shadow.appendChild(wrap);

  document.documentElement.dataset.kitePrevOverflow = document.documentElement.style.overflow || '';
  document.documentElement.style.overflow = 'hidden';
  document.documentElement.appendChild(overlay);
  saveAndApply();
})JS" + ")(\"" + default_theme + "\", " + rules_js + ", " + highlights_js + ");";

    webkit_web_view_evaluate_javascript(web_view, script.c_str(), static_cast<gssize>(script.size()), nullptr, nullptr,
                                        nullptr, +[](GObject *object, GAsyncResult *result, gpointer) {
                                            auto *view = WEBKIT_WEB_VIEW(object);
                                            g_autoptr(JSCValue) value = webkit_web_view_evaluate_javascript_finish(view, result, nullptr);
                                            restore_highlights(view);
                                        }, nullptr);
}

static bool readable_page(WebKitWebView *view) {
    if (!view || webview_is_incognito(view) || tab_is_suspended(view))
        return false;
    const char *url = webkit_web_view_get_uri(view);
    return url && (g_str_has_prefix(url, "https://") || g_str_has_prefix(url, "http://") ||
                   g_str_has_prefix(url, "file://"));
}

void restore_highlights(WebKitWebView *view) {
    if (!readable_page(view))
        return;
    auto items = reading_list(webkit_web_view_get_uri(view));
    if (items.empty() || items.front().highlights.empty())
        return;

    // CSS highlights leave the article's text nodes and event handlers intact.
    const char *script = R"JS(
        if (location.href !== page || !CSS.highlights || !window.Highlight) return;
        const shadow = document.getElementById('__kite_reader_overlay')?.shadowRoot;
        const root = shadow?.querySelector('article') || document.body;
        if (!root) return;
        const walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
        const nodes = [];
        let text = '';
        while (walker.nextNode()) {
            const node = walker.currentNode;
            if (node.parentElement?.closest('style,script,noscript,textarea')) continue;
            nodes.push({node, offset:text.length});
            text += node.data;
        }
        const marks = new Highlight();
        for (const quote of Object.values(quotes)) {
            const start = text.indexOf(quote);
            if (start < 0) continue;
            const end = start + quote.length;
            const first = nodes.find(n => n.offset + n.node.length > start);
            const last = nodes.find(n => n.offset + n.node.length >= end);
            if (!first || !last) continue;
            const range = new Range();
            range.setStart(first.node, start-first.offset);
            range.setEnd(last.node, end-last.offset);
            marks.add(range);
        }
        const container = shadow || document.head;
        if (container && !container.querySelector('style[data-kite-highlight]')) {
            const style = document.createElement('style');
            style.dataset.kiteHighlight = '';
            style.textContent = '::highlight(kite-reading) { background:#ffdf75; color:#241d09; }';
            container.append(style);
        }
        CSS.highlights.set('kite-reading',marks);
    )JS";
    GVariantDict args;
    g_variant_dict_init(&args, nullptr);
    g_variant_dict_insert(&args, "page", "s", items.front().url.c_str());
    GVariantDict quotes;
    g_variant_dict_init(&quotes, nullptr);
    size_t index = 0;
    for (const auto &quote : items.front().highlights)
        g_variant_dict_insert(&quotes, std::to_string(index++).c_str(), "s", quote.c_str());
    g_variant_dict_insert_value(&args, "quotes", g_variant_dict_end(&quotes));
    webkit_web_view_call_async_javascript_function(view, script, -1, g_variant_dict_end(&args),
                                                   "kite-reading", nullptr, nullptr, nullptr, nullptr);
}

static void selection_ready(GObject *source, GAsyncResult *result, gpointer data) {
    g_autofree char *url = static_cast<char *>(data);
    auto *view = WEBKIT_WEB_VIEW(source);
    WindowScope scope(GTK_WIDGET(view));
    g_autoptr(JSCValue) value = webkit_web_view_evaluate_javascript_finish(view, result, nullptr);
    if (!readable_page(view) || view != get_active_webview() || g_strcmp0(webkit_web_view_get_uri(view), url))
        return;
    auto items = reading_list(url);
    ReadingItem item = items.empty() ? ReadingItem{} : items.front();
    item.url = url;
    const char *title = webkit_web_view_get_title(view);
    item.title = title && *title ? title : url;
    g_autofree char *quote = value && jsc_value_is_string(value) ? jsc_value_to_string(value) : nullptr;
    auto *dialog = gtk_dialog_new_with_buttons("Reading list and notes", GTK_WINDOW(browser().main_window),
        GTK_DIALOG_MODAL, "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, nullptr);
    auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 14);
    gtk_box_set_spacing(box, 10);
    auto *label = gtk_label_new(item.title.c_str());
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 56);
    gtk_box_pack_start(box, label, FALSE, FALSE, 0);
    GtkWidget *include = nullptr;
    if (quote && *quote) {
        include = gtk_check_button_new_with_label("Highlight selected text");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(include), TRUE);
        gtk_box_pack_start(box, include, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(box, gtk_label_new("Page notes"), FALSE, FALSE, 0);
    auto *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_widget_set_size_request(scroll, 430, 160);
    auto *edit = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_text_view_set_wrap_mode(edit, GTK_WRAP_WORD_CHAR);
    auto *buffer = gtk_text_view_get_buffer(edit);
    gtk_text_buffer_set_text(buffer, item.note.c_str(), -1);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(edit));
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    gtk_widget_show_all(GTK_WIDGET(box));
    gtk_widget_grab_focus(GTK_WIDGET(edit));
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        GtkTextIter start, end;
        gtk_text_buffer_get_bounds(buffer, &start, &end);
        g_autofree char *text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
        item.note = text;
        if (include && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(include)) &&
            std::find(item.highlights.begin(), item.highlights.end(), quote) == item.highlights.end())
            item.highlights.emplace_back(quote);
        if (reading_save(item))
            restore_highlights(view);
        else
            show_result_dialog(GTK_MESSAGE_ERROR, "Could not save reading list entry");
    }
    gtk_widget_destroy(dialog);
}

void edit_reading_item() {
    auto *view = get_active_webview();
    if (!readable_page(view)) {
        show_result_dialog(GTK_MESSAGE_ERROR, "Open an article in a regular tab first.");
        return;
    }
    const char *script = R"JS((document.getElementById('__kite_reader_overlay')?.shadowRoot?.getSelection?.()
                                  || window.getSelection()).toString().trim())JS";
    webkit_web_view_evaluate_javascript(view, script, -1, "kite-reading", nullptr, nullptr, selection_ready,
                                        g_strdup(webkit_web_view_get_uri(view)));
}
