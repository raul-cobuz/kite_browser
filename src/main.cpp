#include "avatar_colors_gen.h"
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <libsoup/soup.h>
#include <webkit2/webkit2.h>

#include <cstring>
#include <string>

#include "adblock.h"
#include "app_context.h"
#include "backup_scheduler.h"
#include "browser_window.h"
#include "dark_mode.h"
#include "downloads.h"
#include "extensions.h"
#include "flash.h"
#include "history.h"
#include "i18n.h"
#include "kite_pages.h"
#include "privacy.h"
#include "profile.h"
#include "settings.h"
#include "session.h"
#include "tabs.h"
#include "updater_logic.h"
#include "url_utils.h"
#include "privacy_tools.h"
#include "tracking_protection.h"

#ifndef KITE_VERSION
#define KITE_VERSION "0.1.0"
#endif

static bool fetch_update_url_sync(SoupSession *session, const std::string &url, const char *accept_header,
                                  std::string *out, std::string *err_out) {
    if (!kite_is_secure_update_url(url)) {
        if (err_out)
            *err_out = "Insecure update URL rejected (HTTPS required): " + url;
        return false;
    }

    SoupMessage *msg = soup_message_new("GET", url.c_str());
    if (!msg) {
        if (err_out)
            *err_out = "Invalid update URL: " + url;
        return false;
    }
    if (accept_header && *accept_header)
        soup_message_headers_append(soup_message_get_request_headers(msg), "Accept", accept_header);

    GError *error = nullptr;
    GBytes *body = soup_session_send_and_read(session, msg, nullptr, &error);
    guint status = soup_message_get_status(msg);
    g_object_unref(msg);

    if (!body || error || status < 200 || status >= 300) {
        if (err_out)
            *err_out = error ? error->message : (status ? soup_status_get_phrase(status) : "network error");
        if (error)
            g_error_free(error);
        if (body)
            g_bytes_unref(body);
        return false;
    }

    gsize len = 0;
    const char *raw = static_cast<const char *>(g_bytes_get_data(body, &len));
    if (out)
        out->assign(raw ? raw : "", len);
    g_bytes_unref(body);
    return true;
}

static int run_cli_update_check() {
    KiteInstallKind kind = kite_detect_current_install_kind();
    const char *env_url = g_getenv("KITE_UPDATE_URL");
    const char *api_url = (env_url && *env_url) ? env_url : KITE_RELEASE_API_URL;

    g_print("%s %s (%s)\n", kite_tr("Kite Browser"), KITE_VERSION, kite_install_kind_name(kind));

    if (!kite_is_secure_update_url(api_url)) {
        g_printerr("%s: %s\n", kite_tr("Could not check for updates"),
                   "Insecure update URL rejected (HTTPS required).");
        return 1;
    }

    SoupSession *session = soup_session_new();
    soup_session_set_timeout(session, 10);
    soup_session_set_user_agent(session, "KiteBrowser/" KITE_VERSION);

    std::string json;
    std::string fetch_err;
    if (!fetch_update_url_sync(session, api_url, "application/vnd.github+json", &json, &fetch_err)) {
        g_object_unref(session);
        g_printerr("%s: %s\n", kite_tr("Could not check for updates"), fetch_err.c_str());
        return 1;
    }

    UpdateReleaseInfo release = kite_parse_release_json(json);
    if (!release.valid) {
        g_object_unref(session);
        g_printerr("%s\n", kite_tr("Received an invalid release response."));
        return 1;
    }

    if (!kite_is_update_available(KITE_VERSION, release)) {
        g_object_unref(session);
        g_print("%s (%s).\n", kite_tr("Kite Browser is up to date"), KITE_VERSION);
        return 0;
    }

    std::string guidance = kite_update_install_guidance(kind, release);
    auto fail_closed = [&](const std::string &reason) -> int {
        g_object_unref(session);
        g_printerr("%s (%s): %s\n", kite_tr("Update verification failed"), release.version.c_str(), reason.c_str());
        if (!guidance.empty())
            g_printerr("\n%s:\n%s\n", kite_tr("Verified update guidance"), guidance.c_str());
        return 1;
    };

    if (release.sha256_url.empty() || release.sha256_sig_url.empty())
        return fail_closed("Release is missing SHA256SUMS or its Ed25519 signature asset.");

    std::string sha256sums_bytes;
    if (!fetch_update_url_sync(session, release.sha256_url, nullptr, &sha256sums_bytes, &fetch_err))
        return fail_closed("Could not download SHA256SUMS: " + fetch_err);

    std::string sig_bytes;
    if (!fetch_update_url_sync(session, release.sha256_sig_url, nullptr, &sig_bytes, &fetch_err))
        return fail_closed("Could not download SHA256SUMS signature: " + fetch_err);

    g_object_unref(session);

    std::string verify_err;
    if (!kite_verify_sha256sums_signature(sha256sums_bytes, sig_bytes, &verify_err))
        return fail_closed(verify_err);

    std::vector<Sha256SumEntry> entries;
    if (!kite_parse_sha256sums(sha256sums_bytes, &entries, &verify_err))
        return fail_closed(verify_err);

    std::string dl_url = kite_update_download_url(release, kind);
    std::string matched_sha256;
    std::string artifact_file;
    if (kind != KiteInstallKind::Source && !dl_url.empty() && dl_url != release.release_url) {
        artifact_file = kite_update_asset_filename(dl_url);
        for (const auto &entry : entries) {
            if (entry.filename == artifact_file) {
                matched_sha256 = entry.sha256_hex;
                break;
            }
        }
        if (matched_sha256.empty())
            return fail_closed("Package asset '" + artifact_file + "' is missing from signed SHA256SUMS.");
    }

    g_print("%s: %s\n", kite_tr("Update available"), release.version.c_str());
    g_print("%s\n", kite_tr("Ed25519 signature on SHA256SUMS verified."));
    if (!matched_sha256.empty())
        g_print("SHA-256 (%s): %s\n", artifact_file.c_str(), matched_sha256.c_str());
    if (!dl_url.empty())
        g_print("%s: %s\n", kite_tr("Download"), dl_url.c_str());
    if (!guidance.empty())
        g_print("\n%s:\n%s\n", kite_tr("Verified update guidance"), guidance.c_str());
    return 0;
}

