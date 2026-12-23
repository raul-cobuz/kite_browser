#include "extensions.h"

#include <glib/gstdio.h>
#include <jsc/jsc.h>
#include <webkit2/webkit2.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <cstring>
#include <string>
#include <vector>

#include "adblock.h"
#include "app_context.h"
#include "browser_window.h"
#include "bridge_logic.h"
#include "extension_dnr.h"
#include "extension_zip.h"
#include "kite_urls.h"
#include "profile.h"
#include "tabs.h"

#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <utility>

namespace {

constexpr size_t storage_quota_bytes = 5 * 1024 * 1024;

struct ContentScriptSpec {
    std::vector<std::string> matches;
    std::vector<std::string> js;
    std::vector<std::string> css;
    std::string run_at;
    bool all_frames = false;
};

struct DispatchRequest {
    std::string request_id;
    std::string message_json;
    std::string sender_json;
};

struct DnrRulesetSpec {
    std::string id;
    bool enabled = false;
    std::string path;
};

struct ActionState {
    std::string title;
    std::string badge_text;
};

struct BackgroundHost {
    std::string extension_id;
    std::string handler_name;
    std::string install_reason;
    GtkWidget *window = nullptr;
    WebKitWebView *web_view = nullptr;
    WebKitUserContentManager *manager = nullptr;
    bool loaded = false;
    bool announced = false;
    std::vector<DispatchRequest> queued;
    std::vector<std::pair<std::string, std::string>> queued_events;
};

struct RegisteredHandler {
    WebKitUserContentManager *manager = nullptr;
    std::string name;
    std::string world;
    gulong signal_id = 0;
};

struct PendingReply {
    WebKitScriptMessageReply *reply = nullptr;
    JSCContext *context = nullptr;
    std::string extension_id;
    guint timeout_id = 0;
};

struct Alarm {
    guint timer;
    double scheduled;
    double period;
};
using ExtensionKey = std::pair<std::string, std::string>;
std::map<ExtensionKey, Alarm> alarms;
std::map<ExtensionKey, std::string> menus;
std::map<std::string, std::string> session_storage;

gchar *extension_root = nullptr;
WebKitWebContext *web_context = nullptr;
std::vector<WebKitUserScript *> injected_scripts;
std::vector<WebKitUserStyleSheet *> injected_styles;
std::vector<ExtensionInfo> loaded_extensions;
std::vector<BackgroundHost *> background_hosts;
std::vector<RegisteredHandler> content_handlers;
GHashTable *pending_replies = nullptr;
guint request_counter = 0;
WebKitUserContentFilterStore *dnr_filter_store = nullptr;
std::map<std::string, std::vector<DnrRulesetSpec>> dnr_rulesets_by_ext;
std::map<std::string, WebKitUserContentFilter *> active_dnr_filters;
std::map<std::string, guint64> dnr_ext_generations;
guint64 dnr_reload_generation = 0;
std::map<std::string, ActionState> action_states;
GtkWidget *toolbar_popover = nullptr;
GtkWidget *popup_popover = nullptr;
WebKitUserContentManager *popup_manager = nullptr;

// ---------------------------------------------------------------------------
// JSON helpers

std::string json_string(JSCValue *object, const char *property) {
    if (!object)
        return "";
    JSCValue *value = jsc_value_object_get_property(object, property);
    std::string result;
    if (value && jsc_value_is_string(value)) {
        gchar *text = jsc_value_to_string(value);
        result = text ? text : "";
        g_free(text);
    }
    if (value)
        g_object_unref(value);
    return result;
}

bool json_bool(JSCValue *object, const char *property) {
    if (!object)
        return false;
    JSCValue *value = jsc_value_object_get_property(object, property);
    bool result = value && jsc_value_is_boolean(value) && jsc_value_to_boolean(value);
    if (value)
        g_object_unref(value);
    return result;
}

int json_int(JSCValue *object, const char *property) {
    if (!object)
        return 0;
    JSCValue *value = jsc_value_object_get_property(object, property);
    int result = value && jsc_value_is_number(value) ? jsc_value_to_int32(value) : 0;
    if (value)
        g_object_unref(value);
    return result;
}

std::vector<std::string> json_string_array(JSCValue *object, const char *property) {
    std::vector<std::string> result;
    if (!object)
        return result;

    JSCValue *array = jsc_value_object_get_property(object, property);
    if (!array || !jsc_value_is_array(array)) {
        if (array)
            g_object_unref(array);
        return result;
    }

    JSCValue *length_value = jsc_value_object_get_property(array, "length");
    int length = length_value ? jsc_value_to_int32(length_value) : 0;
    if (length_value)
        g_object_unref(length_value);

    for (int i = 0; i < length; i++) {
        JSCValue *item = jsc_value_object_get_property_at_index(array, (guint)i);
        if (item && jsc_value_is_string(item)) {
            gchar *text = jsc_value_to_string(item);
            if (text && *text)
                result.push_back(text);
            g_free(text);
        }
        if (item)
            g_object_unref(item);
    }
    g_object_unref(array);
    return result;
}

std::string value_to_json(JSCValue *value) {
    if (!value || jsc_value_is_undefined(value))
        return "null";
    gchar *json = jsc_value_to_json(value, 0);
    std::string result = json ? json : "null";
    g_free(json);
    return result;
}

std::string json_escape(const std::string &text) {
    GString *out = g_string_new(nullptr);
    for (unsigned char c : text) {
        switch (c) {
        case '"':
            g_string_append(out, "\\\"");
            break;
        case '\\':
            g_string_append(out, "\\\\");
            break;
        case '\n':
            g_string_append(out, "\\n");
            break;
        case '\r':
            g_string_append(out, "\\r");
            break;
        case '\t':
            g_string_append(out, "\\t");
            break;
        default:
            if (c < 0x20)
                g_string_append_printf(out, "\\u%04x", c);
            else
                g_string_append_c(out, (gchar)c);
            break;
        }
    }
    std::string result = out->str;
    g_string_free(out, TRUE);
    return result;
}

std::string js_string(const std::string &text) {
    return "\"" + json_escape(text) + "\"";
}

std::string error_reply(const std::string &message) {
    return "{\"ok\":false,\"error\":" + js_string(message) + "}";
}

std::string ok_reply(const std::string &value_json) {
    return "{\"ok\":true,\"value\":" + (value_json.empty() ? "null" : value_json) + "}";
}

std::string json_error(JSCContext *context) {
    JSCException *exception = jsc_context_get_exception(context);
    if (!exception)
        return "invalid JSON";
    const char *message = jsc_exception_get_message(exception);
    std::string result = message && *message ? message : "invalid JSON";
    jsc_context_clear_exception(context);
    return result;
}

std::string parse_icon_entry(JSCValue *value) {
    if (!value)
        return "";
    if (jsc_value_is_string(value)) {
        g_autofree gchar *text = jsc_value_to_string(value);
        return text ? text : "";
    }
    if (!jsc_value_is_object(value))
        return "";
    gchar **keys = jsc_value_object_enumerate_properties(value);
    if (!keys)
        return "";
    int best_size = -1;
    std::string best_path;
    for (gchar **k = keys; *k; k++) {
        JSCValue *item = jsc_value_object_get_property(value, *k);
        if (item && jsc_value_is_string(item)) {
            g_autofree gchar *text = jsc_value_to_string(item);
            if (text && *text) {
                int size = std::atoi(*k);
                if (best_path.empty() || size > best_size) {
                    best_size = size;
                    best_path = text;
                }
            }
        }
        if (item)
            g_object_unref(item);
    }
    g_strfreev(keys);
    return best_path;
}

void parse_action_object(JSCValue *root, const char *key, ExtensionInfo &info) {
    JSCValue *action = jsc_value_object_get_property(root, key);
    if (action && jsc_value_is_object(action)) {
        if (info.popup_page.empty())
            info.popup_page = json_string(action, "default_popup");
        if (info.popup_title.empty())
            info.popup_title = json_string(action, "default_title");
        if (info.icon_path.empty()) {
            JSCValue *icon = jsc_value_object_get_property(action, "default_icon");
            info.icon_path = parse_icon_entry(icon);
            if (icon)
                g_object_unref(icon);
        }
    }
    if (action)
        g_object_unref(action);
}

bool resolve_extension_file(const std::string &, const std::string &, std::string &);

bool parse_manifest(const gchar *manifest_path, ExtensionInfo &info, std::vector<ContentScriptSpec> &scripts,
                    std::vector<DnrRulesetSpec> &dnr_rulesets) {
    gchar *contents = nullptr;
    gsize length = 0;
    GError *error = nullptr;
    if (!g_file_get_contents(manifest_path, &contents, &length, &error)) {
        info.error = error ? error->message : "Could not read manifest.json";
        g_clear_error(&error);
        return false;
    }
    info.manifest_json.assign(contents, length);

    JSCContext *context = jsc_context_new();
    JSCValue *root = jsc_value_new_from_json(context, contents);
    g_free(contents);

    if (!root || !jsc_value_is_object(root)) {
        info.error = "Invalid manifest.json: " + json_error(context);
        if (root)
            g_object_unref(root);
        g_object_unref(context);
        return false;
    }

    int version = json_int(root, "manifest_version");
    if (version != 2 && version != 3)
        info.error = "Expected manifest_version 2 or 3.";
    info.name = json_string(root, "name");
    info.version = json_string(root, "version");
    info.description = json_string(root, "description");
    info.permissions = json_string_array(root, "permissions");
    info.host_permissions = json_string_array(root, "host_permissions");

    JSCValue *options_ui = jsc_value_object_get_property(root, "options_ui");
    if (options_ui && jsc_value_is_object(options_ui))
        info.options_page = json_string(options_ui, "page");
    if (options_ui)
        g_object_unref(options_ui);
    if (info.options_page.empty())
        info.options_page = json_string(root, "options_page");

    parse_action_object(root, "action", info);
    parse_action_object(root, "browser_action", info);
    parse_action_object(root, "page_action", info);
    if (info.icon_path.empty()) {
        JSCValue *icons = jsc_value_object_get_property(root, "icons");
        info.icon_path = parse_icon_entry(icons);
        if (icons)
            g_object_unref(icons);
    }

    JSCValue *commands_obj = jsc_value_object_get_property(root, "commands");
    if (commands_obj && jsc_value_is_object(commands_obj)) {
        gchar **names = jsc_value_object_enumerate_properties(commands_obj);
        if (names) {
            for (gchar **cmd_name = names; *cmd_name; cmd_name++) {
                JSCValue *entry = jsc_value_object_get_property(commands_obj, *cmd_name);
                if (entry && jsc_value_is_object(entry)) {
                    ExtensionCommand cmd;
                    cmd.name = *cmd_name;
                    cmd.description = json_string(entry, "description");
                    JSCValue *sk = jsc_value_object_get_property(entry, "suggested_key");
                    if (sk && jsc_value_is_object(sk)) {
                        cmd.shortcut = json_string(sk, "linux");
                        if (cmd.shortcut.empty())
                            cmd.shortcut = json_string(sk, "default");
                    }
                    if (sk)
                        g_object_unref(sk);
                    info.commands.push_back(std::move(cmd));
                }
                if (entry)
                    g_object_unref(entry);
            }
            g_strfreev(names);
        }
    }
    if (commands_obj)
        g_object_unref(commands_obj);

    JSCValue *dnr_obj = jsc_value_object_get_property(root, "declarative_net_request");
    if (dnr_obj && jsc_value_is_object(dnr_obj)) {
        JSCValue *resources = jsc_value_object_get_property(dnr_obj, "rule_resources");
        if (resources && jsc_value_is_array(resources)) {
            JSCValue *len_val = jsc_value_object_get_property(resources, "length");
            int len = len_val ? jsc_value_to_int32(len_val) : 0;
            if (len_val)
                g_object_unref(len_val);
            for (int i = 0; i < len; i++) {
                JSCValue *entry = jsc_value_object_get_property_at_index(resources, (guint)i);
                if (entry && jsc_value_is_object(entry)) {
                    DnrRulesetSpec spec;
                    spec.id = json_string(entry, "id");
                    spec.enabled = json_bool(entry, "enabled");
                    spec.path = json_string(entry, "path");
                    if (!spec.id.empty() && !spec.path.empty())
                        dnr_rulesets.push_back(std::move(spec));
                }
                if (entry)
                    g_object_unref(entry);
            }
        }
        if (resources)
            g_object_unref(resources);
    }
    if (dnr_obj)
        g_object_unref(dnr_obj);

    JSCValue *background = jsc_value_object_get_property(root, "background");
    if (background && jsc_value_is_object(background)) {
        info.background_scripts = json_string_array(background, "scripts");
        info.background_page = json_string(background, "page");
        if (info.background_scripts.empty()) {
            std::string worker = json_string(background, "service_worker");
            if (!worker.empty()) {
                info.worker = true;
                info.background_scripts.push_back(worker);
                if (json_string(background, "type") == "module")
                    info.error = "Module workers are unsupported. Bundle a classic script.";
            }
        }
    }
    if (background)
        g_object_unref(background);

    JSCValue *content_scripts = jsc_value_object_get_property(root, "content_scripts");
    if (content_scripts && jsc_value_is_array(content_scripts)) {
        JSCValue *length_value = jsc_value_object_get_property(content_scripts, "length");
        int count = length_value ? jsc_value_to_int32(length_value) : 0;
        if (length_value)
            g_object_unref(length_value);

        for (int i = 0; i < count; i++) {
            JSCValue *entry = jsc_value_object_get_property_at_index(content_scripts, (guint)i);
            if (!entry || !jsc_value_is_object(entry)) {
                if (entry)
                    g_object_unref(entry);
                continue;
            }

            ContentScriptSpec spec;
            spec.matches = json_string_array(entry, "matches");
            spec.js = json_string_array(entry, "js");
            spec.css = json_string_array(entry, "css");
            spec.run_at = json_string(entry, "run_at");
            spec.all_frames = json_bool(entry, "all_frames");
            g_object_unref(entry);

            info.script_count += (int)spec.js.size();
            info.style_count += (int)spec.css.size();
            if (spec.js.empty() && spec.css.empty()) info.error = "Content scripts require js or css files.";
            else scripts.push_back(spec);
        }
    }
    if (content_scripts)
        g_object_unref(content_scripts);

    g_object_unref(root);
    g_object_unref(context);

    if (info.name.empty() || !g_regex_match_simple("^[0-9]+(\\.[0-9]+){0,3}$", info.version.c_str(),
                                                  G_REGEX_DEFAULT, G_REGEX_MATCH_DEFAULT))
        info.error = "A name and numeric version (example 1.0) are required.";
    g_autofree gchar *base = g_path_get_dirname(manifest_path);
    auto check = [&](const std::string &file) {
        std::string path;
        if (!resolve_extension_file(base, file, path) || !g_file_test(path.c_str(), G_FILE_TEST_IS_REGULAR))
            info.error = "Missing or invalid extension file: " + file;
    };
    if (!info.background_page.empty() && !info.background_scripts.empty())
        info.error = "Use one background entry point.";
    for (auto &file : info.background_scripts) check(file);
    for (auto &file : {info.background_page, info.options_page, info.popup_page})
        if (!file.empty()) check(file);
    for (auto &rule : dnr_rulesets) check(rule.path);
    for (auto &permission : info.permissions)
        if (permission == "<all_urls>" || permission.find("://") != std::string::npos)
            info.host_permissions.push_back(permission);
    info.sites = info.host_permissions;
    for (auto &spec : scripts) {
        if (spec.matches.empty()) info.error = "Missing content_scripts.matches.";
        for (auto &match : spec.matches)
            if (match != "<all_urls>" && !g_regex_match_simple("^((https?|[*])://[^/]+/|file:///)", match.c_str(),
                                                               G_REGEX_DEFAULT, G_REGEX_MATCH_DEFAULT))
                info.error = "Unsupported content match: " + match;
        for (auto &file : spec.js) check(file);
        for (auto &file : spec.css) check(file);
        for (auto &match : spec.matches)
            if (std::find(info.sites.begin(), info.sites.end(), match) == info.sites.end())
                info.sites.push_back(match);
    }
    return info.error.empty();
}

// ---------------------------------------------------------------------------
// Paths and files

std::string sanitize_identifier(const gchar *raw) {
    std::string result;
    for (const gchar *p = raw; p && *p; p++) {
        guchar c = (guchar)*p;
        if (g_ascii_isalnum(c) || c == '-' || c == '_' || c == '.') {
            result.push_back((char)g_ascii_tolower(c));
        } else if (!result.empty() && result.back() != '-') {
            result.push_back('-');
        }
    }
    while (!result.empty() && (result.back() == '-' || result.back() == '.'))
        result.pop_back();
    return result;
}

bool valid_identifier(const std::string &id) {
    if (id.empty() || id == "." || id == "..")
        return false;
    for (unsigned char c : id) {
        if (!(g_ascii_isalnum(c) || c == '-' || c == '_' || c == '.'))
            return false;
    }
    return true;
}

gchar *extension_path(const std::string &id) {
    return g_build_filename(extensions_directory(), id.c_str(), nullptr);
}

std::string world_name_for(const std::string &id) {
    return "kite_ext_" + id;
}

std::string handler_name_for(const std::string &id) {
    g_autofree gchar *digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, id.c_str(), -1);
    return std::string("kiteExt_") + digest;
}

