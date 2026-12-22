#include "privacy_tools.h"

#include <fstream>
#include <cstring>

#include "backup.h"
#include "browser_window.h"
#include "profile.h"
#include "settings.h"
#include "sync_crypto.h"

namespace {
GtkWindow *parent() {
    return browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr;
}

bool review_sync(std::vector<SyncConflict> &items) {
    auto *dialog = gtk_dialog_new_with_buttons("Review sync conflicts", parent(), GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Apply and sync", GTK_RESPONSE_ACCEPT, nullptr);
    auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_box_pack_start(box, gtk_label_new("Select incoming changes to accept. Unchecked items keep the local value."),
                       FALSE, FALSE, 10);
    auto *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_widget_set_size_request(scroll, 720, 380);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    auto *grid = GTK_GRID(gtk_grid_new());
    gtk_grid_set_row_spacing(grid, 12);
    gtk_grid_set_column_spacing(grid, 16);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(grid));
    int row = 0;
    auto cell = [&](int column, const std::string &value) {
        auto *label = GTK_LABEL(gtk_label_new(value.c_str()));
        gtk_label_set_line_wrap(label, TRUE);
        gtk_label_set_line_wrap_mode(label, PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(label, 30);
        gtk_label_set_xalign(label, 0);
        gtk_grid_attach(grid, GTK_WIDGET(label), column, row, 1, 1);
    };
    cell(0, "Item");
    cell(1, "Local");
    cell(2, "Incoming");
    cell(3, "Accept");
    std::vector<GtkToggleButton *> checks;
    for (auto &item : items) {
        ++row;
        cell(0, item.item);
        cell(1, item.local);
        cell(2, item.incoming);
        auto *check = gtk_check_button_new();
        gtk_grid_attach(grid, check, 3, row, 1, 1);
        checks.push_back(GTK_TOGGLE_BUTTON(check));
    }
    gtk_widget_show_all(dialog);
    bool ok = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT;
    if (ok)
        for (size_t i = 0; i < items.size(); ++i)
            items[i].use_incoming = gtk_toggle_button_get_active(checks[i]);
    gtk_widget_destroy(dialog);
    return ok;
}

bool prompt_password(const std::string &folder, bool existing, bool encrypt, std::string &password) {
    auto *dialog = gtk_dialog_new_with_buttons("Folder sync", parent(), GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, encrypt ? "Continue" : "Write plaintext", GTK_RESPONSE_ACCEPT, nullptr);
    auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_box_set_spacing(box, 10);
    const char *description = !encrypt ? "This will replace the encrypted file with plaintext." :
        existing ? "Enter the passphrase to unlock this folder." :
                   "Choose a passphrase. You’ll need it on every device.";
    gtk_container_add(GTK_CONTAINER(box), gtk_label_new(description));
    auto *location = GTK_LABEL(gtk_label_new(folder.c_str()));
    gtk_label_set_max_width_chars(location, 55);
    gtk_label_set_ellipsize(location, PANGO_ELLIPSIZE_MIDDLE);
    gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(location));
    auto entry = [&](const char *label) {
        auto *field = GTK_ENTRY(gtk_entry_new());
        gtk_entry_set_placeholder_text(field, label);
        gtk_entry_set_visibility(field, FALSE);
        gtk_entry_set_activates_default(field, TRUE);
        gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(field));
        return field;
    };
    auto *first = entry("Passphrase");
    auto *repeat = existing ? nullptr : entry("Repeat passphrase");
    auto *notice = GTK_LABEL(gtk_label_new(""));
    gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(notice));
    if (encrypt)
        gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_widget_show_all(dialog);
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        const char *text = gtk_entry_get_text(first);
        if (!*text || (repeat && g_strcmp0(text, gtk_entry_get_text(repeat)))) {
            gtk_label_set_text(notice, "Enter a passphrase and make sure both entries match.");
            continue;
        }
        password = text;
        break;
    }
    gtk_widget_destroy(dialog);
    return !password.empty();
}
}

bool interactive_sync(SyncResult *result, std::string &error, int encryption_change) {
    std::string folder = settings_sync_folder();
    if (folder.empty() || profile_is_guest()) {
        error = "Choose a sync folder in a regular profile.";
        return false;
    }
    std::ifstream input(folder + "/" + sync_file_name(), std::ios::binary);
    char prefix[16];
    input.read(prefix, sizeof prefix);
    bool existing = encrypted_payload(std::string(prefix, input.gcount()));
    bool encrypt = encryption_change > 0 || (encryption_change == 0 && (existing || sync_encryption_enabled()));
    if (encryption_change < 0 && !existing) {
        set_sync_encryption(false);
        return true;
    }
    std::string password;
    if ((existing || encrypt) && !prompt_password(folder, existing, encrypt, password)) {
        error = "Sync canceled.";
        return false;
    }
    SyncOptions options{encrypt, password.c_str(), review_sync};
    bool ok = sync_folder(folder.c_str(), settings_sync_settings(), result, &error, options);
    if (!password.empty())
        explicit_bzero(password.data(), password.size());
    if (ok && encrypt != sync_encryption_enabled())
        set_sync_encryption(encrypt);
    return ok;
}

void profile_archive_dialog(bool restore) {
    if (profile_is_guest() || webview_is_incognito(get_active_webview()))
        return;
    auto *dialog = gtk_file_chooser_dialog_new(restore ? "Restore into a new profile" : "Back up profile",
        parent(), restore ? GTK_FILE_CHOOSER_ACTION_OPEN : GTK_FILE_CHOOSER_ACTION_SAVE,
        "Cancel", GTK_RESPONSE_CANCEL, restore ? "Restore" : "Save", GTK_RESPONSE_ACCEPT, nullptr);
    auto *chooser = GTK_FILE_CHOOSER(dialog);
    gtk_file_chooser_set_do_overwrite_confirmation(chooser, TRUE);
    if (!restore)
        gtk_file_chooser_set_current_name(chooser, "kite-profile.zip");
    gtk_file_chooser_set_extra_widget(chooser, gtk_label_new(restore ?
        "Restore only trusted backups. Extensions can run code in the new profile." :
        "This unencrypted ZIP contains browsing data, settings and extension files."));
    g_autofree char *path = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT ?
                           gtk_file_chooser_get_filename(chooser) : nullptr;
    gtk_widget_destroy(dialog);
    if (!path)
        return;
    std::string name, error;
    if (!restore) {
        save_settings();
        save_browser_session();
    }
    bool ok = restore ? restore_profile(path, name, error) : backup_profile(path, error);
    std::string message = restore ? "Open " + name + " from Profiles." : "Profile backup saved.";
    auto *info = gtk_message_dialog_new(parent(), GTK_DIALOG_MODAL, ok ? GTK_MESSAGE_INFO : GTK_MESSAGE_ERROR,
                                       GTK_BUTTONS_CLOSE, "%s", ok ? message.c_str() : error.c_str());
    gtk_dialog_run(GTK_DIALOG(info));
    gtk_widget_destroy(info);
}
