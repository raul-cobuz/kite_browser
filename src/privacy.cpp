#include "privacy.h"

#include <glib.h>
#include <sqlite3.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <unordered_set>

#include "adblock.h"
#include "app_context.h"
#include "browser_window.h"
#include "dark_mode.h"
#include "history.h"
#include "ini_store.h"
#include "kite_urls.h"
#include "profile.h"
#include "session.h"
#include "settings.h"
#include "tabs.h"
#include "tracking_protection.h"
#include "url_utils.h"

static std::string shown_host;

typedef struct {
    gchar *host;
    GList *fetched;
} SiteClearRequest;

static std::string view_host(WebKitWebView *web_view) {
    if (!web_view)
        return "";
    const gchar *uri = webkit_web_view_get_uri(web_view);
    if (!uri || !(g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://")))
        return "";
    return url_host(uri);
}

static void set_status(const gchar *text) {
    if (browser().status_label)
        gtk_label_set_text(GTK_LABEL(browser().status_label), text ? text : "");
}

static void free_website_data(gpointer data) {
    webkit_website_data_unref((WebKitWebsiteData *)data);
}

static WebKitWebsiteDataTypes persisted_types() {
    return (WebKitWebsiteDataTypes)(WEBKIT_WEBSITE_DATA_MEMORY_CACHE | WEBKIT_WEBSITE_DATA_DISK_CACHE |
                                    WEBKIT_WEBSITE_DATA_OFFLINE_APPLICATION_CACHE |
                                    WEBKIT_WEBSITE_DATA_SESSION_STORAGE | WEBKIT_WEBSITE_DATA_LOCAL_STORAGE |
                                    WEBKIT_WEBSITE_DATA_WEBSQL_DATABASES |
                                    WEBKIT_WEBSITE_DATA_INDEXEDDB_DATABASES | WEBKIT_WEBSITE_DATA_COOKIES |
                                    WEBKIT_WEBSITE_DATA_ITP | WEBKIT_WEBSITE_DATA_SERVICE_WORKER_REGISTRATIONS |
                                    WEBKIT_WEBSITE_DATA_DOM_CACHE);
}

void privacy_apply_context(WebKitWebContext *context) {
    if (!context)
        return;

    WebKitWebsiteDataManager *manager = webkit_web_context_get_website_data_manager(context);
    WebKitCookieManager *cookies = webkit_web_context_get_cookie_manager(context);
    if (cookies) {
        // WebKitGTK keeps cookies in memory unless persistent storage is
        // configured. Without this every launch looks like a brand-new browser
        // to sites, which makes Google in particular treat searches as bot
        // traffic. Ephemeral (incognito) contexts keep their in-memory store.
        if (!manager || !webkit_website_data_manager_is_ephemeral(manager)) {
            gchar *path = g_build_filename(profile_data_dir(), "cookies.sqlite", nullptr);
            gchar *dir = g_path_get_dirname(path);
            g_mkdir_with_parents(dir, 0700);
            g_free(dir);
            webkit_cookie_manager_set_persistent_storage(cookies, path, WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
            g_free(path);
        }
        webkit_cookie_manager_set_accept_policy(cookies, WEBKIT_COOKIE_POLICY_ACCEPT_NO_THIRD_PARTY);
    }

    if (manager)
        webkit_website_data_manager_set_itp_enabled(manager, TRUE);
}

static GList *fetch_website_data_sync(WebKitWebsiteDataManager *manager, WebKitWebsiteDataTypes types);
static bool clear_website_data_sync(WebKitWebsiteDataManager *manager, WebKitWebsiteDataTypes types, GTimeSpan timespan,
                                    std::string &error_out);
static bool remove_website_data_sync(WebKitWebsiteDataManager *manager, WebKitWebsiteDataTypes types, GList *items,
                                     std::string &error_out);
static bool name_matches_site(const gchar *name, const gchar *host);

void privacy_clear_on_exit() {
    if (!settings_clear_on_exit())
        return;

    ClearOnExitConfig cfg = settings_clear_on_exit_config();
    std::vector<std::string> keep_hosts = settings_clear_exception_hosts();

    if (cfg.history && history_is_ready())
        history_clear();
    if (cfg.downloads && history_is_ready())
        download_db_clear_all();
    if (cfg.session_tabs) {
        session_clear();
        session_clear_closed_history();
    }

    WebKitWebsiteDataTypes cache_types = static_cast<WebKitWebsiteDataTypes>(0);
    if (cfg.cache) {
        cache_types = static_cast<WebKitWebsiteDataTypes>(
            WEBKIT_WEBSITE_DATA_MEMORY_CACHE | WEBKIT_WEBSITE_DATA_DISK_CACHE |
            WEBKIT_WEBSITE_DATA_OFFLINE_APPLICATION_CACHE | WEBKIT_WEBSITE_DATA_DOM_CACHE);
    }

    WebKitWebsiteDataTypes site_state_types = static_cast<WebKitWebsiteDataTypes>(0);
    if (cfg.cookies)
        site_state_types = static_cast<WebKitWebsiteDataTypes>(site_state_types | WEBKIT_WEBSITE_DATA_COOKIES);
    if (cfg.local_storage) {
        site_state_types = static_cast<WebKitWebsiteDataTypes>(
            site_state_types | WEBKIT_WEBSITE_DATA_SESSION_STORAGE | WEBKIT_WEBSITE_DATA_LOCAL_STORAGE |
            WEBKIT_WEBSITE_DATA_WEBSQL_DATABASES | WEBKIT_WEBSITE_DATA_INDEXEDDB_DATABASES |
            WEBKIT_WEBSITE_DATA_ITP | WEBKIT_WEBSITE_DATA_SERVICE_WORKER_REGISTRATIONS);
    }

    if (!cache_types && !site_state_types)
        return;

    WebKitWebContext *ctx = app_webkit_context();
    WebKitWebsiteDataManager *manager = ctx ? webkit_web_context_get_website_data_manager(ctx) : nullptr;
    if (!manager)
        return;

    if (keep_hosts.empty() || !site_state_types) {
        WebKitWebsiteDataTypes combined = static_cast<WebKitWebsiteDataTypes>(cache_types | site_state_types);
        std::string err;
        if (!clear_website_data_sync(manager, combined, 0, err))
            g_printerr("[Kite] Could not clear site data on exit: %s\n", err.c_str());
        else
            g_print("[Kite] Selected site data cleared on exit.\n");
        return;
    }

    if (cache_types) {
        std::string err;
        clear_website_data_sync(manager, cache_types, 0, err);
    }

    GList *fetched = fetch_website_data_sync(manager, site_state_types);
    GList *to_remove = nullptr;
    for (GList *item = fetched; item; item = item->next) {
        auto *data = static_cast<WebKitWebsiteData *>(item->data);
        const gchar *name = webkit_website_data_get_name(data);
        bool keep = false;
        for (const auto &kh : keep_hosts) {
            if (name_matches_site(name, kh.c_str())) {
                keep = true;
                break;
            }
        }
        if (!keep)
            to_remove = g_list_prepend(to_remove, data);
    }
    if (to_remove) {
        std::string err;
        if (!remove_website_data_sync(manager, site_state_types, to_remove, err))
            g_printerr("[Kite] Could not clear non-whitelisted site data on exit: %s\n", err.c_str());
        g_list_free(to_remove);
    }
    g_list_free_full(fetched, free_website_data);
}

static bool name_matches_site(const gchar *name, const gchar *host) {
    if (!name || !*name || !host || !*host)
        return false;

    std::string candidate = name;
    if (candidate.rfind("http://", 0) == 0 || candidate.rfind("https://", 0) == 0) {
        std::string parsed = url_host(candidate);
        if (!parsed.empty())
            candidate = parsed;
    }
    while (!candidate.empty() && candidate[0] == '.')
        candidate.erase(0, 1);

    if (candidate == host)
        return true;
    if (candidate.size() <= std::string(host).size())
        return false;
    size_t offset = candidate.size() - std::string(host).size();
    return candidate.compare(offset, std::string::npos, host) == 0 && candidate[offset - 1] == '.';
}

static void on_site_data_removed(GObject *source, GAsyncResult *res, gpointer user_data) {
    SiteClearRequest *request = (SiteClearRequest *)user_data;
    GError *error = nullptr;
    gboolean ok = webkit_website_data_manager_remove_finish(WEBKIT_WEBSITE_DATA_MANAGER(source), res, &error);

    if (ok) {
        gchar *text = g_strdup_printf("Cookies and site data cleared for %s.", request->host);
        set_status(text);
        g_free(text);
    } else {
        gchar *text = g_strdup_printf("Could not clear data for %s: %s", request->host,
                                      error ? error->message : "unknown error");
        set_status(text);
        g_free(text);
        if (error)
            g_error_free(error);
    }

    g_list_free_full(request->fetched, free_website_data);
    g_free(request->host);
    g_free(request);
}

static void on_site_data_fetched(GObject *source, GAsyncResult *res, gpointer user_data) {
    SiteClearRequest *request = (SiteClearRequest *)user_data;
    WebKitWebsiteDataManager *manager = WEBKIT_WEBSITE_DATA_MANAGER(source);
    GError *error = nullptr;
    GList *fetched = webkit_website_data_manager_fetch_finish(manager, res, &error);

    if (error) {
        gchar *text = g_strdup_printf("Could not read site data for %s.", request->host);
        set_status(text);
        g_free(text);
        g_error_free(error);
        g_free(request->host);
        g_free(request);
        return;
    }

    GList *matches = nullptr;
    for (GList *item = fetched; item; item = item->next) {
        WebKitWebsiteData *data = (WebKitWebsiteData *)item->data;
        if (name_matches_site(webkit_website_data_get_name(data), request->host))
            matches = g_list_prepend(matches, data);
    }

    if (!matches) {
        gchar *text = g_strdup_printf("No cookies or site data found for %s.", request->host);
        set_status(text);
        g_free(text);
        g_list_free_full(fetched, free_website_data);
        g_free(request->host);
        g_free(request);
        return;
    }

    request->fetched = fetched;
    webkit_website_data_manager_remove(manager, WEBKIT_WEBSITE_DATA_ALL, matches, nullptr, on_site_data_removed,
                                       request);
    g_list_free(matches);
}

static void on_clear_site_data_clicked(GtkButton *button, gpointer user_data) {
    WebKitWebView *web_view = get_active_webview();
    std::string host = view_host(web_view);
    if (host.empty())
        return;

    GtkWidget *parent = browser().main_window ? browser().main_window : nullptr;
    GtkWidget *dialog = gtk_message_dialog_new(
        parent ? GTK_WINDOW(parent) : nullptr,
        (GtkDialogFlags)(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT), GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
        "Clear cookies and site data for %s?", host.c_str());
    gtk_message_dialog_format_secondary_text(
        GTK_MESSAGE_DIALOG(dialog),
        "This will permanently remove cookies, local storage, IndexedDB, service workers, and cached files stored by %s.",
        host.c_str());
    gtk_dialog_add_buttons(GTK_DIALOG(dialog), "_Cancel", GTK_RESPONSE_CANCEL, "_Clear", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
    gint response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    if (response != GTK_RESPONSE_ACCEPT)
        return;

    WebKitWebsiteDataManager *manager =
        webkit_web_context_get_website_data_manager(webkit_web_view_get_context(web_view));
    if (!manager) {
        set_status("Site data is unavailable for this page.");
        return;
    }

    gchar *text = g_strdup_printf("Clearing cookies and site data for %s...", host.c_str());
    set_status(text);
    g_free(text);

    SiteClearRequest *request = g_new0(SiteClearRequest, 1);
    request->host = g_strdup(host.c_str());
    webkit_website_data_manager_fetch(manager, WEBKIT_WEBSITE_DATA_ALL, nullptr, on_site_data_fetched, request);
}

void apply_site_content(WebKitWebView *view, const char *uri) {
    std::string host;
    if (uri && !webview_is_incognito(view) && (g_str_has_prefix(uri, "https://") || g_str_has_prefix(uri, "http://")))
        host = url_host(uri);
    auto *prefs = webkit_web_view_get_settings(view);
    webkit_settings_set_enable_javascript(prefs, site_content_enabled("disable_javascript", host));
    webkit_settings_set_auto_load_images(prefs, site_content_enabled("disable_images", host));
}

static void content_changed(GtkSwitch *control, GParamSpec *, gpointer) {
    auto *view = get_active_webview();
    if (browser().updating_controls || !view || webview_is_incognito(view))
        return;
    auto host = view_host(view);
    if (host.empty())
        return;
    auto feature = GTK_WIDGET(control) == browser().javascript_switch ? "disable_javascript" : "disable_images";
    set_site_content(feature, host, gtk_switch_get_active(control));
    for (auto *window : browser_windows()) {
        WindowScope scope(window->main_window);
        for (auto *book : {window->notebook, window->split_notebook}) {
            if (!book)
                continue;
            for (int i = 0; i < gtk_notebook_get_n_pages(GTK_NOTEBOOK(book)); ++i) {
                auto *tab = WEBKIT_WEB_VIEW(gtk_notebook_get_nth_page(GTK_NOTEBOOK(book), i));
                if (!webview_is_incognito(tab) && view_host(tab) == host) {
                    apply_site_content(tab, webkit_web_view_get_uri(tab));
                    webkit_web_view_reload(tab);
                }
            }
        }
        update_privacy_button(get_active_webview());
    }
}

void update_privacy_button(WebKitWebView *web_view) {
    if (!browser().privacy_button || !browser().global_switch || !browser().site_switch)
        return;

    WebKitWebView *view = web_view ? web_view : get_active_webview();
    gboolean incognito = webview_is_incognito(view);
    std::string host = view_host(view);

    if (shown_host != host) {
        shown_host = host;
        set_status("");
    }

    gboolean global = settings_block_ads();
    gboolean site_allowed = !host.empty() && settings_site_adblock_enabled(host.c_str());
    gboolean site_dark = !host.empty() && settings_site_dark_mode_enabled(host.c_str());

    browser().updating_controls = true;
    gtk_switch_set_active(GTK_SWITCH(browser().https_switch), https_only());
    gtk_widget_set_sensitive(browser().http_switch, !incognito && !host.empty());
    gtk_switch_set_active(GTK_SWITCH(browser().http_switch), !incognito && http_allowed(host));
    gtk_widget_set_sensitive(browser().https_switch, !incognito);
    for (auto *control : {browser().javascript_switch, browser().images_switch}) {
        auto feature = control == browser().javascript_switch ? "disable_javascript" : "disable_images";
        gtk_widget_set_sensitive(control, !incognito && !host.empty());
        gtk_switch_set_active(GTK_SWITCH(control), incognito || site_content_enabled(feature, host));
    }
    gtk_switch_set_active(GTK_SWITCH(browser().global_switch), global);
    if (incognito)
        gtk_switch_set_active(GTK_SWITCH(browser().site_switch), global);
    else
        gtk_switch_set_active(GTK_SWITCH(browser().site_switch), site_allowed);
    if (browser().site_dark_switch)
        gtk_switch_set_active(GTK_SWITCH(browser().site_dark_switch), incognito ? settings_dark_mode() : site_dark);
    if (browser().tracking_mode_combo) {
        const gchar *mode = settings_tracking_protection_mode();
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(browser().tracking_mode_combo),
                                    (mode && g_strcmp0(mode, "strict") == 0) ? "strict" : "standard");
    }
    if (browser().strip_check)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(browser().strip_check), settings_strip_tracking_params());
    if (browser().clear_on_exit_check)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(browser().clear_on_exit_check), settings_clear_on_exit());
    browser().updating_controls = false;

    if (incognito) {
        gtk_label_set_text(GTK_LABEL(browser().site_label), "Incognito tab");
        gtk_widget_set_sensitive(browser().site_switch, FALSE);
        gtk_widget_set_tooltip_text(browser().site_switch, "Site controls are not saved in incognito");
        if (browser().site_dark_switch)
            gtk_widget_set_sensitive(browser().site_dark_switch, FALSE);
    } else if (host.empty()) {
        gtk_label_set_text(GTK_LABEL(browser().site_label), "This page");
        gtk_widget_set_sensitive(browser().site_switch, FALSE);
        gtk_widget_set_tooltip_text(browser().site_switch, "Open an http or https page to control ads");
        if (browser().site_dark_switch)
            gtk_widget_set_sensitive(browser().site_dark_switch, FALSE);
    } else {
        gtk_label_set_text(GTK_LABEL(browser().site_label), host.c_str());
        gtk_widget_set_sensitive(browser().site_switch, global);
        gtk_widget_set_tooltip_text(browser().site_switch, NULL);
        if (browser().site_dark_switch) {
            gtk_widget_set_sensitive(browser().site_dark_switch, settings_dark_mode());
            gtk_widget_set_tooltip_text(browser().site_dark_switch,
                                        settings_dark_mode() ? "Allow Kite's forced dark mode on this site"
                                                             : "Enable global Dark Mode first");
        }
    }

    gtk_widget_set_sensitive(browser().clear_button, !host.empty() && !incognito);
}

static void on_tracking_mode_changed(GtkComboBox *combo, gpointer) {
    if (browser().updating_controls)
        return;
    const gchar *id = gtk_combo_box_get_active_id(combo);
    if (!id)
        return;
    settings_set_tracking_protection_mode(id);
    save_settings();
    adblock_reload_filters();
    tracking_protection_reload();
    set_status(g_strcmp0(id, "strict") == 0
                   ? "Strict tracking protection enabled (GPC, DNT, cross-site referrer & tracker blocking)."
                   : "Standard tracking protection enabled.");
}

static void on_global_switch_notify(GObject *object, GParamSpec *pspec, gpointer user_data) {
    if (browser().updating_controls)
        return;

    gboolean enabled = gtk_switch_get_active(GTK_SWITCH(object));
    settings_set_block_ads(enabled);
    save_settings();
    adblock_set_enabled(enabled);
    update_privacy_button(get_active_webview());
    set_status(enabled ? "Ad and tracker blocking enabled. Reload pages to apply."
                       : "Ad and tracker blocking disabled.");
}

static void on_site_switch_notify(GObject *object, GParamSpec *pspec, gpointer user_data) {
    if (browser().updating_controls)
        return;

    WebKitWebView *web_view = get_active_webview();
    if (!web_view || webview_is_incognito(web_view))
        return;

    std::string host = view_host(web_view);
    if (host.empty())
        return;

    gboolean enabled = gtk_switch_get_active(GTK_SWITCH(object));
    settings_set_site_adblock_enabled(host.c_str(), enabled);
    save_settings();
    adblock_reload_exceptions();
    set_status("Reload the page to apply the site setting.");
}

static void on_site_dark_switch_notify(GObject *object, GParamSpec *pspec, gpointer user_data) {
    (void)pspec;
    (void)user_data;
    if (browser().updating_controls)
        return;

    WebKitWebView *web_view = get_active_webview();
    if (!web_view || webview_is_incognito(web_view))
        return;

    std::string host = view_host(web_view);
    if (host.empty())
        return;

    gboolean enabled = gtk_switch_get_active(GTK_SWITCH(object));
    settings_set_site_dark_mode_enabled(host.c_str(), enabled);
    save_settings();
    dark_mode_sync_webview(web_view);
    set_status(enabled ? "Dark mode enabled for this site." : "Dark mode disabled for this site.");
}

static void on_strip_check_toggled(GtkToggleButton *button, gpointer user_data) {
    if (browser().updating_controls)
        return;
    bool enabled = gtk_toggle_button_get_active(button);
    settings_set_strip_tracking_params(enabled);
    save_settings();
    tracking_protection_set_enabled(enabled);
    set_status(enabled ? "Tracking parameters will be stripped from links. Reload pages to apply."
                       : "Tracking parameters are no longer stripped from links.");
}

static void on_clear_on_exit_toggled(GtkToggleButton *button, gpointer user_data) {
    if (browser().updating_controls)
        return;
    bool enabled = gtk_toggle_button_get_active(button);
    settings_set_clear_on_exit(enabled);
    save_settings();
    set_status(enabled ? "Cookies and site data will be cleared when Kite closes."
                       : "Cookies and site data will be kept when Kite closes.");
}

static void on_open_site_dashboard_clicked(GtkButton *, gpointer) {
    if (browser().privacy_button) {
        GtkPopover *popover = gtk_menu_button_get_popover(GTK_MENU_BUTTON(browser().privacy_button));
        if (popover)
            gtk_popover_popdown(popover);
    }
    create_new_tab(KITE_SITES_URL);
}

static GtkWidget *make_switch_row(const gchar *text, GtkWidget **out_switch, GtkWidget **out_label) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_box_pack_start(GTK_BOX(row), label, TRUE, TRUE, 0);

    GtkWidget *toggle = gtk_switch_new();
    gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(row), toggle, FALSE, FALSE, 0);

    if (out_switch)
        *out_switch = toggle;
    if (out_label)
        *out_label = label;
    return row;
}