bool resolve_extension_file(const std::string &base, const std::string &relative, std::string &result) {
    if (relative.empty() || g_path_is_absolute(relative.c_str()))
        return false;

    gchar *base_canonical = g_canonicalize_filename(base.c_str(), nullptr);
    gchar *joined = g_build_filename(base.c_str(), relative.c_str(), nullptr);
    gchar *canonical = g_canonicalize_filename(joined, nullptr);

    std::string prefix = base_canonical;
    if (!prefix.empty() && prefix.back() != G_DIR_SEPARATOR)
        prefix.push_back(G_DIR_SEPARATOR);

    bool inside = g_str_has_prefix(canonical, prefix.c_str());
    if (inside)
        result = canonical;

    g_free(base_canonical);
    g_free(joined);
    g_free(canonical);
    return inside;
}

bool read_text_file(const std::string &path, std::string &contents) {
    gchar *text = nullptr;
    gsize length = 0;
    GError *error = nullptr;
    if (!g_file_get_contents(path.c_str(), &text, &length, &error)) {
        g_clear_error(&error);
        return false;
    }
    contents.assign(text, length);
    g_free(text);
    return true;
}

std::string storage_file_path(const std::string &id) {
    gchar *name = g_strdup_printf("%s.json", id.c_str());
    gchar *path = g_build_filename(profile_extension_storage_dir(), name, nullptr);
    std::string result = path;
    g_free(path);
    g_free(name);
    return result;
}

std::string dnr_dynamic_file_path(const std::string &id) {
    gchar *name = g_strdup_printf("%s.dnr.json", id.c_str());
    gchar *path = g_build_filename(profile_extension_storage_dir(), name, nullptr);
    std::string result = path;
    g_free(path);
    g_free(name);
    return result;
}

std::string dnr_rulesets_file_path(const std::string &id) {
    gchar *name = g_strdup_printf("%s.dnr-rulesets.json", id.c_str());
    gchar *path = g_build_filename(profile_extension_storage_dir(), name, nullptr);
    std::string result = path;
    g_free(path);
    g_free(name);
    return result;
}

std::string package_meta_file_path(const std::string &id) {
    return storage_file_path(id) + ".meta";
}

void load_extension_package_meta(const std::string &id, bool &verified, std::string &algorithm) {
    verified = false;
    algorithm.clear();
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_file(file, package_meta_file_path(id).c_str(), G_KEY_FILE_NONE, nullptr))
        return;
    verified = g_key_file_get_boolean(file, "package", "verified", nullptr) != FALSE;
    if (verified) {
        g_autofree gchar *alg = g_key_file_get_string(file, "package", "algorithm", nullptr);
        algorithm = alg ? alg : "";
    }
}

void save_extension_package_meta(const std::string &id, bool verified, const std::string &algorithm) {
    std::string path = package_meta_file_path(id);
    if (!verified) {
        g_remove(path.c_str());
        return;
    }
    g_mkdir_with_parents(profile_extension_storage_dir(), 0700);
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_key_file_set_string(file, "package", "source", "crx3");
    g_key_file_set_boolean(file, "package", "verified", TRUE);
    if (!algorithm.empty())
        g_key_file_set_string(file, "package", "algorithm", algorithm.c_str());
    if (g_key_file_save_to_file(file, path.c_str(), nullptr))
        g_chmod(path.c_str(), 0600);
}

// ---------------------------------------------------------------------------
// Manifest content script matching

void append_allowed_patterns(const std::vector<std::string> &matches, std::vector<std::string> &allow,
                             bool &allow_file) {
    for (const auto &pattern : matches) {
        if (pattern == "<all_urls>") {
            allow.push_back("http://*/*");
            allow.push_back("https://*/*");
        } else if (pattern.rfind("*://", 0) == 0) {
            std::string rest = pattern.substr(4);
            allow.push_back("http://" + rest);
            allow.push_back("https://" + rest);
        } else if (pattern.rfind("http://", 0) == 0 || pattern.rfind("https://", 0) == 0) {
            allow.push_back(pattern);
        } else if (pattern.rfind("file://", 0) == 0) {
            allow.push_back(pattern);
            allow_file = true;
        }
    }
}

std::vector<const gchar *> cstr_list(const std::vector<std::string> &values) {
    std::vector<const gchar *> list;
    list.reserve(values.size() + 1);
    for (const auto &value : values)
        list.push_back(value.c_str());
    list.push_back(nullptr);
    return list;
}

// ---------------------------------------------------------------------------
// chrome.* shim

std::string replace_token(std::string source, const std::string &token, const std::string &value) {
    size_t position = 0;
    while ((position = source.find(token, position)) != std::string::npos) {
        source.replace(position, token.size(), value);
        position += value.size();
    }
    return source;
}

const char *CHROME_SHIM = R"JS(
(function () {
  if (globalThis.__kiteExtensionShim) return;
  globalThis.__kiteExtensionShim = true;

  var EXT_ID = "__KITE_EXT_ID__";
  var HANDLER_NAME = "__KITE_HANDLER__";
  var token = "__TOKEN__";
  var CONTEXT = "__KITE_CONTEXT__";
  var MANIFEST = __KITE_MANIFEST__;
  var PERMISSIONS = __KITE_PERMISSIONS__;
  var origins = __ORIGINS__;
  var runtimeListeners = [];
  var installedListeners = [];
  var startupListeners = [];
  var commandListeners = [];

  function handler() {
    return globalThis.webkit && globalThis.webkit.messageHandlers && globalThis.webkit.messageHandlers[HANDLER_NAME];
  }

  function post(payload) {
    var channel = handler();
    if (!channel) return Promise.reject(new Error("Kite extension API bridge is unavailable"));
    payload.token = token;
    payload.extensionId = EXT_ID;
    payload.context = CONTEXT;
    return Promise.resolve(channel.postMessage(payload));
  }

  function call(type, data) {
    return post(Object.assign({type: type}, data || {})).then(function (reply) {
      if (typeof reply === "string") {
        try { reply = JSON.parse(reply); } catch (e) {}
      }
      if (!reply) throw new Error("The extension API returned no response.");
      if (reply.ok === false) throw new Error(reply.error || "Extension API request failed.");
      return reply.value;
    });
  }

  function withCallback(promise, callback) {
    if (typeof callback === "function") {
      promise.then(function (value) {
        chrome.runtime.lastError = undefined;
        callback(value);
      }, function (error) {
        chrome.runtime.lastError = {message: error && error.message ? error.message : String(error)};
        callback(undefined);
      });
      return undefined;
    }
    return promise;
  }

  function normalizeKeys(keys) {
    if (keys === null || keys === undefined) return null;
    if (typeof keys === "string") return [keys];
    if (Array.isArray(keys)) return keys;
    if (typeof keys === "object") return Object.keys(keys);
    return null;
  }

  function eventObject(listeners) {
    return {
      addListener: function (fn) {
        if (typeof fn === "function" && listeners.indexOf(fn) < 0) listeners.push(fn);
      },
      removeListener: function (fn) {
        var index = listeners.indexOf(fn);
        if (index >= 0) listeners.splice(index, 1);
      },
      hasListener: function (fn) { return listeners.indexOf(fn) >= 0; }
    };
  }

  var chrome = globalThis.chrome || {};
  globalThis.chrome = chrome;
  chrome.runtime = chrome.runtime || {};
  chrome.runtime.id = EXT_ID;
  chrome.runtime.lastError = undefined;
  chrome.runtime.getURL = function (path) {
    return "kite-ext://" + EXT_ID + "/" + String(path || "").replace(/^\/+/, "");
  };
  chrome.runtime.getManifest = function () { return MANIFEST; };
  chrome.runtime.sendMessage = function (message, callback) {
    if (typeof message === "string") {
      chrome.runtime.lastError = {message: "Could not establish connection. Receiving end does not exist."};
      if (typeof callback === "function") callback(undefined);
      return Promise.resolve(undefined);
    }
    var promise = call("runtime.sendMessage", {message: message}).catch(function (error) {
      chrome.runtime.lastError = {message: error && error.message ? error.message : "Could not establish connection."};
      return undefined;
    });
    return withCallback(promise, callback);
  };
  chrome.runtime.onMessage = eventObject(runtimeListeners);
  chrome.runtime.onInstalled = eventObject(installedListeners);
  chrome.runtime.onStartup = eventObject(startupListeners);
  chrome.runtime.openOptionsPage = function (callback) {
    return withCallback(call("runtime.openOptionsPage", {}), callback);
  };

  function storageArea(session) {
    return {
      get: function (keys, callback) {
        return withCallback(call("storage.get", {session: !!session, keys: normalizeKeys(keys)}), callback);
      },
      set: function (items, callback) {
        return withCallback(call("storage.set", {session: !!session, items: items || {}}), callback);
      },
      remove: function (keys, callback) {
        return withCallback(call("storage.remove", {session: !!session, keys: normalizeKeys(keys)}), callback);
      },
      clear: function (callback) {
        return withCallback(call("storage.clear", {session: !!session}), callback);
      }
    };
  }
  chrome.storage = chrome.storage || {};
  chrome.storage.QUOTA_BYTES = __KITE_QUOTA_BYTES__;
  chrome.storage.local = storageArea();
  chrome.storage.session = storageArea(true);
  // Kite's folder sync handles cross-device data; extension sync storage uses
  // the same local store.
  chrome.storage.sync = storageArea();

  chrome.tabs = {
    query: function (info, callback) {
      return withCallback(call("tabs.query", {query: info || {}}), callback);
    },
    get: function (id, callback) {
      return withCallback(call("tabs.get", {id: id}), callback);
    },
    create: function (properties, callback) {
      return withCallback(call("tabs.create", {properties: properties || {}}), callback);
    },
    update: function (id, properties, callback) {
      return withCallback(call("tabs.update", {id: id, properties: properties || {}}), callback);
    },
    remove: function (ids, callback) {
      var list = Array.isArray(ids) ? ids : [ids];
      return withCallback(call("tabs.remove", {ids: list}), callback);
    },
    sendMessage: function (tabId, message, options, callback) {
      if (typeof options === "function") {
        callback = options;
        options = undefined;
      }
      var promise = call("tabs.sendMessage", {tabId: tabId, message: message}).catch(function (error) {
        chrome.runtime.lastError = {message: error && error.message ? error.message : "Could not establish connection."};
        return undefined;
      });
      return withCallback(promise, callback);
    }
  };

  chrome.notifications = {
    create: function (idOrOptions, maybeOptions, maybeCallback) {
      var id = "";
      var options = {};
      var callback = null;
      if (typeof idOrOptions === "string") {
        id = idOrOptions;
        options = maybeOptions || {};
        callback = typeof maybeCallback === "function" ? maybeCallback : null;
      } else {
        options = idOrOptions || {};
        callback = typeof maybeOptions === "function" ? maybeOptions : null;
      }
      return withCallback(call("notifications.create", {
        id: id,
        title: options.title || "",
        message: options.message || "",
        buttons: (options.buttons || []).map(b => b.title),
        iconUrl: options.iconUrl || ""
      }), callback);
    }
  };

  const events = {};
  function event(name) {
    events[name] = [];
    return eventObject(events[name]);
  }
  for (const name of ["onCreated","onActivated","onUpdated","onRemoved"])
    chrome.tabs[name] = event("tabs." + name);
  chrome.webNavigation = {};
  for (const name of ["onBeforeNavigate","onCommitted","onCompleted"])
    chrome.webNavigation[name] = event("webNavigation." + name);
  chrome.notifications.onButtonClicked = event("notifications.onButtonClicked");
  chrome.alarms = {onAlarm: event("alarms.onAlarm"),
    create(name, options, cb) {
      if (typeof name !== "string") { cb = options; options = name; name = ""; }
      return withCallback(call("alarms.create", {name, options}), cb);
    }
  };
  for (const op of ["get","getAll","clear","clearAll"])
    chrome.alarms[op] = (name, cb) => withCallback(call("alarms."+op,
      {name: typeof name === "string" ? name : ""}), typeof name === "function" ? name : cb);
  chrome.contextMenus = {
    onClicked: event("contextMenus.onClicked"),
    create(options, cb) {
      const id = String(options.id ?? Math.random());
      withCallback(call("menus.create", {id,title:options.title}), cb);
      return id;
    },
    remove: (id, cb) => withCallback(call("menus.remove", {id:String(id)}), cb),
    removeAll: cb => withCallback(call("menus.removeAll"), cb)
  };
  chrome.management = {getSelf: cb => withCallback(call("management.getSelf"), cb),
                        getAll: cb => withCallback(call("management.getAll"), cb)};
  chrome.scripting = {
    executeScript(options, cb) {
      const {target, files, func, args = []} = options;
      return withCallback(call("scripting.executeScript", {target, files,
        code: func ? "(" + func.toString() + ")(..." + JSON.stringify(args) + ")" : ""}), cb);
    }
  };
  const messages = __MESSAGES__;
  chrome.i18n = {
    getUILanguage: () => navigator.language,
    getMessage(name, args = []) {
      if (name === "@@extension_id") return EXT_ID;
      if (name === "@@ui_locale") return navigator.language.replace("-", "_");
      const entry = messages[name];
      if (!entry) return "";
      if (!Array.isArray(args)) args = [args];
      return entry.message.replace(/\$(\w+)\$/g, (_, key) => entry.placeholders?.[key]?.content || "")
                          .replace(/\$([1-9])/g, (_, i) => args[i-1] ?? "");
    }
  };
  function permissionSet() {
    var set = {};
    PERMISSIONS.forEach(function (permission) { set[permission] = true; });
    return set;
  }

  chrome.permissions = {
    getAll: function (callback) {
      var all = {permissions: PERMISSIONS.slice(), origins: origins.slice()};
      if (typeof callback === "function") { callback(all); return undefined; }
      return Promise.resolve(all);
    },
    contains: function (request, callback) {
      var declared = permissionSet();
      var wanted = (request && request.permissions) || [];
      var ok = wanted.every(permission => !!declared[permission]) &&
               (request?.origins || []).every(origin => origins.includes(origin));
      if (typeof callback === "function") { callback(ok); return undefined; }
      return Promise.resolve(ok);
    },
    request: function (request, callback) {
      var declared = permissionSet();
      var wanted = (request && request.permissions) || [];
      var ok = wanted.every(permission => !!declared[permission]) &&
               (request?.origins || []).every(origin => origins.includes(origin));
      if (typeof callback === "function") { callback(ok); return undefined; }
      return Promise.resolve(ok);
    },
    remove: function (request, callback) {
      if (typeof callback === "function") { callback(false); return undefined; }
      return Promise.resolve(false);
    }
  };

  chrome.declarativeNetRequest = {
    MAX_NUMBER_OF_DYNAMIC_RULES: 5000,
    ResourceType: {
      MAIN_FRAME: "main_frame",
      SUB_FRAME: "sub_frame",
      STYLESHEET: "stylesheet",
      SCRIPT: "script",
      IMAGE: "image",
      FONT: "font",
      OBJECT: "object",
      XMLHTTPREQUEST: "xmlhttprequest",
      PING: "ping",
      CSP_REPORT: "csp_report",
      MEDIA: "media",
      WEBSOCKET: "websocket",
      OTHER: "other"
    },
    RuleActionType: {
      BLOCK: "block",
      REDIRECT: "redirect",
      ALLOW: "allow",
      UPGRADE_SCHEME: "upgradeScheme",
      MODIFY_HEADERS: "modifyHeaders",
      ALLOW_ALL_REQUESTS: "allowAllRequests"
    },
    updateDynamicRules: function (options, callback) {
      return withCallback(call("declarativeNetRequest.updateDynamicRules", {options: options || {}}), callback);
    },
    getDynamicRules: function (callback) {
      return withCallback(call("declarativeNetRequest.getDynamicRules", {}), callback);
    },
    updateEnabledRulesets: function (options, callback) {
      return withCallback(call("declarativeNetRequest.updateEnabledRulesets", {options: options || {}}), callback);
    },
    getEnabledRulesets: function (callback) {
      return withCallback(call("declarativeNetRequest.getEnabledRulesets", {}), callback);
    }
  };

  chrome.commands = {
    onCommand: eventObject(commandListeners),
    getAll: function (callback) {
      return withCallback(call("commands.getAll", {}), callback);
    }
  };

  var actionApi = {
    setTitle: function (details, callback) {
      return withCallback(call("action.setTitle", {details: details || {}}), callback);
    },
    setBadgeText: function (details, callback) {
      return withCallback(call("action.setBadgeText", {details: details || {}}), callback);
    },
    openPopup: function (callback) {
      return withCallback(call("action.openPopup", {}), callback);
    }
  };
  chrome.action = actionApi;
  chrome.browserAction = actionApi;

  function respondNoReceiver(requestId) {
    var channel = handler();
    if (!channel) return;
    try {
      channel.postMessage({
        type: "runtime.response",
        extensionId: EXT_ID, token: token,
        requestId: requestId,
        response: JSON.stringify({__kiteNoReceiver: true})
      }).catch(function () {});
    } catch (e) {}
  }

  function dispatchRuntimeMessage(requestId, message, sender) {
    var responded = false;
    var waiting = 0;

    function sendResponse(value) {
      if (responded) return;
      responded = true;
      var text;
      try { text = JSON.stringify(value === undefined ? null : value); } catch (e) { text = "null"; }
      var channel = handler();
      if (!channel) return;
      try {
        channel.postMessage({
          type: "runtime.response",
          extensionId: EXT_ID, token: token,
          requestId: requestId,
          response: text
        }).catch(function () {});
      } catch (e) {}
    }

    var listeners = runtimeListeners.slice();
    if (!listeners.length) {
      respondNoReceiver(requestId);
      return;
    }

    for (var i = 0; i < listeners.length; i++) {
      if (responded) break;
      try {
        var result = listeners[i](message, sender || {}, sendResponse);
        if (result && typeof result.then === "function") {
          waiting++;
          result.then(sendResponse, function () {});
        } else if (result === true) {
          waiting++;
        }
      } catch (e) {}
    }
    if (!responded && waiting === 0) sendResponse(undefined);
  }

  function emitEvent(listeners, payload) {
    var copy = listeners.slice();
    for (var i = 0; i < copy.length; i++) {
      try { copy[i](payload); } catch (e) {}
    }
  }

  globalThis.kiteExtDispatchMessage = function (requestId, message, sender) {
    dispatchRuntimeMessage(requestId, message, sender);
  };
  globalThis.kiteExtEmitEvent = function (name, payload) {
    if (events[name]) {
      for (const fn of events[name].slice()) {
        try { fn(...payload); } catch (e) { console.error(e); }
      }
    } else if (name === "runtime.onInstalled") emitEvent(installedListeners, payload);
    else if (name === "runtime.onStartup") emitEvent(startupListeners, payload);
    else if (name === "commands.onCommand") emitEvent(commandListeners, payload);
  };
})();
)JS";

