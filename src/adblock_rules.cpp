#include "adblock_rules.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <jsc/jsc.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>
#include <vector>

#include "ini_store.h"
#include "profile.h"

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxCombinedRules = 45000;

bool valid_host_char(gchar c) {
    return g_ascii_isalnum(c) || c == '.' || c == '-' || c == ':' || c == '_';
}

bool valid_host(const std::string &host) {
    if (host.empty())
        return false;
    for (gchar c : host) {
        if (!valid_host_char(c))
            return false;
    }
    return true;
}

bool valid_domain_name(const std::string &dom) {
    if (dom.empty() || dom.size() > 253 || dom.front() == '.' || dom.back() == '.' ||
        dom.front() == '-' || dom.back() == '-')
        return false;
    bool has_dot = false;
    for (char c : dom) {
        if (c == '.')
            has_dot = true;
        else if (!g_ascii_isalnum(c) && c != '-')
            return false;
    }
    return has_dot;
}

std::string trim_ascii(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && g_ascii_isspace(s[a]))
        ++a;
    size_t b = s.size();
    while (b > a && g_ascii_isspace(s[b - 1]))
        --b;
    return s.substr(a, b - a);
}

std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c >= 0x20 && c < 0x80)
                out.push_back(static_cast<char>(c));
            break;
        }
    }
    return out;
}

std::string domain_to_url_filter(const std::string &domain) {
    std::string escaped;
    for (char c : domain) {
        if (c == '.')
            escaped += "\\.";
        else
            escaped.push_back(c);
    }
    return "^https?://([^/]+\\.)?" + escaped + "[:/]";
}

const char *kDefaultBlockedTypesJson =
    "[\"image\",\"style-sheet\",\"script\",\"font\",\"raw\",\"svg-document\","
    "\"media\",\"websocket\",\"fetch\",\"ping\",\"other\"]";

bool is_allowed_filter_url(const std::string &url) {
    if (!kite_ini::is_safe_url_value(url.c_str()))
        return false;
    if (g_ascii_strncasecmp(url.c_str(), "https://", 8) == 0 ||
        g_ascii_strncasecmp(url.c_str(), "file:///", 8) == 0)
        return true;
    if (g_ascii_strncasecmp(url.c_str(), "http://127.0.0.1", 16) == 0 ||
        g_ascii_strncasecmp(url.c_str(), "http://localhost", 16) == 0 ||
        g_ascii_strncasecmp(url.c_str(), "http://[::1]", 12) == 0)
        return true;
    return false;
}

gchar *filter_lists_ini_path() {
    return g_build_filename(profile_config_dir(), "filter-lists.ini", nullptr);
}

std::string filter_list_cache_path(const std::string &id) {
    g_autofree gchar *dir = g_build_filename(profile_data_dir(), "filter-lists", nullptr);
    g_mkdir_with_parents(dir, 0700);
    g_autofree gchar *p = g_build_filename(dir, (id + ".json").c_str(), nullptr);
    return p ? p : "";
}

std::string filter_list_raw_path(const std::string &id) {
    g_autofree gchar *dir = g_build_filename(profile_data_dir(), "filter-lists", nullptr);
    g_mkdir_with_parents(dir, 0700);
    g_autofree gchar *p = g_build_filename(dir, (id + ".txt").c_str(), nullptr);
    return p ? p : "";
}

bool save_filter_lists_ini(const std::vector<CustomFilterList> &lists, gint64 global_updated_us) {
    g_autoptr(GKeyFile) kf = g_key_file_new();
    g_key_file_set_integer(kf, "meta", "schema_version", 1);
    g_key_file_set_int64(kf, "meta", "last_global_update_us", global_updated_us);
    g_key_file_set_integer(kf, "meta", "count", static_cast<gint>(lists.size()));
    for (size_t i = 0; i < lists.size(); ++i) {
        std::string sec = "list_" + std::to_string(i);
        g_key_file_set_string(kf, sec.c_str(), "id", lists[i].id.c_str());
        g_key_file_set_string(kf, sec.c_str(), "name", lists[i].name.c_str());
        g_key_file_set_string(kf, sec.c_str(), "url", lists[i].url.c_str());
        g_key_file_set_boolean(kf, sec.c_str(), "enabled", lists[i].enabled);
        g_key_file_set_int64(kf, sec.c_str(), "last_updated_us", lists[i].last_updated_us);
        g_key_file_set_int64(kf, sec.c_str(), "rule_count", static_cast<gint64>(lists[i].rule_count));
        g_key_file_set_int64(kf, sec.c_str(), "skipped_count", static_cast<gint64>(lists[i].skipped_count));
        g_key_file_set_string(kf, sec.c_str(), "last_error", lists[i].last_error.c_str());
    }
    g_autofree gchar *path = filter_lists_ini_path();
    std::string err;
    return kite_ini::atomic_write_key_file(path, kf, err);
}