static void https_changed(GtkSwitch *control, GParamSpec *, gpointer) {
    auto *view = get_active_webview();
    if (browser().updating_controls || !view || webview_is_incognito(view))
        return;
    bool enabled = gtk_switch_get_active(control);
    if (GTK_WIDGET(control) == browser().https_switch)
        set_https_only(enabled);
    else
        set_http_allowed(view_host(view), enabled);
    for (auto *window : browser_windows()) {
        WindowScope scope(window->main_window);
        update_privacy_button(get_active_webview());
    }
    const char *uri = webkit_web_view_get_uri(view);
    if (uri && g_str_has_prefix(uri, "http://") && https_only() && !http_allowed(view_host(view)))
        webkit_web_view_reload(view);
}

static void manage_exceptions(GtkButton *, gpointer) {
    auto *dialog = gtk_dialog_new_with_buttons("HTTP exceptions", GTK_WINDOW(browser().main_window),
        GTK_DIALOG_MODAL, "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, nullptr);
    auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 14);
    auto *hint = gtk_label_new("Allow HTTP for these hosts, one per line");
    gtk_container_add(GTK_CONTAINER(box), hint);
    auto *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_widget_set_size_request(scroll, 360, 240);
    auto *editor = gtk_text_view_new();
    auto *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(editor));
    for (auto &host : http_exceptions())
        gtk_text_buffer_insert_at_cursor(buffer, (host + "\n").c_str(), -1);
    gtk_container_add(GTK_CONTAINER(scroll), editor);
    gtk_container_add(GTK_CONTAINER(box), scroll);
    gtk_widget_show_all(dialog);
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        GtkTextIter begin, end;
        gtk_text_buffer_get_bounds(buffer, &begin, &end);
        g_autofree char *text = gtk_text_buffer_get_text(buffer, &begin, &end, FALSE);
        g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
        std::vector<std::string> hosts;
        bool valid = true;
        for (int i = 0; lines[i]; ++i) {
            std::string input = g_strstrip(lines[i]);
            if (input.empty())
                continue;
            bool ipv6 = g_hostname_is_ip_address(input.c_str()) && input.find(':') != std::string::npos;
            auto host = ipv6 ? lower_ascii(input) : url_host("http://" + input);
            if (host.empty() || input.find_first_of(" /?#@*\\%=") != std::string::npos ||
                (!ipv6 && input.find(':') != std::string::npos)) {
                gtk_label_set_text(GTK_LABEL(hint), "Use hostnames only, for example intranet.local");
                valid = false;
                break;
            }
            hosts.push_back(host);
        }
        if (!valid)
            continue;
        replace_http_exceptions(hosts);
        for (auto *window : browser_windows()) {
            WindowScope scope(window->main_window);
            update_privacy_button(get_active_webview());
        }
        break;
    }
    gtk_widget_destroy(dialog);
}

