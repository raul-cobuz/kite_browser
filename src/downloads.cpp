#include "downloads.h"

#include <glib/gstdio.h>

#include <string>
#include <unordered_map>

#include "app_context.h"
#include "browser_window.h"
#include "history.h"
#include "i18n.h"
#include "kite_urls.h"
#include "profile.h"
#include "settings.h"
#include "tabs.h"

typedef struct {
    gint64 db_id;
    GtkWidget *row;
    GtkWidget *name_label;
    GtkWidget *progress;
    GtkWidget *status;
    GtkWidget *open_button;
    GtkWidget *folder_button;
    GtkWidget *pause_button;
    GtkWidget *resume_button;
    GtkWidget *cancel_button;
    WebKitDownload *download;
    gchar *filename;
    gchar *url;
    gchar *destination;
    gint64 received_bytes;
    gint64 total_bytes;
    gulong progress_id;
    gulong received_id;
    gulong finished_id;
    gulong failed_id;
    gulong decide_id;
    gboolean terminal;
    gboolean succeeded;
    gboolean user_paused;
} DownloadItem;

static std::unordered_map<gint64, DownloadItem *> active_downloads_by_id;

static std::string format_bytes(gint64 bytes) {
    if (bytes <= 0)
        return "0 B";
    const char *units[] = {"B", "KB", "MB", "GB"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024.0 && u < 3) {
        v /= 1024.0;
        ++u;
    }
    g_autofree gchar *buf = u == 0 ? g_strdup_printf("%" G_GINT64_FORMAT " B", bytes)
                                   : g_strdup_printf("%.1f %s", v, units[u]);
    return buf ? buf : "";
}

static std::string destination_path_from_uri(const gchar *dest) {
    if (!dest || !*dest)
        return "";
    if (g_str_has_prefix(dest, "file://")) {
        g_autofree gchar *local = g_filename_from_uri(dest, nullptr, nullptr);
        return local ? local : dest;
    }
    return dest;
}

bool download_file_missing(const std::string &destination, const std::string &state) {
    if (state != "completed" || destination.empty())
        return false;
    std::string local = destination_path_from_uri(destination.c_str());
    return !local.empty() && !g_file_test(local.c_str(), G_FILE_TEST_EXISTS);
}

static void open_uri_or_path(const std::string &path_or_uri) {
    if (path_or_uri.empty())
        return;
    g_autofree gchar *uri = nullptr;
    if (g_path_is_absolute(path_or_uri.c_str()))
        uri = g_filename_to_uri(path_or_uri.c_str(), nullptr, nullptr);
    else
        uri = g_strdup(path_or_uri.c_str());
    if (!uri)
        return;

    GError *error = nullptr;
    gtk_show_uri_on_window(browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr, uri,
                           GDK_CURRENT_TIME, &error);
    if (error) {
        g_error_free(error);
        gchar *argv[] = {(gchar *)"xdg-open", (gchar *)path_or_uri.c_str(), nullptr};
        GError *spawn_err = nullptr;
        g_spawn_async(nullptr, argv, nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr, nullptr, &spawn_err);
        if (spawn_err) {
            g_printerr("[Kite] Could not open download path: %s\n", spawn_err->message);
            g_error_free(spawn_err);
        }
    }
}

static void persist_item(DownloadItem *item, const char *state, const char *error_msg = "") {
    if (!item || item->db_id <= 0 || profile_is_guest())
        return;
    DownloadRecord rec;
    rec.id = item->db_id;
    rec.filename = item->filename ? item->filename : "";
    rec.url = item->url ? item->url : "";
    rec.destination = item->destination ? item->destination : "";
    rec.received_bytes = item->received_bytes;
    rec.total_bytes = item->total_bytes;
    rec.finished_at = item->terminal ? g_get_real_time() : 0;
    rec.state = state ? state : "in_progress";
    rec.error_msg = error_msg ? error_msg : "";
    download_db_update(rec);
}

