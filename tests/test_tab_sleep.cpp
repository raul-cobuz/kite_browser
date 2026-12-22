#include "tab_sleep_logic.h"

#include <glib.h>

#include <cstdio>
#include <string>

static int failures = 0;

static void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

static void expect_str(const std::string &actual, const std::string &expected, const char *label) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s\n  expected: %s\n  actual:   %s\n", label, expected.c_str(), actual.c_str());
        failures++;
    }
}

int main() {
    check(tab_normalize_sleep_minutes(-10) == 0, "negative sleep minutes clamps to 0");
    check(tab_normalize_sleep_minutes(0) == 0, "0 disables auto-sleep");
    check(tab_normalize_sleep_minutes(30) == 30, "valid sleep minutes preserved");
    check(tab_normalize_sleep_minutes(99999) == KITE_MAX_TAB_SLEEP_MINUTES, "huge sleep minutes clamped");

    check(tab_url_is_suspendable("https://example.com/article"), "https URL is suspendable");
    check(tab_url_is_suspendable("http://localhost:3000/"), "http URL is suspendable");
    check(tab_url_is_suspendable("file:///tmp/index.html"), "file URL is suspendable");
    check(!tab_url_is_suspendable(""), "empty URL is not suspendable");
    check(!tab_url_is_suspendable("kite://ai"), "kite://ai is not suspendable");
    check(!tab_url_is_suspendable("kite://newtab"), "kite://newtab is not suspendable");
    check(!tab_url_is_suspendable("about:blank"), "about:blank is not suspendable");

    const gint64 minute = 60LL * G_USEC_PER_SEC;
    const gint64 now = 100 * minute;
    const gint64 timeout = 30 * minute;

    TabSleepCandidate base;
    base.url = "https://example.com/docs";
    base.last_active_us = 60 * minute; // 40 minutes idle
    check(tab_should_auto_suspend(base, now, timeout), "idle background web tab auto-suspends");
    check(!tab_should_auto_suspend(base, now, 0), "auto-suspend disabled when timeout is 0");

    TabSleepCandidate recent = base;
    recent.last_active_us = 85 * minute; // 15 minutes idle
    check(!tab_should_auto_suspend(recent, now, timeout), "recently used tab does not auto-suspend");

    TabSleepCandidate active = base;
    active.active = true;
    check(!tab_should_auto_suspend(active, now, timeout), "active tab never auto-suspends");

    TabSleepCandidate pinned = base;
    pinned.pinned = true;
    check(!tab_should_auto_suspend(pinned, now, timeout), "pinned tab never auto-suspends");

    TabSleepCandidate audio = base;
    audio.playing_audio = true;
    check(!tab_should_auto_suspend(audio, now, timeout), "audio-playing tab never auto-suspends");

    TabSleepCandidate loading = base;
    loading.loading = true;
    check(!tab_should_auto_suspend(loading, now, timeout), "loading tab never auto-suspends");

    TabSleepCandidate incognito = base;
    incognito.incognito = true;
    check(!tab_should_auto_suspend(incognito, now, timeout), "incognito tab never auto-suspends");

    TabSleepCandidate internal = base;
    internal.url = "kite://ai";
    check(!tab_should_auto_suspend(internal, now, timeout), "kite://ai never auto-suspends");

    TabSleepCandidate already_sleeping = base;
    already_sleeping.suspended = true;
    check(!tab_should_auto_suspend(already_sleeping, now, timeout), "already suspended tab skipped");

    expect_str(tab_fallback_title_for_url("https://www.example.com/path"), "example.com",
               "www prefix stripped in fallback title");
    expect_str(tab_fallback_title_for_url("kite://newtab"), "New Tab", "newtab fallback title");
    expect_str(tab_fallback_title_for_url("kite://settings"), "kite://settings", "internal page fallback title");
    expect_str(tab_fallback_title_for_url(""), "New Tab", "empty URL fallback title");

    if (failures) {
        std::fprintf(stderr, "%d tab sleep test(s) failed\n", failures);
        return 1;
    }
    return 0;
}
