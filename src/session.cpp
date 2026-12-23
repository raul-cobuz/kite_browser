#include "session.h"

#include <glib/gstdio.h>

#include <cerrno>
#include <utility>

#include "ini_store.h"
#include "profile.h"

static bool session_baseline_v1_migration(GKeyFile *, std::string &) {
    return true;
}

static kite_ini::MigrationRegistry &session_registry() {
    static kite_ini::MigrationRegistry registry(session_baseline_v1_migration);
    return registry;
}

void session_register_migration(int target_version, const char *name, SessionMigrationFn fn) {
    session_registry().register_migration(target_version, name, fn);
}

int session_schema_version() {
    return session_registry().schema_version();
}

void session_reset_migrations_for_test() {
    session_registry().reset();
}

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

std::vector<SavedTabGroup> session_load_windows() {
    g_autofree gchar *path = session_path();
    g_autoptr(GKeyFile) file = g_key_file_new();
    std::vector<SavedTabGroup> windows;
    int file_version = 0;
    if (kite_ini::load_key_file_with_recovery(path, file, file_version, "session") !=
        kite_ini::LoadStatus::Loaded) {
        return windows;
    }

    kite_ini::MigrationOutcome outcome = session_registry().run(file, file_version, "session");
    if (outcome.any_succeeded) {
        std::string save_err;
        if (!kite_ini::atomic_write_key_file(path, file, save_err))
            g_printerr("[Kite] Could not persist migrated session: %s\n", save_err.c_str());
    }

    g_auto(GStrv) sections = g_key_file_get_groups(file, nullptr);
    for (auto section = sections; *section; ++section) {
        if (!g_str_equal(*section, "session") && !g_str_has_prefix(*section, "window-"))
            continue;
        SavedTabGroup window;
        auto &tabs = window.tabs;
        g_autoptr(GError) count_error = nullptr;
        int count = g_key_file_get_integer(file, *section, "count", &count_error);
        gsize key_count = 0;
        g_auto(GStrv) keys = g_key_file_get_keys(file, *section, &key_count, nullptr);
        if (count_error || count < 1 || static_cast<gsize>(count) > key_count)
            continue;
        for (int i = 0; i < count; ++i) {
            auto suffix = std::to_string(i);
            g_autofree gchar *url = g_key_file_get_string(file, *section, ("url" + suffix).c_str(), nullptr);
            if (!kite_ini::is_safe_url_value(url))
                continue;
            tabs.urls.emplace_back(url);
            tabs.pinned.push_back(g_key_file_get_boolean(file, *section, ("pinned" + suffix).c_str(), nullptr));
            g_autofree gchar *group = g_key_file_get_string(file, *section, ("group" + suffix).c_str(), nullptr);
            tabs.groups.emplace_back((group && g_utf8_validate(group, -1, nullptr)) ? group : "");
        }
        if (tabs.urls.empty())
            continue;
        g_autoptr(GError) active_error = nullptr;
        int active = g_key_file_get_integer(file, *section, "active", &active_error);
        if (active_error)
            active = 0;
        tabs.active_index = CLAMP(active, 0, static_cast<int>(tabs.urls.size()) - 1);
        g_autoptr(GError) left_error = nullptr;
        g_autoptr(GError) right_error = nullptr;
        int left = g_key_file_get_integer(file, *section, "left", &left_error);
        int right = g_key_file_get_integer(file, *section, "right", &right_error);
        if (!left_error && !right_error && left != right && left >= 0 && right >= 0 &&
            left < count && right < count &&
            tabs.urls.size() == static_cast<size_t>(count)) {
            window.left_index = left;
            window.right_index = right;
        }
        windows.push_back(std::move(window));
    }
    return windows;
}

bool session_load(SessionState *state) {
    if (!state)
        return false;
    auto windows = session_load_windows();
    *state = windows.empty() ? SessionState{} : std::move(windows.front().tabs);
    return !state->urls.empty();
}

