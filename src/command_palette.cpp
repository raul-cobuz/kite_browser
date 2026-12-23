#include "collections.h"
#include "command_palette.h"

#include <gdk/gdkkeysyms.h>
#include <gtk/gtk.h>

#include <string>
#include <vector>

#include "ai_chat.h"
#include "browser_window.h"
#include "dark_mode.h"
#include "find_bar.h"
#include "kite_urls.h"
#include "suggestions.h"
#include "page_tools.h"
#include "profile.h"
#include "session.h"
#include "settings.h"
#include "tabs.h"
#include "url_utils.h"

namespace {

enum class CommandKind {
    Action,
    Url,
    Tab,
    TabGroup,
};

struct CommandItem {
    CommandKind kind = CommandKind::Action;
    std::string id;
    std::string title;
    std::string detail;
    std::string url;
    int tab_id = 0;
};

struct PaletteWidgets {
    GtkWidget *window = nullptr;
    GtkWidget *entry = nullptr;
    GtkWidget *list = nullptr;
    std::vector<SavedTabGroup> groups;
};

PaletteWidgets palette;

void add_action(std::vector<CommandItem> &items, const char *id, const char *title, const char *detail) {
    CommandItem item;
    item.kind = CommandKind::Action;
    item.id = id;
    item.title = title;
    item.detail = detail;
    items.push_back(item);
}

std::vector<CommandItem> action_items() {
    std::vector<CommandItem> items;
    add_action(items, "new-window", "New window", "Ctrl+N");
    add_action(items, "move-window", "Move tab to new window", "Keep this page open");
    add_action(items, "bookmark-bar", "Toggle bookmark bar", "Ctrl+Alt+B");
    add_action(items, "new-tab", "New tab", "Ctrl+T");
    add_action(items, "tab-overview", "Tab overview", "Visual switcher with live previews (Ctrl+Shift+A)");
    add_action(items, "duplicate-tab", "Duplicate current tab", "Ctrl+Shift+U");
    add_action(items, "container", "New container tab", "Separate temporary cookies");
    add_action(items, "new-incognito", "New incognito tab", "Ctrl+Shift+P");
    add_action(items, "close-tab", "Close current tab", "Ctrl+W");
    add_action(items, "reopen-tab", "Reopen closed tab", "Ctrl+Shift+T");
    add_action(items, "reopen-window", "Restore closed window", "Ctrl+Shift+N");
    add_action(items, "reload", "Reload page", "Ctrl+R");
    add_action(items, "find", "Find in page", "Ctrl+F");
    if (!profile_is_guest() && !webview_is_incognito(get_active_webview()))
        add_action(items, "save-tab-group", "Save tab group", "Save regular tabs and the current split pair");
    add_action(items, "split", "Toggle split view", "Ctrl+\\");
    add_action(items, "ai-chat", "Open AI chat", "Free local or cloud AI (kite://ai)");
    add_action(items, "ai-sidebar", "Toggle AI sidebar", "Ctrl+Shift+L");
    add_action(items, "ai-summarize", "Summarize current page with AI", "Extract page text and summarize");
    add_action(items, "ai-ask-page", "Ask AI about current page", "Attach active page text to AI chat");
    add_action(items, "sleep-tabs", "Sleep inactive tabs", "Suspend background tabs to free memory");
    if (!webview_is_incognito(get_active_webview())) {
        add_action(items, "reading-save", "Save to reading list", "Highlight selection and edit notes · Ctrl+Alt+R");
        add_action(items, "reading-list", "Open reading list", "Notes and highlights");
        if (!profile_is_guest()) {
            add_action(items, "passwords", "Site login (Fill / Save / Generate)", "Autofill without auto-submitting");
            add_action(items, "password-manager", "Open Password Manager", "Search, edit, generate, and encrypted export");
        }
    }
    add_action(items, "reader-mode", "Toggle reader mode", "Distraction-free article view (F8)");
    add_action(items, "vertical-tabs", "Toggle vertical tabs", "Move tab strip to the left side (Ctrl+Shift+B)");
    add_action(items, "dark-mode", "Toggle dark mode", "F9");
    add_action(items, "flash", "Play Flash games", "Open a SWF file with Ruffle");
    add_action(items, "print", "Print page", "Ctrl+P");
    add_action(items, "save-pdf", "Save page as PDF", "Export directly to PDF (Ctrl+Shift+M)");
    add_action(items, "screenshot-visible", "Screenshot visible area", "Save PNG");
    add_action(items, "screenshot-full", "Screenshot full page", "Save PNG");
    add_action(items, "history", "Open history", "Ctrl+H");
    add_action(items, "bookmarks", "Open bookmarks", "Ctrl+Shift+O");
    add_action(items, "downloads", "Open downloads", "Ctrl+J · kite://downloads");
    add_action(items, "settings", "Open settings", "Search and start page");
    add_action(items, "welcome", "Open feature tour & shortcuts", "kite://welcome");
    add_action(items, "sites", "Open site data & privacy", "Cookies, storage, permissions, and site settings");
    add_action(items, "extensions", "Open extensions", "Manage extensions");
    add_action(items, "profiles", "Open profiles", "Switch or create a profile");
    add_action(items, "sync", "Open sync", "Shared folder sync");
    add_action(items, "newtab-page", "Open the Kite start page", "New tab");
    return items;
}

void open_url(const std::string &url) {
    if (url.empty())
        return;
    WebKitWebView *web_view = get_active_webview();
    if (web_view)
        webkit_web_view_load_uri(web_view, url.c_str());
    else
        create_new_tab(url.c_str());
}

void prompt_save_tab_group() {
    SavedTabGroup group = capture_tab_group();
    if (group.tabs.urls.empty())
        return;

    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Save tab group", GTK_WINDOW(browser().main_window),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_ACCEPT, nullptr);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(content), 12);
    GtkWidget *label = gtk_label_new_with_mnemonic("Group _name");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    GtkWidget *entry = gtk_entry_new();
    gtk_label_set_mnemonic_widget(GTK_LABEL(label), entry);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    GtkWidget *message = gtk_label_new(nullptr);
    gtk_label_set_xalign(GTK_LABEL(message), 0);
    gtk_label_set_line_wrap(GTK_LABEL(message), TRUE);
    gtk_box_pack_start(GTK_BOX(content), label, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(content), entry, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(content), message, FALSE, FALSE, 4);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_widget_show_all(content);
    gtk_widget_grab_focus(entry);

    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        g_autofree gchar *name = g_strdup(gtk_entry_get_text(GTK_ENTRY(entry)));
        group.name = g_strstrip(name);
        std::string error;
        if (!group.name.empty() && save_tab_group(group, error))
            break;
        gtk_label_set_text(GTK_LABEL(message), group.name.empty() ? "Enter a group name." : error.c_str());
        gtk_widget_grab_focus(entry);
    }
    gtk_widget_destroy(dialog);
}

