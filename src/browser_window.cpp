#include "collections.h"
#include "browser_window.h"

#include <atk/atk.h>
#include <cairo.h>
#include <climits>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gdk/gdkkeysyms.h>
#include <libsoup/soup.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "adblock.h"
#include "ai_chat.h"
#include "app_context.h"
#include "command_palette.h"
#include "dark_mode.h"
#include "downloads.h"
#include "extensions.h"
#include "find_bar.h"
#include "history.h"
#include "i18n.h"
#include "kite_pages.h"
#include "omnibox.h"
#include "page_tools.h"
#include "privacy.h"
#include "privacy_tools.h"
#include "profile.h"
#include "session.h"
#include "settings.h"
#include "tabs.h"
#include "theme_logic.h"
#include "updater_logic.h"
#include "url_utils.h"

#ifndef KITE_VERSION
#define KITE_VERSION "0.1.0"
#endif

static void set_widget_a11y(GtkWidget *widget, const char *name, const char *description = nullptr) {
    if (!widget)
        return;
    AtkObject *atk = gtk_widget_get_accessible(widget);
    if (!atk)
        return;
    if (name)
        atk_object_set_name(atk, name);
    if (description)
        atk_object_set_description(atk, description);
}

static std::vector<BrowserState *> windows;
static BrowserState *active_window = nullptr;
static BrowserState *callback_window = nullptr;
static bool restoring_windows = false;
static bool app_process = false;

BrowserState &browser() {
    static BrowserState empty;
    if (callback_window)
        return *callback_window;
    return active_window ? *active_window : empty;
}

const std::vector<BrowserState *> &browser_windows() {
    return windows;
}

static BrowserState *owner_of(GtkWidget *widget) {
    auto *root = widget ? gtk_widget_get_toplevel(widget) : nullptr;
    for (auto *window : windows)
        if (window->main_window == root)
            return window;
    return nullptr;
}

WindowScope::WindowScope(GtkWidget *widget) : previous(callback_window) {
    if (auto *owner = owner_of(widget))
        callback_window = owner;
}

WindowScope::~WindowScope() {
    callback_window = std::find(windows.begin(), windows.end(), previous) != windows.end() ? previous : nullptr;
}


static GtkCssProvider *theme_css_provider = nullptr;

static void clear_omnibox_completions() {
    if (browser().completion_store)
        gtk_list_store_clear(browser().completion_store);
}

static WebKitWebView *notebook_current_view(GtkWidget *notebook_widget) {
    if (!notebook_widget)
        return nullptr;
    gint page_num = gtk_notebook_get_current_page(GTK_NOTEBOOK(notebook_widget));
    if (page_num < 0)
        return nullptr;
    GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(notebook_widget), page_num);
    return child && WEBKIT_IS_WEB_VIEW(child) ? WEBKIT_WEB_VIEW(child) : nullptr;
}

GtkNotebook *notebook_for_webview(WebKitWebView *web_view) {
    if (!web_view)
        return nullptr;
    if (browser().notebook &&
        gtk_notebook_page_num(GTK_NOTEBOOK(browser().notebook), GTK_WIDGET(web_view)) >= 0)
        return GTK_NOTEBOOK(browser().notebook);
    if (browser().split_notebook &&
        gtk_notebook_page_num(GTK_NOTEBOOK(browser().split_notebook), GTK_WIDGET(web_view)) >= 0)
        return GTK_NOTEBOOK(browser().split_notebook);
    return nullptr;
}

bool split_view_active() {
    if (!browser().split_notebook || !gtk_widget_get_visible(browser().split_notebook))
        return false;
    return gtk_notebook_get_n_pages(GTK_NOTEBOOK(browser().split_notebook)) > 0;
}

WebKitWebView *get_active_webview() {
    if (!browser().notebook)
        return nullptr;

    if (split_view_active() && browser().split_focus_secondary) {
        WebKitWebView *secondary = notebook_current_view(browser().split_notebook);
        if (secondary)
            return secondary;
    }

    WebKitWebView *primary = notebook_current_view(browser().notebook);
    if (primary)
        return primary;
    return split_view_active() ? notebook_current_view(browser().split_notebook) : nullptr;
}

gboolean webview_is_incognito(WebKitWebView *web_view) {
    if (!web_view)
        return FALSE;
    return GPOINTER_TO_INT(g_object_get_data(G_OBJECT(web_view), "is_incognito"));
}

static void update_url_entry_icon(const gchar *uri) {
    if (!browser().url_entry)
        return;

    const gchar *icon = nullptr;
    const gchar *tooltip = nullptr;
    if (uri && g_str_has_prefix(uri, "https://")) {
        icon = "channel-secure-symbolic";
        tooltip = kite_tr("Secure connection");
    } else if (uri && g_str_has_prefix(uri, "http://")) {
        icon = "channel-insecure-symbolic";
        tooltip = kite_tr("Connection is not secure");
    } else if (uri && g_str_has_prefix(uri, "file://")) {
        icon = "text-x-generic-symbolic";
        tooltip = kite_tr("Local file");
    } else if (uri && g_str_has_prefix(uri, "kite://")) {
        icon = "applications-internet-symbolic";
        tooltip = kite_tr("Kite page");
    }

    gtk_entry_set_icon_from_icon_name(GTK_ENTRY(browser().url_entry), GTK_ENTRY_ICON_PRIMARY, icon);
    gtk_entry_set_icon_tooltip_text(GTK_ENTRY(browser().url_entry), GTK_ENTRY_ICON_PRIMARY, tooltip);
}

void set_url_entry_text(const gchar *text) {
    if (!browser().url_entry)
        return;
    const gchar *display = text;
    if (display && g_str_has_prefix(display, KITE_NEWTAB_URL))
        display = "";
    browser().updating_url_entry = true;
    gtk_entry_set_text(GTK_ENTRY(browser().url_entry), display ? display : "");
    browser().updating_url_entry = false;
    browser().url_entry_user_edited = false;
    gtk_entry_set_icon_from_icon_name(GTK_ENTRY(browser().url_entry), GTK_ENTRY_ICON_SECONDARY, nullptr);
    update_url_entry_icon(text);
    clear_omnibox_completions();
}

static bool can_bookmark_uri(const gchar *uri) {
    return uri && (g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://") ||
                   g_str_has_prefix(uri, "file://"));
}

void update_bookmark_button(WebKitWebView *web_view) {
    if (!browser().btn_bookmark)
        return;
    if (web_view && web_view != get_active_webview())
        return;

    const gchar *uri = web_view ? webkit_web_view_get_uri(web_view) : nullptr;
    gboolean incognito = webview_is_incognito(web_view);
    gboolean can_bookmark = can_bookmark_uri(uri) && !incognito;
    gboolean marked = can_bookmark && bookmark_exists(uri);

    browser().updating_bookmark_button = true;
    gtk_widget_set_sensitive(browser().btn_bookmark, can_bookmark);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(browser().btn_bookmark), marked);
    browser().updating_bookmark_button = false;

    gtk_button_set_image(GTK_BUTTON(browser().btn_bookmark),
                         gtk_image_new_from_icon_name(marked ? "starred-symbolic" : "non-starred-symbolic",
                                                      GTK_ICON_SIZE_BUTTON));
    const char *tip = nullptr;
    if (incognito)
        tip = kite_tr("Bookmarks are not saved in incognito");
    else if (marked)
        tip = kite_tr("Remove bookmark (Ctrl+D)");
    else
        tip = kite_tr("Bookmark this page (Ctrl+D)");
    gtk_widget_set_tooltip_text(browser().btn_bookmark, tip);
    set_widget_a11y(browser().btn_bookmark, kite_tr("Bookmark"), tip);
}

SavedTabGroup capture_tab_group() {
    SavedTabGroup group;
    SessionState &state = group.tabs;
    WebKitWebView *active = get_active_webview();
    WebKitWebView *left = split_view_active() ? notebook_current_view(browser().notebook) : nullptr;
    WebKitWebView *right = split_view_active() ? notebook_current_view(browser().split_notebook) : nullptr;

    auto append_notebook = [&](GtkWidget *notebook_widget) {
        if (!notebook_widget)
            return;
        gint n_pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(notebook_widget));
        for (gint i = 0; i < n_pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(notebook_widget), i);
            if (!child || !WEBKIT_IS_WEB_VIEW(child))
                continue;
            WebKitWebView *web_view = WEBKIT_WEB_VIEW(child);
            if (webview_is_incognito(web_view))
                continue;

            int index = static_cast<int>(state.urls.size());
            if (web_view == active)
                state.active_index = index;
            if (web_view == left)
                group.left_index = index;
            if (web_view == right)
                group.right_index = index;

            const gchar *uri = tab_effective_uri(web_view);
            if (uri && *uri)
                state.urls.push_back(uri);
            else
                state.urls.push_back(KITE_NEWTAB_URL);
            state.pinned.push_back(tab_is_pinned(web_view));
            state.groups.push_back(live_group(web_view));
        }
    };

    append_notebook(browser().notebook);
    append_notebook(browser().split_notebook);

    if (group.left_index < 0 || group.right_index < 0)
        group.left_index = group.right_index = -1;
    return group;
}

void save_browser_session() {
    if (app_process)
        return;
    if (!browser().notebook || browser().restoring_session || restoring_windows || profile_is_guest())
        return;

    std::vector<SavedTabGroup> snapshots;
    for (auto *window : windows) {
        if (window->restoring_session)
            return;
        WindowScope scope(window->main_window);
        auto snapshot = capture_tab_group();
        if (!snapshot.tabs.urls.empty())
            snapshots.push_back(std::move(snapshot));
    }
    session_snapshot_saved(session_save_windows(snapshots));
}

void open_tab_group(const SavedTabGroup &group) {
    browser().restoring_session = true;
    if (split_view_active())
        toggle_split_view();

    std::vector<WebKitWebView *> views;
    bool use_lazy = settings_lazy_restore();
    for (size_t i = 0; i < group.tabs.urls.size(); ++i) {
        bool eager = !use_lazy || static_cast<int>(i) == group.tabs.active_index ||
                     static_cast<int>(i) == group.left_index || static_cast<int>(i) == group.right_index;
        auto *view = eager ? create_new_tab(group.tabs.urls[i].c_str())
                           : create_lazy_tab(group.tabs.urls[i].c_str());
        if (group.tabs.pinned[i])
            tab_set_pinned(view, true);
        if (i < group.tabs.groups.size() && !group.tabs.groups[i].empty())
            set_live_group(view, group.tabs.groups[i]);
        views.push_back(view);
    }
    if (group.right_index >= 0) {
        move_tab_to_split(views[group.right_index]);
        activate_webview(views[group.left_index]);
    }
    activate_webview(views[group.tabs.active_index]);
    browser().restoring_session = false;
    tab_wake_if_suspended(views[group.tabs.active_index]);
    if (group.left_index >= 0)
        tab_wake_if_suspended(views[group.left_index]);
    if (group.right_index >= 0)
        tab_wake_if_suspended(views[group.right_index]);
    save_browser_session();
}

void switch_profile_and_restart(const gchar *id) {
    if (!id || !*id)
        return;
    save_browser_session();
    save_settings();
    if (profile_switch(id))
        gtk_main_quit();
}

static void on_search_notice_response(GtkInfoBar *bar, gint response_id, gpointer user_data) {
    (void)user_data;
    const gchar *query = (const gchar *)g_object_get_data(G_OBJECT(bar), "kite_query");
    WebKitWebView *web_view = get_active_webview();

    if (response_id == GTK_RESPONSE_APPLY && query && *query && web_view) {
        std::string url = google_search_url(query);
        webkit_web_view_load_uri(web_view, url.c_str());
    } else if (response_id == GTK_RESPONSE_YES) {
        settings_set_search_engine("duckduckgo");
        save_settings();
        refresh_search_placeholder();
        if (query && *query && web_view) {
            std::string url = search_url_for_engine(query, "duckduckgo");
            webkit_web_view_load_uri(web_view, url.c_str());
        }
    }
    gtk_widget_hide(GTK_WIDGET(bar));
}

void show_google_fallback_notice(const gchar *query) {
    if (!browser().search_notice)
        return;

    GtkWidget *content = gtk_info_bar_get_content_area(GTK_INFO_BAR(browser().search_notice));
    GList *children = gtk_container_get_children(GTK_CONTAINER(content));
    GtkWidget *label = children ? GTK_WIDGET(children->data) : nullptr;
    if (label) {
        gchar *text = g_strdup_printf(
            kite_tr("Google blocked this search, so Kite loaded DuckDuckGo results for \"%s\"."),
            query && *query ? query : kite_tr("your query"));
        gtk_label_set_text(GTK_LABEL(label), text);
        g_free(text);
    }
    g_list_free(children);

    g_object_set_data_full(G_OBJECT(browser().search_notice), "kite_query", g_strdup(query ? query : ""), g_free);
    gtk_info_bar_set_message_type(GTK_INFO_BAR(browser().search_notice), GTK_MESSAGE_WARNING);
    gtk_widget_show_all(browser().search_notice);
}

void refresh_search_placeholder() {
    if (!browser().url_entry)
        return;
    gchar *placeholder =
        g_strdup_printf(kite_tr("Search with %s or type a URL"), search_engine_display_name(settings_search_engine()));
    gtk_entry_set_placeholder_text(GTK_ENTRY(browser().url_entry), placeholder);
    set_widget_a11y(browser().url_entry, kite_tr("Address and search bar"), placeholder);
    g_free(placeholder);
}

static void split_view_sync_button();
static gboolean center_split_pane(gpointer data);
static void on_split_toggled(GtkToggleButton *button, gpointer user_data);
static void ai_sidebar_sync_button();
static void on_ai_toggled(GtkToggleButton *button, gpointer user_data);

// Refresh every toolbar element that reflects the focused tab. Keeping this in
// one place means the split panes can hand focus back and forth without
// duplicating the notebook switch logic.
static void update_active_view_ui(WebKitWebView *web_view) {
    if (!web_view)
        return;

    tab_mark_active(web_view);
    const gchar *uri = tab_effective_uri(web_view);
    set_url_entry_text(uri);
    clear_omnibox_completions();

    if (browser().url_entry) {
        GtkStyleContext *context = gtk_widget_get_style_context(browser().url_entry);
        if (webview_is_incognito(web_view))
            gtk_style_context_add_class(context, "incognito-mode");
        else
            gtk_style_context_remove_class(context, "incognito-mode");
    }

    for (GtkWidget *pane : {browser().notebook, browser().split_notebook}) {
        auto *style = gtk_widget_get_style_context(pane);
        if (split_view_active() && GTK_NOTEBOOK(pane) != notebook_for_webview(web_view))
            gtk_style_context_add_class(style, "inactive-pane");
        else
            gtk_style_context_remove_class(style, "inactive-pane");
    }
    if (browser().bookmark_scroll)
        gtk_widget_set_visible(browser().bookmark_scroll, settings_bookmark_bar() && !webview_is_incognito(web_view));
    update_reload_button(web_view);
    update_progress(web_view);
    update_zoom_badge(web_view);
    update_link_preview(web_view, nullptr);
    update_window_title(web_view);
    update_bookmark_button(web_view);
    update_privacy_button(web_view);
    sync_find_bar(web_view);
    ai_chat_note_active_view(web_view);
}