std::string build_shim(const ExtensionInfo &info, const char *context_name) {
    std::string permissions = "[";
    for (size_t i = 0; i < info.permissions.size(); i++) {
        if (i)
            permissions += ",";
        permissions += js_string(info.permissions[i]);
    }
    permissions += "]";

    std::string source = CHROME_SHIM;
    g_autoptr(JSCContext) context = jsc_context_new();
    g_autoptr(JSCValue) manifest = jsc_value_new_from_json(context, info.manifest_json.c_str());
    std::string locale = json_string(manifest, "default_locale");
    std::string messages, path;
    if (!locale.empty() && resolve_extension_file(info.path, "_locales/" + locale + "/messages.json", path)
        && read_text_file(path, messages)) {
        g_autoptr(JSCValue) catalog = jsc_value_new_from_json(context, messages.c_str());
        messages = catalog ? value_to_json(catalog) : "{}";
    }
    source = replace_token(source, "__MESSAGES__", messages.empty() ? "{}" : messages);
    source = replace_token(source, "__KITE_QUOTA_BYTES__", std::to_string(storage_quota_bytes));
    source = replace_token(source, "__KITE_EXT_ID__", info.id);
    source = replace_token(source, "__KITE_HANDLER__", handler_name_for(info.id));
    source = replace_token(source, "__KITE_CONTEXT__", context_name);
    std::string origins = "[";
    for (auto &site : info.host_permissions) {
        if (std::find(info.withheld.begin(), info.withheld.end(), site) != info.withheld.end()) continue;
        if (origins.size() > 1) origins += ",";
        origins += js_string(site);
    }
    source = replace_token(source, "__ORIGINS__", origins + "]");
    source = replace_token(source, "__TOKEN__", info.token);
    source = replace_token(source, "__KITE_MANIFEST__", info.manifest_json.empty() ? "{}" : info.manifest_json);
    source = replace_token(source, "__KITE_PERMISSIONS__", permissions);
    return source;
}

// ---------------------------------------------------------------------------
// API helpers

const ExtensionInfo *find_extension(const std::string &id) {
    for (const auto &info : loaded_extensions) {
        if (info.id == id)
            return &info;
    }
    return nullptr;
}

ExtensionInfo *find_extension_mutable(const std::string &id) {
    for (auto &info : loaded_extensions) {
        if (info.id == id)
            return &info;
    }
    return nullptr;
}

bool has_permission(const ExtensionInfo &info, const char *permission) {
    return std::find(info.permissions.begin(), info.permissions.end(), permission) != info.permissions.end();
}

bool has_dnr_permission(const ExtensionInfo &info) {
    return has_permission(info, "declarativeNetRequest") ||
           has_permission(info, "declarativeNetRequestWithHostAccess");
}

void reply_json(WebKitScriptMessageReply *reply, JSCContext *context, const std::string &json) {
    if (!reply || !context)
        return;
    JSCValue *value = jsc_value_new_string(context, json.c_str());
    webkit_script_message_reply_return_value(reply, value);
    g_object_unref(value);
}

gboolean respond_error(WebKitScriptMessageReply *reply, JSCContext *context, const std::string &message) {
    reply_json(reply, context, error_reply(message));
    return TRUE;
}

std::string new_request_id() {
    return "kite-" + std::to_string(++request_counter) + "-" + std::to_string(g_get_monotonic_time());
}

void pending_reply_free(gpointer data) {
    PendingReply *pending = (PendingReply *)data;
    if (!pending)
        return;
    if (pending->timeout_id) {
        g_source_remove(pending->timeout_id);
        pending->timeout_id = 0;
    }
    if (pending->reply)
        webkit_script_message_reply_unref(pending->reply);
    if (pending->context)
        g_object_unref(pending->context);
    g_free(pending);
}

void complete_pending(const std::string &request_id, const std::string &payload) {
    if (!pending_replies)
        return;
    PendingReply *pending = (PendingReply *)g_hash_table_lookup(pending_replies, request_id.c_str());
    if (!pending)
        return;
    g_hash_table_steal(pending_replies, request_id.c_str());
    if (pending->timeout_id) {
        g_source_remove(pending->timeout_id);
        pending->timeout_id = 0;
    }
    reply_json(pending->reply, pending->context, payload);
    pending_reply_free(pending);
}

gboolean on_pending_timeout(gpointer user_data) {
    std::string request_id = (const gchar *)user_data;
    g_free(user_data);
    complete_pending(request_id,
                     error_reply("The extension did not respond in time. Check its background page."));
    return G_SOURCE_REMOVE;
}

PendingReply *track_pending(WebKitScriptMessageReply *reply, JSCContext *context, const std::string &extension_id,
                            const std::string &request_id) {
    if (!pending_replies)
        pending_replies = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, pending_reply_free);
    PendingReply *pending = g_new0(PendingReply, 1);
    pending->reply = webkit_script_message_reply_ref(reply);
    pending->context = (JSCContext *)g_object_ref(context);
    pending->extension_id = extension_id;
    pending->timeout_id = g_timeout_add_seconds(8, on_pending_timeout, g_strdup(request_id.c_str()));
    g_hash_table_insert(pending_replies, g_strdup(request_id.c_str()), pending);
    return pending;
}

std::string sender_json(const std::string &extension_id, const std::string &url) {
    return "{\"id\":" + js_string(extension_id) + ",\"url\":" + js_string(url) + "}";
}

std::string dispatch_script(const std::string &request_id, const std::string &message_json,
                            const std::string &sender) {
    return "if (window.kiteExtDispatchMessage) { try { window.kiteExtDispatchMessage(" + js_string(request_id) +
           "," + (message_json.empty() ? "null" : message_json) + "," + sender + "); } catch (e) {} }";
}

void evaluate_in_world(WebKitWebView *web_view, const std::string &script, const std::string &world) {
    if (!web_view || !webkit_web_view_get_context(web_view))
        return;
    webkit_web_view_evaluate_javascript(web_view, script.c_str(), (gssize)script.size(),
                                        world.empty() ? nullptr : world.c_str(), "kite-ext://api", nullptr, nullptr,
                                        nullptr);
}

BackgroundHost *find_background_host(const std::string &id) {
    for (auto *host : background_hosts) {
        if (host->extension_id == id)
            return host;
    }
    return nullptr;
}

void flush_background_queue(BackgroundHost *host) {
    if (!host)
        return;
    std::vector<DispatchRequest> queued;
    queued.swap(host->queued);
    for (const auto &request : queued)
        evaluate_in_world(host->web_view,
                          dispatch_script(request.request_id, request.message_json, request.sender_json), "");
    std::vector<std::pair<std::string, std::string>> events;
    events.swap(host->queued_events);
    for (const auto &ev : events) {
        std::string script = "if (window.kiteExtEmitEvent) { try { window.kiteExtEmitEvent(" +
                             js_string(ev.first) + "," + ev.second + "); } catch (e) {} }";
        evaluate_in_world(host->web_view, script, "");
    }
}

void emit_event_to_background(const std::string &extension_id, const std::string &event_name,
                              const std::string &payload_json) {
    BackgroundHost *host = find_background_host(extension_id);
    if (!host)
        return;
    if (!host->loaded) {
        host->queued_events.emplace_back(event_name, payload_json);
        return;
    }
    std::string script = "if (window.kiteExtEmitEvent) { try { window.kiteExtEmitEvent(" + js_string(event_name) +
                         "," + payload_json + "); } catch (e) {} }";
    evaluate_in_world(host->web_view, script, "");
}

bool dispatch_to_background(const ExtensionInfo &info, const std::string &request_id,
                            const std::string &message_json, const std::string &sender) {
    BackgroundHost *host = find_background_host(info.id);
    if (!host) {
        complete_pending(request_id, error_reply("Could not establish connection. The extension has no background page."));
        return false;
    }
    if (!host->loaded) {
        host->queued.push_back({request_id, message_json, sender});
        return true;
    }
    evaluate_in_world(host->web_view, dispatch_script(request_id, message_json, sender), "");
    return true;
}

bool dispatch_to_tab(const ExtensionInfo &info, int tab_id, const std::string &request_id,
                     const std::string &message_json, const std::string &sender) {
    WebKitWebView *web_view = tab_webview_for_id(tab_id);
    if (!web_view || (webview_is_incognito(web_view) && !info.incognito)) {
        complete_pending(request_id, error_reply("No tab with the requested id exists."));
        return false;
    }
    if (info.script_count == 0) {
        complete_pending(request_id,
                         error_reply("Could not establish connection. The extension has no content scripts."));
        return false;
    }
    evaluate_in_world(web_view, dispatch_script(request_id, message_json, sender), world_name_for(info.id));
    return true;
}

// ---------------------------------------------------------------------------
// Storage

JSCValue *new_object(JSCContext *context) {
    return jsc_value_new_from_json(context, "{}");
}

JSCValue *load_storage(JSCContext *context, const std::string &id) {
    std::string path = storage_file_path(id);
    gchar *contents = nullptr;
    if (g_file_get_contents(path.c_str(), &contents, nullptr, nullptr)) {
        JSCValue *value = jsc_value_new_from_json(context, contents);
        g_free(contents);
        if (value && jsc_value_is_object(value))
            return value;
        if (value)
            g_object_unref(value);
    }
    return new_object(context);
}

std::string save_storage(const std::string &id, JSCValue *value) {
    g_autofree gchar *json = jsc_value_to_json(value, 0);
    if (!json)
        return error_reply("Could not serialize extension storage.");
    size_t bytes = std::strlen(json);
    if (bytes > storage_quota_bytes)
        return error_reply("Extension storage quota exceeded (5 MB)");
    std::string path = storage_file_path(id);
    if (!g_file_set_contents(path.c_str(), json, bytes, nullptr))
        return error_reply("Could not save extension storage.");
    g_chmod(path.c_str(), 0600);
    return ok_reply("null");
}

void copy_keys(JSCValue *destination, JSCValue *source, const std::vector<std::string> &keys) {
    for (const auto &key : keys) {
        if (!jsc_value_object_has_property(source, key.c_str()))
            continue;
        JSCValue *value = jsc_value_object_get_property(source, key.c_str());
        if (value) {
            jsc_value_object_set_property(destination, key.c_str(), value);
            g_object_unref(value);
        }
    }
}

std::vector<std::string> requested_keys(JSCValue *keys) {
    std::vector<std::string> result;
    if (!keys || jsc_value_is_null(keys) || jsc_value_is_undefined(keys))
        return result;
    if (jsc_value_is_string(keys)) {
        gchar *text = jsc_value_to_string(keys);
        if (text && *text)
            result.push_back(text);
        g_free(text);
    } else if (jsc_value_is_array(keys)) {
        JSCValue *length_value = jsc_value_object_get_property(keys, "length");
        int length = length_value ? jsc_value_to_int32(length_value) : 0;
        if (length_value)
            g_object_unref(length_value);
        for (int i = 0; i < length; i++) {
            JSCValue *item = jsc_value_object_get_property_at_index(keys, (guint)i);
            if (item && jsc_value_is_string(item)) {
                gchar *text = jsc_value_to_string(item);
                if (text && *text)
                    result.push_back(text);
                g_free(text);
            }
            if (item)
                g_object_unref(item);
        }
    }
    return result;
}

std::string handle_storage(const ExtensionInfo &info, const std::string &type, JSCValue *payload,
                           JSCContext *context) {
    if (!has_permission(info, "storage"))
        return error_reply("The \"storage\" permission is required.");

    bool session = json_bool(payload, "session");
    g_autoptr(JSCValue) root = session ? jsc_value_new_from_json(context, session_storage.count(info.id)
        ? session_storage.at(info.id).c_str() : "{}") : load_storage(context, info.id);
    g_autoptr(JSCValue) keys = jsc_value_object_get_property(payload, "keys");


    if (type == "storage.get") {
        JSCValue *result = new_object(context);
        if (!keys || jsc_value_is_null(keys) || jsc_value_is_undefined(keys)) {
            gchar **names = jsc_value_object_enumerate_properties(root);
            if (names) {
                for (gchar **name = names; *name; name++)
                    copy_keys(result, root, {*name});
                g_strfreev(names);
            }
        } else {
            copy_keys(result, root, requested_keys(keys));
        }
        std::string json = value_to_json(result);
        g_object_unref(result);
        return ok_reply(json);
    } else if (type == "storage.set") {
        JSCValue *items = jsc_value_object_get_property(payload, "items");
        if (items && jsc_value_is_object(items)) {
            gchar **names = jsc_value_object_enumerate_properties(items);
            if (names) {
                for (gchar **name = names; *name; name++) {
                    JSCValue *value = jsc_value_object_get_property(items, *name);
                    if (value) {
                        jsc_value_object_set_property(root, *name, value);
                        g_object_unref(value);
                    }
                }
                g_strfreev(names);
            }
        }
        if (items)
            g_object_unref(items);
    } else if (type == "storage.remove") {
        for (const auto &key : requested_keys(keys))
            jsc_value_object_delete_property(root, key.c_str());
    } else if (type == "storage.clear") {
        g_clear_object(&root);
        root = new_object(context);
    } else {
        return error_reply("Unknown storage operation.");
    }
    if (session) {
        auto json = value_to_json(root);
        if (json.size() > storage_quota_bytes) return error_reply("Session storage quota exceeded.");
        session_storage[info.id] = std::move(json);
        return ok_reply("null");
    }
    return save_storage(info.id, root);
}

// ---------------------------------------------------------------------------
// Tabs

std::string tab_to_json(const KiteTabInfo &tab) {
    std::string json = "{";
    json += "\"id\":" + std::to_string(tab.id);
    json += ",\"index\":" + std::to_string(tab.index);
    json += ",\"windowId\":1";
    json += ",\"active\":";
    json += tab.active ? "true" : "false";
    json += ",\"highlighted\":";
    json += tab.active ? "true" : "false";
    json += ",\"pinned\":false,\"incognito\":";
    json += tab.incognito ? "true" : "false";
    json += ",\"status\":\"complete\",\"url\":" + js_string(tab.url);
    json += ",\"title\":" + js_string(tab.title);
    json += "}";
    return json;
}

std::string tabs_array_json(const std::vector<KiteTabInfo> &tabs) {
    std::string json = "[";
    for (size_t i = 0; i < tabs.size(); i++) {
        if (i)
            json += ",";
        json += tab_to_json(tabs[i]);
    }
    json += "]";
    return json;
}

