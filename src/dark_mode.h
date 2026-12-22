#pragma once

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

void init_dark_mode();
void apply_dark_mode(bool enable);
void apply_theme_mode(const char *mode);
void toggle_dark_mode();
void on_dark_mode_toggled(GtkToggleButton *button, gpointer user_data);
void dark_mode_sync_webview(WebKitWebView *web_view);
void dark_mode_apply_webview_background(WebKitWebView *web_view);
bool dark_mode_detect_system_preference();