static void split_view_sync_button() {
    if (!browser().btn_split)
        return;

    bool active = split_view_active();
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(browser().btn_split)) != active) {
        g_signal_handlers_block_by_func(browser().btn_split, (gpointer)on_split_toggled, nullptr);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(browser().btn_split), active);
        g_signal_handlers_unblock_by_func(browser().btn_split, (gpointer)on_split_toggled, nullptr);
    }
    const char *tip = active ? kite_tr("Close split view (Ctrl+\\)") : kite_tr("Split view (Ctrl+\\)");
    gtk_widget_set_tooltip_text(browser().btn_split, tip);
    set_widget_a11y(browser().btn_split, kite_tr("Split view"), tip);
}

static gboolean center_split_pane(gpointer data) {
    if (!owner_of(GTK_WIDGET(data)))
        return G_SOURCE_REMOVE;
    WindowScope scope(GTK_WIDGET(data));
    if (!browser().split_pane || !split_view_active())
        return G_SOURCE_REMOVE;
    gint width = gtk_widget_get_allocated_width(browser().split_pane);
    if (width > 0)
        gtk_paned_set_position(GTK_PANED(browser().split_pane), width / 2);
    return G_SOURCE_REMOVE;
}

static gboolean position_ai_sidebar(gpointer data) {
    if (!owner_of(GTK_WIDGET(data)))
        return G_SOURCE_REMOVE;
    WindowScope scope(GTK_WIDGET(data));
    if (!browser().ai_pane || !ai_sidebar_active())
        return G_SOURCE_REMOVE;
    gint width = gtk_widget_get_allocated_width(browser().ai_pane);
    if (width > 0) {
        gint sidebar_width = std::clamp(width / 3, 320, 460);
        gtk_paned_set_position(GTK_PANED(browser().ai_pane), std::max(240, width - sidebar_width));
    }
    return G_SOURCE_REMOVE;
}

bool ai_sidebar_active() {
    return browser().ai_sidebar && gtk_widget_get_visible(browser().ai_sidebar);
}

static void ai_sidebar_sync_button() {
    if (!browser().btn_ai)
        return;
    bool active = ai_sidebar_active();
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(browser().btn_ai)) != active) {
        g_signal_handlers_block_by_func(browser().btn_ai, (gpointer)on_ai_toggled, nullptr);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(browser().btn_ai), active);
        g_signal_handlers_unblock_by_func(browser().btn_ai, (gpointer)on_ai_toggled, nullptr);
    }
    const char *tip =
        active ? kite_tr("Hide AI sidebar (Ctrl+Shift+L)") : kite_tr("Open AI sidebar (Ctrl+Shift+L)");
    gtk_widget_set_tooltip_text(browser().btn_ai, tip);
    set_widget_a11y(browser().btn_ai, kite_tr("AI sidebar"), tip);
}

void show_ai_sidebar() {
    if (!browser().ai_sidebar || !browser().ai_webview)
        return;
    const gchar *uri = webkit_web_view_get_uri(browser().ai_webview);
    if (!uri || !*uri)
        webkit_web_view_load_uri(browser().ai_webview, KITE_AI_URL "?sidebar=1");
    bool was_visible = ai_sidebar_active();
    gtk_widget_show(browser().ai_sidebar);
    gtk_widget_show(GTK_WIDGET(browser().ai_webview));
    ai_sidebar_sync_button();
    if (!was_visible)
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, position_ai_sidebar, g_object_ref(browser().main_window), g_object_unref);
}

void toggle_ai_sidebar() {
    if (!browser().ai_sidebar)
        return;
    if (ai_sidebar_active()) {
        gtk_widget_hide(browser().ai_sidebar);
        ai_sidebar_sync_button();
    } else {
        show_ai_sidebar();
    }
}

static void on_ai_toggled(GtkToggleButton *button, gpointer user_data) {
    (void)user_data;
    bool want = gtk_toggle_button_get_active(button) != FALSE;
    if (want != ai_sidebar_active())
        toggle_ai_sidebar();
}

static void on_reader_clicked(GtkButton *button, gpointer user_data) {
    (void)button;
    (void)user_data;
    toggle_reader_mode();
}

bool kite_high_contrast() {
    g_autofree char *theme = nullptr;
    g_object_get(gtk_settings_get_default(), "gtk-theme-name", &theme, nullptr);
    return theme && g_str_has_prefix(theme, "HighContrast");
}

static void apply_window_appearance() {
    GdkScreen *screen = gdk_screen_get_default();
    if (screen) {
        if (!theme_css_provider) {
            theme_css_provider = gtk_css_provider_new();
            gtk_style_context_add_provider_for_screen(screen, GTK_STYLE_PROVIDER(theme_css_provider),
                                                      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
        }
        std::string css = kite_high_contrast() ? "" : theme_build_gtk_css(settings_accent_color(), settings_ui_density());
        gtk_css_provider_load_from_data(theme_css_provider, css.c_str(), -1, nullptr);
    }

    if (browser().notebook) {
        bool vertical = settings_vertical_tabs();
        gtk_notebook_set_tab_pos(GTK_NOTEBOOK(browser().notebook), vertical ? GTK_POS_LEFT : GTK_POS_TOP);
        GtkStyleContext *nb_ctx = gtk_widget_get_style_context(browser().notebook);
        if (vertical)
            gtk_style_context_add_class(nb_ctx, "vertical-tabs");
        else
            gtk_style_context_remove_class(nb_ctx, "vertical-tabs");
    }

    auto sync_vis = [](GtkWidget *w, const char *name) {
        if (w)
            gtk_widget_set_visible(w, settings_toolbar_button_visible(name));
    };
    sync_vis(browser().btn_ai, "ai");
    sync_vis(browser().btn_split, "split");
    sync_vis(browser().btn_extensions, "extensions");
    sync_vis(browser().btn_downloads, "downloads");
    sync_vis(browser().btn_tools, "tools");
    sync_vis(browser().btn_dark, "dark");
    sync_vis(browser().btn_reader, "reader");

    // Push live accent color update to kite://ai views without wiping chat state.
    ThemeAccentPreset preset = theme_accent_preset(settings_accent_color());
    std::string accent_js =
        std::string("if (window.__kiteAiSetAccent) window.__kiteAiSetAccent({") +
        "light:\"" + preset.light_accent + "\",lightStrong:\"" + preset.light_strong +
        "\",lightSoft:\"" + preset.light_soft + "\",lightGlow:\"" + preset.light_glow +
        "\",dark:\"" + preset.dark_accent + "\",darkStrong:\"" + preset.dark_strong +
        "\",darkSoft:\"" + preset.dark_soft + "\",darkGlow:\"" + preset.dark_glow + "\"});";
    if (browser().ai_webview) {
        webkit_web_view_evaluate_javascript(browser().ai_webview, accent_js.c_str(), -1, nullptr, nullptr, nullptr,
                                            nullptr, nullptr);
    }
    for (GtkWidget *nb : {browser().notebook, browser().split_notebook}) {
        if (!nb)
            continue;
        gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb));
        for (gint i = 0; i < pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(nb), i);
            if (!child || !WEBKIT_IS_WEB_VIEW(child))
                continue;
            WebKitWebView *view = WEBKIT_WEB_VIEW(child);
            if (tab_is_suspended(view))
                continue;
            const gchar *uri = webkit_web_view_get_uri(view);
            if (uri && g_str_has_prefix(uri, KITE_AI_URL)) {
                webkit_web_view_evaluate_javascript(view, accent_js.c_str(), -1, nullptr, nullptr, nullptr, nullptr,
                                                    nullptr);
            }
        }
    }
}

void apply_appearance_settings() {
    for (auto *window : windows) {
        WindowScope scope(window->main_window);
        apply_window_appearance();
    }
}

void toggle_vertical_tabs() {
    settings_set_vertical_tabs(!settings_vertical_tabs());
    save_settings();
    apply_appearance_settings();
}

// Move a tab (web view plus its tab label/buttons) between the notebooks.
// GTK owns the page while it is attached, so hold temporary references across
// remove/insert to keep the widget alive. The caller decides whether the moved
// page becomes current in the destination notebook.
static void move_notebook_page(GtkNotebook *from, GtkNotebook *to, WebKitWebView *web_view, gint position,
                               bool select) {
    if (!from || !to || !web_view)
        return;
    expand_group(web_view);
    GtkWidget *child = GTK_WIDGET(web_view);
    gint page = gtk_notebook_page_num(from, child);
    if (page < 0)
        return;

    GtkWidget *tab_label = gtk_notebook_get_tab_label(from, child);
    g_object_ref(child);
    if (tab_label)
        g_object_ref(tab_label);

    gtk_notebook_remove_page(from, page);
    gint index = position < 0 ? gtk_notebook_append_page(to, child, tab_label)
                              : gtk_notebook_insert_page(to, child, tab_label, position);
    gtk_notebook_set_tab_reorderable(to, child, to == GTK_NOTEBOOK(browser().notebook) && !tab_is_pinned(web_view));
    if (select)
        gtk_notebook_set_current_page(to, index);

    if (tab_label)
        g_object_unref(tab_label);
    g_object_unref(child);
}

static void deactivate_split_view() {
    if (!browser().split_notebook)
        return;
    gtk_widget_hide(browser().split_notebook);
    browser().split_focus_secondary = false;
    split_view_sync_button();
}

static void move_all_split_pages_to_main(gint insert_at) {
    if (!browser().notebook || !browser().split_notebook)
        return;
    GtkNotebook *main_notebook = GTK_NOTEBOOK(browser().notebook);
    GtkNotebook *split_notebook = GTK_NOTEBOOK(browser().split_notebook);
    if (insert_at < 0)
        insert_at = gtk_notebook_get_n_pages(main_notebook);

    while (gtk_notebook_get_n_pages(split_notebook) > 0) {
        GtkWidget *child = gtk_notebook_get_nth_page(split_notebook, 0);
        if (!child || !WEBKIT_IS_WEB_VIEW(child)) {
            gtk_notebook_remove_page(split_notebook, 0);
            continue;
        }
        move_notebook_page(split_notebook, main_notebook, WEBKIT_WEB_VIEW(child), insert_at++, false);
    }
}

void toggle_split_view() {
    if (!browser().notebook || !browser().split_notebook)
        return;

    if (split_view_active()) {
        GtkNotebook *main_notebook = GTK_NOTEBOOK(browser().notebook);
        gint insert_at = gtk_notebook_get_current_page(main_notebook) + 1;

        // Hide first so the toolbar button and get_active_webview() already see
        // a single pane while the tab moves back.
        deactivate_split_view();
        move_all_split_pages_to_main(insert_at);

        update_active_view_ui(get_active_webview());
        save_browser_session();
        return;
    }

    GtkNotebook *main_notebook = GTK_NOTEBOOK(browser().notebook);
    if (gtk_notebook_get_n_pages(main_notebook) == 0)
        create_new_tab(KITE_NEWTAB_URL);

    WebKitWebView *secondary = nullptr;
    if (gtk_notebook_get_n_pages(main_notebook) < 2) {
        // A single tab gets a fresh companion instead of duplicating the page.
        create_new_tab(KITE_NEWTAB_URL);
        secondary = get_active_webview();
    } else {
        gint current = gtk_notebook_get_current_page(main_notebook);
        gint pages = gtk_notebook_get_n_pages(main_notebook);
        GtkWidget *child = gtk_notebook_get_nth_page(main_notebook, (current + 1) % pages);
        if (child && WEBKIT_IS_WEB_VIEW(child))
            secondary = WEBKIT_WEB_VIEW(child);
    }
    if (!secondary) {
        split_view_sync_button();
        return;
    }

    move_notebook_page(main_notebook, GTK_NOTEBOOK(browser().split_notebook), secondary, -1, true);
    tab_wake_if_suspended(secondary);
    gtk_widget_show(browser().split_notebook);
    gtk_widget_show(browser().split_pane);
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, center_split_pane, g_object_ref(browser().main_window), g_object_unref);

    // The tab the user came from keeps focus and the address bar.
    browser().split_focus_secondary = false;
    split_view_sync_button();
    update_active_view_ui(get_active_webview());
    save_browser_session();
}

void move_tab_to_split(WebKitWebView *web_view) {
    if (!web_view || !browser().notebook || !browser().split_notebook)
        return;
    GtkNotebook *notebook = notebook_for_webview(web_view);
    if (!notebook)
        return;

    GtkNotebook *main_notebook = GTK_NOTEBOOK(browser().notebook);
    GtkNotebook *split_notebook = GTK_NOTEBOOK(browser().split_notebook);

    if (notebook == split_notebook) {
        gint insert_at = gtk_notebook_get_current_page(main_notebook) + 1;
        move_notebook_page(split_notebook, main_notebook, web_view, insert_at, true);
        browser().split_focus_secondary = false;
        if (gtk_notebook_get_n_pages(split_notebook) == 0)
            deactivate_split_view();
        activate_webview(web_view);
        save_browser_session();
        return;
    }

    // A split needs a companion, otherwise moving the only tab would leave the
    // primary pane empty.
    if (gtk_notebook_get_n_pages(main_notebook) < 2)
        create_new_tab(KITE_NEWTAB_URL);

    gtk_widget_show(browser().split_notebook);
    gtk_widget_show(browser().split_pane);
    move_notebook_page(main_notebook, split_notebook, web_view, -1, true);
    if (!browser().restoring_session)
        tab_wake_if_suspended(web_view);
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, center_split_pane, g_object_ref(browser().main_window), g_object_unref);
    browser().split_focus_secondary = true;
    split_view_sync_button();
    update_active_view_ui(web_view);
    save_browser_session();
}

static void on_split_toggled(GtkToggleButton *button, gpointer user_data) {
    (void)user_data;
    bool want_active = gtk_toggle_button_get_active(button);
    if (want_active == split_view_active())
        return;
    toggle_split_view();
}

