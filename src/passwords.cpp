#include "page_tools.h"

#include <libsecret/secret.h>
#include <memory>
#include <string>

#include "browser_window.h"
#include "profile.h"
#include "url_utils.h"

namespace {

const SecretSchema *login_schema() {
    static SecretSchema *schema = secret_schema_new("org.kite.Browser.Login", SECRET_SCHEMA_NONE,
        "profile", SECRET_SCHEMA_ATTRIBUTE_STRING, "origin", SECRET_SCHEMA_ATTRIBUTE_STRING, nullptr);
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

void inform(const char *message) {
    GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(browser().main_window), GTK_DIALOG_DESTROY_WITH_PARENT,
                                               GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE, "%s", message);
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

void stored(GObject *, GAsyncResult *result, gpointer data) {
    std::unique_ptr<LoginRequest> request(static_cast<LoginRequest *>(data));
    g_autoptr(GError) error = nullptr;
    bool ok = secret_password_store_finish(result, &error);
    if (request->current())
        inform(ok ? "Login saved in the desktop keyring." : error ? error->message : "Could not save this login.");
}

void cleared(GObject *, GAsyncResult *result, gpointer data) {
    std::unique_ptr<LoginRequest> request(static_cast<LoginRequest *>(data));
    g_autoptr(GError) error = nullptr;
    bool removed = secret_password_clear_finish(result, &error);
    if (request->current())
        inform(error ? error->message : removed ? "Login removed." : "No saved login for this site.");
}

// Called only after the user chooses Save or Fill in the native site dialog.
// Arguments are passed into an isolated script world, never interpolated into JS.
constexpr char form_script[] = R"JS(
    if (!window.isSecureContext || location.origin !== site || window !== top) return false;
    const visible = field => field.getClientRects().length && !field.disabled && !field.readOnly &&
        getComputedStyle(field).visibility === 'visible' && !field.closest('[hidden],[inert]');
    const passwords = Array.from(document.querySelectorAll('input[type=password]')).filter(visible);
    if (passwords.length !== 1) return false;
    const password = passwords[0];
    const form = password.form;
    if (!form || password.autocomplete === 'new-password' ||
        new URL(form.action, location.href).origin !== site) return false;
    const fields = Array.from(form.elements);
    const names = fields.slice(0, fields.indexOf(password)).filter(field =>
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
    if (!password.isConnected || password.type !== 'password' || !visible(password) ||
        password.form !== form || new URL(form.action, location.href).origin !== site) return false;
    fill(password, secret);
    return true;
)JS";

void form_result(GObject *source, GAsyncResult *result, gpointer data) {
    std::unique_ptr<LoginRequest> request(static_cast<LoginRequest *>(data));
    g_autoptr(JSCValue) value = webkit_web_view_call_async_javascript_function_finish(
        WEBKIT_WEB_VIEW(source), result, nullptr);
    if (!request->current())
        return;
    if (value && jsc_value_is_boolean(value) && jsc_value_to_boolean(value))
        return;
    if (!value || !jsc_value_is_string(value)) {
        inform("Use a single visible login form on this site. Enter your password before choosing Save.");
        return;
    }

    char *secret = jsc_value_to_string(value);
    std::string label = "Kite login for " + request->origin;
    auto *pending = request.release();
    secret_password_store(login_schema(), SECRET_COLLECTION_DEFAULT, label.c_str(), secret, nullptr,
                          stored, pending, "profile", profile_current_id(), "origin", pending->origin.c_str(), nullptr);
    secret_password_free(secret);
}

void use_form(LoginRequest *request, const char *login) {
    GVariantDict args;
    g_variant_dict_init(&args, nullptr);
    g_variant_dict_insert(&args, "site", "s", request->origin.c_str());
    g_variant_dict_insert(&args, "saving", "i", login == nullptr);
    g_variant_dict_insert(&args, "login", "s", login ? login : "");
    webkit_web_view_call_async_javascript_function(request->view, form_script, -1, g_variant_dict_end(&args),
                                                   "kite-logins", nullptr, nullptr, form_result, request);
}

void lookup_ready(GObject *, GAsyncResult *result, gpointer data) {
    std::unique_ptr<LoginRequest> request(static_cast<LoginRequest *>(data));
    g_autoptr(GError) error = nullptr;
    gchar *login = secret_password_lookup_finish(result, &error);
    if (request->current()) {
        if (login)
            use_form(request.release(), login);
        else
            inform(error ? error->message : "No saved login for this site.");
    }
    if (login)
        secret_password_free(login);
}

} // namespace

void manage_password() {
    auto *view = get_active_webview();
    std::string origin = login_origin(view);
    if (origin.empty()) {
        inform("Open a secure HTTPS login page in a regular, non-guest tab.");
        return;
    }
    auto request = std::make_unique<LoginRequest>(view, origin);
    GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(browser().main_window), GTK_DIALOG_MODAL,
        GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "Login for %s", origin.c_str());
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
        "Save replaces this profile’s login for this site with the details currently in the form. "
        "Fill enters the saved login without submitting it.");
    gtk_dialog_add_buttons(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL, "Forget", GTK_RESPONSE_REJECT,
                           "Save", GTK_RESPONSE_ACCEPT, "Fill", GTK_RESPONSE_APPLY, nullptr);
    int action = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    if (!request->current())
        return;
    if (action == GTK_RESPONSE_ACCEPT)
        use_form(request.release(), nullptr);
    else if (action == GTK_RESPONSE_APPLY)
        secret_password_lookup(login_schema(), nullptr, lookup_ready, request.release(),
                               "profile", profile_current_id(), "origin", origin.c_str(), nullptr);
    else if (action == GTK_RESPONSE_REJECT)
        secret_password_clear(login_schema(), nullptr, cleared, request.release(),
                              "profile", profile_current_id(), "origin", origin.c_str(), nullptr);
}