// Extracts individual rule JSON object strings from a validated JSON array.
bool extract_json_rule_objects(const std::string &json_array,
                               TrackingProtectionLevel level,
                               std::vector<std::string> &rules_out,
                               size_t *block_cnt = nullptr,
                               size_t *allow_cnt = nullptr,
                               size_t *cosmetic_cnt = nullptr,
                               std::string *err_out = nullptr) {
    g_autoptr(JSCContext) ctx = jsc_context_new();
    g_autoptr(JSCValue) root = jsc_value_new_from_json(ctx, json_array.c_str());
    if (jsc_context_get_exception(ctx) || !root || !jsc_value_is_array(root)) {
        if (err_out)
            *err_out = "Filter JSON is not a valid JSON array.";
        return false;
    }
    g_autoptr(JSCValue) len_val = jsc_value_object_get_property(root, "length");
    int len = (len_val && jsc_value_is_number(len_val)) ? jsc_value_to_int32(len_val) : 0;
    for (int i = 0; i < len; ++i) {
        g_autoptr(JSCValue) item = jsc_value_object_get_property_at_index(root, static_cast<guint>(i));
        if (!item || !jsc_value_is_object(item))
            continue;
        g_autoptr(JSCValue) trig = jsc_value_object_get_property(item, "trigger");
        g_autoptr(JSCValue) act = jsc_value_object_get_property(item, "action");
        if (!trig || !jsc_value_is_object(trig) || !act || !jsc_value_is_object(act))
            continue;
        g_autoptr(JSCValue) uf = jsc_value_object_get_property(trig, "url-filter");
        g_autoptr(JSCValue) at = jsc_value_object_get_property(act, "type");
        if (!uf || !jsc_value_is_string(uf) || !at || !jsc_value_is_string(at))
            continue;

        g_autofree gchar *at_str = jsc_value_to_string(at);
        std::string action_type = at_str ? at_str : "";
        if (action_type != "block" && action_type != "ignore-previous-rules" &&
            action_type != "css-display-none" && action_type != "block-cookies")
            continue;

        // In Strict mode, promote third-party-only tracker rules to block in all contexts.
        if (level == TrackingProtectionLevel::Strict && action_type == "block") {
            jsc_value_object_delete_property(trig, "load-type");
        }

        g_autofree gchar *serialized = jsc_value_to_json(item, 0);
        if (serialized && *serialized) {
            rules_out.emplace_back(serialized);
            if (action_type == "block" || action_type == "block-cookies") {
                if (block_cnt) ++(*block_cnt);
            } else if (action_type == "ignore-previous-rules") {
                if (allow_cnt) ++(*allow_cnt);
            } else if (action_type == "css-display-none") {
                if (cosmetic_cnt) ++(*cosmetic_cnt);
            }
        }
    }
    return true;
}

const std::vector<const char *> &strict_extra_tracker_domains() {
    static const std::vector<const char *> kStrict = {
        "fingerprintjs.com", "fpjs.io", "api.fpjs.io", "cdn.ravenjs.com",
        "browser.sentry-cdn.com", "bugsnag.com", "datadoghq-browser-agent.com",
        "browser-intake-datadoghq.com", "newrelic.com", "js-agent.newrelic.com",
        "nr-data.net", "bam.nr-data.net", "optimizely.com", "cdn.optimizely.com",
        "launchdarkly.com", "appsflyer.com", "adjust.com", "branch.io", "app.link",
        "onesignal.com", "braze.com", "intercom.io", "widget.intercom.io",
        "drift.com", "js.driftt.com", "hubspot.com", "hs-analytics.net",
        "hs-scripts.com", "pardot.com", "marketo.net", "munchkin.marketo.net",
        "tiktokw.us", "byteoversea.com", "clarity.ms", "c.bing.com",
        "connect.facebook.com", "graph.facebook.com", "pixel.facebook.com",
        "platform.twitter.com", "syndication.twitter.com", "platform.linkedin.com",
    };
    return kStrict;
}

} // namespace