bool activate_webview(WebKitWebView *web_view) {
    if (web_view && !gtk_widget_get_visible(GTK_WIDGET(web_view)))
        expand_group(web_view);
    GtkNotebook *notebook = notebook_for_webview(web_view);
    if (!notebook)
        return false;

    gint page = gtk_notebook_page_num(notebook, GTK_WIDGET(web_view));
    if (page < 0)
        return false;

    gtk_notebook_set_current_page(notebook, page);
    browser().split_focus_secondary =
        split_view_active() && notebook == GTK_NOTEBOOK(browser().split_notebook);
    if (!browser().restoring_session)
        tab_wake_if_suspended(web_view);
    update_active_view_ui(web_view);
    gtk_widget_grab_focus(GTK_WIDGET(web_view));
    return true;
}

void split_view_note_focus(WebKitWebView *web_view) {
    if (!web_view || !split_view_active())
        return;
    GtkNotebook *notebook = notebook_for_webview(web_view);
    if (!notebook)
        return;
    browser().split_focus_secondary = notebook == GTK_NOTEBOOK(browser().split_notebook);
    update_active_view_ui(web_view);
}

void split_view_after_tab_removed(GtkNotebook *notebook) {
    if (!browser().notebook || !browser().split_notebook)
        return;

    GtkNotebook *main_notebook = GTK_NOTEBOOK(browser().notebook);
    GtkNotebook *split_notebook = GTK_NOTEBOOK(browser().split_notebook);

    if (notebook == split_notebook) {
        if (gtk_notebook_get_n_pages(split_notebook) == 0) {
            deactivate_split_view();
            update_active_view_ui(get_active_webview());
        }
        return;
    }

    if (notebook == main_notebook && gtk_notebook_get_n_pages(main_notebook) == 0) {
        if (split_view_active()) {
            deactivate_split_view();
            move_all_split_pages_to_main(0);
            update_active_view_ui(get_active_webview());
        }
    }
}

static void cycle_active_tab(bool backward) {
    std::vector<WebKitWebView *> views;
    auto collect = [&](GtkWidget *notebook_widget) {
        if (!notebook_widget)
            return;
        gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(notebook_widget));
        for (gint i = 0; i < pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(notebook_widget), i);
            if (child && WEBKIT_IS_WEB_VIEW(child))
                views.push_back(WEBKIT_WEB_VIEW(child));
        }
    };
    collect(browser().notebook);
    if (split_view_active())
        collect(browser().split_notebook);
    if (views.empty())
        return;

    WebKitWebView *active = get_active_webview();
    auto found = std::find(views.begin(), views.end(), active);
    size_t index = found == views.end() ? 0 : (size_t)std::distance(views.begin(), found);
    size_t next = backward ? (index + views.size() - 1) % views.size() : (index + 1) % views.size();
    activate_webview(views[next]);
}

static const char *suggestion_icon(OmniboxKind kind) {
    switch (kind) {
    case OmniboxKind::Search:
        return "system-search-symbolic";
    case OmniboxKind::History:
        return "document-open-recent-symbolic";
    case OmniboxKind::Bookmark:
        return "starred-symbolic";
    case OmniboxKind::Pin:
        return "view-pin-symbolic";
    case OmniboxKind::Page:
        return "go-home-symbolic";
    case OmniboxKind::Open:
        return "go-next-symbolic";
    }
    return "text-html-symbolic";
}

static void on_url_entry_changed(GtkEditable *editable, gpointer user_data) {
    if (browser().updating_url_entry)
        return;

    browser().url_entry_user_edited = true;
    auto *entry = GTK_ENTRY(editable);
    bool has_text = gtk_entry_get_text_length(entry) > 0;
    gtk_entry_set_icon_from_icon_name(entry, GTK_ENTRY_ICON_SECONDARY,
                                      has_text ? "go-next-symbolic" : nullptr);
    if (has_text)
        gtk_entry_set_icon_tooltip_text(entry, GTK_ENTRY_ICON_SECONDARY, kite_tr("Go (Enter)"));
    if (!browser().completion_store)
        return;

    const gchar *text = gtk_entry_get_text(GTK_ENTRY(browser().url_entry));
    gtk_list_store_clear(browser().completion_store);
    if (!text || !*text)
        return;

    WebKitWebView *web_view = get_active_webview();
    bool incognito = webview_is_incognito(web_view) != FALSE;
    std::vector<OmniboxSuggestion> matches = omnibox_suggestions(text, !incognito, 12);
    for (const auto &match : matches) {
        std::string display = match.title.empty() ? match.url : match.title;
        if (match.kind != OmniboxKind::Search && match.kind != OmniboxKind::Open &&
            !match.detail.empty() && display != match.url && display != match.detail)
            display += "   ·   " + match.detail;

        // Keep the destination separate from the compact suggestion label.
        GtkTreeIter iter;
        gtk_list_store_insert_with_values(browser().completion_store, &iter, -1, 0, display.c_str(),
                                          1, match.url.c_str(), 2, suggestion_icon(match.kind), -1);
    }
}

static void navigate_url_entry(const gchar *text) {
    WebKitWebView *web_view = get_active_webview();
    if (!web_view || !text || !*text)
        return;

    std::string target_url = resolve_url_input(text);
    webkit_web_view_load_uri(web_view, target_url.c_str());
    gtk_widget_grab_focus(GTK_WIDGET(web_view));
}

static void on_url_activate(GtkEntry *entry, gpointer user_data) {
    navigate_url_entry(gtk_entry_get_text(entry));
}

static gboolean on_completion_match(GtkEntryCompletion *completion, GtkTreeModel *model, GtkTreeIter *iter,
                                    gpointer user_data) {
    gchar *url = nullptr;
    gtk_tree_model_get(model, iter, 1, &url, -1);
    if (url && *url) {
        set_url_entry_text(url);
        WebKitWebView *web_view = get_active_webview();
        if (web_view) {
            webkit_web_view_load_uri(web_view, url);
            gtk_widget_grab_focus(GTK_WIDGET(web_view));
        }
    }
    g_free(url);
    return TRUE;
}

static gboolean completion_match_always(GtkEntryCompletion *completion, const gchar *key, GtkTreeIter *iter,
                                        gpointer user_data) {
    return TRUE;
}

static void setup_omnibox_completion() {
    browser().completion_store = gtk_list_store_new(3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    GtkEntryCompletion *completion = gtk_entry_completion_new();
    gtk_entry_completion_set_model(completion, GTK_TREE_MODEL(browser().completion_store));
    gtk_entry_completion_set_text_column(completion, 0);
    GtkCellLayout *layout = GTK_CELL_LAYOUT(completion);
    gtk_cell_layout_clear(layout);
    GtkCellRenderer *icon = gtk_cell_renderer_pixbuf_new();
    g_object_set(icon, "xpad", 10u, "stock-size", GTK_ICON_SIZE_MENU, nullptr);
    gtk_cell_layout_pack_start(layout, icon, FALSE);
    gtk_cell_layout_add_attribute(layout, icon, "icon-name", 2);

    GtkCellRenderer *label = gtk_cell_renderer_text_new();
    g_object_set(label, "ellipsize", PANGO_ELLIPSIZE_END, "single-paragraph-mode", TRUE,
                 "max-width-chars", 24, "ypad", 7u, "xpad", 4u, nullptr);
    gtk_cell_layout_pack_start(layout, label, TRUE);
    gtk_cell_layout_add_attribute(layout, label, "text", 0);
    gtk_entry_completion_set_popup_completion(completion, TRUE);
    gtk_entry_completion_set_inline_completion(completion, FALSE);
    gtk_entry_completion_set_popup_set_width(completion, TRUE);
    gtk_entry_completion_set_minimum_key_length(completion, 1);
    gtk_entry_completion_set_match_func(completion, completion_match_always, nullptr, nullptr);
    g_signal_connect(completion, "match-selected", G_CALLBACK(on_completion_match), nullptr);
    gtk_entry_set_completion(GTK_ENTRY(browser().url_entry), completion);
    g_object_unref(completion);
    g_object_unref(browser().completion_store);
}

void update_reload_button(WebKitWebView *web_view) {
    if (!browser().btn_reload || !web_view)
        return;
    gtk_widget_set_sensitive(browser().btn_back, webkit_web_view_can_go_back(web_view));
    gtk_widget_set_sensitive(browser().btn_forward, webkit_web_view_can_go_forward(web_view));
    gboolean loading = webkit_web_view_is_loading(web_view);
    GtkWidget *image = gtk_image_new_from_icon_name(loading ? "process-stop-symbolic" : "view-refresh-symbolic",
                                                   GTK_ICON_SIZE_BUTTON);
    gtk_button_set_image(GTK_BUTTON(browser().btn_reload), image);
    const char *tip = loading ? kite_tr("Stop loading") : kite_tr("Reload");
    gtk_widget_set_tooltip_text(browser().btn_reload, tip);
    set_widget_a11y(browser().btn_reload, tip, tip);
}

void update_window_title(WebKitWebView *web_view) {
    if (!browser().main_window)
        return;

    if (!browser().app_origin.empty() && web_view) {
        const char *uri = tab_effective_uri(web_view);
        bool compact = uri && url_origin(uri) == browser().app_origin && !split_view_active() &&
                       gtk_notebook_get_n_pages(GTK_NOTEBOOK(browser().notebook)) == 1;
        gtk_widget_set_visible(browser().toolbar, !compact);
        gtk_notebook_set_show_tabs(GTK_NOTEBOOK(browser().notebook), !compact);
        if (compact)
            gtk_widget_hide(browser().bookmark_scroll);
    }

    auto title_for = [](WebKitWebView *view) -> std::string {
        if (!view)
            return "";
        const gchar *title = webkit_web_view_get_title(view);
        if (!title || !*title)
            title = webkit_web_view_get_uri(view);
        return title && *title ? title : "";
    };

    std::string title;
    if (split_view_active()) {
        std::string left = title_for(notebook_current_view(browser().notebook));
        std::string right = title_for(notebook_current_view(browser().split_notebook));
        if (!left.empty() && !right.empty())
            title = left + "  |  " + right;
        else
            title = left.empty() ? right : left;
    } else {
        title = title_for(web_view ? web_view : get_active_webview());
    }

    gtk_window_set_title(GTK_WINDOW(browser().main_window), title.empty() ? kite_tr("Kite Browser") : title.c_str());
}

void update_progress(WebKitWebView *web_view) {
    if (!browser().progress_bar || !web_view)
        return;

    gboolean loading = webkit_web_view_is_loading(web_view);
    gtk_widget_set_visible(browser().progress_bar, loading);
    if (loading) {
        gdouble frac = CLAMP(webkit_web_view_get_estimated_load_progress(web_view), 0.0, 1.0);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(browser().progress_bar), frac);
        g_autofree gchar *tip = g_strdup_printf("%s %d%%", kite_tr("Loading…"), static_cast<int>(frac * 100.0));
        gtk_widget_set_tooltip_text(browser().progress_bar, tip);
    }
}

void on_progress_changed(GObject *object, GParamSpec *pspec, gpointer user_data) {
    (void)pspec;
    (void)user_data;
    WindowScope scope(GTK_WIDGET(object));
    WebKitWebView *web_view = WEBKIT_WEB_VIEW(object);
    if (web_view != get_active_webview())
        return;
    update_progress(web_view);
}

void update_zoom_badge(WebKitWebView *web_view) {
    if (!browser().btn_zoom || !browser().zoom_label)
        return;
    double level = web_view ? webkit_web_view_get_zoom_level(web_view) : 1.0;
    int pct = static_cast<int>(std::lround(level * 100.0));
    g_autofree gchar *text = g_strdup_printf("%d%%", pct);
    gtk_label_set_text(GTK_LABEL(browser().zoom_label), text);
    GtkStyleContext *ctx = gtk_widget_get_style_context(browser().btn_zoom);
    if (pct != 100)
        gtk_style_context_add_class(ctx, "zoom-active");
    else
        gtk_style_context_remove_class(ctx, "zoom-active");
}

void update_link_preview(WebKitWebView *web_view, WebKitHitTestResult *hit) {
    if (!browser().link_preview)
        return;
    if (!web_view || web_view != get_active_webview() || !hit ||
        !webkit_hit_test_result_context_is_link(hit)) {
        gtk_widget_hide(browser().link_preview);
        return;
    }
    const gchar *uri = webkit_hit_test_result_get_link_uri(hit);
    if (!uri || !*uri) {
        gtk_widget_hide(browser().link_preview);
        return;
    }
    gtk_label_set_text(GTK_LABEL(browser().link_preview), uri);
    gtk_widget_show(browser().link_preview);
}

void focus_url_bar() {
    if (browser().toolbar)
        gtk_widget_show(browser().toolbar);
    if (!browser().url_entry)
        return;
    gtk_widget_grab_focus(browser().url_entry);
    gtk_editable_select_region(GTK_EDITABLE(browser().url_entry), 0, -1);
}

void close_current_tab() {
    WebKitWebView *web_view = get_active_webview();
    if (web_view)
        close_tab(web_view);
}

static void on_back_clicked(GtkButton *btn, gpointer user_data) {
    WebKitWebView *web_view = get_active_webview();
    if (web_view)
        webkit_web_view_go_back(web_view);
}

static void on_forward_clicked(GtkButton *btn, gpointer user_data) {
    WebKitWebView *web_view = get_active_webview();
    if (web_view)
        webkit_web_view_go_forward(web_view);
}

static void on_reload_clicked(GtkButton *btn, gpointer user_data) {
    WebKitWebView *web_view = get_active_webview();
    if (!web_view)
        return;
    if (webkit_web_view_is_loading(web_view))
        webkit_web_view_stop_loading(web_view);
    else
        webkit_web_view_reload(web_view);
}

static void on_home_clicked(GtkButton *btn, gpointer user_data) {
    WebKitWebView *web_view = get_active_webview();
    if (web_view)
        webkit_web_view_load_uri(web_view, settings_homepage());
}

static void on_new_tab_clicked(GtkButton *btn, gpointer user_data) {
    create_new_tab(KITE_NEWTAB_URL);
    focus_url_bar();
}

static void on_extensions_clicked(GtkButton *btn, gpointer user_data) {
    extensions_show_toolbar_popover(GTK_WIDGET(btn));
}

static void on_profile_clicked(GtkButton *btn, gpointer user_data) {
    WebKitWebView *web_view = get_active_webview();
    if (web_view)
        webkit_web_view_load_uri(web_view, KITE_PROFILES_URL);
    else
        create_new_tab(KITE_PROFILES_URL);
}

