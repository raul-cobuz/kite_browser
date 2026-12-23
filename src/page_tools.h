#pragma once

#include <webkit2/webkit2.h>

// Page-level tools that use native WebKitGTK APIs.
void print_active_page();
void save_active_page_as_pdf();
void screenshot_active_page(bool full_page);
void toggle_reader_mode();

void edit_reading_item();
void restore_highlights(WebKitWebView *view);
void manage_password();
void open_password_manager(const char *initial_origin = nullptr);
