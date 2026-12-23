#pragma once

#include <glib.h>

#include <string>
#include <vector>

struct HistoryEntry {
    std::string url;
    std::string title;
    std::string host;
    gint64 last_visit = 0;
    int visit_count = 0;
    gint64 folder_id = 0;
};

struct PinnedLink {
    std::string url;
    std::string title;
    gint64 added_at = 0;
};

constexpr int KITE_MAX_PINNED_LINKS = 5;

// Opens (and creates if needed) the history database. Pass nullptr to use
// ~/.local/share/kite/kite.db. Returns false when SQLite is unavailable.
bool history_init(const gchar *database_path = nullptr);
void history_close();
bool history_is_ready();

// Wraps a batch of history/bookmark/pin writes in one transaction so a bulk
// import pays a single commit instead of one per row.
bool history_transaction_begin();
bool history_transaction_commit();
void history_transaction_rollback();

void history_record_visit(const gchar *url, const gchar *title);
void history_update_title(const gchar *url, const gchar *title);

std::vector<HistoryEntry> history_recent(int limit);
std::vector<HistoryEntry> history_completions(const gchar *text, int limit);
bool history_import_entry(const gchar *url, const gchar *title, gint64 last_visit, int visit_count);
void history_delete_url(const gchar *url);
void history_clear();

struct BookmarkFolder {
    gint64 id;
    gint64 parent_id;
    std::string name;
};

bool bookmark_add(const gchar *url, const gchar *title, gint64 folder_id = 0);
gint64 bookmark_folder_ensure(gint64 parent_id, const std::string &name, int occurrence = 0);
std::vector<BookmarkFolder> bookmark_folders_list();
bool bookmark_remove(const gchar *url);
bool bookmark_toggle(const gchar *url, const gchar *title, bool *is_bookmarked);
bool bookmark_exists(const gchar *url);
gint64 bookmark_created_at(const gchar *url);
std::vector<HistoryEntry> bookmarks_list();

// Local record of entries removed since the last sync, so deletions can
// propagate through the shared file instead of being re-imported.
struct SyncDeletion {
    std::string kind; // "bookmark", "pin" or "history"
    std::string url;  // "*" means every history entry at or before deleted_at
    gint64 deleted_at = 0;
};

void sync_record_deletion(const gchar *kind, const gchar *url, gint64 deleted_at);
void sync_clear_deletion(const gchar *kind, const gchar *url);
bool sync_get_deletion(const gchar *kind, const gchar *url, gint64 *deleted_at);
std::vector<SyncDeletion> sync_deletions();
// Records a tombstone and removes the matching local rows, unless the local
// copy was created or visited after deleted_at.
void sync_apply_deletion(const gchar *kind, const gchar *url, gint64 deleted_at);
gint64 history_last_visit(const gchar *url);
gint64 history_last_host_visit(const gchar *host);

std::vector<PinnedLink> pinned_links_list();
int pinned_links_count();

// Saved AI chat conversations persisted in the profile's SQLite database.
struct AiChatRecord {
    std::string id;
    std::string title;
    gint64 updated_at = 0;
    std::string messages_json;
};

bool ai_chat_db_save(const std::string &id, const std::string &title, const std::string &messages_json);
std::vector<AiChatRecord> ai_chat_db_list(int limit = 40, const std::string &query = {});
bool ai_chat_db_get(const std::string &id, AiChatRecord &out);
bool ai_chat_db_delete(const std::string &id);
void ai_chat_db_clear();
bool pinned_link_add(const gchar *url, const gchar *title, gint64 added_at = 0);
bool pinned_link_remove(const gchar *url);
bool pinned_link_exists(const gchar *url);

struct ReadingItem {
    std::string url;
    std::string title;
    std::string note;
    std::vector<std::string> highlights;
};

bool reading_save(const ReadingItem &item);
bool reading_remove(const std::string &url);
std::vector<ReadingItem> reading_list(const char *url = nullptr);

// Persistent download history stored in kite.db.
struct DownloadRecord {
    gint64 id = 0;
    std::string filename;
    std::string url;
    std::string destination;
    gint64 received_bytes = 0;
    gint64 total_bytes = 0;
    gint64 started_at = 0;
    gint64 finished_at = 0;
    std::string state; // "in_progress", "paused", "completed", "failed", "cancelled"
    std::string error_msg;
};

gint64 download_db_insert(const DownloadRecord &rec);
bool download_db_update(const DownloadRecord &rec);
bool download_db_get(gint64 id, DownloadRecord &out);
std::vector<DownloadRecord> download_db_list(const std::string &query = "", int limit = 200);
bool download_db_delete(gint64 id);
void download_db_clear_finished();
void download_db_clear_all();
void download_db_mark_interrupted_on_startup();

// Advanced history & bookmark queries, bulk operations, duplicate cleanup, and folder management.
std::vector<HistoryEntry> history_query(const std::string &query, gint64 from_us, gint64 to_us, int limit = 300);
int history_delete_urls(const std::vector<std::string> &urls);

std::vector<HistoryEntry> bookmarks_query(const std::string &query, gint64 from_us, gint64 to_us,
                                          gint64 folder_id = -1);
int bookmarks_delete_urls(const std::vector<std::string> &urls);
int bookmarks_move_urls(const std::vector<std::string> &urls, gint64 folder_id);
bool bookmark_update(const std::string &old_url, const std::string &new_url, const std::string &new_title,
                     gint64 folder_id);

struct DuplicateCleanupPreview {
    size_t duplicate_groups = 0;
    size_t duplicate_entries = 0;
    std::vector<std::string> urls_to_remove;
};

DuplicateCleanupPreview history_preview_duplicates();
size_t history_deduplicate();
DuplicateCleanupPreview bookmarks_preview_duplicates();
size_t bookmarks_deduplicate();

gint64 bookmark_folder_create(gint64 parent_id, const std::string &name);
bool bookmark_folder_rename(gint64 id, const std::string &new_name);
bool bookmark_folder_delete(gint64 id, bool delete_contents = false);
bool bookmark_folder_move(gint64 id, gint64 new_parent_id);

bool history_snapshot(const char *path);