bool session_save(const SessionState &state) {
    return session_save_windows({SavedTabGroup{"", state}});
}

bool session_save_windows(const std::vector<SavedTabGroup> &windows) {
    GKeyFile *file = g_key_file_new();
    int index = 0;
    for (const auto &window : windows) {
        const auto &state = window.tabs;
        if (state.urls.empty())
            continue;
        std::string name = index == 0 ? "session" : "window-" + std::to_string(index);
        ++index;
        const char *section = name.c_str();
        g_key_file_set_integer(file, section, "count", state.urls.size());
        g_key_file_set_integer(file, section, "active", state.active_index);
        g_key_file_set_integer(file, section, "left", window.left_index);
        g_key_file_set_integer(file, section, "right", window.right_index);
        for (size_t i = 0; i < state.urls.size(); ++i) {
            auto suffix = std::to_string(i);
            g_key_file_set_string(file, section, ("url" + suffix).c_str(), state.urls[i].c_str());
            g_key_file_set_boolean(file, section, ("pinned" + suffix).c_str(), i < state.pinned.size() && state.pinned[i]);
            if (i < state.groups.size() && !state.groups[i].empty())
                g_key_file_set_string(file, section, ("group" + suffix).c_str(), state.groups[i].c_str());
        }
    }
    if (!index) {
        g_key_file_free(file);
        return session_clear();
    }
    g_key_file_set_integer(file, "meta", "schema_version", session_schema_version());
    g_autofree gchar *path = session_path();
    std::string write_err;
    bool ok = kite_ini::atomic_write_key_file(path, file, write_err);
    if (!ok)
        g_printerr("[Kite] Could not save session: %s\n", write_err.c_str());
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
        if (!kite_ini::is_safe_url_value(url.c_str()))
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

    if (!kite_ini::atomic_write_key_file(path, file, error))
        return false;
    return true;
}

namespace {

constexpr size_t kMaxClosedTabs = 25;
constexpr size_t kMaxClosedWindows = 10;

std::vector<ClosedTabEntry> guest_closed_tabs;
std::vector<ClosedWindowEntry> guest_closed_windows;

gchar *closed_history_path() {
    return g_build_filename(profile_config_dir(), "closed-history.ini", nullptr);
}

void load_closed_history_disk(std::vector<ClosedTabEntry> &tabs_out, std::vector<ClosedWindowEntry> &wins_out) {
    tabs_out.clear();
    wins_out.clear();
    g_autofree gchar *path = closed_history_path();
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, nullptr))
        return;

    int tab_count = g_key_file_get_integer(file, "closed_tabs", "count", nullptr);
    tab_count = CLAMP(tab_count, 0, static_cast<int>(kMaxClosedTabs));
    for (int i = 0; i < tab_count; ++i) {
        std::string s = std::to_string(i);
        g_autofree gchar *url = g_key_file_get_string(file, "closed_tabs", ("url" + s).c_str(), nullptr);
        if (!kite_ini::is_safe_url_value(url))
            continue;
        g_autofree gchar *title = g_key_file_get_string(file, "closed_tabs", ("title" + s).c_str(), nullptr);
        gint64 ts = g_key_file_get_int64(file, "closed_tabs", ("at" + s).c_str(), nullptr);
        tabs_out.push_back({url, title ? title : "", ts});
    }

    int win_count = g_key_file_get_integer(file, "closed_windows", "count", nullptr);
    win_count = CLAMP(win_count, 0, static_cast<int>(kMaxClosedWindows));
    for (int w = 0; w < win_count; ++w) {
        std::string sec = "closed_window_" + std::to_string(w);
        if (!g_key_file_has_group(file, sec.c_str()))
            continue;
        int count = g_key_file_get_integer(file, sec.c_str(), "count", nullptr);
        if (count < 1 || count > 200)
            continue;
        ClosedWindowEntry entry;
        entry.closed_at = g_key_file_get_int64(file, sec.c_str(), "at", nullptr);
        auto &tabs = entry.window.tabs;
        for (int i = 0; i < count; ++i) {
            std::string s = std::to_string(i);
            g_autofree gchar *url = g_key_file_get_string(file, sec.c_str(), ("url" + s).c_str(), nullptr);
            if (!kite_ini::is_safe_url_value(url))
                continue;
            tabs.urls.emplace_back(url);
            tabs.pinned.push_back(g_key_file_get_boolean(file, sec.c_str(), ("pinned" + s).c_str(), nullptr) != FALSE);
            g_autofree gchar *group = g_key_file_get_string(file, sec.c_str(), ("group" + s).c_str(), nullptr);
            tabs.groups.emplace_back(group ? group : "");
        }
        if (tabs.urls.empty())
            continue;
        int active = g_key_file_get_integer(file, sec.c_str(), "active", nullptr);
        tabs.active_index = CLAMP(active, 0, static_cast<int>(tabs.urls.size()) - 1);
        int left = g_key_file_get_integer(file, sec.c_str(), "left", nullptr);
        int right = g_key_file_get_integer(file, sec.c_str(), "right", nullptr);
        if (left != right && left >= 0 && right >= 0 &&
            static_cast<size_t>(left) < tabs.urls.size() && static_cast<size_t>(right) < tabs.urls.size()) {
            entry.window.left_index = left;
            entry.window.right_index = right;
        }
        wins_out.push_back(std::move(entry));
    }
}