std::string adblock_exception_rules_json(const std::vector<std::string> &hosts) {
    std::set<std::string> unique;
    for (const std::string &host : hosts) {
        gchar *lower = g_ascii_strdown(host.c_str(), -1);
        std::string normalized = lower ? lower : "";
        g_free(lower);
        if (valid_host(normalized))
            unique.insert(normalized);
    }

    std::string json = "[";
    bool first = true;
    for (const std::string &host : unique) {
        if (!first)
            json += ",";
        first = false;
        json += "{\"trigger\":{\"url-filter\":\".*\",\"if-domain\":[\"";
        json += host;
        json += "\"]},\"action\":{\"type\":\"ignore-previous-rules\"}}";
    }
    json += "]";
    return json;
}

CompiledFilterResult adblock_compile_filter_text(const std::string &raw_text, TrackingProtectionLevel level) {
    CompiledFilterResult res;
    std::string trimmed_all = trim_ascii(raw_text);
    if (trimmed_all.empty()) {
        res.error = "Filter list is empty.";
        return res;
    }

    std::vector<std::string> rule_objs;

    // Case 1: Native WebKit Content Blocker JSON array
    if (trimmed_all.front() == '[') {
        std::string err;
        if (!extract_json_rule_objects(trimmed_all, level, rule_objs,
                                       &res.block_rules, &res.allow_rules, &res.cosmetic_rules, &err)) {
            res.error = err;
            return res;
        }
        if (rule_objs.empty()) {
            res.error = "No valid WebKit content-blocker rules found in JSON array.";
            return res;
        }
        res.json_array = "[";
        for (size_t i = 0; i < rule_objs.size(); ++i) {
            if (i > 0)
                res.json_array += ",";
            res.json_array += rule_objs[i];
        }
        res.json_array += "]";
        res.valid = true;
        return res;
    }

    // Case 2: Line-oriented filter list (hosts, domain list, or ABP/uBO rules)
    std::set<std::string> block_domains_all;
    std::set<std::string> block_domains_3p;
    std::set<std::string> allow_domains;
    std::vector<std::string> global_cosmetics;
    std::vector<std::pair<std::string, std::string>> domain_cosmetics;

    size_t pos = 0;
    while (pos <= raw_text.size()) {
        size_t nl = raw_text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? raw_text.substr(pos) : raw_text.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? raw_text.size() + 1 : nl + 1;

        line = trim_ascii(line);
        if (line.empty() || line[0] == '!' || line.rfind("[Adblock", 0) == 0)
            continue;

        // Cosmetic rules: ##.selector or example.com##.selector
        size_t cos_pos = line.find("##");
        if (cos_pos != std::string::npos && line.find("#@#") == std::string::npos &&
            line.find("#?#") == std::string::npos && line.find("#$#") == std::string::npos) {
            std::string dom_part = trim_ascii(line.substr(0, cos_pos));
            std::string sel_part = trim_ascii(line.substr(cos_pos + 2));
            // WebKit requires ASCII-only valid CSS selectors without quotes breaking JSON.
            bool ascii_ok = !sel_part.empty() && sel_part[0] != '+' && sel_part.find(":has(") == std::string::npos &&
                            sel_part.find(":-abp-") == std::string::npos;
            for (unsigned char c : sel_part) {
                if (c < 0x20 || c >= 0x7f)
                    ascii_ok = false;
            }
            if (!ascii_ok) {
                ++res.skipped_lines;
                continue;
            }
            if (dom_part.empty()) {
                global_cosmetics.push_back(sel_part);
                ++res.cosmetic_rules;
            } else if (valid_domain_name(dom_part)) {
                g_autofree gchar *low = g_ascii_strdown(dom_part.c_str(), -1);
                domain_cosmetics.emplace_back(low ? low : dom_part, sel_part);
                ++res.cosmetic_rules;
            } else {
                ++res.skipped_lines;
            }
            continue;
        }

        if (line[0] == '#')
            continue;

        // Hosts file format: 0.0.0.0 tracker.example or 127.0.0.1 tracker.example
        if (line.rfind("0.0.0.0 ", 0) == 0 || line.rfind("0.0.0.0\t", 0) == 0 ||
            line.rfind("127.0.0.1 ", 0) == 0 || line.rfind("127.0.0.1\t", 0) == 0) {
            std::string rest = trim_ascii(line.substr(line.find_first_of(" \t") + 1));
            size_t hash = rest.find('#');
            if (hash != std::string::npos)
                rest = trim_ascii(rest.substr(0, hash));
            g_autofree gchar *low = g_ascii_strdown(rest.c_str(), -1);
            std::string d = low ? low : "";
            if (d == "localhost" || d == "localhost.localdomain" || d == "local" ||
                d == "broadcasthost" || d == "0.0.0.0")
                continue;
            if (valid_domain_name(d)) {
                block_domains_all.insert(d);
            } else {
                ++res.skipped_lines;
            }
            continue;
        }

        // ABP exception: @@||domain.example^
        bool is_allow = false;
        std::string work = line;
        if (work.rfind("@@", 0) == 0) {
            is_allow = true;
            work.erase(0, 2);
        }

        bool third_party_only = false;
        size_t dollar = work.find('$');
        if (dollar != std::string::npos) {
            std::string opts = work.substr(dollar + 1);
            work = work.substr(0, dollar);
            // Reject unsupported modifiers like csp=, redirect=, removeparam=, badfilter
            if (opts.find("csp=") != std::string::npos || opts.find("redirect=") != std::string::npos ||
                opts.find("badfilter") != std::string::npos || opts.find("rewrite=") != std::string::npos) {
                ++res.skipped_lines;
                continue;
            }
            if (opts.find("third-party") != std::string::npos && opts.find("~third-party") == std::string::npos &&
                level != TrackingProtectionLevel::Strict) {
                third_party_only = true;
            }
            if (opts.find("3p") != std::string::npos && opts.find("~3p") == std::string::npos &&
                level != TrackingProtectionLevel::Strict) {
                third_party_only = true;
            }
        }

        if (work.rfind("||", 0) == 0)
            work.erase(0, 2);
        while (!work.empty() && (work.back() == '^' || work.back() == '/'))
            work.pop_back();

        g_autofree gchar *low = g_ascii_strdown(work.c_str(), -1);
        std::string dom = low ? low : "";
        if (valid_domain_name(dom)) {
            if (is_allow)
                allow_domains.insert(dom);
            else if (third_party_only)
                block_domains_3p.insert(dom);
            else
                block_domains_all.insert(dom);
        } else {
            ++res.skipped_lines;
        }
    }

    for (const auto &d : block_domains_all) {
        rule_objs.push_back("{\"trigger\":{\"url-filter\":\"" + json_escape(domain_to_url_filter(d)) +
                            "\",\"resource-type\":" + kDefaultBlockedTypesJson +
                            "},\"action\":{\"type\":\"block\"}}");
        ++res.block_rules;
    }
    for (const auto &d : block_domains_3p) {
        if (block_domains_all.count(d))
            continue;
        rule_objs.push_back("{\"trigger\":{\"url-filter\":\"" + json_escape(domain_to_url_filter(d)) +
                            "\",\"resource-type\":" + kDefaultBlockedTypesJson +
                            ",\"load-type\":[\"third-party\"]},\"action\":{\"type\":\"block\"}}");
        ++res.block_rules;
    }
    if (!global_cosmetics.empty()) {
        // Batch global cosmetic selectors in chunks of 40 so WebKit compiles them fast.
        for (size_t i = 0; i < global_cosmetics.size(); i += 40) {
            std::string joined;
            size_t end = std::min(global_cosmetics.size(), i + 40);
            for (size_t j = i; j < end; ++j) {
                if (j > i)
                    joined += ", ";
                joined += global_cosmetics[j];
            }
            rule_objs.push_back("{\"trigger\":{\"url-filter\":\".*\"},\"action\":{\"type\":\"css-display-none\","
                                "\"selector\":\"" + json_escape(joined) + "\"}}");
        }
    }
    for (const auto &[dom, sel] : domain_cosmetics) {
        rule_objs.push_back("{\"trigger\":{\"url-filter\":\".*\",\"if-domain\":[\"*" + json_escape(dom) +
                            "\"]},\"action\":{\"type\":\"css-display-none\",\"selector\":\"" +
                            json_escape(sel) + "\"}}");
    }
    for (const auto &d : allow_domains) {
        rule_objs.push_back("{\"trigger\":{\"url-filter\":\"" + json_escape(domain_to_url_filter(d)) +
                            "\"},\"action\":{\"type\":\"ignore-previous-rules\"}}");
        ++res.allow_rules;
    }

    if (rule_objs.empty()) {
        res.error = "Filter list contained no supported blocking or cosmetic rules.";
        return res;
    }

    res.json_array = "[";
    size_t cap = std::min(rule_objs.size(), kMaxCombinedRules);
    for (size_t i = 0; i < cap; ++i) {
        if (i > 0)
            res.json_array += ",";
        res.json_array += rule_objs[i];
    }
    res.json_array += "]";
    res.valid = true;
    return res;
}

