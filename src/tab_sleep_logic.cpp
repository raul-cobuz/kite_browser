#include "tab_sleep_logic.h"

#include <algorithm>

#include "url_utils.h"

int tab_normalize_sleep_minutes(int minutes) {
    if (minutes <= 0)
        return 0;
    return std::min(minutes, KITE_MAX_TAB_SLEEP_MINUTES);
}

bool tab_url_is_suspendable(const std::string &url) {
    if (url.empty())
        return false;
    if (g_str_has_prefix(url.c_str(), "kite://") || g_str_has_prefix(url.c_str(), "about:"))
        return false;
    return g_str_has_prefix(url.c_str(), "http://") || g_str_has_prefix(url.c_str(), "https://") ||
           g_str_has_prefix(url.c_str(), "file://");
}

bool tab_should_auto_suspend(const TabSleepCandidate &candidate, gint64 now_us, gint64 timeout_us) {
    if (timeout_us <= 0)
        return false;
    if (candidate.active || candidate.suspended || candidate.pinned || candidate.playing_audio ||
        candidate.loading || candidate.incognito)
        return false;
    if (!tab_url_is_suspendable(candidate.url))
        return false;
    if (candidate.last_active_us <= 0 || now_us <= candidate.last_active_us)
        return false;
    return (now_us - candidate.last_active_us) >= timeout_us;
}

std::string tab_fallback_title_for_url(const std::string &url) {
    if (url.empty())
        return "New Tab";
    if (g_str_has_prefix(url.c_str(), "kite://newtab"))
        return "New Tab";
    if (g_str_has_prefix(url.c_str(), "kite://"))
        return url;
    std::string host = url_host(url);
    if (!host.empty()) {
        if (host.rfind("www.", 0) == 0 && host.size() > 4)
            host = host.substr(4);
        return host;
    }
    return url;
}