static void on_bookmark_toggled(GtkToggleButton *button, gpointer user_data) {
    if (browser().updating_bookmark_button)
        return;

    WebKitWebView *web_view = get_active_webview();
    const gchar *uri = web_view ? webkit_web_view_get_uri(web_view) : nullptr;
    if (!web_view || webview_is_incognito(web_view) || !can_bookmark_uri(uri)) {
        update_bookmark_button(web_view);
        return;
    }

    const gchar *title = webkit_web_view_get_title(web_view);
    if (gtk_toggle_button_get_active(button))
        bookmark_add(uri, title ? title : "");
    else
        bookmark_remove(uri);
    refresh_bookmark_bars();
    update_bookmark_button(web_view);
}

static void set_active_zoom(double level) {
    WebKitWebView *web_view = get_active_webview();
    if (!web_view)
        return;

    level = CLAMP(level, 0.25, 5.0);
    webkit_web_view_set_zoom_level(web_view, level);
    update_zoom_badge(web_view);
    if (webview_is_incognito(web_view))
        return;

    const gchar *uri = webkit_web_view_get_uri(web_view);
    if (!can_bookmark_uri(uri))
        return;
    std::string origin = url_origin(uri);
    if (origin.empty())
        return;

    if (level > 0.999 && level < 1.001)
        settings_clear_site_zoom(origin.c_str());
    else
        settings_set_site_zoom(origin.c_str(), level);
    save_settings();
}

static std::string avatar_color_class(const std::string &id) {
    int color = profile_avatar_color(id);
    return color < 0 ? "avatar-guest" : "avatar-color-" + std::to_string(color);
}

static const char *KITE_SVG_CONTENT =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"128\" height=\"128\" viewBox=\"0 0 128 128\">\n"
    "  <defs>\n"
    "    <linearGradient id=\"bg\" x1=\"18\" y1=\"12\" x2=\"110\" y2=\"118\" gradientUnits=\"userSpaceOnUse\">\n"
    "      <stop offset=\"0\" stop-color=\"#4f9cf9\"/>\n"
    "      <stop offset=\"1\" stop-color=\"#1a73e8\"/>\n"
    "    </linearGradient>\n"
    "  </defs>\n"
    "  <rect x=\"8\" y=\"8\" width=\"112\" height=\"112\" rx=\"26\" fill=\"url(#bg)\"/>\n"
    "  <path d=\"M64 26 94 58 64 102 34 58Z\" fill=\"#ffffff\"/>\n"
    "  <path d=\"M64 26 64 102 34 58Z\" fill=\"#dbe8fc\"/>\n"
    "  <path d=\"M64 58 94 58 64 102Z\" fill=\"#b9d2fa\"/>\n"
    "  <path d=\"M34 58 64 58 64 102Z\" fill=\"#eef4fe\"/>\n"
    "  <path d=\"M64 26 94 58 64 58Z\" fill=\"#f6f9ff\"/>\n"
    "  <path d=\"M64 102 88 121 48 121Z\" fill=\"#ffffff\" opacity=\".9\"/>\n"
    "</svg>\n";

static gchar *find_kite_svg_path() {
    if (g_file_test("data/kite.svg", G_FILE_TEST_IS_REGULAR))
        return g_strdup("data/kite.svg");
    if (g_file_test("kite.svg", G_FILE_TEST_IS_REGULAR))
        return g_strdup("kite.svg");

    gchar exe_path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
        exe_path[len] = '\0';
        gchar *exe_dir = g_path_get_dirname(exe_path);
        const gchar *rel_candidates[] = {
            "data/kite.svg",
            "../data/kite.svg",
            "../../data/kite.svg",
            "../share/icons/hicolor/scalable/apps/kite.svg",
            "../share/icons/kite.svg",
            nullptr
        };
        for (int i = 0; rel_candidates[i]; i++) {
            gchar *candidate = g_build_filename(exe_dir, rel_candidates[i], nullptr);
            if (g_file_test(candidate, G_FILE_TEST_IS_REGULAR)) {
                g_free(exe_dir);
                return candidate;
            }
            g_free(candidate);
        }
        g_free(exe_dir);
    }
    gchar *user_icon = g_build_filename(g_get_user_data_dir(), "icons", "hicolor", "scalable", "apps", "kite.svg", nullptr);
    if (g_file_test(user_icon, G_FILE_TEST_IS_REGULAR))
        return user_icon;
    g_free(user_icon);

    gchar *user_direct_icon = g_build_filename(g_get_user_data_dir(), "icons", "kite.svg", nullptr);
    if (g_file_test(user_direct_icon, G_FILE_TEST_IS_REGULAR))
        return user_direct_icon;
    g_free(user_direct_icon);

    return nullptr;
}

static GdkPixbuf *create_kite_logo_pixbuf(int width, int height) {
    gchar *svg_path = find_kite_svg_path();
    GdkPixbuf *pb = nullptr;
    if (svg_path) {
        pb = gdk_pixbuf_new_from_file_at_scale(svg_path, width, height, TRUE, nullptr);
        g_free(svg_path);
    }
    if (!pb) {
        GdkPixbufLoader *loader = gdk_pixbuf_loader_new_with_type("svg", nullptr);
        if (loader) {
            gdk_pixbuf_loader_set_size(loader, width, height);
            gdk_pixbuf_loader_write(loader, (const guchar *)KITE_SVG_CONTENT, strlen(KITE_SVG_CONTENT), nullptr);
            gdk_pixbuf_loader_close(loader, nullptr);
            pb = gdk_pixbuf_loader_get_pixbuf(loader);
            if (pb)
                g_object_ref(pb);
            g_object_unref(loader);
        }
    }
    return pb;
}

static GList *create_kite_logo_icon_list() {
    static const int sizes[] = {16, 24, 32, 48, 64, 128, 256};
    GList *list = nullptr;
    for (int size : sizes) {
        GdkPixbuf *pb = create_kite_logo_pixbuf(size, size);
        if (pb)
            list = g_list_append(list, pb);
    }
    return list;
}

void setup_kite_window_icon(GtkWindow *window) {
    gchar *svg_path = find_kite_svg_path();
    if (svg_path) {
        gchar *svg_dir = g_path_get_dirname(svg_path);
        gtk_icon_theme_append_search_path(gtk_icon_theme_get_default(), svg_dir);
        g_free(svg_dir);
        g_free(svg_path);
    }

    GList *icons = create_kite_logo_icon_list();
    if (icons) {
        if (window)
            gtk_window_set_icon_list(window, icons);
        gtk_window_set_default_icon_list(icons);
        g_list_free_full(icons, g_object_unref);
    }
    if (window)
        gtk_window_set_icon_name(window, "kite");
    gtk_window_set_default_icon_name("kite");
}

static void on_palette_clicked(GtkButton *button, gpointer user_data) {
    (void)button;
    (void)user_data;
    show_command_palette();
}

static void on_screenshot_visible(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    (void)user_data;
    screenshot_active_page(false);
}

static void on_screenshot_full(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    (void)user_data;
    screenshot_active_page(true);
}

static void on_print_menu(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    (void)user_data;
    print_active_page();
}

static gboolean on_window_delete(GtkWidget *widget, GdkEvent *event, gpointer user_data) {
    (void)event;
    (void)user_data;
    WindowScope scope(widget);
    if (!profile_is_guest()) {
        SavedTabGroup snap = capture_tab_group();
        if (!snap.tabs.urls.empty())
            session_record_closed_window(snap);
    }
    if (windows.size() == 1)
        save_browser_session();
    return FALSE;
}

static void on_window_destroy(GtkWidget *widget, gpointer) {
    auto *state = owner_of(widget);
    if (!state)
        return;
    windows.erase(std::find(windows.begin(), windows.end(), state));
    release_incognito_context_if_unused();
    if (active_window == state)
        active_window = windows.empty() ? nullptr : windows.back();
    if (callback_window == state)
        callback_window = nullptr;
    if (windows.empty()) {
        if (gtk_main_level())
            gtk_main_quit();
    } else {
        save_browser_session();
    }
}

static void on_page_reordered(GtkNotebook *notebook, GtkWidget *child, guint new_page_num, gpointer user_data) {
    (void)child;
    (void)new_page_num;
    (void)user_data;
    WindowScope scope(GTK_WIDGET(notebook));
    tabs_enforce_pinned_order(notebook);
    save_browser_session();
}

static void on_tab_switched(GtkNotebook *nb, GtkWidget *page, guint page_num, gpointer user_data) {
    WindowScope scope(GTK_WIDGET(nb));
    (void)page_num;
    if (!page || !WEBKIT_IS_WEB_VIEW(page))
        return;
    WebKitWebView *web_view = WEBKIT_WEB_VIEW(page);

    extensions_tab_event(web_view, "tabs.onActivated");
    bool secondary = GPOINTER_TO_INT(user_data) == 1;
    browser().split_focus_secondary = split_view_active() && secondary;
    if (!browser().restoring_session)
        tab_wake_if_suspended(web_view);
    if (browser().search_notice)
        gtk_widget_hide(browser().search_notice);
    update_active_view_ui(web_view);
    save_browser_session();
}

static void find_text() {
    auto *view = get_active_webview();
    sync_find_bar(view);
    gtk_widget_show(browser().find_box);
    gtk_widget_grab_focus(browser().find_entry);
    gtk_editable_select_region(GTK_EDITABLE(browser().find_entry), 0, -1);
    auto *text = gtk_entry_get_text(GTK_ENTRY(browser().find_entry));
    if (*text && view)
        run_find(view, text);
}

struct Shortcut {
    const char *name;
    const char *defaults;
    void (*run)();
};

static const Shortcut shortcuts[] = {
    {"new-tab", "<Ctrl>t", [] { create_new_tab(KITE_NEWTAB_URL); focus_url_bar(); }},
    {"new-window", "<Ctrl>n", [] { create_browser_window(); }},
    {"duplicate-tab", "<Ctrl><Shift>u", [] { if (auto *v = get_active_webview()) tab_duplicate(v); }},
    {"incognito", "<Ctrl><Shift>p", [] { create_incognito_tab(KITE_NEWTAB_URL); focus_url_bar(); }},
    {"close-tab", "<Ctrl>w", close_current_tab},
    {"reopen", "<Ctrl><Shift>t", [] { reopen_last_closed_tab(); focus_url_bar(); }},
    {"reopen-window", "<Ctrl><Shift>n", reopen_last_closed_window},
    {"next-tab", "<Ctrl>Tab", [] { cycle_active_tab(false); }},
    {"previous-tab", "<Ctrl><Shift>Tab", [] { cycle_active_tab(true); }},
    {"quit", "<Ctrl>q", [] { save_browser_session(); gtk_main_quit(); }},
    {"address", "<Ctrl>l", focus_url_bar},
    {"palette", "<Ctrl>k", show_command_palette},
    {"tab-overview", "<Ctrl><Shift>a", show_tab_overview},
    {"history", "<Ctrl>h", [] { create_new_tab(KITE_HISTORY_URL); focus_url_bar(); }},
    {"bookmarks", "<Ctrl><Shift>o", [] { create_new_tab(KITE_BOOKMARKS_URL); focus_url_bar(); }},
    {"downloads", "<Ctrl>j", [] { create_new_tab(KITE_DOWNLOADS_URL); }},
    {"save-pdf", "<Ctrl><Shift>m", save_active_page_as_pdf},
    {"bookmark", "<Ctrl>d", [] {
        if (gtk_widget_get_sensitive(browser().btn_bookmark))
            gtk_button_clicked(GTK_BUTTON(browser().btn_bookmark));
    }},
    {"bookmark-bar", "<Ctrl><Alt>b", toggle_bookmark_bar},
    {"reading-list", "<Ctrl><Alt>r", edit_reading_item},
    {"reader", "F8", toggle_reader_mode},
    {"dark-mode", "F9;<Ctrl><Shift>d", toggle_dark_mode},
    {"split", "<Ctrl>backslash", toggle_split_view},
    {"vertical-tabs", "<Ctrl><Shift>b", toggle_vertical_tabs},
    {"ai", "<Ctrl><Shift>l", toggle_ai_sidebar},
    {"print", "<Ctrl>p", print_active_page},
    {"screenshot", "<Ctrl><Shift>s", [] { screenshot_active_page(false); }},
    {"full-screenshot", "<Ctrl><Shift>e", [] { screenshot_active_page(true); }},
    {"find", "<Ctrl>f;<Ctrl><Shift>f", find_text},
    {"reload", "<Ctrl>r;<Ctrl><Shift>r", [] { if (auto *v = get_active_webview()) webkit_web_view_reload(v); }},
    {"back", "<Alt>Left", [] { if (auto *v = get_active_webview()) webkit_web_view_go_back(v); }},
    {"forward", "<Alt>Right", [] { if (auto *v = get_active_webview()) webkit_web_view_go_forward(v); }},
    {"zoom-in", "<Ctrl>equal;<Ctrl>plus;<Ctrl><Shift>plus", [] {
        if (auto *v = get_active_webview())
            set_active_zoom(webkit_web_view_get_zoom_level(v) + 0.1);
    }},
    {"zoom-out", "<Ctrl>minus", [] {
        if (auto *v = get_active_webview())
            set_active_zoom(webkit_web_view_get_zoom_level(v) - 0.1);
    }},
    {"reset-zoom", "<Ctrl>0", [] { set_active_zoom(1.0); }},
    {"inspector", "F12;<Ctrl><Shift>i", [] {
        if (auto *v = get_active_webview())
            webkit_web_inspector_show(webkit_web_view_get_inspector(v));
    }}
};

using KeyMap = std::map<std::pair<guint, guint>, const Shortcut *>;
static KeyMap keymap;

static bool bind_keys(KeyMap &map, const Shortcut &shortcut, const char *value) {
    g_auto(GStrv) keys = g_strsplit(value, ";", -1);
    for (int i = 0; keys[i]; ++i) {
        guint key;
        GdkModifierType modifiers;
        gtk_accelerator_parse(g_strstrip(keys[i]), &key, &modifiers);
        if (!key || !map.emplace(std::make_pair(key, modifiers), &shortcut).second)
            return false;
    }
    return true;
}

static const std::map<std::string, std::string> gestures = {
    {"left", "back"}, {"right", "forward"}, {"up", "new-tab"}, {"down", "reload"}
};

