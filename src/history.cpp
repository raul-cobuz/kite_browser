#include "history.h"

#include <glib/gstdio.h>
#include <sqlite3.h>

#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "url_utils.h"
#include "profile.h"

static sqlite3 *db = nullptr;
static gchar *db_path = nullptr;
static guint history_prune_source = 0;

static int capped_limit(int limit) {
    if (limit <= 0)
        return 50;
    return limit;
}

static bool exec_sql(const char *sql) {
    if (!db)
        return false;
    char *error = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
        g_printerr("[Kite] History SQL error: %s\n", error ? error : sqlite3_errmsg(db));
        sqlite3_free(error);
        return false;
    }
    return true;
}

static HistoryEntry read_entry(sqlite3_stmt *stmt) {
    HistoryEntry entry;
    const unsigned char *url = sqlite3_column_text(stmt, 0);
    const unsigned char *title = sqlite3_column_text(stmt, 1);
    const unsigned char *host = sqlite3_column_text(stmt, 2);
    entry.url = url ? (const char *)url : "";
    entry.title = title ? (const char *)title : "";
    entry.host = host ? (const char *)host : "";
    entry.last_visit = sqlite3_column_int64(stmt, 3);
    entry.visit_count = sqlite3_column_int(stmt, 4);
    return entry;
}

static bool table_has_column(const char *table, const char *column) {
    if (!db)
        return false;
    gchar *sql = g_strdup_printf("PRAGMA table_info(%s)", table);
    sqlite3_stmt *stmt = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *name = sqlite3_column_text(stmt, 1);
            if (name && g_strcmp0((const char *)name, column) == 0) {
                found = true;
                break;
            }
        }
        sqlite3_finalize(stmt);
    }
    g_free(sql);
    return found;
}

// The history table has no rowid. Keep a stable integer key for each URL
// so trigger updates can address the FTS row directly.
static bool init_history_search() {
    return exec_sql(
        "BEGIN IMMEDIATE;"
        "CREATE TABLE IF NOT EXISTS history_search_rows(id INTEGER PRIMARY KEY, url TEXT UNIQUE NOT NULL);"
        "CREATE VIRTUAL TABLE IF NOT EXISTS history_fts USING fts5(search_text, tokenize='trigram');"
        "INSERT INTO history_search_rows(url) SELECT url FROM history "
        "WHERE NOT EXISTS (SELECT 1 FROM history_search_rows LIMIT 1);"
        "INSERT INTO history_fts(rowid, search_text) "
        "SELECT id, search_text FROM history_search_rows JOIN history USING(url) "
        "WHERE NOT EXISTS (SELECT 1 FROM history_fts LIMIT 1);"
        "CREATE TRIGGER IF NOT EXISTS history_fts_insert AFTER INSERT ON history BEGIN "
        "INSERT INTO history_search_rows(url) VALUES(new.url);"
        "INSERT INTO history_fts(rowid,search_text) VALUES(last_insert_rowid(),lower(new.url || ' ' || new.title));"
        "END;"
        "CREATE TRIGGER IF NOT EXISTS history_fts_update AFTER UPDATE OF url,title ON history "
        "WHEN new.url<>old.url OR new.title<>old.title BEGIN "
        "UPDATE history_search_rows SET url=new.url WHERE url=old.url;"
        "UPDATE history_fts SET search_text=lower(new.url || ' ' || new.title) "
        "WHERE rowid=(SELECT id FROM history_search_rows WHERE url=new.url);"
        "END;"
        "CREATE TRIGGER IF NOT EXISTS history_fts_delete AFTER DELETE ON history BEGIN "
        "DELETE FROM history_fts WHERE rowid=(SELECT id FROM history_search_rows WHERE url=old.url);"
        "DELETE FROM history_search_rows WHERE url=old.url;"
        "END;"
        "COMMIT;");
}

static gboolean prune_history(gpointer) {
    // Limit each idle pass to keep the main loop responsive during pruning.
    if (exec_sql("DELETE FROM history WHERE url IN ("
                 "SELECT url FROM history ORDER BY last_visit DESC LIMIT 500 OFFSET 50000);") &&
        sqlite3_changes(db) == 500)
        return G_SOURCE_CONTINUE;
    history_prune_source = 0;
    return G_SOURCE_REMOVE;
}