std::vector<CustomFilterList> filter_lists_load() {
    std::vector<CustomFilterList> out;
    g_autofree gchar *path = filter_lists_ini_path();
    g_autoptr(GKeyFile) kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, nullptr))
        return out;
    int count = CLAMP(g_key_file_get_integer(kf, "meta", "count", nullptr), 0, 100);
    for (int i = 0; i < count; ++i) {
        std::string sec = "list_" + std::to_string(i);
        g_autofree gchar *id = g_key_file_get_string(kf, sec.c_str(), "id", nullptr);
        g_autofree gchar *url = g_key_file_get_string(kf, sec.c_str(), "url", nullptr);
        if (!id || !*id || !url || !*url)
            continue;
        g_autofree gchar *name = g_key_file_get_string(kf, sec.c_str(), "name", nullptr);
        g_autofree gchar *err = g_key_file_get_string(kf, sec.c_str(), "last_error", nullptr);
        CustomFilterList item;
        item.id = id;
        item.name = (name && *name) ? name : url;
        item.url = url;
        item.enabled = g_key_file_get_boolean(kf, sec.c_str(), "enabled", nullptr) != FALSE;
        item.last_updated_us = g_key_file_get_int64(kf, sec.c_str(), "last_updated_us", nullptr);
        item.rule_count = static_cast<size_t>(std::max<gint64>(0, g_key_file_get_int64(kf, sec.c_str(), "rule_count", nullptr)));
        item.skipped_count = static_cast<size_t>(std::max<gint64>(0, g_key_file_get_int64(kf, sec.c_str(), "skipped_count", nullptr)));
        item.last_error = err ? err : "";
        out.push_back(std::move(item));
    }
    return out;
}