static void edit_shortcuts() {
    auto *dialog = gtk_dialog_new_with_buttons(kite_tr("Shortcuts and gestures"), GTK_WINDOW(browser().main_window),
        GTK_DIALOG_MODAL, kite_tr("Cancel"), GTK_RESPONSE_CANCEL, kite_tr("Defaults"), GTK_RESPONSE_APPLY,
        kite_tr("Save"), GTK_RESPONSE_ACCEPT, nullptr);
    auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 14);
    auto *status = gtk_label_new(kite_tr("Use <Ctrl>t or F8. Separate alternatives with a semicolon."));
    gtk_box_pack_start(box, status, FALSE, FALSE, 8);
    auto *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_widget_set_size_request(scroll, 480, 420);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    auto *grid = GTK_GRID(gtk_grid_new());
    gtk_grid_set_row_spacing(grid, 4);
    gtk_grid_set_column_spacing(grid, 16);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(grid));
    int row = 0;
    auto add_row = [&](const std::string &name, GtkWidget *widget) {
        auto *label = gtk_label_new(name.c_str());
        gtk_widget_set_halign(label, GTK_ALIGN_START);
        gtk_widget_set_hexpand(widget, TRUE);
        gtk_grid_attach(grid, label, 0, row, 1, 1);
        gtk_grid_attach(grid, widget, 1, row++, 1, 1);
    };
    std::map<std::string, GtkComboBox *> choices;
    for (auto &[direction, fallback] : gestures) {
        auto *combo = GTK_COMBO_BOX_TEXT(gtk_combo_box_text_new());
        gtk_combo_box_text_append(combo, "off", kite_tr("Disabled"));
        for (auto &shortcut : shortcuts)
            gtk_combo_box_text_append(combo, shortcut.name, shortcut.name);
        auto action = input_binding("gestures", direction.c_str(), fallback.c_str());
        if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), action.c_str()))
            gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
        choices[direction] = GTK_COMBO_BOX(combo);
        g_autofree gchar *dir_label = g_strdup_printf(kite_tr("Shift + drag %s"), direction.c_str());
        add_row(dir_label, GTK_WIDGET(combo));
    }
    std::map<std::string, GtkEntry *> fields;
    for (auto &shortcut : shortcuts) {
        auto *entry = GTK_ENTRY(gtk_entry_new());
        gtk_entry_set_text(entry, input_binding("shortcuts", shortcut.name, shortcut.defaults).c_str());
        fields[shortcut.name] = entry;
        add_row(shortcut.name, GTK_WIDGET(entry));
    }
    gtk_widget_show_all(dialog);
    while (true) {
        int response = gtk_dialog_run(GTK_DIALOG(dialog));
        if (response == GTK_RESPONSE_APPLY) {
            for (auto &shortcut : shortcuts)
                gtk_entry_set_text(fields[shortcut.name], shortcut.defaults);
            for (auto &[direction, fallback] : gestures)
                gtk_combo_box_set_active_id(choices[direction], fallback.c_str());
            continue;
        }
        if (response != GTK_RESPONSE_ACCEPT)
            break;
        KeyMap next;
        bool valid = true;
        for (auto &shortcut : shortcuts) {
            auto *entry = fields[shortcut.name];
            if (!bind_keys(next, shortcut, gtk_entry_get_text(entry))) {
                gtk_label_set_text(GTK_LABEL(status),
                                   kite_tr("Invalid or duplicate shortcut. Clear a field to disable it."));
                gtk_widget_grab_focus(GTK_WIDGET(entry));
                valid = false;
                break;
            }
        }
        if (!valid)
            continue;
        for (auto &[name, field] : fields)
            set_input_binding("shortcuts", name.c_str(), gtk_entry_get_text(field));
        for (auto &[name, choice] : choices)
            set_input_binding("gestures", name.c_str(), gtk_combo_box_get_active_id(choice));
        keymap = std::move(next);
        save_settings();
        break;
    }
    gtk_widget_destroy(dialog);
}

static bool focus_in_widget(GtkWidget *focus, GtkWidget *container) {
    return focus && container && (focus == container || gtk_widget_is_ancestor(focus, container));
}

static void cycle_region_focus(bool backward) {
    struct FocusRegion {
        GtkWidget *container = nullptr;
        GtkWidget *target = nullptr;
        bool is_webview = false;
    };
    std::vector<FocusRegion> regions;
    if (browser().toolbar && gtk_widget_get_visible(browser().toolbar) && browser().url_entry)
        regions.push_back({browser().toolbar, browser().url_entry, false});
    if (auto *primary = notebook_current_view(browser().notebook))
        regions.push_back({browser().notebook, GTK_WIDGET(primary), true});
    if (split_view_active()) {
        if (auto *secondary = notebook_current_view(browser().split_notebook))
            regions.push_back({browser().split_notebook, GTK_WIDGET(secondary), true});
    }
    if (ai_sidebar_active() && browser().ai_webview)
        regions.push_back({browser().ai_sidebar, GTK_WIDGET(browser().ai_webview), false});
    if (regions.empty())
        return;

    GtkWidget *focused = gtk_window_get_focus(GTK_WINDOW(browser().main_window));
    size_t current = 0;
    bool found = false;
    for (size_t i = 0; i < regions.size(); ++i) {
        if (focus_in_widget(focused, regions[i].container) || focus_in_widget(focused, regions[i].target)) {
            current = i;
            found = true;
            break;
        }
    }
    size_t next = !found ? 0 : (backward ? (current + regions.size() - 1) % regions.size() : (current + 1) % regions.size());
    const FocusRegion &chosen = regions[next];
    if (chosen.is_webview)
        split_view_note_focus(WEBKIT_WEB_VIEW(chosen.target));
    gtk_widget_grab_focus(chosen.target);
    if (chosen.target == browser().url_entry)
        gtk_editable_select_region(GTK_EDITABLE(browser().url_entry), 0, -1);
}

static gboolean on_key_press(GtkWidget *widget, GdkEventKey *event, gpointer) {
    active_window = owner_of(widget);
    if (event->keyval == GDK_KEY_Escape) {
        if (browser().find_box && gtk_widget_get_visible(browser().find_box)) {
            close_find_bar();
            if (auto *view = get_active_webview())
                gtk_widget_grab_focus(GTK_WIDGET(view));
            return TRUE;
        }
        if (browser().url_entry && gtk_widget_has_focus(browser().url_entry)) {
            if (auto *view = get_active_webview()) {
                set_url_entry_text(tab_effective_uri(view));
                gtk_widget_grab_focus(GTK_WIDGET(view));
            }
            return TRUE;
        }
    }
    guint mods = event->state & gtk_accelerator_get_default_mod_mask();
    if (event->keyval == GDK_KEY_F6 && (mods == 0 || mods == GDK_SHIFT_MASK)) {
        cycle_region_focus((mods & GDK_SHIFT_MASK) != 0);
        return TRUE;
    }
    guint key = event->keyval == GDK_KEY_ISO_Left_Tab ? GDK_KEY_Tab : gdk_keyval_to_lower(event->keyval);
    auto it = keymap.find({key, mods});
    if (it == keymap.end()) {
        if (extensions_handle_key_press(key, (GdkModifierType)mods, browser().btn_extensions))
            return TRUE;
        return FALSE;
    }
    it->second->run();
    return TRUE;
}

static void drag_begin(GtkGestureDrag *drag, double, double, gpointer) {
    auto *gesture = GTK_GESTURE(drag);
    auto *event = gtk_gesture_get_last_event(gesture, gtk_gesture_single_get_current_sequence(GTK_GESTURE_SINGLE(drag)));
    GdkModifierType state{};
    bool enabled = event && gdk_event_get_state(event, &state) && (state & GDK_SHIFT_MASK);
    if (!enabled)
        gtk_gesture_set_state(gesture, GTK_EVENT_SEQUENCE_DENIED);
}

static void drag_update(GtkGestureDrag *drag, double x, double y, gpointer) {
    if (std::max(std::abs(x), std::abs(y)) >= 64)
        gtk_gesture_set_state(GTK_GESTURE(drag), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void drag_end(GtkGestureDrag *drag, double x, double y, gpointer) {
    auto *gesture = GTK_GESTURE(drag);
    if (gtk_gesture_get_sequence_state(gesture, nullptr) != GTK_EVENT_SEQUENCE_CLAIMED ||
        std::max(std::abs(x), std::abs(y)) < 64)
        return;
    WindowScope scope(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(drag)));
    const char *direction = std::abs(x) > std::abs(y) ? (x < 0 ? "left" : "right") : (y < 0 ? "up" : "down");
    auto action = input_binding("gestures", direction, gestures.at(direction).c_str());
    for (auto &shortcut : shortcuts)
        if (action == shortcut.name)
            shortcut.run();
}

void attach_mouse_gestures(GtkWidget *view) {
    auto *drag = gtk_gesture_drag_new(view);
    gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(drag), FALSE);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(drag_begin), nullptr);
    g_signal_connect(drag, "drag-update", G_CALLBACK(drag_update), nullptr);
    g_signal_connect(drag, "drag-end", G_CALLBACK(drag_end), nullptr);
    g_object_set_data_full(G_OBJECT(view), "kite-drag", drag, g_object_unref);
}

static std::string desktop_argument(const std::string &value) {
    std::string result = "\"";
    for (char c : value) {
        if (c == '"' || c == '\\' || c == '$' || c == '`')
            result += '\\';
        if (c == '%')
            result += '%';
        result += c;
    }
    return result + "\"";
}

static void install_web_app() {
    auto *view = get_active_webview();
    const char *url = view ? webkit_web_view_get_uri(view) : nullptr;
    g_autoptr(GError) error = nullptr;
    std::string message = kite_tr("Open an HTTP or HTTPS site in a regular tab to install it.");
    if (valid_app_url(url) && !webview_is_incognito(view) && !profile_is_guest()) {
        g_autofree char *binary = g_file_read_link("/proc/self/exe", &error);
        g_autofree char *dir = g_build_filename(g_get_user_data_dir(), "applications", nullptr);
        g_autofree char *digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, url, -1);
        g_autofree char *path = g_strdup_printf("%s/kite-%s.desktop", dir, digest);
        auto name = url_host(url);
        if (binary && g_mkdir_with_parents(dir, 0700) == 0) {
            g_autoptr(GKeyFile) file = g_key_file_new();
            auto command = desktop_argument(binary) + " " + desktop_argument(std::string("--app=") + url);
            g_key_file_set_string(file, "Desktop Entry", "Type", "Application");
            g_key_file_set_string(file, "Desktop Entry", "Name", name.c_str());
            g_key_file_set_string(file, "Desktop Entry", "Icon", "kite");
            g_key_file_set_string(file, "Desktop Entry", "Exec", command.c_str());
            g_key_file_set_string(file, "Desktop Entry", "Categories", "Network;");
            if (g_key_file_save_to_file(file, path, &error)) {
                g_autofree gchar *installed = g_strdup_printf(kite_tr("Installed %s in your applications menu."),
                                                              name.c_str());
                message = installed;
            }
        } else {
            message = kite_tr("Could not create the applications directory.");
        }
    }
    auto *dialog = gtk_message_dialog_new(GTK_WINDOW(browser().main_window), GTK_DIALOG_DESTROY_WITH_PARENT,
        GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE, "%s", error ? error->message : message.c_str());
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

struct UpdateCheckContext {
    GtkWidget *window = nullptr;
    SoupSession *session = nullptr;
    SoupMessage *message = nullptr;
    UpdateReleaseInfo release;
    std::string sha256sums_bytes;
    std::string sig_bytes;
    std::string artifact_url;
    std::string artifact_filename;
    std::string matched_sha256_hex;
    std::string download_path;
};

struct VerifiedUpdatePayload {
    UpdateReleaseInfo release;
    std::string sha256sums_bytes;
    std::string sig_bytes;
    std::string artifact_url;
    std::string artifact_filename;
    std::string matched_sha256_hex;
};

static void destroy_update_ctx(UpdateCheckContext *ctx) {
    if (!ctx)
        return;
    if (ctx->message)
        g_object_unref(ctx->message);
    if (ctx->session)
        g_object_unref(ctx->session);
    if (ctx->window)
        g_object_unref(ctx->window);
    delete ctx;
}

static void show_update_result_dialog(GtkWidget *parent, const UpdateReleaseInfo *release, const char *err_msg,
                                      bool verified = false, const std::string &verify_error = "",
                                      const std::string &matched_sha256_hex = "",
                                      const std::string &sha256sums_bytes = "",
                                      const std::string &sig_bytes = "");