void execute_item(const CommandItem &item) {
    switch (item.kind) {
    case CommandKind::Tab:
        tab_activate_id(item.tab_id);
        return;
    case CommandKind::Url:
        open_url(item.url);
        return;
    case CommandKind::TabGroup:
        for (const auto &group : saved_tab_groups()) {
            if (group.name == item.id) {
                open_tab_group(group);
                break;
            }
        }
        return;
    case CommandKind::Action:
        break;
    }

    const std::string &id = item.id;
    if (id == "reading-save") {
        edit_reading_item();
    } else if (id == "reading-list") {
        create_new_tab(KITE_READING_URL);
    } else if (id == "passwords") {
        manage_password();
    } else if (id == "password-manager") {
        open_password_manager(nullptr);
    } else if (id == "new-window") {
        create_browser_window();
    } else if (id == "move-window") {
        move_tab_to_new_window(get_active_webview());
    } else if (id == "bookmark-bar") {
        toggle_bookmark_bar();
    } else if (id == "new-tab") {
        create_new_tab(KITE_NEWTAB_URL);
        focus_url_bar();
    } else if (id == "tab-overview") {
        show_tab_overview();
    } else if (id == "duplicate-tab") {
        if (WebKitWebView *web_view = get_active_webview())
            tab_duplicate(web_view);
    } else if (id == "container") {
        create_container_tab(KITE_NEWTAB_URL);
        focus_url_bar();
    } else if (id == "new-incognito") {
        create_incognito_tab(KITE_NEWTAB_URL);
        focus_url_bar();
    } else if (id == "close-tab") {
        close_current_tab();
    } else if (id == "reopen-tab") {
        reopen_last_closed_tab();
    } else if (id == "reopen-window") {
        reopen_last_closed_window();
    } else if (id == "reload") {
        if (WebKitWebView *web_view = get_active_webview())
            webkit_web_view_reload(web_view);
    } else if (id == "find") {
        if (browser().find_box && browser().find_entry) {
            sync_find_bar(get_active_webview());
            gtk_widget_show(browser().find_box);
            gtk_widget_grab_focus(browser().find_entry);
            gtk_editable_select_region(GTK_EDITABLE(browser().find_entry), 0, -1);
            const gchar *query = gtk_entry_get_text(GTK_ENTRY(browser().find_entry));
            if (query && *query && get_active_webview())
                run_find(get_active_webview(), query);
        }
    } else if (id == "save-tab-group") {
        prompt_save_tab_group();
    } else if (id == "split") {
        toggle_split_view();
    } else if (id == "ai-chat") {
        if (webview_is_incognito(get_active_webview()))
            create_incognito_tab(KITE_AI_URL);
        else
            create_new_tab(KITE_AI_URL);
    } else if (id == "ai-sidebar") {
        toggle_ai_sidebar();
    } else if (id == "ai-summarize") {
        ai_chat_summarize_active_page();
    } else if (id == "ai-ask-page") {
        ai_chat_ask_about_active_page();
    } else if (id == "sleep-tabs") {
        tabs_sleep_inactive();
    } else if (id == "reader-mode") {
        toggle_reader_mode();
    } else if (id == "vertical-tabs") {
        toggle_vertical_tabs();
    } else if (id == "dark-mode") {
        toggle_dark_mode();
    } else if (id == "flash") {
        if (webview_is_incognito(get_active_webview()))
            create_incognito_tab(KITE_FLASH_URL);
        else
            create_new_tab(KITE_FLASH_URL);
    } else if (id == "print") {
        print_active_page();
    } else if (id == "save-pdf") {
        save_active_page_as_pdf();
    } else if (id == "screenshot-visible") {
        screenshot_active_page(false);
    } else if (id == "screenshot-full") {
        screenshot_active_page(true);
    } else if (id == "history") {
        create_new_tab(KITE_HISTORY_URL);
    } else if (id == "bookmarks") {
        create_new_tab(KITE_BOOKMARKS_URL);
    } else if (id == "downloads") {
        create_new_tab(KITE_DOWNLOADS_URL);
    } else if (id == "settings") {
        create_new_tab(KITE_SETTINGS_URL);
    } else if (id == "welcome") {
        create_new_tab(KITE_WELCOME_URL);
    } else if (id == "sites") {
        create_new_tab(KITE_SITES_URL);
    } else if (id == "extensions") {
        create_new_tab(KITE_EXTENSIONS_URL);
    } else if (id == "profiles") {
        create_new_tab(KITE_PROFILES_URL);
    } else if (id == "sync") {
        create_new_tab(KITE_SYNC_URL);
    } else if (id == "newtab-page") {
        create_new_tab(KITE_NEWTAB_URL);
    }
}