GtkWidget *create_privacy_button() {
    if (browser().privacy_button)
        return browser().privacy_button;

    browser().privacy_button = gtk_menu_button_new();
    gtk_button_set_image(GTK_BUTTON(browser().privacy_button),
                         gtk_image_new_from_icon_name("security-high-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_button_set_always_show_image(GTK_BUTTON(browser().privacy_button), TRUE);
    gtk_widget_set_tooltip_text(browser().privacy_button, "Privacy controls");

    GtkWidget *popover = gtk_popover_new(browser().privacy_button);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(browser().privacy_button), popover);

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_size_request(content, 330, -1);
    gtk_widget_set_margin_start(content, 12);
    gtk_widget_set_margin_end(content, 12);
    gtk_widget_set_margin_top(content, 12);
    gtk_widget_set_margin_bottom(content, 12);
    auto *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 540);
    gtk_container_add(GTK_CONTAINER(scroll), content);
    gtk_container_add(GTK_CONTAINER(popover), scroll);

    GtkWidget *title = gtk_label_new(nullptr);
    gtk_label_set_markup(GTK_LABEL(title), "<b>Privacy</b>");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_box_pack_start(GTK_BOX(content), title, FALSE, FALSE, 0);

    GtkWidget *mode_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *mode_lbl = gtk_label_new("Tracking protection");
    gtk_label_set_xalign(GTK_LABEL(mode_lbl), 0.0f);
    gtk_box_pack_start(GTK_BOX(mode_row), mode_lbl, TRUE, TRUE, 0);
    browser().tracking_mode_combo = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(browser().tracking_mode_combo), "standard", "Standard");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(browser().tracking_mode_combo), "strict", "Strict");
    gtk_box_pack_start(GTK_BOX(mode_row), browser().tracking_mode_combo, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), mode_row, FALSE, FALSE, 0);
    g_signal_connect(browser().tracking_mode_combo, "changed", G_CALLBACK(on_tracking_mode_changed), nullptr);

    gtk_box_pack_start(GTK_BOX(content), make_switch_row("Block ads and trackers", &browser().global_switch, nullptr), FALSE,
                       FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);

    gtk_container_add(GTK_CONTAINER(content), make_switch_row("HTTPS-only mode", &browser().https_switch, nullptr));
    auto *exceptions = gtk_button_new_with_label("Manage HTTP exceptions…");
    gtk_container_add(GTK_CONTAINER(content), exceptions);
    g_signal_connect(exceptions, "clicked", G_CALLBACK(manage_exceptions), nullptr);
    gtk_container_add(GTK_CONTAINER(content), make_switch_row("Allow HTTP on this site", &browser().http_switch, nullptr));
    for (auto *control : {browser().https_switch, browser().http_switch})
        g_signal_connect(control, "notify::active", G_CALLBACK(https_changed), nullptr);

    browser().site_label = gtk_label_new("This page");
    gtk_label_set_xalign(GTK_LABEL(browser().site_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(browser().site_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(browser().site_label), 38);
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().site_label), "dim-label");
    gtk_box_pack_start(GTK_BOX(content), browser().site_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), make_switch_row("Block ads on this site", &browser().site_switch, nullptr), FALSE,
                       FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), make_switch_row("Dark mode on this site", &browser().site_dark_switch, nullptr), FALSE,
                       FALSE, 0);

    gtk_box_pack_start(GTK_BOX(content), make_switch_row("JavaScript", &browser().javascript_switch, nullptr), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), make_switch_row("Load images", &browser().images_switch, nullptr), FALSE, FALSE, 0);
    for (auto *control : {browser().javascript_switch, browser().images_switch})
        g_signal_connect(control, "notify::active", G_CALLBACK(content_changed), nullptr);

    browser().clear_button = gtk_button_new_with_label("Clear cookies and site data");
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().clear_button), "destructive-action");
    gtk_box_pack_start(GTK_BOX(content), browser().clear_button, FALSE, FALSE, 0);

    GtkWidget *dashboard_button = gtk_button_new_with_label("Site data & permissions…");
    gtk_box_pack_start(GTK_BOX(content), dashboard_button, FALSE, FALSE, 0);
    g_signal_connect(dashboard_button, "clicked", G_CALLBACK(on_open_site_dashboard_clicked), nullptr);

    browser().status_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(browser().status_label), 0.0f);
    gtk_label_set_line_wrap(GTK_LABEL(browser().status_label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(browser().status_label), 40);
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().status_label), "dim-label");
    gtk_box_pack_start(GTK_BOX(content), browser().status_label, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(content), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    browser().strip_check = gtk_check_button_new_with_label("Strip tracking parameters from links");
    gtk_box_pack_start(GTK_BOX(content), browser().strip_check, FALSE, FALSE, 0);
    browser().clear_on_exit_check = gtk_check_button_new_with_label("Clear cookies and site data on exit");
    gtk_box_pack_start(GTK_BOX(content), browser().clear_on_exit_check, FALSE, FALSE, 0);

    GtkWidget *note = gtk_label_new("Third-party cookies and cross-site tracking are blocked automatically.");
    gtk_label_set_xalign(GTK_LABEL(note), 0.0f);
    gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(note), 40);
    gtk_style_context_add_class(gtk_widget_get_style_context(note), "dim-label");
    gtk_box_pack_start(GTK_BOX(content), note, FALSE, FALSE, 0);

    g_signal_connect(browser().global_switch, "notify::active", G_CALLBACK(on_global_switch_notify), nullptr);
    g_signal_connect(browser().site_switch, "notify::active", G_CALLBACK(on_site_switch_notify), nullptr);
    g_signal_connect(browser().site_dark_switch, "notify::active", G_CALLBACK(on_site_dark_switch_notify), nullptr);
    g_signal_connect(browser().clear_button, "clicked", G_CALLBACK(on_clear_site_data_clicked), nullptr);
    g_signal_connect(browser().strip_check, "toggled", G_CALLBACK(on_strip_check_toggled), nullptr);
    g_signal_connect(browser().clear_on_exit_check, "toggled", G_CALLBACK(on_clear_on_exit_toggled), nullptr);

    gtk_widget_show_all(scroll);
    update_privacy_button(nullptr);
    return browser().privacy_button;
}