static void show_verified_download_dialog(GtkWidget *parent, const UpdateReleaseInfo &release,
                                          const std::string &file_path,
                                          const UpdateVerificationResult &ver_result) {
    KiteInstallKind kind = kite_detect_current_install_kind();
    const char *kind_label = kite_tr(kite_install_kind_name(kind));
    std::string guidance = kite_update_install_guidance(kind, release);

    GtkMessageType msg_type = ver_result.verified ? GTK_MESSAGE_INFO : GTK_MESSAGE_WARNING;
    std::string heading = ver_result.verified
                              ? std::string(kite_tr("Update package verified")) + ": " + release.version
                              : std::string(kite_tr("Update verification failed"));
    std::string details;
    if (ver_result.verified) {
        details = std::string(kite_tr("Current version")) + ": " + KITE_VERSION + "\n" +
                  kite_tr("Install type") + ": " + kind_label + "\n" +
                  kite_tr("Latest version") + ": " + release.version + "\n" +
                  "SHA-256: " + ver_result.matched_sha256_hex + "\n" +
                  kite_tr("Verified file") + ":\n" + file_path + "\n\n" +
                  kite_tr("Install guidance") + ":\n" + guidance;
    } else {
        details = std::string(kite_tr("Current version")) + ": " + KITE_VERSION + "\n" +
                  kite_tr("Install type") + ": " + kind_label + "\n" +
                  kite_tr("Latest version") + ": " + release.version + "\n\n" +
                  kite_tr("Verification error") + ": " + ver_result.error + "\n" +
                  kite_tr("Any unverified file was deleted.") + "\n\n" +
                  kite_tr("Install guidance") + ":\n" + guidance;
    }

    GtkWidget *dialog = gtk_message_dialog_new(
        parent ? GTK_WINDOW(parent) : nullptr, GTK_DIALOG_DESTROY_WITH_PARENT, msg_type,
        GTK_BUTTONS_CLOSE, "%s", heading.c_str());
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", details.c_str());
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

static void on_update_artifact_download_done(GObject *source, GAsyncResult *res, gpointer user_data) {
    auto *ctx = static_cast<UpdateCheckContext *>(user_data);
    g_autoptr(GError) error = nullptr;
    GBytes *body = soup_session_send_and_read_finish(SOUP_SESSION(source), res, &error);
    guint status = ctx->message ? soup_message_get_status(ctx->message) : 0;

    if (ctx->window && owner_of(ctx->window)) {
        WindowScope scope(ctx->window);
        UpdateVerificationResult result;
        if (!body || error || status < 200 || status >= 300) {
            result.error = error ? error->message : (status ? soup_status_get_phrase(status) : "network error");
        } else {
            gsize len = 0;
            const char *raw = static_cast<const char *>(g_bytes_get_data(body, &len));
            g_autoptr(GError) io_err = nullptr;
            if (!g_file_set_contents(ctx->download_path.c_str(), raw ? raw : "", static_cast<gssize>(len), &io_err)) {
                result.error = io_err ? io_err->message : "Could not write downloaded update file.";
            } else {
                result = kite_verify_update_artifact_file(ctx->download_path, ctx->artifact_filename,
                                                          ctx->sha256sums_bytes, ctx->sig_bytes);
            }
        }
        show_verified_download_dialog(ctx->window, ctx->release, ctx->download_path, result);
    }

    if (body)
        g_bytes_unref(body);
    destroy_update_ctx(ctx);
}

static void start_verified_artifact_download(GtkWidget *parent, const VerifiedUpdatePayload &payload) {
    if (!parent || !owner_of(parent) || !kite_is_secure_update_url(payload.artifact_url))
        return;

    const gchar *dl_dir = settings_download_directory();
    std::string base_dir = (dl_dir && *dl_dir) ? std::string(dl_dir) : std::string(g_get_tmp_dir());
    g_mkdir_with_parents(base_dir.c_str(), 0700);
    g_autofree gchar *dest_path = g_build_filename(base_dir.c_str(), payload.artifact_filename.c_str(), nullptr);

    auto *ctx = new UpdateCheckContext;
    ctx->window = GTK_WIDGET(g_object_ref(parent));
    ctx->session = soup_session_new();
    soup_session_set_timeout(ctx->session, 60);
    soup_session_set_user_agent(ctx->session, "KiteBrowser/" KITE_VERSION);
    ctx->release = payload.release;
    ctx->sha256sums_bytes = payload.sha256sums_bytes;
    ctx->sig_bytes = payload.sig_bytes;
    ctx->artifact_url = payload.artifact_url;
    ctx->artifact_filename = payload.artifact_filename;
    ctx->matched_sha256_hex = payload.matched_sha256_hex;
    ctx->download_path = dest_path ? dest_path : "";
    ctx->message = soup_message_new("GET", payload.artifact_url.c_str());
    soup_session_send_and_read_async(ctx->session, ctx->message, G_PRIORITY_DEFAULT, nullptr,
                                     on_update_artifact_download_done, ctx);
}

static void show_update_result_dialog(GtkWidget *parent, const UpdateReleaseInfo *release, const char *err_msg,
                                      bool verified, const std::string &verify_error,
                                      const std::string &matched_sha256_hex,
                                      const std::string &sha256sums_bytes,
                                      const std::string &sig_bytes) {
    KiteInstallKind kind = kite_detect_current_install_kind();
    const char *kind_label = kite_tr(kite_install_kind_name(kind));
    std::string heading;
    std::string details;
    std::string page_url = KITE_RELEASES_PAGE_URL;
    GtkMessageType msg_type = GTK_MESSAGE_INFO;
    bool offer_releases_page = true;
    bool offer_download_verify = false;
    VerifiedUpdatePayload payload;

    if (err_msg || !release || !release->valid) {
        heading = kite_tr("Could not check for updates");
        details = std::string(kite_tr("Current version")) + ": " + KITE_VERSION + "\n" +
                  kite_tr("Install type") + ": " + kind_label + "\n\n" +
                  kite_tr("Check releases manually at:") + "\n" + KITE_RELEASES_PAGE_URL;
        if (err_msg && *err_msg)
            details += std::string("\n(") + err_msg + ")";
    } else if (kite_is_update_available(KITE_VERSION, *release)) {
        std::string guidance = kite_update_install_guidance(kind, *release);
        if (!verified) {
            msg_type = GTK_MESSAGE_WARNING;
            offer_releases_page = false;
            heading = kite_tr("Update verification failed");
            details = std::string(kite_tr("Current version")) + ": " + KITE_VERSION + "\n" +
                      kite_tr("Install type") + ": " + kind_label + "\n" +
                      kite_tr("Latest version") + ": " + release->version + "\n\n" +
                      kite_tr("Verification error") + ": " +
                      (verify_error.empty() ? std::string("Release signature could not be verified.") : verify_error) +
                      "\n" + kite_tr("Download and installation blocked for unverified release.") + "\n\n" +
                      kite_tr("Install guidance") + ":\n" + guidance;
        } else {
            heading = std::string(kite_tr("Update available (verified)")) + ": " + release->version;
            if (!release->release_url.empty())
                page_url = release->release_url;
            std::string dl_url = kite_update_download_url(*release, kind);
            std::string artifact_name = kite_update_asset_filename(dl_url);
            if (kind != KiteInstallKind::Source && !dl_url.empty() && dl_url != release->release_url &&
                !artifact_name.empty()) {
                offer_download_verify = true;
                payload.release = *release;
                payload.sha256sums_bytes = sha256sums_bytes;
                payload.sig_bytes = sig_bytes;
                payload.artifact_url = dl_url;
                payload.artifact_filename = artifact_name;
                payload.matched_sha256_hex = matched_sha256_hex;
            }
            details = std::string(kite_tr("Current version")) + ": " + KITE_VERSION + "\n" +
                      kite_tr("Install type") + ": " + kind_label + "\n" +
                      kite_tr("Latest version") + ": " + release->version + "\n" +
                      kite_tr("Ed25519 signature on SHA256SUMS verified.");
            if (!matched_sha256_hex.empty())
                details += "\nSHA-256 (" + artifact_name + "): " + matched_sha256_hex;
            if (!dl_url.empty())
                details += "\n\n" + std::string(kite_tr("Download")) + ":\n" + dl_url;
            details += "\n\n" + std::string(kite_tr("Install guidance")) + ":\n" + guidance;
        }
    } else {
        heading = kite_tr("Kite Browser is up to date");
        if (!release->release_url.empty())
            page_url = release->release_url;
        details = std::string(kite_tr("Current version")) + ": " + KITE_VERSION + "\n" +
                  kite_tr("Install type") + ": " + kind_label + "\n" +
                  kite_tr("Latest version") + ": " + release->version;
    }

    GtkWidget *dialog = gtk_message_dialog_new(
        parent ? GTK_WINDOW(parent) : nullptr, GTK_DIALOG_DESTROY_WITH_PARENT, msg_type,
        GTK_BUTTONS_NONE, "%s", heading.c_str());
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", details.c_str());
    if (offer_download_verify) {
        gtk_dialog_add_button(GTK_DIALOG(dialog), kite_tr("Download & verify"), GTK_RESPONSE_ACCEPT);
        auto *stored = new VerifiedUpdatePayload(std::move(payload));
        g_object_set_data_full(G_OBJECT(dialog), "kite-update-payload", stored,
                               [](gpointer p) { delete static_cast<VerifiedUpdatePayload *>(p); });
    }
    if (offer_releases_page) {
        gtk_dialog_add_button(GTK_DIALOG(dialog), kite_tr("Open releases page"), GTK_RESPONSE_APPLY);
        g_object_set_data_full(G_OBJECT(dialog), "kite-update-url", g_strdup(page_url.c_str()), g_free);
    }
    gtk_dialog_add_button(GTK_DIALOG(dialog), kite_tr("Close"), GTK_RESPONSE_CLOSE);
    if (parent)
        g_object_set_data_full(G_OBJECT(dialog), "kite-parent-window", g_object_ref(parent), g_object_unref);

    g_signal_connect(dialog, "response", G_CALLBACK(+[](GtkDialog *dlg, gint resp, gpointer) {
        if (resp == GTK_RESPONSE_ACCEPT) {
            auto *stored = static_cast<VerifiedUpdatePayload *>(
                g_object_get_data(G_OBJECT(dlg), "kite-update-payload"));
            auto *parent_win = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(dlg), "kite-parent-window"));
            if (stored)
                start_verified_artifact_download(parent_win, *stored);
        } else if (resp == GTK_RESPONSE_APPLY) {
            const char *url = static_cast<const char *>(g_object_get_data(G_OBJECT(dlg), "kite-update-url"));
            if (url && *url)
                create_new_tab(url);
        }
        gtk_widget_destroy(GTK_WIDGET(dlg));
    }), nullptr);
    gtk_widget_show(dialog);
}

static void on_update_sig_done(GObject *source, GAsyncResult *res, gpointer user_data) {
    auto *ctx = static_cast<UpdateCheckContext *>(user_data);
    g_autoptr(GError) error = nullptr;
    GBytes *body = soup_session_send_and_read_finish(SOUP_SESSION(source), res, &error);
    guint status = ctx->message ? soup_message_get_status(ctx->message) : 0;

    if (ctx->window && owner_of(ctx->window)) {
        WindowScope scope(ctx->window);
        if (!body || error || status < 200 || status >= 300) {
            std::string err = error ? error->message : (status ? soup_status_get_phrase(status) : "network error");
            show_update_result_dialog(ctx->window, &ctx->release, nullptr, false,
                                      "Could not download SHA256SUMS signature: " + err);
        } else {
            gsize len = 0;
            const char *raw = static_cast<const char *>(g_bytes_get_data(body, &len));
            ctx->sig_bytes.assign(raw ? raw : "", len);

            std::string verify_err;
            std::vector<Sha256SumEntry> entries;
            if (!kite_verify_sha256sums_signature(ctx->sha256sums_bytes, ctx->sig_bytes, &verify_err) ||
                !kite_parse_sha256sums(ctx->sha256sums_bytes, &entries, &verify_err)) {
                show_update_result_dialog(ctx->window, &ctx->release, nullptr, false, verify_err);
            } else {
                KiteInstallKind kind = kite_detect_current_install_kind();
                std::string dl_url = kite_update_download_url(ctx->release, kind);
                std::string matched_sha256;
                bool asset_ok = true;
                if (kind != KiteInstallKind::Source && !dl_url.empty() && dl_url != ctx->release.release_url) {
                    std::string artifact_file = kite_update_asset_filename(dl_url);
                    for (const auto &entry : entries) {
                        if (entry.filename == artifact_file) {
                            matched_sha256 = entry.sha256_hex;
                            break;
                        }
                    }
                    if (matched_sha256.empty()) {
                        asset_ok = false;
                        verify_err = "Package asset '" + artifact_file + "' is missing from signed SHA256SUMS.";
                    }
                }
                if (!asset_ok) {
                    show_update_result_dialog(ctx->window, &ctx->release, nullptr, false, verify_err);
                } else {
                    show_update_result_dialog(ctx->window, &ctx->release, nullptr, true, "", matched_sha256,
                                              ctx->sha256sums_bytes, ctx->sig_bytes);
                }
            }
        }
    }

    if (body)
        g_bytes_unref(body);
    destroy_update_ctx(ctx);
}

static void on_update_sha256_done(GObject *source, GAsyncResult *res, gpointer user_data) {
    auto *ctx = static_cast<UpdateCheckContext *>(user_data);
    g_autoptr(GError) error = nullptr;
    GBytes *body = soup_session_send_and_read_finish(SOUP_SESSION(source), res, &error);
    guint status = ctx->message ? soup_message_get_status(ctx->message) : 0;

    if (!ctx->window || !owner_of(ctx->window)) {
        if (body)
            g_bytes_unref(body);
        destroy_update_ctx(ctx);
        return;
    }

    WindowScope scope(ctx->window);
    if (!body || error || status < 200 || status >= 300) {
        std::string err = error ? error->message : (status ? soup_status_get_phrase(status) : "network error");
        show_update_result_dialog(ctx->window, &ctx->release, nullptr, false,
                                  "Could not download SHA256SUMS: " + err);
        if (body)
            g_bytes_unref(body);
        destroy_update_ctx(ctx);
        return;
    }

    gsize len = 0;
    const char *raw = static_cast<const char *>(g_bytes_get_data(body, &len));
    ctx->sha256sums_bytes.assign(raw ? raw : "", len);
    g_bytes_unref(body);

    if (ctx->message) {
        g_object_unref(ctx->message);
        ctx->message = nullptr;
    }
    if (!kite_is_secure_update_url(ctx->release.sha256_sig_url)) {
        show_update_result_dialog(ctx->window, &ctx->release, nullptr, false,
                                  "Insecure SHA256SUMS signature URL rejected.");
        destroy_update_ctx(ctx);
        return;
    }
    ctx->message = soup_message_new("GET", ctx->release.sha256_sig_url.c_str());
    soup_session_send_and_read_async(ctx->session, ctx->message, G_PRIORITY_DEFAULT, nullptr, on_update_sig_done, ctx);
}

static void on_update_check_done(GObject *source, GAsyncResult *res, gpointer user_data) {
    auto *ctx = static_cast<UpdateCheckContext *>(user_data);
    g_autoptr(GError) error = nullptr;
    GBytes *body = soup_session_send_and_read_finish(SOUP_SESSION(source), res, &error);
    guint status = ctx->message ? soup_message_get_status(ctx->message) : 0;

    if (!ctx->window || !owner_of(ctx->window)) {
        if (body)
            g_bytes_unref(body);
        destroy_update_ctx(ctx);
        return;
    }

    WindowScope scope(ctx->window);
    if (!body || error || status < 200 || status >= 300) {
        const char *msg = error ? error->message : (status ? soup_status_get_phrase(status) : "network error");
        show_update_result_dialog(ctx->window, nullptr, msg);
        if (body)
            g_bytes_unref(body);
        destroy_update_ctx(ctx);
        return;
    }

    gsize len = 0;
    const char *raw = static_cast<const char *>(g_bytes_get_data(body, &len));
    ctx->release = kite_parse_release_json(std::string(raw ? raw : "", len));
    g_bytes_unref(body);

    if (!ctx->release.valid) {
        show_update_result_dialog(ctx->window, &ctx->release, "invalid JSON");
        destroy_update_ctx(ctx);
        return;
    }

    if (!kite_is_update_available(KITE_VERSION, ctx->release)) {
        show_update_result_dialog(ctx->window, &ctx->release, nullptr);
        destroy_update_ctx(ctx);
        return;
    }

    if (ctx->release.sha256_url.empty() || ctx->release.sha256_sig_url.empty()) {
        show_update_result_dialog(ctx->window, &ctx->release, nullptr, false,
                                  "Release is missing SHA256SUMS or its Ed25519 signature asset.");
        destroy_update_ctx(ctx);
        return;
    }

    if (ctx->message) {
        g_object_unref(ctx->message);
        ctx->message = nullptr;
    }
    if (!kite_is_secure_update_url(ctx->release.sha256_url)) {
        show_update_result_dialog(ctx->window, &ctx->release, nullptr, false,
                                  "Insecure SHA256SUMS URL rejected.");
        destroy_update_ctx(ctx);
        return;
    }
    ctx->message = soup_message_new("GET", ctx->release.sha256_url.c_str());
    soup_session_send_and_read_async(ctx->session, ctx->message, G_PRIORITY_DEFAULT, nullptr, on_update_sha256_done,
                                     ctx);
}