bool history_init(const gchar *database_path) {
    history_close();

    if (database_path && *database_path)
        db_path = g_strdup(database_path);
    else
        db_path = g_build_filename(profile_data_dir(), "kite.db", nullptr);

    gchar *dir = g_path_get_dirname(db_path);
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);

    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        g_printerr("[Kite] Could not open history database %s: %s\n", db_path, db ? sqlite3_errmsg(db) : "unknown error");
        if (db) {
            sqlite3_close(db);
            db = nullptr;
        }
        g_free(db_path);
        db_path = nullptr;
        return false;
    }
    g_chmod(db_path, 0600);
    sqlite3_busy_timeout(db, 2000);

    if (!exec_sql("PRAGMA journal_mode=DELETE;") || !exec_sql("PRAGMA synchronous=NORMAL;") ||
        !exec_sql("CREATE TABLE IF NOT EXISTS history("
                  "url TEXT PRIMARY KEY,"
                  "title TEXT NOT NULL DEFAULT '',"
                  "host TEXT NOT NULL DEFAULT '',"
                  "last_visit INTEGER NOT NULL,"
                  "visit_count INTEGER NOT NULL DEFAULT 1,"
                  "search_text TEXT NOT NULL DEFAULT ''"
                  ") WITHOUT ROWID;") ||
        !exec_sql("CREATE INDEX IF NOT EXISTS history_last_visit ON history(last_visit DESC);") ||
        !exec_sql("CREATE INDEX IF NOT EXISTS history_host_visit ON history(host,last_visit DESC);") ||
        !exec_sql("CREATE TABLE IF NOT EXISTS reading_list("
                  "url TEXT PRIMARY KEY, title TEXT NOT NULL, note TEXT NOT NULL,"
                  "highlights TEXT NOT NULL, updated INTEGER NOT NULL);") ||
        !exec_sql("CREATE TABLE IF NOT EXISTS bookmarks("
                  "url TEXT PRIMARY KEY,"
                  "title TEXT NOT NULL DEFAULT '',"
                  "created INTEGER NOT NULL,"
                  "folder_id INTEGER NOT NULL DEFAULT 0"
                  ") WITHOUT ROWID;") ||
        !exec_sql("CREATE TABLE IF NOT EXISTS bookmark_folders("
                  "id INTEGER PRIMARY KEY,"
                  "parent_id INTEGER NOT NULL,"
                  "name TEXT NOT NULL,"
                  "occurrence INTEGER NOT NULL,"
                  "UNIQUE(parent_id,name,occurrence));") ||
        !exec_sql("CREATE INDEX IF NOT EXISTS bookmarks_created ON bookmarks(created DESC);") ||
        !exec_sql("CREATE TABLE IF NOT EXISTS pinned_links("
                  "url TEXT PRIMARY KEY,"
                  "title TEXT NOT NULL DEFAULT '',"
                  "position INTEGER NOT NULL,"
                  "added_at INTEGER NOT NULL DEFAULT 0"
                  ") WITHOUT ROWID;") ||
        !exec_sql("CREATE TABLE IF NOT EXISTS sync_deletions("
                  "kind TEXT NOT NULL,"
                  "url TEXT NOT NULL,"
                  "deleted_at INTEGER NOT NULL,"
                  "PRIMARY KEY(kind,url)"
                  ") WITHOUT ROWID;") ||
        !exec_sql("CREATE TABLE IF NOT EXISTS ai_chats("
                  "id TEXT PRIMARY KEY,"
                  "title TEXT NOT NULL DEFAULT '',"
                  "updated_at INTEGER NOT NULL,"
                  "messages_json TEXT NOT NULL DEFAULT '[]'"
                  ") WITHOUT ROWID;") ||
        !exec_sql("CREATE INDEX IF NOT EXISTS ai_chats_updated ON ai_chats(updated_at DESC);") ||
        !exec_sql("CREATE TABLE IF NOT EXISTS downloads("
                  "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                  "filename TEXT NOT NULL DEFAULT '',"
                  "url TEXT NOT NULL DEFAULT '',"
                  "destination TEXT NOT NULL DEFAULT '',"
                  "received_bytes INTEGER NOT NULL DEFAULT 0,"
                  "total_bytes INTEGER NOT NULL DEFAULT 0,"
                  "started_at INTEGER NOT NULL DEFAULT 0,"
                  "finished_at INTEGER NOT NULL DEFAULT 0,"
                  "state TEXT NOT NULL DEFAULT 'in_progress',"
                  "error_msg TEXT NOT NULL DEFAULT ''"
                  ");") ||
        !exec_sql("CREATE INDEX IF NOT EXISTS downloads_started ON downloads(started_at DESC);")) {
        history_close();
        return false;
    }

    if (!table_has_column("bookmarks", "folder_id") &&
        !exec_sql("ALTER TABLE bookmarks ADD COLUMN folder_id INTEGER NOT NULL DEFAULT 0;")) {
        history_close();
        return false;
    }

    // Existing databases predate added_at; old pins keep 0 so a pending
    // tombstone still wins over a pin that was never re-added.
    if (!table_has_column("pinned_links", "added_at")) {
        if (!exec_sql("ALTER TABLE pinned_links ADD COLUMN added_at INTEGER NOT NULL DEFAULT 0;")) {
            history_close();
            return false;
        }
    }

    // Existing databases predate search_text; backfill it once, then let the
    // triggers keep it current without touching every write path.
    if (!table_has_column("history", "search_text")) {
        if (!exec_sql("ALTER TABLE history ADD COLUMN search_text TEXT NOT NULL DEFAULT '';") ||
            !exec_sql("UPDATE history SET search_text=lower(url || ' ' || title);")) {
            history_close();
            return false;
        }
    }
    if (!exec_sql("CREATE TRIGGER IF NOT EXISTS history_search_insert AFTER INSERT ON history BEGIN "
                  "UPDATE history SET search_text=lower(new.url || ' ' || new.title) WHERE url=new.url;"
                  "END;") ||
        !exec_sql("CREATE TRIGGER IF NOT EXISTS history_search_update AFTER UPDATE OF url,title ON history BEGIN "
                  "UPDATE history SET search_text=lower(new.url || ' ' || new.title) WHERE url=new.url;"
                  "END;") || !init_history_search()) {
        history_close();
        return false;
    }
    history_prune_source = g_idle_add(prune_history, nullptr);
    return true;
}

void history_close() {
    if (history_prune_source) {
        g_source_remove(history_prune_source);
        history_prune_source = 0;
    }
    if (db) {
        sqlite3_close(db);
        db = nullptr;
    }
    g_free(db_path);
    db_path = nullptr;
}

bool history_is_ready() {
    return db != nullptr;
}

bool history_transaction_begin() {
    return exec_sql("BEGIN IMMEDIATE;");
}

bool history_transaction_commit() {
    return exec_sql("COMMIT;");
}

void history_transaction_rollback() {
    exec_sql("ROLLBACK;");
}

void history_record_visit(const gchar *url, const gchar *title) {
    if (!db || !url || !*url)
        return;
    if (g_str_has_prefix(url, "kite:") || g_str_has_prefix(url, "about:"))
        return;

    static const char *sql =
        "INSERT INTO history(url,title,host,last_visit,visit_count) VALUES(?1,?2,?3,?4,1) "
        "ON CONFLICT(url) DO UPDATE SET "
        "title=CASE WHEN excluded.title<>'' THEN excluded.title ELSE history.title END,"
        "host=excluded.host,last_visit=excluded.last_visit,visit_count=history.visit_count+1";

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        g_printerr("[Kite] Could not record history: %s\n", sqlite3_errmsg(db));
        return;
    }

    std::string host = url_host(url);
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, title ? title : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, host.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, g_get_real_time());
    if (sqlite3_step(stmt) != SQLITE_DONE)
        g_printerr("[Kite] Could not record history: %s\n", sqlite3_errmsg(db));
    else
        sync_clear_deletion("history", url);
    sqlite3_finalize(stmt);
}

