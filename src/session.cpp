#include "session.h"

#include <glib/gstdio.h>

#include <cerrno>
#include <utility>

#include "profile.h"

static gchar *session_path() {
    return g_build_filename(profile_config_dir(), "session.ini", nullptr);
}

// Keep the marker through successful checkpoints. A process killed while
// idle still needs to offer its last checkpoint on the next launch.
bool session_begin() {
    g_autofree gchar *path = g_build_filename(profile_config_dir(), "session.dirty", nullptr);
    bool interrupted = g_file_test(path, G_FILE_TEST_EXISTS);
    g_mkdir_with_parents(profile_config_dir(), 0700);
    if (!interrupted && !g_file_set_contents(path, "", 0, nullptr))
        g_printerr("[Kite] Could not mark session open.\n");
    return interrupted;
}

void session_end() {
    g_autofree gchar *path = g_build_filename(profile_config_dir(), "session.dirty", nullptr);
    if (g_remove(path) != 0 && errno != ENOENT)
        g_printerr("[Kite] Could not mark session closed: %s\n", g_strerror(errno));
}

bool session_load(SessionState *state) {
    if (!state)
        return false;
    state->urls.clear();
    state->pinned.clear();
    state->active_index = 0;

    gchar *path = session_path();
    GKeyFile *file = g_key_file_new();
    GError *error = nullptr;
    bool loaded = g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, &error);
    if (!loaded) {
        g_clear_error(&error);
        g_key_file_free(file);
        g_free(path);
        return false;
    }

    gint count = g_key_file_get_integer(file, "session", "count", &error);
    if (error || count <= 0) {
        g_clear_error(&error);
        g_key_file_free(file);
        g_free(path);
        return false;
    }

    for (gint i = 0; i < count; i++) {
        gchar *key = g_strdup_printf("url%d", i);
        gchar *url = g_key_file_get_string(file, "session", key, nullptr);
        g_free(key);
        if (url && *url)
            state->urls.push_back(url);
        g_free(url);

        gchar *pinned_key = g_strdup_printf("pinned%d", i);
        state->pinned.push_back(g_key_file_get_boolean(file, "session", pinned_key, nullptr) != FALSE);
        g_free(pinned_key);
    }
    while (state->pinned.size() < state->urls.size())
        state->pinned.push_back(false);

    if (state->urls.empty()) {
        g_key_file_free(file);
        g_free(path);
        return false;
    }

    gint active = g_key_file_get_integer(file, "session", "active", &error);
    if (error) {
        g_clear_error(&error);
        active = 0;
    }
    state->active_index = CLAMP(active, 0, (gint)state->urls.size() - 1);

    g_key_file_free(file);
    g_free(path);
    return true;
}

bool session_save(const SessionState &state) {
    if (state.urls.empty())
        return session_clear();

    GKeyFile *file = g_key_file_new();
    g_key_file_set_integer(file, "session", "count", (gint)state.urls.size());
    g_key_file_set_integer(file, "session", "active",
                           CLAMP(state.active_index, 0, (gint)state.urls.size() - 1));
    for (size_t i = 0; i < state.urls.size(); i++) {
        gchar *key = g_strdup_printf("url%zu", i);
        g_key_file_set_string(file, "session", key, state.urls[i].c_str());
        g_free(key);
        gchar *pinned_key = g_strdup_printf("pinned%zu", i);
        bool pinned = i < state.pinned.size() && state.pinned[i];
        g_key_file_set_boolean(file, "session", pinned_key, pinned);
        g_free(pinned_key);
    }

    gchar *path = session_path();
    gchar *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);

    gsize length = 0;
    gchar *data = g_key_file_to_data(file, &length, nullptr);
    GError *error = nullptr;
    bool ok = g_file_set_contents(path, data, (gssize)length, &error);
    if (!ok) {
        g_printerr("[Kite] Could not save session: %s\n", error->message);
        g_clear_error(&error);
    } else {
        g_chmod(path, 0600);
    }
    g_free(data);
    g_free(path);
    g_key_file_free(file);
    return ok;
}

bool session_clear() {
    gchar *path = session_path();
    bool ok = g_remove(path) == 0 || errno == ENOENT;
    g_free(path);
    return ok;
}