std::string handle_tabs(const ExtensionInfo &info, const std::string &type, JSCValue *payload,
                        JSCContext *context) {
    if (!has_permission(info, "tabs"))
        return error_reply("The \"tabs\" permission is required.");

    if (type == "tabs.query") {
        JSCValue *query = jsc_value_object_get_property(payload, "query");
        bool active_only = query && json_bool(query, "active");
        if (query)
            g_object_unref(query);

        std::vector<KiteTabInfo> filtered;
        for (const auto &tab : tabs_list()) {
            if (active_only && !tab.active)
                continue;
            if (tab.incognito && !info.incognito)
                continue;
            filtered.push_back(tab);
        }
        return ok_reply(tabs_array_json(filtered));
    }

    if (type == "tabs.get") {
        int id = json_int(payload, "id");
        for (const auto &tab : tabs_list()) {
            if (tab.id == id && (!tab.incognito || info.incognito))
                return ok_reply(tab_to_json(tab));
        }
        return error_reply("No tab with id " + std::to_string(id) + " exists.");
    }

    if (type == "tabs.create") {
        JSCValue *properties = jsc_value_object_get_property(payload, "properties");
        std::string url = properties ? json_string(properties, "url") : "";
        bool active = properties ? json_bool(properties, "active") : true;
        if (properties)
            g_object_unref(properties);
        if (url.empty())
            url = "about:blank";

        int previous_active_id = 0;
        for (const auto &tab : tabs_list()) {
            if (tab.active) {
                previous_active_id = tab.id;
                break;
            }
        }

        create_new_tab(url.c_str());
        WebKitWebView *view = get_active_webview();
        for (const auto &tab : tabs_list()) {
            if (view && tab.id == tab_id_for_webview(view)) {
                if (!active && previous_active_id > 0)
                    tab_activate_id(previous_active_id);
                return ok_reply(tab_to_json(tab));
            }
        }
        return ok_reply("null");
    }

    if (type == "tabs.update") {
        int id = json_int(payload, "id");
        JSCValue *properties = jsc_value_object_get_property(payload, "properties");
        std::string url = properties ? json_string(properties, "url") : "";
        bool active = properties ? json_bool(properties, "active") : false;
        if (properties)
            g_object_unref(properties);
        WebKitWebView *view = tab_webview_for_id(id);
        if (!view || (webview_is_incognito(view) && !info.incognito))
            return error_reply("No tab with id " + std::to_string(id) + " exists.");
        if (!url.empty())
            webkit_web_view_load_uri(view, url.c_str());
        if (active)
            tab_activate_id(id);
        for (const auto &tab : tabs_list()) {
            if (tab.id == id)
                return ok_reply(tab_to_json(tab));
        }
        return ok_reply("null");
    }

    if (type == "tabs.remove") {
        JSCValue *ids = jsc_value_object_get_property(payload, "ids");
        std::vector<int> values;
        if (ids && jsc_value_is_array(ids)) {
            JSCValue *length_value = jsc_value_object_get_property(ids, "length");
            int length = length_value ? jsc_value_to_int32(length_value) : 0;
            if (length_value)
                g_object_unref(length_value);
            for (int i = 0; i < length; i++) {
                JSCValue *item = jsc_value_object_get_property_at_index(ids, (guint)i);
                if (item && jsc_value_is_number(item))
                    values.push_back(jsc_value_to_int32(item));
                if (item)
                    g_object_unref(item);
            }
        } else if (ids && jsc_value_is_number(ids)) {
            values.push_back(jsc_value_to_int32(ids));
        }
        if (ids)
            g_object_unref(ids);
        for (int id : values) {
            WebKitWebView *view = tab_webview_for_id(id);
            if (view && (!webview_is_incognito(view) || info.incognito))
                tab_close_id(id);
        }
        return ok_reply("null");
    }

    return error_reply("Unknown tabs operation.");
}

// ---------------------------------------------------------------------------
// Notifications

std::string handle_notifications(const ExtensionInfo &info, const std::string &type, JSCValue *payload) {
    if (type != "notifications.create")
        return error_reply("Unknown notifications operation.");
    if (!has_permission(info, "notifications"))
        return error_reply("The \"notifications\" permission is required.");

    std::string id = json_string(payload, "id");
    if (id.empty())
        id = "kite-" + std::to_string(++request_counter);
    std::string title = json_string(payload, "title");
    std::string message = json_string(payload, "message");
    if (title.empty())
        title = info.name;
    if (title.empty())
        title = "Kite extension";
    if (message.size() > 2000)
        message.resize(2000);

    auto buttons = json_string_array(payload, "buttons");
    if (!buttons.empty()) {
        GtkWidget *dialog = gtk_message_dialog_new(nullptr, GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_INFO,
                                                  GTK_BUTTONS_CLOSE, "%s", title.c_str());
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", message.c_str());
        for (size_t i = 0; i < buttons.size() && i < 2; ++i)
            gtk_dialog_add_button(GTK_DIALOG(dialog), buttons[i].c_str(), i);
        g_signal_connect_data(dialog, "response", G_CALLBACK(+[](GtkDialog *dialog, gint index, gpointer data) {
            auto &key = *static_cast<ExtensionKey *>(data);
            if (index >= 0)
                emit_event_to_background(key.first, "notifications.onButtonClicked",
                                         "[" + js_string(key.second) + "," + std::to_string(index) + "]");
            gtk_widget_destroy(GTK_WIDGET(dialog));
        }), new ExtensionKey(info.id, id), [](gpointer data, GClosure *) { delete static_cast<ExtensionKey *>(data); },
        G_CONNECT_DEFAULT);
        gtk_widget_show_all(dialog);
        return ok_reply(js_string(id));
    }
    gchar *program = g_find_program_in_path("notify-send");
    if (program) {
        gchar *argv[] = {program, (gchar *)"--app-name=Kite", (gchar *)"--", (gchar *)title.c_str(),
                         (gchar *)message.c_str(), nullptr};
        GError *error = nullptr;
        g_spawn_async(nullptr, argv, nullptr, (GSpawnFlags)(G_SPAWN_SEARCH_PATH | G_SPAWN_DEFAULT), nullptr, nullptr,
                      nullptr, &error);
        if (error) {
            g_printerr("[Kite] Could not show an extension notification: %s\n", error->message);
            g_error_free(error);
        }
        g_free(program);
    } else {
        g_print("[Kite] Extension notification (%s): %s — %s\n", info.id.c_str(), title.c_str(), message.c_str());
    }

    return ok_reply(js_string(id));
}

// ---------------------------------------------------------------------------
// Declarative Net Request

struct DnrCompileContext {
    std::string extension_id;
    guint64 reload_gen = 0;
    guint64 ext_gen = 0;
    std::string pending_request_id;
};

void remove_dnr_filter_for(const std::string &id) {
    auto it = active_dnr_filters.find(id);
    if (it == active_dnr_filters.end())
        return;
    WebKitUserContentManager *manager = adblock_content_manager();
    if (adblock_private_content_manager() && it->second)
        webkit_user_content_manager_remove_filter(adblock_private_content_manager(), it->second);
    if (manager && it->second)
        webkit_user_content_manager_remove_filter(manager, it->second);
    if (it->second)
        webkit_user_content_filter_unref(it->second);
    active_dnr_filters.erase(it);
}

void clear_dnr_filters() {
    dnr_reload_generation++;
    WebKitUserContentManager *manager = adblock_content_manager();
    for (auto &pair : active_dnr_filters) {
        if (adblock_private_content_manager() && pair.second)
            webkit_user_content_manager_remove_filter(adblock_private_content_manager(), pair.second);
        if (manager && pair.second)
            webkit_user_content_manager_remove_filter(manager, pair.second);
        if (pair.second)
            webkit_user_content_filter_unref(pair.second);
    }
    active_dnr_filters.clear();
}

void ensure_dnr_filter_store() {
    if (dnr_filter_store)
        return;
    g_autofree gchar *dir = g_build_filename(profile_cache_dir(), "extension-dnr", nullptr);
    g_mkdir_with_parents(dir, 0700);
    dnr_filter_store = webkit_user_content_filter_store_new(dir);
}

std::set<std::string> enabled_static_rulesets(const std::string &id) {
    std::set<std::string> enabled;
    std::string override_path = dnr_rulesets_file_path(id);
    std::string raw;
    if (read_text_file(override_path, raw)) {
        g_autoptr(JSCContext) ctx = jsc_context_new();
        g_autoptr(JSCValue) arr = jsc_value_new_from_json(ctx, raw.c_str());
        if (arr && jsc_value_is_array(arr)) {
            g_autoptr(JSCValue) len_val = jsc_value_object_get_property(arr, "length");
            int len = len_val ? jsc_value_to_int32(len_val) : 0;
            for (int i = 0; i < len; i++) {
                g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(arr, (guint)i);
                if (item && jsc_value_is_string(item)) {
                    g_autofree gchar *text = jsc_value_to_string(item);
                    if (text && *text)
                        enabled.insert(text);
                }
            }
            return enabled;
        }
    }

    auto it = dnr_rulesets_by_ext.find(id);
    if (it != dnr_rulesets_by_ext.end()) {
        for (const auto &spec : it->second) {
            if (spec.enabled)
                enabled.insert(spec.id);
        }
    }
    return enabled;
}

bool save_enabled_static_rulesets(const std::string &id, const std::set<std::string> &enabled) {
    std::string json = "[";
    bool first = true;
    for (const auto &rs_id : enabled) {
        if (!first)
            json += ",";
        first = false;
        json += js_string(rs_id);
    }
    json += "]";
    std::string path = dnr_rulesets_file_path(id);
    if (!g_file_set_contents(path.c_str(), json.c_str(), (gssize)json.size(), nullptr))
        return false;
    g_chmod(path.c_str(), 0600);
    return true;
}

std::string load_dynamic_rules_json(const std::string &id) {
    std::string raw;
    if (!read_text_file(dnr_dynamic_file_path(id), raw) || raw.empty())
        return "[]";
    return raw;
}

void on_dnr_filter_saved(GObject *source, GAsyncResult *res, gpointer user_data) {
    std::unique_ptr<DnrCompileContext> ctx(static_cast<DnrCompileContext *>(user_data));
    GError *error = nullptr;
    WebKitUserContentFilter *filter =
        webkit_user_content_filter_store_save_finish(WEBKIT_USER_CONTENT_FILTER_STORE(source), res, &error);

    if (error) {
        std::string msg = error->message ? error->message : "Could not compile DNR rules.";
        if (ctx->reload_gen == dnr_reload_generation && dnr_ext_generations[ctx->extension_id] == ctx->ext_gen)
            if (auto *ext = find_extension_mutable(ctx->extension_id)) ext->error = msg;
        g_printerr("[Kite] DNR filter compile error (%s): %s\n", ctx->extension_id.c_str(), msg.c_str());
        g_error_free(error);
        if (filter)
            webkit_user_content_filter_unref(filter);
        if (!ctx->pending_request_id.empty())
            complete_pending(ctx->pending_request_id, error_reply(msg));
        return;
    }

    bool stale = (ctx->reload_gen != dnr_reload_generation) ||
                 (dnr_ext_generations[ctx->extension_id] != ctx->ext_gen);
    const ExtensionInfo *info = find_extension(ctx->extension_id);
    if (stale || !info || !info->enabled) {
        if (filter)
            webkit_user_content_filter_unref(filter);
        if (!ctx->pending_request_id.empty())
            complete_pending(ctx->pending_request_id, error_reply("Extension was reloaded."));
        return;
    }

    remove_dnr_filter_for(ctx->extension_id);
    if (filter) {
        WebKitUserContentManager *manager = adblock_content_manager();
        if (manager)
            webkit_user_content_manager_add_filter(manager, filter);
        if (info->incognito && adblock_private_content_manager())
            webkit_user_content_manager_add_filter(adblock_private_content_manager(), filter);
        active_dnr_filters[ctx->extension_id] = filter;
    }

    if (!ctx->pending_request_id.empty())
        complete_pending(ctx->pending_request_id, ok_reply("null"));
}

void compile_extension_dnr(ExtensionInfo &info, const std::string &pending_request_id = "") {
    if (!has_dnr_permission(info)) {
        info.dnr_rule_count = 0;
        remove_dnr_filter_for(info.id);
        if (!pending_request_id.empty())
            complete_pending(pending_request_id, error_reply("The \"declarativeNetRequest\" permission is required."));
        return;
    }

    std::vector<std::string> rulesets;
    auto rs_it = dnr_rulesets_by_ext.find(info.id);
    if (rs_it != dnr_rulesets_by_ext.end()) {
        std::set<std::string> enabled = enabled_static_rulesets(info.id);
        for (const auto &spec : rs_it->second) {
            if (!enabled.count(spec.id))
                continue;
            std::string file_path;
            std::string contents;
            if (resolve_extension_file(info.path, spec.path, file_path) && read_text_file(file_path, contents))
                rulesets.push_back(std::move(contents));
            else if (info.error.empty())
                info.error = "Could not read DNR ruleset " + spec.path;
        }
    }

    std::string dynamic_json = load_dynamic_rules_json(info.id);
    if (dynamic_json != "[]")
        rulesets.push_back(dynamic_json);

    if (rulesets.empty()) {
        info.dnr_rule_count = 0;
        remove_dnr_filter_for(info.id);
        if (!pending_request_id.empty())
            complete_pending(pending_request_id, ok_reply("null"));
        return;
    }

    size_t translated_count = 0;
    std::string translate_error;
    std::string webkit_json = dnr_merge_and_translate(rulesets, &translated_count, &translate_error);
    if (!translate_error.empty()) {
        info.dnr_rule_count = 0;
        remove_dnr_filter_for(info.id);
        if (info.error.empty())
            info.error = translate_error;
        if (!pending_request_id.empty())
            complete_pending(pending_request_id, error_reply(translate_error));
        return;
    }

    info.dnr_rule_count = (int)translated_count;
    if (translated_count == 0) {
        remove_dnr_filter_for(info.id);
        if (!pending_request_id.empty())
            complete_pending(pending_request_id, ok_reply("null"));
        return;
    }

    ensure_dnr_filter_store();
    if (!dnr_filter_store || !adblock_content_manager()) {
        if (!pending_request_id.empty())
            complete_pending(pending_request_id, ok_reply("null"));
        return;
    }

    auto *ctx = new DnrCompileContext();
    ctx->extension_id = info.id;
    ctx->reload_gen = dnr_reload_generation;
    ctx->ext_gen = ++dnr_ext_generations[info.id];
    ctx->pending_request_id = pending_request_id;

    std::string filter_id = "ext_" + sanitize_identifier(info.id.c_str());
    GBytes *bytes = g_bytes_new(webkit_json.data(), webkit_json.size());
    webkit_user_content_filter_store_save(dnr_filter_store, filter_id.c_str(), bytes, nullptr, on_dnr_filter_saved,
                                          ctx);
    g_bytes_unref(bytes);
}