static void download_item_free(gpointer data) {
    DownloadItem *item = (DownloadItem *)data;
    if (!item)
        return;
    if (item->db_id > 0) {
        auto it = active_downloads_by_id.find(item->db_id);
        if (it != active_downloads_by_id.end() && it->second == item)
            active_downloads_by_id.erase(it);
    }
    if (item->download) {
        if (item->progress_id)
            g_signal_handler_disconnect(item->download, item->progress_id);
        if (item->received_id)
            g_signal_handler_disconnect(item->download, item->received_id);
        if (item->finished_id)
            g_signal_handler_disconnect(item->download, item->finished_id);
        if (item->failed_id)
            g_signal_handler_disconnect(item->download, item->failed_id);
        if (item->decide_id)
            g_signal_handler_disconnect(item->download, item->decide_id);
        g_object_unref(item->download);
    }
    g_free(item->filename);
    g_free(item->url);
    g_free(item->destination);
    g_free(item);
}

static void update_downloads_empty_state() {
    if (!browser().downloads_box || !browser().downloads_empty || !browser().downloads_scroller)
        return;
    GList *children = gtk_container_get_children(GTK_CONTAINER(browser().downloads_box));
    gboolean empty = children == nullptr;
    g_list_free(children);
    gtk_widget_set_visible(browser().downloads_empty, empty);
    gtk_widget_set_visible(browser().downloads_scroller, !empty);
}

static void refresh_row_missing_state(DownloadItem *item) {
    if (!item || !item->terminal || !item->succeeded)
        return;
    std::string dest = item->destination ? item->destination : "";
    bool missing = download_file_missing(dest, "completed");
    if (missing) {
        gtk_label_set_text(GTK_LABEL(item->status), kite_tr("Missing file (moved or deleted)"));
        gtk_widget_set_visible(item->open_button, FALSE);
        gtk_widget_set_visible(item->resume_button, TRUE);
        gtk_button_set_label(GTK_BUTTON(item->resume_button), kite_tr("Retry"));
    } else {
        std::string text = kite_tr("Completed");
        if (item->total_bytes > 0)
            text += " · " + format_bytes(item->total_bytes);
        else if (item->received_bytes > 0)
            text += " · " + format_bytes(item->received_bytes);
        gtk_label_set_text(GTK_LABEL(item->status), text.c_str());
        gtk_widget_set_visible(item->open_button, !dest.empty());
        gtk_widget_set_visible(item->resume_button, FALSE);
    }
    if (item->folder_button)
        gtk_widget_set_visible(item->folder_button, !dest.empty());
}

static gchar *download_suggested_filename(WebKitDownload *download) {
    const gchar *suggested = nullptr;
    WebKitURIResponse *response = webkit_download_get_response(download);
    if (response)
        suggested = webkit_uri_response_get_suggested_filename(response);

    gchar *name = nullptr;
    if (suggested && *suggested) {
        gchar *decoded = g_uri_unescape_string(suggested, nullptr);
        name = g_path_get_basename(decoded ? decoded : suggested);
        g_free(decoded);
    } else {
        WebKitURIRequest *request = webkit_download_get_request(download);
        const gchar *uri = request ? webkit_uri_request_get_uri(request) : nullptr;
        GUri *parsed = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, nullptr) : nullptr;
        if (parsed) {
            const gchar *path = g_uri_get_path(parsed);
            if (path && *path) {
                gchar *decoded = g_uri_unescape_string(path, nullptr);
                name = g_path_get_basename(decoded ? decoded : path);
                g_free(decoded);
            }
            g_uri_unref(parsed);
        }
    }

    if (!name || !*name || g_strcmp0(name, "/") == 0 || g_strcmp0(name, ".") == 0) {
        g_free(name);
        name = g_strdup("download");
    }
    return name;
}