static bool valid_tab_group(const SavedTabGroup &group) {
    const auto &urls = group.tabs.urls;
    const auto valid_index = [&](int index) {
        return index >= 0 && static_cast<size_t>(index) < urls.size();
    };
    if (group.name.empty() || !g_utf8_validate(group.name.c_str(), -1, nullptr) ||
        !valid_index(group.tabs.active_index) || group.tabs.pinned.size() != urls.size())
        return false;
    for (const auto &url : urls) {
        if (url.empty() || !g_utf8_validate(url.c_str(), -1, nullptr))
            return false;
    }
    return (group.left_index == -1 && group.right_index == -1) ||
           (valid_index(group.left_index) && valid_index(group.right_index) &&
            group.left_index != group.right_index &&
            (group.tabs.active_index == group.left_index || group.tabs.active_index == group.right_index));
}

std::vector<SavedTabGroup> saved_tab_groups() {
    std::vector<SavedTabGroup> groups;
    if (profile_is_guest())
        return groups;

    g_autofree gchar *path = g_build_filename(profile_config_dir(), "tab-groups.ini", nullptr);
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, nullptr))
        return groups;

    g_auto(GStrv) keys = g_key_file_get_groups(file, nullptr);
    for (auto key = keys; *key; ++key) {
        g_autofree gchar *name = g_key_file_get_string(file, *key, "name", nullptr);
        gsize count = 0, pinned_count = 0;
        g_auto(GStrv) urls = g_key_file_get_string_list(file, *key, "urls", &count, nullptr);
        g_autofree gboolean *pinned = g_key_file_get_boolean_list(file, *key, "pinned", &pinned_count, nullptr);
        if (!name || !urls || !pinned || count != pinned_count)
            continue;

        SavedTabGroup group;
        group.name = name;
        group.tabs.urls.assign(urls, urls + count);
        group.tabs.pinned.assign(pinned, pinned + count);
        group.tabs.active_index = g_key_file_get_integer(file, *key, "active", nullptr);
        group.left_index = g_key_file_get_integer(file, *key, "left", nullptr);
        group.right_index = g_key_file_get_integer(file, *key, "right", nullptr);
        if (valid_tab_group(group))
            groups.push_back(std::move(group));
    }
    return groups;
}

bool save_tab_group(const SavedTabGroup &group, std::string &error) {
    if (profile_is_guest() || !valid_tab_group(group)) {
        error = "A tab group needs a name and at least one regular tab in a saved profile.";
        return false;
    }

    g_autofree gchar *path = g_build_filename(profile_config_dir(), "tab-groups.ini", nullptr);
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_autoptr(GError) load_error = nullptr;
    if (!g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, &load_error) &&
        !g_error_matches(load_error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
        error = load_error->message;
        return false;
    }

    // Encode the name so characters such as brackets are safe in a key-file group.
    g_autofree gchar *key = g_base64_encode(reinterpret_cast<const guchar *>(group.name.data()), group.name.size());
    if (g_key_file_has_group(file, key)) {
        error = "A tab group with that name already exists.";
        return false;
    }

    std::vector<const gchar *> urls;
    for (const auto &url : group.tabs.urls)
        urls.push_back(url.c_str());
    std::vector<gboolean> pinned(group.tabs.pinned.begin(), group.tabs.pinned.end());
    g_key_file_set_string(file, key, "name", group.name.c_str());
    g_key_file_set_string_list(file, key, "urls", urls.data(), urls.size());
    g_key_file_set_boolean_list(file, key, "pinned", pinned.data(), pinned.size());
    g_key_file_set_integer(file, key, "active", group.tabs.active_index);
    g_key_file_set_integer(file, key, "left", group.left_index);
    g_key_file_set_integer(file, key, "right", group.right_index);

    if (g_mkdir_with_parents(profile_config_dir(), 0700) != 0) {
        error = g_strerror(errno);
        return false;
    }
    gsize length = 0;
    g_autofree gchar *data = g_key_file_to_data(file, &length, nullptr);
    g_autoptr(GError) write_error = nullptr;
    if (!g_file_set_contents_full(path, data, length,
                                  static_cast<GFileSetContentsFlags>(G_FILE_SET_CONTENTS_CONSISTENT |
                                                                     G_FILE_SET_CONTENTS_DURABLE),
                                  0600, &write_error)) {
        error = write_error->message;
        return false;
    }
    return true;
}
