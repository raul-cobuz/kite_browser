#include "page_tools.h"

#include <libsecret/secret.h>
#include <sodium.h>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "browser_window.h"
#include "i18n.h"
#include "password_manager.h"
#include "profile.h"
#include "url_utils.h"

namespace {

const SecretSchema *legacy_login_schema() {
    static SecretSchema *schema = secret_schema_new(
        "org.kite.Browser.Login", SECRET_SCHEMA_NONE,
        "profile", SECRET_SCHEMA_ATTRIBUTE_STRING,
        "origin", SECRET_SCHEMA_ATTRIBUTE_STRING, nullptr);
    return schema;
}

std::string login_origin(WebKitWebView *view) {
    if (!view || profile_is_guest() || webview_is_incognito(view) || webkit_web_view_is_loading(view))
        return {};
    const char *uri = webkit_web_view_get_uri(view);
    GTlsCertificateFlags errors{};
    GTlsCertificate *certificate = nullptr;
    if (!uri || !g_str_has_prefix(uri, "https://") ||
        !webkit_web_view_get_tls_info(view, &certificate, &errors) || !certificate || errors)
        return {};
    return url_origin(uri);
}

struct LoginRequest {
    WebKitWebView *view;
    std::string origin;

    LoginRequest(WebKitWebView *source, const std::string &site)
        : view(WEBKIT_WEB_VIEW(g_object_ref(source))), origin(site) {}
    ~LoginRequest() { g_object_unref(view); }

