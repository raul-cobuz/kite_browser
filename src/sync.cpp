#include "sync.h"
#include "sync_crypto.h"
#include <gio/gio.h>
#include <map>

#include <algorithm>

#include <glib/gstdio.h>
#include <jsc/jsc.h>

#include <cerrno>
#include <string>
#include <vector>

#include "history.h"
#include "settings.h"

namespace {

constexpr const char *kSyncFile = "kite-sync.json";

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

bool json_number(JSCValue *object, const char *property, double *result) {
    if (!object)
        return false;
    JSCValue *value = jsc_value_object_get_property(object, property);
    bool ok = value && jsc_value_is_number(value);
    if (ok)
        *result = jsc_value_to_double(value);
    if (value)
        g_object_unref(value);
    return ok;
}

bool json_bool(JSCValue *object, const char *property, bool *result) {
    if (!object)
        return false;
    JSCValue *value = jsc_value_object_get_property(object, property);
    bool ok = value && jsc_value_is_boolean(value);
    if (ok)
        *result = jsc_value_to_boolean(value) != FALSE;
    if (value)
        g_object_unref(value);
    return ok;
}

void append_escaped(GString *out, const std::string &text) {
    g_string_append_c(out, '"');
    for (unsigned char c : text) {
        switch (c) {
        case '"':
            g_string_append(out, "\\\"");
            break;
        case '\\':
            g_string_append(out, "\\\\");
            break;
        case '\b':
            g_string_append(out, "\\b");
            break;
        case '\f':
            g_string_append(out, "\\f");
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
    g_string_append_c(out, '"');
}

void append_string_field(GString *out, const char *name, const std::string &value) {
    g_string_append_c(out, '"');
    g_string_append(out, name);
    g_string_append(out, "\":");
    append_escaped(out, value);
}

void append_bool_field(GString *out, const char *name, bool value) {
    g_string_append_printf(out, "\"%s\":%s", name, value ? "true" : "false");
}

// Returns the settings object from an existing sync file, or "" when the file
// is missing, unreadable or has no usable settings block.
std::string existing_settings_json(const std::string &previous) {
    if (previous.empty())
        return "";
    const char *contents = previous.c_str();
    JSCContext *context = jsc_context_new();
    JSCValue *root = jsc_value_new_from_json(context, contents);
    std::string result;
    if (root && jsc_value_is_object(root)) {
        JSCValue *settings = jsc_value_object_get_property(root, "settings");
        if (settings && jsc_value_is_object(settings)) {
            gchar *json = jsc_value_to_json(settings, 0);
            if (json) {
                result = json;
                g_free(json);
            }
        }
        if (settings)
            g_object_unref(settings);
    }
    if (root)
        g_object_unref(root);
    g_object_unref(context);
    return result;
}

} // namespace

const gchar *sync_file_name() {
    return kSyncFile;
}

static std::string serialize_sync(bool include_settings, const std::string &previous) {
    GString *out = g_string_new("{");
    g_string_append_printf(out, "\"format\":1,\"exported_at\":%" G_GINT64_FORMAT ",", g_get_real_time());

    g_string_append(out, "\"bookmarks\":[");
    std::vector<HistoryEntry> bookmarks = bookmarks_list();
    for (size_t i = 0; i < bookmarks.size(); i++) {
        if (i)
            g_string_append_c(out, ',');
        g_string_append_c(out, '{');
        append_string_field(out, "url", bookmarks[i].url);
        g_string_append_c(out, ',');
        append_string_field(out, "title", bookmarks[i].title);
        g_string_append_printf(out, ",\"created\":%" G_GINT64_FORMAT, bookmarks[i].last_visit);
        g_string_append_c(out, '}');
    }
    g_string_append(out, "],");

    g_string_append(out, "\"pins\":[");
    std::vector<PinnedLink> pins = pinned_links_list();
    for (size_t i = 0; i < pins.size(); i++) {
        if (i)
            g_string_append_c(out, ',');
        g_string_append_c(out, '{');
        append_string_field(out, "url", pins[i].url);
        g_string_append_c(out, ',');
        append_string_field(out, "title", pins[i].title);
        g_string_append_c(out, '}');
    }
    g_string_append(out, "],");

    g_string_append(out, "\"history\":[");
    std::vector<HistoryEntry> history = history_recent(G_MAXINT);
    for (size_t i = 0; i < history.size(); i++) {
        if (i)
            g_string_append_c(out, ',');
        g_string_append_c(out, '{');
        append_string_field(out, "url", history[i].url);
        g_string_append_c(out, ',');
        append_string_field(out, "title", history[i].title);
        g_string_append_printf(out, ",\"last_visit\":%" G_GINT64_FORMAT ",\"visit_count\":%d", history[i].last_visit,
                               history[i].visit_count);
        g_string_append_c(out, '}');
    }
    g_string_append(out, "],");

    g_string_append(out, "\"deleted\":[");
    std::vector<SyncDeletion> deletions = sync_deletions();
    for (size_t i = 0; i < deletions.size(); i++) {
        if (i)
            g_string_append_c(out, ',');
        g_string_append_c(out, '{');
        append_string_field(out, "kind", deletions[i].kind);
        g_string_append_c(out, ',');
        append_string_field(out, "url", deletions[i].url);
        g_string_append_printf(out, ",\"deleted_at\":%" G_GINT64_FORMAT, deletions[i].deleted_at);
        g_string_append_c(out, '}');
    }
    g_string_append(out, "],");

    if (include_settings) {
        g_string_append(out, "\"settings\":{");
        append_string_field(out, "homepage", settings_homepage());
        g_string_append_c(out, ',');
        append_string_field(out, "search_engine", settings_search_engine());
        g_string_append_c(out, ',');
        append_bool_field(out, "google_fallback", settings_google_fallback());
        g_string_append_c(out, ',');
        append_bool_field(out, "google_fallback_opt_in", settings_google_fallback());
        g_string_append_c(out, ',');
        append_bool_field(out, "dark_mode", settings_dark_mode());
        g_string_append_c(out, ',');
        append_bool_field(out, "restore_session", settings_restore_session());
        g_string_append_c(out, ',');
        append_bool_field(out, "block_ads", settings_block_ads());
        g_string_append_c(out, ',');
        append_bool_field(out, "strip_tracking_params", settings_strip_tracking_params());
        g_string_append_c(out, ',');
        append_bool_field(out, "clear_on_exit", settings_clear_on_exit());
        g_string_append_printf(out, ",\"updated_at\":%" G_GINT64_FORMAT, settings_saved_at());
        g_string_append(out, "}");
    } else {
        std::string preserved = existing_settings_json(previous);
        g_string_append(out, "\"settings\":");
        g_string_append(out, preserved.empty() ? "{}" : preserved.c_str());
    }
    g_string_append(out, "}");

    std::string bytes(out->str, out->len);
    g_string_free(out, TRUE);
    return bytes;
}

struct Choices {
    std::map<std::pair<std::string, std::string>, bool> incoming;
    bool settings = true;
};

static bool review_changes(JSCValue *root, bool include_settings, SyncReview review, Choices &choices) {
    std::map<std::pair<std::string, std::string>, std::string> titles;
    for (auto &row : bookmarks_list())
        titles[{"bookmarks", row.url}] = row.title;
    for (auto &row : pinned_links_list())
        titles[{"pins", row.url}] = row.title;
    std::vector<SyncConflict> conflicts;
    std::vector<std::pair<std::string, std::string>> keys;
    for (const char *section : {"bookmarks", "pins", "deleted"}) {
        g_autoptr(JSCValue) rows = jsc_value_object_get_property(root, section);
        if (!rows || !jsc_value_is_array(rows))
            continue;
        g_autoptr(JSCValue) length = jsc_value_object_get_property(rows, "length");
        int count = jsc_value_to_int32(length);
        for (int i = 0; i < count; ++i) {
            g_autoptr(JSCValue) entry = jsc_value_object_get_property_at_index(rows, i);
            if (!entry || !jsc_value_is_object(entry))
                continue;
            auto url = json_string(entry, "url");
            if (g_str_equal(section, "deleted")) {
                auto kind = json_string(entry, "kind");
                double when = 0;
                if (!json_number(entry, "deleted_at", &when))
                    continue;
                gint64 local = 0;
                if (kind == "history")
                    local = url == "*" ? 1 : history_last_visit(url.c_str());
                else if (kind == "bookmark")
                    local = bookmark_created_at(url.c_str());
                else if (kind == "pin" && pinned_link_exists(url.c_str()))
                    local = 1;
                gint64 known = 0;
                if (!local || local > when || (sync_get_deletion(kind.c_str(), url.c_str(), &known) && known >= when))
                    continue;
                conflicts.push_back({kind + " · " + url, "Keep", "Delete"});
                keys.emplace_back("delete-" + kind, url);
                continue;
            }
            auto it = titles.find({section, url});
            auto title = json_string(entry, "title");
            if (it != titles.end() && !title.empty() && title != it->second) {
                conflicts.push_back({std::string(section) + " · " + url, it->second, title});
                keys.emplace_back(section, url);
            }
        }
    }
    g_autoptr(JSCValue) prefs = jsc_value_object_get_property(root, "settings");
    if (include_settings && prefs && jsc_value_is_object(prefs)) {
        double date = 0;
        json_number(prefs, "updated_at", &date);
        std::string local, remote;
        auto compare = [&](const char *name, const std::string &here, const std::string &there) {
            if (!there.empty() && here != there) {
                local += std::string(name) + " = " + here + "\n";
                remote += std::string(name) + " = " + there + "\n";
            }
        };
        compare("Homepage", settings_homepage(), json_string(prefs, "homepage"));
        compare("Search", settings_search_engine(), json_string(prefs, "search_engine"));
        auto flag = [&](const char *name, bool here) {
            bool there = false;
            if (json_bool(prefs, name, &there))
                compare(name, here ? "on" : "off", there ? "on" : "off");
        };
        flag("google_fallback", settings_google_fallback());
        flag("restore_session", settings_restore_session());
        flag("dark_mode", settings_dark_mode());
        flag("block_ads", settings_block_ads());
        flag("strip_tracking_params", settings_strip_tracking_params());
        flag("clear_on_exit", settings_clear_on_exit());
        if (!remote.empty() && (date <= 0 || date > settings_saved_at())) {
            conflicts.push_back({"Settings", local, remote});
            keys.emplace_back("settings", "");
        }
    }
    if (!conflicts.empty() && !review(conflicts))
        return false;
    for (size_t i = 0; i < conflicts.size(); ++i) {
        if (keys[i].first == "settings")
            choices.settings = conflicts[i].use_incoming;
        else
            choices.incoming[keys[i]] = conflicts[i].use_incoming;
    }
    return true;
}

static bool merge_json(const std::string &contents, bool include_settings, SyncResult &stats,
                       std::string *error, SyncProgressCallback progress, gpointer progress_data, SyncReview review) {
    JSCContext *context = jsc_context_new();
    JSCValue *root = jsc_value_new_from_json(context, contents.c_str());
    Choices choices;
    if (!root || !jsc_value_is_object(root) || jsc_value_is_array(root) ||
        (review && !review_changes(root, include_settings, review, choices))) {
        if (error)
            *error = root && !jsc_value_is_array(root) && jsc_value_is_object(root) ? "Sync canceled." : "Invalid sync JSON.";
        g_clear_object(&root);
        g_object_unref(context);
        return false;
    }

    std::vector<SyncDeletion> file_deletions;
    if (!history_transaction_begin()) {
        if (error)
            *error = "Could not start the sync transaction.";
        g_object_unref(root);
        g_object_unref(context);
        return false;
    }
    bool merge_ok = true;
    JSCValue *deleted = jsc_value_object_get_property(root, "deleted");
    if (deleted && jsc_value_is_array(deleted)) {
        JSCValue *length_value = jsc_value_object_get_property(deleted, "length");
        int count = length_value ? jsc_value_to_int32(length_value) : 0;
        if (length_value)
            g_object_unref(length_value);
        for (int i = 0; i < count; i++) {
            JSCValue *entry = jsc_value_object_get_property_at_index(deleted, (guint)i);
            if (!entry || !jsc_value_is_object(entry)) {
                if (entry)
                    g_object_unref(entry);
                continue;
            }
            SyncDeletion item;
            item.kind = json_string(entry, "kind");
            item.url = json_string(entry, "url");
            double deleted_at = 0;
            json_number(entry, "deleted_at", &deleted_at);
            g_object_unref(entry);
            if (item.kind.empty() || item.url.empty() || deleted_at <= 0 || deleted_at >= G_MAXINT64)
                continue;
            item.deleted_at = (gint64)deleted_at;
            auto decision = choices.incoming.find({"delete-" + item.kind, item.url});
            if (decision != choices.incoming.end() && !decision->second)
                continue;
            file_deletions.push_back(item);
            sync_apply_deletion(item.kind.c_str(), item.url.c_str(), item.deleted_at);
        }
    }
    if (deleted)
        g_object_unref(deleted);

    auto file_declares_deletion = [&file_deletions](const char *kind, const char *url) {
        for (const auto &item : file_deletions) {
            if (item.kind == kind && item.url == url)
                return true;
        }
        return false;
    };

    JSCValue *bookmarks = jsc_value_object_get_property(root, "bookmarks");
    if (bookmarks && jsc_value_is_array(bookmarks)) {
        JSCValue *length_value = jsc_value_object_get_property(bookmarks, "length");
        int count = length_value ? jsc_value_to_int32(length_value) : 0;
        if (length_value)
            g_object_unref(length_value);
        for (int i = 0; i < count; i++) {
            JSCValue *entry = jsc_value_object_get_property_at_index(bookmarks, (guint)i);
            if (!entry || !jsc_value_is_object(entry)) {
                if (entry)
                    g_object_unref(entry);
                continue;
            }
            std::string url = json_string(entry, "url");
            std::string title = json_string(entry, "title");
            double created = 0;
            json_number(entry, "created", &created);
            g_object_unref(entry);
            if (url.empty())
                continue;
            gint64 deleted_at = 0;
            if (sync_get_deletion("bookmark", url.c_str(), &deleted_at)) {
                // Keep the deletion unless this bookmark was created after it.
                if (created <= 0 || (gint64)created <= deleted_at)
                    continue;
                sync_clear_deletion("bookmark", url.c_str());
            }
            bool existed = bookmark_exists(url.c_str());
            if (review && existed && !choices.incoming[{"bookmarks", url}])
                continue;
            if (!bookmark_add(url.c_str(), title.c_str())) {
                merge_ok = false;
            } else if (!existed) {
                stats.bookmarks_added++;
            }
        }
    }
    if (bookmarks)
        g_object_unref(bookmarks);

    JSCValue *pins = jsc_value_object_get_property(root, "pins");
    if (pins && jsc_value_is_array(pins)) {
        JSCValue *length_value = jsc_value_object_get_property(pins, "length");
        int count = length_value ? jsc_value_to_int32(length_value) : 0;
        if (length_value)
            g_object_unref(length_value);
        for (int i = 0; i < count; i++) {
            JSCValue *entry = jsc_value_object_get_property_at_index(pins, (guint)i);
            if (!entry || !jsc_value_is_object(entry)) {
                if (entry)
                    g_object_unref(entry);
                continue;
            }
            std::string url = json_string(entry, "url");
            std::string title = json_string(entry, "title");
            g_object_unref(entry);
            if (url.empty())
                continue;
            if (pinned_link_exists(url.c_str())) {
                if (choices.incoming[{"pins", url}] && !pinned_link_add(url.c_str(), title.c_str()))
                    merge_ok = false;
                continue;
            }
            gint64 deleted_at = 0;
            if (sync_get_deletion("pin", url.c_str(), &deleted_at)) {
                if (file_declares_deletion("pin", url.c_str()))
                    continue;
                sync_clear_deletion("pin", url.c_str());
            }
            if (pinned_link_add(url.c_str(), title.c_str()))
                stats.pins_added++;
        }
    }
    if (pins)
        g_object_unref(pins);

    if (merge_ok)
        merge_ok = history_transaction_commit();
    if (!merge_ok)
        history_transaction_rollback();

    JSCValue *history = jsc_value_object_get_property(root, "history");
    if (merge_ok && history && jsc_value_is_array(history)) {
        JSCValue *length_value = jsc_value_object_get_property(history, "length");
        int count = length_value ? jsc_value_to_int32(length_value) : 0;
        if (length_value)
            g_object_unref(length_value);
        gint64 wildcard_deleted_at = 0;
        bool all_hidden = sync_get_deletion("history", "*", &wildcard_deleted_at);
        auto import = [&](int i, int &imported) {
            JSCValue *entry = jsc_value_object_get_property_at_index(history, (guint)i);
            if (!entry || !jsc_value_is_object(entry)) {
                if (entry)
                    g_object_unref(entry);
                return true;
            }
            std::string url = json_string(entry, "url");
            std::string title = json_string(entry, "title");
            double last_visit = 0;
            double visit_count = 0;
            json_number(entry, "last_visit", &last_visit);
            json_number(entry, "visit_count", &visit_count);
            g_object_unref(entry);
            if (url.empty())
                return true;
            gint64 deleted_at = 0;
            bool hidden = sync_get_deletion("history", url.c_str(), &deleted_at);
            gint64 cutoff = deleted_at > wildcard_deleted_at ? deleted_at : wildcard_deleted_at;
            if ((hidden || all_hidden) && (gint64)last_visit <= cutoff)
                return true;
            if (!history_import_entry(url.c_str(), title.c_str(), (gint64)last_visit, (int)visit_count))
                return false;
            imported++;
            return true;
        };

        constexpr int batch_size = 500;
        for (int done = 0; merge_ok && done < count;) {
            merge_ok = history_transaction_begin();
            if (!merge_ok)
                break;
            int end = done + std::min(batch_size, count - done);
            int imported = 0;
            for (int i = done; merge_ok && i < end; i++)
                merge_ok = import(i, imported);
            if (merge_ok)
                merge_ok = history_transaction_commit();
            if (!merge_ok) {
                history_transaction_rollback();
                break;
            }
            stats.history_added += imported;
            done = end;
            if (progress)
                progress("history", done, count, progress_data);
        }
    }
    if (history)
        g_object_unref(history);

    if (!merge_ok) {
        if (error)
            *error = "Could not merge the sync file.";
        g_object_unref(root);
        g_object_unref(context);
        return false;
    }

    if (include_settings && choices.settings) {
        JSCValue *settings = jsc_value_object_get_property(root, "settings");
        if (settings && jsc_value_is_object(settings)) {
            double updated_at = 0;
            bool has_updated_at = json_number(settings, "updated_at", &updated_at);
            bool stale = has_updated_at && updated_at > 0 && (gint64)updated_at <= settings_saved_at();
            if (!stale) {
                std::string homepage = json_string(settings, "homepage");
                bool value = false;
                if (!homepage.empty()) {
                    settings_set_homepage(homepage.c_str());
                    stats.settings_applied = true;
                }
                std::string search_engine = json_string(settings, "search_engine");
                if (!search_engine.empty()) {
                    settings_set_search_engine(search_engine.c_str());
                    stats.settings_applied = true;
                }
                bool opted_in = false;
                if (json_bool(settings, "google_fallback", &value) &&
                    (!value || (json_bool(settings, "google_fallback_opt_in", &opted_in) && opted_in))) {
                    settings_set_google_fallback(value);
                    stats.settings_applied = true;
                }
                if (json_bool(settings, "dark_mode", &value)) {
                    settings_set_dark_mode(value);
                    stats.settings_applied = true;
                }
                if (json_bool(settings, "restore_session", &value)) {
                    settings_set_restore_session(value);
                    stats.settings_applied = true;
                }
                if (json_bool(settings, "block_ads", &value)) {
                    settings_set_block_ads(value);
                    stats.settings_applied = true;
                }
                if (json_bool(settings, "strip_tracking_params", &value)) {
                    settings_set_strip_tracking_params(value);
                    stats.settings_applied = true;
                }
                if (json_bool(settings, "clear_on_exit", &value)) {
                    settings_set_clear_on_exit(value);
                    stats.settings_applied = true;
                }
            }
        }
        if (settings)
            g_object_unref(settings);
    }

    g_object_unref(root);
    g_object_unref(context);

    if (stats.settings_applied)
        save_settings();
    return true;
}

// Filter incoming data before conflict review. On export, take excluded
// categories and their tombstones from the previous snapshot.
static bool select_categories(std::string &json, const std::string &previous, const SyncOptions &options) {
    if (options.bookmarks && options.pins && options.history) return true;
    g_autoptr(JSCContext) context = jsc_context_new();
    g_autoptr(JSCValue) root = jsc_value_new_from_json(context, json.c_str());
    g_autoptr(JSCValue) old = jsc_value_new_from_json(context, previous.empty() ? "{}" : previous.c_str());
    if (!root || !old || !jsc_value_is_object(root) || !jsc_value_is_object(old) ||
        jsc_value_is_array(root) || jsc_value_is_array(old)) return false;
    auto preserve = [&](const char *name) {
        g_autoptr(JSCValue) entries = jsc_value_object_get_property(old, name);
        if (jsc_value_is_undefined(entries)) jsc_value_object_delete_property(root, name);
        else jsc_value_object_set_property(root, name, entries);
    };
    if (!options.bookmarks) preserve("bookmarks");
    if (!options.pins) preserve("pins");
    if (!options.history) preserve("history");
    g_autoptr(JSCValue) deleted = jsc_value_new_from_json(context, "[]");
    unsigned index = 0;
    for (auto *source : {root, old}) {
        g_autoptr(JSCValue) rows = jsc_value_object_get_property(source, "deleted");
        if (!jsc_value_is_array(rows)) continue;
        g_autoptr(JSCValue) length = jsc_value_object_get_property(rows, "length");
        int count = jsc_value_to_int32(length);
        for (int i = 0; i < count; ++i) {
            g_autoptr(JSCValue) row = jsc_value_object_get_property_at_index(rows, i);
            if (!jsc_value_is_object(row)) continue;
            auto kind = json_string(row, "kind");
            bool enabled = (kind == "bookmark" && options.bookmarks) || (kind == "pin" && options.pins) ||
                           (kind == "history" && options.history);
            if (enabled == (source == root)) jsc_value_object_set_property_at_index(deleted, index++, row);
        }
    }
    jsc_value_object_set_property(root, "deleted", deleted);
    g_autofree char *encoded = jsc_value_to_json(root, 0);
    if (!encoded) return false;
    json = encoded;
    return true;
}

static bool process_file(const char *path, bool include_settings, SyncResult *result, std::string *error,
                         const SyncOptions &options, bool write, SyncProgressCallback progress, gpointer data) {
    std::string ignored;
    auto &message = error ? *error : ignored;
    if (!path || !*path) {
        message = "Choose a sync file first.";
        return false;
    }
    bool remote = g_str_has_prefix(path, "davs://");
    g_autoptr(GFile) file = remote ? g_file_new_for_uri(path) : g_file_new_for_path(path);
    g_autoptr(GError) failure = nullptr;
    g_autofree char *etag = nullptr;
    g_autofree char *raw = nullptr;
    gsize length = 0;
    bool exists = g_file_load_contents(file, nullptr, &raw, &length, &etag, &failure);
    if (!exists && (!write || !g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))) {
        message = failure->message;
        return false;
    }
    g_clear_error(&failure);
    std::string previous(raw ? raw : "", length);
    if (encrypted_payload(previous)) {
        if (!decrypt_sync(previous, options.password, message))
            return false;
    } else if (previous.find('\0') != std::string::npos || previous.rfind("KITE-", 0) == 0) {
        message = "Invalid sync file.";
        return false;
    }
    if (options.encrypt && (!options.password || !*options.password)) {
        message = "Enter the sync passphrase.";
        return false;
    }
    if (result) {
        *result = {};
        auto incoming = previous;
        if (exists && !select_categories(incoming, "", options)) {
            message = "Invalid sync JSON.";
            return false;
        }
        if (exists && !merge_json(incoming, include_settings, *result, error, progress, data, options.review))
            return false;
    }
    if (!write)
        return true;
    auto bytes = serialize_sync(include_settings, previous);
    if (!select_categories(bytes, previous, options)) {
        message = "Cannot preserve excluded sync categories.";
        return false;
    }
    if (options.encrypt && !encrypt_sync(bytes, options.password, message))
        return false;
    g_autofree char *dir = g_path_get_dirname(path);
    if (!remote && g_mkdir_with_parents(dir, 0700) != 0) {
        message = g_strerror(errno);
        return false;
    }
    if (!g_file_replace_contents(file, bytes.data(), bytes.size(), etag, FALSE,
            static_cast<GFileCreateFlags>(G_FILE_CREATE_PRIVATE | G_FILE_CREATE_REPLACE_DESTINATION),
            nullptr, nullptr, &failure)) {
        message = failure->message;
        return false;
    }
    return true;
}

bool sync_write_file(const char *path, bool include_settings, std::string *error) {
    return process_file(path, include_settings, nullptr, error, {}, true, nullptr, nullptr);
}

bool sync_merge_file(const char *path, bool include_settings, SyncResult *result, std::string *error,
                     SyncProgressCallback progress, gpointer data) {
    SyncResult fallback;
    return process_file(path, include_settings, result ? result : &fallback, error, {}, false, progress, data);
}

bool sync_folder(const char *folder, bool include_settings, SyncResult *result, std::string *error,
                 const SyncOptions &options, SyncProgressCallback progress, gpointer data) {
    if (!folder || !*folder) {
        if (error)
            *error = "Choose a sync folder first.";
        return false;
    }
    if (g_str_has_prefix(folder, "davs://")) {
        g_autoptr(GFile) directory = g_file_new_for_uri(folder);
        g_autoptr(GFile) child = g_file_get_child(directory, kSyncFile);
        g_autofree char *uri = g_file_get_uri(child);
        return process_file(uri, include_settings, result, error, options, true, progress, data);
    }
    g_autofree char *path = g_build_filename(folder, kSyncFile, nullptr);
    return process_file(path, include_settings, result, error, options, true, progress, data);
}

bool sync_run(const gchar *folder, bool include_settings, SyncResult *result, std::string *error,
              SyncProgressCallback progress, gpointer data) {
    SyncResult fallback;
    return sync_folder(folder, include_settings, result ? result : &fallback, error, {}, progress, data);
}