bool handle_dnr_async(ExtensionInfo &info, const std::string &type, JSCValue *payload, JSCContext *context,
                      WebKitScriptMessageReply *reply) {
    if (!has_dnr_permission(info)) {
        respond_error(reply, context, "The \"declarativeNetRequest\" permission is required.");
        return true;
    }

    if (type == "declarativeNetRequest.getDynamicRules") {
        reply_json(reply, context, ok_reply(load_dynamic_rules_json(info.id)));
        return true;
    }

    if (type == "declarativeNetRequest.getEnabledRulesets") {
        std::set<std::string> enabled = enabled_static_rulesets(info.id);
        std::string json = "[";
        bool first = true;
        for (const auto &rs_id : enabled) {
            if (!first)
                json += ",";
            first = false;
            json += js_string(rs_id);
        }
        json += "]";
        reply_json(reply, context, ok_reply(json));
        return true;
    }

    if (type == "declarativeNetRequest.updateDynamicRules") {
        g_autoptr(JSCValue) options = jsc_value_object_get_property(payload, "options");
        std::set<int> remove_ids;
        if (options && jsc_value_is_object(options)) {
            g_autoptr(JSCValue) rem = jsc_value_object_get_property(options, "removeRuleIds");
            if (rem && jsc_value_is_array(rem)) {
                g_autoptr(JSCValue) len_val = jsc_value_object_get_property(rem, "length");
                int len = len_val ? jsc_value_to_int32(len_val) : 0;
                for (int i = 0; i < len; i++) {
                    g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(rem, (guint)i);
                    if (item && jsc_value_is_number(item))
                        remove_ids.insert(jsc_value_to_int32(item));
                }
            }
        }

        std::vector<std::string> updated_items;
        std::set<int> add_ids;
        std::vector<std::string> added_items;

        if (options && jsc_value_is_object(options)) {
            g_autoptr(JSCValue) add = jsc_value_object_get_property(options, "addRules");
            if (add && jsc_value_is_array(add)) {
                g_autoptr(JSCValue) len_val = jsc_value_object_get_property(add, "length");
                int len = len_val ? jsc_value_to_int32(len_val) : 0;
                for (int i = 0; i < len; i++) {
                    g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(add, (guint)i);
                    if (item && jsc_value_is_object(item)) {
                        add_ids.insert(json_int(item, "id"));
                        added_items.push_back(value_to_json(item));
                    }
                }
            }
        }

        std::string current_raw = load_dynamic_rules_json(info.id);
        g_autoptr(JSCValue) current_arr = jsc_value_new_from_json(context, current_raw.c_str());
        if (current_arr && jsc_value_is_array(current_arr)) {
            g_autoptr(JSCValue) len_val = jsc_value_object_get_property(current_arr, "length");
            int len = len_val ? jsc_value_to_int32(len_val) : 0;
            for (int i = 0; i < len; i++) {
                g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(current_arr, (guint)i);
                if (!item || !jsc_value_is_object(item))
                    continue;
                int id = json_int(item, "id");
                if (remove_ids.count(id) || add_ids.count(id))
                    continue;
                updated_items.push_back(value_to_json(item));
            }
        }

        updated_items.insert(updated_items.end(), added_items.begin(), added_items.end());
        std::string new_json = "[";
        for (size_t i = 0; i < updated_items.size(); i++) {
            if (i)
                new_json += ",";
            new_json += updated_items[i];
        }
        new_json += "]";

        std::string check_err;
        dnr_rules_to_webkit_json(new_json, nullptr, &check_err);
        if (!check_err.empty()) {
            respond_error(reply, context, check_err);
            return true;
        }

        std::string path = dnr_dynamic_file_path(info.id);
        if (!g_file_set_contents(path.c_str(), new_json.c_str(), (gssize)new_json.size(), nullptr)) {
            respond_error(reply, context, "Could not save dynamic DNR rules.");
            return true;
        }
        g_chmod(path.c_str(), 0600);

        std::string request_id = new_request_id();
        track_pending(reply, context, info.id, request_id);
        compile_extension_dnr(info, request_id);
        return true;
    }

    if (type == "declarativeNetRequest.updateEnabledRulesets") {
        g_autoptr(JSCValue) options = jsc_value_object_get_property(payload, "options");
        std::vector<std::string> disable_ids = options ? json_string_array(options, "disableRulesetIds")
                                                       : std::vector<std::string>{};
        std::vector<std::string> enable_ids = options ? json_string_array(options, "enableRulesetIds")
                                                      : std::vector<std::string>{};

        std::set<std::string> known_ids;
        auto rs_it = dnr_rulesets_by_ext.find(info.id);
        if (rs_it != dnr_rulesets_by_ext.end()) {
            for (const auto &spec : rs_it->second)
                known_ids.insert(spec.id);
        }

        for (const auto &id : disable_ids) {
            if (!known_ids.count(id)) {
                respond_error(reply, context, "Unknown ruleset id: " + id);
                return true;
            }
        }
        for (const auto &id : enable_ids) {
            if (!known_ids.count(id)) {
                respond_error(reply, context, "Unknown ruleset id: " + id);
                return true;
            }
        }

        std::set<std::string> enabled = enabled_static_rulesets(info.id);
        for (const auto &id : disable_ids)
            enabled.erase(id);
        for (const auto &id : enable_ids)
            enabled.insert(id);

        if (!save_enabled_static_rulesets(info.id, enabled)) {
            respond_error(reply, context, "Could not save enabled DNR rulesets.");
            return true;
        }

        std::string request_id = new_request_id();
        track_pending(reply, context, info.id, request_id);
        compile_extension_dnr(info, request_id);
        return true;
    }

    respond_error(reply, context, "Unknown declarativeNetRequest operation.");
    return true;
}

// ---------------------------------------------------------------------------
// Action, Commands & Options

std::string handle_action(const ExtensionInfo &info, const std::string &type, JSCValue *payload) {
    if (type == "action.setTitle" || type == "browserAction.setTitle") {
        g_autoptr(JSCValue) details = jsc_value_object_get_property(payload, "details");
        if (details && jsc_value_is_object(details))
            action_states[info.id].title = json_string(details, "title");
        return ok_reply("null");
    }
    if (type == "action.setBadgeText" || type == "browserAction.setBadgeText") {
        g_autoptr(JSCValue) details = jsc_value_object_get_property(payload, "details");
        if (details && jsc_value_is_object(details))
            action_states[info.id].badge_text = json_string(details, "text");
        return ok_reply("null");
    }
    if (type == "action.openPopup" || type == "browserAction.openPopup") {
        if (!info.has_popup())
            return error_reply("This extension does not have a popup.");
        if (!extensions_show_popup(info.id.c_str(), browser().btn_extensions))
            return error_reply("Could not open extension popup.");
        return ok_reply("null");
    }
    return error_reply("Unknown action operation.");
}

std::string handle_commands(const ExtensionInfo &info, const std::string &type) {
    if (type != "commands.getAll")
        return error_reply("Unknown commands operation.");
    std::string json = "[";
    for (size_t i = 0; i < info.commands.size(); i++) {
        if (i)
            json += ",";
        const auto &cmd = info.commands[i];
        json += "{\"name\":" + js_string(cmd.name) + ",\"description\":" + js_string(cmd.description) +
                ",\"shortcut\":" + js_string(cmd.shortcut) + "}";
    }
    json += "]";
    return ok_reply(json);
}

std::string handle_open_options(const ExtensionInfo &info) {
    if (!info.has_options())
        return error_reply("This extension does not have an options page.");
    if (!extensions_open_options(info.id.c_str()))
        return error_reply("Could not open extension options page.");
    return ok_reply("null");
}

// ---------------------------------------------------------------------------
// Script message routing

std::string alarm_json(const ExtensionKey &key, const Alarm &alarm) {
    std::string json = "{\"name\":" + js_string(key.second) + ",\"scheduledTime\":" + std::to_string(alarm.scheduled);
    if (alarm.period > 0) json += ",\"periodInMinutes\":" + std::to_string(alarm.period);
    return json + "}";
}

void schedule_alarm(const ExtensionKey &key, double when, double period) {
    double delay = std::clamp(when - g_get_real_time() / 1000., 1., double(G_MAXUINT));
    auto timer = g_timeout_add_full(G_PRIORITY_DEFAULT, guint(delay), [](gpointer data) -> gboolean {
        auto key = *static_cast<ExtensionKey *>(data);
        auto alarm = alarms.at(key);
        double now = g_get_real_time() / 1000.;
        if (alarm.scheduled > now + 1) {
            schedule_alarm(key, alarm.scheduled, alarm.period);
            return G_SOURCE_REMOVE;
        }
        alarms.erase(key);
        if (alarm.period > 0) schedule_alarm(key, now + alarm.period * 60000, alarm.period);
        emit_event_to_background(key.first, "alarms.onAlarm", "[" + alarm_json(key, alarm) + "]");
        return G_SOURCE_REMOVE;
    }, new ExtensionKey(key), [](gpointer data) { delete static_cast<ExtensionKey *>(data); });
    alarms[key] = {timer, when, period};
}

std::string alarm_request(const ExtensionInfo &info, const std::string &type, JSCValue *value) {
    if (!has_permission(info, "alarms")) return error_reply("alarms permission required");
    ExtensionKey key{info.id, json_string(value, "name")};
    if (type == "alarms.create") {
        g_autoptr(JSCValue) options = jsc_value_object_get_property(value, "options");
        if (!jsc_value_is_object(options)) return error_reply("Missing alarm options");
        auto number = [&](const char *name) {
            g_autoptr(JSCValue) field = jsc_value_object_get_property(options, name);
            return jsc_value_is_number(field) ? jsc_value_to_double(field) : 0.;
        };
        double period = number("periodInMinutes"), when = number("when");
        double delay = number("delayInMinutes");
        if (delay < 0 || period < 0 || (when && delay)) return error_reply("Invalid alarm time");
        if (!when) when = g_get_real_time() / 1000. + (delay ? delay : period) * 60000;
        if (alarms.count(key)) g_source_remove(alarms.at(key).timer);
        schedule_alarm(key, when, period);
        return ok_reply("null");
    }
    if (type == "alarms.get") return ok_reply(alarms.count(key) ? alarm_json(key, alarms.at(key)) : "null");
    if (type != "alarms.getAll" && type != "alarms.clear" && type != "alarms.clearAll")
        return error_reply("Unknown alarm method");
    std::string list;
    for (auto it = alarms.begin(); it != alarms.end();) {
        auto current = it++;
        if (current->first.first != info.id || (type == "alarms.clear" && current->first != key)) continue;
        if (!list.empty()) list += ",";
        list += alarm_json(current->first, current->second);
        if (type != "alarms.getAll") {
            g_source_remove(current->second.timer);
            alarms.erase(current);
        }
    }
    return ok_reply(type == "alarms.getAll" ? "[" + list + "]" : list.empty() ? "false" : "true");
}

std::string menu_request(const ExtensionInfo &info, const std::string &type, JSCValue *value) {
    if (!has_permission(info, "contextMenus")) return error_reply("contextMenus permission required");
    ExtensionKey key{info.id, json_string(value, "id")};
    if (type == "menus.create") {
        auto title = json_string(value, "title");
        if (title.empty()) return error_reply("Missing menu title");
        menus[key] = title;
    } else if (type == "menus.remove") menus.erase(key);
    else if (type == "menus.removeAll") {
        for (auto it = menus.begin(); it != menus.end();) {
            auto current = it++;
            if (current->first.first == info.id) menus.erase(current);
        }
    } else return error_reply("Unknown menu method");
    return ok_reply("null");
}

std::string management_request(const ExtensionInfo &info, bool all) {
    if (all && !has_permission(info, "management")) return error_reply("management permission required");
    std::string list;
    for (auto &ext : loaded_extensions) {
        if (!all && ext.id != info.id) continue;
        if (!list.empty()) list += ",";
        list += "{\"id\":" + js_string(ext.id) + ",\"name\":" + js_string(ext.name) +
                ",\"version\":" + js_string(ext.version) + ",\"type\":\"extension\",\"enabled\":" +
                (ext.enabled ? "true}" : "false}");
    }
    return ok_reply(all ? "[" + list + "]" : list);
}

bool site_allowed(const ExtensionInfo &info, const std::string &url) {
    g_autoptr(GUri) uri = g_uri_parse(url.c_str(), G_URI_FLAGS_NONE, nullptr);
    if (!uri || !g_uri_get_host(uri)) return false;
    std::string scheme = g_uri_get_scheme(uri), host = g_uri_get_host(uri);
    if (scheme != "https" && scheme != "http") return false;
    for (auto &pattern : info.host_permissions) {
        if (std::find(info.withheld.begin(), info.withheld.end(), pattern) != info.withheld.end()) continue;
        if (pattern == "<all_urls>") return true;
        auto sep = pattern.find("://");
        if (sep == std::string::npos || (pattern.substr(0, sep) != scheme && pattern.substr(0, sep) != "*")) continue;
        auto slash = pattern.find('/', sep + 3);
        if (slash == std::string::npos) continue;
        auto domain = pattern.substr(sep + 3, slash - sep - 3);
        if (domain == "*" || domain == host || (domain.rfind("*.", 0) == 0 &&
            (domain.substr(2) == host || g_str_has_suffix(host.c_str(), domain.c_str()+1)))) return true;
    }
    return false;
}

gboolean execute_script(const ExtensionInfo &info, JSCValue *value, WebKitScriptMessageReply *reply, JSCContext *context) {
    g_autoptr(JSCValue) target = jsc_value_object_get_property(value, "target");
    if (!has_permission(info, "scripting") || !jsc_value_is_object(target) || json_bool(target, "allFrames")
        || jsc_value_object_has_property(target, "frameIds"))
        return respond_error(reply, context, "Requires scripting and a top-frame target");
    auto *view = tab_webview_for_id(json_int(target, "tabId"));
    auto *uri = view ? webkit_web_view_get_uri(view) : nullptr;
    if (!uri || (webview_is_incognito(view) && !info.incognito) || !site_allowed(info, uri))
        return respond_error(reply, context, "Missing tab or host access");
    auto code = json_string(value, "code");
    for (auto &file : json_string_array(value, "files")) {
        std::string path, source;
        if (!resolve_extension_file(info.path, file, path) || !read_text_file(path, source))
            return respond_error(reply, context, "Cannot read " + file);
        code += "\n;" + source;
    }
    if (code.empty()) return respond_error(reply, context, "Expected func or files");
    code = "if(location.href===" + js_string(uri) + "){\n" + code + "\n}";
    auto request = new_request_id();
    track_pending(reply, context, info.id, request);
    webkit_web_view_evaluate_javascript(view, code.c_str(), -1, world_name_for(info.id).c_str(), nullptr, nullptr,
        [](GObject *object, GAsyncResult *result, gpointer data) {
            g_autofree gchar *id = static_cast<gchar *>(data);
            g_autoptr(GError) error = nullptr;
            g_autoptr(JSCValue) value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(object), result, &error);
            complete_pending(id, error ? error_reply(error->message) :
                ok_reply("[{\"frameId\":0,\"result\":" + value_to_json(value) + "}]"));
        }, g_strdup(request.c_str()));
    return TRUE;
}

gboolean on_script_message(WebKitUserContentManager *, JSCValue *value, WebKitScriptMessageReply *reply,
                           gpointer user_data) {
    if (!value || !reply)
        return FALSE;
    const auto *extension_id = static_cast<const gchar *>(user_data);
    JSCContext *context = jsc_value_get_context(value);
    std::string type = json_string(value, "type");
    std::string message_context = json_string(value, "context");

    if (type.empty() || json_string(value, "extensionId") != extension_id)
        return respond_error(reply, context, "Malformed extension API message.");

    const ExtensionInfo *info = find_extension(extension_id);
    if (!info || !info->enabled || json_string(value, "token") != info->token)
        return respond_error(reply, context, "Extension access expired. Reload the page.");
    ExtensionApiRoute route = extension_api_route(type);

    if (route == ExtensionApiRoute::RuntimeResponse) {
        std::string request_id = json_string(value, "requestId");
        std::string response = json_string(value, "response");
        std::string payload;
        if (response.find("__kiteNoReceiver") != std::string::npos)
            payload = error_reply("Could not establish connection. Receiving end does not exist.");
        else
            payload = ok_reply(response.empty() ? "null" : response);
        complete_pending(request_id, payload);
        reply_json(reply, context, "{\"ok\":true,\"value\":null}");
        return TRUE;
    }

    if (type == "scripting.executeScript") return execute_script(*info, value, reply, context);
    std::string result;
    if (type == "worker.log") {
        auto &log = find_extension_mutable(extension_id)->diagnostics;
        log += json_string(value, "message") + "\n";
        if (log.size() > 4096) {
            const char *cut = log.c_str() + log.size() - 4096;
            log.erase(0, g_utf8_find_next_char(cut, nullptr) - log.c_str());
        }
        result = ok_reply("null");
    } else if (type.rfind("alarms.", 0) == 0) result = alarm_request(*info, type, value);
    else if (type.rfind("menus.", 0) == 0) result = menu_request(*info, type, value);
    else if (type == "management.getAll" || type == "management.getSelf")
        result = management_request(*info, type == "management.getAll");
    if (!result.empty()) {
        reply_json(reply, context, result);
        return TRUE;
    }

    if (route == ExtensionApiRoute::Storage) {
        std::string result = handle_storage(*info, type, value, context);
        reply_json(reply, context, result);
        return TRUE;
    }

    if (route == ExtensionApiRoute::Tabs) {
        std::string result = handle_tabs(*info, type, value, context);
        reply_json(reply, context, result);
        return TRUE;
    }

    if (route == ExtensionApiRoute::Notifications) {
        std::string result = handle_notifications(*info, type, value);
        reply_json(reply, context, result);
        return TRUE;
    }

    if (route == ExtensionApiRoute::RuntimeMessage) {
        if (message_context == "background") {
            reply_json(reply, context,
                       error_reply("Could not establish connection. Receiving end does not exist."));
            return TRUE;
        }
        JSCValue *message = jsc_value_object_get_property(value, "message");
        std::string message_json = value_to_json(message);
        if (message)
            g_object_unref(message);
        std::string url = json_string(value, "url");
        std::string request_id = new_request_id();
        track_pending(reply, context, info->id, request_id);
        dispatch_to_background(*info, request_id, message_json, sender_json(info->id, url));
        return TRUE;
    }

    if (route == ExtensionApiRoute::TabMessage) {
        int tab_id = json_int(value, "tabId");
        JSCValue *message = jsc_value_object_get_property(value, "message");
        std::string message_json = value_to_json(message);
        if (message)
            g_object_unref(message);
        std::string url = json_string(value, "url");
        std::string request_id = new_request_id();
        track_pending(reply, context, info->id, request_id);
        dispatch_to_tab(*info, tab_id, request_id, message_json, sender_json(info->id, url));
        return TRUE;
    }

    if (route == ExtensionApiRoute::DeclarativeNetRequest) {
        ExtensionInfo *mutable_info = find_extension_mutable(extension_id);
        if (!mutable_info)
            return respond_error(reply, context, "That extension is not enabled.");
        return handle_dnr_async(*mutable_info, type, value, context, reply) ? TRUE : FALSE;
    }

    if (route == ExtensionApiRoute::Action) {
        std::string result = handle_action(*info, type, value);
        reply_json(reply, context, result);
        return TRUE;
    }

    if (route == ExtensionApiRoute::Commands) {
        std::string result = handle_commands(*info, type);
        reply_json(reply, context, result);
        return TRUE;
    }

    if (route == ExtensionApiRoute::RuntimeOpenOptions) {
        std::string result = handle_open_options(*info);
        reply_json(reply, context, result);
        return TRUE;
    }

    return respond_error(reply, context, "Unknown extension API operation: " + type);
}