    bool current() const {
        return view == get_active_webview() && origin == login_origin(view) &&
               gtk_widget_get_toplevel(GTK_WIDGET(view)) == browser().main_window;
    }
};

void inform(const char *message, GtkMessageType kind = GTK_MESSAGE_INFO) {
    GtkWidget *dialog = gtk_message_dialog_new(
        browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
        GTK_DIALOG_DESTROY_WITH_PARENT, kind, GTK_BUTTONS_CLOSE, "%s", message);
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

// Form submission is intentionally kept MANUAL by default: this script fills
// visible username/password inputs and dispatches input/change events without
// ever calling form.submit(), form.requestSubmit(), or clicking submit buttons.
constexpr char form_script[] = R"JS(
    if (!window.isSecureContext || location.origin !== site || window !== top) return false;
    const visible = field => field.getClientRects().length && !field.disabled && !field.readOnly &&
        getComputedStyle(field).visibility === 'visible' && !field.closest('[hidden],[inert]');
    const passwords = Array.from(document.querySelectorAll('input[type=password]')).filter(visible);
    if (passwords.length < 1) return false;
    const password = passwords[0];
    const form = password.form;
    if (form && new URL(form.action || location.href, location.href).origin !== site) return false;
    const scopeFields = form ? Array.from(form.elements) : Array.from(document.querySelectorAll('input'));
    const names = scopeFields.slice(0, scopeFields.indexOf(password)).filter(field =>
        field instanceof HTMLInputElement && ['text','email','tel'].includes(field.type) && visible(field));
    const username = names.find(field => field.autocomplete === 'username') || names[names.length-1];
    if (saving) {
        if (!password.value) return false;
        return JSON.stringify([username?.value || '', password.value]);
    }
    const [user, secret] = JSON.parse(login);
    if (typeof user !== 'string' || typeof secret !== 'string' || !secret) return false;
    const fill = (field, value) => {
        field.value = value;
        field.dispatchEvent(new Event('input',{bubbles:true}));
        field.dispatchEvent(new Event('change',{bubbles:true}));
    };
    if (username && user) fill(username, user);
    if (!password.isConnected || password.type !== 'password' || !visible(password)) return false;
    fill(password, secret);
    return true;
)JS";

std::string json_pair(const std::string &user, const std::string &pass) {
    auto esc = [](const std::string &s) {
        std::string o;
        for (unsigned char c : s) {
            if (c == '\\') o += "\\\\";
            else if (c == '"') o += "\\\"";
            else if (c == '\n') o += "\\n";
            else if (c >= 0x20) o.push_back(static_cast<char>(c));
        }
        return o;
    };
    return "[\"" + esc(user) + "\",\"" + esc(pass) + "\"]";
}

bool parse_json_pair(const char *raw, std::string &user_out, std::string &pass_out) {
    if (!raw || !*raw)
        return false;
    g_autoptr(JSCContext) ctx = jsc_context_new();
    g_autoptr(JSCValue) arr = jsc_value_new_from_json(ctx, raw);
    if (jsc_context_get_exception(ctx) || !arr || !jsc_value_is_array(arr))
        return false;
    g_autoptr(JSCValue) u = jsc_value_object_get_property_at_index(arr, 0);
    g_autoptr(JSCValue) p = jsc_value_object_get_property_at_index(arr, 1);
    if (!u || !jsc_value_is_string(u) || !p || !jsc_value_is_string(p))
        return false;
    g_autofree gchar *us = jsc_value_to_string(u);
    g_autofree gchar *ps = jsc_value_to_string(p);
    user_out = us ? us : "";
    pass_out = ps ? ps : "";
    if (ps)
        sodium_memzero(ps, std::strlen(ps));
    return !pass_out.empty();
}

void form_result(GObject *source, GAsyncResult *result, gpointer data) {
    std::unique_ptr<LoginRequest> request(static_cast<LoginRequest *>(data));
    g_autoptr(JSCValue) value = webkit_web_view_call_async_javascript_function_finish(
        WEBKIT_WEB_VIEW(source), result, nullptr);
    if (!request->current())
        return;
    if (value && jsc_value_is_boolean(value) && jsc_value_to_boolean(value))
        return;
    if (!value || !jsc_value_is_string(value)) {
        inform("Use a visible login form on this site. Enter your password before choosing Save.");
        return;
    }

    char *secret = jsc_value_to_string(value);
    SavedCredential cred;
    cred.origin = request->origin;
    bool parsed = parse_json_pair(secret, cred.username, cred.password);
    if (secret) {
        sodium_memzero(secret, std::strlen(secret));
        g_free(secret);
    }
    if (!parsed) {
        inform("Could not read login fields from the page.", GTK_MESSAGE_ERROR);
        return;
    }

    std::string id, err;
    if (password_vault_upsert(cred, id, err))
        inform("Login saved in the desktop keyring.");
    else
        inform(err.empty() ? "Could not save this login." : err.c_str(), GTK_MESSAGE_ERROR);
}

void use_form(LoginRequest *request, const char *login_json) {
    GVariantDict args;
    g_variant_dict_init(&args, nullptr);
    g_variant_dict_insert(&args, "site", "s", request->origin.c_str());
    g_variant_dict_insert(&args, "saving", "i", login_json == nullptr);
    g_variant_dict_insert(&args, "login", "s", login_json ? login_json : "");
    webkit_web_view_call_async_javascript_function(request->view, form_script, -1, g_variant_dict_end(&args),
                                                   "kite-logins", nullptr, nullptr, form_result, request);
}

// Chooser UI when multiple saved credentials match the current origin.
bool prompt_choose_credential(const std::string &origin,
                              const std::vector<SavedCredential> &matches,
                              SavedCredential &chosen_out) {
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        kite_tr("Choose account to fill"),
        browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        kite_tr("Cancel"), GTK_RESPONSE_CANCEL,
        kite_tr("Fill (manual submit)"), GTK_RESPONSE_ACCEPT, nullptr);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 420, 260);

    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 14);
    gtk_box_set_spacing(box, 10);

    g_autofree gchar *hdr_text = g_strdup_printf("Multiple saved logins match %s:", origin.c_str());
    GtkWidget *hdr = gtk_label_new(hdr_text);
    gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
    gtk_box_pack_start(box, hdr, FALSE, FALSE, 0);

    GtkWidget *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    GtkWidget *list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_SINGLE);
    for (size_t i = 0; i < matches.size(); ++i) {
        std::string label = matches[i].username.empty() ? "(no username)" : matches[i].username;
        if (!matches[i].notes.empty())
            label += "  —  " + matches[i].notes.substr(0, 32);
        GtkWidget *lbl = gtk_label_new(label.c_str());
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        gtk_widget_set_margin_top(lbl, 6);
        gtk_widget_set_margin_bottom(lbl, 6);
        gtk_widget_set_margin_start(lbl, 8);
        gtk_widget_set_margin_end(lbl, 8);
        gtk_list_box_insert(GTK_LIST_BOX(list), lbl, -1);
    }
    gtk_container_add(GTK_CONTAINER(scroll), list);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    gtk_widget_show_all(GTK_WIDGET(box));
    if (GtkListBoxRow *first = gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), 0))
        gtk_list_box_select_row(GTK_LIST_BOX(list), first);

    g_signal_connect(list, "row-activated", G_CALLBACK(+[](GtkListBox *, GtkListBoxRow *, gpointer dlg) {
        gtk_dialog_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);
    }), dialog);

    bool ok = false;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        GtkListBoxRow *sel = gtk_list_box_get_selected_row(GTK_LIST_BOX(list));
        int idx = sel ? gtk_list_box_row_get_index(sel) : 0;
        if (idx >= 0 && static_cast<size_t>(idx) < matches.size()) {
            chosen_out = matches[static_cast<size_t>(idx)];
            ok = true;
        }
    }
    gtk_widget_destroy(dialog);
    return ok;
}