std::vector<CommandItem> ranked_items(const std::string &query) {
    std::string needle = lower_ascii(query);
    WebKitWebView *active = get_active_webview();
    bool incognito = active && webview_is_incognito(active);
    std::vector<ScoredSuggestion<CommandItem>> candidates;

    for (const auto &tab : tabs_list()) {
        std::string title = tab.title.empty() ? tab.url : tab.title;
        std::string haystack = title + " " + tab.url + " tab";
        int score = match_score(haystack, needle, 130, 95);
        if (score > 0) {
            CommandItem item;
            item.kind = CommandKind::Tab;
            item.tab_id = tab.id;
            item.title = title;
            item.detail = incognito ? "Open tab" : (tab.url.empty() ? "Open tab" : tab.url);
            if (tab.suspended)
                item.detail = "Sleeping · " + item.detail;
            candidates.push_back({item, score + (tab.active ? 8 : 0)});
        }
    }

    for (const auto &action : action_items()) {
        std::string haystack = action.title + " " + action.detail + " action";
        int score = match_score(haystack, needle, 110, 70);
        if (score > 0)
            candidates.push_back({action, score});
    }

    if (!incognito) {
        for (const auto &group : palette.groups) {
            int score = match_score(group.name + " reopen tab group", needle, 145, 85);
            if (score <= 0)
                continue;
            CommandItem item;
            item.kind = CommandKind::TabGroup;
            item.id = group.name;
            item.title = group.name;
            size_t count = group.tabs.urls.size();
            item.detail = std::to_string(count) + (count == 1 ? " tab" : " tabs");
            if (group.right_index >= 0)
                item.detail += " · Split view";
            candidates.push_back({item, score});
        }
    }

    if (!incognito && !needle.empty()) {
        for (const auto &suggestion : omnibox_suggestions(query.c_str(), true, 24)) {
            if (suggestion.kind == OmniboxKind::Search || suggestion.kind == OmniboxKind::Open)
                continue;
            CommandItem item;
            item.kind = CommandKind::Url;
            item.title = suggestion.title;
            item.url = suggestion.url;
            item.detail = std::string(omnibox_kind_label(suggestion.kind));
            if (!suggestion.url.empty() && suggestion.url != suggestion.title)
                item.detail += " · " + suggestion.url;
            candidates.push_back({item, 55 + match_score(item.title + " " + item.url, needle, 60, 35)});
        }
    }

    return rank_suggestions(std::move(candidates), 40, [](const CommandItem &item) {
        if (item.kind == CommandKind::Tab)
            return "tab:" + std::to_string(item.tab_id);
        if (item.kind == CommandKind::Url)
            return "url:" + item.url;
        return (item.kind == CommandKind::TabGroup ? "group:" : "action:") + item.id;
    });
}