// Bind the storage namespace and other API calls to the registered extension.
gulong connect_api_handler(WebKitUserContentManager *manager, const std::string &signal, const std::string &id) {
    return g_signal_connect_data(manager, signal.c_str(), G_CALLBACK(on_script_message), g_strdup(id.c_str()),
                                 [](gpointer data, GClosure *) { g_free(data); }, G_CONNECT_DEFAULT);
}

// ---------------------------------------------------------------------------
// Extension pages and background hosts

std::string mime_type_for(const std::string &path) {
    if (g_str_has_suffix(path.c_str(), ".html") || g_str_has_suffix(path.c_str(), ".htm"))
        return "text/html; charset=utf-8";
    if (g_str_has_suffix(path.c_str(), ".js") || g_str_has_suffix(path.c_str(), ".mjs"))
        return "application/javascript; charset=utf-8";
    if (g_str_has_suffix(path.c_str(), ".css"))
        return "text/css; charset=utf-8";
    if (g_str_has_suffix(path.c_str(), ".json"))
        return "application/json; charset=utf-8";
    if (g_str_has_suffix(path.c_str(), ".svg"))
        return "image/svg+xml";
    if (g_str_has_suffix(path.c_str(), ".png"))
        return "image/png";
    if (g_str_has_suffix(path.c_str(), ".jpg") || g_str_has_suffix(path.c_str(), ".jpeg"))
        return "image/jpeg";
    if (g_str_has_suffix(path.c_str(), ".gif"))
        return "image/gif";
    if (g_str_has_suffix(path.c_str(), ".webp"))
        return "image/webp";
    if (g_str_has_suffix(path.c_str(), ".woff"))
        return "font/woff";
    if (g_str_has_suffix(path.c_str(), ".woff2"))
        return "font/woff2";
    if (g_str_has_suffix(path.c_str(), ".ttf"))
        return "font/ttf";
    if (g_str_has_suffix(path.c_str(), ".txt"))
        return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

std::string generated_background_page(const ExtensionInfo &info) {
    std::string html = "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>" +
                       std::string(g_markup_escape_text(info.name.c_str(), -1)) +
                       "</title></head><body>";
    if (info.worker) return html + "</body></html>";
    for (const auto &script : info.background_scripts) {
        std::string relative = script;
        while (!relative.empty() && relative.front() == '/')
            relative.erase(relative.begin());
        gchar *escaped = g_markup_escape_text(relative.c_str(), -1);
        html += "<script src=\"" + std::string(escaped ? escaped : "") + "\"></script>";
        g_free(escaped);
    }
    html += "</body></html>";
    return html;
}

void finish_request(WebKitURISchemeRequest *request, const std::string &contents, const std::string &mime) {
    GBytes *bytes = g_bytes_new(contents.data(), contents.size());
    GInputStream *stream = g_memory_input_stream_new_from_bytes(bytes);
    webkit_uri_scheme_request_finish(request, stream, (gint64)g_bytes_get_size(bytes), mime.c_str());
    g_object_unref(stream);
    g_bytes_unref(bytes);
}

void finish_request_error(WebKitURISchemeRequest *request, const char *message) {
    GError *error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, message);
    webkit_uri_scheme_request_finish_error(request, error);
    g_error_free(error);
}

void on_extension_request(WebKitURISchemeRequest *request, gpointer user_data) {
    const gchar *uri = webkit_uri_scheme_request_get_uri(request);
    GError *error = nullptr;
    GUri *parsed = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, &error) : nullptr;
    if (!parsed) {
        g_clear_error(&error);
        finish_request_error(request, "Invalid extension URL.");
        return;
    }

    const gchar *host = g_uri_get_host(parsed);
    const gchar *path = g_uri_get_path(parsed);
    std::string id = host ? host : "";
    std::string relative = path ? path : "";
    while (!relative.empty() && relative.front() == '/')
        relative.erase(relative.begin());
    g_uri_unref(parsed);

    const ExtensionInfo *info = find_extension(id);
    if (!id.empty() && valid_identifier(id)) {
        for (const auto &candidate : loaded_extensions) {
            if (candidate.id == id)
                info = &candidate;
        }
    }
    if (!info || !info->enabled) {
        finish_request_error(request, "Extension not found or disabled.");
        return;
    }

    if (relative.empty() || relative == "__generated_background_page.html" ||
        relative == "_generated_background_page.html") {
        finish_request(request, generated_background_page(*info), "text/html; charset=utf-8");
        return;
    }

    std::string file_path;
    if (!resolve_extension_file(info->path, relative, file_path)) {
        finish_request_error(request, "That extension file does not exist.");
        return;
    }

    gchar *contents = nullptr;
    gsize length = 0;
    if (!g_file_get_contents(file_path.c_str(), &contents, &length, nullptr)) {
        finish_request_error(request, "Could not read the extension file.");
        return;
    }
    std::string body(contents, length);
    g_free(contents);
    finish_request(request, body, mime_type_for(relative));
}

std::string background_url(const ExtensionInfo &info) {
    std::string relative = info.background_page;
    while (!relative.empty() && relative.front() == '/')
        relative.erase(relative.begin());
    if (relative.empty())
        relative = "__generated_background_page.html";
    return "kite-ext://" + info.id + "/" + relative;
}

std::string install_reason(ExtensionInfo &info) {
    gchar *marker_path = g_build_filename(info.path.c_str(), ".kite-installed-version", nullptr);
    gchar *old_version = nullptr;
    g_file_get_contents(marker_path, &old_version, nullptr, nullptr);
    gchar *stripped = old_version ? g_strstrip(old_version) : nullptr;
    std::string previous = stripped ? stripped : "";
    std::string current = info.version.empty() ? "unknown" : info.version;
    std::string reason;
    if (previous.empty())
        reason = "install";
    else if (previous != current)
        reason = "update";
    if (reason != "")
        g_file_set_contents(marker_path, current.c_str(), -1, nullptr);
    g_free(stripped);
    g_free(old_version);
    g_free(marker_path);
    return reason;
}

void on_background_load_changed(WebKitWebView *web_view, WebKitLoadEvent event, gpointer user_data) {
    BackgroundHost *host = (BackgroundHost *)user_data;
    if (!host || event != WEBKIT_LOAD_FINISHED)
        return;

    host->loaded = true;
    flush_background_queue(host);

    if (host->announced)
        return;
    host->announced = true;

    std::string script;
    if (!host->install_reason.empty()) {
        script += "if (window.kiteExtEmitEvent) window.kiteExtEmitEvent('runtime.onInstalled',{reason:" +
                  js_string(host->install_reason) + "});";
    }
    script += "if (window.kiteExtEmitEvent) window.kiteExtEmitEvent('runtime.onStartup',{});";
    evaluate_in_world(web_view, script, "");
}

void destroy_background_host(BackgroundHost *host) {
    if (!host)
        return;
    if (host->window) {
        gtk_widget_destroy(host->window);
        host->window = nullptr;
        host->web_view = nullptr;
    }
    if (host->manager) {
        g_object_unref(host->manager);
        host->manager = nullptr;
    }
    delete host;
}

void clear_background_hosts() {
    for (auto *host : background_hosts)
        destroy_background_host(host);
    background_hosts.clear();
}

// WebKit exposes script-message handlers only to windows. A small host relays
// requests while the worker owns the extension globals and event listeners.
std::string worker_host_script(const ExtensionInfo &info) {
    std::string path, code;
    if (!resolve_extension_file(info.path, info.background_scripts.front(), path) || !read_text_file(path, code))
        return "";
    std::string bootstrap = R"JS(
(() => {
const pending = new Map();
let sequence = 0;
self.webkit = {messageHandlers: new Proxy({}, {get: () => ({
  postMessage(payload) {
    return new Promise(resolve => {
      pending.set(++sequence, resolve);
      postMessage({sequence, payload});
    });
  }
})})};
self.onmessage = ({data}) => {
  if (data.sequence) {
    pending.get(data.sequence)?.(data.reply);
    pending.delete(data.sequence);
  } else self[data.method](...data.args);
};
})();
)JS";
    bootstrap += build_shim(info, "background");
    bootstrap += R"JS(
for (const level of ["log", "warn", "error"]) {
  const write = console[level].bind(console);
  console[level] = (...args) => {
    write(...args);
    postMessage({log:level + ": " + args.map(String).join(" ")});
  };
}
addEventListener("unhandledrejection", e => postMessage({log:String(e.reason)}));
)JS";
    bootstrap += "\n" + code;
    return "(() => { const source = " + js_string(bootstrap) +
        "; const channel = window.webkit.messageHandlers." + handler_name_for(info.id) +
        "; const report = message => channel.postMessage({type:'worker.log',extensionId:" + js_string(info.id) +
        ",token:" + js_string(info.token) + R"JS(,message});
let worker, timer;
function touch() {
  clearTimeout(timer);
  timer = setTimeout(() => {
    worker.terminate();
    worker = null;
    report("Idle after 30 seconds");
  }, 30000);
}
function dispatch(method, args) {
  if (!worker) {
    const url = URL.createObjectURL(new Blob([source], {type:"text/javascript"}));
    worker = new Worker(url);
    URL.revokeObjectURL(url);
    worker.onerror = e => report(e.message + " at worker line " + e.lineno);
    worker.onmessage = async ({data,target}) => {
      if (target !== worker) return;
      touch();
      if (data.log) return report(data.log);
      const reply = await channel.postMessage(data.payload);
      if (worker === target) target.postMessage({sequence:data.sequence,reply});
    };
    report("Started for " + (method === "kiteExtEmitEvent" ? args[0] : "message"));
  }
  touch();
  worker.postMessage({method,args});
}
window.kiteExtEmitEvent = (...args) => dispatch("kiteExtEmitEvent", args);
window.kiteExtDispatchMessage = (...args) => dispatch("kiteExtDispatchMessage", args);
})();)JS";
}

void create_background_host(ExtensionInfo &info) {
    if (!info.enabled || !info.has_background())
        return;
    if (!web_context) {
        g_printerr("[Kite] Cannot start the %s background page without a WebKit context.\n", info.id.c_str());
        return;
    }

    BackgroundHost *host = new BackgroundHost();
    host->extension_id = info.id;
    host->handler_name = handler_name_for(info.id);
    host->install_reason = install_reason(info);
    host->manager = webkit_user_content_manager_new();

    std::string shim = info.worker ? worker_host_script(info) : build_shim(info, "background");
    std::vector<std::string> allow = {"kite-ext://" + info.id + "/*"};
    std::vector<std::string> block = {"http://*/*", "https://*/*", "file:///*", "kite://*"};
    auto allow_list = cstr_list(allow);
    auto block_list = cstr_list(block);
    WebKitUserScript *shim_script = webkit_user_script_new(
        shim.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
        allow_list.data(), block_list.data());
    if (shim_script) {
        webkit_user_content_manager_add_script(host->manager, shim_script);
        webkit_user_script_unref(shim_script);
    }

    std::string signal_name = "script-message-with-reply-received::" + host->handler_name;
    connect_api_handler(host->manager, signal_name, info.id);
    if (!webkit_user_content_manager_register_script_message_handler_with_reply(host->manager,
                                                                                host->handler_name.c_str(), nullptr)) {
        g_printerr("[Kite] Could not register the %s background API bridge.\n", info.id.c_str());
    }

    host->web_view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", web_context,
                                                  "user-content-manager", host->manager, nullptr));
    g_object_set_data(G_OBJECT(host->web_view), "is_incognito", GINT_TO_POINTER(0));
    g_signal_connect(host->web_view, "load-changed", G_CALLBACK(on_background_load_changed), host);

    host->window = gtk_offscreen_window_new();
    gtk_container_add(GTK_CONTAINER(host->window), GTK_WIDGET(host->web_view));
    gtk_widget_show_all(host->window);
    gtk_widget_hide(host->window);

    background_hosts.push_back(host);
    std::string url = background_url(info);
    webkit_web_view_load_uri(host->web_view, url.c_str());
}

// ---------------------------------------------------------------------------
// Content script injection

void unregister_content_handlers() {
    for (const auto &handler : content_handlers) {
        auto *manager = handler.manager;
        if (manager) {
            if (!handler.world.empty())
                webkit_user_content_manager_unregister_script_message_handler_in_world(
                    manager, handler.name.c_str(), handler.world.c_str());
            else
                webkit_user_content_manager_unregister_script_message_handler(manager, handler.name.c_str());
            if (handler.signal_id)
                g_signal_handler_disconnect(manager, handler.signal_id);
        }
    }
    content_handlers.clear();
}

void register_content_handler(const ExtensionInfo &info, const std::string &world, WebKitUserContentManager *manager) {
    if (!manager)
        return;

    std::string name = handler_name_for(info.id);
    for (const auto &existing : content_handlers) {
        if (existing.manager == manager && existing.name == name && existing.world == world)
            return;
    }

    bool signal_connected = false;
    for (const auto &existing : content_handlers) {
        if (existing.manager == manager && existing.name == name && existing.signal_id != 0) {
            signal_connected = true;
            break;
        }
    }

    RegisteredHandler handler;
    handler.manager = manager;
    handler.name = name;
    handler.world = world;
    if (!signal_connected) {
        std::string signal_name = "script-message-with-reply-received::" + handler.name;
        handler.signal_id = connect_api_handler(manager, signal_name, info.id);
    }

    const gchar *world_cstr = world.empty() ? nullptr : world.c_str();
    if (!webkit_user_content_manager_register_script_message_handler_with_reply(
            manager, handler.name.c_str(), world_cstr)) {
        if (handler.signal_id)
            g_signal_handler_disconnect(manager, handler.signal_id);
        handler.signal_id = 0;
        g_printerr("[Kite] Could not register the %s content API bridge.\n", info.id.c_str());
        return;
    }
    content_handlers.push_back(handler);
}

void inject_extension_page_bridge(const ExtensionInfo &info) {
    WebKitUserContentManager *manager = adblock_content_manager();
    if (!manager)
        return;

    register_content_handler(info, "", manager);

    std::string shim = build_shim(info, "extension_page");
    std::vector<std::string> allow = {"kite-ext://" + info.id + "/*"};
    std::vector<std::string> block = {"http://*/*", "https://*/*", "file:///*", "kite://*"};
    auto allow_list = cstr_list(allow);
    auto block_list = cstr_list(block);
    WebKitUserScript *shim_script = webkit_user_script_new(
        shim.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
        allow_list.data(), block_list.data());
    if (shim_script) {
        webkit_user_content_manager_add_script(manager, shim_script);
        injected_scripts.push_back(shim_script);
    }
}

void inject_content_scripts(ExtensionInfo &info, const std::vector<ContentScriptSpec> &scripts,
                            WebKitUserContentManager *manager) {
    if (!manager) {
        info.error = "The WebKit user content manager is unavailable.";
        return;
    }

    std::string world = world_name_for(info.id);
    std::string shim = build_shim(info, "content");
    bool handler_registered = false;
    for (const auto &spec : scripts) {
        std::vector<std::string> allow;
        bool allow_file = false;
        if (spec.matches.empty()) continue;
        append_allowed_patterns(spec.matches, allow, allow_file);
        if (allow.empty()) {
            if (info.error.empty())
                info.error = "A content script has no supported match patterns.";
            continue;
        }

        std::vector<std::string> block = {"kite://*", "kite://*/*"};
        if (!allow_file)
            block.push_back("file:///*");

        auto allow_list = cstr_list(allow);
        auto block_list = cstr_list(block);
        WebKitUserContentInjectedFrames frames =
            spec.all_frames ? WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES : WEBKIT_USER_CONTENT_INJECT_TOP_FRAME;
        WebKitUserScriptInjectionTime injection_time =
            spec.run_at == "document_start" ? WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START
                                            : WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_END;

        // The bridge must use the same match patterns and frame scope as
        // this manifest entry. Overlapping shims are idempotent per world.
        if (!spec.js.empty()) {
            if (!handler_registered) {
                register_content_handler(info, world, manager);
                handler_registered = true;
            }
            WebKitUserScript *bridge = webkit_user_script_new_for_world(
                shim.c_str(), frames, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
                world.c_str(), allow_list.data(), block_list.data());
            webkit_user_content_manager_add_script(manager, bridge);
            injected_scripts.push_back(bridge);
        }

        for (const auto &relative : spec.js) {
            std::string path;
            std::string source;
            if (!resolve_extension_file(info.path, relative, path) || !read_text_file(path, source)) {
                if (info.error.empty())
                    info.error = "Could not read script " + relative;
                continue;
            }
            WebKitUserScript *script = webkit_user_script_new_for_world(
                source.c_str(), frames, injection_time, world.c_str(), allow_list.data(), block_list.data());
            if (!script) {
                if (info.error.empty())
                    info.error = "WebKit rejected script " + relative;
                continue;
            }
            webkit_user_content_manager_add_script(manager, script);
            injected_scripts.push_back(script);
        }

        for (const auto &relative : spec.css) {
            std::string path;
            std::string source;
            if (!resolve_extension_file(info.path, relative, path) || !read_text_file(path, source)) {
                if (info.error.empty())
                    info.error = "Could not read style " + relative;
                continue;
            }
            WebKitUserStyleSheet *sheet = webkit_user_style_sheet_new(
                source.c_str(), frames, WEBKIT_USER_STYLE_LEVEL_USER, allow_list.data(), block_list.data());
            if (!sheet) {
                if (info.error.empty())
                    info.error = "WebKit rejected style " + relative;
                continue;
            }
            webkit_user_content_manager_add_style_sheet(manager, sheet);
            injected_styles.push_back(sheet);
        }
    }
}

