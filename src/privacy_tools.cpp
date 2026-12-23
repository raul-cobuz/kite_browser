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
        gtk_label_set_selectable(label, TRUE);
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
        atk_object_set_name(gtk_widget_get_accessible(check), ("Accept incoming " + item.item).c_str());
        gtk_grid_attach(grid, check, 3, row, 1, 1);
        checks.push_back(GTK_TOGGLE_BUTTON(check));
    }
    for (const char *label : {"Keep all local", "Accept all incoming"}) {
        auto *button = gtk_button_new_with_label(label);
        g_object_set_data(G_OBJECT(button), "incoming", GINT_TO_POINTER(label[0] == 'A'));
        g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton *button, gpointer data) {
            for (auto *check : *static_cast<std::vector<GtkToggleButton *> *>(data))
                gtk_toggle_button_set_active(check, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "incoming")));
        }), &checks);
        gtk_box_pack_start(box, button, FALSE, FALSE, 2);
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
bool prompt_backup_passphrase(std::string &passphrase) {
    passphrase.clear();
    auto *dialog = gtk_dialog_new_with_buttons("Backup passphrase (optional)", parent(), GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Save backup", GTK_RESPONSE_ACCEPT, nullptr);
    auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_box_set_spacing(box, 10);
    gtk_container_add(GTK_CONTAINER(box), gtk_label_new(
        "Enter a passphrase to encrypt this backup with XChaCha20-Poly1305,\n"
        "or leave both fields empty to save an unencrypted ZIP.\n"
        "API keys, tokens and passwords in settings are excluded automatically."));

    auto make_entry = [&](const char *placeholder) {
        auto *field = GTK_ENTRY(gtk_entry_new());
        gtk_entry_set_placeholder_text(field, placeholder);
        gtk_entry_set_visibility(field, FALSE);
        gtk_entry_set_activates_default(field, TRUE);
        gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(field));
        return field;
    };
    auto *first = make_entry("Passphrase (optional)");
    auto *repeat = make_entry("Repeat passphrase");
    auto *notice = GTK_LABEL(gtk_label_new(""));
    gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(notice));
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_widget_show_all(dialog);

    bool accepted = false;
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        const char *a = gtk_entry_get_text(first);
        const char *b = gtk_entry_get_text(repeat);
        if (g_strcmp0(a, b) != 0) {
            gtk_label_set_text(notice, "Passphrases do not match.");
            continue;
        }
        passphrase = a ? a : "";
        accepted = true;
        break;
    }
    gtk_widget_destroy(dialog);
    return accepted;
}

bool prompt_restore_passphrase(const char *path, std::string &passphrase) {
    passphrase.clear();
    auto *dialog = gtk_dialog_new_with_buttons("Encrypted profile backup", parent(), GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Preview backup", GTK_RESPONSE_ACCEPT, nullptr);
    auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_box_set_spacing(box, 10);
    gtk_container_add(GTK_CONTAINER(box), gtk_label_new("Enter the passphrase to unlock and preview this backup."));

    auto *location = GTK_LABEL(gtk_label_new(path));
    gtk_label_set_max_width_chars(location, 55);
    gtk_label_set_ellipsize(location, PANGO_ELLIPSIZE_MIDDLE);
    gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(location));

    auto *field = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_placeholder_text(field, "Passphrase");
    gtk_entry_set_visibility(field, FALSE);
    gtk_entry_set_activates_default(field, TRUE);
    gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(field));

    auto *notice = GTK_LABEL(gtk_label_new(""));
    gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(notice));
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_widget_show_all(dialog);

    bool accepted = false;
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        const char *text = gtk_entry_get_text(field);
        if (!text || !*text) {
            gtk_label_set_text(notice, "Enter the backup passphrase.");
            continue;
        }
        passphrase = text;
        accepted = true;
        break;
    }
    gtk_widget_destroy(dialog);
    return accepted;
}