void clear_list() {
    if (!palette.list)
        return;
    GList *children = gtk_container_get_children(GTK_CONTAINER(palette.list));
    for (GList *child = children; child; child = child->next)
        gtk_widget_destroy(GTK_WIDGET(child->data));
    g_list_free(children);
}

const char *kind_label(CommandKind kind) {
    switch (kind) {
    case CommandKind::Action:
        return "Action";
    case CommandKind::Url:
        return "Go";
    case CommandKind::Tab:
        return "Tab";
    case CommandKind::TabGroup:
        return "Tab group";
    }
    return "";
}

void select_row(int delta) {
    if (!palette.list)
        return;
    GtkListBoxRow *current = gtk_list_box_get_selected_row(GTK_LIST_BOX(palette.list));
    gint index = current ? gtk_list_box_row_get_index(current) : -1;
    gint count = 0;
    GList *children = gtk_container_get_children(GTK_CONTAINER(palette.list));
    count = (gint)g_list_length(children);
    g_list_free(children);
    if (count == 0)
        return;
    index += delta;
    if (index < 0)
        index = count - 1;
    if (index >= count)
        index = 0;
    GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(palette.list), index);
    if (row) {
        gtk_list_box_select_row(GTK_LIST_BOX(palette.list), row);
        gtk_widget_grab_focus(GTK_WIDGET(row));
    }
}

void activate_selected() {
    if (!palette.list)
        return;
    GtkListBoxRow *row = gtk_list_box_get_selected_row(GTK_LIST_BOX(palette.list));
    if (!row) {
        row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(palette.list), 0);
        if (!row)
            return;
    }
    gtk_list_box_select_row(GTK_LIST_BOX(palette.list), row);
    g_signal_emit_by_name(palette.list, "row-activated", row);
}

void rebuild_list(const std::string &query) {
    if (!palette.list)
        return;
    clear_list();

    std::vector<CommandItem> items = ranked_items(query);
    for (const auto &item : items) {
        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_set_margin_start(box, 16);
        gtk_widget_set_margin_end(box, 16);
        gtk_widget_set_margin_top(box, 9);
        gtk_widget_set_margin_bottom(box, 9);

        GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        GtkWidget *title = gtk_label_new(item.title.c_str());
        gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
        gtk_style_context_add_class(gtk_widget_get_style_context(title), "command-title");
        GtkWidget *detail = gtk_label_new(item.detail.c_str());
        gtk_label_set_xalign(GTK_LABEL(detail), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(detail), PANGO_ELLIPSIZE_MIDDLE);
        gtk_style_context_add_class(gtk_widget_get_style_context(detail), "command-detail");
        gtk_box_pack_start(GTK_BOX(text), title, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(text), detail, FALSE, FALSE, 0);

        GtkWidget *kind = gtk_label_new(kind_label(item.kind));
        gtk_label_set_xalign(GTK_LABEL(kind), 1.0f);
        gtk_style_context_add_class(gtk_widget_get_style_context(kind), "command-kind");

        gtk_box_pack_start(GTK_BOX(box), text, TRUE, TRUE, 0);
        gtk_box_pack_end(GTK_BOX(box), kind, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(row), box);
        gtk_widget_show_all(row);

        g_object_set_data_full(G_OBJECT(row), "kite-command-item", new CommandItem(item),
                               [](gpointer data) { delete static_cast<CommandItem *>(data); });
        gtk_list_box_insert(GTK_LIST_BOX(palette.list), row, -1);
    }

    GtkListBoxRow *first = gtk_list_box_get_row_at_index(GTK_LIST_BOX(palette.list), 0);
    if (first)
        gtk_list_box_select_row(GTK_LIST_BOX(palette.list), first);
}

void close_palette() {
    if (palette.window)
        gtk_widget_destroy(palette.window);
}

