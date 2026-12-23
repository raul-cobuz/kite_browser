#include "errors.h"

#include <jsc/jsc.h>

#include <string>

#include "adblock.h"
#include "browser_window.h"
#include "offline_game.h"
#include "privacy.h"
#include "settings.h"
#include "tabs.h"
#include "url_utils.h"

namespace {

void on_https_bridge_message(WebKitUserContentManager *, WebKitJavascriptResult *result, gpointer) {
    JSCValue *val = webkit_javascript_result_get_js_value(result);
    if (!val || !jsc_value_is_object(val))
        return;
    g_autoptr(JSCValue) host_val = jsc_value_object_get_property(val, "host");
    g_autoptr(JSCValue) url_val = jsc_value_object_get_property(val, "url");
    if (!host_val || !jsc_value_is_string(host_val) || !url_val || !jsc_value_is_string(url_val))
        return;

    g_autofree gchar *host_c = jsc_value_to_string(host_val);
    g_autofree gchar *url_c = jsc_value_to_string(url_val);
    WebKitWebView *view = get_active_webview();
    if (!view || !host_c || !*host_c || !url_c || !*url_c)
        return;

    // Verify this WebView actually displayed the HTTPS-Only interstitial for this exact host.
    const char *pending_host = static_cast<const char *>(g_object_get_data(G_OBJECT(view), "kite_pending_http_host"));
    if (!pending_host || g_strcmp0(pending_host, host_c) != 0)
        return;

    g_object_set_data(G_OBJECT(view), "kite_pending_http_host", nullptr);
    if (!webview_is_incognito(view))
        set_http_allowed(host_c, true);
    update_privacy_button(view);
    webkit_web_view_load_uri(view, url_c);
}

void ensure_https_interstitial_bridge() {
    static bool registered = false;
    if (registered)
        return;
    registered = true;
    for (WebKitUserContentManager *ucm : {adblock_content_manager(), adblock_private_content_manager()}) {
        if (!ucm)
            continue;
        g_signal_connect(ucm, "script-message-received::kiteHttpsBridge",
                         G_CALLBACK(on_https_bridge_message), nullptr);
        webkit_user_content_manager_register_script_message_handler(ucm, "kiteHttpsBridge");
    }
}

} // namespace

static void show_error_page(WebKitWebView *web_view, const gchar *uri, const gchar *heading, const gchar *details,
                            bool offer_game = false) {
    gchar *safe_uri = g_markup_escape_text(uri ? uri : "", -1);
    gchar *safe_heading = g_markup_escape_text(heading, -1);
    gchar *safe_details = g_markup_escape_text(details ? details : "", -1);
    gchar *retry =
        (uri && *uri) ? g_strdup_printf("<p><a href=\"%s\">Try again</a></p>", safe_uri) : g_strdup("");

    gchar *html = g_strdup_printf(
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>%s</title>"
        "<style>"
        "body{font-family:sans-serif;background:#fafafa;color:#202124;margin:0;"
        "display:flex;min-height:100vh;align-items:center;justify-content:center}"
        "body.dark{background:#141821;color:#e4e8f0}"
        ".box{max-width:640px;padding:32px}h1{font-size:24px;margin:0 0 12px}"
        "p{line-height:1.5;color:#5f6368}body.dark p{color:#9aa7bd}"
        ".url{font-family:monospace;word-break:break-all;"
        "background:#eee;padding:10px;border-radius:4px;color:#333}"
        "body.dark .url{background:#1f2736;color:#e4e8f0}a{color:#1a73e8}"
        "</style></head><body class=\"%s\"><div class=\"box\"><h1>%s</h1><p>%s</p>"
        "<p class=\"url\">%s</p>%s%s</div></body></html>",
        safe_heading, settings_dark_mode() ? "dark" : "", safe_heading, safe_details, safe_uri, retry,
        offer_game ? OFFLINE_GAME : "");

    webkit_web_view_load_alternate_html(web_view, html, (uri && *uri) ? uri : "about:blank",
                                        (uri && *uri) ? uri : "about:blank");

    g_free(html);
    g_free(retry);
    g_free(safe_uri);
    g_free(safe_heading);
    g_free(safe_details);
}