static WebKitWebsiteDataTypes storage_cache_types() {
    return static_cast<WebKitWebsiteDataTypes>(persisted_types() & ~WEBKIT_WEBSITE_DATA_COOKIES);
}

SiteClearRange site_clear_range_from_string(const std::string &value) {
    if (value == "hour")
        return SiteClearRange::Hour;
    if (value == "day")
        return SiteClearRange::Day;
    if (value == "week")
        return SiteClearRange::Week;
    if (value == "month")
        return SiteClearRange::Month;
    return SiteClearRange::All;
}

static GTimeSpan timespan_for_range(SiteClearRange range) {
    switch (range) {
    case SiteClearRange::Hour:
        return 1LL * 3600 * G_USEC_PER_SEC;
    case SiteClearRange::Day:
        return 24LL * 3600 * G_USEC_PER_SEC;
    case SiteClearRange::Week:
        return 7LL * 24 * 3600 * G_USEC_PER_SEC;
    case SiteClearRange::Month:
        return 28LL * 24 * 3600 * G_USEC_PER_SEC;
    case SiteClearRange::All:
        return 0;
    }
    return 0;
}

static std::string decode_escaped_key_part(const char *encoded) {
    if (!encoded)
        return "";
    std::string out;
    for (const char *p = encoded; *p; ++p) {
        if (*p != '_') {
            out += *p;
            continue;
        }
        if (!p[1] || !p[2])
            return "";
        int high = g_ascii_xdigit_value(p[1]);
        int low = g_ascii_xdigit_value(p[2]);
        if (high < 0 || low < 0 || (high == 0 && low == 0))
            return "";
        out += static_cast<char>((high << 4) | low);
        p += 2;
    }
    return out;
}

