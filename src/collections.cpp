#include "collections.h"

#include <set>
#include "bookmark_html.h"
#include "browser_window.h"
#include "settings.h"
#include "tabs.h"

std::string live_group(WebKitWebView *view) {
    auto *name = static_cast<const char *>(g_object_get_data(G_OBJECT(view), "live-group"));
    return name ? name : "";
}

static std::vector<WebKitWebView *> peers(WebKitWebView *view) {
    std::vector<WebKitWebView *> result;
    auto *book = notebook_for_webview(view);
    if (!book)
        return result;
    for (int i = 0; i < gtk_notebook_get_n_pages(book); ++i) {
        auto *other = WEBKIT_WEB_VIEW(gtk_notebook_get_nth_page(book, i));
        if (webview_is_incognito(other) == webview_is_incognito(view))
            result.push_back(other);
    }
    return result;
}

static void fold_group(WebKitWebView *view, bool fold) {
    const auto name = live_group(view);
    if (name.empty())
        return;
    auto members = peers(view);
    int count = 0;
    for (auto *other : members)
        if (live_group(other) == name)
            ++count;
    for (auto *other : members) {
        if (live_group(other) != name)
            continue;
        auto *chip = GTK_BUTTON(g_object_get_data(G_OBJECT(other), "group-chip"));
        auto label = fold && other == view ? "▸ " + name + " (" + std::to_string(count) + ")" : "▾ " + name;
        g_object_set_data(G_OBJECT(chip), "folded", GINT_TO_POINTER(fold && other == view));
        gtk_button_set_label(chip, label.c_str());
        gtk_widget_set_visible(GTK_WIDGET(other), !fold || other == view);
    }
}

void expand_group(WebKitWebView *view) {
    fold_group(view, false);
}

static void toggle_group(GtkButton *button, WebKitWebView *view) {
    WindowScope scope(GTK_WIDGET(view));
    bool folded = g_object_get_data(G_OBJECT(button), "folded") != nullptr;
    if (!folded)
        activate_webview(view);
    fold_group(view, !folded);
}

void set_live_group(WebKitWebView *view, const std::string &name) {
    expand_group(view);
    g_object_set_data_full(G_OBJECT(view), "live-group", g_strdup(name.c_str()), g_free);
    auto *chip = GTK_WIDGET(g_object_get_data(G_OBJECT(view), "group-chip"));
    if (!chip && !name.empty()) {
        chip = gtk_button_new();
        gtk_widget_set_no_show_all(chip, TRUE);
        auto *box = GTK_BOX(g_object_get_data(G_OBJECT(view), "tab_box"));
        gtk_box_pack_start(box, chip, FALSE, FALSE, 0);
        gtk_box_reorder_child(box, chip, 0);
        gtk_widget_set_tooltip_text(chip, "Collapse or expand this group");
        g_signal_connect(chip, "clicked", G_CALLBACK(toggle_group), view);
        g_object_set_data(G_OBJECT(view), "group-chip", chip);
    }
    if (!chip)
        return;
    gtk_widget_set_visible(chip, !name.empty());
    auto *style = gtk_widget_get_style_context(chip);
    gtk_style_context_add_class(style, "group-chip");
    const char *colors[] = {"group-blue", "group-green", "group-orange", "group-purple", "group-red"};
    for (auto *color : colors)
        gtk_style_context_remove_class(style, color);
    gtk_style_context_add_class(style, colors[g_str_hash(name.c_str()) % G_N_ELEMENTS(colors)]);
    expand_group(view);
    save_browser_session();
}

static void choose_group(GtkMenuItem *item, WebKitWebView *view) {
    WindowScope scope(GTK_WIDGET(view));
    auto *name = static_cast<const char *>(g_object_get_data(G_OBJECT(item), "name"));
    if (name) {
        set_live_group(view, name);
        return;
    }
    auto *dialog = gtk_dialog_new_with_buttons("New tab group", GTK_WINDOW(browser().main_window),
        GTK_DIALOG_MODAL, "Cancel", GTK_RESPONSE_CANCEL, "Group", GTK_RESPONSE_ACCEPT, nullptr);
    auto *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Group name");
    gtk_entry_set_max_length(GTK_ENTRY(entry), 24);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_container_set_border_width(GTK_CONTAINER(dialog), 12);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), entry);
    gtk_widget_show(entry);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        g_autofree char *text = g_strdup(gtk_entry_get_text(GTK_ENTRY(entry)));
        if (*g_strstrip(text))
            set_live_group(view, text);
    }
    gtk_widget_destroy(dialog);
}