void history_update_title(const gchar *url, const gchar *title) {
    if (!db || !url || !*url || !title || !*title)
        return;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE history SET title=?2 WHERE url=?1", -1, &stmt, nullptr) != SQLITE_OK)
        return;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, title, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

std::vector<HistoryEntry> history_recent(int limit) {
    std::vector<HistoryEntry> entries;
    if (!db)
        return entries;

    sqlite3_stmt *stmt = nullptr;
    const char *sql = "SELECT url,title,host,last_visit,visit_count FROM history "
                      "ORDER BY last_visit DESC LIMIT ?1";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return entries;

    sqlite3_bind_int(stmt, 1, capped_limit(limit));
    while (sqlite3_step(stmt) == SQLITE_ROW)
        entries.push_back(read_entry(stmt));
    sqlite3_finalize(stmt);
    return entries;
}

std::vector<HistoryEntry> history_completions(const gchar *text, int limit) {
    std::vector<HistoryEntry> matches;
    if (!db || !text || !*text)
        return matches;

    int max_entries = capped_limit(limit);
    std::unordered_set<std::string> seen;

    // FTS5 requires at least three characters. Keep short completions and
    // use instr to preserve the original ASCII case-folding semantics.
    bool indexed = g_utf8_validate(text, -1, nullptr) && g_utf8_strlen(text, -1) >= 3;
    std::string phrase(1, '"');
    if (indexed) {
        for (const char *p = text; *p; ++p) {
            if (*p == '"')
                phrase += '"';
            phrase += *p;
        }
        phrase += '"';
    }

    sqlite3_stmt *stmt = nullptr;
    const char *history_sql = indexed ?
        "SELECT h.url,title,host,last_visit,visit_count FROM history_fts "
        "JOIN history_search_rows AS r ON r.id=history_fts.rowid JOIN history AS h ON h.url=r.url "
        "WHERE history_fts MATCH ?3 AND instr(h.search_text,lower(?1))>0 "
        "ORDER BY CASE WHEN instr(h.search_text,lower(?1))=1 THEN 0 ELSE 1 END,"
        "visit_count DESC,last_visit DESC,h.url LIMIT ?2" :
        "SELECT url,title,host,last_visit,visit_count FROM history "
        "WHERE instr(search_text,lower(?1))>0 "
        "ORDER BY CASE WHEN instr(search_text,lower(?1))=1 THEN 0 ELSE 1 END,"
        "visit_count DESC,last_visit DESC,url LIMIT ?2";
    if (sqlite3_prepare_v2(db, history_sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, text, -1, SQLITE_TRANSIENT);
        if (indexed)
            sqlite3_bind_text(stmt, 3, phrase.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, max_entries);
        while ((int)matches.size() < max_entries && sqlite3_step(stmt) == SQLITE_ROW) {
            HistoryEntry entry = read_entry(stmt);
            if (seen.insert(entry.url).second)
                matches.push_back(entry);
        }
        sqlite3_finalize(stmt);
    }

    const char *bookmark_sql =
        "SELECT url,title,'',created,0 FROM bookmarks "
        "WHERE instr(lower(url), lower(?1))>0 OR instr(lower(title), lower(?1))>0 "
        "ORDER BY CASE WHEN instr(lower(url), lower(?1))=1 THEN 0 ELSE 1 END, created DESC LIMIT ?2";
    if ((int)matches.size() < max_entries && sqlite3_prepare_v2(db, bookmark_sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, text, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, max_entries);
        while ((int)matches.size() < max_entries && sqlite3_step(stmt) == SQLITE_ROW) {
            HistoryEntry entry = read_entry(stmt);
            entry.host = url_host(entry.url.c_str());
            if (seen.insert(entry.url).second)
                matches.push_back(entry);
        }
        sqlite3_finalize(stmt);
    }

    return matches;
}

void history_delete_url(const gchar *url) {
    if (!db || !url || !*url)
        return;
    gint64 now = g_get_real_time();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM history WHERE url=?1", -1, &stmt, nullptr) != SQLITE_OK)
        return;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (sqlite3_changes(db) > 0)
        sync_record_deletion("history", url, now);
}

bool history_import_entry(const gchar *url, const gchar *title, gint64 last_visit, int visit_count) {
    if (!db || !url || !*url)
        return false;
    if (g_str_has_prefix(url, "kite:") || g_str_has_prefix(url, "about:"))
        return true;

    static const char *sql =
        "INSERT INTO history(url,title,host,last_visit,visit_count) VALUES(?1,?2,?3,?4,?5) "
        "ON CONFLICT(url) DO UPDATE SET "
        "title=CASE WHEN excluded.title<>'' THEN excluded.title ELSE history.title END,"
        "host=excluded.host,"
        "last_visit=MAX(history.last_visit,excluded.last_visit),"
        "visit_count=MAX(history.visit_count,excluded.visit_count)";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    std::string host = url_host(url);
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, title ? title : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, host.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, last_visit > 0 ? last_visit : g_get_real_time());
    sqlite3_bind_int(stmt, 5, visit_count > 0 ? visit_count : 1);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

void history_clear() {
    gint64 now = g_get_real_time();
    exec_sql("DELETE FROM history;");
    if (db && sqlite3_changes(db) > 0)
        sync_record_deletion("history", "*", now);
}

bool bookmark_add(const gchar *url, const gchar *title, gint64 folder_id) {
    if (!db || !url || !*url)
        return false;

    static const char *sql =
        "INSERT INTO bookmarks(url,title,created,folder_id) VALUES(?1,?2,?3,?4) "
        "ON CONFLICT(url) DO UPDATE SET title=CASE WHEN excluded.title<>'' THEN excluded.title ELSE bookmarks.title END";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        g_printerr("[Kite] Could not add bookmark: %s\n", sqlite3_errmsg(db));
        return false;
    }
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, title ? title : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, g_get_real_time());
    sqlite3_bind_int64(stmt, 4, folder_id);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    if (ok)
        sync_clear_deletion("bookmark", url);
    return ok;
}

gint64 bookmark_folder_ensure(gint64 parent_id, const std::string &name, int occurrence) {
    if (!db || name.empty())
        return 0;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO bookmark_folders(parent_id,name,occurrence) VALUES(?1,?2,?3) "
                           "ON CONFLICT(parent_id,name,occurrence) DO NOTHING",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    sqlite3_bind_int64(stmt, 1, parent_id);
    sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, occurrence);
    bool inserted = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    if (!inserted)
        return 0;
    if (sqlite3_changes(db) == 1)
        return sqlite3_last_insert_rowid(db);

    if (sqlite3_prepare_v2(db, "SELECT id FROM bookmark_folders WHERE parent_id=?1 AND name=?2 AND occurrence=?3",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    sqlite3_bind_int64(stmt, 1, parent_id);
    sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, occurrence);
    gint64 id = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
    sqlite3_finalize(stmt);
    return id;
}

std::vector<BookmarkFolder> bookmark_folders_list() {
    std::vector<BookmarkFolder> folders;
    sqlite3_stmt *stmt = nullptr;
    if (!db || sqlite3_prepare_v2(db, "SELECT id,parent_id,name FROM bookmark_folders ORDER BY id", -1, &stmt,
                                  nullptr) != SQLITE_OK)
        return folders;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto *name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
        if (name)
            folders.push_back({sqlite3_column_int64(stmt, 0), sqlite3_column_int64(stmt, 1), name});
    }
    sqlite3_finalize(stmt);
    return folders;
}