bool download_open_file(gint64 id) {
    DownloadRecord rec;
    if (!download_db_get(id, rec) || rec.destination.empty())
        return false;
    std::string local = destination_path_from_uri(rec.destination.c_str());
    if (local.empty() || !g_file_test(local.c_str(), G_FILE_TEST_EXISTS))
        return false;
    open_uri_or_path(local);
    return true;
}

bool download_open_folder(gint64 id) {
    DownloadRecord rec;
    if (!download_db_get(id, rec) || rec.destination.empty())
        return false;
    std::string local = destination_path_from_uri(rec.destination.c_str());
    g_autofree gchar *dir = g_path_get_dirname(local.c_str());
    if (!dir || !*dir || !g_file_test(dir, G_FILE_TEST_IS_DIR))
        return false;
    open_uri_or_path(dir);
    return true;
}

bool download_pause(gint64 id) {
    auto it = active_downloads_by_id.find(id);
    if (it == active_downloads_by_id.end())
        return false;
    DownloadItem *item = it->second;
    if (!item || item->terminal || !item->download)
        return false;
    item->user_paused = TRUE;
    webkit_download_cancel(item->download);
    return true;
}

bool download_cancel(gint64 id) {
    auto it = active_downloads_by_id.find(id);
    if (it == active_downloads_by_id.end())
        return false;
    DownloadItem *item = it->second;
    if (!item || item->terminal || !item->download)
        return false;
    item->user_paused = FALSE;
    webkit_download_cancel(item->download);
    gtk_label_set_text(GTK_LABEL(item->status), kite_tr("Cancelling…"));
    gtk_widget_set_sensitive(item->cancel_button, FALSE);
    return true;
}

bool download_resume_or_retry(gint64 id, bool is_resume) {
    DownloadRecord rec;
    if (!download_db_get(id, rec) || rec.url.empty())
        return false;
    WebKitWebContext *ctx = app_webkit_context();
    if (!ctx)
        return false;

    // Remove the stale UI row if present before starting the replacement download.
    auto it = active_downloads_by_id.find(id);
    if (it != active_downloads_by_id.end() && it->second && it->second->row) {
        gtk_widget_destroy(it->second->row);
        update_downloads_empty_state();
    }

    WebKitDownload *dl = webkit_web_context_download_uri(ctx, rec.url.c_str());
    if (!dl)
        return false;
    g_object_set_data(G_OBJECT(dl), "kite-reuse-db-id", GINT_TO_POINTER(static_cast<int>(id)));
    if (!rec.destination.empty()) {
        std::string local = destination_path_from_uri(rec.destination.c_str());
        g_autofree gchar *dir = g_path_get_dirname(local.c_str());
        if (dir && g_file_test(dir, G_FILE_TEST_IS_DIR))
            g_object_set_data_full(G_OBJECT(dl), "kite-auto-dest", g_strdup(local.c_str()), g_free);
    }
    if (is_resume) {
        rec.state = "in_progress";
        rec.error_msg = "Restarting download (byte-range resume is not exposed by WebKitGTK)";
        download_db_update(rec);
    }
    g_object_unref(dl);
    return true;
}

bool download_remove(gint64 id) {
    auto it = active_downloads_by_id.find(id);
    if (it != active_downloads_by_id.end() && it->second) {
        if (!it->second->terminal && it->second->download)
            webkit_download_cancel(it->second->download);
        if (it->second->row)
            gtk_widget_destroy(it->second->row);
        update_downloads_empty_state();
    }
    return download_db_delete(id);
}

void downloads_clear_finished() {
    download_db_clear_finished();
    if (!browser().downloads_box)
        return;
    GList *children = gtk_container_get_children(GTK_CONTAINER(browser().downloads_box));
    for (GList *l = children; l; l = l->next) {
        GtkWidget *row = GTK_WIDGET(l->data);
        DownloadItem *item = (DownloadItem *)g_object_get_data(G_OBJECT(row), "kite-download-item");
        if (item && item->terminal)
            gtk_widget_destroy(row);
    }
    g_list_free(children);
    update_downloads_empty_state();
}

