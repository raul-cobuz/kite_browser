#include "page_tools.h"
#include "collections.h"
#include "tabs.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include "adblock.h"
#include "ai_chat.h"
#include "app_context.h"
#include "browser_window.h"
#include "dark_mode.h"
#include "downloads.h"
#include "errors.h"
#include "extensions.h"
#include "find_bar.h"
#include "history.h"
#include "i18n.h"
#include "kite_pages.h"
#include "permissions.h"
#include "privacy.h"
#include "session.h"
#include "settings.h"
#include "tab_sleep_logic.h"
#include "url_utils.h"

static WebKitWebContext *incognito_context = nullptr;
static const size_t max_closed_tabs = 10;
static int next_tab_id = 1;
static gboolean session_dirty = FALSE;
static guint session_save_timeout = 0;
static guint tab_sleep_timer_id = 0;
static std::unordered_map<WebKitWebView *, gint64> tab_last_active_us;

static gboolean on_session_save_timeout(gpointer user_data) {
    (void)user_data;
    session_save_timeout = 0;
    if (session_dirty)
        save_browser_session();
    return G_SOURCE_REMOVE;
}

// A page load changes the tab's URL, but rewriting the whole session file on
// every commit and finish is wasteful. Coalesce the writes instead.
void session_snapshot_saved(bool success) {
    session_dirty = !success;
}

bool session_snapshot_pending() {
    return session_dirty;
}

static void schedule_session_save() {
    session_dirty = TRUE;
    if (session_save_timeout)
        g_source_remove(session_save_timeout);
    session_save_timeout = g_timeout_add(400, on_session_save_timeout, nullptr);
}

static WebKitWebView *create_tab_view(const gchar *url, gboolean incognito, WebKitWebView *related,
                                      gboolean load_url, gboolean select_tab = TRUE, bool container = false);
static void update_tab_visuals(WebKitWebView *web_view);
static void show_tab_context_menu(WebKitWebView *web_view, GdkEventButton *event);

static bool tab_is_visible_in_window(WebKitWebView *web_view) {
    if (!web_view)
        return false;
    if (web_view == get_active_webview())
        return true;
    for (GtkWidget *nb : {browser().notebook, browser().split_notebook}) {
        if (!nb || !gtk_widget_get_visible(nb))
            continue;
        gint current = gtk_notebook_get_current_page(GTK_NOTEBOOK(nb));
        if (current >= 0 && gtk_notebook_get_nth_page(GTK_NOTEBOOK(nb), current) == GTK_WIDGET(web_view))
            return true;
    }
    return false;
}

static void on_tab_destroyed(GtkWidget *widget, gpointer user_data) {
    (void)user_data;
    tab_last_active_us.erase(WEBKIT_WEB_VIEW(widget));
}

bool tab_is_suspended(WebKitWebView *web_view) {
    if (!web_view)
        return false;
    const gchar *deferred = static_cast<const gchar *>(g_object_get_data(G_OBJECT(web_view), "kite_deferred_url"));
    return deferred && *deferred;
}

const gchar *tab_effective_uri(WebKitWebView *web_view) {
    if (!web_view)
        return nullptr;
    const gchar *deferred = static_cast<const gchar *>(g_object_get_data(G_OBJECT(web_view), "kite_deferred_url"));
    if (deferred && *deferred)
        return deferred;
    const gchar *uri = webkit_web_view_get_uri(web_view);
    if (uri && *uri)
        return uri;
    return static_cast<const gchar *>(g_object_get_data(G_OBJECT(web_view), "kite_requested_url"));
}

const gchar *tab_effective_title(WebKitWebView *web_view) {
    if (!web_view)
        return nullptr;
    if (tab_is_suspended(web_view)) {
        const gchar *saved = static_cast<const gchar *>(g_object_get_data(G_OBJECT(web_view), "kite_suspended_title"));
        if (saved && *saved)
            return saved;
    }
    const gchar *title = webkit_web_view_get_title(web_view);
    if (title && *title)
        return title;
    return static_cast<const gchar *>(g_object_get_data(G_OBJECT(web_view), "kite_suspended_title"));
}

void tab_mark_active(WebKitWebView *web_view) {
    if (!web_view)
        return;
    tab_last_active_us[web_view] = g_get_monotonic_time();
}

static void set_tab_suspended_style(WebKitWebView *web_view, bool suspended) {
    GtkWidget *tab_box = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_box"));
    if (!tab_box)
        return;
    GtkStyleContext *ctx = gtk_widget_get_style_context(tab_box);
    if (suspended)
        gtk_style_context_add_class(ctx, "tab-suspended");
    else
        gtk_style_context_remove_class(ctx, "tab-suspended");
}

bool tab_suspend(WebKitWebView *web_view) {
    if (!web_view || tab_is_suspended(web_view) || tab_is_visible_in_window(web_view))
        return false;
    const gchar *uri = tab_effective_uri(web_view);
    if (!uri || !tab_url_is_suspendable(uri))
        return false;

    const gchar *title = webkit_web_view_get_title(web_view);
    std::string display_title = (title && *title) ? title : tab_fallback_title_for_url(uri);

    g_object_set_data_full(G_OBJECT(web_view), "kite_deferred_url", g_strdup(uri), g_free);
    g_object_set_data_full(G_OBJECT(web_view), "kite_requested_url", g_strdup(uri), g_free);
    g_object_set_data_full(G_OBJECT(web_view), "kite_suspended_title", g_strdup(display_title.c_str()), g_free);

    GtkWidget *label = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_label"));
    if (label && !tab_is_pinned(web_view))
        gtk_label_set_text(GTK_LABEL(label), display_title.c_str());

    set_tab_suspended_style(web_view, true);
    webkit_web_view_terminate_web_process(web_view);
    update_tab_visuals(web_view);
    return true;
}

bool tab_wake_if_suspended(WebKitWebView *web_view) {
    if (!web_view)
        return false;
    tab_mark_active(web_view);
    const gchar *deferred = static_cast<const gchar *>(g_object_get_data(G_OBJECT(web_view), "kite_deferred_url"));
    if (!deferred || !*deferred)
        return false;

    std::string url = deferred;
    g_object_set_data(G_OBJECT(web_view), "kite_deferred_url", nullptr);
    set_tab_suspended_style(web_view, false);
    webkit_web_view_load_uri(web_view, url.c_str());
    update_tab_visuals(web_view);
    return true;
}

static void sleep_window_tabs() {
    int minutes = settings_tab_sleep_minutes();
    if (minutes <= 0)
        return;

    const gint64 now_us = g_get_monotonic_time();
    const gint64 timeout_us = static_cast<gint64>(minutes) * 60LL * G_USEC_PER_SEC;

    for (GtkWidget *nb : {browser().notebook, browser().split_notebook}) {
        if (!nb)
            continue;
        gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb));
        for (gint i = 0; i < pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(nb), i);
            if (!child || !WEBKIT_IS_WEB_VIEW(child))
                continue;
            WebKitWebView *view = WEBKIT_WEB_VIEW(child);
            const gchar *uri = tab_effective_uri(view);
            TabSleepCandidate candidate;
            candidate.active = tab_is_visible_in_window(view);
            candidate.suspended = tab_is_suspended(view);
            candidate.pinned = tab_is_pinned(view);
            candidate.playing_audio = webkit_web_view_is_playing_audio(view) != FALSE;
            candidate.loading = webkit_web_view_is_loading(view) != FALSE;
            candidate.incognito = webview_is_incognito(view) != FALSE;
            candidate.url = uri ? uri : "";
            auto it = tab_last_active_us.find(view);
            candidate.last_active_us = it != tab_last_active_us.end() ? it->second : 0;

            if (tab_should_auto_suspend(candidate, now_us, timeout_us))
                tab_suspend(view);
        }
    }
}

static gboolean on_tab_sleep_timer(gpointer) {
    for (auto *window : browser_windows()) {
        WindowScope scope(window->main_window);
        sleep_window_tabs();
    }
    return G_SOURCE_CONTINUE;
}

int tabs_sleep_inactive() {
    int count = 0;
    for (GtkWidget *nb : {browser().notebook, browser().split_notebook}) {
        if (!nb)
            continue;
        gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(nb));
        for (gint i = 0; i < pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(nb), i);
            if (!child || !WEBKIT_IS_WEB_VIEW(child))
                continue;
            WebKitWebView *view = WEBKIT_WEB_VIEW(child);
            if (tab_is_visible_in_window(view) || tab_is_suspended(view) || tab_is_pinned(view) ||
                webkit_web_view_is_playing_audio(view) || webview_is_incognito(view))
                continue;
            if (tab_suspend(view))
                count++;
        }
    }
    return count;
}

void tabs_start_sleep_timer() {
    if (tab_sleep_timer_id)
        return;
    tab_sleep_timer_id = g_timeout_add_seconds(60, on_tab_sleep_timer, nullptr);
}

static bool is_trackable_url(const gchar *uri) {
    return uri && (g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://") ||
                   g_str_has_prefix(uri, "file://"));
}

static WebKitWebContext *new_private_context() {
    auto *context = webkit_web_context_new_ephemeral();
    app_configure_webkit_context(context);
    privacy_apply_context(context);
    init_kite_pages(context);
    extensions_register_scheme(context);
    g_signal_connect(context, "download-started", G_CALLBACK(on_download_started), nullptr);
    return context;
}

static WebKitWebContext *get_incognito_context() {
    if (!incognito_context)
        incognito_context = new_private_context();
    return incognito_context;
}