bool prompt_passphrase_dialog(GtkWindow *parent_win, const char *title, bool confirm_repeat, std::string &out_pass) {
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        title, parent_win,
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        kite_tr("Cancel"), GTK_RESPONSE_CANCEL, kite_tr("Continue"), GTK_RESPONSE_ACCEPT, nullptr);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 14);
    gtk_box_set_spacing(box, 8);

    GtkWidget *hint = gtk_label_new(confirm_repeat
        ? kite_tr("Choose a strong passphrase (at least 8 characters) to encrypt your password file with Argon2id + XChaCha20-Poly1305.")
        : kite_tr("Enter the passphrase used to encrypt this password file."));
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(hint), 48);
    gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
    gtk_box_pack_start(box, hint, FALSE, FALSE, 0);

    GtkEntry *p1 = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_visibility(p1, FALSE);
    gtk_entry_set_placeholder_text(p1, kite_tr("Passphrase"));
    gtk_entry_set_activates_default(p1, TRUE);
    gtk_box_pack_start(box, GTK_WIDGET(p1), FALSE, FALSE, 0);

    GtkEntry *p2 = nullptr;
    if (confirm_repeat) {
        p2 = GTK_ENTRY(gtk_entry_new());
        gtk_entry_set_visibility(p2, FALSE);
        gtk_entry_set_placeholder_text(p2, kite_tr("Repeat passphrase"));
        gtk_entry_set_activates_default(p2, TRUE);
        gtk_box_pack_start(box, GTK_WIDGET(p2), FALSE, FALSE, 0);
    }

    GtkLabel *err_lbl = GTK_LABEL(gtk_label_new(""));
    gtk_box_pack_start(box, GTK_WIDGET(err_lbl), FALSE, FALSE, 0);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_widget_show_all(GTK_WIDGET(box));

    bool accepted = false;
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        const char *t1 = gtk_entry_get_text(p1);
        if (!t1 || (confirm_repeat && std::strlen(t1) < 8)) {
            gtk_label_set_text(err_lbl, kite_tr("Passphrase must be at least 8 characters."));
            continue;
        }
        if (p2 && g_strcmp0(t1, gtk_entry_get_text(p2)) != 0) {
            gtk_label_set_text(err_lbl, kite_tr("Passphrases do not match."));
            continue;
        }
        out_pass = t1;
        accepted = true;
        break;
    }
    gtk_widget_destroy(dialog);
    return accepted;
}

} // namespace