static void on_open_clicked(GtkButton *, gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item)
        return;
    const gchar *destination = item->destination;
    if (!destination && item->download)
        destination = webkit_download_get_destination(item->download);
    if (!destination || !*destination)
        return;
    std::string local = destination_path_from_uri(destination);
    if (!g_file_test(local.c_str(), G_FILE_TEST_EXISTS)) {
        refresh_row_missing_state(item);
        return;
    }
    open_uri_or_path(local);
}

static void on_folder_clicked(GtkButton *, gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item)
        return;
    const gchar *destination = item->destination;
    if (!destination && item->download)
        destination = webkit_download_get_destination(item->download);
    if (!destination || !*destination)
        return;
    std::string local = destination_path_from_uri(destination);
    g_autofree gchar *dir = g_path_get_dirname(local.c_str());
    if (dir && g_file_test(dir, G_FILE_TEST_IS_DIR))
        open_uri_or_path(dir);
}

static void on_pause_clicked(GtkButton *, gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item || item->terminal || !item->download)
        return;
    item->user_paused = TRUE;
    webkit_download_cancel(item->download);
}

static void on_resume_clicked(GtkButton *, gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item || item->db_id <= 0)
        return;
    bool was_paused = item->user_paused != FALSE;
    download_resume_or_retry(item->db_id, was_paused);
}

static void on_cancel_clicked(GtkButton *, gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item || item->terminal || !item->download)
        return;
    item->user_paused = FALSE;
    webkit_download_cancel(item->download);
    gtk_label_set_text(GTK_LABEL(item->status), kite_tr("Cancelling…"));
    gtk_widget_set_sensitive(item->cancel_button, FALSE);
}

static void on_download_received_data(WebKitDownload *download, guint64 data_length, gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item || item->terminal)
        return;
    item->received_bytes = static_cast<gint64>(webkit_download_get_received_data_length(download));
    (void)data_length;
    WebKitURIResponse *resp = webkit_download_get_response(download);
    if (resp)
        item->total_bytes = static_cast<gint64>(webkit_uri_response_get_content_length(resp));
}

static void on_download_progress_changed(GObject *, GParamSpec *, gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item || item->terminal || !item->download)
        return;
    gdouble progress = CLAMP(webkit_download_get_estimated_progress(item->download), 0.0, 1.0);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(item->progress), progress);
    item->received_bytes = static_cast<gint64>(webkit_download_get_received_data_length(item->download));
    WebKitURIResponse *resp = webkit_download_get_response(item->download);
    if (resp)
        item->total_bytes = static_cast<gint64>(webkit_uri_response_get_content_length(resp));
    g_autofree gchar *text = item->total_bytes > 0
        ? g_strdup_printf("Downloading… %d%% (%s / %s)", (int)(progress * 100.0),
                          format_bytes(item->received_bytes).c_str(), format_bytes(item->total_bytes).c_str())
        : g_strdup_printf("Downloading… %d%% (%s)", (int)(progress * 100.0),
                          format_bytes(item->received_bytes).c_str());
    gtk_label_set_text(GTK_LABEL(item->status), text);
}

static void on_download_finished(WebKitDownload *download, gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item)
        return;
    item->terminal = TRUE;
    item->succeeded = TRUE;
    item->received_bytes = static_cast<gint64>(webkit_download_get_received_data_length(download));
    if (item->total_bytes <= 0)
        item->total_bytes = item->received_bytes;
    const gchar *destination = webkit_download_get_destination(download);
    if (destination) {
        std::string local = destination_path_from_uri(destination);
        g_free(item->destination);
        item->destination = g_strdup(local.c_str());
    }
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(item->progress), 1.0);
    gtk_widget_set_visible(item->pause_button, FALSE);
    gtk_widget_set_visible(item->cancel_button, FALSE);
    persist_item(item, "completed");
    refresh_row_missing_state(item);
}