// An ephemeral context is only private for as long as it lives. Drop it with
// the last incognito view so a new incognito session starts with no cookies.
static bool incognito_view_open() {
    auto notebook_has_incognito = [](GtkWidget *notebook_widget) {
        if (!notebook_widget)
            return false;
        gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(notebook_widget));
        for (gint i = 0; i < pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(notebook_widget), i);
            if (child && WEBKIT_IS_WEB_VIEW(child) && webkit_web_view_get_context(WEBKIT_WEB_VIEW(child)) == incognito_context)
                return true;
        }
        return false;
    };
    for (auto *window : browser_windows())
        if (notebook_has_incognito(window->notebook) || notebook_has_incognito(window->split_notebook))
            return true;
    return false;
}

void release_incognito_context_if_unused() {
    if (incognito_context && !incognito_view_open()) {
        g_object_unref(incognito_context);
        incognito_context = nullptr;
    }
}

static void apply_webview_settings(WebKitWebView *web_view) {
    g_autoptr(WebKitSettings) web_settings = webkit_settings_new();
    // WebKitGTK's stock UA advertises "Version/60.5 Safari/605.1.15", which is
    // not a real Safari version and makes some sites (notably Google) treat
    // the browser as automated. Keep the WebKit engine token but report a
    // current Safari version on the same platform.
    static const char *KITE_USER_AGENT =
        "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/605.1.15 (KHTML, like Gecko) "
        "Version/18.3 Safari/605.1.15";
    webkit_settings_set_user_agent(web_settings, KITE_USER_AGENT);
    webkit_settings_set_enable_developer_extras(web_settings, TRUE);
    // Keep GPU compositing active across scroll/video transitions instead of
    // toggling layers on demand, which causes frame glitches on heavy pages.
    webkit_settings_set_hardware_acceleration_policy(web_settings, WEBKIT_HARDWARE_ACCELERATION_POLICY_ALWAYS);
    webkit_settings_set_enable_webgl(web_settings, TRUE);
    webkit_settings_set_enable_fullscreen(web_settings, TRUE);
    webkit_settings_set_enable_smooth_scrolling(web_settings, TRUE);
    webkit_settings_set_media_playback_requires_user_gesture(web_settings, FALSE);
    webkit_settings_set_media_playback_allows_inline(web_settings, TRUE);
    webkit_settings_set_enable_mediasource(web_settings, TRUE);
    webkit_settings_set_enable_media_capabilities(web_settings, TRUE);
    webkit_web_view_set_settings(web_view, web_settings);
}

static void apply_site_zoom(WebKitWebView *web_view) {
    if (webview_is_incognito(web_view))
        return;
    const gchar *uri = webkit_web_view_get_uri(web_view);
    if (!is_trackable_url(uri))
        return;

    std::string origin = url_origin(uri);
    if (origin.empty())
        return;

    double zoom = settings_site_zoom(origin.c_str());
    if (zoom != webkit_web_view_get_zoom_level(web_view))
        webkit_web_view_set_zoom_level(web_view, zoom);
    if (web_view == get_active_webview())
        update_zoom_badge(web_view);
}

static void update_star(WebKitWebView *view) {
    auto *star = GTK_WIDGET(g_object_get_data(G_OBJECT(view), "tab_star"));
    const char *url = tab_effective_uri(view);
    if (star)
        gtk_widget_set_visible(star, url && !webview_is_incognito(view) && bookmark_exists(url));
}

void refresh_tab_stars(GtkWidget *notebook) {
    if (!notebook)
        return;
    auto *book = GTK_NOTEBOOK(notebook);
    for (int i = 0; i < gtk_notebook_get_n_pages(book); ++i)
        update_star(WEBKIT_WEB_VIEW(gtk_notebook_get_nth_page(book, i)));
}

static void update_tab_visuals(WebKitWebView *web_view) {
    if (!web_view)
        return;

    GtkWidget *label = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_label"));
    GtkWidget *close_btn = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_close"));
    GtkWidget *favicon = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_favicon"));
    GtkWidget *mute_btn = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_mute"));
    GtkWidget *mute_icon = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_mute_icon"));
    bool pinned = tab_is_pinned(web_view);
    bool muted = webkit_web_view_get_is_muted(web_view) != FALSE;

    bool suspended = tab_is_suspended(web_view);
    auto set_site_favicon = [&](GtkWidget *icon_widget) -> bool {
        if (!icon_widget)
            return false;
        cairo_surface_t *surface = webkit_web_view_get_favicon(web_view);
        if (!surface)
            return false;
        int width = cairo_image_surface_get_width(surface);
        int height = cairo_image_surface_get_height(surface);
        if (width <= 0 || height <= 0)
            return false;
        GdkPixbuf *pixbuf = gdk_pixbuf_get_from_surface(surface, 0, 0, width, height);
        if (!pixbuf)
            return false;
        GdkPixbuf *scaled = gdk_pixbuf_scale_simple(pixbuf, 16, 16, GDK_INTERP_BILINEAR);
        g_object_unref(pixbuf);
        if (!scaled)
            return false;
        gtk_image_set_from_pixbuf(GTK_IMAGE(icon_widget), scaled);
        g_object_unref(scaled);
        return true;
    };

    if (label)
        gtk_widget_set_no_show_all(label, pinned);
    if (close_btn)
        gtk_widget_set_no_show_all(close_btn, pinned);
    if (pinned) {
        if (label)
            gtk_widget_hide(label);
        if (close_btn)
            gtk_widget_hide(close_btn);
        if (favicon) {
            if (suspended) {
                gtk_image_set_from_icon_name(GTK_IMAGE(favicon), "weather-clear-night-symbolic", GTK_ICON_SIZE_MENU);
            } else if (!set_site_favicon(favicon)) {
                gtk_image_set_from_icon_name(GTK_IMAGE(favicon), "text-html-symbolic", GTK_ICON_SIZE_MENU);
            }
            gtk_widget_set_visible(favicon, !webkit_web_view_is_loading(web_view));
        }
    } else {
        if (favicon) {
            bool show_icon = false;
            if (suspended) {
                gtk_image_set_from_icon_name(GTK_IMAGE(favicon), "weather-clear-night-symbolic", GTK_ICON_SIZE_MENU);
                show_icon = true;
            } else if (webview_is_incognito(web_view)) {
                gtk_image_set_from_icon_name(GTK_IMAGE(favicon), "user-invisible-symbolic", GTK_ICON_SIZE_MENU);
                show_icon = true;
            } else if (set_site_favicon(favicon)) {
                show_icon = true;
            }
            gtk_widget_set_visible(favicon, !webkit_web_view_is_loading(web_view) && show_icon);
        }
        if (label)
            gtk_widget_show(label);
        if (close_btn)
            gtk_widget_show(close_btn);
    }

    if (mute_btn) {
        if (mute_icon) {
            gtk_image_set_from_icon_name(GTK_IMAGE(mute_icon),
                                         muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic",
                                         GTK_ICON_SIZE_MENU);
        }
        gtk_widget_set_tooltip_text(mute_btn,
                                    muted ? kite_tr("Tab is muted — click to unmute")
                                          : kite_tr("Playing audio — click to mute"));
        bool show_audio = muted || webkit_web_view_is_playing_audio(web_view);
        gtk_widget_set_visible(mute_btn, show_audio);
    }

    const gchar *title = tab_effective_title(web_view);
    const gchar *uri = tab_effective_uri(web_view);
    const gchar *label_text = title && *title ? title : (uri && *uri ? uri : "New Tab");
    gchar *tooltip = nullptr;
    if (suspended && pinned)
        tooltip = g_strdup_printf("%s — pinned, sleeping", label_text);
    else if (suspended)
        tooltip = g_strdup_printf("%s — sleeping (click to load)", label_text);
    else if (pinned)
        tooltip = g_strdup_printf("%s — pinned", label_text);
    else
        tooltip = g_strdup(label_text);
    if (label)
        gtk_widget_set_tooltip_text(label, tooltip);
    GtkWidget *tab_box = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_box"));
    if (tab_box)
        gtk_widget_set_tooltip_text(tab_box, tooltip);
    g_free(tooltip);
}

static void on_favicon_changed(WebKitWebView *web_view, GParamSpec *pspec, gpointer user_data) {
    (void)pspec;
    (void)user_data;
    update_tab_visuals(web_view);
}

static void remember_closed_tab(WebKitWebView *web_view) {
    if (!web_view || webview_is_incognito(web_view))
        return;
    const gchar *uri = tab_effective_uri(web_view);
    if (!uri || !*uri || g_str_has_prefix(uri, "kite://newtab") || g_str_has_prefix(uri, "about:"))
        return;
    const gchar *title = tab_effective_title(web_view);
    session_record_closed_tab(uri, title ? title : "");

    browser().closed_tabs.push_back(uri);
    if (browser().closed_tabs.size() > max_closed_tabs)
        browser().closed_tabs.erase(browser().closed_tabs.begin());
}

void reopen_closed_tab_at(size_t index) {
    ClosedTabEntry entry;
    if (session_pop_closed_tab(index, entry) && !entry.url.empty()) {
        create_new_tab(entry.url.c_str());
        return;
    }
    if (index == 0 && !browser().closed_tabs.empty()) {
        std::string url = browser().closed_tabs.back();
        browser().closed_tabs.pop_back();
        create_new_tab(url.c_str());
    }
}

void reopen_last_closed_tab() {
    reopen_closed_tab_at(0);
}

void reopen_closed_window_at(size_t index) {
    ClosedWindowEntry entry;
    if (!session_pop_closed_window(index, entry) || entry.window.tabs.urls.empty())
        return;
    open_window_from_group(entry.window);
}

void reopen_last_closed_window() {
    reopen_closed_window_at(0);
}