bool confirm_restore_preview(const char *path, const BackupPreview &preview) {
    auto *dialog = gtk_dialog_new_with_buttons("Restore backup preview", parent(), GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Restore into new profile", GTK_RESPONSE_ACCEPT, nullptr);
    auto *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_box_set_spacing(box, 10);

    auto *location = GTK_LABEL(gtk_label_new(path));
    gtk_label_set_max_width_chars(location, 60);
    gtk_label_set_ellipsize(location, PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_xalign(location, 0);
    gtk_box_pack_start(box, GTK_WIDGET(location), FALSE, FALSE, 0);

    g_autofree gchar *size_str = g_format_size(static_cast<guint64>(preview.total_bytes));
    g_autofree gchar *summary = g_strdup_printf(
        "Format: %s\n"
        "Files: %zu (%s uncompressed)\n"
        "Bookmarks: %d\n"
        "History entries: %d\n"
        "Extensions: %d\n"
        "Includes: settings (%s), session (%s), tab groups (%s)\n\n"
        "Confirm restoring into a new profile. Existing profiles will not be overwritten.",
        preview.encrypted ? "Encrypted (XChaCha20-Poly1305)" : "Unencrypted ZIP",
        preview.file_count, size_str,
        preview.bookmark_count, preview.history_count, preview.extension_count,
        preview.has_settings ? "yes" : "no",
        preview.has_session ? "yes" : "no",
        preview.has_tab_groups ? "yes" : "no");
    auto *summary_label = GTK_LABEL(gtk_label_new(summary));
    gtk_label_set_xalign(summary_label, 0);
    gtk_label_set_line_wrap(summary_label, TRUE);
    gtk_box_pack_start(box, GTK_WIDGET(summary_label), FALSE, FALSE, 0);

    auto *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_widget_set_size_request(scroll, 520, 180);
    std::string entry_text;
    for (const auto &entry : preview.entries) {
        entry_text += entry;
        entry_text.push_back('\n');
    }
    auto *view = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_text_view_set_editable(view, FALSE);
    gtk_text_view_set_cursor_visible(view, FALSE);
    gtk_text_view_set_monospace(view, TRUE);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(view), entry_text.c_str(), -1);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(view));
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);

    gtk_widget_show_all(dialog);
    bool accepted = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT;
    gtk_widget_destroy(dialog);
    return accepted;
}
}

// GIO delegates DAV authentication and credential storage to the desktop.
static bool mount_sync_folder(GFile *directory, std::string &error) {
    g_autoptr(GMountOperation) operation = gtk_mount_operation_new(parent());
    struct Mount {
        GMainLoop *loop;
        GError *failure;
    } mount{g_main_loop_new(nullptr, FALSE), nullptr};
    g_file_mount_enclosing_volume(directory, G_MOUNT_MOUNT_NONE, operation, nullptr,
        [](GObject *object, GAsyncResult *result, gpointer data) {
            auto *mount = static_cast<Mount *>(data);
            g_file_mount_enclosing_volume_finish(G_FILE(object), result, &mount->failure);
            g_main_loop_quit(mount->loop);
        }, &mount);
    g_main_loop_run(mount.loop);
    g_main_loop_unref(mount.loop);
    bool ok = !mount.failure || g_error_matches(mount.failure, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED);
    if (!ok) error = std::string("WebDAV (GVfs): ") + mount.failure->message;
    g_clear_error(&mount.failure);
    return ok;
}

