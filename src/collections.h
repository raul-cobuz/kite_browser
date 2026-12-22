#pragma once

#include <webkit2/webkit2.h>
#include <string>

std::string live_group(WebKitWebView *view);
void set_live_group(WebKitWebView *view, const std::string &name);
void append_group_menu(GtkWidget *menu, WebKitWebView *view);
void expand_group(WebKitWebView *view);
void toggle_bookmark_bar();
void refresh_bookmark_bars();