static void capture_tab_thumbnail(WebKitWebView *web_view, GtkWidget *target_image = nullptr) {
    if (!web_view || tab_is_suspended(web_view) || !gtk_widget_get_mapped(GTK_WIDGET(web_view)))
        return;
    struct ThumbReq {
        WebKitWebView *view = nullptr;
        GtkWidget *image = nullptr;
    };
    auto *req = new ThumbReq;
    req->view = WEBKIT_WEB_VIEW(g_object_ref(web_view));
    if (target_image) {
        req->image = target_image;
        g_object_add_weak_pointer(G_OBJECT(target_image), reinterpret_cast<gpointer *>(&req->image));
    }
    webkit_web_view_get_snapshot(
        web_view, WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE, nullptr,
        +[](GObject *source, GAsyncResult *res, gpointer data) {
            auto *req = static_cast<ThumbReq *>(data);
            g_autoptr(GError) err = nullptr;
            cairo_surface_t *surface =
                webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), res, &err);
            if (surface) {
                int w = cairo_image_surface_get_width(surface);
                int h = cairo_image_surface_get_height(surface);
                if (w > 0 && h > 0) {
                    GdkPixbuf *pb = gdk_pixbuf_get_from_surface(surface, 0, 0, w, h);
                    if (pb) {
                        constexpr int kThumbW = 240;
                        constexpr int kThumbH = 148;
                        GdkPixbuf *scaled = gdk_pixbuf_scale_simple(pb, kThumbW, kThumbH, GDK_INTERP_BILINEAR);
                        g_object_unref(pb);
                        if (scaled) {
                            g_object_set_data_full(G_OBJECT(req->view), "kite_tab_thumb",
                                                   g_object_ref(scaled), g_object_unref);
                            if (req->image && GTK_IS_IMAGE(req->image))
                                gtk_image_set_from_pixbuf(GTK_IMAGE(req->image), scaled);
                            g_object_unref(scaled);
                        }
                    }
                }
                cairo_surface_destroy(surface);
            }
            if (req->image)
                g_object_remove_weak_pointer(G_OBJECT(req->image), reinterpret_cast<gpointer *>(&req->image));
            g_object_unref(req->view);
            delete req;
        },
        req);
}

static void retry_google_search(WebKitWebView *view, const gchar *uri) {
    std::string query = google_challenge_query(uri);
    std::string fallback = search_url_for_engine(query, "duckduckgo");
    webkit_web_view_load_uri(view, fallback.c_str());
    if (view == get_active_webview())
        show_google_fallback_notice(query.c_str());
}

static void on_fallback_response(GtkDialog *dialog, gint response, WebKitWebView *view) {
    const gchar *uri = static_cast<const gchar *>(g_object_get_data(G_OBJECT(dialog), "challenge-uri"));
    if ((response == GTK_RESPONSE_YES || response == GTK_RESPONSE_APPLY) &&
        g_strcmp0(uri, webkit_web_view_get_uri(view)) == 0) {
        if (response == GTK_RESPONSE_YES) {
            settings_set_google_fallback(true);
            save_settings();
        }
        retry_google_search(view, uri);
    }
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void dismiss_obsolete_prompt(WebKitWebView *view, WebKitLoadEvent event, GtkWidget *dialog) {
    const gchar *uri = static_cast<const gchar *>(g_object_get_data(G_OBJECT(dialog), "challenge-uri"));
    if (event == WEBKIT_LOAD_STARTED || g_strcmp0(uri, webkit_web_view_get_uri(view)) != 0)
        gtk_widget_destroy(dialog);
}

static gboolean offer_google_fallback(gpointer data) {
    WebKitWebView *view = WEBKIT_WEB_VIEW(data);
    const gchar *uri = webkit_web_view_get_uri(view);
    if (!gtk_widget_get_parent(GTK_WIDGET(view)) || !uri || !is_google_challenge_url(uri) ||
        google_challenge_query(uri).empty())
        return G_SOURCE_REMOVE;
    const auto *handled = static_cast<const gchar *>(g_object_get_data(G_OBJECT(view), "kite_handled_challenge"));
    if (g_strcmp0(uri, handled) == 0)
        return G_SOURCE_REMOVE;
    g_object_set_data_full(G_OBJECT(view), "kite_handled_challenge", g_strdup(uri), g_free);

    if (settings_google_fallback()) {
        retry_google_search(view, uri);
        return G_SOURCE_REMOVE;
    }
    GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(browser().main_window),
        (GtkDialogFlags)(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT), GTK_MESSAGE_QUESTION,
        GTK_BUTTONS_NONE, "Google blocked automated searches. Retry with DuckDuckGo?");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "Search: %s",
                                             google_challenge_query(uri).c_str());
    gtk_dialog_add_buttons(GTK_DIALOG(dialog), "Stay on Google", GTK_RESPONSE_CANCEL,
                           "Retry once", GTK_RESPONSE_APPLY, "Always use DuckDuckGo", GTK_RESPONSE_YES, nullptr);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
    g_object_set_data_full(G_OBJECT(dialog), "challenge-uri", g_strdup(uri), g_free);
    g_signal_connect_object(dialog, "response", G_CALLBACK(on_fallback_response), view, G_CONNECT_DEFAULT);
    g_signal_connect_object(view, "destroy", G_CALLBACK(gtk_widget_destroy), dialog, G_CONNECT_SWAPPED);
    g_signal_connect_object(view, "load-changed", G_CALLBACK(dismiss_obsolete_prompt), dialog, G_CONNECT_DEFAULT);
    gtk_widget_show(dialog);
    return G_SOURCE_REMOVE;
}

static bool is_loopback_host(const std::string &host) {
    return host == "localhost" || host == "127.0.0.1" || host == "::1" || host == "[::1]";
}

static gboolean on_site_response(WebKitWebView *view, WebKitPolicyDecision *decision,
                                 WebKitPolicyDecisionType type, gpointer) {
    if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION && https_only()) {
        auto *navigation = WEBKIT_NAVIGATION_POLICY_DECISION(decision);
        auto *action = webkit_navigation_policy_decision_get_navigation_action(navigation);
        auto *request = webkit_navigation_action_get_request(action);
        const char *uri = webkit_uri_request_get_uri(request);
        std::string host = uri ? url_host(uri) : "";
        if (uri && g_str_has_prefix(uri, "http://") && !is_loopback_host(host) && !http_allowed(host)) {
            std::string secure = "https://" + std::string(uri + 7);
            const char *target = webkit_navigation_action_get_frame_name(action);
            bool top_level = !g_strcmp0(target, "_top") ||
                             (!target && (!g_strcmp0(uri, webkit_web_view_get_uri(view)) ||
                                          webkit_navigation_action_is_user_gesture(action) ||
                                          !webkit_web_view_get_uri(view)));
            webkit_policy_decision_ignore(decision);
            if (top_level)
                show_https_only_interstitial(view, uri, secure.c_str());
            return TRUE;
        }
    }
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
        auto *response = WEBKIT_RESPONSE_POLICY_DECISION(decision);
        if (webkit_response_policy_decision_is_main_frame_main_resource(response)) {
            auto *request = webkit_response_policy_decision_get_request(response);
            apply_site_content(view, webkit_uri_request_get_uri(request));
        }
    }
    return FALSE;
}

static void on_load_changed(WebKitWebView *web_view, WebKitLoadEvent load_event, gpointer user_data) {
    if (load_event == WEBKIT_LOAD_STARTED) extensions_tab_event(web_view, "webNavigation.onBeforeNavigate");
    if (load_event == WEBKIT_LOAD_COMMITTED) extensions_tab_event(web_view, "webNavigation.onCommitted");
    if (load_event == WEBKIT_LOAD_FINISHED) extensions_tab_event(web_view, "webNavigation.onCompleted");
    WindowScope scope(GTK_WIDGET(web_view));
    const gchar *uri = webkit_web_view_get_uri(web_view);
    // Observe top-level navigation, including server redirects. Leaving the
    // challenge navigation intact makes Stay on Google and dismissal identical.
    bool challenge = uri && is_google_challenge_url(uri);
    if (!challenge || load_event == WEBKIT_LOAD_STARTED)
        g_object_set_data(G_OBJECT(web_view), "kite_handled_challenge", nullptr);
    if (challenge && load_event != WEBKIT_LOAD_FINISHED)
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, offer_google_fallback, g_object_ref(web_view), g_object_unref);

    GtkWidget *label = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_label"));

    if (load_event == WEBKIT_LOAD_STARTED && label) {
        gtk_label_set_text(GTK_LABEL(label), "Loading...");
        gtk_widget_set_tooltip_text(label, "Loading...");
    }

    if (load_event == WEBKIT_LOAD_COMMITTED) {
        const gchar *uri = webkit_web_view_get_uri(web_view);
        if (uri)
            g_object_set_data_full(G_OBJECT(web_view), "kite_requested_url", g_strdup(uri), g_free);

        if (!webview_is_incognito(web_view) && is_trackable_url(uri))
            history_record_visit(uri, "");

        if (!webview_is_incognito(web_view))
            schedule_session_save();
        apply_site_zoom(web_view);
        dark_mode_sync_webview(web_view);
        update_bookmark_button(web_view);
        update_tab_visuals(web_view);
    }

    if (load_event == WEBKIT_LOAD_FINISHED) {
        restore_highlights(web_view);
        const gchar *title = webkit_web_view_get_title(web_view);
        if (!title || !*title)
            title = webkit_web_view_get_uri(web_view);
        if (!title || !*title)
            title = "New Tab";
        if (label) {
            gtk_label_set_text(GTK_LABEL(label), title);
            gtk_widget_set_tooltip_text(label, title);
        }

        const gchar *uri = webkit_web_view_get_uri(web_view);
        if (!webview_is_incognito(web_view) && is_trackable_url(uri)) {
            const gchar *page_title = webkit_web_view_get_title(web_view);
            if (page_title && *page_title)
                history_update_title(uri, page_title);
        }

        update_bookmark_button(web_view);
        update_tab_visuals(web_view);
        if (!webview_is_incognito(web_view)) {
            schedule_session_save();
            capture_tab_thumbnail(web_view);
        }
    }

    if (web_view != get_active_webview())
        return;

    if (load_event == WEBKIT_LOAD_COMMITTED && browser().url_entry) {
        const gchar *uri = webkit_web_view_get_uri(web_view);
        gboolean entry_focused = gtk_widget_has_focus(browser().url_entry);
        if (!browser().url_entry_user_edited) {
            set_url_entry_text(uri);
            if (entry_focused)
                gtk_editable_select_region(GTK_EDITABLE(browser().url_entry), 0, -1);
        } else if (!entry_focused) {
            // A user-typed navigation committed: from here on the URL bar
            // can follow redirects and subsequent loads again.
            set_url_entry_text(uri);
        }
    }

    if (load_event == WEBKIT_LOAD_FINISHED && browser().find_box && gtk_widget_get_visible(browser().find_box)) {
        const gchar *query = (const gchar *)g_object_get_data(G_OBJECT(web_view), "find_query");
        if (query && *query) {
            run_find(web_view, query);
        } else if (browser().find_status) {
            gtk_label_set_text(GTK_LABEL(browser().find_status), "");
        }
    }

    if (load_event == WEBKIT_LOAD_STARTED || load_event == WEBKIT_LOAD_FINISHED ||
        load_event == WEBKIT_LOAD_COMMITTED) {
        if (web_view == get_active_webview()) {
            update_reload_button(web_view);
            update_progress(web_view);
        }
        update_window_title(web_view);
        if (web_view == get_active_webview())
            update_privacy_button(web_view);
    }
}