static void set_tab_error_label(WebKitWebView *web_view, const gchar *text, const gchar *tooltip) {
    GtkWidget *label = GTK_WIDGET(g_object_get_data(G_OBJECT(web_view), "tab_label"));
    if (!label)
        return;
    gtk_label_set_text(GTK_LABEL(label), text);
    gtk_widget_set_tooltip_text(label, tooltip ? tooltip : text);
}

void show_https_only_interstitial(WebKitWebView *web_view, const gchar *http_uri, const gchar *https_uri) {
    if (!web_view || !http_uri || !https_uri)
        return;
    ensure_https_interstitial_bridge();

    std::string host = url_host(http_uri);
    g_object_set_data_full(G_OBJECT(web_view), "kite_pending_http_host", g_strdup(host.c_str()), g_free);

    g_autofree gchar *safe_http = g_markup_escape_text(http_uri, -1);
    g_autofree gchar *safe_https = g_markup_escape_text(https_uri, -1);
    g_autofree gchar *safe_host = g_markup_escape_text(host.c_str(), -1);
    bool dark = settings_dark_mode();
    bool incog = webview_is_incognito(web_view) != FALSE;

    std::string html =
        std::string("<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>HTTPS-Only Mode</title><style>"
                    "body{font-family:system-ui,sans-serif;margin:0;display:flex;min-height:100vh;"
                    "align-items:center;justify-content:center;background:") +
        (dark ? "#141821;color:#e4e8f0" : "#f5f7fb;color:#17243c") +
        ";}"
        ".card{max-width:600px;padding:32px;border-radius:14px;border:1px solid " +
        (dark ? "#2f3a50;background:#1c2230" : "#d7e0ef;background:#ffffff") +
        ";box-shadow:0 8px 24px rgba(0,0,0,.08)}"
        "h1{font-size:22px;margin:0 0 10px}p{line-height:1.55;opacity:.88}"
        ".url{font-family:monospace;word-break:break-all;padding:10px 12px;border-radius:8px;background:" +
        (dark ? "#121722" : "#eef3fb") + ";font-size:13px}"
        ".actions{display:flex;gap:10px;flex-wrap:wrap;margin-top:20px}"
        ".btn{padding:9px 16px;border-radius:9px;font-weight:600;text-decoration:none;cursor:pointer;"
        "border:1px solid " + (dark ? "#3d4c68;background:transparent;color:#e4e8f0" : "#c5d1e6;background:#fff;color:#17243c") + ";font-size:14px}"
        ".btn.primary{background:#295ed8;border-color:#295ed8;color:#fff}"
        "</style></head><body><div class=\"card\">"
        "<h1>Secure connection required (HTTPS-Only Mode)</h1>"
        "<p>Kite blocked an unencrypted HTTP connection to <strong>" +
        (safe_host ? safe_host : "") +
        "</strong>. Traffic over plain HTTP can be read or modified on the network.</p>"
        "<div class=\"url\">" + (safe_http ? safe_http : "") + "</div>"
        "<div class=\"actions\">"
        "<a class=\"btn primary\" href=\"" + (safe_https ? safe_https : "") + "\">Try HTTPS instead</a>";
    if (!incog && !host.empty()) {
        html += "<button type=\"button\" class=\"btn\" id=\"allow-http-btn\" data-host=\"" +
                std::string(safe_host ? safe_host : "") + "\" data-url=\"" +
                std::string(safe_http ? safe_http : "") +
                "\">Continue to HTTP site (add exception)</button>";
    }
    html += "</div></div><script>"
            "const b=document.getElementById('allow-http-btn');"
            "if(b)b.addEventListener('click',()=>{"
            "if(window.webkit&&window.webkit.messageHandlers&&window.webkit.messageHandlers.kiteHttpsBridge){"
            "window.webkit.messageHandlers.kiteHttpsBridge.postMessage({host:b.dataset.host,url:b.dataset.url});"
            "}});</script></body></html>";

    webkit_web_view_load_alternate_html(web_view, html.c_str(), http_uri, http_uri);
    set_tab_error_label(web_view, "HTTPS-Only Warning", http_uri);
}

