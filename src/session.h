#pragma once

#include <glib.h>

#include <string>
#include <vector>

struct SessionState {
    std::vector<std::string> urls;
    std::vector<bool> pinned;
    int active_index = 0;
    std::vector<std::string> groups;
};

// Reads/writes ~/.config/kite/session.ini.
bool session_load(SessionState *state);
bool session_save(const SessionState &state);
bool session_clear();

// Returns true if the previous process left an open-session marker.
bool session_begin();
void session_end();

struct SavedTabGroup {
    std::string name;
    SessionState tabs;
    int left_index = -1;
    int right_index = -1;
};

std::vector<SavedTabGroup> saved_tab_groups();
bool save_tab_group(const SavedTabGroup &group, std::string &error);

bool session_save_windows(const std::vector<SavedTabGroup> &windows);
std::vector<SavedTabGroup> session_load_windows();

using SessionMigrationFn = bool (*)(GKeyFile *key_file, std::string &error);
void session_register_migration(int target_version, const char *name, SessionMigrationFn fn);
int session_schema_version();
void session_reset_migrations_for_test();

struct ClosedTabEntry {
    std::string url;
    std::string title;
    gint64 closed_at = 0;
};

struct ClosedWindowEntry {
    SavedTabGroup window;
    gint64 closed_at = 0;
};

void session_record_closed_tab(const std::string &url, const std::string &title);
std::vector<ClosedTabEntry> session_closed_tabs();
bool session_pop_closed_tab(size_t index, ClosedTabEntry &out);

void session_record_closed_window(const SavedTabGroup &window);
std::vector<ClosedWindowEntry> session_closed_windows();
bool session_pop_closed_window(size_t index, ClosedWindowEntry &out);

void session_clear_closed_history();