static void on_title_changed(WebKitWebView *web_view, GParamSpec *pspec, GtkWidget *label) {
    WindowScope scope(GTK_WIDGET(web_view));
    const gchar *title = webkit_web_view_get_title(web_view);
    if (!title)
        return;

    if (!tab_is_pinned(web_view)) {
        gtk_label_set_text(GTK_LABEL(label), title);
        gtk_widget_set_tooltip_text(label, title);
    }

    if (!webview_is_incognito(web_view)) {
        const gchar *uri = webkit_web_view_get_uri(web_view);
        if (is_trackable_url(uri) && *title)
            history_update_title(uri, title);
    }

    update_tab_visuals(web_view);

    if (web_view == get_active_webview() || split_view_active()) {
        update_window_title(get_active_webview());
        update_bookmark_button(get_active_webview());
    }
}

static gboolean on_webview_focus_in(GtkWidget *widget, GdkEventFocus *event, gpointer user_data) {
    WindowScope scope(GTK_WIDGET(widget));
    (void)event;
    (void)user_data;
    split_view_note_focus(WEBKIT_WEB_VIEW(widget));
    return FALSE;
}

static void menu_unref_view(gpointer data, GClosure *closure) {
    (void)closure;
    if (data)
        g_object_unref(data);
}

static void on_menu_duplicate(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    tab_duplicate(WEBKIT_WEB_VIEW(user_data));
}

static void on_menu_copy_url(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    tab_copy_url(WEBKIT_WEB_VIEW(user_data));
}

static void on_menu_mute(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    tab_toggle_muted(WEBKIT_WEB_VIEW(user_data));
}

static void on_menu_pin(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    tab_toggle_pinned(WEBKIT_WEB_VIEW(user_data));
}

static void on_menu_close_others(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    tab_close_others(WEBKIT_WEB_VIEW(user_data));
}

static void on_menu_close_right(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    tab_close_to_right(WEBKIT_WEB_VIEW(user_data));
}

static void on_menu_move_split(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    move_tab_to_split(WEBKIT_WEB_VIEW(user_data));
}

static void on_menu_sleep_toggle(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    WebKitWebView *view = WEBKIT_WEB_VIEW(user_data);
    if (tab_is_suspended(view)) {
        tab_wake_if_suspended(view);
        activate_webview(view);
    } else {
        tab_suspend(view);
    }
}

static GtkWidget *add_menu_item(GtkWidget *menu, const char *label, GCallback callback,
                                WebKitWebView *web_view) {
    GtkWidget *item = gtk_menu_item_new_with_label(label);
    g_signal_connect_data(item, "activate", callback, g_object_ref(web_view), menu_unref_view,
                          (GConnectFlags)0);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    return item;
}

static void show_tab_context_menu(WebKitWebView *web_view, GdkEventButton *event) {
    WindowScope scope(GTK_WIDGET(web_view));
    if (!web_view)
        return;

    GtkWidget *menu = gtk_menu_new();
    bool pinned = tab_is_pinned(web_view);
    bool muted = webkit_web_view_get_is_muted(web_view) != FALSE;
    bool in_split = browser().split_notebook &&
                    gtk_notebook_page_num(GTK_NOTEBOOK(browser().split_notebook), GTK_WIDGET(web_view)) >= 0;

    append_group_menu(menu, web_view);
    add_menu_item(menu, kite_tr("Move tab to new window"),
                  G_CALLBACK(+[](GtkMenuItem *, WebKitWebView *view) { move_tab_to_new_window(view); }), web_view);
    add_menu_item(menu, kite_tr("Duplicate"), G_CALLBACK(on_menu_duplicate), web_view);
    add_menu_item(menu, kite_tr("Copy URL"), G_CALLBACK(on_menu_copy_url), web_view);
    add_menu_item(menu, muted ? kite_tr("Unmute tab") : kite_tr("Mute tab"), G_CALLBACK(on_menu_mute), web_view);
    add_menu_item(menu, pinned ? kite_tr("Unpin tab") : kite_tr("Pin tab"), G_CALLBACK(on_menu_pin), web_view);
    bool suspended = tab_is_suspended(web_view);
    const gchar *tab_uri = tab_effective_uri(web_view);
    if (suspended || (!tab_is_visible_in_window(web_view) && tab_uri && tab_url_is_suspendable(tab_uri))) {
        add_menu_item(menu, suspended ? kite_tr("Wake tab") : kite_tr("Sleep tab"),
                      G_CALLBACK(on_menu_sleep_toggle), web_view);
    }

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    add_menu_item(menu, kite_tr("Close other tabs"), G_CALLBACK(on_menu_close_others), web_view);
    GtkWidget *close_right = add_menu_item(menu, kite_tr("Close tabs to the right"),
                                           G_CALLBACK(on_menu_close_right), web_view);

    gint page = -1;
    GtkNotebook *notebook = notebook_for_webview(web_view);
    if (notebook)
        page = gtk_notebook_page_num(notebook, GTK_WIDGET(web_view));
    bool has_right = false;
    if (notebook) {
        gint pages = gtk_notebook_get_n_pages(notebook);
        for (gint i = page + 1; i < pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(notebook, i);
            if (child && WEBKIT_IS_WEB_VIEW(child) && !tab_is_pinned(WEBKIT_WEB_VIEW(child)))
                has_right = true;
        }
    }
    gtk_widget_set_sensitive(close_right, has_right);

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    add_menu_item(menu, in_split ? kite_tr("Move out of split pane") : kite_tr("Move to split pane"),
                  G_CALLBACK(on_menu_move_split), web_view);

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    GtkWidget *recent_item = gtk_menu_item_new_with_label(kite_tr("Recently closed"));
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(recent_item), tabs_build_recently_closed_menu());
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), recent_item);

    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), GTK_WIDGET(web_view), nullptr);
    g_signal_connect_swapped(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), menu);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)event);
}

static gboolean on_tab_box_button_press(GtkWidget *widget, GdkEventButton *event, gpointer user_data) {
    (void)widget;
    WebKitWebView *web_view = WEBKIT_WEB_VIEW(user_data);
    if (event->button == 1)
        split_view_note_focus(web_view);
    else if (event->button == 2)
        close_tab(web_view);
    else if (event->button == 3) {
        show_tab_context_menu(web_view, event);
        return TRUE;
    }
    return FALSE;
}

// GtkNotebook owns its tab strip and can consume right-clicks before they
// reach the tab label. Hit-test the visible labels here as well so the
// context menu works anywhere on a tab.
static WebKitWebView *tab_at_position(GtkNotebook *notebook, gdouble x, gdouble y) {
    gint pages = gtk_notebook_get_n_pages(notebook);
    for (gint i = 0; i < pages; i++) {
        GtkWidget *child = gtk_notebook_get_nth_page(notebook, i);
        GtkWidget *label = child ? gtk_notebook_get_tab_label(notebook, child) : nullptr;
        if (!label || !gtk_widget_get_visible(label))
            continue;

        GtkAllocation allocation;
        gtk_widget_get_allocation(label, &allocation);
        gint label_x = 0;
        gint label_y = 0;
        gtk_widget_translate_coordinates(label, GTK_WIDGET(notebook), 0, 0, &label_x, &label_y);
        if (x >= label_x && x < label_x + allocation.width && y >= label_y && y < label_y + allocation.height)
            return WEBKIT_IS_WEB_VIEW(child) ? WEBKIT_WEB_VIEW(child) : nullptr;
    }
    return nullptr;
}