void clear_injections() {
    for (auto *manager : {adblock_content_manager(), adblock_private_content_manager()}) {
        if (!manager) continue;
        for (auto *script : injected_scripts)
            webkit_user_content_manager_remove_script(manager, script);
        for (auto *sheet : injected_styles)
            webkit_user_content_manager_remove_style_sheet(manager, sheet);
    }
    for (auto *script : injected_scripts)
        webkit_user_script_unref(script);
    for (auto *sheet : injected_styles)
        webkit_user_style_sheet_unref(sheet);
    injected_scripts.clear();
    injected_styles.clear();
    unregister_content_handlers();
}

// ---------------------------------------------------------------------------
// Folder install helpers

bool copy_directory(const gchar *source, const gchar *destination, std::string &error) {
    if (!source || !*source || g_file_test(source, G_FILE_TEST_IS_SYMLINK)) {
        error = "The extension folder must not be a symbolic link.";
        return false;
    }
    if (g_mkdir_with_parents(destination, 0755) != 0) {
        error = g_strerror(errno);
        return false;
    }

    GError *dir_error = nullptr;
    GDir *dir = g_dir_open(source, 0, &dir_error);
    if (!dir) {
        error = dir_error ? dir_error->message : "Could not read the extension folder.";
        g_clear_error(&dir_error);
        return false;
    }

    bool ok = true;
    const gchar *name = nullptr;
    while (ok && (name = g_dir_read_name(dir))) {
        gchar *child_source = g_build_filename(source, name, nullptr);
        gchar *child_destination = g_build_filename(destination, name, nullptr);

        if (g_file_test(child_source, G_FILE_TEST_IS_DIR) &&
            !g_file_test(child_source, G_FILE_TEST_IS_SYMLINK)) {
            ok = copy_directory(child_source, child_destination, error);
        } else if (g_file_test(child_source, G_FILE_TEST_IS_REGULAR) &&
                   !g_file_test(child_source, G_FILE_TEST_IS_SYMLINK)) {
            GFile *from = g_file_new_for_path(child_source);
            GFile *to = g_file_new_for_path(child_destination);
            GError *copy_error = nullptr;
            if (!g_file_copy(from, to, G_FILE_COPY_OVERWRITE, nullptr, nullptr, nullptr, &copy_error)) {
                error = copy_error ? copy_error->message : "Could not copy an extension file.";
                g_clear_error(&copy_error);
                ok = false;
            }
            g_object_unref(from);
            g_object_unref(to);
        }

        g_free(child_source);
        g_free(child_destination);
    }
    g_dir_close(dir);
    return ok;
}

bool remove_directory(const gchar *path, std::string &error) {
    GDir *dir = g_dir_open(path, 0, nullptr);
    if (!dir) {
        error = g_strerror(errno);
        return false;
    }

    bool ok = true;
    const gchar *name = nullptr;
    while (ok && (name = g_dir_read_name(dir))) {
        gchar *child = g_build_filename(path, name, nullptr);
        if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK)) {
            ok = remove_directory(child, error);
        } else if (g_remove(child) != 0) {
            error = g_strerror(errno);
            ok = false;
        }
        g_free(child);
    }
    g_dir_close(dir);

    if (ok && g_rmdir(path) != 0) {
        error = g_strerror(errno);
        ok = false;
    }
    return ok;
}

} // namespace

const gchar *extensions_directory() {
    if (!extension_root)
        extension_root = g_build_filename(profile_data_dir(), "extensions", nullptr);
    return extension_root;
}

bool extension_has_permission(const gchar *id, const gchar *permission) {
    if (!id || !permission)
        return false;
    const ExtensionInfo *info = find_extension(id);
    return info && has_permission(*info, permission);
}

void extensions_register_scheme(WebKitWebContext *context) {
    if (!context)
        return;
    if (g_object_get_data(G_OBJECT(context), "kite-ext-scheme-registered"))
        return;
    webkit_web_context_register_uri_scheme(context, "kite-ext", on_extension_request, nullptr, nullptr);
    g_object_set_data(G_OBJECT(context), "kite-ext-scheme-registered", GINT_TO_POINTER(1));
}

void close_extension_popovers() {
    if (popup_popover) {
        gtk_widget_destroy(popup_popover);
        popup_popover = nullptr;
    }
    if (toolbar_popover) {
        gtk_widget_destroy(toolbar_popover);
        toolbar_popover = nullptr;
    }
}

void extensions_reload() {
    if (!pending_replies)
        pending_replies = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, pending_reply_free);

    for (auto &entry : alarms) g_source_remove(entry.second.timer);
    alarms.clear();
    menus.clear();
    session_storage.clear();
    close_extension_popovers();
    clear_background_hosts();
    clear_dnr_filters();
    clear_injections();
    dnr_rulesets_by_ext.clear();
    action_states.clear();
    loaded_extensions.clear();

    const gchar *root = extensions_directory();
    g_mkdir_with_parents(root, 0700);

    GDir *dir = g_dir_open(root, 0, nullptr);
    if (!dir)
        return;

    const gchar *name = nullptr;
    while ((name = g_dir_read_name(dir))) {
        if (name[0] == '.' || !valid_identifier(name))
            continue;

        gchar *path = g_build_filename(root, name, nullptr);
        if (!g_file_test(path, G_FILE_TEST_IS_DIR)) {
            g_free(path);
            continue;
        }

        gchar *manifest_path = g_build_filename(path, "manifest.json", nullptr);
        if (!g_file_test(manifest_path, G_FILE_TEST_IS_REGULAR)) {
            g_free(manifest_path);
            g_free(path);
            continue;
        }

        ExtensionInfo info;
        info.id = name;
        g_autofree gchar *token = g_uuid_string_random();
        info.token = token;
        info.path = path;

        std::vector<ContentScriptSpec> scripts;
        std::vector<DnrRulesetSpec> dnr_rulesets;
        info.valid = parse_manifest(manifest_path, info, scripts, dnr_rulesets);
        if (!dnr_rulesets.empty())
            dnr_rulesets_by_ext[info.id] = std::move(dnr_rulesets);

        gchar *disabled_path = g_build_filename(path, "disabled", nullptr);
        bool disabled = g_file_test(disabled_path, G_FILE_TEST_EXISTS);
        g_free(disabled_path);
        info.enabled = info.valid && !disabled;
        load_extension_package_meta(info.id, info.signature_verified, info.signature_algorithm);
        g_autoptr(GKeyFile) access = g_key_file_new();
        g_key_file_load_from_file(access, (storage_file_path(info.id) + ".access").c_str(), G_KEY_FILE_NONE, nullptr);
        info.incognito = g_key_file_get_boolean(access, "access", "incognito", nullptr);
        for (auto &site : info.sites) {
            g_autofree gchar *key = g_compute_checksum_for_string(G_CHECKSUM_SHA256, site.c_str(), -1);
            if (g_key_file_get_boolean(access, "withheld", key, nullptr))
                info.withheld.push_back(site);
        }

        if (info.name.empty())
            info.name = name;
        if (info.enabled) {
            inject_extension_page_bridge(info);
            for (auto &spec : scripts) {
                auto &matches = spec.matches;
                matches.erase(std::remove_if(matches.begin(), matches.end(), [&](const auto &site) {
                    return std::find(info.withheld.begin(), info.withheld.end(), site) != info.withheld.end();
                }), matches.end());
            }
            if (!scripts.empty()) {
                inject_content_scripts(info, scripts, adblock_content_manager());
                if (info.incognito)
                    inject_content_scripts(info, scripts, adblock_private_content_manager());
            }
        }

        loaded_extensions.push_back(info);
        g_free(manifest_path);
        g_free(path);
    }
    g_dir_close(dir);

    std::sort(loaded_extensions.begin(), loaded_extensions.end(), [](const ExtensionInfo &a, const ExtensionInfo &b) {
        return g_ascii_strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    for (auto &info : loaded_extensions) {
        if (info.enabled) {
            compile_extension_dnr(info);
            if (info.has_background())
                create_background_host(info);
        }
    }

    g_print("[Kite] Loaded %zu extension(s).\n", loaded_extensions.size());
}

void extensions_init(WebKitWebContext *context) {
    if (context)
        web_context = context;
    if (!web_context)
        web_context = app_webkit_context();
    if (!pending_replies)
        pending_replies = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, pending_reply_free);

    g_mkdir_with_parents(extensions_directory(), 0700);
    g_mkdir_with_parents(profile_extension_storage_dir(), 0700);
    extensions_register_scheme(web_context);
    extensions_reload();
}

std::vector<ExtensionInfo> extensions_list() {
    auto list = loaded_extensions;
    for (auto &info : list) {
        info.token.clear();
        info.diagnostics += "DNR: " + std::to_string(info.dnr_rule_count) + " translated, " +
                            (active_dnr_filters.count(info.id) ? "filter active" : "no active filter");
    }
    return list;
}

bool extensions_change_access(const std::string &id, const std::string &site) {
    auto *info = find_extension(id);
    if (!info || (!site.empty() && std::find(info->sites.begin(), info->sites.end(), site) == info->sites.end()))
        return false;
    auto path = storage_file_path(id) + ".access";
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_key_file_load_from_file(file, path.c_str(), G_KEY_FILE_NONE, nullptr);
    g_autofree gchar *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, site.c_str(), -1);
    const char *group = site.empty() ? "access" : "withheld";
    const char *key = site.empty() ? "incognito" : hash;
    g_key_file_set_boolean(file, group, key, !g_key_file_get_boolean(file, group, key, nullptr));
    if (!g_key_file_save_to_file(file, path.c_str(), nullptr)) return false;
    extensions_reload();
    return true;
}

bool install_extension_staged(const gchar *source_dir, const std::string &forced_id,
                              bool signature_verified, const std::string &key_algorithm,
                              std::string *error, bool review) {
    std::string ignored;
    std::string &message = error ? *error : ignored;
    message.clear();

    if (!source_dir || !*source_dir) {
        message = "Choose an extension folder first.";
        return false;
    }

    gchar *source = g_canonicalize_filename(source_dir, nullptr);
    gchar *manifest_path = g_build_filename(source, "manifest.json", nullptr);
    if (!g_file_test(manifest_path, G_FILE_TEST_IS_REGULAR)) {
        message = "The selected folder does not contain a manifest.json file.";
        g_free(manifest_path);
        g_free(source);
        return false;
    }

    std::string id;
    if (!forced_id.empty()) {
        if (!valid_identifier(forced_id)) {
            message = "Invalid extension identifier.";
            g_free(manifest_path);
            g_free(source);
            return false;
        }
        id = forced_id;
    } else {
        g_autofree gchar *basename = g_path_get_basename(source);
        id = sanitize_identifier(basename);
        if (id.empty() || id.front() == '.')
            id = "extension";
    }

    g_autofree gchar *destination = extension_path(id);
    g_autofree gchar *stage = g_build_filename(extensions_directory(), ".install-XXXXXX", nullptr);
    g_free(manifest_path);
    if (g_str_has_prefix(stage, (std::string(source) + "/").c_str()) || !strcmp(source, "/") ||
        !g_mkdtemp(stage)) {
        message = "Cannot stage this extension. Choose a separate source directory.";
        g_free(source);
        return false;
    }
    bool copied = copy_directory(source, stage, message);
    g_free(source);
    auto cleanup = [&]() {
        std::error_code ec;
        std::filesystem::remove_all(stage, ec);
    };
    ExtensionInfo probe;
    std::vector<ContentScriptSpec> scripts;
    std::vector<DnrRulesetSpec> rules;
    if (!copied || !parse_manifest((std::string(stage) + "/manifest.json").c_str(), probe, scripts, rules)) {
        if (copied)
            message = probe.error;
        cleanup();
        return false;
    }
    bool update = g_file_test(destination, G_FILE_TEST_EXISTS);
    bool existing_verified = false;
    std::string existing_algorithm;
    load_extension_package_meta(id, existing_verified, existing_algorithm);
    const ExtensionInfo *existing = find_extension(id);
    if (update && !signature_verified && existing_verified && !review) {
        message = "Refusing to replace verified CRX3 extension '" + id + "' with an unsigned package.";
        cleanup();
        return false;
    }
    if (update && (!review || !existing)) {
        message = "Extension destination already exists: " + id;
        cleanup();
        return false;
    }
    if (review) {
        const bool downgrade_to_unsigned = update && existing_verified && !signature_verified;
        std::string summary = probe.name + " " + probe.version + "\nPackage ID: " + id;
        if (signature_verified) {
            summary += "\nVerified CRX3 signature (" +
                       (key_algorithm.empty() ? std::string("verified publisher key") : key_algorithm) + ").";
            if (update && existing_verified) {
                summary += "\nUpdates " + existing->name +
                           " from the same verified publisher key and preserves its stored data and access.";
            } else if (update) {
                summary += "\nReplaces unsigned extension " + existing->name +
                           " and inherits its stored data and access.";
            }
        } else if (downgrade_to_unsigned) {
            summary += "\nWARNING: Unsigned local package attempting to replace verified CRX3 extension \"" +
                       existing->name + "\"!";
            summary += "\nPublisher signatures are NOT verified for this folder/ZIP. Replacing will remove "
                       "CRX3 signature verification and inherit stored data and access.";
        } else {
            summary += "\nUnsigned local package. Publisher signatures are not verified.";
            if (update)
                summary += "\nReplaces " + existing->name + " and inherits its stored data and access.";
        }
        for (auto &permission : probe.permissions)
            summary += "\n• " + permission;
        for (auto &site : probe.sites)
            summary += "\nSite: " + site;

        const char *title = downgrade_to_unsigned
            ? "Replace verified CRX3 extension with unsigned package?"
            : (update ? (signature_verified ? "Update verified CRX3 extension?" : "Update extension?")
                      : (signature_verified ? "Install verified CRX3 extension?" : "Install extension?"));
        GtkWidget *dialog = gtk_message_dialog_new(
            GTK_WINDOW(browser().main_window), GTK_DIALOG_MODAL,
            downgrade_to_unsigned ? GTK_MESSAGE_WARNING : GTK_MESSAGE_QUESTION,
            GTK_BUTTONS_CANCEL, "%s", title);
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", summary.c_str());
        gtk_dialog_add_button(GTK_DIALOG(dialog), update ? "Update" : "Install", GTK_RESPONSE_ACCEPT);
        if (downgrade_to_unsigned)
            gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
        int response = gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
        if (response != GTK_RESPONSE_ACCEPT) {
            message = "Installation cancelled.";
            cleanup();
            return false;
        }
        if (downgrade_to_unsigned) {
            GtkWidget *confirm = gtk_message_dialog_new(
                GTK_WINDOW(browser().main_window), GTK_DIALOG_MODAL,
                GTK_MESSAGE_WARNING, GTK_BUTTONS_CANCEL,
                "Confirm unsigned replacement of verified CRX3 extension?");
            gtk_message_dialog_format_secondary_text(
                GTK_MESSAGE_DIALOG(confirm),
                "\"%s\" (%s) is currently signature-verified. Replacing it with an unsigned local package "
                "grants the unverified code access to its existing storage and permissions.",
                existing->name.c_str(), id.c_str());
            gtk_dialog_add_button(GTK_DIALOG(confirm), "Replace anyway", GTK_RESPONSE_ACCEPT);
            gtk_dialog_set_default_response(GTK_DIALOG(confirm), GTK_RESPONSE_CANCEL);
            int confirm_resp = gtk_dialog_run(GTK_DIALOG(confirm));
            gtk_widget_destroy(confirm);
            if (confirm_resp != GTK_RESPONSE_ACCEPT) {
                message = "Installation cancelled.";
                cleanup();
                return false;
            }
        }
    }
    std::string disabled = std::string(stage) + "/disabled";
    g_remove(disabled.c_str());
    bool preserve_disabled = update && g_file_test((std::string(destination) + "/disabled").c_str(), G_FILE_TEST_EXISTS);
    if ((preserve_disabled && !g_file_set_contents(disabled.c_str(), "", 0, nullptr)) ||
        renameat2(AT_FDCWD, stage, AT_FDCWD, destination, update ? RENAME_EXCHANGE : RENAME_NOREPLACE) != 0) {
        message = g_strerror(errno);
        cleanup();
        return false;
    }
    save_extension_package_meta(id, signature_verified, key_algorithm);
    if (update)
        cleanup();
    extensions_reload();
    return true;
}

