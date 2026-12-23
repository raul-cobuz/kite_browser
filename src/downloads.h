#pragma once

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <string>

void init_downloads(WebKitWebContext *context);
void on_download_started(WebKitWebContext *context, WebKitDownload *download, gpointer user_data);

// Returns the toolbar download button; creates the downloads popover on first call.
GtkWidget *create_downloads_button();

// Actions backed by the persistent downloads manager (usable from popover and kite://downloads).
bool download_file_missing(const std::string &destination, const std::string &state);
bool download_open_file(gint64 id);
bool download_open_folder(gint64 id);
bool download_pause(gint64 id);
bool download_resume_or_retry(gint64 id, bool is_resume);
bool download_cancel(gint64 id);
bool download_remove(gint64 id);
void downloads_clear_finished();