static gboolean on_notebook_button_press(GtkWidget *widget, GdkEventButton *event, gpointer user_data) {
    (void)user_data;
    if (event->type != GDK_BUTTON_PRESS || event->button != 3)
        return FALSE;

    gdouble x = event->x;
    gdouble y = event->y;
    GdkWindow *event_window = event->window;
    GdkWindow *notebook_window = gtk_widget_get_window(widget);
    if (event_window && notebook_window && event_window != notebook_window) {
        gint event_x = 0, event_y = 0, notebook_x = 0, notebook_y = 0;
        gdk_window_get_origin(event_window, &event_x, &event_y);
        gdk_window_get_origin(notebook_window, &notebook_x, &notebook_y);
        x += event_x - notebook_x;
        y += event_y - notebook_y;
    }

    WebKitWebView *web_view = tab_at_position(GTK_NOTEBOOK(widget), x, y);
    if (!web_view)
        return FALSE;
    show_tab_context_menu(web_view, event);
    return TRUE;
}

void tabs_install_notebook_context_menu(GtkNotebook *notebook) {
    if (notebook)
        g_signal_connect(notebook, "button-press-event", G_CALLBACK(on_notebook_button_press), nullptr);
}

static void on_tab_close_clicked(GtkButton *btn, GtkWidget *child_page) {
    close_tab(WEBKIT_WEB_VIEW(child_page));
}

static void selected_text_ready(GObject *source, GAsyncResult *result, gpointer data) {
    g_autofree char *action = static_cast<char *>(data);
    auto *view = WEBKIT_WEB_VIEW(source);
    WindowScope scope(GTK_WIDGET(view));
    g_autoptr(JSCValue) value = webkit_web_view_evaluate_javascript_finish(view, result, nullptr);
    if (!value || !jsc_value_is_string(value) || view != get_active_webview())
        return;
    g_autofree char *text = jsc_value_to_string(value);
    if (!text || !*g_strstrip(text))
        return;
    if (g_str_equal(action, "search")) {
        auto url = search_url(text);
        if (g_object_get_data(G_OBJECT(view), "container"))
            create_container_tab(url.c_str());
        else if (webview_is_incognito(view))
            create_incognito_tab(url.c_str());
        else
            create_new_tab(url.c_str());
    } else {
        ai_chat_selection(text, g_str_equal(action, "summarize"));
    }
}

static void page_action(GSimpleAction *action, GVariant *, WebKitWebView *view) {
    const char *name = g_action_get_name(G_ACTION(action));
    auto *label = static_cast<const char *>(g_object_get_data(G_OBJECT(action), "link-text"));
    if (label) {
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), label, -1);
        return;
    }
    webkit_web_view_evaluate_javascript(view, "String(window.getSelection())", -1, "kite-selection",
                                        nullptr, nullptr, selected_text_ready, g_strdup(name));
}

static gboolean page_menu(WebKitWebView *view, WebKitContextMenu *menu, GdkEvent *,
                          WebKitHitTestResult *hit, gpointer) {
    extensions_page_menu(view, menu, hit);
    auto add = [&](const char *name, const char *title, const char *label = nullptr) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(name, nullptr);
        if (label)
            g_object_set_data_full(G_OBJECT(action), "link-text", g_strdup(label), g_free);
        g_signal_connect_object(action, "activate", G_CALLBACK(page_action), view, G_CONNECT_DEFAULT);
        webkit_context_menu_prepend(menu, webkit_context_menu_item_new_from_gaction(G_ACTION(action), title, nullptr));
    };
    if (webkit_hit_test_result_context_is_image(hit)) {
        auto stock = WEBKIT_CONTEXT_MENU_ACTION_DOWNLOAD_IMAGE_TO_DISK;
        for (auto *it = webkit_context_menu_get_items(menu); it; it = it->next) {
            auto *item = WEBKIT_CONTEXT_MENU_ITEM(it->data);
            if (webkit_context_menu_item_get_stock_action(item) == stock) {
                webkit_context_menu_remove(menu, item);
                break;
            }
        }
        webkit_context_menu_prepend(menu, webkit_context_menu_item_new_from_stock_action_with_label(stock, "Save image…"));
    }
    if (webkit_hit_test_result_context_is_link(hit)) {
        auto *label = webkit_hit_test_result_get_link_label(hit);
        if (label && *label)
            add("copy-link-text", "Copy link text", label);
    }
    if (webkit_hit_test_result_get_context(hit) & WEBKIT_HIT_TEST_RESULT_CONTEXT_SELECTION) {
        if (!webview_is_incognito(view)) {
            add("summarize", "Summarize selection");
            add("ask", "Ask AI about selection");
        }
        add("search", "Search with Kite");
    }
    return FALSE;
}

static GtkWidget *on_create_tab(WebKitWebView *web_view, WebKitNavigationAction *action, gpointer user_data) {
    WindowScope scope(GTK_WIDGET(web_view));
    WebKitURIRequest *req = webkit_navigation_action_get_request(action);
    const gchar *uri = req ? webkit_uri_request_get_uri(req) : nullptr;

    // WebKit starts the navigation itself in the view returned from this
    // signal, so don't load the URL a second time here. The view must also be
    // related to the one that requested the new window, and the return value
    // is transfer-full: the notebook already owns a reference, so hand WebKit
    // an extra one.
    WebKitWebView *created = create_tab_view(uri && *uri ? uri : KITE_NEWTAB_URL,
                                             webview_is_incognito(web_view), web_view, FALSE);
    return GTK_WIDGET(g_object_ref(created));
}

static WebKitWebView *create_tab_view(const gchar *url, gboolean incognito, WebKitWebView *related,
                                      gboolean load_url, gboolean select_tab, bool container) {
    if (!url || !*url)
        url = KITE_NEWTAB_URL;

    WebKitWebView *web_view;
    if (related) {
        container = g_object_get_data(G_OBJECT(related), "container") != nullptr;
        web_view = WEBKIT_WEB_VIEW(webkit_web_view_new_with_related_view(related));
    } else {
        WebKitWebsitePolicies *policies =
            webkit_website_policies_new_with_policies("autoplay", WEBKIT_AUTOPLAY_ALLOW, nullptr);
        if (incognito) {
            g_autoptr(WebKitWebContext) isolated = container ? new_private_context() : nullptr;
            auto *context = isolated ? isolated : get_incognito_context();
            web_view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", context,
                                                    "user-content-manager", adblock_private_content_manager(),
                                                    "website-policies", policies, NULL));
        } else {
            web_view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", app_webkit_context(),
                                                    "user-content-manager", adblock_content_manager(),
                                                    "website-policies", policies, NULL));
        }
        g_object_unref(policies);
    }
    g_object_set_data(G_OBJECT(web_view), "container", GINT_TO_POINTER(container));
    g_object_set_data(G_OBJECT(web_view), "is_incognito", GINT_TO_POINTER(incognito ? 1 : 0));
    g_object_set_data(G_OBJECT(web_view), "kite_tab_id", GINT_TO_POINTER(next_tab_id++));
    g_object_set_data_full(G_OBJECT(web_view), "kite_requested_url", g_strdup(url), g_free);
    tab_mark_active(web_view);
    g_signal_connect(web_view, "destroy", G_CALLBACK(on_tab_destroyed), nullptr);

    apply_webview_settings(web_view);
    apply_site_content(web_view, url);
    dark_mode_apply_webview_background(web_view);

    GtkWidget *tab_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *tab_favicon = gtk_image_new_from_icon_name("web-browser-symbolic", GTK_ICON_SIZE_MENU);
    gtk_widget_set_no_show_all(tab_favicon, TRUE);
    gtk_widget_set_valign(tab_favicon, GTK_ALIGN_CENTER);
    GtkWidget *tab_mute_icon = gtk_image_new_from_icon_name("audio-volume-muted-symbolic", GTK_ICON_SIZE_MENU);
    GtkWidget *tab_mute = gtk_button_new();
    gtk_button_set_image(GTK_BUTTON(tab_mute), tab_mute_icon);
    gtk_button_set_relief(GTK_BUTTON(tab_mute), GTK_RELIEF_NONE);
    gtk_widget_set_focus_on_click(tab_mute, FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(tab_mute), "tab-mute-btn");
    gtk_widget_set_no_show_all(tab_mute, TRUE);
    gtk_widget_set_valign(tab_mute, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(tab_mute, kite_tr("Tab is muted — click to unmute"));
    g_signal_connect(tab_mute, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
        tab_toggle_muted(WEBKIT_WEB_VIEW(data));
    }), web_view);

    GtkWidget *spinner = gtk_spinner_new();
    gtk_widget_set_no_show_all(spinner, TRUE);
    gtk_box_pack_start(GTK_BOX(tab_box), spinner, FALSE, FALSE, 0);
    g_signal_connect_object(web_view, "notify::is-loading",
                     G_CALLBACK(+[](WebKitWebView *view, GParamSpec *, GtkWidget *indicator) {
                         bool loading = webkit_web_view_is_loading(view);
                         g_object_set(indicator, "active", loading, "visible", loading, nullptr);
                         update_tab_visuals(view);
                     }), spinner, G_CONNECT_DEFAULT);

    GtkWidget *tab_label = gtk_label_new(incognito ? "Incognito" : "Loading...");
    gtk_label_set_ellipsize(GTK_LABEL(tab_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(tab_label), 18);
    gtk_label_set_width_chars(GTK_LABEL(tab_label), 10);
    g_object_set_data(G_OBJECT(web_view), "tab_label", tab_label);

    GtkWidget *close_btn = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(close_btn), GTK_RELIEF_NONE);

    g_object_set_data(G_OBJECT(web_view), "tab_box", tab_box);
    g_object_set_data(G_OBJECT(web_view), "tab_favicon", tab_favicon);
    g_object_set_data(G_OBJECT(web_view), "tab_mute", tab_mute);
    g_object_set_data(G_OBJECT(web_view), "tab_mute_icon", tab_mute_icon);
    g_object_set_data(G_OBJECT(web_view), "tab_close", close_btn);

    if (container) {
        auto *badge = gtk_label_new("◈");
        gtk_widget_set_tooltip_text(badge, "Container tab · isolated cookies");
        gtk_box_pack_start(GTK_BOX(tab_box), badge, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(tab_box), tab_favicon, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tab_box), tab_label, TRUE, TRUE, 0);
    auto *star = gtk_image_new_from_icon_name("starred-symbolic", GTK_ICON_SIZE_MENU);
    gtk_widget_set_no_show_all(star, TRUE);
    gtk_widget_set_tooltip_text(star, "Bookmarked");
    gtk_box_pack_start(GTK_BOX(tab_box), star, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(web_view), "tab_star", star);
    update_star(web_view);
    g_signal_connect(web_view, "notify::uri", G_CALLBACK(+[](WebKitWebView *view, GParamSpec *, gpointer) {
        WindowScope scope(GTK_WIDGET(view));
        apply_site_content(view, webkit_web_view_get_uri(view));
        update_star(view);
        if (!browser().app_origin.empty() && get_active_webview() == view)
            update_window_title(view);
    }), nullptr);
    gtk_box_pack_start(GTK_BOX(tab_box), tab_mute, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tab_box), close_btn, FALSE, FALSE, 0);

    g_signal_connect(web_view, "decide-policy", G_CALLBACK(on_site_response), nullptr);
    g_signal_connect(web_view, "load-changed", G_CALLBACK(on_load_changed), NULL);
    g_signal_connect(web_view, "load-failed", G_CALLBACK(on_load_failed), NULL);
    g_signal_connect(web_view, "load-failed-with-tls-errors", G_CALLBACK(on_load_failed_with_tls_errors), NULL);
    g_signal_connect(web_view, "web-process-terminated", G_CALLBACK(on_web_process_terminated), NULL);
    g_signal_connect(web_view, "permission-request", G_CALLBACK(on_permission_request), NULL);
    g_signal_connect(web_view, "notify::estimated-load-progress", G_CALLBACK(on_progress_changed), NULL);
    g_signal_connect(web_view, "notify::title", G_CALLBACK(on_title_changed), tab_label);
    g_signal_connect(web_view, "notify::is-playing-audio", G_CALLBACK(on_favicon_changed), NULL);
    g_signal_connect(web_view, "notify::favicon", G_CALLBACK(on_favicon_changed), NULL);
    g_signal_connect(web_view, "mouse-target-changed",
                     G_CALLBACK(+[](WebKitWebView *view, WebKitHitTestResult *hit, guint, gpointer) {
                         WindowScope scope(GTK_WIDGET(view));
                         update_link_preview(view, hit);
                     }), nullptr);
    attach_mouse_gestures(GTK_WIDGET(web_view));
    g_signal_connect(web_view, "context-menu", G_CALLBACK(page_menu), nullptr);
    g_signal_connect(web_view, "create", G_CALLBACK(on_create_tab), NULL);
    g_signal_connect(web_view, "focus-in-event", G_CALLBACK(on_webview_focus_in), NULL);
    g_signal_connect(tab_box, "button-press-event", G_CALLBACK(on_tab_box_button_press), web_view);

    connect_find_handlers(web_view);

    g_signal_connect(close_btn, "clicked", G_CALLBACK(on_tab_close_clicked), GTK_WIDGET(web_view));
    gtk_widget_show_all(tab_box);
    gtk_widget_show(GTK_WIDGET(web_view));

    gint index = gtk_notebook_append_page(GTK_NOTEBOOK(browser().notebook), GTK_WIDGET(web_view), tab_box);
    gtk_notebook_set_tab_reorderable(GTK_NOTEBOOK(browser().notebook), GTK_WIDGET(web_view), TRUE);
    if (select_tab)
        gtk_notebook_set_current_page(GTK_NOTEBOOK(browser().notebook), index);
    extensions_tab_event(web_view, "tabs.onCreated");
    g_signal_connect(web_view, "destroy", G_CALLBACK(+[](WebKitWebView *view, gpointer) {
        extensions_tab_event(view, "tabs.onRemoved");
    }), nullptr);
    if (load_url)
        webkit_web_view_load_uri(web_view, url);
    return web_view;
}