void open_password_manager(const char *initial_origin) {
    if (profile_is_guest()) {
        inform(kite_tr("Passwords are not stored in Guest profiles."));
        return;
    }

    GtkWindow *parent_win = browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr;
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        kite_tr("Password Manager"), parent_win,
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        kite_tr("Close"), GTK_RESPONSE_CLOSE, nullptr);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 880, 540);

    GtkBox *root = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(root), 12);
    gtk_box_set_spacing(root, 10);

    // Top action bar: search + New + Import + Export
    GtkWidget *topbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(search), kite_tr("Search saved logins by site, username, or notes…"));
    if (initial_origin && *initial_origin)
        gtk_entry_set_text(GTK_ENTRY(search), initial_origin);
    gtk_box_pack_start(GTK_BOX(topbar), search, TRUE, TRUE, 0);

    GtkWidget *btn_new = gtk_button_new_with_label(kite_tr("+ New login"));
    GtkWidget *btn_import = gtk_button_new_with_label(kite_tr("Import encrypted…"));
    GtkWidget *btn_export = gtk_button_new_with_label(kite_tr("Export encrypted…"));
    gtk_box_pack_start(GTK_BOX(topbar), btn_new, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(topbar), btn_import, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(topbar), btn_export, FALSE, FALSE, 0);
    gtk_box_pack_start(root, topbar, FALSE, FALSE, 0);

    GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_position(GTK_PANED(paned), 320);
    gtk_box_pack_start(root, paned, TRUE, TRUE, 0);

    // Left list
    GtkWidget *list_scroll = gtk_scrolled_window_new(nullptr, nullptr);
    GtkWidget *listbox = gtk_list_box_new();
    gtk_container_add(GTK_CONTAINER(list_scroll), listbox);
    gtk_paned_pack1(GTK_PANED(paned), list_scroll, FALSE, FALSE);

    // Right editor + generator
    GtkWidget *right_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_start(right_box, 12);
    gtk_paned_pack2(GTK_PANED(paned), right_box, TRUE, FALSE);

    GtkGrid *grid = GTK_GRID(gtk_grid_new());
    gtk_grid_set_row_spacing(grid, 8);
    gtk_grid_set_column_spacing(grid, 10);

    GtkEntry *e_origin = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_placeholder_text(e_origin, "https://example.com");
    gtk_widget_set_hexpand(GTK_WIDGET(e_origin), TRUE);

    GtkEntry *e_user = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_placeholder_text(e_user, kite_tr("Username or email"));
    gtk_widget_set_hexpand(GTK_WIDGET(e_user), TRUE);

    GtkWidget *pw_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkEntry *e_pass = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_visibility(e_pass, FALSE);
    gtk_entry_set_placeholder_text(e_pass, kite_tr("Password"));
    gtk_widget_set_hexpand(GTK_WIDGET(e_pass), TRUE);
    GtkWidget *btn_reveal = gtk_toggle_button_new_with_label(kite_tr("Show"));
    GtkWidget *btn_copy_pw = gtk_button_new_with_label(kite_tr("Copy"));
    gtk_box_pack_start(GTK_BOX(pw_row), GTK_WIDGET(e_pass), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(pw_row), btn_reveal, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pw_row), btn_copy_pw, FALSE, FALSE, 0);

    GtkWidget *notes_scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_widget_set_size_request(notes_scroll, -1, 80);
    GtkTextView *e_notes = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_text_view_set_wrap_mode(e_notes, GTK_WRAP_WORD_CHAR);
    gtk_container_add(GTK_CONTAINER(notes_scroll), GTK_WIDGET(e_notes));

    auto attach_row = [&](int r, const char *lbl, GtkWidget *w) {
        GtkWidget *l = gtk_label_new(lbl);
        gtk_widget_set_halign(l, GTK_ALIGN_START);
        gtk_grid_attach(grid, l, 0, r, 1, 1);
        gtk_grid_attach(grid, w, 1, r, 1, 1);
    };
    attach_row(0, kite_tr("Site (HTTPS)"), GTK_WIDGET(e_origin));
    attach_row(1, kite_tr("Username"), GTK_WIDGET(e_user));
    attach_row(2, kite_tr("Password"), pw_row);
    attach_row(3, kite_tr("Notes"), notes_scroll);
    gtk_box_pack_start(GTK_BOX(right_box), GTK_WIDGET(grid), FALSE, FALSE, 0);

    GtkWidget *editor_btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *btn_save = gtk_button_new_with_label(kite_tr("Save credential"));
    GtkWidget *btn_delete = gtk_button_new_with_label(kite_tr("Delete…"));
    GtkStyleContext *del_ctx = gtk_widget_get_style_context(btn_delete);
    gtk_style_context_add_class(del_ctx, "destructive-action");
    GtkLabel *status_lbl = GTK_LABEL(gtk_label_new(""));
    gtk_label_set_xalign(status_lbl, 0.0f);
    gtk_box_pack_start(GTK_BOX(editor_btns), btn_save, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(editor_btns), btn_delete, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(editor_btns), GTK_WIDGET(status_lbl), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(right_box), editor_btns, FALSE, FALSE, 0);

    // Password Generator section
    GtkWidget *gen_frame = gtk_frame_new(kite_tr("Password Generator (CSPRNG)"));
    GtkWidget *gen_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(gen_box), 10);
    gtk_container_add(GTK_CONTAINER(gen_frame), gen_box);

    GtkWidget *gen_opts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *len_lbl = gtk_label_new(kite_tr("Length:"));
    GtkWidget *spin_len = gtk_spin_button_new_with_range(8, 128, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin_len), 20);
    GtkWidget *chk_up = gtk_check_button_new_with_label("A–Z");
    GtkWidget *chk_lo = gtk_check_button_new_with_label("a–z");
    GtkWidget *chk_dg = gtk_check_button_new_with_label("0–9");
    GtkWidget *chk_sy = gtk_check_button_new_with_label("!@#$");
    for (GtkWidget *c : {chk_up, chk_lo, chk_dg, chk_sy})
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(c), TRUE);
    gtk_box_pack_start(GTK_BOX(gen_opts), len_lbl, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_opts), spin_len, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_opts), chk_up, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_opts), chk_lo, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_opts), chk_dg, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_opts), chk_sy, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_box), gen_opts, FALSE, FALSE, 0);

    GtkWidget *gen_out_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkEntry *e_gen = GTK_ENTRY(gtk_entry_new());
    gtk_editable_set_editable(GTK_EDITABLE(e_gen), FALSE);
    GtkWidget *btn_gen = gtk_button_new_with_label(kite_tr("Generate"));
    GtkWidget *btn_use_gen = gtk_button_new_with_label(kite_tr("Use password"));
    GtkWidget *btn_copy_gen = gtk_button_new_with_label(kite_tr("Copy"));
    gtk_box_pack_start(GTK_BOX(gen_out_row), GTK_WIDGET(e_gen), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(gen_out_row), btn_gen, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_out_row), btn_use_gen, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_out_row), btn_copy_gen, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gen_box), gen_out_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right_box), gen_frame, FALSE, FALSE, 6);

    struct PmState {
        GtkWidget *dialog;
        GtkWidget *search;
        GtkWidget *listbox;
        GtkEntry *e_origin;
        GtkEntry *e_user;
        GtkEntry *e_pass;
        GtkToggleButton *btn_reveal;
        GtkTextView *e_notes;
        GtkLabel *status_lbl;
        GtkSpinButton *spin_len;
        GtkToggleButton *chk_up;
        GtkToggleButton *chk_lo;
        GtkToggleButton *chk_dg;
        GtkToggleButton *chk_sy;
        GtkEntry *e_gen;
        std::string selected_id;
        std::vector<SavedCredential> items;
    };

    auto *st = new PmState{
        dialog, search, listbox, e_origin, e_user, e_pass, GTK_TOGGLE_BUTTON(btn_reveal),
        e_notes, status_lbl, GTK_SPIN_BUTTON(spin_len),
        GTK_TOGGLE_BUTTON(chk_up), GTK_TOGGLE_BUTTON(chk_lo),
        GTK_TOGGLE_BUTTON(chk_dg), GTK_TOGGLE_BUTTON(chk_sy), e_gen, "", {}
    };
    g_object_set_data_full(G_OBJECT(dialog), "kite-pm-state", st, [](gpointer p) {
        delete static_cast<PmState *>(p);
    });

    auto refresh_list = [](PmState *s) {
        GList *children = gtk_container_get_children(GTK_CONTAINER(s->listbox));
        for (GList *l = children; l; l = l->next)
            gtk_widget_destroy(GTK_WIDGET(l->data));
        g_list_free(children);

        const char *q = gtk_entry_get_text(GTK_ENTRY(s->search));
        s->items = password_vault_list(q ? q : "");
        int select_idx = -1;
        for (size_t i = 0; i < s->items.size(); ++i) {
            const auto &c = s->items[i];
            std::string line = c.origin + "\n" + (c.username.empty() ? "(no username)" : c.username);
            GtkWidget *lbl = gtk_label_new(line.c_str());
            gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
            gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
            gtk_widget_set_margin_top(lbl, 6);
            gtk_widget_set_margin_bottom(lbl, 6);
            gtk_widget_set_margin_start(lbl, 8);
            gtk_widget_set_margin_end(lbl, 8);
            gtk_list_box_insert(GTK_LIST_BOX(s->listbox), lbl, -1);
            if (!s->selected_id.empty() && c.id == s->selected_id)
                select_idx = static_cast<int>(i);
        }
        gtk_widget_show_all(s->listbox);
        if (select_idx >= 0) {
            if (GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(s->listbox), select_idx))
                gtk_list_box_select_row(GTK_LIST_BOX(s->listbox), r);
        }
    };
    g_object_set_data(G_OBJECT(dialog), "kite-pm-refresh",
                      reinterpret_cast<gpointer>(static_cast<void (*)(PmState *)>(refresh_list)));

    auto run_gen = [](PmState *s) {
        PasswordGenOptions opts;
        opts.length = gtk_spin_button_get_value_as_int(s->spin_len);
        opts.uppercase = gtk_toggle_button_get_active(s->chk_up);
        opts.lowercase = gtk_toggle_button_get_active(s->chk_lo);
        opts.digits = gtk_toggle_button_get_active(s->chk_dg);
        opts.symbols = gtk_toggle_button_get_active(s->chk_sy);
        std::string pw, err;
        if (password_generate(opts, pw, err)) {
            gtk_entry_set_text(s->e_gen, pw.c_str());
            sodium_memzero(pw.data(), pw.size());
        } else {
            gtk_label_set_text(s->status_lbl, err.c_str());
        }
    };
    run_gen(st);

    g_signal_connect(listbox, "row-selected", G_CALLBACK((+[](GtkListBox *, GtkListBoxRow *row, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        if (!row)
            return;
        int idx = gtk_list_box_row_get_index(row);
        if (idx < 0 || static_cast<size_t>(idx) >= s->items.size())
            return;
        const auto &c = s->items[static_cast<size_t>(idx)];
        s->selected_id = c.id;
        gtk_entry_set_text(s->e_origin, c.origin.c_str());
        gtk_entry_set_text(s->e_user, c.username.c_str());
        gtk_entry_set_text(s->e_pass, c.password.c_str());
        gtk_toggle_button_set_active(s->btn_reveal, FALSE);
        gtk_entry_set_visibility(s->e_pass, FALSE);
        GtkTextBuffer *buf = gtk_text_view_get_buffer(s->e_notes);
        gtk_text_buffer_set_text(buf, c.notes.c_str(), -1);
        gtk_label_set_text(s->status_lbl, "");
    })), st);

    g_signal_connect(search, "search-changed", G_CALLBACK((+[](GtkSearchEntry *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        auto fn = reinterpret_cast<void (*)(PmState *)>(g_object_get_data(G_OBJECT(s->dialog), "kite-pm-refresh"));
        if (fn) fn(s);
    })), st);

    g_signal_connect(btn_new, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        s->selected_id.clear();
        gtk_list_box_unselect_all(GTK_LIST_BOX(s->listbox));
        std::string cur = login_origin(get_active_webview());
        gtk_entry_set_text(s->e_origin, cur.empty() ? "https://" : cur.c_str());
        gtk_entry_set_text(s->e_user, "");
        gtk_entry_set_text(s->e_pass, "");
        gtk_text_buffer_set_text(gtk_text_view_get_buffer(s->e_notes), "", -1);
        gtk_widget_grab_focus(GTK_WIDGET(s->e_user));
    })), st);

    g_signal_connect(btn_reveal, "toggled", G_CALLBACK((+[](GtkToggleButton *tb, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        bool vis = gtk_toggle_button_get_active(tb);
        gtk_entry_set_visibility(s->e_pass, vis);
        gtk_button_set_label(GTK_BUTTON(tb), vis ? kite_tr("Hide") : kite_tr("Show"));
    })), st);

    g_signal_connect(btn_copy_pw, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        const char *pw = gtk_entry_get_text(s->e_pass);
        if (pw && *pw) {
            gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), pw, -1);
            gtk_label_set_text(s->status_lbl, kite_tr("Password copied to clipboard."));
        }
    })), st);

    g_signal_connect(btn_gen, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        PasswordGenOptions opts;
        opts.length = gtk_spin_button_get_value_as_int(s->spin_len);
        opts.uppercase = gtk_toggle_button_get_active(s->chk_up);
        opts.lowercase = gtk_toggle_button_get_active(s->chk_lo);
        opts.digits = gtk_toggle_button_get_active(s->chk_dg);
        opts.symbols = gtk_toggle_button_get_active(s->chk_sy);
        std::string pw, err;
        if (password_generate(opts, pw, err)) {
            gtk_entry_set_text(s->e_gen, pw.c_str());
            sodium_memzero(pw.data(), pw.size());
        } else {
            gtk_label_set_text(s->status_lbl, err.c_str());
        }
    })), st);

    g_signal_connect(btn_use_gen, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        const char *g = gtk_entry_get_text(s->e_gen);
        if (g && *g)
            gtk_entry_set_text(s->e_pass, g);
    })), st);

    g_signal_connect(btn_copy_gen, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        const char *g = gtk_entry_get_text(s->e_gen);
        if (g && *g) {
            gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), g, -1);
            gtk_label_set_text(s->status_lbl, kite_tr("Generated password copied."));
        }
    })), st);

    g_signal_connect(btn_save, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        SavedCredential c;
        c.id = s->selected_id;
        c.origin = gtk_entry_get_text(s->e_origin);
        c.username = gtk_entry_get_text(s->e_user);
        c.password = gtk_entry_get_text(s->e_pass);
        GtkTextBuffer *buf = gtk_text_view_get_buffer(s->e_notes);
        GtkTextIter a, b;
        gtk_text_buffer_get_bounds(buf, &a, &b);
        g_autofree gchar *notes = gtk_text_buffer_get_text(buf, &a, &b, FALSE);
        c.notes = notes ? notes : "";

        std::string out_id, err;
        if (password_vault_upsert(c, out_id, err)) {
            s->selected_id = out_id;
            gtk_label_set_text(s->status_lbl, kite_tr("Saved in desktop keyring."));
            auto fn = reinterpret_cast<void (*)(PmState *)>(g_object_get_data(G_OBJECT(s->dialog), "kite-pm-refresh"));
            if (fn) fn(s);
        } else {
            gtk_label_set_text(s->status_lbl, err.c_str());
        }
    })), st);

    g_signal_connect(btn_delete, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        if (s->selected_id.empty())
            return;
        GtkWidget *confirm = gtk_message_dialog_new(
            GTK_WINDOW(s->dialog), GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE,
            "%s", kite_tr("Delete this saved credential?"));
        gtk_dialog_add_buttons(GTK_DIALOG(confirm), kite_tr("Cancel"), GTK_RESPONSE_CANCEL,
                               kite_tr("Delete"), GTK_RESPONSE_ACCEPT, nullptr);
        bool yes = gtk_dialog_run(GTK_DIALOG(confirm)) == GTK_RESPONSE_ACCEPT;
        gtk_widget_destroy(confirm);
        if (!yes)
            return;
        if (password_vault_delete(s->selected_id)) {
            s->selected_id.clear();
            gtk_entry_set_text(s->e_origin, "");
            gtk_entry_set_text(s->e_user, "");
            gtk_entry_set_text(s->e_pass, "");
            gtk_text_buffer_set_text(gtk_text_view_get_buffer(s->e_notes), "", -1);
            gtk_label_set_text(s->status_lbl, kite_tr("Credential deleted."));
            auto fn = reinterpret_cast<void (*)(PmState *)>(g_object_get_data(G_OBJECT(s->dialog), "kite-pm-refresh"));
            if (fn) fn(s);
        }
    })), st);

    g_signal_connect(btn_export, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        GtkWidget *fc = gtk_file_chooser_dialog_new(
            kite_tr("Export encrypted passwords"), GTK_WINDOW(s->dialog), GTK_FILE_CHOOSER_ACTION_SAVE,
            kite_tr("Cancel"), GTK_RESPONSE_CANCEL, kite_tr("Save"), GTK_RESPONSE_ACCEPT, nullptr);
        gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(fc), TRUE);
        gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(fc), "kite-passwords.kitepw");
        g_autofree gchar *path = gtk_dialog_run(GTK_DIALOG(fc)) == GTK_RESPONSE_ACCEPT
                                     ? gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(fc))
                                     : nullptr;
        gtk_widget_destroy(fc);
        if (!path)
            return;
        std::string pass;
        if (!prompt_passphrase_dialog(GTK_WINDOW(s->dialog), kite_tr("Encrypt password export"), true, pass))
            return;
        size_t count = 0;
        std::string err;
        bool ok = password_vault_export_encrypted(path, pass.c_str(), count, err);
        sodium_memzero(pass.data(), pass.size());
        if (ok) {
            g_autofree gchar *msg = g_strdup_printf("Exported %zu encrypted credential(s).", count);
            gtk_label_set_text(s->status_lbl, msg);
        } else {
            gtk_label_set_text(s->status_lbl, err.c_str());
        }
    })), st);

    g_signal_connect(btn_import, "clicked", G_CALLBACK((+[](GtkButton *, gpointer data) {
        auto *s = static_cast<PmState *>(data);
        GtkWidget *fc = gtk_file_chooser_dialog_new(
            kite_tr("Import encrypted passwords"), GTK_WINDOW(s->dialog), GTK_FILE_CHOOSER_ACTION_OPEN,
            kite_tr("Cancel"), GTK_RESPONSE_CANCEL, kite_tr("Open"), GTK_RESPONSE_ACCEPT, nullptr);
        g_autofree gchar *path = gtk_dialog_run(GTK_DIALOG(fc)) == GTK_RESPONSE_ACCEPT
                                     ? gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(fc))
                                     : nullptr;
        gtk_widget_destroy(fc);
        if (!path)
            return;
        std::string pass;
        if (!prompt_passphrase_dialog(GTK_WINDOW(s->dialog), kite_tr("Decrypt password file"), false, pass))
            return;
        PasswordImportReport rep;
        bool ok = password_vault_import_encrypted(path, pass.c_str(), rep);
        sodium_memzero(pass.data(), pass.size());
        if (ok) {
            g_autofree gchar *msg = g_strdup_printf(
                "Imported %zu new, %zu updated (%zu skipped).", rep.imported, rep.updated, rep.skipped);
            gtk_label_set_text(s->status_lbl, msg);
            auto fn = reinterpret_cast<void (*)(PmState *)>(g_object_get_data(G_OBJECT(s->dialog), "kite-pm-refresh"));
            if (fn) fn(s);
        } else {
            gtk_label_set_text(s->status_lbl, rep.error.c_str());
        }
    })), st);

    refresh_list(st);
    if (!st->items.empty()) {
        if (GtkListBoxRow *first = gtk_list_box_get_row_at_index(GTK_LIST_BOX(listbox), 0))
            gtk_list_box_select_row(GTK_LIST_BOX(listbox), first);
    } else if (initial_origin && *initial_origin) {
        gtk_entry_set_text(e_origin, initial_origin);
    }

    gtk_widget_show_all(GTK_WIDGET(root));
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

