#include "bookmark_html.h"
#include "history.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;

static void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

static const HistoryEntry *find_entry(const std::vector<HistoryEntry> &entries, const std::string &url) {
    for (const auto &entry : entries) {
        if (entry.url == url)
            return &entry;
    }
    return nullptr;
}

static void check_bookmark_html(const char *tmp) {
    g_autofree gchar *input = g_build_filename(tmp, "input.html", nullptr);
    g_autofree gchar *output = g_build_filename(tmp, "output.html", nullptr);
    const char *html = R"HTML(<!DOCTYPE NETSCAPE-Bookmark-file-1>
<META HTTP-EQUIV="Content-Type" CONTENT="text/html; charset=UTF-8">
<TITLE>Bookmarks</TITLE><H1>Bookmarks</H1>
<DL><p>
    <DT><H3>R&amp;D</H3>
    <DL><p>
        <DT><A HREF="https://example.com/a">Replacement title</A>
        <DT><H3>Équipe</H3>
        <DL><p>
            <DT><A HREF="https://nested.test/?x=1&amp;y=2">Sam's &lt;notes&gt;</A>
            <DT><A HREF="javascript:void(0)">Bookmarklet</A>
        </DL><p>
        <DT><H3>Empty</H3>
        <DL><p></DL><p>
        <DT><H3>Empty</H3>
        <DL><p></DL><p>
    </DL><p>
    <DT><A HREF="https://nested.test/?x=1&amp;y=2">Later duplicate</A>
    <DT><A HREF="https://root.test/">Root bookmark</A>
</DL><p>
)HTML";
    check(g_file_set_contents(input, html, -1, nullptr), "bookmark HTML fixture written");

    BookmarkImport preview;
    std::string error;
    check(bookmark_html_preview(input, preview, error), "browser bookmark HTML parses");
    check(preview.new_bookmarks == 2 && preview.duplicates == 2 && preview.unsupported == 1 &&
              preview.folders == 4,
          "preview counts new, duplicate and unsupported links plus folders");
    check(!bookmark_exists("https://root.test/") && bookmark_folders_list().empty(), "preview does not write");

    size_t added = 0;
    check(bookmark_html_import(preview, added, error) && added == 2, "import commits new bookmarks");
    check(bookmark_html_import(preview, added, error) && added == 0, "repeated import adds no duplicates");
    auto entries = bookmarks_list();
    const auto *existing = find_entry(entries, "https://example.com/a");
    check(existing && existing->title == "Example title" && existing->folder_id == 0,
          "duplicate preserves existing title and folder");
    const auto *nested = find_entry(entries, "https://nested.test/?x=1&y=2");
    check(nested && nested->title == "Sam's <notes>" && nested->folder_id > 0,
          "first occurrence keeps decoded URL, title and folder");
    check(bookmark_folder_ensure(0, "R&D") > 0 && bookmark_folders_list().size() == 4,
          "reimport reuses folders while keeping same-name siblings distinct");

    check(bookmark_html_export(output, error), "bookmarks export to HTML");
    BookmarkImport roundtrip;
    check(bookmark_html_preview(output, roundtrip, error), "export parses as browser bookmark HTML");
    check(roundtrip.new_bookmarks == 0 && roundtrip.duplicates == entries.size() && roundtrip.folders == 4,
          "export retains all bookmarks and folders");
    auto top = std::find_if(roundtrip.nodes.begin(), roundtrip.nodes.end(),
                            [](const BookmarkNode &node) { return node.title == "R&D"; });
    bool hierarchy = top != roundtrip.nodes.end() && top->children.size() == 3;
    if (hierarchy) {
        const auto &subfolder = top->children[0];
        const auto &empty = top->children[1];
        hierarchy = subfolder.title == "Équipe" && subfolder.children.size() == 1 &&
                    subfolder.children[0].title == "Sam's <notes>" &&
                    subfolder.children[0].url == "https://nested.test/?x=1&y=2" &&
                    empty.title == "Empty" && empty.children.empty() &&
                    top->children[2].title == "Empty" && top->children[2].children.empty();
    }
    check(hierarchy, "HTML round trip preserves nested folders and escaped content");
    g_remove(input);
    g_remove(output);
}

