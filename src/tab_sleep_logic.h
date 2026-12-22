#pragma once

#include <glib.h>

#include <string>

constexpr int KITE_DEFAULT_TAB_SLEEP_MINUTES = 30;
constexpr int KITE_MAX_TAB_SLEEP_MINUTES = 1440;

struct TabSleepCandidate {
    bool active = false;
    bool suspended = false;
    bool pinned = false;
    bool playing_audio = false;
    bool loading = false;
    bool incognito = false;
    std::string url;
    gint64 last_active_us = 0;
};

// Clamps tab sleep timeout minutes to [0, KITE_MAX_TAB_SLEEP_MINUTES]. 0 disables auto-sleep.
int tab_normalize_sleep_minutes(int minutes);

// Returns true when a URL belongs to a suspendable web page (not empty, kite://, or about:).
bool tab_url_is_suspendable(const std::string &url);

// Returns true when a background tab is eligible for automatic suspension.
bool tab_should_auto_suspend(const TabSleepCandidate &candidate, gint64 now_us, gint64 timeout_us);

// Derives a concise display label for a deferred/suspended tab when no page title is cached.
std::string tab_fallback_title_for_url(const std::string &url);