static std::string site_host_for_value(const std::string &value) {
    g_autofree gchar *copy = g_strdup(value.c_str());
    std::string trimmed = copy ? g_strstrip(copy) : "";
    if (trimmed.empty())
        return "";
    if (trimmed.rfind("http://", 0) == 0 || trimmed.rfind("https://", 0) == 0) {
        std::string host = url_host(trimmed);
        if (!host.empty())
            return lower_ascii(host);
    }
    while (!trimmed.empty() && trimmed.front() == '.')
        trimmed.erase(0, 1);
    return lower_ascii(trimmed);
}

static void add_unique(std::vector<std::string> &vec, const std::string &val) {
    if (val.empty())
        return;
    if (std::find(vec.begin(), vec.end(), val) == vec.end())
        vec.push_back(val);
}

static SiteDataEntry &ensure_site_entry(std::map<std::string, SiteDataEntry> &sites, const std::string &host) {
    auto &entry = sites[host];
    if (entry.host.empty())
        entry.host = host;
    return entry;
}

struct WebKitSiteWaitState {
    GMainLoop *loop = nullptr;
    GCancellable *cancellable = nullptr;
    guint timeout_id = 0;
    int refs = 2;
    GList *fetched = nullptr;
    gboolean ok = TRUE;
    std::string error;

