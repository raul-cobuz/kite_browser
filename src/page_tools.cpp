#include "page_tools.h"

#include <cairo.h>
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <algorithm>
#include <string>
#include "history.h"

#include "browser_window.h"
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

std::string safe_filename(const gchar *title) {
    std::string name = title && *title ? title : "Screenshot";
    for (char &c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|' || (unsigned char)c < 32)
            c = '-';
    }
    if (name.size() > 90)
        name.resize(90);
    if (name.empty())
        name = "Screenshot";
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

    const char *default_theme = settings_dark_mode() ? "dark" : "light";
    std::string script = std::string("(function(DEFAULT_THEME){\n") + R"JS(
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

  function pickRoot() {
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
    clone.querySelectorAll('script,style,noscript,iframe,nav,aside,footer,form,button,input,select,textarea,svg,[role="navigation"],[aria-hidden="true"]').forEach(el => el.remove());
    clone.querySelectorAll('*').forEach(el => {
      el.removeAttribute('style');
      el.removeAttribute('class');
      el.removeAttribute('width');
      el.removeAttribute('height');
    });
    return clone;
  }

  const root = pickRoot();
  const content = cleanClone(root);
  const title = document.title || location.hostname || 'Reader';
  const host = location.hostname || '';

  let state = { theme: DEFAULT_THEME, font: 'serif', size: 19 };
  try {
    const saved = JSON.parse(localStorage.getItem('__kite_reader_prefs') || '{}');
    if (saved.theme) state.theme = saved.theme;
    if (saved.font) state.font = saved.font;
    if (saved.size) state.size = Math.max(14, Math.min(28, Number(saved.size) || 19));
  } catch (e) {}

  const overlay = document.createElement('div');
  overlay.id = OVERLAY_ID;
  const shadow = overlay.attachShadow({ mode: 'open' });

  const style = document.createElement('style');
  style.textContent = `
    :host { all: initial; position: fixed; inset: 0; z-index: 2147483647; display: block; }
    .wrap { position: fixed; inset: 0; overflow-y: auto; font-family: Georgia, "Times New Roman", serif;
            transition: background .15s, color .15s; }
    .wrap[data-theme="light"] { background: #fbfbfd; color: #1f2430; --bar: #f1f4f9; --border: #dce3ee; --muted: #5f6675; --link: #295ed8; --code: #eef2f8; }
    .wrap[data-theme="sepia"] { background: #f6efe2; color: #36291a; --bar: #ede2cf; --border: #d9c8ad; --muted: #6e5a44; --link: #8f4f12; --code: #eadcc5; }
    .wrap[data-theme="dark"]  { background: #141821; color: #e4e8f0; --bar: #1c2230; --border: #2f3a50; --muted: #9aa7bd; --link: #8bbaff; --code: #1f2736; }
    .wrap[data-font="sans"]  article { font-family: system-ui, -apple-system, "Segoe UI", sans-serif; }
    .wrap[data-font="serif"] article { font-family: Georgia, "Liberation Serif", serif; }
    .wrap[data-font="mono"]  article { font-family: ui-monospace, SFMono-Regular, Menlo, monospace; }
    .bar { position: sticky; top: 0; display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between;
           gap: 10px; padding: 10px 20px; background: var(--bar); border-bottom: 1px solid var(--border);
           font-family: system-ui, -apple-system, sans-serif; font-size: 13px; }
    .controls { display: flex; align-items: center; gap: 6px; flex-wrap: wrap; }
    .btn { appearance: none; border: 1px solid var(--border); background: transparent; color: inherit;
           border-radius: 8px; padding: 5px 10px; font: inherit; cursor: pointer; }
    .btn:hover, .btn.active { background: var(--border); font-weight: 600; }
    article { max-width: 68ch; margin: 36px auto 80px; padding: 0 24px; line-height: 1.72; }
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

  const controls = document.createElement('div');
  controls.className = 'controls';

  function makeBtn(text, onClick) {
    const b = document.createElement('button');
    b.type = 'button';
    b.className = 'btn';
    b.textContent = text;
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

  function saveAndApply() {
    wrap.dataset.theme = state.theme;
    wrap.dataset.font = state.font;
    art.style.fontSize = state.size + 'px';
    try { localStorage.setItem('__kite_reader_prefs', JSON.stringify(state)); } catch (e) {}
  }

  makeBtn('A-', () => { state.size = Math.max(14, state.size - 2); saveAndApply(); });
  makeBtn('A+', () => { state.size = Math.min(28, state.size + 2); saveAndApply(); });
  makeBtn('Serif', () => { state.font = 'serif'; saveAndApply(); });
  makeBtn('Sans', () => { state.font = 'sans'; saveAndApply(); });
  makeBtn('Mono', () => { state.font = 'mono'; saveAndApply(); });
  makeBtn('Light', () => { state.theme = 'light'; saveAndApply(); });
  makeBtn('Sepia', () => { state.theme = 'sepia'; saveAndApply(); });
  makeBtn('Dark', () => { state.theme = 'dark'; saveAndApply(); });
  makeBtn('Exit Reader', () => {
    overlay.remove();
    if (document.documentElement.dataset.kitePrevOverflow !== undefined) {
      document.documentElement.style.overflow = document.documentElement.dataset.kitePrevOverflow;
      delete document.documentElement.dataset.kitePrevOverflow;
    }
  });

  bar.appendChild(left);
  bar.appendChild(controls);
  wrap.appendChild(bar);
  wrap.appendChild(art);
  shadow.appendChild(style);
  shadow.appendChild(wrap);

  document.documentElement.dataset.kitePrevOverflow = document.documentElement.style.overflow || '';
  document.documentElement.style.overflow = 'hidden';
  document.documentElement.appendChild(overlay);
  saveAndApply();
})JS" + ")(\"" + default_theme + "\");";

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