static void check_for_updates_dialog() {
    if (!browser().main_window)
        return;
    const char *env_url = g_getenv("KITE_UPDATE_URL");
    const char *api_url = (env_url && *env_url) ? env_url : KITE_RELEASE_API_URL;
    if (!kite_is_secure_update_url(api_url)) {
        show_update_result_dialog(browser().main_window, nullptr,
                                  "Insecure update URL rejected (HTTPS required).");
        return;
    }

    auto *ctx = new UpdateCheckContext;
    ctx->window = GTK_WIDGET(g_object_ref(browser().main_window));
    ctx->session = soup_session_new();
    soup_session_set_timeout(ctx->session, 10);
    soup_session_set_user_agent(ctx->session, "KiteBrowser/" KITE_VERSION);
    ctx->message = soup_message_new("GET", api_url);
    soup_message_headers_append(soup_message_get_request_headers(ctx->message), "Accept", "application/vnd.github+json");
    soup_session_send_and_read_async(ctx->session, ctx->message, G_PRIORITY_DEFAULT, nullptr, on_update_check_done, ctx);
}

static void build_window(const gchar *startup_url, const SavedTabGroup *restore, WebKitWebView *moving) {
    if (windows.empty()) {
        keymap.clear();
        for (auto &shortcut : shortcuts)
            bind_keys(keymap, shortcut, input_binding("shortcuts", shortcut.name, shortcut.defaults).c_str());
    }
    if (moving)
        expand_group(moving);
    auto *source = moving ? notebook_for_webview(moving) : nullptr;
    auto *state = new BrowserState;
    state->main_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    windows.push_back(state);
    active_window = state;
    WindowScope scope(state->main_window);
    g_object_set_data_full(G_OBJECT(state->main_window), "kite-window-state", state,
                           [](gpointer data) { delete static_cast<BrowserState *>(data); });
    g_signal_connect(state->main_window, "focus-in-event", G_CALLBACK(+[](GtkWidget *widget, GdkEvent *, gpointer) {
        active_window = owner_of(widget);
        return FALSE;
    }), nullptr);
    // Keep the WM_CLASS in sync with StartupWMClass in kite.desktop.
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_window_set_wmclass(GTK_WINDOW(browser().main_window), "kite", "Kite");
    G_GNUC_END_IGNORE_DEPRECATIONS
    setup_kite_window_icon(GTK_WINDOW(browser().main_window));
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().main_window), "kite-window");
    if (settings_dark_mode())
        gtk_style_context_add_class(gtk_widget_get_style_context(browser().main_window), "kite-dark");
    g_signal_connect(browser().main_window, "key-press-event", G_CALLBACK(on_key_press), NULL);
    g_signal_connect(browser().main_window, "delete-event", G_CALLBACK(on_window_delete), NULL);

    gtk_window_set_default_size(GTK_WINDOW(browser().main_window), 1200, 800);
    gtk_window_set_title(GTK_WINDOW(browser().main_window), kite_tr("Kite Browser"));
    g_signal_connect(browser().main_window, "destroy", G_CALLBACK(on_window_destroy), NULL);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(browser().main_window), vbox);

    GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    browser().toolbar = toolbar;
    gtk_style_context_add_class(gtk_widget_get_style_context(toolbar), "kite-toolbar");
    gtk_box_pack_start(GTK_BOX(vbox), toolbar, FALSE, FALSE, 0);

    browser().btn_back = gtk_button_new_from_icon_name("go-previous-symbolic", GTK_ICON_SIZE_BUTTON);
    browser().btn_forward = gtk_button_new_from_icon_name("go-next-symbolic", GTK_ICON_SIZE_BUTTON);
    browser().btn_reload = gtk_button_new_from_icon_name("view-refresh-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_always_show_image(GTK_BUTTON(browser().btn_reload), TRUE);
    GtkWidget *btn_home = gtk_button_new_from_icon_name("go-home-symbolic", GTK_ICON_SIZE_BUTTON);
    GtkWidget *btn_new_tab = gtk_button_new_from_icon_name("list-add-symbolic", GTK_ICON_SIZE_BUTTON);
    browser().btn_split = gtk_toggle_button_new();
    gtk_button_set_image(GTK_BUTTON(browser().btn_split),
                         gtk_image_new_from_icon_name("view-dual-symbolic", GTK_ICON_SIZE_BUTTON));
    browser().btn_ai = gtk_toggle_button_new();
    gtk_button_set_image(GTK_BUTTON(browser().btn_ai),
                         gtk_image_new_from_icon_name("chat-message-new-symbolic", GTK_ICON_SIZE_BUTTON));
    browser().btn_reader = gtk_button_new_from_icon_name("format-text-rich-symbolic", GTK_ICON_SIZE_BUTTON);
    browser().btn_extensions =
        gtk_button_new_from_icon_name("applications-other-symbolic", GTK_ICON_SIZE_BUTTON);
    GtkWidget *btn_palette = gtk_button_new_from_icon_name("system-search-symbolic", GTK_ICON_SIZE_BUTTON);

    GtkWidget *btn_profile = gtk_button_new();
    GtkWidget *profile_avatar = gtk_label_new(profile_avatar_text(profile_current_name()).c_str());
    gtk_style_context_add_class(gtk_widget_get_style_context(profile_avatar), "profile-avatar");
    gtk_style_context_add_class(gtk_widget_get_style_context(profile_avatar),
                                avatar_color_class(profile_current_id()).c_str());
    gtk_container_add(GTK_CONTAINER(btn_profile), profile_avatar);

    browser().btn_tools = gtk_menu_button_new();
    gtk_button_set_image(GTK_BUTTON(browser().btn_tools),
                         gtk_image_new_from_icon_name("open-menu-symbolic", GTK_ICON_SIZE_BUTTON));
    GtkWidget *tools_menu = gtk_menu_new();
    GtkWidget *shot_visible = gtk_menu_item_new_with_label(kite_tr("Screenshot visible area"));
    GtkWidget *shot_full = gtk_menu_item_new_with_label(kite_tr("Screenshot full page"));
    GtkWidget *print_item = gtk_menu_item_new_with_label(kite_tr("Print…"));
    GtkWidget *pdf_item = gtk_menu_item_new_with_label(kite_tr("Save as PDF…"));
    g_signal_connect(shot_visible, "activate", G_CALLBACK(on_screenshot_visible), nullptr);
    g_signal_connect(shot_full, "activate", G_CALLBACK(on_screenshot_full), nullptr);
    g_signal_connect(print_item, "activate", G_CALLBACK(on_print_menu), nullptr);
    g_signal_connect_swapped(pdf_item, "activate", G_CALLBACK(save_active_page_as_pdf), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), shot_visible);
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), shot_full);
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), print_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), pdf_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), gtk_separator_menu_item_new());
    auto add_tool = [&](const char *label, void (*action)()) {
        auto *item = gtk_menu_item_new_with_label(label);
        g_signal_connect_swapped(item, "activate", G_CALLBACK(action), nullptr);
        gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), item);
    };
    add_tool(kite_tr("New window"), [] { create_browser_window(); });
    add_tool(kite_tr("Tab overview (Ctrl+Shift+A)"), show_tab_overview);
    add_tool(kite_tr("Duplicate tab"), [] { if (auto *v = get_active_webview()) tab_duplicate(v); });
    add_tool(kite_tr("Restore closed window"), reopen_last_closed_window);
    add_tool(kite_tr("New container tab"), [] { create_container_tab(KITE_NEWTAB_URL); focus_url_bar(); });
    if (!profile_is_guest()) {
        add_tool(kite_tr("Back up profile…"), [] { profile_archive_dialog(false); });
        add_tool(kite_tr("Restore profile…"), [] { profile_archive_dialog(true); });
    }
    add_tool(kite_tr("Install as web app"), install_web_app);
    add_tool(kite_tr("Shortcuts and gestures…"), edit_shortcuts);
    add_tool(kite_tr("Toggle bookmark bar"), toggle_bookmark_bar);
    add_tool(kite_tr("Save to reading list…"), edit_reading_item);
    add_tool(kite_tr("Reading list"), [] {
        if (webview_is_incognito(get_active_webview()))
            create_incognito_tab(KITE_READING_URL);
        else
            create_new_tab(KITE_READING_URL);
    });
    add_tool(kite_tr("Site login (Fill / Save)…"), manage_password);
    add_tool(kite_tr("Password Manager…"), [] { open_password_manager(nullptr); });
    add_tool(kite_tr("Downloads (Ctrl+J)"), [] { create_new_tab(KITE_DOWNLOADS_URL); });
    add_tool(kite_tr("Feature tour & shortcuts"), [] { create_new_tab(KITE_WELCOME_URL); });
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), gtk_separator_menu_item_new());
    add_tool(kite_tr("Check for updates…"), check_for_updates_dialog);
    gtk_widget_show_all(tools_menu);
    gtk_menu_button_set_popup(GTK_MENU_BUTTON(browser().btn_tools), tools_menu);

    browser().btn_bookmark = gtk_toggle_button_new();
    gtk_button_set_image(GTK_BUTTON(browser().btn_bookmark),
                         gtk_image_new_from_icon_name("non-starred-symbolic", GTK_ICON_SIZE_BUTTON));
    browser().btn_dark = gtk_toggle_button_new();
    gtk_button_set_image(GTK_BUTTON(browser().btn_dark),
                         gtk_image_new_from_icon_name("weather-clear-night-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(browser().btn_dark), settings_dark_mode());

    g_autofree gchar *profile_tip = g_strdup_printf(kite_tr("Profiles — %s"), profile_current_name());
    gtk_widget_set_tooltip_text(browser().btn_back, kite_tr("Back"));
    gtk_widget_set_tooltip_text(browser().btn_forward, kite_tr("Forward"));
    gtk_widget_set_tooltip_text(browser().btn_reload, kite_tr("Reload"));
    gtk_widget_set_tooltip_text(btn_home, kite_tr("Home"));
    gtk_widget_set_tooltip_text(btn_new_tab, kite_tr("New tab (Ctrl+T)"));
    gtk_widget_set_tooltip_text(browser().btn_split, kite_tr("Split view (Ctrl+\\)"));
    gtk_widget_set_tooltip_text(browser().btn_ai, kite_tr("Open AI sidebar (Ctrl+Shift+L)"));
    gtk_widget_set_tooltip_text(browser().btn_reader, kite_tr("Toggle Reader Mode (F8)"));
    gtk_widget_set_tooltip_text(browser().btn_extensions, kite_tr("Extensions"));
    gtk_widget_set_tooltip_text(btn_palette, kite_tr("Search tabs and commands (Ctrl+K)"));
    gtk_widget_set_tooltip_text(btn_profile, profile_tip);
    gtk_widget_set_tooltip_text(browser().btn_tools, kite_tr("Browser tools"));
    gtk_widget_set_tooltip_text(browser().btn_bookmark, kite_tr("Bookmark this page (Ctrl+D)"));
    gtk_widget_set_tooltip_text(browser().btn_dark, kite_tr("Toggle Dark Mode (F9 / Ctrl+Shift+D)"));

    set_widget_a11y(browser().btn_back, kite_tr("Back"), kite_tr("Go back one page"));
    set_widget_a11y(browser().btn_forward, kite_tr("Forward"), kite_tr("Go forward one page"));
    set_widget_a11y(browser().btn_reload, kite_tr("Reload"), kite_tr("Reload current page"));
    set_widget_a11y(btn_home, kite_tr("Home"), kite_tr("Open home page"));
    set_widget_a11y(btn_new_tab, kite_tr("New tab"), kite_tr("Open a new tab (Ctrl+T)"));
    set_widget_a11y(browser().btn_split, kite_tr("Split view"), kite_tr("Split view (Ctrl+\\)"));
    set_widget_a11y(browser().btn_ai, kite_tr("AI sidebar"), kite_tr("Open AI sidebar (Ctrl+Shift+L)"));
    set_widget_a11y(browser().btn_reader, kite_tr("Reader mode"), kite_tr("Toggle Reader Mode (F8)"));
    set_widget_a11y(browser().btn_extensions, kite_tr("Extensions"), kite_tr("Manage browser extensions"));
    set_widget_a11y(btn_palette, kite_tr("Command palette"), kite_tr("Search tabs and commands (Ctrl+K)"));
    set_widget_a11y(btn_profile, kite_tr("Profiles"), profile_tip);
    set_widget_a11y(browser().btn_tools, kite_tr("Browser tools"), kite_tr("Open browser tools menu"));
    set_widget_a11y(browser().btn_bookmark, kite_tr("Bookmark"), kite_tr("Bookmark this page (Ctrl+D)"));
    set_widget_a11y(browser().btn_dark, kite_tr("Dark mode"), kite_tr("Toggle Dark Mode (F9 / Ctrl+Shift+D)"));

    g_signal_connect(browser().btn_back, "clicked", G_CALLBACK(on_back_clicked), NULL);
    g_signal_connect(browser().btn_forward, "clicked", G_CALLBACK(on_forward_clicked), NULL);
    g_signal_connect(browser().btn_reload, "clicked", G_CALLBACK(on_reload_clicked), NULL);
    g_signal_connect(btn_home, "clicked", G_CALLBACK(on_home_clicked), NULL);
    g_signal_connect(btn_new_tab, "clicked", G_CALLBACK(on_new_tab_clicked), NULL);
    g_signal_connect(browser().btn_split, "toggled", G_CALLBACK(on_split_toggled), NULL);
    g_signal_connect(browser().btn_ai, "toggled", G_CALLBACK(on_ai_toggled), NULL);
    g_signal_connect(browser().btn_reader, "clicked", G_CALLBACK(on_reader_clicked), NULL);
    g_signal_connect(browser().btn_extensions, "clicked", G_CALLBACK(on_extensions_clicked), NULL);
    g_signal_connect(btn_palette, "clicked", G_CALLBACK(on_palette_clicked), NULL);
    g_signal_connect(btn_profile, "clicked", G_CALLBACK(on_profile_clicked), NULL);
    g_signal_connect(browser().btn_bookmark, "toggled", G_CALLBACK(on_bookmark_toggled), NULL);
    g_signal_connect(browser().btn_dark, "toggled", G_CALLBACK(on_dark_mode_toggled), NULL);

    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_back, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_forward, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_reload, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), btn_home, FALSE, FALSE, 0);
    browser().url_entry = gtk_entry_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().url_entry), "kite-omnibox");
    refresh_search_placeholder();
    gtk_box_pack_start(GTK_BOX(toolbar), browser().url_entry, TRUE, TRUE, 2);
    g_signal_connect(browser().url_entry, "activate", G_CALLBACK(on_url_activate), NULL);
    g_signal_connect(browser().url_entry, "changed", G_CALLBACK(on_url_entry_changed), NULL);
    g_signal_connect(browser().url_entry, "icon-release",
                     G_CALLBACK(+[](GtkEntry *entry, GtkEntryIconPosition position, GdkEvent *, gpointer) {
                         if (position == GTK_ENTRY_ICON_SECONDARY)
                             gtk_widget_activate(GTK_WIDGET(entry));
                     }), nullptr);
    setup_omnibox_completion();
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_reader, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_bookmark, FALSE, FALSE, 0);

    // Zoom-level badge with quick controls (- / 100% / +)
    browser().btn_zoom = gtk_menu_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().btn_zoom), "kite-zoom-btn");
    browser().zoom_label = gtk_label_new("100%");
    gtk_container_add(GTK_CONTAINER(browser().btn_zoom), browser().zoom_label);
    gtk_widget_set_tooltip_text(browser().btn_zoom, kite_tr("Zoom level (Ctrl+ / Ctrl- / Ctrl+0)"));
    GtkWidget *zoom_pop = gtk_popover_new(browser().btn_zoom);
    GtkWidget *zoom_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(zoom_box), 6);
    GtkWidget *z_out = gtk_button_new_with_label("−");
    GtkWidget *z_reset = gtk_button_new_with_label("100%");
    GtkWidget *z_in = gtk_button_new_with_label("+");
    g_signal_connect(z_out, "clicked", G_CALLBACK(+[](GtkButton *, gpointer) {
        if (auto *v = get_active_webview())
            set_active_zoom(webkit_web_view_get_zoom_level(v) - 0.1);
    }), nullptr);
    g_signal_connect(z_reset, "clicked", G_CALLBACK(+[](GtkButton *, gpointer) { set_active_zoom(1.0); }), nullptr);
    g_signal_connect(z_in, "clicked", G_CALLBACK(+[](GtkButton *, gpointer) {
        if (auto *v = get_active_webview())
            set_active_zoom(webkit_web_view_get_zoom_level(v) + 0.1);
    }), nullptr);
    gtk_box_pack_start(GTK_BOX(zoom_box), z_out, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(zoom_box), z_reset, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(zoom_box), z_in, FALSE, FALSE, 0);
    gtk_widget_show_all(zoom_box);
    gtk_container_add(GTK_CONTAINER(zoom_pop), zoom_box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(browser().btn_zoom), zoom_pop);
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_zoom, FALSE, FALSE, 0);

    GtkWidget *btn_privacy = create_privacy_button();
    if (btn_privacy) {
        set_widget_a11y(btn_privacy, kite_tr("Privacy controls"), kite_tr("Privacy and ad-blocking controls"));
        gtk_box_pack_start(GTK_BOX(toolbar), btn_privacy, FALSE, FALSE, 0);
    }

    gtk_box_pack_start(GTK_BOX(toolbar), gtk_separator_new(GTK_ORIENTATION_VERTICAL), FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_ai, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_split, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_extensions, FALSE, FALSE, 0);
    browser().btn_downloads = create_downloads_button();
    if (browser().btn_downloads) {
        set_widget_a11y(browser().btn_downloads, kite_tr("Downloads"), kite_tr("View active and completed downloads"));
        gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_downloads, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_tools, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), browser().btn_dark, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(toolbar), btn_profile, FALSE, FALSE, 0);

    browser().bookmark_scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(browser().bookmark_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    browser().bookmark_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().bookmark_bar), "kite-toolbar");
    gtk_container_add(GTK_CONTAINER(browser().bookmark_scroll), browser().bookmark_bar);
    gtk_box_pack_start(GTK_BOX(vbox), browser().bookmark_scroll, FALSE, FALSE, 0);
    browser().search_notice = gtk_info_bar_new();
    gtk_info_bar_set_message_type(GTK_INFO_BAR(browser().search_notice), GTK_MESSAGE_WARNING);
    GtkWidget *notice_content = gtk_info_bar_get_content_area(GTK_INFO_BAR(browser().search_notice));
    GtkWidget *notice_label = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(notice_label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(notice_label), 0.0);
    gtk_container_add(GTK_CONTAINER(notice_content), notice_label);
    gtk_info_bar_add_button(GTK_INFO_BAR(browser().search_notice), kite_tr("Retry Google"), GTK_RESPONSE_APPLY);
    gtk_info_bar_add_button(GTK_INFO_BAR(browser().search_notice), kite_tr("Always use DuckDuckGo"), GTK_RESPONSE_YES);
    gtk_info_bar_add_button(GTK_INFO_BAR(browser().search_notice), kite_tr("Dismiss"), GTK_RESPONSE_CLOSE);
    g_signal_connect(browser().search_notice, "response", G_CALLBACK(on_search_notice_response), NULL);
    gtk_box_pack_start(GTK_BOX(vbox), browser().search_notice, FALSE, FALSE, 0);

    browser().progress_bar = gtk_progress_bar_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().progress_bar), "kite-progress");
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(browser().progress_bar), FALSE);
    gtk_widget_set_size_request(browser().progress_bar, -1, 3);
    set_widget_a11y(browser().progress_bar, kite_tr("Page load progress"), kite_tr("Indicates loading progress for the active tab"));
    gtk_box_pack_start(GTK_BOX(vbox), browser().progress_bar, FALSE, FALSE, 0);

    ai_chat_init();

    GtkWidget *content_overlay = gtk_overlay_new();
    browser().ai_pane = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().ai_pane), "kite-split-pane");
    gtk_paned_set_wide_handle(GTK_PANED(browser().ai_pane), FALSE);
    gtk_container_add(GTK_CONTAINER(content_overlay), browser().ai_pane);

    browser().link_preview = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().link_preview), "kite-link-preview");
    gtk_label_set_ellipsize(GTK_LABEL(browser().link_preview), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(browser().link_preview), 72);
    gtk_widget_set_halign(browser().link_preview, GTK_ALIGN_START);
    gtk_widget_set_valign(browser().link_preview, GTK_ALIGN_END);
    gtk_widget_set_no_show_all(browser().link_preview, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(content_overlay), browser().link_preview);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(content_overlay), browser().link_preview, TRUE);
    gtk_box_pack_start(GTK_BOX(vbox), content_overlay, TRUE, TRUE, 0);

    browser().split_pane = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().split_pane), "kite-split-pane");
    gtk_paned_set_wide_handle(GTK_PANED(browser().split_pane), FALSE);
    gtk_paned_pack1(GTK_PANED(browser().ai_pane), browser().split_pane, TRUE, FALSE);

    browser().ai_webview = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", app_webkit_context(),
                                                      "user-content-manager", adblock_content_manager(), NULL));
    g_object_set_data(G_OBJECT(browser().ai_webview), "is_incognito", GINT_TO_POINTER(0));
    g_object_set_data_full(G_OBJECT(browser().ai_webview), "kite_requested_url", g_strdup(KITE_AI_URL "?sidebar=1"),
                           g_free);
    WebKitSettings *ai_settings = webkit_web_view_get_settings(browser().ai_webview);
    webkit_settings_set_enable_smooth_scrolling(ai_settings, TRUE);
    webkit_web_view_set_settings(browser().ai_webview, ai_settings);
    browser().ai_sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request(browser().ai_sidebar, 300, -1);
    gtk_widget_set_no_show_all(browser().ai_sidebar, TRUE);
    gtk_box_pack_start(GTK_BOX(browser().ai_sidebar), GTK_WIDGET(browser().ai_webview), TRUE, TRUE, 0);
    gtk_paned_pack2(GTK_PANED(browser().ai_pane), browser().ai_sidebar, FALSE, FALSE);

    browser().notebook = gtk_notebook_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().notebook), "kite-notebook");
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(browser().notebook), TRUE);
    GtkWidget *tab_actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(tab_actions), "tab-actions");
    GtkWidget *btn_overview = gtk_button_new_from_icon_name("view-grid-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(btn_overview, kite_tr("Tab overview (Ctrl+Shift+A)"));
    set_widget_a11y(btn_overview, kite_tr("Tab overview"), kite_tr("Visual switcher with tab previews"));
    g_signal_connect(btn_overview, "clicked", G_CALLBACK(+[](GtkButton *, gpointer) { show_tab_overview(); }), nullptr);
    gtk_button_set_label(GTK_BUTTON(btn_palette), "Ctrl+K");
    gtk_button_set_always_show_image(GTK_BUTTON(btn_palette), TRUE);
    gtk_box_pack_start(GTK_BOX(tab_actions), btn_new_tab, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tab_actions), btn_overview, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tab_actions), btn_palette, FALSE, FALSE, 0);
    gtk_notebook_set_action_widget(GTK_NOTEBOOK(browser().notebook), tab_actions, GTK_PACK_END);
    gtk_widget_show_all(tab_actions);
    gtk_paned_pack1(GTK_PANED(browser().split_pane), browser().notebook, TRUE, FALSE);
    g_signal_connect(browser().notebook, "switch-page", G_CALLBACK(on_tab_switched), GINT_TO_POINTER(0));
    g_signal_connect(browser().notebook, "page-reordered", G_CALLBACK(on_page_reordered), NULL);
    tabs_install_notebook_context_menu(GTK_NOTEBOOK(browser().notebook));

    browser().split_notebook = gtk_notebook_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().split_notebook), "kite-notebook");
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().split_notebook), "kite-split-notebook");
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(browser().split_notebook), TRUE);
    gtk_widget_set_no_show_all(browser().split_notebook, TRUE);
    gtk_paned_pack2(GTK_PANED(browser().split_pane), browser().split_notebook, TRUE, FALSE);
    g_signal_connect(browser().split_notebook, "switch-page", G_CALLBACK(on_tab_switched),
                     GINT_TO_POINTER(1));
    g_signal_connect(browser().split_notebook, "page-reordered", G_CALLBACK(on_page_reordered), NULL);
    tabs_install_notebook_context_menu(GTK_NOTEBOOK(browser().split_notebook));

    GtkWidget *find_box = create_find_bar();
    set_widget_a11y(browser().find_entry, kite_tr("Find in page"), kite_tr("Search text on the current page"));
    gtk_box_pack_start(GTK_BOX(vbox), find_box, FALSE, FALSE, 2);

    browser().restoring_session = true;
    if (moving) {
        auto *old_window = gtk_widget_get_toplevel(GTK_WIDGET(source));
        move_notebook_page(source, GTK_NOTEBOOK(browser().notebook), moving, -1, true);
        {
            WindowScope old_scope(old_window);
            split_view_after_tab_removed(source);
            if (!get_active_webview())
                gtk_widget_destroy(old_window);
        }
        activate_webview(moving);
    } else if (restore) {
        open_tab_group(*restore);
    }
    if ((!moving && !restore) || startup_url) {
        std::string url = KITE_NEWTAB_URL;
        if (startup_url && *startup_url) {
            url = app_process ? startup_url : resolve_url_input(startup_url);
        } else if (!app_process && !profile_is_guest() && windows.size() == 1 && !settings_onboarding_completed()) {
            url = KITE_WELCOME_URL;
            settings_set_onboarding_completed(true);
            save_settings();
        }
        create_new_tab(url.c_str());
    }
    browser().restoring_session = false;
    tabs_start_sleep_timer();

    gtk_widget_show_all(browser().main_window);
    refresh_bookmark_bars();
    apply_window_appearance();
    gtk_widget_hide(browser().ai_sidebar);
    if (!split_view_active())
        gtk_widget_hide(browser().split_notebook);
    gtk_widget_hide(browser().find_box);
    gtk_widget_hide(browser().progress_bar);
    gtk_widget_hide(browser().search_notice);
    if (moving || (restore && !startup_url)) {
        if (auto *view = get_active_webview()) {
            tab_wake_if_suspended(view);
            gtk_widget_grab_focus(GTK_WIDGET(view));
        }
    } else {
        focus_url_bar();
    }
}