static void on_download_failed(WebKitDownload *download, GError *error, gpointer user_data) {
    (void)download;
    DownloadItem *item = (DownloadItem *)user_data;
    if (!item)
        return;
    item->terminal = TRUE;
    item->succeeded = FALSE;
    gtk_widget_set_visible(item->pause_button, FALSE);
    gtk_widget_set_visible(item->cancel_button, FALSE);
    gtk_widget_set_visible(item->open_button, FALSE);
    gtk_widget_set_visible(item->resume_button, item->url && *item->url);

    if (item->user_paused) {
        gtk_button_set_label(GTK_BUTTON(item->resume_button), kite_tr("Resume"));
        gtk_label_set_text(GTK_LABEL(item->status), kite_tr("Paused"));
        persist_item(item, "paused", "Paused by user");
    } else if (error && error->domain == WEBKIT_DOWNLOAD_ERROR &&
               error->code == WEBKIT_DOWNLOAD_ERROR_CANCELLED_BY_USER) {
        gtk_button_set_label(GTK_BUTTON(item->resume_button), kite_tr("Retry"));
        gtk_label_set_text(GTK_LABEL(item->status), kite_tr("Cancelled"));
        persist_item(item, "cancelled", "Cancelled by user");
    } else {
        gtk_button_set_label(GTK_BUTTON(item->resume_button), kite_tr("Retry"));
        std::string err_str = error && error->message ? error->message : "unknown error";
        g_autofree gchar *text = g_strdup_printf("Failed: %s", err_str.c_str());
        gtk_label_set_text(GTK_LABEL(item->status), text);
        persist_item(item, "failed", err_str.c_str());
    }
}