gint64 filter_lists_last_global_update_us() {
    g_autofree gchar *path = filter_lists_ini_path();
    g_autoptr(GKeyFile) kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, nullptr))
        return 0;
    return g_key_file_get_int64(kf, "meta", "last_global_update_us", nullptr);
}

void filter_lists_note_global_update() {
    auto lists = filter_lists_load();
    save_filter_lists_ini(lists, g_get_real_time());
}

bool filter_list_add(const std::string &name, const std::string &url, std::string &out_id, std::string &error) {
    std::string clean_url = trim_ascii(url);
    if (!is_allowed_filter_url(clean_url)) {
        error = "Filter list URL must use https:// (or file:/// / localhost for local lists).";
        return false;
    }
    auto lists = filter_lists_load();
    for (const auto &l : lists) {
        if (l.url == clean_url) {
            error = "That filter list URL is already added.";
            return false;
        }
    }
    g_autofree gchar *uuid = g_uuid_string_random();
    CustomFilterList item;
    item.id = uuid ? uuid : std::to_string(g_get_real_time());
    std::string clean_name = trim_ascii(name);
    item.name = clean_name.empty() ? clean_url : clean_name;
    item.url = clean_url;
    item.enabled = true;
    out_id = item.id;
    lists.push_back(std::move(item));
    if (!save_filter_lists_ini(lists, filter_lists_last_global_update_us())) {
        error = "Could not save filter-lists.ini.";
        return false;
    }
    return true;
}

bool filter_list_set_enabled(const std::string &id, bool enabled) {
    auto lists = filter_lists_load();
    bool found = false;
    for (auto &l : lists) {
        if (l.id == id) {
            l.enabled = enabled;
            found = true;
            break;
        }
    }
    return found && save_filter_lists_ini(lists, filter_lists_last_global_update_us());
}