void save_closed_history_disk(const std::vector<ClosedTabEntry> &tabs, const std::vector<ClosedWindowEntry> &wins) {
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_key_file_set_integer(file, "meta", "schema_version", 1);

    g_key_file_set_integer(file, "closed_tabs", "count", static_cast<gint>(tabs.size()));
    for (size_t i = 0; i < tabs.size(); ++i) {
        std::string s = std::to_string(i);
        g_key_file_set_string(file, "closed_tabs", ("url" + s).c_str(), tabs[i].url.c_str());
        g_key_file_set_string(file, "closed_tabs", ("title" + s).c_str(), tabs[i].title.c_str());
        g_key_file_set_int64(file, "closed_tabs", ("at" + s).c_str(), tabs[i].closed_at);
    }

    g_key_file_set_integer(file, "closed_windows", "count", static_cast<gint>(wins.size()));
    for (size_t w = 0; w < wins.size(); ++w) {
        std::string sec = "closed_window_" + std::to_string(w);
        const auto &win = wins[w].window;
        const auto &st = win.tabs;
        g_key_file_set_int64(file, sec.c_str(), "at", wins[w].closed_at);
        g_key_file_set_integer(file, sec.c_str(), "count", static_cast<gint>(st.urls.size()));
        g_key_file_set_integer(file, sec.c_str(), "active", st.active_index);
        g_key_file_set_integer(file, sec.c_str(), "left", win.left_index);
        g_key_file_set_integer(file, sec.c_str(), "right", win.right_index);
        for (size_t i = 0; i < st.urls.size(); ++i) {
            std::string s = std::to_string(i);
            g_key_file_set_string(file, sec.c_str(), ("url" + s).c_str(), st.urls[i].c_str());
            g_key_file_set_boolean(file, sec.c_str(), ("pinned" + s).c_str(),
                                   i < st.pinned.size() && st.pinned[i]);
            if (i < st.groups.size() && !st.groups[i].empty())
                g_key_file_set_string(file, sec.c_str(), ("group" + s).c_str(), st.groups[i].c_str());
        }
    }

    g_autofree gchar *path = closed_history_path();
    std::string err;
    if (!kite_ini::atomic_write_key_file(path, file, err))
        g_printerr("[Kite] Could not save closed tab history: %s\n", err.c_str());
}

} // namespace