static gboolean on_quit_signal(gpointer user_data) {
    (void)user_data;
    save_browser_session();
    save_settings();
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

int main(int argc, char *argv[]) {
    kite_i18n_init();

    gchar *requested_profile = nullptr;
    gchar *startup_url = nullptr;
    const char *app_url = nullptr;
    bool guest = false;
    int kept = 1;
    for (int i = 1; i < argc; i++) {
        if (g_strcmp0(argv[i], "--version") == 0) {
            g_print("Kite Browser %s\n", KITE_VERSION);
            g_free(requested_profile);
            g_free(startup_url);
            return 0;
        } else if (g_strcmp0(argv[i], "--check-update") == 0) {
            g_free(requested_profile);
            g_free(startup_url);
            return run_cli_update_check();
        } else if (g_strcmp0(argv[i], "--guest") == 0) {
            guest = true;
        } else if (g_str_has_prefix(argv[i], "--profile=")) {
            g_free(requested_profile);
            requested_profile = g_strdup(argv[i] + strlen("--profile="));
        } else if (g_strcmp0(argv[i], "--profile") == 0 && i + 1 < argc) {
            g_free(requested_profile);
            requested_profile = g_strdup(argv[++i]);
        } else if (g_str_has_prefix(argv[i], "--app=")) {
            app_url = argv[i] + strlen("--app=");
        } else if (g_str_has_prefix(argv[i], "--url=")) {
            g_free(startup_url);
            startup_url = g_strdup(argv[i] + strlen("--url="));
        } else if (g_strcmp0(argv[i], "--url") == 0 && i + 1 < argc) {
            g_free(startup_url);
            startup_url = g_strdup(argv[++i]);
        } else if (argv[i][0] != '-' && !startup_url) {
            startup_url = g_strdup(argv[i]);
        } else {
            argv[kept++] = argv[i];
        }
    }
    argv[kept] = nullptr;
    argc = kept;

    if (app_url && !valid_app_url(app_url)) {
        g_printerr("Kite needs --app=https://example.com or an HTTP URL without embedded credentials.\n");
        return 1;
    }
    gtk_init(&argc, &argv);
    g_set_prgname("kite");
    g_set_application_name(kite_tr("Kite Browser"));
    setup_kite_window_icon();

    std::string profile_error;
    bool profile_ready = guest ? profile_init_guest(&profile_error)
                               : app_url ? profile_init_app(url_origin(app_url), &profile_error)
                                         : profile_init(requested_profile, &profile_error);
    g_free(requested_profile);
    if (!profile_ready) {
        g_printerr("[Kite] %s\n", profile_error.c_str());
        g_free(startup_url);
        return 1;
    }

    load_settings();
    history_init();

    if (settings_sync_on_startup() && *settings_sync_folder()) {
        SyncResult sync_result;
        std::string sync_error;
        if (interactive_sync(&sync_result, sync_error)) {
            g_print("[Kite] Synced with %s: %d bookmark(s), %d pin(s), %d history entr%s.\n",
                    settings_sync_folder(), sync_result.bookmarks_added, sync_result.pins_added,
                    sync_result.history_added, sync_result.history_added == 1 ? "y" : "ies");
        } else {
            g_printerr("[Kite] Sync failed: %s\n", sync_error.c_str());
        }
    }

    save_settings();

    static const std::string BROWSER_CSS = std::string(R"CSS(
        window.kite-window { background-color: #e7edf7; }
        .kite-toolbar {
            background-color: #eef3fb;
            border-bottom: 1px solid rgba(0, 0, 0, 0.08);
            padding: 8px 12px;
        }
        .kite-toolbar button {
            background: transparent;
            background-image: none;
            border: none;
            box-shadow: none;
            border-radius: 10px;
            padding: 6px;
            min-width: 16px;
            min-height: 16px;
            color: #414f66;
        }
        .kite-toolbar button:hover { background-color: rgba(60, 64, 67, 0.08); }
        .kite-toolbar button:active,
        .kite-toolbar button:checked { background-color: rgba(26, 115, 232, 0.12); color: #295ed8; }
        .kite-toolbar button.kite-zoom-btn { font-size: 11px; padding: 3px 7px; opacity: 0.72; }
        .kite-toolbar button.kite-zoom-btn.zoom-active {
            opacity: 1.0;
            background-color: rgba(26, 115, 232, 0.14);
            color: #295ed8;
            font-weight: 600;
        }
        .kite-link-preview {
            background-color: rgba(23, 36, 60, 0.9);
            color: #f4f7fc;
            font-size: 11.5px;
            padding: 3px 9px;
            border-top-right-radius: 7px;
        }
        notebook.kite-notebook > header > tabs > tab button.tab-mute-btn { padding: 1px 3px; }
        .kite-toolbar entry.kite-omnibox {
            background-color: #ffffff;
            background-image: none;
            color: #17243c;
            border: 1px solid #cbd6e8;
            border-radius: 10px;
            padding: 5px 13px;
            min-height: 26px;
            box-shadow: none;
        }
        .kite-toolbar entry.kite-omnibox:focus {
            border-color: #295ed8;
            box-shadow: 0 0 0 2px rgba(26, 115, 232, 0.18);
        }
        .kite-toolbar entry.kite-omnibox image { color: #5f6368; }
        .kite-toolbar entry.incognito-mode {
            background-color: #241533;
            color: #d7c2ff;
            border-color: #8e44ad;
        }
        notebook.kite-notebook > header {
            background-color: #eef3fb;
            border-bottom: 1px solid rgba(0, 0, 0, 0.06);
        }
        notebook.kite-notebook > header > tabs > tab {
            background-color: transparent;
            background-image: none;
            border: none;
            box-shadow: none;
            border-radius: 9px;
            padding: 2px 10px;
            margin: 4px 2px;
            min-height: 27px;
        }
        notebook.kite-notebook > header > tabs > tab:hover { background-color: rgba(60, 64, 67, 0.07); }
        notebook.kite-notebook > header > tabs > tab:checked {
            background-color: #ffffff;
            box-shadow: inset 0 -2px #295ed8, 0 1px 3px rgba(25, 50, 90, 0.13);
        }
        notebook.kite-notebook > header > tabs > tab button {
            background: transparent;
            border: none;
            box-shadow: none;
            border-radius: 999px;
            padding: 1px;
            min-width: 15px;
            min-height: 15px;
        }
        notebook.kite-notebook > header > tabs > tab button:hover { background-color: rgba(60, 64, 67, 0.12); }
        notebook.kite-notebook > header > tabs > tab label { color: #414f66; }
        notebook.kite-notebook > header > tabs > tab .tab-suspended { opacity: 0.58; }
        notebook.kite-notebook.vertical-tabs > header {
            border-bottom: none;
            border-right: 1px solid rgba(0, 0, 0, 0.08);
            min-width: 196px;
            padding: 6px 4px;
        }
        window.kite-dark notebook.kite-notebook.vertical-tabs > header {
            border-right-color: #303d53;
        }
        notebook.kite-notebook.vertical-tabs > header > tabs > tab {
            margin: 2px 4px;
            padding: 5px 10px;
            min-height: 30px;
        }
        notebook.kite-split-notebook { border-left: 1px solid rgba(0, 0, 0, 0.08); }
        paned.kite-split-pane > separator { background-color: rgba(0, 0, 0, 0.10); min-width: 1px; }
        window.kite-dark notebook.kite-notebook > header > tabs > tab label { color: #e6efff; }
        window.kite-dark notebook.kite-notebook > header > tabs > tab button { color: #9aa0a6; }
        progressbar.kite-progress { min-height: 3px; }
        progressbar.kite-progress trough { min-height: 3px; background: transparent; border: none; box-shadow: none; }
        progressbar.kite-progress progress { min-height: 3px; background-color: #295ed8; border-radius: 0; }

        window.kite-dark.kite-window { background-color: #121214; }
        window.kite-dark .kite-toolbar {
            background-color: #161e2d;
            border-bottom-color: #303d53;
        }
        window.kite-dark .kite-toolbar button { color: #e6efff; }
        window.kite-dark .kite-toolbar button:hover { background-color: rgba(232, 234, 237, 0.10); }
        window.kite-dark .kite-toolbar button:active,
        window.kite-dark .kite-toolbar button:checked {
            background-color: rgba(138, 180, 248, 0.18);
            color: #8bbaff;
        }
        window.kite-dark .kite-toolbar entry.kite-omnibox {
            background-color: #243045;
            color: #e6efff;
            border-color: #414f66;
        }
        window.kite-dark .kite-toolbar entry.kite-omnibox:focus {
            border-color: #8bbaff;
            box-shadow: 0 0 0 2px rgba(138, 180, 248, 0.20);
        }
        window.kite-dark .kite-toolbar entry.kite-omnibox image { color: #9aa0a6; }
        window.kite-dark notebook.kite-notebook > header {
            background-color: #161e2d;
            border-bottom-color: #303d53;
        }
        window.kite-dark notebook.kite-notebook > header > tabs > tab:hover {
            background-color: rgba(232, 234, 237, 0.08);
        }
        window.kite-dark notebook.kite-notebook > header > tabs > tab:checked {
            background-color: #243045;
            box-shadow: inset 0 -2px #8bbaff;
        }
        window.kite-dark notebook.kite-split-notebook { border-left-color: #303d53; }
        window.kite-dark paned.kite-split-pane > separator { background-color: #303d53; }

        /* Profile avatar in the toolbar */
        .kite-toolbar label.profile-avatar {
            min-width: 22px;
            min-height: 22px;
            padding: 1px;
            border-radius: 999px;
            color: #ffffff;
            font-size: 10px;
            font-weight: 700;
        }

        /* Command palette */
        window.kite-command-window {
            background-color: #ffffff;
            border: 1px solid rgba(0, 0, 0, 0.12);
            border-radius: 14px;
        }
        .kite-command-window .kite-command-entry {
            min-height: 34px;
            padding: 6px 12px;
            border: 1px solid #cbd6e8;
            border-radius: 10px;
            background-image: none;
            background-color: #eef3fb;
            color: #17243c;
            box-shadow: none;
        }
        .kite-command-window .kite-command-entry:focus {
            border-color: #295ed8;
            box-shadow: 0 0 0 2px rgba(26, 115, 232, 0.18);
        }
        .kite-command-window .command-list { background-color: transparent; }
        .kite-command-window .command-list row {
            padding: 2px 6px;
            border-radius: 8px;
            margin: 1px 8px;
        }
        .kite-command-window .command-list row:selected { background-color: rgba(26, 115, 232, 0.12); }
        .kite-command-window .command-title { color: #17243c; font-size: 13.5px; font-weight: 600; }
        .kite-command-window .command-detail { color: #5f6368; font-size: 12px; }
        .kite-command-window .command-kind {
            color: #5f6368;
            font-size: 10px;
            font-weight: 700;
            letter-spacing: .07em;
        }
        .kite-command-window .command-footer { color: #80868b; font-size: 11.5px; }
        window.kite-command-window.kite-dark {
            background-color: #161e2d;
            border-color: #414f66;
        }
        window.kite-command-window.kite-dark .kite-command-entry {
            background-color: #243045;
            color: #e6efff;
            border-color: #414f66;
        }
        window.kite-command-window.kite-dark .kite-command-entry:focus {
            border-color: #8bbaff;
            box-shadow: 0 0 0 2px rgba(138, 180, 248, 0.20);
        }
        window.kite-command-window.kite-dark .command-list row:selected {
            background-color: rgba(138, 180, 248, 0.16);
        }
        window.kite-command-window.kite-dark .command-title { color: #e6efff; }
        window.kite-command-window.kite-dark .command-detail,
        window.kite-command-window.kite-dark .command-kind,
        window.kite-command-window.kite-dark .command-footer { color: #9aa0a6; }

        .kite-toolbar button:disabled { opacity: 0.38; }
        .kite-toolbar button, .tab-actions button, notebook.kite-notebook > header > tabs > tab {
            transition: background-color 140ms ease, box-shadow 140ms ease;
        }
        .kite-toolbar button:focus, .tab-actions button:focus {
            outline-style: solid;
            outline-width: 2px;
            outline-offset: -2px;
            outline-color: #295ed8;
            box-shadow: 0 0 0 2px rgba(41, 94, 216, 0.22);
        }
        window.kite-dark .kite-toolbar button:focus, window.kite-dark .tab-actions button:focus {
            outline-style: solid;
            outline-width: 2px;
            outline-offset: -2px;
            outline-color: #8bbaff;
            box-shadow: 0 0 0 2px rgba(139, 186, 255, 0.28);
        }
        .kite-toolbar separator { margin: 8px 0; background-color: rgba(125,145,180,.35); }
        .tab-actions { margin: 4px 8px; }
        .tab-actions button {
            background: transparent;
            color: #35527c;
            border: none;
            border-radius: 8px;
            padding: 3px 8px;
            font-size: 12px;
            box-shadow: none;
        }
        .tab-actions button:last-child { background-color: rgba(70,126,235,.10); }
        window.kite-dark .tab-actions button { color: #bed6ff; }
        .tab-actions button:hover, .kite-command-window .command-list row:hover {
            background-color: rgba(70,126,235,.19);
        }
        notebook.kite-notebook.inactive-pane > header > tabs > tab:checked,
        window.kite-dark notebook.kite-notebook.inactive-pane > header > tabs > tab:checked {
            box-shadow: inset 0 -2px rgba(128,144,167,.4);
        }
        paned.kite-split-pane > separator:hover, window.kite-dark paned.kite-split-pane > separator:hover {
            background-color: #548af7;
        }
        .kite-toolbar entry.kite-omnibox.incognito-mode,
        window.kite-dark .kite-toolbar entry.kite-omnibox.incognito-mode {
            background-color: #302041;
            color: #eadbff;
            border-color: #ab80de;
        }
        notebook.kite-notebook > header > tabs > tab button.group-blue { background: #2856b8; padding: 2px 6px; }
        notebook.kite-notebook > header > tabs > tab button.group-green { background: #087353; padding: 2px 6px; }
        notebook.kite-notebook > header > tabs > tab button.group-orange { background: #a04a09; padding: 2px 6px; }
        notebook.kite-notebook > header > tabs > tab button.group-purple { background: #7940ac; padding: 2px 6px; }
        notebook.kite-notebook > header > tabs > tab button.group-red { background: #b43158; padding: 2px 6px; }
        notebook.kite-notebook > header > tabs > tab button.group-chip label { color: white; }
    )CSS") + kAvatarCss;

    GtkCssProvider *css_provider = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css_provider, kite_high_contrast() ? "" : BROWSER_CSS.c_str(), -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css_provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    init_adblocker();
    flash_init_embeds();
    tracking_protection_init();
    init_dark_mode();

    app_context_init();
    WebKitWebContext *context = app_webkit_context();
    webkit_web_context_set_cache_model(context, WEBKIT_CACHE_MODEL_WEB_BROWSER);
    privacy_apply_context(context);
    init_kite_pages(context);
    init_downloads(context);
    extensions_init(context);

    g_unix_signal_add(SIGTERM, on_quit_signal, nullptr);
    g_unix_signal_add(SIGINT, on_quit_signal, nullptr);

    if (app_url)
        create_app_window(app_url);
    else
        create_browser_window(startup_url);
    g_free(startup_url);
    if (!profile_is_guest())
        backup_scheduler_start();
    gtk_main();

    backup_scheduler_shutdown();
    if (!app_url && !profile_is_guest() && !session_snapshot_pending())
        session_end();
    if (settings_prune_expired_permissions(true) > 0)
        save_settings();
    privacy_clear_on_exit();
    history_close();
    if (profile_is_guest())
        profile_cleanup_guest();
    return 0;
}