    void unref() {
        if (--refs == 0) {
            if (cancellable)
                g_object_unref(cancellable);
            if (loop)
                g_main_loop_unref(loop);
            g_list_free_full(fetched, free_website_data);
            delete this;
        }
    }
};

static gboolean on_webkit_site_wait_timeout(gpointer user_data) {
    auto *state = static_cast<WebKitSiteWaitState *>(user_data);
    state->timeout_id = 0;
    state->ok = FALSE;
    state->error = "Timed out waiting for website data operation.";
    if (state->cancellable)
        g_cancellable_cancel(state->cancellable);
    if (state->loop && g_main_loop_is_running(state->loop))
        g_main_loop_quit(state->loop);
    return G_SOURCE_REMOVE;
}

static void finish_wait_state(WebKitSiteWaitState *state) {
    if (state->timeout_id) {
        g_source_remove(state->timeout_id);
        state->timeout_id = 0;
    }
    if (state->loop && g_main_loop_is_running(state->loop))
        g_main_loop_quit(state->loop);
    state->unref();
}

static void on_fetch_sync_ready(GObject *source, GAsyncResult *res, gpointer user_data) {
    auto *state = static_cast<WebKitSiteWaitState *>(user_data);
    GError *error = nullptr;
    state->fetched = webkit_website_data_manager_fetch_finish(WEBKIT_WEBSITE_DATA_MANAGER(source), res, &error);
    if (error) {
        state->ok = FALSE;
        state->error = error->message ? error->message : "Failed to fetch site data.";
        g_error_free(error);
    }
    finish_wait_state(state);
}

static void on_clear_sync_ready(GObject *source, GAsyncResult *res, gpointer user_data) {
    auto *state = static_cast<WebKitSiteWaitState *>(user_data);
    GError *error = nullptr;
    state->ok = webkit_website_data_manager_clear_finish(WEBKIT_WEBSITE_DATA_MANAGER(source), res, &error);
    if (error) {
        state->ok = FALSE;
        state->error = error->message ? error->message : "Failed to clear site data.";
        g_error_free(error);
    }
    finish_wait_state(state);
}

static void on_remove_sync_ready(GObject *source, GAsyncResult *res, gpointer user_data) {
    auto *state = static_cast<WebKitSiteWaitState *>(user_data);
    GError *error = nullptr;
    state->ok = webkit_website_data_manager_remove_finish(WEBKIT_WEBSITE_DATA_MANAGER(source), res, &error);
    if (error) {
        state->ok = FALSE;
        state->error = error->message ? error->message : "Failed to remove site data.";
        g_error_free(error);
    }
    finish_wait_state(state);
}

static WebKitSiteWaitState *begin_wait_state() {
    auto *state = new WebKitSiteWaitState();
    state->loop = g_main_loop_new(nullptr, FALSE);
    state->cancellable = g_cancellable_new();
    state->timeout_id = g_timeout_add(3000, on_webkit_site_wait_timeout, state);
    return state;
}

static GList *fetch_website_data_sync(WebKitWebsiteDataManager *manager, WebKitWebsiteDataTypes types) {
    if (!manager)
        return nullptr;
    WebKitSiteWaitState *state = begin_wait_state();
    webkit_website_data_manager_fetch(manager, types, state->cancellable, on_fetch_sync_ready, state);
    g_main_loop_run(state->loop);
    GList *result = state->fetched;
    state->fetched = nullptr;
    state->unref();
    return result;
}

static bool clear_website_data_sync(WebKitWebsiteDataManager *manager, WebKitWebsiteDataTypes types, GTimeSpan timespan,
                                    std::string &error_out) {
    if (!manager || !types)
        return true;
    WebKitSiteWaitState *state = begin_wait_state();
    webkit_website_data_manager_clear(manager, types, timespan, state->cancellable, on_clear_sync_ready, state);
    g_main_loop_run(state->loop);
    bool ok = state->ok != FALSE;
    if (!ok)
        error_out = state->error;
    state->unref();
    return ok;
}

static bool remove_website_data_sync(WebKitWebsiteDataManager *manager, WebKitWebsiteDataTypes types, GList *items,
                                     std::string &error_out) {
    if (!manager || !types || !items)
        return true;
    WebKitSiteWaitState *state = begin_wait_state();
    webkit_website_data_manager_remove(manager, types, items, state->cancellable, on_remove_sync_ready, state);
    g_main_loop_run(state->loop);
    bool ok = state->ok != FALSE;
    if (!ok)
        error_out = state->error;
    state->unref();
    return ok;
}

static void collect_sqlite_cookies(std::map<std::string, SiteDataEntry> &sites) {
    g_autofree gchar *db_path = g_build_filename(profile_data_dir(), "cookies.sqlite", nullptr);
    if (!db_path || !g_file_test(db_path, G_FILE_TEST_IS_REGULAR))
        return;

    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return;
    }

    sqlite3_stmt *stmt = nullptr;
    const char *sql = "SELECT host, COUNT(*) FROM moz_cookies GROUP BY host";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *raw_host = sqlite3_column_text(stmt, 0);
            int count = sqlite3_column_int(stmt, 1);
            if (!raw_host || count <= 0)
                continue;
            std::string host = site_host_for_value(reinterpret_cast<const char *>(raw_host));
            if (host.empty())
                continue;
            SiteDataEntry &entry = ensure_site_entry(sites, host);
            entry.cookie_count += count;
            add_unique(entry.data_types, "Cookies");
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
}

