#include "extension_dnr.h"

#include <glib.h>
#include <jsc/jsc.h>

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace {

// GDK-compatible modifier mask constants (matches GdkModifierType).
constexpr unsigned int kShiftMask = 1u << 0;
constexpr unsigned int kControlMask = 1u << 2;
constexpr unsigned int kMod1Mask = 1u << 3;

struct WebKitRule {
    int priority = 1;
    bool is_allow = false;
    std::string action_type;
    std::string url_filter;
    bool has_case_sensitive = false;
    bool case_sensitive = false;
    std::vector<std::string> resource_types;
    std::vector<std::string> if_domains;
    std::vector<std::string> unless_domains;
    std::string load_type;
};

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
                g_string_append_c(out, static_cast<gchar>(c));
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

std::string ascii_lower(const std::string &text) {
    g_autofree gchar *lower = g_ascii_strdown(text.c_str(), static_cast<gssize>(text.size()));
    return lower ? std::string(lower) : std::string();
}

std::string trim_copy(const std::string &text) {
    size_t start = 0;
    while (start < text.size() && g_ascii_isspace(text[start]))
        start++;
    size_t end = text.size();
    while (end > start && g_ascii_isspace(text[end - 1]))
        end--;
    return text.substr(start, end - start);
}

std::string get_string(JSCValue *obj, const char *prop) {
    if (!obj || !jsc_value_is_object(obj))
        return "";
    g_autoptr(JSCValue) val = jsc_value_object_get_property(obj, prop);
    if (!val || !jsc_value_is_string(val))
        return "";
    g_autofree gchar *str = jsc_value_to_string(val);
    return str ? std::string(str) : std::string();
}

std::vector<std::string> get_string_array(JSCValue *obj, const char *prop) {
    std::vector<std::string> out;
    if (!obj || !jsc_value_is_object(obj))
        return out;
    g_autoptr(JSCValue) arr = jsc_value_object_get_property(obj, prop);
    if (!arr || !jsc_value_is_array(arr))
        return out;
    g_autoptr(JSCValue) len_val = jsc_value_object_get_property(arr, "length");
    int len = (len_val && jsc_value_is_number(len_val)) ? jsc_value_to_int32(len_val) : 0;
    for (int i = 0; i < len; i++) {
        g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(arr, static_cast<guint>(i));
        if (item && jsc_value_is_string(item)) {
            g_autofree gchar *str = jsc_value_to_string(item);
            if (str && *str)
                out.emplace_back(str);
        }
    }
    return out;
}

std::string map_resource_type(const std::string &chrome_type) {
    if (chrome_type == "main_frame" || chrome_type == "sub_frame")
        return "document";
    if (chrome_type == "stylesheet")
        return "style-sheet";
    if (chrome_type == "script")
        return "script";
    if (chrome_type == "image")
        return "image";
    if (chrome_type == "font")
        return "font";
    if (chrome_type == "xmlhttprequest" || chrome_type == "fetch" || chrome_type == "ping" ||
        chrome_type == "websocket" || chrome_type == "other")
        return "raw";
    if (chrome_type == "media")
        return "media";
    if (chrome_type == "popup")
        return "popup";
    return "";
}

const std::vector<std::string> &all_webkit_resource_types() {
    static const std::vector<std::string> kAll = {
        "document", "style-sheet", "script", "image", "font", "raw", "media", "popup",
    };
    return kAll;
}

void append_unique(std::vector<std::string> &target, const std::string &value) {
    if (!value.empty() && std::find(target.begin(), target.end(), value) == target.end())
        target.push_back(value);
}

std::vector<std::string> normalize_domains(const std::vector<std::string> &domains) {
    std::vector<std::string> out;
    for (const auto &raw : domains) {
        std::string d = ascii_lower(trim_copy(raw));
        if (d.empty())
            continue;
        if (d.front() != '*')
            d.insert(d.begin(), '*');
        append_unique(out, d);
    }
    return out;
}

bool modifies_cookie_removal(JSCValue *action_obj, const char *prop) {
    g_autoptr(JSCValue) arr = jsc_value_object_get_property(action_obj, prop);
    if (!arr || !jsc_value_is_array(arr))
        return false;
    g_autoptr(JSCValue) len_val = jsc_value_object_get_property(arr, "length");
    int len = (len_val && jsc_value_is_number(len_val)) ? jsc_value_to_int32(len_val) : 0;
    for (int i = 0; i < len; i++) {
        g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(arr, static_cast<guint>(i));
        if (!item || !jsc_value_is_object(item))
            continue;
        std::string op = ascii_lower(get_string(item, "operation"));
        std::string header = ascii_lower(get_string(item, "header"));
        if (op == "remove" && (header == "cookie" || header == "set-cookie"))
            return true;
    }
    return false;
}

bool parse_rule(JSCValue *rule_obj, WebKitRule &out) {
    if (!rule_obj || !jsc_value_is_object(rule_obj))
        return false;

    g_autoptr(JSCValue) priority_val = jsc_value_object_get_property(rule_obj, "priority");
    if (priority_val && jsc_value_is_number(priority_val))
        out.priority = jsc_value_to_int32(priority_val);
    else
        out.priority = 1;

    g_autoptr(JSCValue) action_obj = jsc_value_object_get_property(rule_obj, "action");
    if (!action_obj || !jsc_value_is_object(action_obj))
        return false;

    std::string action_type = get_string(action_obj, "type");
    if (action_type == "block") {
        out.action_type = "block";
    } else if (action_type == "allow") {
        out.action_type = "ignore-previous-rules";
        out.is_allow = true;
    } else if (action_type == "upgradeScheme") {
        out.action_type = "make-https";
    } else if (action_type == "redirect") {
        g_autoptr(JSCValue) redirect = jsc_value_object_get_property(action_obj, "redirect");
        if (!jsc_value_is_object(redirect)) return false;
        g_autoptr(JSCValue) transform = jsc_value_object_get_property(redirect, "transform");
        if (!jsc_value_is_object(transform) || get_string(transform, "scheme") != "https") return false;
        g_auto(GStrv) fields = jsc_value_object_enumerate_properties(transform);
        if (!fields || g_strv_length(fields) != 1) return false;
        out.action_type = "make-https";
    } else if (action_type == "modifyHeaders") {
        if (modifies_cookie_removal(action_obj, "requestHeaders") ||
            modifies_cookie_removal(action_obj, "responseHeaders")) {
            out.action_type = "block-cookies";
        } else {
            return false;
        }
    } else {
        return false;
    }

    g_autoptr(JSCValue) cond_obj = jsc_value_object_get_property(rule_obj, "condition");
    if (!cond_obj || !jsc_value_is_object(cond_obj)) {
        out.url_filter = ".*";
        return true;
    }

    std::string regex_filter = get_string(cond_obj, "regexFilter");
    std::string url_filter = get_string(cond_obj, "urlFilter");
    // Dropping an unsupported condition would silently broaden the rule.
    g_auto(GStrv) keys = jsc_value_object_enumerate_properties(cond_obj);
    const std::unordered_set<std::string> supported = {
        "domainType", "urlFilter", "regexFilter", "resourceTypes", "excludedResourceTypes",
        "isUrlFilterCaseSensitive", "initiatorDomains", "domains", "excludedInitiatorDomains",
        "excludedDomains", "requestDomains"
    };
    for (auto key = keys; key && *key; ++key)
        if (!supported.count(*key)) return false;
    if (jsc_value_object_has_property(cond_obj, "requestDomains")) {
        auto domains = get_string_array(cond_obj, "requestDomains");
        if (domains.size() != 1 || !regex_filter.empty() || !url_filter.empty() || domains.front().empty() ||
            domains.front().find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.") != std::string::npos)
            return false;
        url_filter = "||" + domains.front() + "^";
    }
    if (!regex_filter.empty()) {
        out.url_filter = regex_filter;
    } else if (!url_filter.empty()) {
        out.url_filter = dnr_url_filter_to_webkit_regex(url_filter);
    } else {
        out.url_filter = ".*";
    }

    if (jsc_value_object_has_property(cond_obj, "isUrlFilterCaseSensitive")) {
        g_autoptr(JSCValue) cs_val = jsc_value_object_get_property(cond_obj, "isUrlFilterCaseSensitive");
        if (cs_val && jsc_value_is_boolean(cs_val)) {
            out.has_case_sensitive = true;
            out.case_sensitive = jsc_value_to_boolean(cs_val);
        }
    }

    std::vector<std::string> inc_types = get_string_array(cond_obj, "resourceTypes");
    std::vector<std::string> exc_types = get_string_array(cond_obj, "excludedResourceTypes");
    bool has_inc = jsc_value_object_has_property(cond_obj, "resourceTypes") && !inc_types.empty();
    bool has_exc = jsc_value_object_has_property(cond_obj, "excludedResourceTypes") && !exc_types.empty();

    if (has_inc || has_exc) {
        std::vector<std::string> mapped;
        if (has_inc) {
            for (const auto &t : inc_types)
                append_unique(mapped, map_resource_type(t));
        } else {
            mapped = all_webkit_resource_types();
        }
        if (has_exc) {
            std::unordered_set<std::string> excluded;
            for (const auto &t : exc_types) {
                std::string wk = map_resource_type(t);
                if (!wk.empty())
                    excluded.insert(wk);
            }
            mapped.erase(std::remove_if(mapped.begin(), mapped.end(),
                                        [&](const std::string &wk) { return excluded.count(wk) > 0; }),
                         mapped.end());
        }
        if (mapped.empty())
            return false;
        out.resource_types = std::move(mapped);
    }

    std::vector<std::string> raw_if = get_string_array(cond_obj, "initiatorDomains");
    std::vector<std::string> raw_domains = get_string_array(cond_obj, "domains");
    raw_if.insert(raw_if.end(), raw_domains.begin(), raw_domains.end());
    out.if_domains = normalize_domains(raw_if);

    std::vector<std::string> raw_unless = get_string_array(cond_obj, "excludedInitiatorDomains");
    std::vector<std::string> raw_exc_domains = get_string_array(cond_obj, "excludedDomains");
    raw_unless.insert(raw_unless.end(), raw_exc_domains.begin(), raw_exc_domains.end());
    out.unless_domains = normalize_domains(raw_unless);

    // WebKit content blockers reject triggers containing both if-domain and unless-domain.
    if (!out.if_domains.empty() && !out.unless_domains.empty()) {
        std::unordered_set<std::string> excluded(out.unless_domains.begin(), out.unless_domains.end());
        out.if_domains.erase(std::remove_if(out.if_domains.begin(), out.if_domains.end(),
                                            [&](const std::string &d) { return excluded.count(d) > 0; }),
                             out.if_domains.end());
        out.unless_domains.clear();
        if (out.if_domains.empty())
            return false;
    }

    std::string domain_type = get_string(cond_obj, "domainType");
    if (domain_type == "firstParty")
        out.load_type = "first-party";
    else if (domain_type == "thirdParty")
        out.load_type = "third-party";

    return true;
}

bool parse_ruleset_into(const std::string &rules_json, std::vector<WebKitRule> &rules, std::string *error) {
    g_autoptr(JSCContext) context = jsc_context_new();
    g_autoptr(JSCValue) root = jsc_value_new_from_json(context, rules_json.c_str());

    JSCException *ex = jsc_context_get_exception(context);
    if (ex || !root || !jsc_value_is_array(root)) {
        if (error) {
            const char *msg = ex ? jsc_exception_get_message(ex) : nullptr;
            *error = (msg && *msg) ? std::string("Invalid DNR rules JSON: ") + msg
                                   : "DNR rules must be a JSON array.";
        }
        if (ex)
            jsc_context_clear_exception(context);
        return false;
    }

    g_autoptr(JSCValue) len_val = jsc_value_object_get_property(root, "length");
    int len = (len_val && jsc_value_is_number(len_val)) ? jsc_value_to_int32(len_val) : 0;
    for (int i = 0; i < len; i++) {
        g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(root, static_cast<guint>(i));
        WebKitRule rule;
        if (parse_rule(item, rule))
            rules.push_back(std::move(rule));
    }
    return true;
}

void append_json_string_array(std::string &out, const std::vector<std::string> &items) {
    out += "[";
    for (size_t i = 0; i < items.size(); i++) {
        if (i)
            out += ",";
        out += js_string(items[i]);
    }
    out += "]";
}

std::string serialize_webkit_rules(std::vector<WebKitRule> &rules) {
    std::stable_sort(rules.begin(), rules.end(), [](const WebKitRule &a, const WebKitRule &b) {
        if (a.priority != b.priority)
            return a.priority < b.priority;
        return !a.is_allow && b.is_allow;
    });

    std::string out = "[";
    for (size_t i = 0; i < rules.size(); i++) {
        if (i)
            out += ",";
        const WebKitRule &r = rules[i];
        out += "{\"trigger\":{\"url-filter\":";
        out += js_string(r.url_filter);
        if (r.has_case_sensitive) {
            out += ",\"url-filter-is-case-sensitive\":";
            out += r.case_sensitive ? "true" : "false";
        }
        if (!r.resource_types.empty()) {
            out += ",\"resource-type\":";
            append_json_string_array(out, r.resource_types);
        }
        if (!r.if_domains.empty()) {
            out += ",\"if-domain\":";
            append_json_string_array(out, r.if_domains);
        } else if (!r.unless_domains.empty()) {
            out += ",\"unless-domain\":";
            append_json_string_array(out, r.unless_domains);
        }
        if (!r.load_type.empty()) {
            out += ",\"load-type\":[";
            out += js_string(r.load_type);
            out += "]";
        }
        out += "},\"action\":{\"type\":";
        out += js_string(r.action_type);
        out += "}}";
    }
    out += "]";
    return out;
}

unsigned int named_keyval(const std::string &token) {
    std::string lower = ascii_lower(token);
    if (lower.size() == 1) {
        unsigned char c = static_cast<unsigned char>(lower[0]);
        if (g_ascii_isalnum(c))
            return c;
        return 0;
    }

    if (lower[0] == 'f' && lower.size() >= 2 && lower.size() <= 3) {
        bool all_digits = true;
        for (size_t i = 1; i < lower.size(); i++) {
            if (!g_ascii_isdigit(lower[i])) {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            int n = std::stoi(lower.substr(1));
            if (n >= 1 && n <= 12)
                return 0xffbeu + static_cast<unsigned int>(n - 1);
        }
    }

    if (lower == "comma")
        return 0x2cu;
    if (lower == "period")
        return 0x2eu;
    if (lower == "space")
        return 0x20u;
    if (lower == "tab")
        return 0xff09u;
    if (lower == "enter" || lower == "return")
        return 0xff0du;
    if (lower == "escape" || lower == "esc")
        return 0xff1bu;
    if (lower == "home")
        return 0xff50u;
    if (lower == "left")
        return 0xff51u;
    if (lower == "up")
        return 0xff52u;
    if (lower == "right")
        return 0xff53u;
    if (lower == "down")
        return 0xff54u;
    if (lower == "pageup" || lower == "page_up")
        return 0xff55u;
    if (lower == "pagedown" || lower == "page_down")
        return 0xff56u;
    if (lower == "end")
        return 0xff57u;
    if (lower == "insert")
        return 0xff63u;
    if (lower == "delete")
        return 0xffffu;
    if (lower == "medianexttrack")
        return 0x1008ff17u;
    if (lower == "mediaplaypause")
        return 0x1008ff14u;
    if (lower == "mediaprevtrack")
        return 0x1008ff16u;
    if (lower == "mediastop")
        return 0x1008ff15u;
    return 0;
}

bool is_unmodified_allowed_key(unsigned int keyval) {
    return (keyval >= 0xffbeu && keyval <= 0xffc9u) ||
           (keyval >= 0x1008ff14u && keyval <= 0x1008ff17u);
}

} // namespace

std::string dnr_url_filter_to_webkit_regex(const std::string &url_filter) {
    if (url_filter.empty())
        return ".*";

    size_t pos = 0;
    size_t end = url_filter.size();
    std::string out;

    if (url_filter.rfind("||", 0) == 0) {
        out += "^[^:]+://([^/]+\\.)?";
        pos = 2;
    } else if (url_filter.front() == '|') {
        out += "^";
        pos = 1;
    }

    bool anchor_end = false;
    if (end > pos && url_filter[end - 1] == '|') {
        anchor_end = true;
        end--;
    }

    for (size_t i = pos; i < end; i++) {
        char c = url_filter[i];
        if (c == '*') {
            out += ".*";
        } else if (c == '^') {
            out += "[^a-zA-Z0-9_.%-]";
        } else if (c == '.' || c == '+' || c == '?' || c == '(' || c == ')' || c == '[' || c == ']' ||
                   c == '{' || c == '}' || c == '\\' || c == '$' || c == '|') {
            out.push_back('\\');
            out.push_back(c);
        } else {
            out.push_back(c);
        }
    }

    if (anchor_end)
        out += "$";
    if (out.empty())
        return ".*";
    return out;
}

std::string dnr_rules_to_webkit_json(const std::string &rules_json, size_t *translated_count, std::string *error) {
    if (translated_count)
        *translated_count = 0;
    if (error)
        error->clear();

    std::vector<WebKitRule> rules;
    if (!parse_ruleset_into(rules_json, rules, error))
        return "";

    if (translated_count)
        *translated_count = rules.size();
    return serialize_webkit_rules(rules);
}

std::string dnr_merge_and_translate(const std::vector<std::string> &rulesets_json, size_t *translated_count,
                                    std::string *error) {
    if (translated_count)
        *translated_count = 0;
    if (error)
        error->clear();

    std::vector<WebKitRule> rules;
    for (const auto &ruleset : rulesets_json) {
        if (trim_copy(ruleset).empty())
            continue;
        if (!parse_ruleset_into(ruleset, rules, error))
            return "";
    }

    if (translated_count)
        *translated_count = rules.size();
    return serialize_webkit_rules(rules);
}

ExtensionShortcut parse_extension_shortcut(const std::string &shortcut) {
    ExtensionShortcut result;
    std::string trimmed = trim_copy(shortcut);
    if (trimmed.empty())
        return result;

    g_auto(GStrv) parts = g_strsplit(trimmed.c_str(), "+", -1);
    if (!parts)
        return result;

    int count = 0;
    while (parts[count])
        count++;
    if (count == 0)
        return result;

    unsigned int modifiers = 0;
    for (int i = 0; i < count - 1; i++) {
        std::string mod = ascii_lower(trim_copy(parts[i]));
        if (mod == "ctrl" || mod == "control" || mod == "command" || mod == "macctrl")
            modifiers |= kControlMask;
        else if (mod == "shift")
            modifiers |= kShiftMask;
        else if (mod == "alt")
            modifiers |= kMod1Mask;
        else
            return result;
    }

    std::string key_token = trim_copy(parts[count - 1]);
    unsigned int keyval = named_keyval(key_token);
    if (keyval == 0)
        return result;

    if ((modifiers & (kControlMask | kMod1Mask)) == 0 && !is_unmodified_allowed_key(keyval))
        return result;

    result.keyval = keyval;
    result.modifiers = modifiers;
    result.valid = true;
    return result;
}