gboolean on_load_failed(WebKitWebView *web_view, WebKitLoadEvent load_event, const gchar *failing_uri, GError *error,
                        gpointer user_data) {
    (void)load_event;
    (void)user_data;
    WindowScope scope(GTK_WIDGET(web_view));
    if (error->domain == WEBKIT_NETWORK_ERROR && error->code == WEBKIT_NETWORK_ERROR_CANCELLED)
        return FALSE;
    if (error->domain == WEBKIT_POLICY_ERROR && error->code == WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE)
        return FALSE;

    bool web_url = failing_uri && (g_ascii_strncasecmp(failing_uri, "https://", 8) == 0 ||
                                   g_ascii_strncasecmp(failing_uri, "http://", 7) == 0);
    bool offline = web_url && (!g_network_monitor_get_network_available(g_network_monitor_get_default()) ||
                               g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE));
    bool connection_failure = web_url && (error->domain == G_RESOLVER_ERROR ||
        error->domain == WEBKIT_NETWORK_ERROR ||
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_HOST_UNREACHABLE) ||
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_HOST_NOT_FOUND) ||
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT));
    show_error_page(web_view, failing_uri, offline ? "You're offline" : "This page could not be loaded",
                    offline ? "Check your connection or fly a kite while you wait." : error->message,
                    offline || connection_failure);

    set_tab_error_label(web_view, "Failed to load", failing_uri);
    if (web_view == get_active_webview()) {
        gtk_window_set_title(GTK_WINDOW(browser().main_window), "Failed to load");
        update_reload_button(web_view);
        update_progress(web_view);
    }
    return TRUE;
}

gboolean on_load_failed_with_tls_errors(WebKitWebView *web_view, const gchar *failing_uri, GTlsCertificate *certificate,
                                        GTlsCertificateFlags errors, gpointer user_data) {
    (void)certificate;
    (void)errors;
    (void)user_data;
    WindowScope scope(GTK_WIDGET(web_view));
    show_error_page(web_view, failing_uri, "Insecure connection",
                    "The certificate presented by this site could not be verified, "
                    "so the connection was not established.");

    set_tab_error_label(web_view, "Insecure connection", failing_uri);
    if (web_view == get_active_webview()) {
        gtk_window_set_title(GTK_WINDOW(browser().main_window), "Insecure connection");
        update_reload_button(web_view);
        update_progress(web_view);
    }
    return TRUE;
}

void on_web_process_terminated(WebKitWebView *web_view, WebKitWebProcessTerminationReason reason, gpointer user_data) {
    (void)user_data;
    WindowScope scope(GTK_WIDGET(web_view));
    if (reason == WEBKIT_WEB_PROCESS_TERMINATED_BY_API && tab_is_suspended(web_view))
        return;

    const gchar *message = "The web process crashed while loading this page.";
    if (reason == WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT)
        message = "The web process ran out of memory while loading this page.";
    else if (reason == WEBKIT_WEB_PROCESS_TERMINATED_BY_API)
        message = "The web process was terminated.";

    show_error_page(web_view, webkit_web_view_get_uri(web_view), "Page process stopped", message);

    set_tab_error_label(web_view, "Crashed", message);
    if (web_view == get_active_webview()) {
        gtk_window_set_title(GTK_WINDOW(browser().main_window), "Page crashed");
        update_reload_button(web_view);
        update_progress(web_view);
    }
}