static void collect_webkit_site_data(std::map<std::string, SiteDataEntry> &sites) {
    WebKitWebsiteDataManager *manager =
        webkit_web_context_get_website_data_manager(app_webkit_context());
    if (!manager || webkit_website_data_manager_is_ephemeral(manager))
        return;

    GList *fetched = fetch_website_data_sync(manager, WEBKIT_WEBSITE_DATA_ALL);
    for (GList *item = fetched; item; item = item->next) {
        WebKitWebsiteData *data = static_cast<WebKitWebsiteData *>(item->data);
        const gchar *name = webkit_website_data_get_name(data);
        std::string host = site_host_for_value(name ? name : "");
        if (host.empty())
            continue;
        SiteDataEntry &entry = ensure_site_entry(sites, host);
        WebKitWebsiteDataTypes types = webkit_website_data_get_types(data);
        if (types & WEBKIT_WEBSITE_DATA_COOKIES) {
            entry.has_webkit_cookies = true;
            entry.cookie_bytes += webkit_website_data_get_size(data, WEBKIT_WEBSITE_DATA_COOKIES);
            add_unique(entry.data_types, "Cookies");
        }
        WebKitWebsiteDataTypes storage_types =
            static_cast<WebKitWebsiteDataTypes>(types & ~WEBKIT_WEBSITE_DATA_COOKIES);
        if (storage_types)
            entry.storage_bytes += webkit_website_data_get_size(data, storage_types);
        if (types & WEBKIT_WEBSITE_DATA_LOCAL_STORAGE)
            add_unique(entry.data_types, "Local Storage");
        if (types & WEBKIT_WEBSITE_DATA_SESSION_STORAGE)
            add_unique(entry.data_types, "Session Storage");
        if (types & WEBKIT_WEBSITE_DATA_INDEXEDDB_DATABASES)
            add_unique(entry.data_types, "IndexedDB");
        if (types & (WEBKIT_WEBSITE_DATA_DISK_CACHE | WEBKIT_WEBSITE_DATA_MEMORY_CACHE |
                     WEBKIT_WEBSITE_DATA_DOM_CACHE | WEBKIT_WEBSITE_DATA_OFFLINE_APPLICATION_CACHE))
            add_unique(entry.data_types, "Cache");
        if (types & WEBKIT_WEBSITE_DATA_SERVICE_WORKER_REGISTRATIONS)
            add_unique(entry.data_types, "Service Workers");
        if (types & WEBKIT_WEBSITE_DATA_WEBSQL_DATABASES)
            add_unique(entry.data_types, "WebSQL");
        if (types & WEBKIT_WEBSITE_DATA_ITP)
            add_unique(entry.data_types, "ITP Data");
    }
    g_list_free_full(fetched, free_website_data);
}

static void collect_settings_site_data(std::map<std::string, SiteDataEntry> &sites) {
    for (const auto &perm : settings_list_permissions()) {
        std::string host = site_host_for_value(perm.origin);
        if (host.empty())
            continue;
        SiteDataEntry &entry = ensure_site_entry(sites, host);
        add_unique(entry.origins, perm.origin);
        entry.permissions.push_back({perm.type, perm.origin, perm.allow, perm.session_only});
    }

    save_settings();

    g_autofree gchar *settings_path = g_build_filename(profile_config_dir(), "settings.ini", nullptr);
    GKeyFile *kf = g_key_file_new();
    if (settings_path && g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr)) {
        gsize n_keys = 0;
        g_auto(GStrv) zoom_keys = g_key_file_get_keys(kf, "zoom", &n_keys, nullptr);
        for (gsize i = 0; zoom_keys && zoom_keys[i]; ++i) {
            if (!g_str_has_prefix(zoom_keys[i], "zoom|"))
                continue;
            std::string decoded = decode_escaped_key_part(zoom_keys[i] + 5);
            std::string origin = url_origin(decoded);
            if (origin.empty())
                origin = decoded;
            if (origin.empty())
                continue;
            double level = settings_site_zoom(origin.c_str());
            if (std::abs(level - 1.0) <= 0.001)
                continue;
            std::string host = site_host_for_value(origin);
            if (host.empty())
                continue;
            SiteDataEntry &entry = ensure_site_entry(sites, host);
            add_unique(entry.origins, origin);
            entry.zoom_entries.push_back({origin, level});
        }

        for (const char *feature : {"disable_javascript", "disable_images"}) {
            g_auto(GStrv) keys = g_key_file_get_keys(kf, feature, &n_keys, nullptr);
            for (gsize i = 0; keys && keys[i]; ++i) {
                if (!g_key_file_get_boolean(kf, feature, keys[i], nullptr))
                    continue;
                std::string host = site_host_for_value(keys[i]);
                if (host.empty())
                    continue;
                SiteDataEntry &entry = ensure_site_entry(sites, host);
                if (g_str_equal(feature, "disable_javascript"))
                    entry.js_disabled = true;
                else
                    entry.images_disabled = true;
            }
        }
    }
    g_key_file_free(kf);

    g_auto(GStrv) adblock_hosts = settings_adblock_exception_hosts();
    for (int i = 0; adblock_hosts && adblock_hosts[i]; ++i) {
        std::string host = site_host_for_value(adblock_hosts[i]);
        if (!host.empty())
            ensure_site_entry(sites, host).adblock_disabled = true;
    }

    g_auto(GStrv) dark_hosts = settings_dark_mode_exception_hosts();
    for (int i = 0; dark_hosts && dark_hosts[i]; ++i) {
        std::string host = site_host_for_value(dark_hosts[i]);
        if (!host.empty())
            ensure_site_entry(sites, host).dark_mode_disabled = true;
    }

    for (const auto &raw_host : http_exceptions()) {
        std::string host = site_host_for_value(raw_host);
        if (!host.empty())
            ensure_site_entry(sites, host).http_allowed = true;
    }

    for (const auto &keep_host : settings_clear_exception_hosts()) {
        std::string host = site_host_for_value(keep_host);
        if (!host.empty())
            ensure_site_entry(sites, host).keep_on_exit = true;
    }
}

std::vector<SiteDataEntry> site_data_collect() {
    std::map<std::string, SiteDataEntry> sites;
    collect_settings_site_data(sites);
    collect_sqlite_cookies(sites);
    collect_webkit_site_data(sites);

    std::vector<SiteDataEntry> result;
    result.reserve(sites.size());
    for (auto &[host, entry] : sites)
        result.push_back(std::move(entry));

    std::sort(result.begin(), result.end(), [](const SiteDataEntry &a, const SiteDataEntry &b) {
        guint64 a_bytes = a.cookie_bytes + a.storage_bytes;
        guint64 b_bytes = b.cookie_bytes + b.storage_bytes;
        if (a_bytes != b_bytes)
            return a_bytes > b_bytes;
        return a.host < b.host;
    });
    return result;
}