static DownloadItem *create_download_row_widget(gint64 db_id, WebKitDownload *download,
                                                const gchar *filename, const gchar *url,
                                                const gchar *destination, const char *initial_state,
                                                gint64 received, gint64 total, const char *err_msg,
                                                bool prepend) {
    DownloadItem *item = g_new0(DownloadItem, 1);
    item->db_id = db_id;
    item->download = download ? (WebKitDownload *)g_object_ref(download) : nullptr;
    item->filename = g_strdup(filename ? filename : "download");
    item->url = g_strdup(url ? url : "");
    item->destination = g_strdup(destination ? destination : "");
    item->received_bytes = received;
    item->total_bytes = total;
    if (db_id > 0)
        active_downloads_by_id[db_id] = item;

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    item->row = row;

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *label = gtk_label_new(item->filename);
    item->name_label = label;
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 30);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_box_pack_start(GTK_BOX(top), label, TRUE, TRUE, 0);

    item->pause_button = gtk_button_new_from_icon_name("media-playback-pause-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(item->pause_button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(item->pause_button, kite_tr("Pause download"));
    gtk_box_pack_start(GTK_BOX(top), item->pause_button, FALSE, FALSE, 0);

    item->resume_button = gtk_button_new_with_label(kite_tr("Retry"));
    gtk_button_set_relief(GTK_BUTTON(item->resume_button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(item->resume_button, kite_tr("Resume or retry download"));
    gtk_box_pack_start(GTK_BOX(top), item->resume_button, FALSE, FALSE, 0);

    item->cancel_button = gtk_button_new_from_icon_name("process-stop-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(item->cancel_button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(item->cancel_button, kite_tr("Cancel download"));
    gtk_box_pack_start(GTK_BOX(top), item->cancel_button, FALSE, FALSE, 0);

    item->open_button = gtk_button_new_with_label(kite_tr("Open"));
    gtk_button_set_relief(GTK_BUTTON(item->open_button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(item->open_button, kite_tr("Open downloaded file"));
    gtk_box_pack_start(GTK_BOX(top), item->open_button, FALSE, FALSE, 0);

    item->folder_button = gtk_button_new_from_icon_name("folder-open-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(item->folder_button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(item->folder_button, kite_tr("Open containing folder"));
    gtk_box_pack_start(GTK_BOX(top), item->folder_button, FALSE, FALSE, 0);

    item->progress = gtk_progress_bar_new();
    item->status = gtk_label_new(kite_tr("Downloading…"));
    gtk_label_set_xalign(GTK_LABEL(item->status), 0.0f);
    gtk_style_context_add_class(gtk_widget_get_style_context(item->status), "dim-label");

    gtk_box_pack_start(GTK_BOX(row), top, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), item->progress, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), item->status, FALSE, FALSE, 0);
    gtk_widget_set_margin_start(row, 8);
    gtk_widget_set_margin_end(row, 8);
    gtk_widget_set_margin_top(row, 6);
    gtk_widget_set_margin_bottom(row, 6);

    g_object_set_data_full(G_OBJECT(row), "kite-download-item", item, download_item_free);

    g_signal_connect(item->pause_button, "clicked", G_CALLBACK(on_pause_clicked), item);
    g_signal_connect(item->resume_button, "clicked", G_CALLBACK(on_resume_clicked), item);
    g_signal_connect(item->cancel_button, "clicked", G_CALLBACK(on_cancel_clicked), item);
    g_signal_connect(item->open_button, "clicked", G_CALLBACK(on_open_clicked), item);
    g_signal_connect(item->folder_button, "clicked", G_CALLBACK(on_folder_clicked), item);

    if (download) {
        item->progress_id =
            g_signal_connect(download, "notify::estimated-progress", G_CALLBACK(on_download_progress_changed), item);
        item->received_id =
            g_signal_connect(download, "received-data", G_CALLBACK(on_download_received_data), item);
        item->finished_id = g_signal_connect(download, "finished", G_CALLBACK(on_download_finished), item);
        item->failed_id = g_signal_connect(download, "failed", G_CALLBACK(on_download_failed), item);
    }

    gtk_box_pack_start(GTK_BOX(browser().downloads_box), row, FALSE, FALSE, 0);
    if (prepend)
        gtk_box_reorder_child(GTK_BOX(browser().downloads_box), row, 0);
    gtk_widget_show_all(row);

    std::string st = initial_state ? initial_state : "in_progress";
    if (download && st == "in_progress") {
        gtk_widget_set_visible(item->open_button, FALSE);
        gtk_widget_set_visible(item->folder_button, FALSE);
        gtk_widget_set_visible(item->resume_button, FALSE);
    } else {
        item->terminal = TRUE;
        item->succeeded = (st == "completed");
        item->user_paused = (st == "paused");
        gtk_widget_set_visible(item->pause_button, FALSE);
        gtk_widget_set_visible(item->cancel_button, FALSE);
        if (st == "completed") {
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(item->progress), 1.0);
            refresh_row_missing_state(item);
        } else {
            gtk_widget_set_visible(item->open_button, FALSE);
            gtk_widget_set_visible(item->folder_button, item->destination && *item->destination);
            gtk_widget_set_visible(item->resume_button, item->url && *item->url);
            gtk_button_set_label(GTK_BUTTON(item->resume_button),
                                 st == "paused" ? kite_tr("Resume") : kite_tr("Retry"));
            std::string lbl = st == "paused" ? kite_tr("Paused")
                            : st == "cancelled" ? kite_tr("Cancelled")
                                                : (err_msg && *err_msg ? std::string("Failed: ") + err_msg : kite_tr("Failed"));
            gtk_label_set_text(GTK_LABEL(item->status), lbl.c_str());
        }
    }
    update_downloads_empty_state();
    return item;
}

static gboolean on_decide_destination(WebKitDownload *download, const gchar *suggested_filename,
                                      gpointer user_data) {
    DownloadItem *item = (DownloadItem *)user_data;
    const gchar *filename = suggested_filename && *suggested_filename ? suggested_filename : nullptr;
    if (!filename && item)
        filename = item->filename;
    if (!filename || !*filename)
        filename = "download";

    gchar *safe_filename = g_path_get_basename(filename);
    filename = safe_filename;

    if (item && item->name_label && g_strcmp0(item->filename, filename) != 0) {
        g_free(item->filename);
        item->filename = g_strdup(filename);
        gtk_label_set_text(GTK_LABEL(item->name_label), filename);
    }

    const gchar *auto_dest = static_cast<const gchar *>(g_object_get_data(G_OBJECT(download), "kite-auto-dest"));
    if (auto_dest && *auto_dest) {
        g_autofree gchar *uri = g_filename_to_uri(auto_dest, nullptr, nullptr);
        if (uri) {
            webkit_download_set_allow_overwrite(download, TRUE);
            webkit_download_set_destination(download, uri);
            if (item) {
                g_free(item->destination);
                item->destination = g_strdup(auto_dest);
                persist_item(item, "in_progress");
            }
            g_free(safe_filename);
            return TRUE;
        }
    }

    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        "Save file", browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
        GTK_FILE_CHOOSER_ACTION_SAVE, "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), filename);
    const gchar *directory = settings_download_directory();
    if (directory && *directory && g_file_test(directory, G_FILE_TEST_IS_DIR))
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), directory);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        gchar *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        gchar *uri = path ? g_filename_to_uri(path, nullptr, nullptr) : nullptr;
        if (uri) {
            webkit_download_set_allow_overwrite(download, TRUE);
            webkit_download_set_destination(download, uri);
        } else {
            webkit_download_cancel(download);
        }
        if (item && path) {
            g_free(item->destination);
            item->destination = g_strdup(path);
            persist_item(item, "in_progress");
        }
        g_free(uri);
        g_free(path);
    } else {
        webkit_download_cancel(download);
    }
    gtk_widget_destroy(dialog);
    g_free(safe_filename);
    return TRUE;
}