WebKitWebView *create_new_tab(const gchar *url) {
    return create_tab_view(url, FALSE, nullptr, TRUE, TRUE);
}

WebKitWebView *create_lazy_tab(const gchar *url) {
    if (!url || !*url)
        url = KITE_NEWTAB_URL;
    WebKitWebView *web_view = create_tab_view(url, FALSE, nullptr, FALSE, FALSE);
    if (!web_view)
        return nullptr;

    std::string title = tab_fallback_title_for_url(url);
    g_object_set_data_full(G_OBJECT(web_view), "kite_deferred_url", g_strdup(url), g_free);
    g_object_set_data_full(G_OBJECT(web_view), "kite_suspended_title", g_strdup(title.c_str()), g_free);

    GtkWidget *label = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_label"));
    if (label)
        gtk_label_set_text(GTK_LABEL(label), title.c_str());
    set_tab_suspended_style(web_view, true);
    update_tab_visuals(web_view);
    return web_view;
}

WebKitWebView *create_container_tab(const gchar *url) {
    return create_tab_view(url, TRUE, nullptr, TRUE, TRUE, true);
}

void create_incognito_tab(const gchar *url) {
    create_tab_view(url, TRUE, nullptr, TRUE, TRUE);
}

bool tab_is_pinned(WebKitWebView *web_view) {
    if (!web_view)
        return false;
    return GPOINTER_TO_INT(g_object_get_data(G_OBJECT(web_view), "kite_pinned")) != 0;
}

void tabs_enforce_pinned_order(GtkNotebook *notebook) {
    if (!notebook)
        return;
    std::vector<WebKitWebView *> pinned;
    gint pages = gtk_notebook_get_n_pages(notebook);
    for (gint i = 0; i < pages; i++) {
        GtkWidget *child = gtk_notebook_get_nth_page(notebook, i);
        if (child && WEBKIT_IS_WEB_VIEW(child) && tab_is_pinned(WEBKIT_WEB_VIEW(child)))
            pinned.push_back(WEBKIT_WEB_VIEW(child));
    }
    for (size_t i = 0; i < pinned.size(); i++) {
        if (gtk_notebook_page_num(notebook, GTK_WIDGET(pinned[i])) != (gint)i)
            gtk_notebook_reorder_child(notebook, GTK_WIDGET(pinned[i]), (gint)i);
    }
}

void tab_set_pinned(WebKitWebView *web_view, bool pinned) {
    if (!web_view)
        return;
    bool was_pinned = tab_is_pinned(web_view);
    g_object_set_data(G_OBJECT(web_view), "kite_pinned", GINT_TO_POINTER(pinned ? 1 : 0));

    GtkNotebook *notebook = notebook_for_webview(web_view);
    if (notebook) {
        gtk_notebook_set_tab_reorderable(notebook, GTK_WIDGET(web_view),
                                         !pinned && notebook == GTK_NOTEBOOK(browser().notebook));
        if (pinned) {
            gint target = 0;
            gint pages = gtk_notebook_get_n_pages(notebook);
            for (gint i = 0; i < pages; i++) {
                GtkWidget *child = gtk_notebook_get_nth_page(notebook, i);
                if (child && child != GTK_WIDGET(web_view) && WEBKIT_IS_WEB_VIEW(child) &&
                    tab_is_pinned(WEBKIT_WEB_VIEW(child)))
                    target++;
            }
            gtk_notebook_reorder_child(notebook, GTK_WIDGET(web_view), target);
        } else {
            gint target = 0;
            gint pages = gtk_notebook_get_n_pages(notebook);
            for (gint i = 0; i < pages; i++) {
                GtkWidget *child = gtk_notebook_get_nth_page(notebook, i);
                if (child && child != GTK_WIDGET(web_view) && WEBKIT_IS_WEB_VIEW(child) &&
                    tab_is_pinned(WEBKIT_WEB_VIEW(child)))
                    target++;
            }
            gtk_notebook_reorder_child(notebook, GTK_WIDGET(web_view), target);
        }
    }
    update_tab_visuals(web_view);
    if (was_pinned != pinned)
        save_browser_session();
}

void tab_toggle_pinned(WebKitWebView *web_view) {
    if (web_view)
        tab_set_pinned(web_view, !tab_is_pinned(web_view));
}

void tab_duplicate(WebKitWebView *web_view) {
    if (!web_view)
        return;
    const gchar *uri = tab_effective_uri(web_view);
    create_tab_view(uri && *uri ? uri : KITE_NEWTAB_URL, webview_is_incognito(web_view), nullptr, TRUE, TRUE,
                    g_object_get_data(G_OBJECT(web_view), "container") != nullptr);
}

void tab_copy_url(WebKitWebView *web_view) {
    if (!web_view)
        return;
    const gchar *uri = tab_effective_uri(web_view);
    if (!uri || !*uri)
        return;
    GtkClipboard *clipboard = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    if (clipboard)
        gtk_clipboard_set_text(clipboard, uri, -1);
}

void tab_toggle_muted(WebKitWebView *web_view) {
    if (!web_view)
        return;
    webkit_web_view_set_is_muted(web_view, !webkit_web_view_get_is_muted(web_view));
    update_tab_visuals(web_view);
}

static std::vector<WebKitWebView *> notebook_views(GtkNotebook *notebook) {
    std::vector<WebKitWebView *> views;
    if (!notebook)
        return views;
    gint pages = gtk_notebook_get_n_pages(notebook);
    for (gint i = 0; i < pages; i++) {
        GtkWidget *child = gtk_notebook_get_nth_page(notebook, i);
        if (child && WEBKIT_IS_WEB_VIEW(child))
            views.push_back(WEBKIT_WEB_VIEW(child));
    }
    return views;
}

