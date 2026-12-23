#include "omnibox.h"

#include <glib.h>

#include <unordered_map>

#include "history.h"
#include "kite_urls.h"
#include "settings.h"
#include "suggestions.h"
#include "url_utils.h"

namespace {

std::vector<OmniboxSuggestion> builtin_pages() {
    return {
        {OmniboxKind::Page, "Kite start page", KITE_NEWTAB_URL, "New tab"},
        {OmniboxKind::Page, "AI Chat", KITE_AI_URL, "Kite AI assistant"},
        {OmniboxKind::Page, "Diagnostics", "kite://diagnostics", "Versions and package updates"},
        {OmniboxKind::Page, "Flash games", KITE_FLASH_URL, "Ruffle SWF player"},
        {OmniboxKind::Page, "Reading list", KITE_READING_URL, "Notes and highlights"},
        {OmniboxKind::Page, "History", KITE_HISTORY_URL, "Kite page"},
        {OmniboxKind::Page, "Bookmarks", KITE_BOOKMARKS_URL, "Kite page"},
        {OmniboxKind::Page, "Downloads", KITE_DOWNLOADS_URL, "Manage downloaded files"},
        {OmniboxKind::Page, "Extensions", KITE_EXTENSIONS_URL, "Kite page"},
        {OmniboxKind::Page, "Profiles", KITE_PROFILES_URL, "Kite page"},
        {OmniboxKind::Page, "Sync", KITE_SYNC_URL, "Kite page"},
        {OmniboxKind::Page, "Site data & privacy", KITE_SITES_URL, "Cookies, storage, permissions, and site settings"},
        {OmniboxKind::Page, "Settings", KITE_SETTINGS_URL, "Kite page"},
        {OmniboxKind::Page, "Welcome & tour", KITE_WELCOME_URL, "Shortcuts and first-run setup"},
    };
}

} // namespace

std::vector<OmniboxSuggestion> omnibox_suggestions(const gchar *text, bool include_personal, int limit) {
    if (!text || !*text)
        return {};

    std::string query = text;
    std::string needle = lower_ascii(query);
    if (limit <= 0)
        limit = 10;

    std::vector<SuggestionCandidate> candidates;

    std::string search_target = search_url(query);
    std::string resolved = query.front() == '!' ? resolve_url_input(query) : normalize_url(query);
    if (!resolved.empty() && resolved != search_target) {
        OmniboxSuggestion open;
        open.kind = OmniboxKind::Open;
        open.title = "Open " + resolved;
        open.url = resolved;
        open.detail = "Address";
        add_candidate(candidates, open, 1020);
    }

    const gchar *engine = settings_search_engine();
    const gchar *engine_name = search_engine_display_name(engine);
    OmniboxSuggestion search;
    search.kind = OmniboxKind::Search;
    search.title = std::string("Search ") + engine_name + " for \"" + query + "\"";
    search.url = search_target;
    search.detail = engine_name;
    add_candidate(candidates, search, 1000);

    for (const auto &page : builtin_pages()) {
        if (suggestion_matches(page, needle))
            add_candidate(candidates, page, 40 + match_bonus(page, needle));
    }

    if (include_personal) {
        std::vector<PinnedLink> pins = pinned_links_list();
        std::vector<HistoryEntry> bookmarks = bookmarks_list();
        std::unordered_map<std::string, OmniboxKind> known;
        for (const auto &pin : pins)
            known[pin.url] = OmniboxKind::Pin;

        for (const auto &bookmark : bookmarks) {
            if (known.find(bookmark.url) == known.end())
                known[bookmark.url] = OmniboxKind::Bookmark;
        }

        for (const auto &entry : history_completions(query.c_str(), 30)) {
            OmniboxSuggestion suggestion;
            auto it = known.find(entry.url);
            suggestion.kind = it != known.end() ? it->second : OmniboxKind::History;
            suggestion.title = entry.title;
            suggestion.url = entry.url;
            suggestion.detail = entry.host;
            if (suggestion_matches(suggestion, needle))
                add_candidate(candidates, suggestion, 20 + match_bonus(suggestion, needle));
        }

        for (const auto &pin : pins) {
            OmniboxSuggestion suggestion;
            suggestion.kind = OmniboxKind::Pin;
            suggestion.title = pin.title;
            suggestion.url = pin.url;
            suggestion.detail = url_host(pin.url.c_str());
            if (suggestion_matches(suggestion, needle))
                add_candidate(candidates, suggestion, 20 + match_bonus(suggestion, needle));
        }

        for (const auto &bookmark : bookmarks) {
            OmniboxSuggestion suggestion;
            suggestion.kind = known[bookmark.url] == OmniboxKind::Pin ? OmniboxKind::Pin : OmniboxKind::Bookmark;
            suggestion.title = bookmark.title;
            suggestion.url = bookmark.url;
            suggestion.detail = url_host(bookmark.url.c_str());
            if (suggestion_matches(suggestion, needle))
                add_candidate(candidates, suggestion, 20 + match_bonus(suggestion, needle));
        }
    }

    return rank_suggestions(candidates, limit);
}

const char *omnibox_kind_label(OmniboxKind kind) {
    switch (kind) {
    case OmniboxKind::Search:
        return "Search";
    case OmniboxKind::Open:
        return "Address";
    case OmniboxKind::Page:
        return "Kite";
    case OmniboxKind::History:
        return "History";
    case OmniboxKind::Bookmark:
        return "Bookmark";
    case OmniboxKind::Pin:
        return "Pinned";
    }
    return "";
}