void on_download_started(WebKitWebContext *context, WebKitDownload *download, gpointer user_data) {
    (void)context;
    (void)user_data;
    if (!download)
        return;

    WindowScope scope(GTK_WIDGET(webkit_download_get_web_view(download)));
    g_autofree gchar *filename = download_suggested_filename(download);
    WebKitURIRequest *req = webkit_download_get_request(download);
    const gchar *url = req ? webkit_uri_request_get_uri(req) : "";

    gint64 db_id = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(download), "kite-reuse-db-id"));
    if (db_id <= 0 && !profile_is_guest()) {
        DownloadRecord rec;
        rec.filename = filename ? filename : "download";
        rec.url = url ? url : "";
        rec.started_at = g_get_real_time();
        rec.state = "in_progress";
        db_id = download_db_insert(rec);
    }

    DownloadItem *item = browser().downloads_box
        ? create_download_row_widget(db_id, download, filename, url, "", "in_progress", 0, 0, "", true)
        : nullptr;
    gulong decide_id = g_signal_connect(download, "decide-destination", G_CALLBACK(on_decide_destination), item);
    if (item)
        item->decide_id = decide_id;
}

static void populate_persisted_downloads() {
    if (!browser().downloads_box || profile_is_guest())
        return;
    download_db_mark_interrupted_on_startup();
    auto rows = download_db_list("", 25);
    for (const auto &rec : rows) {
        if (active_downloads_by_id.count(rec.id))
            continue;
        create_download_row_widget(rec.id, nullptr, rec.filename.c_str(), rec.url.c_str(),
                                   rec.destination.c_str(), rec.state.c_str(),
                                   rec.received_bytes, rec.total_bytes, rec.error_msg.c_str(), false);
    }
}