void create_browser_window(const gchar *startup_url) {
    bool first = windows.empty();
    restoring_windows = true;
    std::vector<SavedTabGroup> saved;
    bool interrupted = first && !profile_is_guest() && session_begin();
    if (first && !profile_is_guest() && (interrupted || settings_restore_session()))
        saved = session_load_windows();
    if (interrupted && !saved.empty()) {
        GtkWidget *dialog = gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
            GTK_BUTTONS_YES_NO, "%s", kite_tr("Kite didn't close cleanly. Restore previous session?"));
        if (gtk_dialog_run(GTK_DIALOG(dialog)) != GTK_RESPONSE_YES)
            saved.clear();
        gtk_widget_destroy(dialog);
    }
    if (saved.empty())
        build_window(startup_url, nullptr, nullptr);
    else
        for (auto &snapshot : saved)
            build_window(&snapshot == &saved.front() ? startup_url : nullptr, &snapshot, nullptr);
    restoring_windows = false;
    save_browser_session();
}

void move_tab_to_new_window(WebKitWebView *view) {
    WindowScope scope(GTK_WIDGET(view));
    if (!notebook_for_webview(view))
        return;
    restoring_windows = true;
    build_window(nullptr, nullptr, view);
    restoring_windows = false;
    save_browser_session();
}

void open_window_from_group(const SavedTabGroup &group) {
    if (group.tabs.urls.empty())
        return;
    restoring_windows = true;
    build_window(nullptr, &group, nullptr);
    restoring_windows = false;
    save_browser_session();
}

void create_app_window(const char *url) {
    app_process = true;
    build_window(url, nullptr, nullptr);
    browser().app_origin = url_origin(url);
    auto *view = get_active_webview();
    update_window_title(view);
    gtk_widget_grab_focus(GTK_WIDGET(view));
}