void tab_close_others(WebKitWebView *web_view) {
    if (!web_view)
        return;
    GtkNotebook *notebook = notebook_for_webview(web_view);
    if (!notebook)
        return;

    std::vector<WebKitWebView *> targets;
    for (WebKitWebView *view : notebook_views(notebook)) {
        if (view != web_view && !tab_is_pinned(view))
            targets.push_back(view);
    }
    for (WebKitWebView *view : targets)
        close_tab(view);
    activate_webview(web_view);
}

void tab_close_to_right(WebKitWebView *web_view) {
    if (!web_view)
        return;
    GtkNotebook *notebook = notebook_for_webview(web_view);
    if (!notebook)
        return;

    gint page = gtk_notebook_page_num(notebook, GTK_WIDGET(web_view));
    if (page < 0)
        return;

    std::vector<WebKitWebView *> targets;
    gint pages = gtk_notebook_get_n_pages(notebook);
    for (gint i = page + 1; i < pages; i++) {
        GtkWidget *child = gtk_notebook_get_nth_page(notebook, i);
        if (child && WEBKIT_IS_WEB_VIEW(child) && !tab_is_pinned(WEBKIT_WEB_VIEW(child)))
            targets.push_back(WEBKIT_WEB_VIEW(child));
    }
    for (auto it = targets.rbegin(); it != targets.rend(); ++it)
        close_tab(*it);
    activate_webview(web_view);
}

void close_tab(WebKitWebView *web_view) {
    WindowScope scope(GTK_WIDGET(web_view));
    if (!web_view)
        return;

    GtkNotebook *notebook = notebook_for_webview(web_view);
    if (!notebook)
        return;

    expand_group(web_view);
    remember_closed_tab(web_view);

    gint page_num = gtk_notebook_page_num(notebook, GTK_WIDGET(web_view));
    gboolean removed = FALSE;
    if (page_num >= 0) {
        gtk_notebook_remove_page(notebook, page_num);
        removed = TRUE;
    }

    split_view_after_tab_removed(notebook);
    release_incognito_context_if_unused();
    save_browser_session();

    gint remaining = 0;
    if (browser().notebook)
        remaining += gtk_notebook_get_n_pages(GTK_NOTEBOOK(browser().notebook));
    if (browser().split_notebook)
        remaining += gtk_notebook_get_n_pages(GTK_NOTEBOOK(browser().split_notebook));
    if (removed && remaining == 0 && browser().main_window)
        gtk_widget_destroy(browser().main_window);
}

int tab_id_for_webview(WebKitWebView *web_view) {
    if (!web_view)
        return 0;
    return GPOINTER_TO_INT(g_object_get_data(G_OBJECT(web_view), "kite_tab_id"));
}

WebKitWebView *tab_webview_for_id(int id) {
    if (!browser().notebook || id <= 0)
        return nullptr;

    auto find_in = [&](GtkWidget *notebook_widget) -> WebKitWebView * {
        if (!notebook_widget)
            return nullptr;
        gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(notebook_widget));
        for (gint i = 0; i < pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(notebook_widget), i);
            if (child && WEBKIT_IS_WEB_VIEW(child) && tab_id_for_webview(WEBKIT_WEB_VIEW(child)) == id)
                return WEBKIT_WEB_VIEW(child);
        }
        return nullptr;
    };

    if (WebKitWebView *view = find_in(browser().notebook))
        return view;
    return find_in(browser().split_notebook);
}

std::vector<KiteTabInfo> tabs_list() {
    std::vector<KiteTabInfo> tabs;
    if (!browser().notebook)
        return tabs;

    WebKitWebView *active = get_active_webview();
    int index = 0;

    auto append_notebook = [&](GtkWidget *notebook_widget) {
        if (!notebook_widget)
            return;
        gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(notebook_widget));
        for (gint i = 0; i < pages; i++) {
            GtkWidget *child = gtk_notebook_get_nth_page(GTK_NOTEBOOK(notebook_widget), i);
            if (!child || !WEBKIT_IS_WEB_VIEW(child))
                continue;
            WebKitWebView *web_view = WEBKIT_WEB_VIEW(child);
            KiteTabInfo info;
            info.id = tab_id_for_webview(web_view);
            info.index = index++;
            info.active = web_view == active;
            info.incognito = webview_is_incognito(web_view) != FALSE;
            info.pinned = tab_is_pinned(web_view);
            info.muted = webkit_web_view_get_is_muted(web_view) != FALSE;
            info.suspended = tab_is_suspended(web_view);
            const gchar *uri = tab_effective_uri(web_view);
            const gchar *title = tab_effective_title(web_view);
            info.url = uri ? uri : "";
            info.title = title ? title : "";
            tabs.push_back(info);
        }
    };

    append_notebook(browser().notebook);
    append_notebook(browser().split_notebook);
    return tabs;
}

bool tab_activate_id(int id) {
    WebKitWebView *web_view = tab_webview_for_id(id);
    if (!web_view)
        return false;
    return activate_webview(web_view);
}

bool tab_close_id(int id) {
    WebKitWebView *web_view = tab_webview_for_id(id);
    if (!web_view)
        return false;
    close_tab(web_view);
    return true;
}

GtkWidget *tabs_build_recently_closed_menu() {
    GtkWidget *menu = gtk_menu_new();
    auto closed_wins = session_closed_windows();
    auto closed_tabs = session_closed_tabs();

    if (closed_wins.empty() && closed_tabs.empty()) {
        GtkWidget *empty = gtk_menu_item_new_with_label(kite_tr("No recently closed tabs or windows"));
        gtk_widget_set_sensitive(empty, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), empty);
        return menu;
    }

    if (!closed_wins.empty()) {
        GtkWidget *hdr = gtk_menu_item_new_with_label(kite_tr("Closed windows"));
        gtk_widget_set_sensitive(hdr, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), hdr);
        size_t limit = std::min<size_t>(closed_wins.size(), 5);
        for (size_t i = 0; i < limit; ++i) {
            const auto &w = closed_wins[i].window.tabs;
            std::string first = w.urls.empty() ? "" : url_host(w.urls.front());
            if (first.empty() && !w.urls.empty())
                first = w.urls.front();
            g_autofree gchar *label = g_strdup_printf(
                "%s (%zu %s)%s%s", kite_tr("Window"), w.urls.size(),
                w.urls.size() == 1 ? kite_tr("tab") : kite_tr("tabs"),
                first.empty() ? "" : " — ", first.c_str());
            GtkWidget *item = gtk_menu_item_new_with_label(label);
            g_signal_connect(item, "activate", G_CALLBACK(+[](GtkMenuItem *, gpointer data) {
                reopen_closed_window_at(GPOINTER_TO_SIZE(data));
            }), GSIZE_TO_POINTER(i));
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
        }
        if (!closed_tabs.empty())
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    }

    if (!closed_tabs.empty()) {
        GtkWidget *hdr = gtk_menu_item_new_with_label(kite_tr("Closed tabs"));
        gtk_widget_set_sensitive(hdr, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), hdr);
        size_t limit = std::min<size_t>(closed_tabs.size(), 10);
        for (size_t i = 0; i < limit; ++i) {
            std::string label = closed_tabs[i].title.empty() ? closed_tabs[i].url : closed_tabs[i].title;
            if (label.size() > 54)
                label = label.substr(0, 51) + "...";
            GtkWidget *item = gtk_menu_item_new_with_label(label.c_str());
            gtk_widget_set_tooltip_text(item, closed_tabs[i].url.c_str());
            g_signal_connect(item, "activate", G_CALLBACK(+[](GtkMenuItem *, gpointer data) {
                reopen_closed_tab_at(GPOINTER_TO_SIZE(data));
            }), GSIZE_TO_POINTER(i));
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
        }
    }

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    GtkWidget *clear_item = gtk_menu_item_new_with_label(kite_tr("Clear recently closed"));
    g_signal_connect(clear_item, "activate", G_CALLBACK(+[](GtkMenuItem *, gpointer) {
        session_clear_closed_history();
        browser().closed_tabs.clear();
    }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), clear_item);
    return menu;
}