bool interactive_sync(SyncResult *result, std::string &error, int encryption_change) {
    std::string folder = settings_sync_folder();
    if (folder.empty() || profile_is_guest()) {
        error = "Choose a sync folder in a regular profile.";
        return false;
    }
    bool remote = folder.rfind("davs://", 0) == 0;
    g_autoptr(GFile) directory = remote ? g_file_new_for_uri(folder.c_str()) : g_file_new_for_path(folder.c_str());
    if (remote && !mount_sync_folder(directory, error)) return false;
    g_autoptr(GFile) file = g_file_get_child(directory, sync_file_name());
    g_autoptr(GError) failure = nullptr;
    g_autoptr(GFileInputStream) input = g_file_read(file, nullptr, &failure);
    char prefix[16];
    gsize length = 0;
    if ((!input && !g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) ||
        (input && !g_input_stream_read_all(G_INPUT_STREAM(input), prefix, sizeof prefix, &length, nullptr, &failure))) {
        error = failure->message;
        return false;
    }
    g_clear_object(&input);
    bool existing = encrypted_payload(std::string(prefix, length));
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
    SyncOptions options{encrypt, password.c_str(), review_sync,
                        sync_category("bookmarks"), sync_category("pins"), sync_category("history")};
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
    if (!restore) {
        gtk_file_chooser_set_current_name(chooser, "kite-profile.zip");
    } else {
        GtkFileFilter *backup_filter = gtk_file_filter_new();
        gtk_file_filter_set_name(backup_filter, "Kite backups (*.kitebackup, *.zip)");
        gtk_file_filter_add_pattern(backup_filter, "*.kitebackup");
        gtk_file_filter_add_pattern(backup_filter, "*.zip");
        gtk_file_chooser_add_filter(chooser, backup_filter);

        GtkFileFilter *all_filter = gtk_file_filter_new();
        gtk_file_filter_set_name(all_filter, "All files");
        gtk_file_filter_add_pattern(all_filter, "*");
        gtk_file_chooser_add_filter(chooser, all_filter);
    }
    gtk_file_chooser_set_extra_widget(chooser, gtk_label_new(restore ?
        "Restore only trusted backups. Extensions can run code in the new profile." :
        "Optionally protect your backup with a passphrase in the next step. Secrets are excluded."));
    g_autofree char *path = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT ?
                           gtk_file_chooser_get_filename(chooser) : nullptr;
    gtk_widget_destroy(dialog);
    if (!path)
        return;

    std::string name, error, passphrase;
    auto wipe_passphrase = [&]() {
        if (!passphrase.empty())
            explicit_bzero(passphrase.data(), passphrase.size());
    };

    bool ok = false;
    if (restore) {
        const bool encrypted = is_encrypted_backup(path);
        if (encrypted && !prompt_restore_passphrase(path, passphrase))
            return;

        BackupPreview preview;
        if (!preview_backup(path, encrypted ? passphrase.c_str() : nullptr, preview, error)) {
            wipe_passphrase();
            auto *err_dlg = gtk_message_dialog_new(parent(), GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR,
                                                  GTK_BUTTONS_CLOSE, "%s", error.c_str());
            gtk_dialog_run(GTK_DIALOG(err_dlg));
            gtk_widget_destroy(err_dlg);
            return;
        }
        if (!confirm_restore_preview(path, preview)) {
            wipe_passphrase();
            return;
        }
        ok = restore_profile(path, encrypted ? passphrase.c_str() : nullptr, name, error);
        wipe_passphrase();
    } else {
        if (!prompt_backup_passphrase(passphrase))
            return;
        save_settings();
        save_browser_session();
        const bool encrypted = !passphrase.empty();
        ok = backup_profile(path, encrypted ? passphrase.c_str() : nullptr, error);
        wipe_passphrase();
        if (ok)
            name = encrypted ? "encrypted" : "plain";
    }

    std::string message = restore ? ("Open " + name + " from Profiles.") :
        (name == "encrypted" ? "Encrypted profile backup saved." : "Profile backup saved.");
    auto *info = gtk_message_dialog_new(parent(), GTK_DIALOG_MODAL, ok ? GTK_MESSAGE_INFO : GTK_MESSAGE_ERROR,
                                       GTK_BUTTONS_CLOSE, "%s", ok ? message.c_str() : error.c_str());
    gtk_dialog_run(GTK_DIALOG(info));
    gtk_widget_destroy(info);
}