void append_group_menu(GtkWidget *menu, WebKitWebView *view) {
    auto *root = gtk_menu_item_new_with_label("Tab group");
    auto *sub = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(root), sub);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), root);
    auto add = [&](const char *label, const char *name) {
        GtkWidget *item = gtk_menu_item_new_with_label(label);
        g_object_set_data_full(G_OBJECT(item), "name", g_strdup(name), g_free);
        g_signal_connect_object(item, "activate", G_CALLBACK(choose_group), view, G_CONNECT_DEFAULT);
        gtk_menu_shell_append(GTK_MENU_SHELL(sub), item);
    };
    add("New group…", nullptr);
    if (!live_group(view).empty())
        add("Remove from group", "");
    std::set<std::string> names;
    for (auto *other : peers(view)) {
        auto name = live_group(other);
        if (!name.empty() && name != live_group(view) && names.insert(name).second)
            add(name.c_str(), name.c_str());
    }
}

static void open_bookmark(GtkWidget *item, gpointer) {
    auto *url = static_cast<const char *>(g_object_get_data(G_OBJECT(item), "bookmark-url"));
    if (auto *view = get_active_webview(); view && !webview_is_incognito(view))
        webkit_web_view_load_uri(view, url);
}

static void attach_bookmark(GtkWidget *item, const BookmarkNode &node, const char *signal) {
    g_object_set_data_full(G_OBJECT(item), "bookmark-url", g_strdup(node.url.c_str()), g_free);
    gtk_widget_set_tooltip_text(item, node.url.c_str());
    g_signal_connect(item, signal, G_CALLBACK(open_bookmark), nullptr);
}

static GtkWidget *folder_menu(const std::vector<BookmarkNode> &nodes) {
    auto *menu = gtk_menu_new();
    for (const auto &node : nodes) {
        auto *item = gtk_menu_item_new_with_label(node.title.c_str());
        if (node.url.empty())
            gtk_menu_item_set_submenu(GTK_MENU_ITEM(item), folder_menu(node.children));
        else
            attach_bookmark(item, node, "activate");
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    gtk_widget_show_all(menu);
    return menu;
}

void refresh_bookmark_bars() {
    bool enabled = settings_bookmark_bar();
    auto nodes = enabled ? bookmark_tree() : std::vector<BookmarkNode>{};
    for (auto *window : browser_windows()) {
        WindowScope scope(window->main_window);
        refresh_tab_stars(window->notebook);
        refresh_tab_stars(window->split_notebook);
        auto *bar = window->bookmark_bar;
        if (!bar)
            continue;
        gtk_container_foreach(GTK_CONTAINER(bar), +[](GtkWidget *child, gpointer) { gtk_widget_destroy(child); }, nullptr);
        for (const auto &node : nodes) {
            GtkWidget *item;
            if (node.url.empty()) {
                item = gtk_menu_button_new();
                gtk_menu_button_set_popup(GTK_MENU_BUTTON(item), folder_menu(node.children));
                gtk_button_set_label(GTK_BUTTON(item), (node.title + " ▾").c_str());
            } else {
                item = gtk_button_new_with_label(node.title.c_str());
                attach_bookmark(item, node, "clicked");
            }
            auto *label = GTK_LABEL(gtk_bin_get_child(GTK_BIN(item)));
            gtk_label_set_max_width_chars(label, 22);
            gtk_label_set_ellipsize(label, PANGO_ELLIPSIZE_END);
            gtk_box_pack_start(GTK_BOX(bar), item, FALSE, FALSE, 0);
        }
        if (nodes.empty() && enabled)
            gtk_container_add(GTK_CONTAINER(bar), gtk_label_new("Press Ctrl+D to add a bookmark"));
        gtk_widget_show_all(bar);
        gtk_widget_set_visible(window->bookmark_scroll,
                               enabled && !webview_is_incognito(get_active_webview()));
    }
}

void toggle_bookmark_bar() {
    settings_set_bookmark_bar(!settings_bookmark_bar());
    save_settings();
    refresh_bookmark_bars();
}