void on_row_activated(GtkListBox *list, GtkListBoxRow *row, gpointer user_data) {
    (void)list;
    (void)user_data;
    auto *item = static_cast<CommandItem *>(g_object_get_data(G_OBJECT(row), "kite-command-item"));
    if (!item)
        return;
    CommandItem copy = *item;
    close_palette();
    execute_item(copy);
}

void on_search_changed(GtkEditable *editable, gpointer user_data) {
    (void)user_data;
    rebuild_list(gtk_entry_get_text(GTK_ENTRY(editable)));
}

gboolean on_key_press(GtkWidget *widget, GdkEventKey *event, gpointer user_data) {
    (void)widget;
    (void)user_data;
    if (event->keyval == GDK_KEY_Escape) {
        close_palette();
        return TRUE;
    }
    if (event->keyval == GDK_KEY_Down || event->keyval == GDK_KEY_KP_Down) {
        select_row(1);
        return TRUE;
    }
    if (event->keyval == GDK_KEY_Up || event->keyval == GDK_KEY_KP_Up) {
        select_row(-1);
        return TRUE;
    }
    if (event->keyval == GDK_KEY_Return || event->keyval == GDK_KEY_KP_Enter) {
        activate_selected();
        return TRUE;
    }
    return FALSE;
}

void on_palette_destroy(GtkWidget *widget, gpointer user_data) {
    (void)widget;
    (void)user_data;
    palette.window = nullptr;
    palette.entry = nullptr;
    palette.list = nullptr;
    palette.groups.clear();
}

} // namespace

void show_command_palette() {
    if (palette.window) {
        gtk_window_present(GTK_WINDOW(palette.window));
        gtk_widget_grab_focus(palette.entry);
        return;
    }

    if (!webview_is_incognito(get_active_webview()))
        palette.groups = saved_tab_groups();
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    palette.window = window;
    gtk_window_set_title(GTK_WINDOW(window), "Kite — Search tabs and commands");
    gtk_window_set_default_size(GTK_WINDOW(window), 680, 480);
    gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_CENTER_ON_PARENT);
    if (browser().main_window)
        gtk_window_set_transient_for(GTK_WINDOW(window), GTK_WINDOW(browser().main_window));
    gtk_window_set_modal(GTK_WINDOW(window), TRUE);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(window), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(window), "kite-command-window");
    if (settings_dark_mode())
        gtk_style_context_add_class(gtk_widget_get_style_context(window), "kite-dark");
    g_signal_connect(window, "destroy", G_CALLBACK(on_palette_destroy), nullptr);
    g_signal_connect(window, "key-press-event", G_CALLBACK(on_key_press), nullptr);

    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(window), outer);

    GtkWidget *entry = gtk_search_entry_new();
    palette.entry = entry;
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Search tabs, tab groups, history, bookmarks, and actions…");
    gtk_widget_set_margin_start(entry, 14);
    gtk_widget_set_margin_end(entry, 14);
    gtk_widget_set_margin_top(entry, 14);
    gtk_widget_set_margin_bottom(entry, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(entry), "kite-command-entry");
    gtk_box_pack_start(GTK_BOX(outer), entry, FALSE, FALSE, 0);
    g_signal_connect(entry, "changed", G_CALLBACK(on_search_changed), nullptr);
    g_signal_connect(entry, "key-press-event", G_CALLBACK(on_key_press), nullptr);

    GtkWidget *scroller = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroller, TRUE);
    gtk_box_pack_start(GTK_BOX(outer), scroller, TRUE, TRUE, 0);

    GtkWidget *list = gtk_list_box_new();
    palette.list = list;
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(list), "command-list");
    g_signal_connect(list, "row-activated", G_CALLBACK(on_row_activated), nullptr);
    gtk_container_add(GTK_CONTAINER(scroller), list);

    GtkWidget *footer = gtk_label_new("↑ ↓ navigate   ·   Enter open   ·   Esc close");
    gtk_style_context_add_class(gtk_widget_get_style_context(footer), "command-footer");
    gtk_widget_set_margin_start(footer, 16);
    gtk_widget_set_margin_end(footer, 16);
    gtk_widget_set_margin_top(footer, 8);
    gtk_widget_set_margin_bottom(footer, 12);
    gtk_label_set_xalign(GTK_LABEL(footer), 0.0f);
    gtk_box_pack_start(GTK_BOX(outer), footer, FALSE, FALSE, 0);

    gtk_widget_show_all(window);
    gtk_widget_grab_focus(entry);
    rebuild_list("");
}