void manage_password() {
    auto *view = get_active_webview();
    std::string origin = login_origin(view);
    if (origin.empty()) {
        open_password_manager(nullptr);
        return;
    }

    // Migrate any legacy single-login secret for this origin automatically.
    {
        g_autoptr(GError) lerr = nullptr;
        gchar *legacy = secret_password_lookup_sync(
            legacy_login_schema(), nullptr, &lerr,
            "profile", profile_current_id(), "origin", origin.c_str(), nullptr);
        if (legacy) {
            SavedCredential mig;
            mig.origin = origin;
            if (parse_json_pair(legacy, mig.username, mig.password)) {
                std::string id, err;
                if (password_vault_upsert(mig, id, err)) {
                    secret_password_clear_sync(legacy_login_schema(), nullptr, nullptr,
                                               "profile", profile_current_id(), "origin", origin.c_str(), nullptr);
                }
            }
            secret_password_free(legacy);
        }
    }

    auto matches = password_vault_for_origin(origin);
    auto request = std::make_unique<LoginRequest>(view, origin);

    constexpr int RESP_ALL = 100;
    constexpr int RESP_GEN = 101;
    GtkWidget *dialog = gtk_message_dialog_new(
        GTK_WINDOW(browser().main_window), GTK_DIALOG_MODAL,
        GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "Logins for %s (%zu saved)", origin.c_str(), matches.size());
    gtk_message_dialog_format_secondary_text(
        GTK_MESSAGE_DIALOG(dialog),
        "Fill enters credentials into the page without auto-submitting the form. "
        "Save stores the current form's username and password in the desktop keyring.");
    gtk_dialog_add_buttons(GTK_DIALOG(dialog),
                           kite_tr("Cancel"), GTK_RESPONSE_CANCEL,
                           kite_tr("All Passwords…"), RESP_ALL,
                           kite_tr("Generate & Fill"), RESP_GEN,
                           kite_tr("Save Form"), GTK_RESPONSE_ACCEPT,
                           kite_tr("Fill"), GTK_RESPONSE_APPLY, nullptr);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(dialog), GTK_RESPONSE_APPLY, !matches.empty());
    int action = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);

    if (action == RESP_ALL) {
        open_password_manager(origin.c_str());
        return;
    }
    if (!request->current())
        return;

    if (action == GTK_RESPONSE_ACCEPT) {
        use_form(request.release(), nullptr);
    } else if (action == RESP_GEN) {
        PasswordGenOptions opts;
        std::string pw, err;
        if (password_generate(opts, pw, err)) {
            gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), pw.c_str(), -1);
            std::string payload = json_pair("", pw);
            sodium_memzero(pw.data(), pw.size());
            use_form(request.release(), payload.c_str());
            sodium_memzero(payload.data(), payload.size());
            inform(kite_tr("Generated strong password, filled into form, and copied to clipboard."));
        }
    } else if (action == GTK_RESPONSE_APPLY && !matches.empty()) {
        SavedCredential chosen;
        if (matches.size() == 1) {
            chosen = std::move(matches.front());
        } else if (!prompt_choose_credential(origin, matches, chosen)) {
            return;
        }
        std::string payload = json_pair(chosen.username, chosen.password);
        use_form(request.release(), payload.c_str());
        sodium_memzero(payload.data(), payload.size());
    }
}