bool bookmark_remove(const gchar *url) {
    if (!db || !url || !*url)
        return false;
    gint64 now = g_get_real_time();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM bookmarks WHERE url=?1", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    if (ok && sqlite3_changes(db) > 0)
        sync_record_deletion("bookmark", url, now);
    return ok;
}

bool bookmark_toggle(const gchar *url, const gchar *title, bool *is_bookmarked) {
    if (!db || !url || !*url)
        return false;
    bool exists = bookmark_exists(url);
    bool ok = exists ? bookmark_remove(url) : bookmark_add(url, title);
    if (ok && is_bookmarked)
        *is_bookmarked = !exists;
    return ok;
}

bool bookmark_exists(const gchar *url) {
    if (!db || !url || !*url)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM bookmarks WHERE url=?1 LIMIT 1", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    bool exists = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return exists;
}

std::vector<HistoryEntry> bookmarks_list() {
    std::vector<HistoryEntry> entries;
    if (!db)
        return entries;

    sqlite3_stmt *stmt = nullptr;
    const char *sql = "SELECT url,title,'',created,0,folder_id FROM bookmarks ORDER BY created DESC, url";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return entries;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        HistoryEntry entry = read_entry(stmt);
        entry.folder_id = sqlite3_column_int64(stmt, 5);
        entry.host = url_host(entry.url.c_str());
        entries.push_back(entry);
    }
    sqlite3_finalize(stmt);
    return entries;
}

std::vector<PinnedLink> pinned_links_list() {
    std::vector<PinnedLink> links;
    if (!db)
        return links;

    sqlite3_stmt *stmt = nullptr;
    const char *sql = "SELECT url,title,added_at FROM pinned_links ORDER BY position ASC, url ASC LIMIT ?1";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return links;
    sqlite3_bind_int(stmt, 1, KITE_MAX_PINNED_LINKS);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *url = sqlite3_column_text(stmt, 0);
        const unsigned char *title = sqlite3_column_text(stmt, 1);
        PinnedLink link;
        link.url = url ? (const char *)url : "";
        link.title = title ? (const char *)title : "";
        link.added_at = sqlite3_column_int64(stmt, 2);
        if (!link.url.empty())
            links.push_back(link);
    }
    sqlite3_finalize(stmt);
    return links;
}

int pinned_links_count() {
    if (!db)
        return 0;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM pinned_links", -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    int count = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : 0;
    sqlite3_finalize(stmt);
    return count;
}

bool ai_chat_db_save(const std::string &id, const std::string &title, const std::string &messages_json) {
    if (!db || id.empty())
        return false;
    sqlite3_stmt *stmt = nullptr;
    const char *sql = "INSERT INTO ai_chats(id, title, updated_at, messages_json) VALUES(?, ?, ?, ?) "
                      "ON CONFLICT(id) DO UPDATE SET title=excluded.title, updated_at=excluded.updated_at, "
                      "messages_json=excluded.messages_json;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, g_get_real_time());
    sqlite3_bind_text(stmt, 4, messages_json.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

std::vector<AiChatRecord> ai_chat_db_list(int limit, const std::string &query) {
    std::vector<AiChatRecord> list;
    if (!db)
        return list;
    sqlite3_stmt *stmt = nullptr;
    const char *sql = "SELECT id, title, updated_at FROM ai_chats WHERE instr(lower(title),lower(?2)) OR instr(lower(messages_json),lower(?2)) ORDER BY updated_at DESC LIMIT ?1;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return list;
    sqlite3_bind_int(stmt, 1, capped_limit(limit));
    sqlite3_bind_text(stmt, 2, query.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        AiChatRecord rec;
        const unsigned char *id = sqlite3_column_text(stmt, 0);
        const unsigned char *title = sqlite3_column_text(stmt, 1);
        rec.id = id ? reinterpret_cast<const char *>(id) : "";
        rec.title = title ? reinterpret_cast<const char *>(title) : "";
        rec.updated_at = sqlite3_column_int64(stmt, 2);
        list.push_back(std::move(rec));
    }
    sqlite3_finalize(stmt);
    return list;
}

bool ai_chat_db_get(const std::string &id, AiChatRecord &out) {
    if (!db || id.empty())
        return false;
    sqlite3_stmt *stmt = nullptr;
    const char *sql = "SELECT id, title, updated_at, messages_json FROM ai_chats WHERE id = ?;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    bool found = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *cid = sqlite3_column_text(stmt, 0);
        const unsigned char *title = sqlite3_column_text(stmt, 1);
        const unsigned char *msgs = sqlite3_column_text(stmt, 3);
        out.id = cid ? reinterpret_cast<const char *>(cid) : "";
        out.title = title ? reinterpret_cast<const char *>(title) : "";
        out.updated_at = sqlite3_column_int64(stmt, 2);
        out.messages_json = msgs ? reinterpret_cast<const char *>(msgs) : "[]";
        found = true;
    }
    sqlite3_finalize(stmt);
    return found;
}

bool ai_chat_db_delete(const std::string &id) {
    if (!db || id.empty())
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM ai_chats WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0;
    sqlite3_finalize(stmt);
    return ok;
}

void ai_chat_db_clear() {
    exec_sql("DELETE FROM ai_chats;");
}

bool pinned_link_exists(const gchar *url) {
    if (!db || !url || !*url)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM pinned_links WHERE url=?1 LIMIT 1", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    bool exists = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return exists;
}

bool pinned_link_add(const gchar *url, const gchar *title, gint64 added_at) {
    if (!db || !url || !*url)
        return false;
    if (added_at <= 0)
        added_at = g_get_real_time();

    if (pinned_link_exists(url)) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE pinned_links SET title=?2 WHERE url=?1", -1, &stmt, nullptr) !=
            SQLITE_OK)
            return false;
        sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, title ? title : "", -1, SQLITE_TRANSIENT);
        bool ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        if (ok)
            sync_clear_deletion("pin", url);
        return ok;
    }

    if (pinned_links_count() >= KITE_MAX_PINNED_LINKS)
        return false;

    sqlite3_stmt *stmt = nullptr;
    const char *sql =
        "INSERT INTO pinned_links(url,title,position,added_at) VALUES(?1,?2,"
        "(SELECT COALESCE(MAX(position),-1)+1 FROM pinned_links),?3)";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, title ? title : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, added_at);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    if (ok)
        sync_clear_deletion("pin", url);
    return ok;
}