int main() {
    GError *error = nullptr;
    gchar *tmp = g_dir_make_tmp("kite-history-XXXXXX", &error);
    if (!tmp) {
        std::fprintf(stderr, "Could not create temp dir: %s\n", error ? error->message : "unknown error");
        if (error)
            g_error_free(error);
        return 1;
    }
    gchar *db_path = g_build_filename(tmp, "kite.db", NULL);

    check(history_init(db_path), "database opens");
    check(history_is_ready(), "database is ready");
    check(history_recent(10).empty(), "new database is empty");
    check(bookmarks_list().empty(), "new bookmark list is empty");

    history_record_visit("https://example.com/a", "");
    history_record_visit("https://example.com/a", "");
    history_record_visit("https://other.test/page", "Other page");

    std::vector<HistoryEntry> entries = history_recent(10);
    check(entries.size() == 2, "two visits recorded");
    const HistoryEntry *example = find_entry(entries, "https://example.com/a");
    check(example != nullptr, "example visit present");
    if (example) {
        check(example->visit_count == 2, "repeat visit increments count");
        check(example->host == "example.com", "visit host recorded");
        check(example->title.empty(), "commit visit has no title yet");
    }

    history_update_title("https://example.com/a", "Example title");
    entries = history_completions("example title", 10);
    check(entries.size() == 1, "search finds updated title");
    if (!entries.empty())
        check(entries[0].title == "Example title", "title updated");

    entries = history_completions("other", 10);
    check(entries.size() == 1, "search by URL text");
    if (!entries.empty())
        check(entries[0].url == "https://other.test/page", "search returns the right URL");

    entries = history_completions("exam", 10);
    check(find_entry(entries, "https://example.com/a") != nullptr, "completion matches URL");

    check(!bookmark_exists("https://example.com/a"), "page not bookmarked yet");
    check(bookmark_add("https://example.com/a", "Example title"), "bookmark added");
    check(bookmark_exists("https://example.com/a"), "bookmark exists");
    entries = bookmarks_list();
    check(entries.size() == 1, "bookmark listed");
    if (!entries.empty())
        check(entries[0].title == "Example title", "bookmark title stored");

    bool marked = false;
    check(bookmark_toggle("https://example.com/a", "Example title", &marked), "bookmark toggled");
    check(!marked && !bookmark_exists("https://example.com/a"), "toggle removes bookmark");
    check(bookmark_toggle("https://example.com/a", "Example title", &marked), "bookmark toggled back");
    check(marked && bookmark_exists("https://example.com/a"), "toggle adds bookmark");

    entries = history_completions("example title", 10);
    check(find_entry(entries, "https://example.com/a") != nullptr, "completion includes bookmarks");

    check(pinned_links_list().empty(), "new pinned list is empty");
    check(pinned_links_count() == 0, "pinned count starts at zero");
    for (int i = 1; i <= KITE_MAX_PINNED_LINKS; i++) {
        gchar *url = g_strdup_printf("https://pin%d.test/", i);
        gchar *title = g_strdup_printf("Pin %d", i);
        check(pinned_link_add(url, title), "pinned link added");
        g_free(url);
        g_free(title);
    }
    check(pinned_links_count() == KITE_MAX_PINNED_LINKS, "pinned count reaches the limit");
    check(!pinned_link_add("https://pin-overflow.test/", "Overflow"), "sixth pinned link rejected");
    std::vector<PinnedLink> pins = pinned_links_list();
    check(pins.size() == (size_t)KITE_MAX_PINNED_LINKS, "pinned list respects the limit");
    if (!pins.empty()) {
        check(pins.front().url == "https://pin1.test/", "pinned links keep insertion order");
        check(pins.front().title == "Pin 1", "pinned title stored");
    }
    check(pinned_link_add("https://pin1.test/", "Pin One Updated"), "existing pinned link updates");
    pins = pinned_links_list();
    check(pins.size() == (size_t)KITE_MAX_PINNED_LINKS, "updating does not add another pin");
    if (!pins.empty())
        check(pins.front().title == "Pin One Updated", "pinned title updated");
    check(pinned_link_remove("https://pin2.test/"), "pinned link removed");
    check(pinned_links_count() == KITE_MAX_PINNED_LINKS - 1, "pinned count drops after removal");
    check(pinned_link_add("https://pin-overflow.test/", "Overflow"), "freed slot can be reused");

    history_delete_url("https://other.test/page");
    entries = history_recent(10);
    check(entries.size() == 1, "single URL forgotten");
    check(find_entry(entries, "https://other.test/page") == nullptr, "forgotten URL is gone");

    history_clear();
    check(history_recent(10).empty(), "history cleared");
    check(bookmark_exists("https://example.com/a"), "clearing history keeps bookmarks");
    check(pinned_links_count() == KITE_MAX_PINNED_LINKS, "clearing history keeps pinned links");

    check(history_transaction_begin(), "begin performance fixture batch");
    for (int i = 0; i < 1000; i++) {
        std::string url = "https://bulk.test/item/" + std::to_string(i);
        check(history_import_entry(url.c_str(), i == 999 ? "needle \"quoted\"" : "Filler", i + 1, 1),
              "import indexed fixture");
    }
    check(history_transaction_commit(), "commit performance fixture batch");
    gint64 started = g_get_monotonic_time();
    entries = history_completions("NEEDLE \"quoted\"", 10);
    check(g_get_monotonic_time() - started < 50 * 1000, "indexed completion takes under 50 ms");
    check(entries.size() == 1 && entries[0].url == "https://bulk.test/item/999",
          "indexed completion handles case and quotes literally");
    check(!history_completions("bu", 10).empty(), "two-character completion still works");
    history_delete_url("https://bulk.test/item/999");
    check(history_completions("needle", 10).empty(), "deletions update the index");
    history_clear();

    history_record_visit("https://persisted.test/", "Persisted");
    check(bookmark_add("https://saved.test/", "Saved"), "second bookmark added");
    history_close();

    check(history_init(db_path), "database reopens");
    ReadingItem article{"https://example.test/?x=1&y=2", "Title", "Draft", {"A ‘quote’", "Two\nlines"}};
    check(reading_save(article), "save reading item");
    article.note = "Revised";
    check(reading_save(article), "update reading item");
    history_close();
    check(history_init(db_path), "reopen reading list");
    auto reading = reading_list();
    check(reading.size() == 1 && reading[0].note == article.note &&
          reading[0].highlights == article.highlights, "notes and quotes persist without duplicates");
    check(reading_remove(article.url) && reading_list(article.url.c_str()).empty(), "remove reading item");
    entries = history_recent(10);
    check(find_entry(entries, "https://persisted.test/") != nullptr, "history survives reopen");
    check(bookmark_exists("https://saved.test/"), "bookmark survives reopen");
    check(bookmark_exists("https://example.com/a"), "bookmark kept for bookmarked URL");
    check(pinned_links_count() == KITE_MAX_PINNED_LINKS, "pinned links survive reopen");

    // AI chat SQLite persistence.
    check(ai_chat_db_save("chat-1", "First Chat", "[{\"role\":\"user\",\"content\":\"hi\"}]"), "AI chat saved");
    check(ai_chat_db_save("chat-2", "Second Chat", "[{\"role\":\"user\",\"content\":\"hello\"}]"), "second AI chat saved");
    check(ai_chat_db_list(10, "HELLO").size() == 1, "search AI conversation text");
    check(ai_chat_db_list(10, "First Chat").size() == 1, "search AI conversation titles");
    auto ai_list = ai_chat_db_list(10);
    check(ai_list.size() == 2, "two saved AI chats listed");
    AiChatRecord loaded_chat;
    check(ai_chat_db_get("chat-1", loaded_chat) && loaded_chat.title == "First Chat", "AI chat loaded by id");
    check(ai_chat_db_save("chat-1", "Updated Chat", "[{\"role\":\"user\",\"content\":\"updated\"}]"), "AI chat upserted");
    check(ai_chat_db_get("chat-1", loaded_chat) && loaded_chat.title == "Updated Chat", "AI chat update persisted");
    check(ai_chat_db_delete("chat-2"), "AI chat deleted");
    check(ai_chat_db_list(10).size() == 1, "one AI chat remains after delete");
    ai_chat_db_clear();
    check(ai_chat_db_list(10).empty(), "AI chats cleared");

    check_bookmark_html(tmp);
    history_close();

    // A database created before search_text existed must be backfilled.
    gchar *old_path = g_build_filename(tmp, "old.db", NULL);
    sqlite3 *old_db = nullptr;
    if (sqlite3_open(old_path, &old_db) == SQLITE_OK) {
        sqlite3_exec(old_db,
                     "CREATE TABLE history("
                     "url TEXT PRIMARY KEY,title TEXT NOT NULL DEFAULT '',host TEXT NOT NULL DEFAULT '',"
                     "last_visit INTEGER NOT NULL,visit_count INTEGER NOT NULL DEFAULT 1) WITHOUT ROWID;"
                     "INSERT INTO history VALUES('https://legacy.test/','Legacy title','legacy.test',1,1);"
                     "CREATE TABLE bookmarks(url TEXT PRIMARY KEY,title TEXT NOT NULL DEFAULT '',"
                     "created INTEGER NOT NULL) WITHOUT ROWID;"
                     "INSERT INTO bookmarks VALUES('https://saved-before-folders.test/','Saved bookmark',1);"
                     "WITH RECURSIVE seq(i) AS (VALUES(2) UNION ALL SELECT i+1 FROM seq WHERE i<50002) "
                     "INSERT INTO history SELECT 'https://prune.test/' || i,'','prune.test',i,1 FROM seq;",
                     nullptr, nullptr, nullptr);
        sqlite3_close(old_db);
        check(history_init(old_path), "old database migrates");
        auto legacy_bookmarks = bookmarks_list();
        check(legacy_bookmarks.size() == 1 && legacy_bookmarks[0].folder_id == 0,
              "legacy bookmarks stay in the root folder");
        entries = history_completions("legacy", 10);
        check(find_entry(entries, "https://legacy.test/") != nullptr, "migrated rows are searchable");
        while (g_main_context_iteration(nullptr, FALSE)) {}
        check(history_recent(50003).size() == 50000, "startup idle pass caps history at 50,000 rows");
        check(history_completions("legacy", 10).empty(), "pruning removes the oldest row from the index");
        check(history_last_visit("https://prune.test/50002") == 50002, "pruning keeps the newest row");
        check(!sync_get_deletion("history", "https://legacy.test/", nullptr), "pruning creates no tombstone");
        history_close();
    } else {
        check(false, "old database created");
    }
    g_remove(old_path);
    g_free(old_path);

    g_remove(db_path);
    g_free(db_path);
    g_rmdir(tmp);
    g_free(tmp);

    if (failures) {
        std::fprintf(stderr, "%d history test(s) failed\n", failures);
        return 1;
    }
    std::printf("history tests passed\n");
    return 0;
}