static const char *range_label_for(SiteClearRange range) {
    switch (range) {
    case SiteClearRange::Hour:
        return "last hour";
    case SiteClearRange::Day:
        return "last 24 hours";
    case SiteClearRange::Week:
        return "last 7 days";
    case SiteClearRange::Month:
        return "last 4 weeks";
    case SiteClearRange::All:
        return "all time";
    }
    return "all time";
}

SiteClearResult site_data_clear(const SiteClearOptions &options) {
    SiteClearResult result;
    if (!options.cookies && !options.storage && !options.permissions && !options.zoom && !options.content_exceptions)
        return result;

    std::string target_host = options.host.empty() ? "" : site_host_for_value(options.host);
    if (!options.host.empty() && target_host.empty()) {
        result.ok = false;
        result.error = "Invalid site host.";
        return result;
    }

    std::vector<std::string> cleared_labels;
    if (options.cookies)
        cleared_labels.push_back("cookies");
    if (options.storage)
        cleared_labels.push_back("storage & cache");
    if (options.permissions)
        cleared_labels.push_back("permissions");
    if (options.zoom)
        cleared_labels.push_back("zoom levels");
    if (options.content_exceptions)
        cleared_labels.push_back("content exceptions");
    result.categories_cleared = cleared_labels.size();

    if (options.cookies || options.storage) {
        WebKitWebsiteDataManager *manager =
            webkit_web_context_get_website_data_manager(app_webkit_context());
        if (manager && !webkit_website_data_manager_is_ephemeral(manager)) {
            WebKitWebsiteDataTypes types = static_cast<WebKitWebsiteDataTypes>(0);
            if (options.cookies)
                types = static_cast<WebKitWebsiteDataTypes>(types | WEBKIT_WEBSITE_DATA_COOKIES);
            if (options.storage)
                types = static_cast<WebKitWebsiteDataTypes>(types | storage_cache_types());

            if (target_host.empty()) {
                std::string err;
                if (!clear_website_data_sync(manager, types, timespan_for_range(options.range), err)) {
                    result.ok = false;
                    result.error = err;
                }
            } else {
                GList *fetched = fetch_website_data_sync(manager, WEBKIT_WEBSITE_DATA_ALL);
                GList *matches = nullptr;
                for (GList *item = fetched; item; item = item->next) {
                    auto *data = static_cast<WebKitWebsiteData *>(item->data);
                    if (name_matches_site(webkit_website_data_get_name(data), target_host.c_str()))
                        matches = g_list_prepend(matches, data);
                }
                if (matches) {
                    WebKitWebsiteDataTypes remove_types =
                        (options.cookies && options.storage) ? WEBKIT_WEBSITE_DATA_ALL : types;
                    std::string err;
                    if (!remove_website_data_sync(manager, remove_types, matches, err)) {
                        result.ok = false;
                        result.error = err;
                    }
                    g_list_free(matches);
                }
                g_list_free_full(fetched, free_website_data);
            }
        }
    }

    if (options.permissions) {
        if (target_host.empty()) {
            settings_clear_all_permissions();
            save_settings();
        } else {
            auto perms = settings_list_permissions();
            bool changed = false;
            for (const auto &p : perms) {
                if (site_host_for_value(p.origin) == target_host || p.origin == options.host) {
                    settings_clear_permission_decision(p.type.c_str(), p.origin.c_str());
                    changed = true;
                }
            }
            if (changed)
                save_settings();
        }
    }

    if (options.zoom) {
        save_settings();
        g_autofree gchar *settings_path = g_build_filename(profile_config_dir(), "settings.ini", nullptr);
        GKeyFile *kf = g_key_file_new();
        if (settings_path && g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr)) {
            gsize n_keys = 0;
            g_auto(GStrv) keys = g_key_file_get_keys(kf, "zoom", &n_keys, nullptr);
            for (gsize i = 0; keys && keys[i]; ++i) {
                if (!g_str_has_prefix(keys[i], "zoom|"))
                    continue;
                std::string decoded = decode_escaped_key_part(keys[i] + 5);
                std::string origin = url_origin(decoded);
                if (origin.empty())
                    origin = decoded;
                if (origin.empty())
                    continue;
                if (target_host.empty() || site_host_for_value(origin) == target_host || origin == options.host)
                    settings_clear_site_zoom(origin.c_str());
            }
        }
        g_key_file_free(kf);
        save_settings();
    }

    if (options.content_exceptions) {
        if (target_host.empty()) {
            g_auto(GStrv) adblock_hosts = settings_adblock_exception_hosts();
            for (int i = 0; adblock_hosts && adblock_hosts[i]; ++i)
                settings_set_site_adblock_enabled(adblock_hosts[i], true);

            g_auto(GStrv) dark_hosts = settings_dark_mode_exception_hosts();
            for (int i = 0; dark_hosts && dark_hosts[i]; ++i)
                settings_set_site_dark_mode_enabled(dark_hosts[i], true);

            for (const auto &h : http_exceptions())
                set_http_allowed(h, false);

            save_settings();
            g_autofree gchar *settings_path = g_build_filename(profile_config_dir(), "settings.ini", nullptr);
            GKeyFile *kf = g_key_file_new();
            if (settings_path && g_key_file_load_from_file(kf, settings_path, G_KEY_FILE_NONE, nullptr)) {
                for (const char *feature : {"disable_javascript", "disable_images"}) {
                    gsize n_keys = 0;
                    g_auto(GStrv) keys = g_key_file_get_keys(kf, feature, &n_keys, nullptr);
                    for (gsize i = 0; keys && keys[i]; ++i)
                        set_site_content(feature, keys[i], true);
                }
            }
            g_key_file_free(kf);
        } else {
            settings_set_site_adblock_enabled(target_host.c_str(), true);
            settings_set_site_dark_mode_enabled(target_host.c_str(), true);
            set_http_allowed(target_host, false);
            set_site_content("disable_javascript", target_host, true);
            set_site_content("disable_images", target_host, true);
            if (settings_is_clear_exception_host(target_host))
                settings_set_clear_exception_host(target_host, false);
        }
        save_settings();
        adblock_reload_exceptions();
    }

    if (result.ok) {
        std::string cats;
        for (size_t i = 0; i < cleared_labels.size(); ++i) {
            if (i > 0)
                cats += (i + 1 == cleared_labels.size()) ? " and " : ", ";
            cats += cleared_labels[i];
        }
        if (!target_host.empty()) {
            result.summary = "Cleared " + cats + " for " + target_host + ".";
        } else {
            result.summary = "Cleared " + cats + " across all sites (" + range_label_for(options.range) + ").";
        }
    }

    return result;
}