bool pinned_link_remove(const gchar *url) {
    if (!db || !url || !*url)
        return false;

    gint64 now = g_get_real_time();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM pinned_links WHERE url=?1", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    if (ok && sqlite3_changes(db) > 0)
        sync_record_deletion("pin", url, now);
    return ok;
}

// ---------------------------------------------------------------------------
// Sync tombstones

static bool query_timestamp(const char *sql, const gchar *url, gint64 *value) {
    if (!db || !url || !*url)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    bool found = sqlite3_step(stmt) == SQLITE_ROW;
    if (found && value)
        *value = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return found;
}

gint64 bookmark_created_at(const gchar *url) {
    gint64 created = 0;
    if (!query_timestamp("SELECT created FROM bookmarks WHERE url=?1", url, &created))
        return 0;
    return created;
}

gint64 history_last_visit(const gchar *url) {
    gint64 last_visit = 0;
    if (!query_timestamp("SELECT last_visit FROM history WHERE url=?1", url, &last_visit))
        return 0;
    return last_visit;
}

gint64 history_last_host_visit(const gchar *host) {
    gint64 last_visit = 0;
    query_timestamp("SELECT last_visit FROM history WHERE host=?1 ORDER BY last_visit DESC LIMIT 1",
                    host, &last_visit);
    return last_visit;
}

void sync_record_deletion(const gchar *kind, const gchar *url, gint64 deleted_at) {
    if (!db || !kind || !*kind || !url || !*url)
        return;
    if (deleted_at <= 0)
        deleted_at = g_get_real_time();

    sqlite3_stmt *stmt = nullptr;
    const char *sql =
        "INSERT INTO sync_deletions(kind,url,deleted_at) VALUES(?1,?2,?3) "
        "ON CONFLICT(kind,url) DO UPDATE SET deleted_at=MAX(sync_deletions.deleted_at,excluded.deleted_at)";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    sqlite3_bind_text(stmt, 1, kind, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, url, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, deleted_at);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void sync_clear_deletion(const gchar *kind, const gchar *url) {
    if (!db || !kind || !*kind || !url || !*url)
        return;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM sync_deletions WHERE kind=?1 AND url=?2", -1, &stmt, nullptr) !=
        SQLITE_OK)
        return;
    sqlite3_bind_text(stmt, 1, kind, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, url, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

bool sync_get_deletion(const gchar *kind, const gchar *url, gint64 *deleted_at) {
    if (!db || !kind || !*kind || !url || !*url)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT deleted_at FROM sync_deletions WHERE kind=?1 AND url=?2", -1, &stmt,
                           nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, kind, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, url, -1, SQLITE_TRANSIENT);
    bool found = sqlite3_step(stmt) == SQLITE_ROW;
    if (found && deleted_at)
        *deleted_at = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return found;
}

std::vector<SyncDeletion> sync_deletions() {
    std::vector<SyncDeletion> entries;
    if (!db)
        return entries;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT kind,url,deleted_at FROM sync_deletions ORDER BY deleted_at", -1, &stmt,
                           nullptr) != SQLITE_OK)
        return entries;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *kind = sqlite3_column_text(stmt, 0);
        const unsigned char *url = sqlite3_column_text(stmt, 1);
        SyncDeletion entry;
        entry.kind = kind ? (const char *)kind : "";
        entry.url = url ? (const char *)url : "";
        entry.deleted_at = sqlite3_column_int64(stmt, 2);
        if (!entry.kind.empty() && !entry.url.empty())
            entries.push_back(entry);
    }
    sqlite3_finalize(stmt);
    return entries;
}

static void delete_matching(const char *sql, const gchar *url) {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void sync_apply_deletion(const gchar *kind, const gchar *url, gint64 deleted_at) {
    if (!db || !kind || !*kind || !url || !*url)
        return;
    if (deleted_at <= 0)
        deleted_at = g_get_real_time();

    sync_record_deletion(kind, url, deleted_at);

    if (g_strcmp0(kind, "bookmark") == 0) {
        gint64 created = bookmark_created_at(url);
        if (created > 0 && created > deleted_at)
            return;
        delete_matching("DELETE FROM bookmarks WHERE url=?1", url);
    } else if (g_strcmp0(kind, "pin") == 0) {
        gint64 added = 0;
        if (query_timestamp("SELECT added_at FROM pinned_links WHERE url=?1", url, &added) &&
            added > deleted_at) {
            sync_clear_deletion("pin", url);
            return;
        }
        delete_matching("DELETE FROM pinned_links WHERE url=?1", url);
    } else if (g_strcmp0(kind, "history") == 0) {
        if (g_strcmp0(url, "*") == 0) {
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, "DELETE FROM history WHERE last_visit<=?1", -1, &stmt, nullptr) !=
                SQLITE_OK)
                return;
            sqlite3_bind_int64(stmt, 1, deleted_at);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            return;
        }
        gint64 last_visit = history_last_visit(url);
        if (last_visit > 0 && last_visit > deleted_at)
            return;
        delete_matching("DELETE FROM history WHERE url=?1", url);
    }
}