bool filter_list_remove(const std::string &id) {
    auto lists = filter_lists_load();
    auto before = lists.size();
    lists.erase(std::remove_if(lists.begin(), lists.end(),
                               [&](const CustomFilterList &l) { return l.id == id; }),
                lists.end());
    if (lists.size() == before)
        return false;
    g_remove(filter_list_cache_path(id).c_str());
    g_remove(filter_list_raw_path(id).c_str());
    return save_filter_lists_ini(lists, filter_lists_last_global_update_us());
}

bool filter_list_store_fetched_content(const std::string &id,
                                       const std::string &raw_text,
                                       TrackingProtectionLevel level,
                                       std::string &error) {
    auto lists = filter_lists_load();
    CustomFilterList *target = nullptr;
    for (auto &l : lists) {
        if (l.id == id) {
            target = &l;
            break;
        }
    }
    if (!target) {
        error = "Unknown filter list ID.";
        return false;
    }

    CompiledFilterResult compiled = adblock_compile_filter_text(raw_text, level);
    if (!compiled.valid) {
        error = compiled.error;
        target->last_error = compiled.error;
        save_filter_lists_ini(lists, filter_lists_last_global_update_us());
        return false;
    }

    std::string write_err;
    if (!kite_ini::atomic_write_file(filter_list_raw_path(id).c_str(), raw_text.data(), raw_text.size(), write_err) ||
        !kite_ini::atomic_write_file(filter_list_cache_path(id).c_str(),
                                     compiled.json_array.data(), compiled.json_array.size(), write_err)) {
        error = "Could not cache compiled filter list: " + write_err;
        target->last_error = error;
        save_filter_lists_ini(lists, filter_lists_last_global_update_us());
        return false;
    }

    target->last_updated_us = g_get_real_time();
    target->rule_count = compiled.block_rules + compiled.allow_rules + compiled.cosmetic_rules;
    target->skipped_count = compiled.skipped_lines;
    target->last_error.clear();
    save_filter_lists_ini(lists, g_get_real_time());
    return true;
}

void filter_list_record_error(const std::string &id, const std::string &error_msg) {
    auto lists = filter_lists_load();
    for (auto &l : lists) {
        if (l.id == id) {
            l.last_error = error_msg;
            save_filter_lists_ini(lists, filter_lists_last_global_update_us());
            return;
        }
    }
}

std::string filter_lists_build_combined_webkit_json(const std::string &base_filters_json,
                                                    TrackingProtectionLevel level,
                                                    size_t *out_rule_count) {
    std::vector<std::string> all_rules;
    if (!base_filters_json.empty())
        extract_json_rule_objects(base_filters_json, level, all_rules);

    if (level == TrackingProtectionLevel::Strict) {
        for (const char *dom : strict_extra_tracker_domains()) {
            if (all_rules.size() >= kMaxCombinedRules)
                break;
            all_rules.push_back("{\"trigger\":{\"url-filter\":\"" +
                                json_escape(domain_to_url_filter(dom)) +
                                "\",\"resource-type\":" + kDefaultBlockedTypesJson +
                                "},\"action\":{\"type\":\"block\"}}");
        }
    }

    for (const auto &list : filter_lists_load()) {
        if (!list.enabled || all_rules.size() >= kMaxCombinedRules)
            continue;
        std::string raw_file = filter_list_raw_path(list.id);
        g_autofree gchar *raw_contents = nullptr;
        gsize raw_len = 0;
        if (g_file_get_contents(raw_file.c_str(), &raw_contents, &raw_len, nullptr) && raw_contents) {
            CompiledFilterResult c = adblock_compile_filter_text(std::string(raw_contents, raw_len), level);
            if (c.valid)
                extract_json_rule_objects(c.json_array, level, all_rules);
        } else {
            std::string cache_file = filter_list_cache_path(list.id);
            g_autofree gchar *cached = nullptr;
            gsize clen = 0;
            if (g_file_get_contents(cache_file.c_str(), &cached, &clen, nullptr) && cached)
                extract_json_rule_objects(std::string(cached, clen), level, all_rules);
        }
    }

    if (all_rules.size() > kMaxCombinedRules)
        all_rules.resize(kMaxCombinedRules);
    if (out_rule_count)
        *out_rule_count = all_rules.size();

    if (all_rules.empty())
        return "[]";

    std::string out = "[";
    for (size_t i = 0; i < all_rules.size(); ++i) {
        if (i > 0)
            out += ",";
        out += all_rules[i];
    }
    out += "]";
    return out;
}
