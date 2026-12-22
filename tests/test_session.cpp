#include "session.h"

#include <glib.h>
#include <glib/gstdio.h>

#include <cstdio>

static int failures = 0;

static void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

int main() {
    GError *error = nullptr;
    gchar *tmp = g_dir_make_tmp("kite-session-XXXXXX", &error);
    if (!tmp) {
        std::fprintf(stderr, "Could not create temp dir: %s\n", error ? error->message : "unknown error");
        if (error)
            g_error_free(error);
        return 1;
    }
    g_setenv("XDG_CONFIG_HOME", tmp, TRUE);
    session_clear();

    check(!session_begin(), "clean startup");
    SessionState state;
    check(!session_load(&state), "missing session is not loaded");

    SessionState saved;
    saved.urls = {"https://example.com/", "kite://newtab", "https://other.test/page"};
    saved.pinned = {true, false, true};
    saved.active_index = 2;
    session_save(saved);

    gchar *session_file = g_build_filename(tmp, "kite", "session.ini", NULL);
    check(g_file_test(session_file, G_FILE_TEST_IS_REGULAR), "session file written");

    check(session_begin(), "a saved checkpoint still detects an interrupted process");
    session_end();
    check(!session_begin(), "clean shutdown removes the marker");

    SessionState loaded;
    check(session_load(&loaded), "session loads");
    check(loaded.urls.size() == 3, "tab count restored");
    if (loaded.urls.size() == 3) {
        check(loaded.urls[0] == "https://example.com/", "first tab restored");
        check(loaded.urls[1] == "kite://newtab", "new tab page restored");
        check(loaded.urls[2] == "https://other.test/page", "third tab restored");
    }
    check(loaded.active_index == 2, "active tab restored");
    check(loaded.pinned.size() == 3, "pinned flags restored");
    if (loaded.pinned.size() == 3) {
        check(loaded.pinned[0], "first tab pinned flag restored");
        check(!loaded.pinned[1], "second tab unpinned flag restored");
        check(loaded.pinned[2], "third tab pinned flag restored");
    }

    saved.active_index = 99;
    session_save(saved);
    check(session_load(&loaded), "session reloads");
    check(loaded.active_index == 2, "active tab is clamped");
    check(loaded.pinned.size() == 3 && loaded.pinned[2], "pinned flags survive a resave");

    SessionState many;
    for (int i = 0; i < 120; i++)
        many.urls.push_back("https://example.test/tab" + std::to_string(i));
    many.pinned.assign(many.urls.size(), false);
    many.active_index = 119;
    session_save(many);
    SessionState many_loaded;
    check(session_load(&many_loaded), "large session loads");
    check(many_loaded.urls.size() == 120, "session does not drop tabs past 100");
    check(many_loaded.urls.back() == "https://example.test/tab119", "last large-session tab survives");
    check(many_loaded.active_index == 119, "large-session active tab survives");

    saved.urls.clear();
    session_save(saved);
    check(!g_file_test(session_file, G_FILE_TEST_EXISTS), "empty session removes file");
    check(!session_load(&loaded), "empty session is not loaded");

    SavedTabGroup group{"Research [A/B]", {}, 0, 2};
    group.tabs.urls = {"https://example.test/left;part", "kite://newtab", "https://example.test/right"};
    group.tabs.pinned = {true, false, false};
    group.tabs.active_index = 2;
    std::string group_error;
    check(save_tab_group(group, group_error), "save a named split tab group");
    SavedTabGroup single{"Reading", {}, -1, -1};
    single.tabs.urls = {"https://example.test/"};
    single.tabs.pinned = {false};
    check(save_tab_group(single, group_error), "save a second group without a split");
    check(!save_tab_group(group, group_error), "duplicate name cannot overwrite a group");

    auto groups = saved_tab_groups();
    check(groups.size() == 2, "both named groups survive session clear");
    if (groups.size() == 2) {
        check(groups[0].name == group.name && groups[0].tabs.urls == group.tabs.urls,
              "group name and URLs round trip");
        check(groups[0].tabs.pinned == group.tabs.pinned && groups[0].tabs.active_index == 2,
              "group pin and focus state round trip");
        check(groups[0].left_index == 0 && groups[0].right_index == 2, "split sides round trip");
        check(groups[1].left_index == -1 && groups[1].right_index == -1, "single-pane group round trips");
    }
    group.tabs.groups = {"Work", "", "Work"};
    check(session_save_windows({group, single}), "save two windows");
    auto windows = session_load_windows();
    check(windows.size() == 2, "restore both windows");
    if (windows.size() == 2) {
        check(windows[0].tabs.groups == group.tabs.groups && windows[0].tabs.pinned == group.tabs.pinned,
              "preserve live groups and pins");
        check(windows[0].left_index == 0 && windows[0].right_index == 2 &&
              windows[0].tabs.active_index == 2, "preserve split and focus");
        check(windows[1].tabs.urls == single.tabs.urls && windows[1].right_index == -1,
              "second window has independent tabs and layout");
    }
    check(session_save_windows({single}) && session_load_windows().size() == 1,
          "closed windows stay closed");

    group.right_index = 99;
    check(!save_tab_group(group, group_error), "invalid split index is rejected");
    g_autofree gchar *groups_file = g_build_filename(tmp, "kite", "tab-groups.ini", nullptr);
    GStatBuf file_stat;
    check(g_stat(groups_file, &file_stat) == 0 && (file_stat.st_mode & 0777) == 0600,
          "saved group file is private");
    g_remove(groups_file);

    session_clear();
    session_end();
    g_free(session_file);
    gchar *kite_dir = g_build_filename(tmp, "kite", NULL);
    g_rmdir(kite_dir);
    g_free(kite_dir);
    g_rmdir(tmp);
    g_free(tmp);

    if (failures) {
        std::fprintf(stderr, "%d session test(s) failed\n", failures);
        return 1;
    }
    std::printf("session tests passed\n");
    return 0;
}
