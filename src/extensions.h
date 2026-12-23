#pragma once

#include <glib.h>
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <string>
#include <vector>

struct ExtensionCommand {
    std::string name;
    std::string shortcut;
    std::string description;
};

struct ExtensionInfo {
    std::string id;
    std::string name;
    std::string version;
    std::string description;
    std::string path;
    std::string manifest_json;
    std::vector<std::string> permissions;
    std::vector<std::string> host_permissions;
    std::vector<std::string> background_scripts;
    std::string background_page;
    std::string options_page;
    std::string popup_page;
    std::string popup_title;
    std::string icon_path;
    std::vector<ExtensionCommand> commands;
    int dnr_rule_count = 0;
    bool worker = false;
    bool incognito = false;
    std::string token;
    std::string diagnostics;
    std::vector<std::string> sites;
    std::vector<std::string> withheld;
    bool valid = false;
    bool enabled = false;
    bool signature_verified = false;
    std::string signature_algorithm;
    int script_count = 0;
    int style_count = 0;
    std::string error;

    bool has_background() const { return !background_scripts.empty() || !background_page.empty(); }
    bool has_options() const { return !options_page.empty(); }
    bool has_popup() const { return !popup_page.empty(); }
};

// Creates the extension directory, registers the kite-ext scheme and injects
// enabled content scripts and background pages.
void extensions_init(WebKitWebContext *context = nullptr);

// Registers the kite-ext:// scheme on an additional WebKit context.
void extensions_register_scheme(WebKitWebContext *context);

// Rescans the extension directory and rebuilds injected scripts, background
// pages and API handlers.
void extensions_reload();

std::vector<ExtensionInfo> extensions_list();
const gchar *extensions_directory();

// Installs a folder containing manifest.json under the Kite data directory.
// The folder is copied; the source is left untouched.
bool extensions_install_from_folder(const gchar *source_dir, std::string *error, bool review = false);
bool extensions_install_from_zip(const gchar *zip_path, std::string *error, bool review = false);
bool extensions_set_enabled(const gchar *id, bool enabled);
bool extensions_remove(const gchar *id);

bool extensions_open_options(const gchar *id);
bool extensions_show_popup(const gchar *id, GtkWidget *relative_to);
void extensions_show_toolbar_popover(GtkWidget *relative_to);
bool extensions_handle_key_press(guint keyval, GdkModifierType state, GtkWidget *popover_anchor);

bool extension_has_permission(const gchar *id, const gchar *permission);

void extensions_tab_event(WebKitWebView *view, const char *event);
void extensions_page_menu(WebKitWebView *view, WebKitContextMenu *menu, WebKitHitTestResult *hit);
bool extensions_change_access(const std::string &id, const std::string &site);