void session_record_closed_tab(const std::string &url, const std::string &title) {
    if (!kite_ini::is_safe_url_value(url.c_str()))
        return;
    ClosedTabEntry item{url, title, g_get_real_time()};
    if (profile_is_guest()) {
        guest_closed_tabs.insert(guest_closed_tabs.begin(), std::move(item));
        if (guest_closed_tabs.size() > kMaxClosedTabs)
            guest_closed_tabs.resize(kMaxClosedTabs);
        return;
    }
    std::vector<ClosedTabEntry> tabs;
    std::vector<ClosedWindowEntry> wins;
    load_closed_history_disk(tabs, wins);
    tabs.insert(tabs.begin(), std::move(item));
    if (tabs.size() > kMaxClosedTabs)
        tabs.resize(kMaxClosedTabs);
    save_closed_history_disk(tabs, wins);
}

std::vector<ClosedTabEntry> session_closed_tabs() {
    if (profile_is_guest())
        return guest_closed_tabs;
    std::vector<ClosedTabEntry> tabs;
    std::vector<ClosedWindowEntry> wins;
    load_closed_history_disk(tabs, wins);
    return tabs;
}

bool session_pop_closed_tab(size_t index, ClosedTabEntry &out) {
    if (profile_is_guest()) {
        if (index >= guest_closed_tabs.size())
            return false;
        out = std::move(guest_closed_tabs[index]);
        guest_closed_tabs.erase(guest_closed_tabs.begin() + static_cast<ptrdiff_t>(index));
        return true;
    }
    std::vector<ClosedTabEntry> tabs;
    std::vector<ClosedWindowEntry> wins;
    load_closed_history_disk(tabs, wins);
    if (index >= tabs.size())
        return false;
    out = std::move(tabs[index]);
    tabs.erase(tabs.begin() + static_cast<ptrdiff_t>(index));
    save_closed_history_disk(tabs, wins);
    return true;
}

void session_record_closed_window(const SavedTabGroup &window) {
    if (window.tabs.urls.empty())
        return;
    ClosedWindowEntry entry{window, g_get_real_time()};
    if (profile_is_guest()) {
        guest_closed_windows.insert(guest_closed_windows.begin(), std::move(entry));
        if (guest_closed_windows.size() > kMaxClosedWindows)
            guest_closed_windows.resize(kMaxClosedWindows);
        return;
    }
    std::vector<ClosedTabEntry> tabs;
    std::vector<ClosedWindowEntry> wins;
    load_closed_history_disk(tabs, wins);
    wins.insert(wins.begin(), std::move(entry));
    if (wins.size() > kMaxClosedWindows)
        wins.resize(kMaxClosedWindows);
    save_closed_history_disk(tabs, wins);
}

std::vector<ClosedWindowEntry> session_closed_windows() {
    if (profile_is_guest())
        return guest_closed_windows;
    std::vector<ClosedTabEntry> tabs;
    std::vector<ClosedWindowEntry> wins;
    load_closed_history_disk(tabs, wins);
    return wins;
}

bool session_pop_closed_window(size_t index, ClosedWindowEntry &out) {
    if (profile_is_guest()) {
        if (index >= guest_closed_windows.size())
            return false;
        out = std::move(guest_closed_windows[index]);
        guest_closed_windows.erase(guest_closed_windows.begin() + static_cast<ptrdiff_t>(index));
        return true;
    }
    std::vector<ClosedTabEntry> tabs;
    std::vector<ClosedWindowEntry> wins;
    load_closed_history_disk(tabs, wins);
    if (index >= wins.size())
        return false;
    out = std::move(wins[index]);
    wins.erase(wins.begin() + static_cast<ptrdiff_t>(index));
    save_closed_history_disk(tabs, wins);
    return true;
}

void session_clear_closed_history() {
    guest_closed_tabs.clear();
    guest_closed_windows.clear();
    if (profile_is_guest())
        return;
    g_autofree gchar *path = closed_history_path();
    g_remove(path);
}