static void on_popover_show(GtkWidget *, gpointer) {
    if (!browser().downloads_box)
        return;
    GList *children = gtk_container_get_children(GTK_CONTAINER(browser().downloads_box));
    for (GList *l = children; l; l = l->next) {
        GtkWidget *row = GTK_WIDGET(l->data);
        DownloadItem *item = (DownloadItem *)g_object_get_data(G_OBJECT(row), "kite-download-item");
        if (item)
            refresh_row_missing_state(item);
    }
    g_list_free(children);
}

static void on_clear_clicked(GtkButton *, gpointer) {
    downloads_clear_finished();
}

GtkWidget *create_downloads_button() {
    if (browser().downloads_button)
        return browser().downloads_button;

    browser().downloads_button = gtk_menu_button_new();
    gtk_button_set_image(GTK_BUTTON(browser().downloads_button),
                         gtk_image_new_from_icon_name("folder-download-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_button_set_always_show_image(GTK_BUTTON(browser().downloads_button), TRUE);
    gtk_widget_set_tooltip_text(browser().downloads_button, kite_tr("Downloads (Ctrl+J)"));

    GtkWidget *popover = gtk_popover_new(browser().downloads_button);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(browser().downloads_button), popover);
    g_signal_connect(popover, "show", G_CALLBACK(on_popover_show), nullptr);

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_margin_start(content, 8);
    gtk_widget_set_margin_end(content, 8);
    gtk_widget_set_margin_top(content, 8);
    gtk_widget_set_margin_bottom(content, 8);
    gtk_container_add(GTK_CONTAINER(popover), content);

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *title = gtk_label_new(nullptr);
    gtk_label_set_markup(GTK_LABEL(title), "<b>Downloads</b>");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_box_pack_start(GTK_BOX(header), title, TRUE, TRUE, 0);

    GtkWidget *view_all = gtk_button_new_with_label(kite_tr("Show all"));
    gtk_button_set_relief(GTK_BUTTON(view_all), GTK_RELIEF_NONE);
    g_signal_connect(view_all, "clicked", G_CALLBACK(+[](GtkButton *, gpointer pop) {
        gtk_popover_popdown(GTK_POPOVER(pop));
        create_new_tab(KITE_DOWNLOADS_URL);
    }), popover);
    gtk_box_pack_start(GTK_BOX(header), view_all, FALSE, FALSE, 0);

    GtkWidget *clear = gtk_button_new_with_label(kite_tr("Clear finished"));
    gtk_button_set_relief(GTK_BUTTON(clear), GTK_RELIEF_NONE);
    g_signal_connect(clear, "clicked", G_CALLBACK(on_clear_clicked), nullptr);
    gtk_box_pack_start(GTK_BOX(header), clear, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), header, FALSE, FALSE, 0);

    browser().downloads_empty = gtk_label_new(kite_tr("No downloads yet"));
    gtk_style_context_add_class(gtk_widget_get_style_context(browser().downloads_empty), "dim-label");
    gtk_widget_set_margin_top(browser().downloads_empty, 16);
    gtk_widget_set_margin_bottom(browser().downloads_empty, 16);
    gtk_box_pack_start(GTK_BOX(content), browser().downloads_empty, FALSE, FALSE, 0);

    browser().downloads_scroller = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(browser().downloads_scroller), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(browser().downloads_scroller, 440, 280);
    browser().downloads_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(browser().downloads_scroller), browser().downloads_box);
    gtk_box_pack_start(GTK_BOX(content), browser().downloads_scroller, TRUE, TRUE, 0);

    gtk_widget_show_all(content);
    populate_persisted_downloads();
    update_downloads_empty_state();
    return browser().downloads_button;
}

void init_downloads(WebKitWebContext *context) {
    if (!context)
        context = webkit_web_context_get_default();
    g_signal_connect(context, "download-started", G_CALLBACK(on_download_started), nullptr);
}