bool reading_save(const ReadingItem &item) {
    sqlite3_stmt *stmt = nullptr;
    const char *sql = "INSERT OR REPLACE INTO reading_list(url,title,note,highlights,updated) VALUES(?,?,?,?,?)";
    if (!db || item.url.empty() || sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    GVariantBuilder quotes;
    g_variant_builder_init(&quotes, G_VARIANT_TYPE_STRING_ARRAY);
    for (const auto &quote : item.highlights)
        g_variant_builder_add(&quotes, "s", quote.c_str());
    g_autoptr(GVariant) list = g_variant_ref_sink(g_variant_builder_end(&quotes));
    g_autofree char *serialized = g_variant_print(list, FALSE);
    sqlite3_bind_text(stmt, 1, item.url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, item.title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, item.note.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, serialized, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, g_get_real_time());
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

std::vector<ReadingItem> reading_list(const char *url) {
    std::vector<ReadingItem> result;
    sqlite3_stmt *stmt = nullptr;
    const char *sql = url ? "SELECT url,title,note,highlights FROM reading_list WHERE url=?"
                          : "SELECT url,title,note,highlights FROM reading_list ORDER BY updated DESC";
    if (!db || sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return result;
    if (url)
        sqlite3_bind_text(stmt, 1, url, -1, SQLITE_TRANSIENT);
    auto text = [&](int column) { return reinterpret_cast<const char *>(sqlite3_column_text(stmt, column)); };
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ReadingItem item{text(0), text(1), text(2), {}};
        g_autoptr(GVariant) quotes = g_variant_parse(G_VARIANT_TYPE_STRING_ARRAY, text(3), nullptr, nullptr, nullptr);
        if (quotes) {
            GVariantIter iter;
            g_variant_iter_init(&iter, quotes);
            const char *value;
            while (g_variant_iter_next(&iter, "&s", &value))
                item.highlights.emplace_back(value);
        }
        result.push_back(std::move(item));
    }
    sqlite3_finalize(stmt);
    return result;
}

bool reading_remove(const std::string &url) {
    sqlite3_stmt *stmt = nullptr;
    if (!db || sqlite3_prepare_v2(db, "DELETE FROM reading_list WHERE url=?", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, url.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool history_snapshot(const char *path) {
    sqlite3 *copy = nullptr;
    bool ok = false;
    if (db && sqlite3_open(path, &copy) == SQLITE_OK) {
        auto *backup = sqlite3_backup_init(copy, "main", db, "main");
        if (backup) {
            int status = sqlite3_backup_step(backup, -1);
            ok = sqlite3_backup_finish(backup) == SQLITE_OK && status == SQLITE_DONE;
        }
    }
    sqlite3_close(copy);
    return ok;
}

static DownloadRecord read_download_row(sqlite3_stmt *stmt) {
    DownloadRecord r;
    auto col_str = [&](int c) -> std::string {
        const unsigned char *p = sqlite3_column_text(stmt, c);
        return p ? reinterpret_cast<const char *>(p) : "";
    };
    r.id = sqlite3_column_int64(stmt, 0);
    r.filename = col_str(1);
    r.url = col_str(2);
    r.destination = col_str(3);
    r.received_bytes = sqlite3_column_int64(stmt, 4);
    r.total_bytes = sqlite3_column_int64(stmt, 5);
    r.started_at = sqlite3_column_int64(stmt, 6);
    r.finished_at = sqlite3_column_int64(stmt, 7);
    r.state = col_str(8);
    r.error_msg = col_str(9);
    return r;
}

gint64 download_db_insert(const DownloadRecord &rec) {
    if (!db)
        return 0;
    const char *sql =
        "INSERT INTO downloads(filename,url,destination,received_bytes,total_bytes,started_at,finished_at,state,error_msg) "
        "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9);";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    sqlite3_bind_text(stmt, 1, rec.filename.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, rec.url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, rec.destination.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, rec.received_bytes);
    sqlite3_bind_int64(stmt, 5, rec.total_bytes);
    sqlite3_bind_int64(stmt, 6, rec.started_at > 0 ? rec.started_at : g_get_real_time());
    sqlite3_bind_int64(stmt, 7, rec.finished_at);
    sqlite3_bind_text(stmt, 8, rec.state.empty() ? "in_progress" : rec.state.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, rec.error_msg.c_str(), -1, SQLITE_TRANSIENT);
    gint64 id = sqlite3_step(stmt) == SQLITE_DONE ? sqlite3_last_insert_rowid(db) : 0;
    sqlite3_finalize(stmt);
    return id;
}

bool download_db_update(const DownloadRecord &rec) {
    if (!db || rec.id <= 0)
        return false;
    const char *sql =
        "UPDATE downloads SET filename=?1, url=?2, destination=?3, received_bytes=?4, total_bytes=?5, "
        "finished_at=?6, state=?7, error_msg=?8 WHERE id=?9;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, rec.filename.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, rec.url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, rec.destination.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, rec.received_bytes);
    sqlite3_bind_int64(stmt, 5, rec.total_bytes);
    sqlite3_bind_int64(stmt, 6, rec.finished_at);
    sqlite3_bind_text(stmt, 7, rec.state.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, rec.error_msg.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 9, rec.id);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool download_db_get(gint64 id, DownloadRecord &out) {
    if (!db || id <= 0)
        return false;
    const char *sql =
        "SELECT id,filename,url,destination,received_bytes,total_bytes,started_at,finished_at,state,error_msg "
        "FROM downloads WHERE id=?1;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(stmt, 1, id);
    bool found = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out = read_download_row(stmt);
        found = true;
    }
    sqlite3_finalize(stmt);
    return found;
}

std::vector<DownloadRecord> download_db_list(const std::string &query, int limit) {
    std::vector<DownloadRecord> out;
    if (!db)
        return out;
    std::string sql =
        "SELECT id,filename,url,destination,received_bytes,total_bytes,started_at,finished_at,state,error_msg "
        "FROM downloads ";
    if (!query.empty())
        sql += "WHERE lower(filename) LIKE ?1 OR lower(url) LIKE ?1 OR lower(destination) LIKE ?1 ";
    sql += "ORDER BY started_at DESC, id DESC LIMIT ?2;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    std::string pattern;
    if (!query.empty()) {
        g_autofree gchar *low = g_utf8_strdown(query.c_str(), -1);
        pattern = std::string("%") + (low ? low : "") + "%";
        sqlite3_bind_text(stmt, 1, pattern.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int(stmt, 2, capped_limit(limit));
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back(read_download_row(stmt));
    sqlite3_finalize(stmt);
    return out;
}

bool download_db_delete(gint64 id) {
    if (!db || id <= 0)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM downloads WHERE id=?1;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(stmt, 1, id);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

void download_db_clear_finished() {
    exec_sql("DELETE FROM downloads WHERE state IN ('completed','failed','cancelled');");
}

void download_db_clear_all() {
    exec_sql("DELETE FROM downloads;");
}

void download_db_mark_interrupted_on_startup() {
    exec_sql("UPDATE downloads SET state='paused', error_msg='Interrupted on previous session' "
             "WHERE state='in_progress';");
}

static std::string canonical_dedup_key(const std::string &url) {
    g_autoptr(GUri) parsed = g_uri_parse(url.c_str(), G_URI_FLAGS_NONE, nullptr);
    if (!parsed)
        return lower_ascii(url);
    const char *scheme = g_uri_get_scheme(parsed);
    const char *host = g_uri_get_host(parsed);
    const char *path = g_uri_get_path(parsed);
    const char *query = g_uri_get_query(parsed);
    int port = g_uri_get_port(parsed);
    std::string s = scheme ? lower_ascii(scheme) : "";
    std::string h = host ? lower_ascii(host) : "";
    std::string p = path ? path : "";
    if (p.size() > 1 && p.back() == '/')
        p.pop_back();
    if (p.empty())
        p = "/";
    std::string out = s + "://" + h;
    if (port > 0 && !((s == "http" && port == 80) || (s == "https" && port == 443)))
        out += ":" + std::to_string(port);
    out += p;
    if (query && *query)
        out += "?" + std::string(query);
    return out;
}

std::vector<HistoryEntry> history_query(const std::string &query, gint64 from_us, gint64 to_us, int limit) {
    std::vector<HistoryEntry> out;
    if (!db)
        return out;
    std::string sql = "SELECT url,title,host,last_visit,visit_count FROM history WHERE 1=1";
    if (!query.empty())
        sql += " AND (lower(url) LIKE ?1 OR lower(title) LIKE ?1 OR lower(host) LIKE ?1)";
    if (from_us > 0)
        sql += " AND last_visit >= ?2";
    if (to_us > 0)
        sql += " AND last_visit <= ?3";
    sql += " ORDER BY last_visit DESC LIMIT ?4;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    std::string pat;
    if (!query.empty()) {
        g_autofree gchar *low = g_utf8_strdown(query.c_str(), -1);
        pat = std::string("%") + (low ? low : "") + "%";
        sqlite3_bind_text(stmt, 1, pat.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (from_us > 0)
        sqlite3_bind_int64(stmt, 2, from_us);
    if (to_us > 0)
        sqlite3_bind_int64(stmt, 3, to_us);
    sqlite3_bind_int(stmt, 4, capped_limit(limit));
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back(read_entry(stmt));
    sqlite3_finalize(stmt);
    return out;
}

int history_delete_urls(const std::vector<std::string> &urls) {
    if (!db || urls.empty())
        return 0;
    int removed = 0;
    bool in_tx = history_transaction_begin();
    gint64 now = g_get_real_time();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM history WHERE url=?1;", -1, &stmt, nullptr) == SQLITE_OK) {
        for (const auto &u : urls) {
            if (u.empty())
                continue;
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_text(stmt, 1, u.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0) {
                ++removed;
                sync_record_deletion("history", u.c_str(), now);
            }
        }
        sqlite3_finalize(stmt);
    }
    if (in_tx)
        history_transaction_commit();
    return removed;
}

std::vector<HistoryEntry> bookmarks_query(const std::string &query, gint64 from_us, gint64 to_us, gint64 folder_id) {
    std::vector<HistoryEntry> out;
    if (!db)
        return out;
    std::string sql = "SELECT url,title,'',created,0,folder_id FROM bookmarks WHERE 1=1";
    if (!query.empty())
        sql += " AND (lower(url) LIKE ?1 OR lower(title) LIKE ?1)";
    if (from_us > 0)
        sql += " AND created >= ?2";
    if (to_us > 0)
        sql += " AND created <= ?3";
    if (folder_id >= 0)
        sql += " AND folder_id = ?4";
    sql += " ORDER BY created DESC, url;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    std::string pat;
    if (!query.empty()) {
        g_autofree gchar *low = g_utf8_strdown(query.c_str(), -1);
        pat = std::string("%") + (low ? low : "") + "%";
        sqlite3_bind_text(stmt, 1, pat.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (from_us > 0)
        sqlite3_bind_int64(stmt, 2, from_us);
    if (to_us > 0)
        sqlite3_bind_int64(stmt, 3, to_us);
    if (folder_id >= 0)
        sqlite3_bind_int64(stmt, 4, folder_id);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        HistoryEntry e = read_entry(stmt);
        e.folder_id = sqlite3_column_int64(stmt, 5);
        e.host = url_host(e.url.c_str());
        out.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
    return out;
}

int bookmarks_delete_urls(const std::vector<std::string> &urls) {
    if (!db || urls.empty())
        return 0;
    int removed = 0;
    bool in_tx = history_transaction_begin();
    gint64 now = g_get_real_time();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM bookmarks WHERE url=?1;", -1, &stmt, nullptr) == SQLITE_OK) {
        for (const auto &u : urls) {
            if (u.empty())
                continue;
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_text(stmt, 1, u.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0) {
                ++removed;
                sync_record_deletion("bookmark", u.c_str(), now);
            }
        }
        sqlite3_finalize(stmt);
    }
    if (in_tx)
        history_transaction_commit();
    return removed;
}

int bookmarks_move_urls(const std::vector<std::string> &urls, gint64 folder_id) {
    if (!db || urls.empty() || folder_id < 0)
        return 0;
    int moved = 0;
    bool in_tx = history_transaction_begin();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE bookmarks SET folder_id=?1 WHERE url=?2;", -1, &stmt, nullptr) == SQLITE_OK) {
        for (const auto &u : urls) {
            if (u.empty())
                continue;
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_int64(stmt, 1, folder_id);
            sqlite3_bind_text(stmt, 2, u.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0)
                ++moved;
        }
        sqlite3_finalize(stmt);
    }
    if (in_tx)
        history_transaction_commit();
    return moved;
}

bool bookmark_update(const std::string &old_url, const std::string &new_url, const std::string &new_title,
                     gint64 folder_id) {
    if (!db || old_url.empty())
        return false;
    std::string target_url = new_url.empty() ? old_url : new_url;
    if (target_url == old_url) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE bookmarks SET title=?1, folder_id=?2 WHERE url=?3;", -1, &stmt, nullptr) !=
            SQLITE_OK)
            return false;
        sqlite3_bind_text(stmt, 1, new_title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, folder_id >= 0 ? folder_id : 0);
        sqlite3_bind_text(stmt, 3, old_url.c_str(), -1, SQLITE_TRANSIENT);
        bool ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0;
        sqlite3_finalize(stmt);
        return ok;
    }
    bool in_tx = history_transaction_begin();
    bool ok = bookmark_add(target_url.c_str(), new_title.c_str(), folder_id >= 0 ? folder_id : 0) &&
              bookmark_remove(old_url.c_str());
    if (in_tx) {
        if (ok)
            history_transaction_commit();
        else
            history_transaction_rollback();
    }
    return ok;
}

static DuplicateCleanupPreview find_duplicates_in(const std::vector<HistoryEntry> &entries) {
    DuplicateCleanupPreview preview;
    std::unordered_map<std::string, size_t> seen_count;
    // Entries are ordered most-recent first; keep the first occurrence for each canonical URL.
    for (const auto &entry : entries) {
        std::string key = canonical_dedup_key(entry.url);
        auto &cnt = seen_count[key];
        ++cnt;
        if (cnt == 2)
            ++preview.duplicate_groups;
        if (cnt >= 2) {
            ++preview.duplicate_entries;
            preview.urls_to_remove.push_back(entry.url);
        }
    }
    return preview;
}

DuplicateCleanupPreview history_preview_duplicates() {
    return find_duplicates_in(history_recent(50000));
}

size_t history_deduplicate() {
    auto preview = history_preview_duplicates();
    if (preview.urls_to_remove.empty())
        return 0;
    return static_cast<size_t>(history_delete_urls(preview.urls_to_remove));
}

DuplicateCleanupPreview bookmarks_preview_duplicates() {
    return find_duplicates_in(bookmarks_list());
}

size_t bookmarks_deduplicate() {
    auto preview = bookmarks_preview_duplicates();
    if (preview.urls_to_remove.empty())
        return 0;
    return static_cast<size_t>(bookmarks_delete_urls(preview.urls_to_remove));
}

gint64 bookmark_folder_create(gint64 parent_id, const std::string &name) {
    if (!db || name.empty() || parent_id < 0)
        return 0;
    g_autofree gchar *trimmed = g_strstrip(g_strdup(name.c_str()));
    if (!trimmed || !*trimmed)
        return 0;
    sqlite3_stmt *stmt = nullptr;
    int next_occ = 0;
    if (sqlite3_prepare_v2(db,
                           "SELECT COALESCE(MAX(occurrence), -1) + 1 FROM bookmark_folders "
                           "WHERE parent_id=?1 AND name=?2;",
                           -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, parent_id);
        sqlite3_bind_text(stmt, 2, trimmed, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            next_occ = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    return bookmark_folder_ensure(parent_id, trimmed, next_occ);
}

bool bookmark_folder_rename(gint64 id, const std::string &new_name) {
    if (!db || id <= 0 || new_name.empty())
        return false;
    g_autofree gchar *trimmed = g_strstrip(g_strdup(new_name.c_str()));
    if (!trimmed || !*trimmed)
        return false;

    gint64 parent_id = 0;
    sqlite3_stmt *q = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT parent_id FROM bookmark_folders WHERE id=?1;", -1, &q, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(q, 1, id);
    bool exists = sqlite3_step(q) == SQLITE_ROW;
    if (exists)
        parent_id = sqlite3_column_int64(q, 0);
    sqlite3_finalize(q);
    if (!exists)
        return false;

    int next_occ = 0;
    if (sqlite3_prepare_v2(db,
                           "SELECT COALESCE(MAX(occurrence), -1) + 1 FROM bookmark_folders "
                           "WHERE parent_id=?1 AND name=?2 AND id<>?3;",
                           -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, parent_id);
        sqlite3_bind_text(q, 2, trimmed, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(q, 3, id);
        if (sqlite3_step(q) == SQLITE_ROW)
            next_occ = sqlite3_column_int(q, 0);
        sqlite3_finalize(q);
    }

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE bookmark_folders SET name=?1, occurrence=?2 WHERE id=?3;", -1, &stmt, nullptr) !=
        SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, trimmed, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, next_occ);
    sqlite3_bind_int64(stmt, 3, id);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0;
    sqlite3_finalize(stmt);
    return ok;
}

bool bookmark_folder_delete(gint64 id, bool delete_contents) {
    if (!db || id <= 0)
        return false;
    gint64 parent_id = 0;
    sqlite3_stmt *q = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT parent_id FROM bookmark_folders WHERE id=?1;", -1, &q, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(q, 1, id);
    bool exists = sqlite3_step(q) == SQLITE_ROW;
    if (exists)
        parent_id = sqlite3_column_int64(q, 0);
    sqlite3_finalize(q);
    if (!exists)
        return false;

    bool in_tx = history_transaction_begin();
    bool ok = true;
    if (delete_contents) {
        sqlite3_stmt *del_bm = nullptr;
        if (sqlite3_prepare_v2(db, "DELETE FROM bookmarks WHERE folder_id=?1;", -1, &del_bm, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(del_bm, 1, id);
            ok = sqlite3_step(del_bm) == SQLITE_DONE;
            sqlite3_finalize(del_bm);
        }
    } else {
        sqlite3_stmt *mv_bm = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE bookmarks SET folder_id=?1 WHERE folder_id=?2;", -1, &mv_bm, nullptr) ==
            SQLITE_OK) {
            sqlite3_bind_int64(mv_bm, 1, parent_id);
            sqlite3_bind_int64(mv_bm, 2, id);
            ok = sqlite3_step(mv_bm) == SQLITE_DONE;
            sqlite3_finalize(mv_bm);
        }
    }
    if (ok) {
        sqlite3_stmt *mv_sub = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE bookmark_folders SET parent_id=?1 WHERE parent_id=?2;", -1, &mv_sub,
                               nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(mv_sub, 1, parent_id);
            sqlite3_bind_int64(mv_sub, 2, id);
            ok = sqlite3_step(mv_sub) == SQLITE_DONE;
            sqlite3_finalize(mv_sub);
        }
    }
    if (ok) {
        sqlite3_stmt *del_f = nullptr;
        if (sqlite3_prepare_v2(db, "DELETE FROM bookmark_folders WHERE id=?1;", -1, &del_f, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(del_f, 1, id);
            ok = sqlite3_step(del_f) == SQLITE_DONE;
            sqlite3_finalize(del_f);
        }
    }
    if (in_tx) {
        if (ok)
            history_transaction_commit();
        else
            history_transaction_rollback();
    }
    return ok;
}

bool bookmark_folder_move(gint64 id, gint64 new_parent_id) {
    if (!db || id <= 0 || new_parent_id < 0 || id == new_parent_id)
        return false;
    // Prevent cycles by walking ancestors of new_parent_id.
    gint64 cur = new_parent_id;
    int guard = 0;
    while (cur > 0 && guard++ < 128) {
        if (cur == id)
            return false;
        sqlite3_stmt *q = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT parent_id FROM bookmark_folders WHERE id=?1;", -1, &q, nullptr) !=
            SQLITE_OK)
            return false;
        sqlite3_bind_int64(q, 1, cur);
        gint64 next = (sqlite3_step(q) == SQLITE_ROW) ? sqlite3_column_int64(q, 0) : -1;
        sqlite3_finalize(q);
        if (next < 0)
            return false;
        cur = next;
    }

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE bookmark_folders SET parent_id=?1 WHERE id=?2;", -1, &stmt, nullptr) !=
        SQLITE_OK)
        return false;
    sqlite3_bind_int64(stmt, 1, new_parent_id);
    sqlite3_bind_int64(stmt, 2, id);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0;
    sqlite3_finalize(stmt);
    return ok;
}