void show_tab_overview() {
    if (!browser().main_window)
        return;

    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        kite_tr("Tab overview"), GTK_WINDOW(browser().main_window),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        kite_tr("Close"), GTK_RESPONSE_CLOSE, nullptr);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 920, 600);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(content), 14);
    gtk_box_set_spacing(GTK_BOX(content), 10);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(search), kite_tr("Search open tabs by title or URL…"));
    gtk_box_pack_start(GTK_BOX(top), search, TRUE, TRUE, 0);

    GtkWidget *count_lbl = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(count_lbl), "dim-label");
    gtk_box_pack_start(GTK_BOX(top), count_lbl, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), top, FALSE, FALSE, 0);

    GtkWidget *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget *flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 4);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flow), 2);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 12);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 12);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_widget_set_valign(flow, GTK_ALIGN_START);
    gtk_container_add(GTK_CONTAINER(scroll), flow);
    gtk_box_pack_start(GTK_BOX(content), scroll, TRUE, TRUE, 0);

    GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    auto closed_tabs = session_closed_tabs();
    auto closed_wins = session_closed_windows();
    if (!closed_tabs.empty()) {
        GtkWidget *btn_rt = gtk_button_new_with_label(kite_tr("Reopen closed tab (Ctrl+Shift+T)"));
        g_signal_connect(btn_rt, "clicked", G_CALLBACK(+[](GtkButton *, gpointer dlg) {
            gtk_dialog_response(GTK_DIALOG(dlg), GTK_RESPONSE_CLOSE);
            reopen_last_closed_tab();
        }), dialog);
        gtk_box_pack_start(GTK_BOX(footer), btn_rt, FALSE, FALSE, 0);
    }
    if (!closed_wins.empty()) {
        GtkWidget *btn_rw = gtk_button_new_with_label(kite_tr("Restore closed window (Ctrl+Shift+N)"));
        g_signal_connect(btn_rw, "clicked", G_CALLBACK(+[](GtkButton *, gpointer dlg) {
            gtk_dialog_response(GTK_DIALOG(dlg), GTK_RESPONSE_CLOSE);
            reopen_last_closed_window();
        }), dialog);
        gtk_box_pack_start(GTK_BOX(footer), btn_rw, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(content), footer, FALSE, FALSE, 0);

    struct OverviewState {
        GtkWidget *dialog = nullptr;
        GtkWidget *flow = nullptr;
        GtkWidget *search = nullptr;
        GtkWidget *count_lbl = nullptr;
        int first_visible_id = 0;
    };
    auto *st = new OverviewState{dialog, flow, search, count_lbl, 0};
    g_object_set_data_full(G_OBJECT(dialog), "kite-overview-state", st,
                           [](gpointer p) { delete static_cast<OverviewState *>(p); });

    auto populate = [](OverviewState *state) {
        GList *children = gtk_container_get_children(GTK_CONTAINER(state->flow));
        for (GList *l = children; l; l = l->next)
            gtk_widget_destroy(GTK_WIDGET(l->data));
        g_list_free(children);

        const gchar *raw_q = gtk_entry_get_text(GTK_ENTRY(state->search));
        g_autofree gchar *q_lower = g_utf8_strdown(raw_q ? raw_q : "", -1);
        std::string needle = q_lower ? q_lower : "";

        auto tabs = tabs_list();
        size_t shown = 0;
        state->first_visible_id = 0;

        for (const auto &info : tabs) {
            g_autofree gchar *t_low = g_utf8_strdown(info.title.c_str(), -1);
            g_autofree gchar *u_low = g_utf8_strdown(info.url.c_str(), -1);
            std::string hay = std::string(t_low ? t_low : "") + " " + (u_low ? u_low : "");
            if (!needle.empty() && hay.find(needle) == std::string::npos)
                continue;

            if (state->first_visible_id == 0)
                state->first_visible_id = info.id;
            ++shown;

            WebKitWebView *view = tab_webview_for_id(info.id);
            bool playing = view && webkit_web_view_is_playing_audio(view);

            GtkWidget *card_frame = gtk_frame_new(nullptr);
            gtk_frame_set_shadow_type(GTK_FRAME(card_frame), GTK_SHADOW_IN);
            GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
            gtk_container_set_border_width(GTK_CONTAINER(card), 8);
            gtk_container_add(GTK_CONTAINER(card_frame), card);

            // Header row: title + audio/mute toggle + close button
            GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
            std::string title_str = info.title.empty() ? (info.url.empty() ? "New Tab" : info.url) : info.title;
            GtkWidget *title_lbl = gtk_label_new(title_str.c_str());
            gtk_label_set_ellipsize(GTK_LABEL(title_lbl), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(title_lbl), 24);
            gtk_label_set_xalign(GTK_LABEL(title_lbl), 0.0f);
            if (info.active) {
                g_autofree gchar *esc = g_markup_escape_text(title_str.c_str(), -1);
                g_autofree gchar *mk = g_strdup_printf("<b>%s</b>", esc);
                gtk_label_set_markup(GTK_LABEL(title_lbl), mk);
            }
            gtk_box_pack_start(GTK_BOX(hdr), title_lbl, TRUE, TRUE, 0);

            if (playing || info.muted) {
                GtkWidget *mbtn = gtk_button_new_from_icon_name(
                    info.muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic",
                    GTK_ICON_SIZE_MENU);
                gtk_button_set_relief(GTK_BUTTON(mbtn), GTK_RELIEF_NONE);
                gtk_widget_set_tooltip_text(mbtn, info.muted ? kite_tr("Unmute tab") : kite_tr("Mute tab"));
                g_object_set_data(G_OBJECT(mbtn), "kite-tab-id", GINT_TO_POINTER(info.id));
                g_signal_connect(mbtn, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer) {
                    int tid = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "kite-tab-id"));
                    if (auto *v = tab_webview_for_id(tid)) {
                        tab_toggle_muted(v);
                        bool now_muted = webkit_web_view_get_is_muted(v) != FALSE;
                        gtk_button_set_image(btn, gtk_image_new_from_icon_name(
                            now_muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic",
                            GTK_ICON_SIZE_MENU));
                    }
                }), nullptr);
                gtk_box_pack_start(GTK_BOX(hdr), mbtn, FALSE, FALSE, 0);
            }

            GtkWidget *xbtn = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
            gtk_button_set_relief(GTK_BUTTON(xbtn), GTK_RELIEF_NONE);
            gtk_widget_set_tooltip_text(xbtn, kite_tr("Close tab"));
            g_object_set_data(G_OBJECT(xbtn), "kite-tab-id", GINT_TO_POINTER(info.id));
            g_object_set_data(G_OBJECT(xbtn), "kite-overview-card", card_frame);
            g_signal_connect(xbtn, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer dlg) {
                int tid = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "kite-tab-id"));
                auto *frame = GTK_WIDGET(g_object_get_data(G_OBJECT(btn), "kite-overview-card"));
                tab_close_id(tid);
                if (frame) {
                    GtkWidget *parent = gtk_widget_get_parent(frame);
                    if (parent)
                        gtk_widget_destroy(parent);
                }
                if (tabs_list().empty())
                    gtk_dialog_response(GTK_DIALOG(dlg), GTK_RESPONSE_CLOSE);
            }), state->dialog);
            gtk_box_pack_start(GTK_BOX(hdr), xbtn, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(card), hdr, FALSE, FALSE, 0);

            // Preview thumbnail button (click to activate tab)
            GtkWidget *thumb_btn = gtk_button_new();
            gtk_button_set_relief(GTK_BUTTON(thumb_btn), GTK_RELIEF_NONE);
            GtkWidget *thumb_img = nullptr;
            GdkPixbuf *cached = view ? static_cast<GdkPixbuf *>(g_object_get_data(G_OBJECT(view), "kite_tab_thumb"))
                                     : nullptr;
            if (cached && !info.incognito) {
                thumb_img = gtk_image_new_from_pixbuf(cached);
            } else {
                const char *fallback_icon = info.incognito ? "user-invisible-symbolic"
                                          : info.suspended ? "weather-clear-night-symbolic"
                                                           : "web-browser-symbolic";
                thumb_img = gtk_image_new_from_icon_name(fallback_icon, GTK_ICON_SIZE_DIALOG);
            }
            gtk_widget_set_size_request(thumb_img, 200, 124);
            gtk_container_add(GTK_CONTAINER(thumb_btn), thumb_img);
            if (view && !info.incognito && !info.suspended)
                capture_tab_thumbnail(view, thumb_img);

            g_object_set_data(G_OBJECT(thumb_btn), "kite-tab-id", GINT_TO_POINTER(info.id));
            g_signal_connect(thumb_btn, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer dlg) {
                int tid = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "kite-tab-id"));
                tab_activate_id(tid);
                gtk_dialog_response(GTK_DIALOG(dlg), GTK_RESPONSE_CLOSE);
            }), state->dialog);
            gtk_box_pack_start(GTK_BOX(card), thumb_btn, TRUE, TRUE, 0);

            // Meta line: host + badges
            std::string meta = url_host(info.url);
            if (meta.empty())
                meta = info.url;
            if (info.active)
                meta += " · Active";
            if (info.pinned)
                meta += " · Pinned";
            if (info.incognito)
                meta += " · Incognito";
            if (info.suspended)
                meta += " · Sleeping";
            GtkWidget *meta_lbl = gtk_label_new(meta.c_str());
            gtk_label_set_ellipsize(GTK_LABEL(meta_lbl), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(meta_lbl), 28);
            gtk_label_set_xalign(GTK_LABEL(meta_lbl), 0.0f);
            gtk_style_context_add_class(gtk_widget_get_style_context(meta_lbl), "dim-label");
            gtk_box_pack_start(GTK_BOX(card), meta_lbl, FALSE, FALSE, 0);

            gtk_flow_box_insert(GTK_FLOW_BOX(state->flow), card_frame, -1);
        }

        g_autofree gchar *cnt = g_strdup_printf("%zu / %zu %s", shown, tabs.size(),
                                                tabs.size() == 1 ? kite_tr("tab") : kite_tr("tabs"));
        gtk_label_set_text(GTK_LABEL(state->count_lbl), cnt);
        gtk_widget_show_all(state->flow);
    };

    populate(st);

    g_signal_connect(search, "search-changed", G_CALLBACK(+[](GtkSearchEntry *, gpointer data) {
        auto *state = static_cast<OverviewState *>(data);
        // Re-run filter by emitting populate via stored function pointer.
        auto fn = reinterpret_cast<void (*)(OverviewState *)>(
            g_object_get_data(G_OBJECT(state->dialog), "kite-overview-populate"));
        if (fn)
            fn(state);
    }), st);
    g_object_set_data(G_OBJECT(dialog), "kite-overview-populate",
                      reinterpret_cast<gpointer>(static_cast<void (*)(OverviewState *)>(populate)));

    g_signal_connect(search, "activate", G_CALLBACK(+[](GtkEntry *, gpointer data) {
        auto *state = static_cast<OverviewState *>(data);
        if (state->first_visible_id > 0) {
            tab_activate_id(state->first_visible_id);
            gtk_dialog_response(GTK_DIALOG(state->dialog), GTK_RESPONSE_CLOSE);
        }
    }), st);

    gtk_widget_show_all(content);
    gtk_widget_grab_focus(search);
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}