bool extensions_install_from_folder(const gchar *source_dir, std::string *error, bool review) {
    return install_extension_staged(source_dir, "", false, "", error, review);
}

bool extensions_install_from_zip(const gchar *zip_path, std::string *error, bool review) {
    std::string ignored;
    std::string &message = error ? *error : ignored;
    message.clear();

    if (!zip_path || !*zip_path) {
        message = "Choose a .zip or .crx file first.";
        return false;
    }

    g_autofree gchar *tmp_root = g_dir_make_tmp("kite-ext-zip-XXXXXX", nullptr);
    if (!tmp_root) {
        message = "Could not create temporary staging directory.";
        return false;
    }

    auto cleanup = [&]() {
        std::error_code ec;
        std::filesystem::remove_all(tmp_root, ec);
    };

    g_autofree gchar *extract_dir = g_build_filename(tmp_root, "payload", nullptr);
    ExtensionPackageInfo pkg_info;
    if (!extract_extension_zip(zip_path, extract_dir, message, &pkg_info)) {
        cleanup();
        return false;
    }

    g_autofree gchar *manifest_path = g_build_filename(extract_dir, "manifest.json", nullptr);
    if (!g_file_test(manifest_path, G_FILE_TEST_IS_REGULAR)) {
        message = "The zip archive does not contain a manifest.json file.";
        cleanup();
        return false;
    }

    std::string target_id;
    if (pkg_info.is_crx3) {
        if (!pkg_info.signature_verified || pkg_info.extension_id.empty()) {
            message = "CRX3 package signature verification failed.";
            cleanup();
            return false;
        }
        target_id = pkg_info.extension_id;
    } else {
        g_autofree gchar *zip_base = g_path_get_basename(zip_path);
        std::string stem = zip_base ? zip_base : "extension";
        if (stem.size() > 4 && g_ascii_strcasecmp(stem.c_str() + stem.size() - 4, ".zip") == 0)
            stem.resize(stem.size() - 4);
        target_id = sanitize_identifier(stem.c_str());
        if (target_id.empty() || target_id.front() == '.')
            target_id = "extension";
    }

    bool ok = install_extension_staged(extract_dir, target_id,
                                       pkg_info.is_crx3 && pkg_info.signature_verified,
                                       pkg_info.key_algorithm, &message, review);
    cleanup();
    return ok;
}

bool extensions_set_enabled(const gchar *id, bool enabled) {
    if (!id || !valid_identifier(id))
        return false;

    gchar *path = extension_path(id);
    if (!g_file_test(path, G_FILE_TEST_IS_DIR)) {
        g_free(path);
        return false;
    }

    gchar *disabled_path = g_build_filename(path, "disabled", nullptr);
    bool ok = enabled ? g_remove(disabled_path) == 0 || !g_file_test(disabled_path, G_FILE_TEST_EXISTS)
                      : g_file_set_contents(disabled_path, "Disabled from kite://extensions\n", -1, nullptr);
    g_free(disabled_path);
    g_free(path);

    if (ok)
        extensions_reload();
    return ok;
}

bool extensions_remove(const gchar *id) {
    if (!id || !valid_identifier(id))
        return false;

    gchar *path = extension_path(id);
    if (!g_file_test(path, G_FILE_TEST_IS_DIR)) {
        g_free(path);
        return false;
    }

    std::string error;
    bool ok = remove_directory(path, error);
    g_free(path);
    if (ok) {
        g_remove((storage_file_path(id) + ".access").c_str());
        g_remove(package_meta_file_path(id).c_str());
        g_remove(storage_file_path(id).c_str());
        g_remove(dnr_dynamic_file_path(id).c_str());
        g_remove(dnr_rulesets_file_path(id).c_str());
        extensions_reload();
    }
    return ok;
}

bool extensions_open_options(const gchar *id) {
    if (!id || !*id)
        return false;
    const ExtensionInfo *info = find_extension(id);
    if (!info || !info->enabled || !info->has_options())
        return false;

    std::string relative = info->options_page;
    while (!relative.empty() && relative.front() == '/')
        relative.erase(relative.begin());
    if (relative.empty())
        return false;

    std::string url = "kite-ext://" + info->id + "/" + relative;
    for (const auto &tab : tabs_list()) {
        if (!tab.incognito && tab.url == url) {
            tab_activate_id(tab.id);
            return true;
        }
    }
    create_new_tab(url.c_str());
    return true;
}

static gboolean on_popup_create(WebKitWebView *, WebKitNavigationAction *action, gpointer) {
    WebKitURIRequest *req = webkit_navigation_action_get_request(action);
    const gchar *uri = req ? webkit_uri_request_get_uri(req) : nullptr;
    if (uri && *uri)
        create_new_tab(uri);
    return TRUE;
}

bool extensions_show_popup(const gchar *id, GtkWidget *relative_to) {
    if (!id || !*id)
        return false;
    const ExtensionInfo *info = find_extension(id);
    if (!info || !info->enabled || !info->has_popup())
        return false;

    GtkWidget *anchor = relative_to ? relative_to : browser().btn_extensions;
    if (!anchor)
        return false;

    close_extension_popovers();

    std::string relative = info->popup_page;
    while (!relative.empty() && relative.front() == '/')
        relative.erase(relative.begin());
    if (relative.empty())
        return false;

    if (!web_context)
        web_context = app_webkit_context();
    extensions_register_scheme(web_context);

    popup_manager = webkit_user_content_manager_new();
    std::string shim = build_shim(*info, "popup");
    std::vector<std::string> allow = {"kite-ext://" + info->id + "/*"};
    std::vector<std::string> block = {"http://*/*", "https://*/*", "file:///*", "kite://*"};
    auto allow_list = cstr_list(allow);
    auto block_list = cstr_list(block);
    WebKitUserScript *shim_script = webkit_user_script_new(
        shim.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
        allow_list.data(), block_list.data());
    if (shim_script) {
        webkit_user_content_manager_add_script(popup_manager, shim_script);
        webkit_user_script_unref(shim_script);
    }

    std::string handler_name = handler_name_for(info->id);
    std::string signal_name = "script-message-with-reply-received::" + handler_name;
    connect_api_handler(popup_manager, signal_name, info->id);
    webkit_user_content_manager_register_script_message_handler_with_reply(
        popup_manager, handler_name.c_str(), nullptr);

    WebKitWebView *view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", web_context,
                                                        "user-content-manager", popup_manager, nullptr));
    g_object_set_data(G_OBJECT(view), "is_incognito", GINT_TO_POINTER(0));
    gtk_widget_set_size_request(GTK_WIDGET(view), 380, 480);

    popup_popover = gtk_popover_new(anchor);
    gtk_popover_set_position(GTK_POPOVER(popup_popover), GTK_POS_BOTTOM);
    gtk_container_add(GTK_CONTAINER(popup_popover), GTK_WIDGET(view));

    g_signal_connect_swapped(view, "close", G_CALLBACK(gtk_widget_destroy), popup_popover);
    g_signal_connect(view, "create", G_CALLBACK(on_popup_create), nullptr);
    g_signal_connect(popup_popover, "closed", G_CALLBACK(gtk_widget_destroy), nullptr);
    g_signal_connect(popup_popover, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer) {
                         popup_popover = nullptr;
                         g_clear_object(&popup_manager);
                     }),
                     nullptr);

    std::string url = "kite-ext://" + info->id + "/" + relative;
    webkit_web_view_load_uri(view, url.c_str());

    gtk_widget_show_all(popup_popover);
    if (gtk_widget_get_realized(anchor))
        gtk_popover_popup(GTK_POPOVER(popup_popover));
    return true;
}

void extensions_show_toolbar_popover(GtkWidget *relative_to) {
    GtkWidget *anchor = relative_to ? relative_to : browser().btn_extensions;
    if (!anchor)
        return;

    close_extension_popovers();

    toolbar_popover = gtk_popover_new(anchor);
    gtk_popover_set_position(GTK_POPOVER(toolbar_popover), GTK_POS_BOTTOM);
    g_signal_connect(toolbar_popover, "closed", G_CALLBACK(gtk_widget_destroy), nullptr);
    g_signal_connect(toolbar_popover, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer) {
                         toolbar_popover = nullptr;
                     }),
                     nullptr);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_widget_set_size_request(box, 280, -1);

    int enabled_count = 0;
    for (const auto &ext : loaded_extensions) {
        if (!ext.enabled)
            continue;
        enabled_count++;

        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        std::string label_text = ext.name;
        auto state_it = action_states.find(ext.id);
        if (state_it != action_states.end() && !state_it->second.title.empty())
            label_text = state_it->second.title;
        else if (!ext.popup_title.empty())
            label_text = ext.popup_title;
        if (state_it != action_states.end() && !state_it->second.badge_text.empty())
            label_text += " [" + state_it->second.badge_text + "]";

        if (ext.has_popup()) {
            GtkWidget *btn = gtk_button_new_with_label(label_text.c_str());
            gtk_button_set_relief(GTK_BUTTON(btn), GTK_RELIEF_NONE);
            gtk_widget_set_hexpand(btn, TRUE);
            if (GtkWidget *child = gtk_bin_get_child(GTK_BIN(btn)))
                gtk_widget_set_halign(child, GTK_ALIGN_START);
            g_object_set_data_full(G_OBJECT(btn), "ext-id", g_strdup(ext.id.c_str()), g_free);
            g_object_set_data(G_OBJECT(btn), "ext-anchor", anchor);
            g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *button, gpointer) {
                                 std::string ext_id = (const gchar *)g_object_get_data(G_OBJECT(button), "ext-id");
                                 GtkWidget *target_anchor = (GtkWidget *)g_object_get_data(G_OBJECT(button), "ext-anchor");
                                 close_extension_popovers();
                                 extensions_show_popup(ext_id.c_str(), target_anchor);
                             }),
                             nullptr);
            gtk_box_pack_start(GTK_BOX(row), btn, TRUE, TRUE, 0);
        } else {
            GtkWidget *lbl = gtk_label_new(label_text.c_str());
            gtk_widget_set_halign(lbl, GTK_ALIGN_START);
            gtk_widget_set_hexpand(lbl, TRUE);
            gtk_box_pack_start(GTK_BOX(row), lbl, TRUE, TRUE, 6);
        }

        if (ext.has_options()) {
            GtkWidget *opt_btn = gtk_button_new_with_label("Options");
            gtk_button_set_relief(GTK_BUTTON(opt_btn), GTK_RELIEF_NONE);
            g_object_set_data_full(G_OBJECT(opt_btn), "ext-id", g_strdup(ext.id.c_str()), g_free);
            g_signal_connect(opt_btn, "clicked", G_CALLBACK(+[](GtkButton *button, gpointer) {
                                 std::string ext_id = (const gchar *)g_object_get_data(G_OBJECT(button), "ext-id");
                                 close_extension_popovers();
                                 extensions_open_options(ext_id.c_str());
                             }),
                             nullptr);
            gtk_box_pack_end(GTK_BOX(row), opt_btn, FALSE, FALSE, 0);
        }

        gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    }

    if (enabled_count == 0) {
        GtkWidget *empty = gtk_label_new("No extensions enabled.");
        gtk_widget_set_halign(empty, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(box), empty, FALSE, FALSE, 4);
    }

    gtk_box_pack_start(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 2);

    GtkWidget *manage_btn = gtk_button_new_with_label("Manage extensions…");
    gtk_button_set_relief(GTK_BUTTON(manage_btn), GTK_RELIEF_NONE);
    g_signal_connect(manage_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer) {
                         close_extension_popovers();
                         WebKitWebView *web_view = get_active_webview();
                         if (web_view)
                             webkit_web_view_load_uri(web_view, KITE_EXTENSIONS_URL);
                         else
                             create_new_tab(KITE_EXTENSIONS_URL);
                     }),
                     nullptr);
    gtk_box_pack_start(GTK_BOX(box), manage_btn, FALSE, FALSE, 0);

    gtk_container_add(GTK_CONTAINER(toolbar_popover), box);
    gtk_widget_show_all(toolbar_popover);
    if (gtk_widget_get_realized(anchor))
        gtk_popover_popup(GTK_POPOVER(toolbar_popover));
}

bool extensions_handle_key_press(guint keyval, GdkModifierType state, GtkWidget *popover_anchor) {
    guint norm_key = keyval == GDK_KEY_ISO_Left_Tab ? GDK_KEY_Tab : gdk_keyval_to_lower(keyval);
    unsigned int mods = static_cast<unsigned int>(state);

    for (const auto &ext : loaded_extensions) {
        if (!ext.enabled)
            continue;
        for (const auto &cmd : ext.commands) {
            ExtensionShortcut parsed = parse_extension_shortcut(cmd.shortcut);
            if (!parsed.valid || parsed.keyval != norm_key || parsed.modifiers != mods)
                continue;
            if (cmd.name == "_execute_action" || cmd.name == "_execute_browser_action") {
                if (ext.has_popup())
                    extensions_show_popup(ext.id.c_str(), popover_anchor);
                return true;
            }
            emit_event_to_background(ext.id, "commands.onCommand", js_string(cmd.name));
            return true;
        }
    }
    return false;
}

void extensions_tab_event(WebKitWebView *view, const char *event) {
    if (loaded_extensions.empty()) return;
    KiteTabInfo tab;
    tab.id = tab_id_for_webview(view);
    tab.incognito = webview_is_incognito(view);
    for (auto &candidate : tabs_list())
        if (candidate.id == tab.id) tab = candidate;
    const auto id = std::to_string(tab.id);
    std::string name(event);
    for (auto &info : loaded_extensions) {
        if (!info.enabled || !info.has_background() || (tab.incognito && !info.incognito)) continue;
        if (name.rfind("webNavigation.", 0) == 0) {
            if (has_permission(info, "webNavigation"))
                emit_event_to_background(info.id, name, "[{\"frameId\":0,\"tabId\":" + id +
                    ",\"url\":" + js_string(tab.url) + ",\"timeStamp\":" + std::to_string(g_get_real_time()/1000) + "}]");
            if (name == "webNavigation.onCommitted") continue;
        }
        if (!has_permission(info, "tabs")) continue;
        if (name == "tabs.onCreated") emit_event_to_background(info.id, name, "[" + tab_to_json(tab) + "]");
        else if (name == "tabs.onRemoved")
            emit_event_to_background(info.id, name, "[" + id + ",{\"windowId\":1,\"isWindowClosing\":false}]");
        else if (name == "tabs.onActivated")
            emit_event_to_background(info.id, name, "[{\"tabId\":" + id + ",\"windowId\":1}]");
        else {
            auto status = name == "webNavigation.onCompleted" ? "complete" : "loading";
            emit_event_to_background(info.id, "tabs.onUpdated", "[" + id + ",{\"status\":" + js_string(status) +
                                     ",\"url\":" + js_string(tab.url) + "}," + tab_to_json(tab) + "]");
        }
    }
}

void extensions_page_menu(WebKitWebView *view, WebKitContextMenu *menu, WebKitHitTestResult *hit) {
    const char *uri = webkit_web_view_get_uri(view);
    if (!uri || !(g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://"))) return;
    for (auto &[key, title] : menus) {
        auto *info = find_extension(key.first);
        if (!info || (webview_is_incognito(view) && !info->incognito)) continue;
        std::string details = "[{\"menuItemId\":" + js_string(key.second) + ",\"pageUrl\":" + js_string(uri);
        if (webkit_hit_test_result_context_is_link(hit))
            details += ",\"linkUrl\":" + js_string(webkit_hit_test_result_get_link_uri(hit));
        details += "},{\"id\":" + std::to_string(tab_id_for_webview(view)) + "}]";
        g_autoptr(GSimpleAction) action = g_simple_action_new("extension-menu", nullptr);
        g_signal_connect_data(action, "activate", G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer data) {
            auto &args = *static_cast<ExtensionKey *>(data);
            emit_event_to_background(args.first, "contextMenus.onClicked", args.second);
        }), new ExtensionKey(key.first, details), [](gpointer data, GClosure *) { delete static_cast<ExtensionKey *>(data); },
        G_CONNECT_DEFAULT);
        webkit_context_menu_append(menu, webkit_context_menu_item_new_from_gaction(G_ACTION(action),
                                    (info->name + " · " + title).c_str(), nullptr));
    }
}
