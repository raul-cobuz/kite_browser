#include "collections.h"
#include "avatar_colors_gen.h"
#include "kite_pages.h"

#include <glib.h>
#include <sodium.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "adblock.h"
#include "adblock_rules.h"
#include "ai_chat.h"
#include "ai_logic.h"
#include "backup_schedule.h"
#include "backup_scheduler.h"
#include "bookmark_html.h"
#include "browser_importer.h"
#include "browser_window.h"
#include "bridge_logic.h"
#include "dark_mode.h"
#include "downloads.h"
#include "extensions.h"
#include "flash.h"
#include "updater_logic.h"
#include "history.h"
#include "i18n.h"
#include "page_tools.h"
#include "password_manager.h"
#include "privacy.h"
#include "profile.h"
#include "settings.h"
#include "privacy_tools.h"
#include "theme_logic.h"
#include "tracking_protection.h"
#include "url_utils.h"

static std::string html_escape(const std::string &text) {
    gchar *escaped = g_markup_escape_text(text.c_str(), (gssize)text.size());
    std::string result = escaped ? escaped : "";
    g_free(escaped);
    return result;
}

static std::string format_visit_time(gint64 micros) {
    if (micros <= 0)
        return "";
    GDateTime *dt = g_date_time_new_from_unix_local(micros / G_USEC_PER_SEC);
    if (!dt)
        return "";
    gchar *formatted = g_date_time_format(dt, "%b %e, %H:%M");
    std::string result = formatted ? formatted : "";
    g_free(formatted);
    g_date_time_unref(dt);
    return result;
}

static std::string format_backup_time(gint64 micros) {
    if (micros <= 0)
        return "";
    g_autoptr(GDateTime) dt = g_date_time_new_from_unix_local(micros / G_USEC_PER_SEC);
    if (!dt)
        return "";
    g_autofree gchar *formatted = g_date_time_format(dt, "%Y-%m-%d %H:%M");
    return formatted ? formatted : "";
}

static bool prompt_scheduled_backup_passphrase(bool updating, std::string &out_passphrase) {
    out_passphrase.clear();
    GtkWindow *parent_win = browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr;
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        updating ? "Change scheduled backup passphrase" : "Set scheduled backup passphrase",
        parent_win,
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "Cancel", GTK_RESPONSE_CANCEL,
        "Save passphrase", GTK_RESPONSE_ACCEPT, nullptr);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 14);
    gtk_box_set_spacing(box, 8);

    GtkWidget *hint = gtk_label_new(
        "Scheduled backups are always encrypted with Argon2id + XChaCha20-Poly1305.\n"
        "This passphrase is stored in your desktop Secret Service keyring for automatic runs, "
        "but you still need it to restore a backup on another machine.");
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(hint), 52);
    gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
    gtk_box_pack_start(box, hint, FALSE, FALSE, 0);

    GtkEntry *p1 = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_visibility(p1, FALSE);
    gtk_entry_set_placeholder_text(p1, "Passphrase");
    gtk_entry_set_activates_default(p1, TRUE);
    gtk_box_pack_start(box, GTK_WIDGET(p1), FALSE, FALSE, 0);

    GtkEntry *p2 = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_visibility(p2, FALSE);
    gtk_entry_set_placeholder_text(p2, "Repeat passphrase");
    gtk_entry_set_activates_default(p2, TRUE);
    gtk_box_pack_start(box, GTK_WIDGET(p2), FALSE, FALSE, 0);

    GtkLabel *err_lbl = GTK_LABEL(gtk_label_new(""));
    gtk_label_set_xalign(err_lbl, 0.0f);
    gtk_box_pack_start(box, GTK_WIDGET(err_lbl), FALSE, FALSE, 0);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_widget_show_all(GTK_WIDGET(box));

    bool accepted = false;
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        const char *t1 = gtk_entry_get_text(p1);
        const char *t2 = gtk_entry_get_text(p2);
        if (!t1 || !*t1) {
            gtk_label_set_text(err_lbl, "Enter a passphrase.");
            continue;
        }
        if (g_strcmp0(t1, t2) != 0) {
            gtk_label_set_text(err_lbl, "Passphrases do not match.");
            continue;
        }
        out_passphrase = t1;
        accepted = true;
        break;
    }
    gtk_entry_set_text(p1, "");
    gtk_entry_set_text(p2, "");
    gtk_widget_destroy(dialog);
    return accepted;
}

static std::string escape_query_value(const std::string &value) {
    gchar *escaped = g_uri_escape_string(value.c_str(), nullptr, FALSE);
    std::string result = escaped ? escaped : "";
    g_free(escaped);
    return result;
}

// Every browser run gets a fresh secret. Mutating kite:// paths are only
// honoured when the link or form carries it, so a web page (or a stale URL
// restored from a session file) cannot trigger them.
static gchar *kite_action_token = nullptr;

static std::string add_token_to_internal_links(const std::string &html) {
    if (!kite_action_token)
        return html;
    const std::string token = kite_action_token;
    std::string out;
    size_t pos = 0;
    while (true) {
        size_t start = html.find("href=\"kite://", pos);
        if (start == std::string::npos) {
            out += html.substr(pos);
            break;
        }
        size_t url_start = start + 6; // skip href="
        size_t end = html.find('"', url_start);
        if (end == std::string::npos) {
            out += html.substr(pos);
            break;
        }
        out += html.substr(pos, end - pos);
        std::string url = html.substr(url_start, end - url_start);
        out += url.find('?') == std::string::npos ? "?k=" : "&k=";
        out += token;
        pos = end;
    }
    return out;
}

static std::string add_token_to_internal_forms(const std::string &html) {
    if (!kite_action_token)
        return html;
    const std::string token = kite_action_token;
    std::string out;
    size_t pos = 0;
    while (true) {
        size_t start = html.find("<form", pos);
        if (start == std::string::npos) {
            out += html.substr(pos);
            break;
        }
        size_t tag_end = html.find('>', start);
        if (tag_end == std::string::npos) {
            out += html.substr(pos);
            break;
        }
        out += html.substr(pos, tag_end - pos + 1);
        std::string tag = html.substr(start, tag_end - start + 1);
        if (tag.find("action=\"kite://") != std::string::npos)
            out += "<input type=\"hidden\" name=\"k\" value=\"" + token + "\">";
        pos = tag_end + 1;
    }
    return out;
}

static std::string seal_internal_html(const std::string &html) {
    return add_token_to_internal_forms(add_token_to_internal_links(html));
}

static bool confirm_destructive_action(const char *title, const char *message) {
    if (!browser().main_window)
        return false;
    GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(browser().main_window), GTK_DIALOG_MODAL,
                                               GTK_MESSAGE_WARNING, GTK_BUTTONS_CANCEL, "%s", title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", message);
    gtk_dialog_add_button(GTK_DIALOG(dialog), "_Continue", GTK_RESPONSE_ACCEPT);
    gint response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    return response == GTK_RESPONSE_ACCEPT;
}

struct SearchHit {
    std::string query;
    std::string url;
    std::string engine;
};

static bool search_hit_from_entry(const HistoryEntry &entry, SearchHit &hit) {
    GError *error = nullptr;
    GUri *parsed = g_uri_parse(entry.url.c_str(), G_URI_FLAGS_NONE, &error);
    if (!parsed) {
        g_clear_error(&error);
        return false;
    }

    const gchar *host_value = g_uri_get_host(parsed);
    const gchar *path_value = g_uri_get_path(parsed);
    const gchar *query_value = g_uri_get_query(parsed);

    std::string host = host_value ? host_value : "";
    std::string path = path_value ? path_value : "";
    std::string query = query_value ? query_value : "";
    g_uri_unref(parsed);

    if (host.rfind("www.", 0) == 0)
        host = host.substr(4);
    if (host.empty())
        return false;

    std::string search_query;
    std::string engine;
    bool is_google = host == "google.com" || host.rfind("google.", 0) == 0;
    if (is_google && path.rfind("/search", 0) == 0) {
        search_query = query_param(query.c_str(), "q");
        engine = "Google";
    } else if ((host == "youtube.com" || host == "m.youtube.com") && path.rfind("/results", 0) == 0) {
        search_query = query_param(query.c_str(), "search_query");
        engine = "YouTube";
    } else if (host == "github.com" && path.rfind("/search", 0) == 0) {
        search_query = query_param(query.c_str(), "q");
        engine = "GitHub";
    } else if ((host == "wikipedia.org" || g_str_has_suffix(host.c_str(), ".wikipedia.org")) &&
               (path.rfind("/wiki/Special:Search", 0) == 0 || path.rfind("/w/index.php", 0) == 0)) {
        search_query = query_param(query.c_str(), "search");
        engine = "Wikipedia";
    } else if ((host == "reddit.com" || g_str_has_suffix(host.c_str(), ".reddit.com")) &&
               path.rfind("/search", 0) == 0) {
        search_query = query_param(query.c_str(), "q");
        engine = "Reddit";
    } else if ((host == "duckduckgo.com" || host == "html.duckduckgo.com" || host == "lite.duckduckgo.com") &&
               (path == "/" || path == "/html" || path == "/html/" || path == "/lite" || path == "/lite/")) {
        search_query = query_param(query.c_str(), "q");
        engine = "DuckDuckGo";
    } else if (host == "startpage.com" && path.rfind("/sp/search", 0) == 0) {
        search_query = query_param(query.c_str(), "query");
        engine = "Startpage";
    } else if (host == "search.brave.com" && path.rfind("/search", 0) == 0) {
        search_query = query_param(query.c_str(), "q");
        engine = "Brave";
    } else if ((host == "bing.com" || host.rfind("bing.", 0) == 0) && path.rfind("/search", 0) == 0) {
        search_query = query_param(query.c_str(), "q");
        engine = "Bing";
    }

    if (search_query.empty() || engine.empty())
        return false;

    hit.query = search_query;
    hit.url = entry.url;
    hit.engine = engine;
    return true;
}

static std::vector<SearchHit> recent_search_hits(int limit) {
    std::vector<SearchHit> hits;
    std::unordered_set<std::string> seen;
    for (const auto &entry : history_recent(200)) {
        SearchHit hit;
        if (!search_hit_from_entry(entry, hit))
            continue;

        gchar *folded = g_utf8_casefold(hit.query.c_str(), -1);
        std::string key = folded ? folded : hit.query;
        g_free(folded);
        if (!seen.insert(key).second)
            continue;

        hits.push_back(hit);
        if ((int)hits.size() >= limit)
            break;
    }
    return hits;
}

static std::string remove_href(const char *page, const std::string &url) {
    gchar *escaped = g_uri_escape_string(url.c_str(), nullptr, TRUE);
    std::string href = std::string("kite://") + page + "/remove?url=" + (escaped ? escaped : "");
    g_free(escaped);
    return href;
}

static std::string host_label(const std::string &url, const std::string &host) {
    if (!host.empty())
        return host;
    return url_host(url);
}

static std::string display_host(const std::string &host) {
    if (host.rfind("www.", 0) == 0)
        return host.substr(4);
    return host;
}

static char host_initial(const std::string &host) {
    std::string plain = display_host(host);
    for (char c : plain) {
        if (g_ascii_isalnum(c))
            return (char)g_ascii_toupper(c);
    }
    return '?';
}

static int host_hue(const std::string &host) {
    guint hash = g_str_hash(host.c_str());
    return (int)(hash % 360);
}

static std::string tile_style(const std::string &host, bool dark) {
    int hue = host_hue(host);
    if (dark)
        return "--tile-bg:hsl(" + std::to_string(hue) + ",30%,26%);--tile-fg:hsl(" + std::to_string(hue) +
               ",75%,78%)";
    return "--tile-bg:hsl(" + std::to_string(hue) + ",72%,92%);--tile-fg:hsl(" + std::to_string(hue) +
           ",62%,32%)";
}

static std::string favicon(const std::string &host, bool dark) {
    if (host.empty())
        return "<span class=\"fav\">?</span>";
    std::string letter(1, host_initial(host));
    return "<span class=\"fav\" style=\"" + tile_style(host, dark) + "\">" + html_escape(letter) + "</span>";
}

static std::string css_url_value(const std::string &value) {
    if (value.empty())
        return "";
    std::string url = value;
    gchar *scheme = g_uri_parse_scheme(value.c_str());
    if (!scheme) {
        gchar *uri = g_filename_to_uri(value.c_str(), nullptr, nullptr);
        if (uri) {
            url = uri;
            g_free(uri);
        }
    } else {
        g_free(scheme);
    }

    std::string escaped;
    for (char c : url) {
        if (c == '\\' || c == '"')
            escaped.push_back('\\');
        if (c == '\n' || c == '\r')
            escaped.push_back(' ');
        else
            escaped.push_back(c);
    }
    return escaped;
}

static std::string avatar_css_class(const std::string &id) {
    int color = profile_avatar_color(id);
    return color < 0 ? "avatar-guest" : "avatar-color-" + std::to_string(color);
}

static const char *KITE_MARK_SVG =
    "<svg class=\"kite-mark\" viewBox=\"0 0 128 128\" aria-hidden=\"true\">"
    "<defs><linearGradient id=\"kite-logo-bg\" x1=\"18\" y1=\"12\" x2=\"110\" y2=\"118\" gradientUnits=\"userSpaceOnUse\">"
    "<stop offset=\"0\" stop-color=\"#4f9cf9\"/><stop offset=\"1\" stop-color=\"#1a73e8\"/>"
    "</linearGradient></defs>"
    "<rect x=\"8\" y=\"8\" width=\"112\" height=\"112\" rx=\"26\" fill=\"url(#kite-logo-bg)\"/>"
    "<path d=\"M64 26 94 58 64 102 34 58Z\" fill=\"#ffffff\"/>"
    "<path d=\"M64 26 64 102 34 58Z\" fill=\"#dbe8fc\"/>"
    "<path d=\"M64 58 94 58 64 102Z\" fill=\"#b9d2fa\"/>"
    "<path d=\"M34 58 64 58 64 102Z\" fill=\"#eef4fe\"/>"
    "<path d=\"M64 26 94 58 64 58Z\" fill=\"#f6f9ff\"/>"
    "<path d=\"M64 102 88 121 48 121Z\" fill=\"#ffffff\" opacity=\".9\"/>"
    "</svg>";

static const char *CLOCK_SVG =
    "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"1.9\" "
    "stroke-linecap=\"round\" stroke-linejoin=\"round\"><circle cx=\"12\" cy=\"12\" r=\"8.5\"/>"
    "<path d=\"M12 7.5V12l3 2\"/></svg>";

static const char *PIN_SVG =
    "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" "
    "stroke-linecap=\"round\" stroke-linejoin=\"round\"><path d=\"M9 3.5h6l-1 6 3.5 3.5H6.5L10 9.5Z\"/>"
    "<path d=\"M12 13v7\"/></svg>";

static const char *SEARCH_SVG =
    "<svg class=\"search-icon\" viewBox=\"0 0 24 24\" aria-hidden=\"true\" fill=\"none\" stroke=\"currentColor\" "
    "stroke-width=\"2\" stroke-linecap=\"round\"><circle cx=\"11\" cy=\"11\" r=\"6.5\"/><path d=\"m16 16 4.5 "
    "4.5\"/></svg>";

static const char *INCOGNITO_SVG =
    "<svg class=\"incognito-icon\" viewBox=\"0 0 120 80\" aria-hidden=\"true\">"
    "<path d=\"M20 43c10-2 18-7 22-16h36c4 9 12 14 22 16-3 10-12 15-27 15H47c-15 0-24-5-27-15Z\" "
    "fill=\"currentColor\"/>"
    "<circle cx=\"41\" cy=\"47\" r=\"8\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"4\"/>"
    "<circle cx=\"79\" cy=\"47\" r=\"8\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"4\"/>"
    "<path d=\"M49 47h22\" stroke=\"currentColor\" stroke-width=\"4\" stroke-linecap=\"round\"/>"
    "</svg>";

static const std::string PAGE_CSS = std::string(R"CSS(
:root {
  color-scheme: light;
  --bg: #f3f6fc;
  --bg-soft: #ffffff;
  --bg-muted: #eaf0fa;
  --text: #17243c;
  --muted: #5f6368;
  --border: #d6e0ef;
  --accent: #295ed8;
  --accent-strong: #1557b0;
  --accent-soft: rgba(26, 115, 232, .10);
  --danger: #c5221f;
  --glow: rgba(66, 133, 244, .12);
  --shadow: 0 1px 2px rgba(60,64,67,.10), 0 2px 8px rgba(60,64,67,.08);
  --tile-shadow: 0 1px 2px rgba(60,64,67,.08);
}
html[data-theme="dark"] {
  color-scheme: dark;
  --bg: #111827;
  --bg-soft: #1b2537;
  --bg-muted: #25334b;
  --text: #e8eaed;
  --muted: #a4b4ce;
  --border: #34425b;
  --accent: #8bbaff;
  --accent-strong: #aecbfa;
  --accent-soft: rgba(138, 180, 248, .14);
  --danger: #f28b82;
  --glow: rgba(138, 180, 248, .10);
  --shadow: 0 1px 2px rgba(0,0,0,.45);
  --tile-shadow: 0 1px 2px rgba(0,0,0,.40);
}
* { box-sizing: border-box; }
html, body { min-height: 100%; }
body {
  margin: 0;
  background: var(--bg);
  color: var(--text);
  font-family: system-ui, -apple-system, "Segoe UI", Roboto, Ubuntu, Cantarell, sans-serif;
  font-size: 15px;
  line-height: 1.5;
  -webkit-font-smoothing: antialiased;
}
a { color: var(--accent); text-decoration: none; }
a:hover { text-decoration: underline; }
::selection { background: var(--accent-soft); }
.topbar {
  width: 100%;
  max-width: 1180px;
  margin: 0 auto;
  padding: 18px 24px;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 18px;
}
.brand {
  display: inline-flex;
  align-items: center;
  gap: 10px;
  color: var(--text);
  font-weight: 600;
  font-size: 16px;
  letter-spacing: -.02em;
}
.brand:hover { text-decoration: none; }
.kite-mark { width: 56px; height: 56px; flex: none; }
.brand .kite-mark { width: 22px; height: 22px; }
.topnav { display: flex; align-items: center; gap: 4px; }
.topnav a {
  color: var(--muted);
  font-size: 13px;
  padding: 8px 12px;
  border-radius: 999px;
}
.topnav a:hover { color: var(--text); background: var(--bg-muted); text-decoration: none; }
.badge {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  padding: 5px 12px;
  border-radius: 999px;
  background: var(--accent-soft);
  color: var(--accent);
  font-size: 12px;
  font-weight: 600;
  letter-spacing: .02em;
}
body.newtab-page {
  min-height: 100vh;
  display: flex;
  flex-direction: column;
  background:
    radial-gradient(960px 440px at 50% -160px, var(--glow), transparent 72%),
    var(--bg);
  background-attachment: fixed;
}
body.newtab-page.has-shelf .shelf { margin-top: 0; }
.hero.compact { flex: none !important; justify-content: flex-start !important; padding-top: clamp(28px, 7vh, 64px) !important; padding-bottom: 38px !important; }
body.incognito-page {
  --bg: #121214;
  --bg-soft: #1d1b22;
  --bg-muted: #2a2731;
  --text: #ece8f3;
  --muted: #a79fb3;
  --border: #3b3546;
  --accent: #c58af9;
  --accent-strong: #d7b3ff;
  --accent-soft: rgba(197, 138, 249, .14);
  --danger: #f28b82;
  --glow: rgba(142, 68, 173, .22);
  --shadow: 0 1px 2px rgba(0,0,0,.45);
  --tile-shadow: 0 1px 2px rgba(0,0,0,.4);
}
.hero {
  flex: 1 1 auto;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  width: 100%;
  max-width: 780px;
  margin: 0 auto;
  padding: 42px 24px 52px;
  text-align: center;
}
.hero .kite-mark { width: 74px; height: 74px; margin-bottom: 10px; }
.incognito-icon {
  width: 112px;
  height: 76px;
  color: var(--accent);
  margin-bottom: 16px;
}
.wordmark {
  margin: 0;
  font-size: clamp(34px, 5vw, 48px);
  font-weight: 600;
  letter-spacing: -.045em;
  line-height: 1.1;
}
.tagline {
  margin: 10px 0 30px;
  color: var(--muted);
  font-size: 16px;
  max-width: 540px;
}
.search {
  display: flex;
  align-items: center;
  gap: 12px;
  width: 100%;
  max-width: 640px;
  height: 54px;
  padding: 0 20px;
  background: var(--bg-soft);
  border: 1px solid var(--border);
  border-radius: 999px;
  box-shadow: var(--shadow);
  transition: border-color .15s ease, box-shadow .15s ease;
  text-align: left;
}
.search:focus-within {
  border-color: var(--accent);
  box-shadow: 0 0 0 4px var(--accent-soft), var(--shadow);
}
.search-icon { width: 20px; height: 20px; flex: none; color: var(--muted); }
.search input {
  flex: 1;
  min-width: 0;
  height: 100%;
  padding: 0;
  border: 0;
  outline: 0;
  background: transparent;
  color: var(--text);
  font: inherit;
  font-size: 16px;
}
.search input::placeholder { color: var(--muted); opacity: .9; }
.start-brand { display: flex; align-items: center; gap: 12px; margin-bottom: 28px; }
.start-brand .kite-mark { width: 58px; height: 58px; margin: 0; }
.hero .search { padding-right: 8px; border-radius: 18px; height: 58px; }
.search select, .search button {
  cursor: pointer; border: 0; border-radius: 11px; height: 38px; font: inherit;
  background: var(--bg-muted); color: var(--text); padding: 0 8px; font-size: 13px;
}
.search button { background: var(--accent); color: var(--bg-soft); width: 40px; font-size: 22px; }
.search button:hover { background: var(--accent-strong); }
.search select:hover { background: var(--accent-soft); }
.topnav { flex-wrap: wrap; }
.topnav a[aria-current] { color: var(--accent); background: var(--accent-soft); font-weight: 600; }
.topnav a, .list .row, .btn, .search button, .search select, .bookmark-folder summary {
  transition: background-color .15s, color .15s, transform .15s;
}
.btn:active, .shortcut:active, .search button:active { transform: scale(.96); }
:focus-visible,
a:focus-visible,
button:focus-visible,
.btn:focus-visible,
input:focus-visible,
select:focus-visible,
textarea:focus-visible,
summary:focus-visible {
  outline: 2px solid var(--accent);
  outline-offset: 2px;
}
.skip-link {
  position: absolute;
  left: -9999px;
  top: 8px;
  z-index: 1000;
  padding: 8px 14px;
  border-radius: 8px;
  background: var(--accent);
  color: #ffffff;
  font-size: 13px;
  font-weight: 600;
  text-decoration: none;
}
html[data-theme="dark"] .skip-link { color: #121214; }
.skip-link:focus { left: 12px; text-decoration: none; }
.bookmark-folder summary:hover { background: var(--bg-muted); border-radius: 8px; }
.collection-tools { display: flex; gap: 12px; align-items: center; margin-bottom: 16px; }
.collection-tools input {
  flex: 1; min-width: 0; border: 1px solid var(--border); background: var(--bg-soft);
  color: var(--text); padding: 12px 16px; border-radius: 12px; font: inherit;
}
.collection-tools output { color: var(--muted); font-size: 13px; }
.list [hidden] { display: none; }
@media (max-width: 480px) {
  .hero .search { gap: 6px; padding-left: 12px; }
  .search select { max-width: 90px; }
  .search .search-icon { display: none; }
  .topbar { flex-direction: column; }
  .topnav { justify-content: center; }
}
.shortcuts {
  width: 100%;
  max-width: 720px;
  margin: 34px auto 0;
  display: flex;
  flex-wrap: wrap;
  justify-content: center;
  gap: 16px 8px;
}
.shortcut {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 8px;
  width: 82px;
  padding: 6px 4px;
  border-radius: 12px;
  color: var(--text);
  transition: background-color .15s ease, transform .15s ease;
}
.shortcut:hover { background: var(--accent-soft); text-decoration: none; transform: translateY(-1px); }
.shortcut .tile {
  width: 54px;
  height: 54px;
  border-radius: 16px;
  display: flex;
  align-items: center;
  justify-content: center;
  background: var(--tile-bg, var(--bg-soft));
  color: var(--tile-fg, var(--accent));
  border: 1px solid rgba(127, 127, 127, .14);
  box-shadow: var(--tile-shadow);
  font-size: 22px;
  font-weight: 600;
}
.shortcut .tile.fixed { background: var(--accent-soft); color: var(--accent); border-color: transparent; }
.shortcut .tile svg { width: 26px; height: 26px; }
.shortcut .name {
  max-width: 100%;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  font-size: 12px;
  color: var(--muted);
}
.shortcut:hover .name { color: var(--text); }

/* Recent searches strip */
.recent-searches {
  display: flex;
  align-items: center;
  gap: 12px;
  width: 100%;
  max-width: 720px;
  margin: 20px auto 0;
  padding: 7px 10px 7px 14px;
  background: var(--bg-soft);
  border: 1px solid var(--border);
  border-radius: 16px;
  box-shadow: var(--tile-shadow);
  text-align: left;
  overflow: hidden;
}
.rs-label {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  flex: none;
  color: var(--muted);
  font-size: 11px;
  font-weight: 700;
  letter-spacing: .07em;
  text-transform: uppercase;
  white-space: nowrap;
}
.rs-label svg { width: 14px; height: 14px; }
.rs-chips {
  display: flex;
  align-items: center;
  gap: 7px;
  overflow-x: auto;
  padding: 2px;
  scrollbar-width: none;
}
.rs-chips::-webkit-scrollbar { display: none; }
.search-chip {
  display: inline-flex;
  align-items: center;
  gap: 7px;
  padding: 7px 12px;
  border-radius: 999px;
  background: var(--bg-muted);
  border: 1px solid transparent;
  color: var(--text);
  font-size: 12.5px;
  white-space: nowrap;
  transition: background-color .15s ease, border-color .15s ease, color .15s ease, transform .15s ease;
}
.search-chip:hover {
  background: var(--accent-soft);
  border-color: var(--accent);
  color: var(--accent);
  text-decoration: none;
  transform: translateY(-1px);
}
.search-chip .q { max-width: 230px; overflow: hidden; text-overflow: ellipsis; }
.search-chip .go { color: var(--muted); font-size: 12px; }
.search-chip:hover .go { color: var(--accent); }

/* Quick links: pinned and recent */
.quicklinks {
  width: 100%;
  max-width: 820px;
  margin: 30px auto 0;
  text-align: left;
}
.quicklinks + .quicklinks { margin-top: 22px; }
.quicklinks-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  min-height: 26px;
  padding: 0 6px;
  margin-bottom: 8px;
}
.quicklinks-head h2 {
  margin: 0;
  color: var(--muted);
  font-size: 11.5px;
  font-weight: 700;
  letter-spacing: .09em;
  text-transform: uppercase;
}
.quicklinks-links { display: flex; align-items: center; gap: 14px; font-size: 12px; }
.quicklinks-note { color: var(--muted); font-size: 11.5px; }
.quicklinks-empty {
  margin: 0;
  padding: 14px 16px;
  border: 1px dashed var(--border);
  border-radius: 14px;
  color: var(--muted);
  font-size: 13px;
}
.quicklinks .shortcuts {
  width: 100%;
  max-width: none;
  margin: 0;
  justify-content: flex-start;
  gap: 12px 6px;
}
.pinned-shortcuts .pin-card { position: relative; width: 82px; }
.pin-card .shortcut { width: 100%; }
.pin-card .tile { position: relative; }
.pin-flag {
  position: absolute;
  right: -4px;
  bottom: -4px;
  width: 18px;
  height: 18px;
  display: flex;
  align-items: center;
  justify-content: center;
  border-radius: 50%;
  border: 1px solid var(--border);
  background: var(--bg-soft);
  color: var(--accent);
}
.pin-flag svg { width: 10px; height: 10px; }
.pin-remove {
  position: absolute;
  top: -7px;
  right: 0;
  z-index: 2;
  width: 22px;
  height: 22px;
  display: flex;
  align-items: center;
  justify-content: center;
  border-radius: 50%;
  border: 1px solid var(--border);
  background: var(--bg-soft);
  color: var(--muted);
  font-size: 15px;
  line-height: 1;
  opacity: 0;
  transform: scale(.85);
  transition: opacity .15s ease, transform .15s ease, color .15s ease, border-color .15s ease;
}
.pin-card:hover .pin-remove,
.pin-card:focus-within .pin-remove { opacity: 1; transform: none; }
.pin-remove:hover { color: var(--danger); border-color: var(--danger); text-decoration: none; }
.pin-add { position: relative; }
.pin-add summary {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  padding: 6px 12px;
  border: 1px solid var(--border);
  border-radius: 999px;
  background: var(--bg-soft);
  color: var(--muted);
  font-size: 12px;
  cursor: pointer;
  list-style: none;
  transition: background-color .15s ease, border-color .15s ease, color .15s ease;
}
.pin-add summary::-webkit-details-marker { display: none; }
.pin-add summary:hover,
.pin-add[open] summary { color: var(--accent); background: var(--accent-soft); border-color: var(--accent); }
.pin-add summary .plus { font-size: 15px; line-height: 1; }
.pin-form {
  position: absolute;
  right: 0;
  top: calc(100% + 8px);
  z-index: 20;
  display: grid;
  grid-template-columns: minmax(110px, .9fr) minmax(160px, 1.3fr) auto;
  gap: 8px;
  width: min(500px, calc(100vw - 48px));
  padding: 12px;
  border: 1px solid var(--border);
  border-radius: 14px;
  background: var(--bg-soft);
  box-shadow: 0 10px 30px rgba(0, 0, 0, .16);
}
.pin-form input {
  min-width: 0;
  padding: 9px 12px;
  border: 1px solid var(--border);
  border-radius: 10px;
  outline: 0;
  background: var(--bg);
  color: var(--text);
  font: inherit;
  font-size: 13px;
}
.pin-form input:focus { border-color: var(--accent); box-shadow: 0 0 0 3px var(--accent-soft); }
.btn {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 6px;
  padding: 8px 14px;
  border: 1px solid var(--border);
  border-radius: 10px;
  background: var(--bg-soft);
  color: var(--text);
  font-size: 12.5px;
  font-weight: 600;
  cursor: pointer;
  transition: background-color .15s ease, border-color .15s ease, color .15s ease;
}
.btn:hover { background: var(--bg-muted); text-decoration: none; }
.btn.primary { border-color: var(--accent); background: var(--accent); color: #fff; }
html[data-theme="dark"] .btn.primary { color: #121214; }
.btn.primary:hover { background: var(--accent-strong); border-color: var(--accent-strong); }
.btn.danger { color: var(--danger); }
.btn.danger:hover { border-color: var(--danger); background: var(--accent-soft); }
.settings-card {
  margin: 0 0 16px;
  padding: 16px 18px;
  border: 1px solid var(--border);
  border-radius: 16px;
  background: var(--bg-soft);
  box-shadow: var(--tile-shadow);
}
.settings-card h2 { margin: 0 0 6px; font-size: 15px; }
.settings-card p { margin: 0 0 12px; color: var(--muted); font-size: 13px; }
.settings-form {
  display: grid;
  grid-template-columns: minmax(160px, 1.4fr) auto;
  gap: 8px;
  align-items: center;
}
.settings-form.wide { grid-template-columns: minmax(180px, 1.6fr) minmax(140px, 1fr) auto; }
.settings-form input[type="text"], .settings-form select {
  min-width: 0;
  padding: 9px 12px;
  border: 1px solid var(--border);
  border-radius: 10px;
  outline: 0;
  background: var(--bg);
  color: var(--text);
  font: inherit;
  font-size: 13px;
}
.settings-form input[type="text"]:focus, .settings-form select:focus {
  border-color: var(--accent);
  box-shadow: 0 0 0 3px var(--accent-soft);
}
.settings-check {
  display: flex;
  align-items: flex-start;
  gap: 10px;
  margin: 0 0 10px;
  color: var(--text);
  font-size: 13px;
}
.settings-check input { margin-top: 2px; }
.profile-list, .sync-actions { display: flex; flex-direction: column; gap: 12px; }
.profile-card {
  display: flex;
  align-items: flex-start;
  gap: 14px;
  padding: 16px 18px;
  border: 1px solid var(--border);
  border-radius: 16px;
  background: var(--bg-soft);
  box-shadow: var(--tile-shadow);
}
.profile-card.current { border-color: var(--accent); box-shadow: 0 0 0 1px var(--accent-soft); }
.profile-main { flex: 1; min-width: 0; }
.profile-title { display: flex; align-items: center; flex-wrap: wrap; gap: 8px; }
.profile-title strong { font-size: 14.5px; }
.profile-meta { margin: 6px 0 0; color: var(--muted); font-size: 12px; word-break: break-all; }
.profile-actions { display: flex; flex-wrap: wrap; gap: 8px; margin-top: 10px; }
.quicklink-list { display: flex; flex-direction: column; gap: 8px; margin: 0 0 14px; }
.quicklink-row {
  display: grid;
  grid-template-columns: minmax(90px, .8fr) minmax(120px, 1.6fr) auto;
  gap: 10px;
  align-items: center;
  padding: 8px 10px;
  border: 1px solid var(--border);
  border-radius: 10px;
  background: var(--bg);
  font-size: 12.5px;
}
.quicklink-name { font-weight: 600; overflow: hidden; text-overflow: ellipsis; }
.quicklink-url { color: var(--muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
@media (max-width: 620px) {
  .settings-form, .settings-form.wide, .quicklink-row { grid-template-columns: 1fr; }
}
.newtab-notice {
  width: 100%;
  max-width: 640px;
  margin: 18px auto 0;
  text-align: left;
}

/* Start-page customization */
.newtab-clock {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 2px;
  margin: 0 0 12px;
  color: var(--muted);
}
.newtab-clock .clock-time {
  color: var(--text);
  font-size: clamp(30px, 4vw, 40px);
  font-weight: 600;
  letter-spacing: -.04em;
  line-height: 1.05;
}
.newtab-clock .clock-date {
  font-size: 11px;
  font-weight: 700;
  letter-spacing: .11em;
  text-transform: uppercase;
}
.weather-widget {
  display: inline-flex;
  align-items: center;
  gap: 8px;
  margin: 16px auto 0;
  padding: 8px 14px;
  border: 1px solid var(--border);
  border-radius: 999px;
  background: var(--bg-soft);
  color: var(--muted);
  font-size: 12.5px;
  line-height: 1.2;
  text-decoration: none;
}
.weather-widget[hidden] { display: none; }
.weather-widget:hover { border-color: var(--accent); color: var(--accent); text-decoration: none; }
.weather-widget .weather-icon { font-size: 16px; }
.weather-widget .weather-temp { color: var(--text); font-weight: 700; font-size: 14px; }
.weather-widget:hover .weather-temp { color: var(--accent); }
.weather-widget .weather-city { color: var(--muted); font-size: 11.5px; }
.newtab-tools {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: center;
  gap: 8px 16px;
  margin-top: 14px;
  color: var(--muted);
  font-size: 12px;
}
.newtab-tools a { color: var(--muted); }
.newtab-tools a:hover { color: var(--accent); text-decoration: none; }
body.newtab-page.compact-layout .hero {
  flex: none;
  justify-content: flex-start;
  padding-top: clamp(22px, 5vh, 46px);
  padding-bottom: 28px;
}
body.newtab-page.compact-layout .hero .kite-mark { width: 52px; height: 52px; }
body.newtab-page.compact-layout .tagline { margin: 6px 0 18px; }
body.newtab-page.custom-bg { background-size: cover; background-position: center; background-attachment: fixed; }
body.newtab-page.custom-bg .hero,
body.newtab-page.custom-bg .shelf { position: relative; }
.custom-quicklinks .pin-card .tile { background: var(--tile-bg, var(--bg-soft)); }
.guest-card { border-style: dashed; }

.shelf {
  width: 100%;
  max-width: 980px;
  margin: 0 auto;
  padding: 0 24px 48px;
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(300px, 1fr));
  gap: 18px;
}
.panel {
  background: var(--bg-soft);
  border: 1px solid var(--border);
  border-radius: 16px;
  padding: 18px 20px;
  box-shadow: var(--shadow);
  text-align: left;
  min-width: 0;
}
.panel h2 {
  display: flex;
  align-items: center;
  gap: 8px;
  margin: 0 0 8px;
  font-size: 15px;
  font-weight: 600;
  letter-spacing: -.01em;
}
.panel h2::before {
  content: "";
  width: 4px;
  height: 14px;
  flex: none;
  border-radius: 999px;
  background: var(--accent);
}
.panel .more {
  display: inline-block;
  margin-top: 8px;
  font-size: 12px;
  color: var(--accent);
}
.panel .empty { margin: 8px 0 2px; color: var(--muted); font-size: 13px; }
.list { list-style: none; margin: 0; padding: 0; display: flex; flex-direction: column; gap: 2px; }
.list .item { display: flex; align-items: center; gap: 6px; min-width: 0; }
.list .row {
  flex: 1;
  min-width: 0;
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 7px 8px;
  margin: 0 -8px;
  border-radius: 9px;
  color: var(--text);
}
.list .row:hover { background: var(--bg-muted); text-decoration: none; }
.fav {
  width: 24px;
  height: 24px;
  flex: none;
  display: flex;
  align-items: center;
  justify-content: center;
  border-radius: 7px;
  background: var(--tile-bg, var(--bg-muted));
  color: var(--tile-fg, var(--muted));
  font-size: 12px;
  font-weight: 600;
}
.meta { flex: 1; min-width: 0; display: flex; flex-direction: column; gap: 1px; }
.title {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  font-size: 13px;
  line-height: 1.35;
}
.url {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  font-size: 11px;
  color: var(--muted);
}
.remove {
  flex: none;
  padding: 4px 6px;
  border-radius: 6px;
  color: var(--muted);
  font-size: 11px;
}
.remove:hover { color: var(--danger); background: var(--bg-muted); text-decoration: none; }
.privacy-card { max-width: 640px; margin-top: 30px; }
.privacy-card p { margin: 0 0 10px; }
.privacy-card .plain { margin: 0; padding-left: 18px; color: var(--muted); font-size: 13px; }
.privacy-card .plain li { margin: 4px 0; }
.content-page { min-height: 100vh; display: flex; flex-direction: column; }
.content { width: 100%; max-width: 900px; margin: 0 auto; padding: 26px 24px 56px; flex: 1; }
.page-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 16px;
  margin: 0 0 20px;
}
.page-header h1 { margin: 0; font-size: 28px; letter-spacing: -.03em; font-weight: 600; }
.page-header .count { color: var(--muted); font-size: 13px; font-weight: 400; margin-left: 8px; }
.page-actions { display: flex; flex-wrap: wrap; gap: 8px; }
.bookmark-folder summary { cursor: pointer; padding: 12px 8px; font-weight: 600; overflow-wrap: anywhere; }
.bookmark-folder details > .list, .bookmark-folder .empty { margin-inline-start: 16px; }
.danger-link {
  flex: none;
  color: var(--danger);
  border: 1px solid var(--border);
  border-radius: 999px;
  padding: 7px 13px;
  font-size: 12px;
  background: var(--bg-soft);
}
.danger-link:hover { border-color: var(--danger); text-decoration: none; }
.notice {
  margin: 0 0 18px;
  padding: 12px 16px;
  border: 1px solid var(--border);
  border-left: 3px solid var(--accent);
  border-radius: 10px;
  background: var(--bg-soft);
  color: var(--muted);
  font-size: 13px;
}
.empty-state {
  padding: 26px 20px;
  border: 1px dashed var(--border);
  border-radius: 14px;
  color: var(--muted);
  text-align: center;
  background: var(--bg-soft);
}
.extensions { display: flex; flex-direction: column; gap: 12px; }
.extension-card {
  display: flex;
  align-items: flex-start;
  gap: 14px;
  padding: 16px 18px;
  border: 1px solid var(--border);
  border-radius: 16px;
  background: var(--bg-soft);
  box-shadow: var(--tile-shadow);
}
.ext-icon {
  width: 44px;
  height: 44px;
  flex: none;
  display: flex;
  align-items: center;
  justify-content: center;
  border-radius: 13px;
  background: var(--accent-soft);
  color: var(--accent);
  font-size: 18px;
  font-weight: 700;
}
.ext-main { flex: 1; min-width: 0; }
.ext-title { display: flex; align-items: center; flex-wrap: wrap; gap: 8px; }
.ext-title strong { font-size: 14.5px; }
.ext-version { color: var(--muted); font-size: 11.5px; }
.ext-state {
  padding: 2px 8px;
  border-radius: 999px;
  font-size: 10.5px;
  font-weight: 700;
  letter-spacing: .04em;
  text-transform: uppercase;
}
.ext-state.enabled { color: var(--accent); background: var(--accent-soft); }
.ext-state.disabled { color: var(--muted); background: var(--bg-muted); }
.ext-state.error { color: var(--danger); background: var(--accent-soft); }
.ext-description { margin: 6px 0 0; color: var(--muted); font-size: 13px; }
.ext-meta {
  margin: 6px 0 0;
  overflow: hidden;
  color: var(--muted);
  font-size: 11.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}
.ext-error { margin: 6px 0 0; color: var(--danger); font-size: 12.5px; }
.ext-actions { display: flex; flex-wrap: wrap; gap: 8px; margin-top: 10px; }
.ext-note { margin: 8px 0 0; color: var(--muted); font-size: 13px; }
.ext-note code, .code { font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; }
.code {
  margin: 10px 0 0;
  padding: 12px 14px;
  overflow: auto;
  border: 1px solid var(--border);
  border-radius: 12px;
  background: var(--bg-muted);
  color: var(--text);
  font-size: 12px;
  line-height: 1.5;
  white-space: pre;
  tab-size: 2;
}
.page-footer {
  max-width: 900px;
  width: 100%;
  margin: 0 auto;
  padding: 18px 24px 28px;
  color: var(--muted);
  font-size: 12px;
  display: flex;
  gap: 14px;
  align-items: center;
}
.page-footer a { color: var(--muted); }
.page-footer a:hover { color: var(--text); }
@media (max-width: 620px) {
  .topbar { padding: 14px 16px; }
  .topnav a { padding: 7px 9px; }
  .hero { padding: 28px 18px 36px; }
  .hero .kite-mark { width: 62px; height: 62px; }
  .shelf { padding: 0 16px 32px; grid-template-columns: 1fr; }
  .content { padding: 18px 16px 44px; }
  .page-header { align-items: flex-start; flex-direction: column; }
  .page-footer { padding: 14px 16px 24px; }
  .recent-searches { flex-direction: column; align-items: stretch; gap: 6px; }
  .rs-label { padding-left: 2px; }
  .pin-form { grid-template-columns: 1fr; }
  .extension-card { flex-direction: column; }
}
@media (prefers-reduced-motion: reduce) {
  * { transition: none !important; }
}
body.ai-page {
  height: 100vh;
  overflow: hidden;
  display: flex;
  flex-direction: column;
}
.ai-shell {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  max-width: 900px;
  width: 100%;
  margin: 0 auto;
  padding: 0 24px 16px;
}
body.ai-sidebar .ai-shell {
  max-width: none;
  padding: 0 12px 12px;
}
.ai-bar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  padding: 10px 0;
  border-bottom: 1px solid var(--border);
  flex-shrink: 0;
}
.ai-bar-left {
  display: flex;
  align-items: center;
  gap: 8px;
  min-width: 0;
}
.ai-bar-left .kite-mark {
  width: 22px;
  height: 22px;
  flex-shrink: 0;
}
.ai-title {
  font-size: 15px;
  font-weight: 700;
  white-space: nowrap;
}
.ai-pill {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 3px 9px;
  border-radius: 999px;
  font-size: 12px;
  font-weight: 500;
  background: var(--bg-muted);
  color: var(--muted);
  max-width: 260px;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}
.ai-bar-actions {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
}
.ai-btn-sm {
  padding: 5px 10px;
  font-size: 12px;
  border-radius: 8px;
}
.ai-messages {
  flex: 1;
  min-height: 0;
  overflow-y: auto;
  padding: 16px 2px;
  display: flex;
  flex-direction: column;
  gap: 12px;
}
.ai-empty {
  margin: auto 0;
  text-align: center;
  padding: 24px 12px;
  color: var(--muted);
}
.ai-empty h2 {
  margin: 0 0 8px;
  color: var(--text);
  font-size: 20px;
}
.ai-empty p {
  margin: 0 auto 14px;
  max-width: 480px;
  font-size: 13.5px;
  line-height: 1.5;
}
.ai-chips {
  display: flex;
  flex-wrap: wrap;
  justify-content: center;
  gap: 8px;
  margin-top: 12px;
}
.ai-chip {
  appearance: none;
  border: 1px solid var(--border);
  background: var(--bg-soft);
  color: var(--text);
  border-radius: 999px;
  padding: 7px 13px;
  font-size: 12.5px;
  cursor: pointer;
  transition: background .15s, border-color .15s;
}
.ai-chip:hover {
  background: var(--accent-soft);
  border-color: var(--accent);
}
.ai-msg {
  display: flex;
  flex-direction: column;
  gap: 4px;
  max-width: 88%;
}
.ai-msg.user {
  align-self: flex-end;
}
.ai-msg.assistant,
.ai-msg.error {
  align-self: flex-start;
  max-width: 94%;
}
.ai-msg-role {
  font-size: 11px;
  font-weight: 600;
  color: var(--muted);
  padding: 0 4px;
}
.ai-msg.user .ai-msg-role {
  text-align: right;
}
.ai-bubble {
  padding: 10px 14px;
  border-radius: 14px;
  font-size: 14px;
  line-height: 1.55;
  word-break: break-word;
  border: 1px solid var(--border);
  background: var(--bg-soft);
  color: var(--text);
  box-shadow: var(--tile-shadow);
}
.ai-msg.user .ai-bubble {
  background: var(--accent);
  color: #ffffff;
  border-color: transparent;
  white-space: pre-wrap;
}
html[data-theme="dark"] .ai-msg.user .ai-bubble {
  color: #0b1220;
}
.ai-msg.error .ai-bubble {
  border-color: var(--danger);
  background: rgba(197, 34, 31, .08);
  color: var(--text);
}
.ai-error-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
  margin-top: 10px;
}
.ai-bubble p { margin: 0 0 8px; }
.ai-bubble p:last-child { margin-bottom: 0; }
.ai-bubble h1, .ai-bubble h2, .ai-bubble h3 {
  margin: 10px 0 6px;
  font-size: 15px;
  line-height: 1.35;
}
.ai-bubble h1:first-child, .ai-bubble h2:first-child, .ai-bubble h3:first-child {
  margin-top: 0;
}
.ai-bubble ul, .ai-bubble ol {
  margin: 4px 0 8px;
  padding-left: 20px;
}
.ai-bubble li { margin: 2px 0; }
.ai-bubble code {
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 12.5px;
  padding: 1px 5px;
  border-radius: 5px;
  background: var(--bg-muted);
}
.ai-code-wrap {
  margin: 8px 0;
  border: 1px solid var(--border);
  border-radius: 10px;
  overflow: hidden;
  background: var(--bg-muted);
}
.ai-code-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  padding: 4px 10px;
  font-size: 11px;
  color: var(--muted);
  border-bottom: 1px solid var(--border);
}
.ai-code-copy {
  appearance: none;
  border: 1px solid var(--border);
  background: var(--bg-soft);
  color: var(--text);
  border-radius: 6px;
  padding: 2px 7px;
  font-size: 11px;
  cursor: pointer;
}
.ai-code-copy:hover { border-color: var(--accent); }
.ai-code-wrap pre {
  margin: 0;
  padding: 10px 12px;
  overflow-x: auto;
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 12.5px;
  line-height: 1.45;
}
.ai-code-wrap pre code {
  padding: 0;
  background: transparent;
}
.ai-cursor::after {
  content: "▍";
  display: inline-block;
  margin-left: 2px;
  color: var(--accent);
  animation: ai-blink 1s steps(1) infinite;
}
@keyframes ai-blink {
  50% { opacity: 0; }
}
.ai-context-bar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
  padding: 7px 11px;
  margin-bottom: 8px;
  border-radius: 10px;
  border: 1px solid var(--border);
  background: var(--accent-soft);
  font-size: 12.5px;
  color: var(--text);
  flex-shrink: 0;
}
.ai-context-bar[hidden] { display: none; }
.ai-context-info {
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}
.ai-composer-wrap {
  flex-shrink: 0;
  padding-top: 8px;
  border-top: 1px solid var(--border);
}
#templates, #model-choice { max-width:min(100%, 170px); }
#model-choice[hidden] { display:none; }
.ai-page-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
  margin-bottom: 8px;
}
.ai-composer {
  display: flex;
  align-items: flex-end;
  gap: 8px;
  padding: 8px 10px;
  border-radius: 14px;
  border: 1px solid var(--border);
  background: var(--bg-soft);
  box-shadow: var(--tile-shadow);
}
.ai-composer:focus-within {
  border-color: var(--accent);
  box-shadow: 0 0 0 3px var(--glow);
}
.ai-composer textarea {
  flex: 1;
  border: none;
  outline: none;
  resize: none;
  background: transparent;
  color: var(--text);
  font: inherit;
  font-size: 14px;
  line-height: 1.45;
  max-height: 140px;
  min-height: 22px;
  padding: 2px 4px;
}
.ai-settings-grid {
  display: grid;
  grid-template-columns: 1fr;
  gap: 10px;
  margin-top: 10px;
}
.ai-settings-field {
  display: flex;
  flex-direction: column;
  gap: 4px;
  font-size: 13px;
}
.ai-settings-field label {
  font-weight: 600;
  color: var(--text);
}
.ai-settings-field input,
.ai-settings-field select {
  padding: 9px 11px;
  border-radius: 10px;
  border: 1px solid var(--border);
  background: var(--bg);
  color: var(--text);
  font: inherit;
}
.ai-hint {
  margin: 4px 0 0;
  font-size: 12.5px;
  color: var(--muted);
}
body.ai-page[data-font-size="small"] .ai-bubble { font-size: 12.5px; }
body.ai-page[data-font-size="large"] .ai-bubble { font-size: 16px; }
.ai-bar select.ai-select {
  padding: 4px 8px;
  border-radius: 8px;
  border: 1px solid var(--border);
  background: var(--bg-soft);
  color: var(--text);
  font: inherit;
  font-size: 12px;
}
.ai-history-drawer {
  border-bottom: 1px solid var(--border);
  padding: 10px 0;
  max-height: 220px;
  overflow-y: auto;
  flex-shrink: 0;
}
.ai-history-drawer[hidden] { display: none; }
.ai-history-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: 8px;
  font-size: 12px;
  font-weight: 600;
  color: var(--muted);
}
.ai-history-list {
  display: flex;
  flex-direction: column;
  gap: 5px;
}
.ai-history-row {
  display: flex;
  align-items: center;
  gap: 6px;
}
.ai-history-item {
  flex: 1;
  text-align: left;
  padding: 6px 10px;
  border-radius: 8px;
  border: 1px solid var(--border);
  background: var(--bg-soft);
  color: var(--text);
  font: inherit;
  font-size: 12.5px;
  cursor: pointer;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}
.ai-history-item:hover,
.ai-history-item.active {
  border-color: var(--accent);
  background: var(--accent-soft);
}
.accent-swatches {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
  margin-top: 6px;
}
.accent-swatch {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  padding: 6px 11px;
  border-radius: 999px;
  border: 1px solid var(--border);
  background: var(--bg);
  color: var(--text);
  font-size: 12.5px;
  cursor: pointer;
}
.accent-swatch input { margin: 0; }
.accent-dot {
  width: 12px;
  height: 12px;
  border-radius: 999px;
  display: inline-block;
}
.toolbar-checks {
  display: grid;
  grid-template-columns: repeat(auto-fill, minmax(170px, 1fr));
  gap: 6px 12px;
  margin-top: 8px;
}
.newtab-greeting {
  margin: -4px 0 12px;
  font-size: 16px;
  font-weight: 500;
  color: var(--muted);
  text-align: center;
}
body.newtab-page.custom-bg {
  position: relative;
  background-image: none;
}
body.newtab-page.custom-bg::before {
  content: "";
  position: fixed;
  inset: -24px;
  z-index: -2;
  background-size: cover;
  background-position: center;
}
body.newtab-page.custom-bg::after {
  content: "";
  position: fixed;
  inset: 0;
  z-index: -1;
}
.custom-shortcuts .pin-card[draggable="true"] {
  cursor: grab;
}
.custom-shortcuts .pin-card.dragging {
  opacity: 0.45;
}
.custom-shortcuts .pin-card.drag-over {
  outline: 2px dashed var(--accent);
  outline-offset: 2px;
  border-radius: 14px;
}
.site-checks {
  display: flex;
  flex-wrap: wrap;
  gap: 8px 18px;
  margin: 12px 0;
}
.site-checks .settings-check { margin: 0; }
.site-list { display: flex; flex-direction: column; gap: 12px; }
.site-head {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 12px;
  flex-wrap: wrap;
}
.site-host { font-size: 15px; word-break: break-word; }
.site-origins { margin-top: 3px; color: var(--muted); font-size: 12px; word-break: break-all; }
.site-meta-grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(170px, 1fr));
  gap: 10px 14px;
  margin-top: 12px;
  padding-top: 12px;
  border-top: 1px solid var(--border);
}
.site-metric-label {
  font-size: 11px;
  font-weight: 700;
  letter-spacing: .06em;
  text-transform: uppercase;
  color: var(--muted);
  margin-bottom: 4px;
}
.site-metric-val { font-size: 12.5px; color: var(--text); word-break: break-word; }
.site-pills { display: flex; flex-wrap: wrap; gap: 6px; margin-top: 4px; }
.site-pill {
  display: inline-flex;
  align-items: center;
  padding: 2px 8px;
  border-radius: 999px;
  background: var(--bg-muted);
  border: 1px solid var(--border);
  font-size: 11.5px;
  color: var(--text);
}
.site-pill.warn { border-color: var(--accent); background: var(--accent-soft); color: var(--accent); }
)CSS") + kAvatarCss;

static const char *SEARCH_JS = R"JS(
<script>
(function () {
  function looksLikeUrl(text) {
    if (/^(localhost|\[[0-9a-f:]+\]|[0-9]{1,3}(\.[0-9]{1,3}){3})(:[0-9]+)?([\/?#]|$)/i.test(text)) return 2;
    if (!/\s/.test(text) && /^[^\/]+\.[^\/]{2,}([\/?#].*)?$/i.test(text)) return 1;
    return 0;
  }
  function targetFor(text, engine) {
    if (/^(https?:\/\/|file:\/\/|kite:\/\/)/i.test(text)) return text;
    var bang = text.match(/^!([a-z0-9_-]+)\s+([\s\S]+)$/i);
    if (bang) {
      var item = document.querySelector('[data-bang="' + bang[1].toLowerCase() + '"]');
      if (item) return item.dataset.pattern.replace('%s', encodeURIComponent(bang[2].trim()));
    }
    var kind = looksLikeUrl(text);
    if (kind === 2) return 'http://' + text;
    if (kind === 1) return 'https://' + text;
    return engine.replace('%s', encodeURIComponent(text));
  }
  document.querySelectorAll('form[data-kite-search]').forEach(function (form) {
    form.addEventListener('submit', function (event) {
      var input = form.querySelector('input[type="text"]');
      var text = input && input.value ? input.value.trim() : '';
      event.preventDefault();
      if (!text) {
        if (input) input.focus();
        return;
      }
      window.location.href = targetFor(text, form.querySelector('select').selectedOptions[0].dataset.pattern);
    });
  });
})();
</script>
)JS";

static const char *NEWTAB_JS = R"JS(
<script>
(function () {
  var timeEl = document.getElementById('kite-clock-time');
  var dateEl = document.getElementById('kite-clock-date');
  function tick() {
    if (!timeEl) return;
    var now = new Date();
    timeEl.textContent = now.toLocaleTimeString([], {hour: '2-digit', minute: '2-digit'});
    if (dateEl) {
      dateEl.textContent = now.toLocaleDateString([], {weekday: 'long', month: 'long', day: 'numeric'});
    }
  }
  tick();
  if (timeEl) setInterval(tick, 15000);

  var widget = document.getElementById('kite-weather');
  if (!widget) return;
  var city = widget.getAttribute('data-city') || '';
  var units = widget.getAttribute('data-units') || 'celsius';
  if (!city) return;

  var icons = {'0': '☀', '1': '🌤', '2': '⛅', '3': '☁', '45': '🌫', '48': '🌫',
               '51': '🌦', '53': '🌦', '55': '🌧', '61': '🌧', '63': '🌧', '65': '🌧',
               '66': '🌧', '67': '🌧', '71': '🌨', '73': '🌨', '75': '❄', '77': '🌨',
               '80': '🌦', '81': '🌧', '82': '⛈', '85': '🌨', '86': '❄', '95': '⛈',
               '96': '⛈', '99': '⛈'};
  var descriptions = {'0': 'Clear', '1': 'Mostly clear', '2': 'Partly cloudy', '3': 'Overcast',
                      '45': 'Fog', '48': 'Fog', '51': 'Light drizzle', '53': 'Drizzle',
                      '55': 'Heavy drizzle', '61': 'Light rain', '63': 'Rain', '65': 'Heavy rain',
                      '66': 'Freezing rain', '67': 'Freezing rain', '71': 'Light snow',
                      '73': 'Snow', '75': 'Heavy snow', '77': 'Snow grains', '80': 'Light showers',
                      '81': 'Showers', '82': 'Heavy showers', '85': 'Snow showers',
                      '86': 'Snow showers', '95': 'Thunderstorm', '96': 'Thunderstorm',
                      '99': 'Thunderstorm'};

  fetch('https://geocoding-api.open-meteo.com/v1/search?count=1&language=en&format=json&name=' +
        encodeURIComponent(city))
    .then(function (response) { return response.json(); })
    .then(function (geo) {
      if (!geo.results || !geo.results.length) throw new Error('city not found');
      var location = geo.results[0];
      return fetch('https://api.open-meteo.com/v1/forecast?current=temperature_2m,weather_code' +
                   '&temperature_unit=' + encodeURIComponent(units) +
                   '&latitude=' + location.latitude + '&longitude=' + location.longitude);
    })
    .then(function (response) { return response.json(); })
    .then(function (data) {
      if (!data.current) throw new Error('weather unavailable');
      var code = String(data.current.weather_code);
      var temperature = Math.round(data.current.temperature_2m);
      document.getElementById('kite-weather-icon').textContent = icons[code] || '🌡';
      document.getElementById('kite-weather-temp').textContent =
        temperature + '°' + (units === 'fahrenheit' ? 'F' : 'C');
      document.getElementById('kite-weather-desc').textContent = descriptions[code] || 'Weather';
      widget.hidden = false;
    })
    .catch(function () { widget.hidden = true; });
})();
</script>
)JS";

static std::string notice_box(const std::string &inner_html) {
    return "<div class=\"notice\" role=\"status\" aria-live=\"polite\">" + inner_html + "</div>";
}

static std::string page_shell(const std::string &title, const std::string &body, const std::string &body_class = "",
                              bool force_dark = false) {
    bool dark = force_dark || settings_dark_mode();
    bool high_contrast = kite_high_contrast();
    std::string contrast = high_contrast ? "" : "@media (forced-colors:active), (prefers-contrast:more) {";
    contrast += R"CSS(
        body, body *:not(svg):not(path) {
            color: CanvasText !important; background: Canvas !important;
            border-color: CanvasText !important; box-shadow:none !important;
        }
        body a { color: LinkText !important; text-decoration:underline; }
        body :is(button,input,textarea,select,.btn) { border:2px solid CanvasText !important; }
        body :disabled { opacity:.65; }
        body :focus-visible { outline:3px solid Highlight !important; outline-offset:2px; }
    )CSS";
    if (!high_contrast) contrast += "}";
    return "<!DOCTYPE html><html lang=\"" + html_escape(kite_html_lang()) + "\"" +
           std::string(dark ? " data-theme=\"dark\"" : "") +
           "><head><meta charset=\"utf-8\">"
           "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
           "<meta name=\"color-scheme\" content=\"light dark\">"
           "<title>" +
           html_escape(title) + "</title><style>" + PAGE_CSS +
           theme_build_page_css(settings_accent_color()) + contrast +
           "</style></head><body" + (body_class.empty() ? "" : " class=\"" + body_class + "\"") + ">" +
           "<a class=\"skip-link\" href=\"#main-content\">" + html_escape(kite_tr("Skip to main content")) +
           "</a>" + body + "</body></html>";
}

static std::string topbar(bool incognito) {
    std::string html = "<header class=\"topbar\"><a class=\"brand\" href=\"kite://newtab\">" +
                       std::string(KITE_MARK_SVG) + "<span>" + html_escape(kite_tr("Kite")) + "</span></a>";
    if (incognito) {
        html += "<span class=\"badge\">" + html_escape(kite_tr("Incognito")) + "</span>";
    } else {
        html += "<nav class=\"topnav\" role=\"navigation\" aria-label=\"" +
                html_escape(kite_tr("Kite navigation")) + "\">"
                "<a href=\"kite://ai\">" + html_escape(kite_tr("AI Chat")) + "</a>"
                "<a href=\"kite://history\">" + html_escape(kite_tr("History")) + "</a>"
                "<a href=\"kite://bookmarks\">" + html_escape(kite_tr("Bookmarks")) + "</a>"
                "<a href=\"kite://downloads\">" + html_escape(kite_tr("Downloads")) + "</a>"
                "<a href=\"kite://reading\">" + html_escape(kite_tr("Reading list")) + "</a>"
                "<a href=\"kite://extensions\">" + html_escape(kite_tr("Extensions")) + "</a>"
                "<a href=\"kite://profiles\">" + html_escape(kite_tr("Profiles")) + "</a>"
                "<a href=\"kite://sync\">" + html_escape(kite_tr("Sync")) + "</a>"
                "<a href=\"kite://sites\">" + html_escape(kite_tr("Site data")) + "</a>"
                "<a href=\"kite://settings\">" + html_escape(kite_tr("Settings")) + "</a></nav>";
    }
    return html + R"HTML(</header><script>
document.querySelectorAll('.topnav a').forEach(link => {
  if (link.hostname === location.hostname) link.setAttribute('aria-current', 'page');
});
</script>)HTML";
}

static std::string search_engine_options(const std::string &current) {
    std::string options;
    for (const auto &[key, pattern] : search_engines()) {
        options += "<option data-pattern=\"" + html_escape(pattern) + "\" value=\"" + key + "\"" +
                   (current == key ? " selected" : "") + ">" + html_escape(search_engine_display_name(key.c_str())) +
                   "</option>";
    }
    return options;
}

static std::string search_form() {
    const gchar *engine = settings_search_engine();
    std::string key = engine ? engine : "google";
    std::string action = "https://www.google.com/search";
    std::string param = "q";
    if (key == "duckduckgo") {
        action = "https://html.duckduckgo.com/html/";
    } else if (key == "startpage") {
        action = "https://www.startpage.com/sp/search";
        param = "query";
    } else if (key == "brave") {
        action = "https://search.brave.com/search";
    }
    std::string shortcuts;
    for (const auto &[name, pattern] : search_bangs())
        shortcuts += "<span hidden data-bang=\"" + name + "\" data-pattern=\"" + html_escape(pattern) + "\"></span>";
    std::string placeholder = kite_tr("Search or type a URL");
    return shortcuts + "<form class=\"search\" action=\"" + action + "\" method=\"get\" data-kite-search data-engine=\"" +
           html_escape(key) + "\">" + std::string(SEARCH_SVG) + "<input type=\"text\" name=\"" + param +
           "\" placeholder=\"" + html_escape(placeholder) + "\" autocomplete=\"off\" autocapitalize=\"off\" "
           "spellcheck=\"false\" enterkeyhint=\"go\" aria-label=\"" +
           html_escape(placeholder) + "\"><select aria-label=\"" +
           html_escape(kite_tr("Search engine for this tab")) + "\">" +
           search_engine_options(key) + "</select><button type=\"submit\" aria-label=\"" +
           html_escape(kite_tr("Go")) + "\">→</button></form>";
}

static std::string recent_searches_bar() {
    std::vector<SearchHit> hits = recent_search_hits(8);
    if (hits.empty())
        return "";

    std::string html = "<div class=\"recent-searches\" aria-label=\"" + html_escape(kite_tr("Recent searches")) +
                       "\"><span class=\"rs-label\">" + std::string(CLOCK_SVG) +
                       html_escape(kite_tr("Recent searches")) + "</span><div class=\"rs-chips\">";
    for (const auto &hit : hits) {
        html += "<a class=\"search-chip\" href=\"" + html_escape(hit.url) + "\" title=\"" +
                html_escape(hit.query) + " — " + html_escape(hit.engine) + "\"><span class=\"q\">" +
                html_escape(hit.query) + "</span><span class=\"go\">" + html_escape(hit.engine) +
                "</span></a>";
    }
    html += "</div></div>";
    return html;
}

static std::string unpin_href(const std::string &url) {
    return "kite://newtab/unpin?url=" + escape_query_value(url);
}

static std::string pinned_links_section(bool dark) {
    std::vector<PinnedLink> pins = pinned_links_list();
    int count = (int)pins.size();
    int max_pins = KITE_MAX_PINNED_LINKS;

    std::string html =
        "<section class=\"quicklinks pinned-quicklinks\"><div class=\"quicklinks-head\"><h2>" +
        html_escape(kite_tr("Pinned")) + "</h2>"
        "<div class=\"quicklinks-links\"><span class=\"quicklinks-note\">" +
        std::to_string(count) + " / " + std::to_string(max_pins) + "</span>";
    if (count < max_pins) {
        html += "<details class=\"pin-add\"><summary><span class=\"plus\">+</span> " +
                html_escape(kite_tr("Add pin")) + "</summary>"
                "<form class=\"pin-form\" action=\"kite://newtab/pin\" method=\"get\">"
                "<input type=\"text\" name=\"title\" placeholder=\"" + html_escape(kite_tr("Title (optional)")) +
                "\" aria-label=\"" + html_escape(kite_tr("Pin title")) + "\" autocomplete=\"off\">"
                "<input type=\"text\" name=\"url\" placeholder=\"https://example.com\" aria-label=\"" +
                html_escape(kite_tr("Pin URL")) + "\" autocomplete=\"off\" required>"
                "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Pin")) + "</button></form></details>";
    } else {
        html += "<span class=\"quicklinks-note\">" + html_escape(kite_tr("Remove one to add another")) + "</span>";
    }
    html += "</div></div>";

    if (pins.empty()) {
        html += "<p class=\"quicklinks-empty\">" +
                html_escape(kite_tr("Pin up to five favourite pages for one-click access. Choose a title and a URL above.")) +
                "</p>";
    } else {
        html += "<div class=\"shortcuts pinned-shortcuts\">";
        for (const auto &pin : pins) {
            std::string host = url_host(pin.url.c_str());
            std::string label = pin.title.empty() ? display_host(host) : pin.title;
            if (label.empty())
                label = pin.url;
            std::string initial(1, host_initial(host));
            html += "<div class=\"pin-card\"><a class=\"pin-remove\" href=\"" +
                    html_escape(unpin_href(pin.url)) + "\" title=\"" + html_escape(kite_tr("Unpin")) +
                    "\" aria-label=\"" + html_escape(kite_tr("Unpin")) + " " +
                    html_escape(label) + "\">&times;</a>";
            html += "<a class=\"shortcut\" href=\"" + html_escape(pin.url) + "\" title=\"" +
                    html_escape(pin.url) + "\"><span class=\"tile\" style=\"" + tile_style(host, dark) + "\">" +
                    html_escape(initial) + "<span class=\"pin-flag\">" + PIN_SVG +
                    "</span></span><span class=\"name\">" + html_escape(label) + "</span></a></div>";
        }
        html += "</div>";
    }
    html += "</section>";
    return html;
}

static std::string newtab_links_section(bool dark) {
    std::vector<NewTabLink> links = settings_newtab_links();
    int count = (int)links.size();
    int max_links = KITE_MAX_NEWTAB_LINKS;

    std::string html =
        "<section class=\"quicklinks custom-quicklinks\"><div class=\"quicklinks-head\"><h2>" +
        html_escape(kite_tr("Quick links")) + "</h2>"
        "<div class=\"quicklinks-links\"><span class=\"quicklinks-note\">" +
        std::to_string(count) + " / " + std::to_string(max_links) + "</span>";
    if (count < max_links) {
        html += "<details class=\"pin-add\"><summary><span class=\"plus\">+</span> " +
                html_escape(kite_tr("Add link")) + "</summary>"
                "<form class=\"pin-form\" action=\"kite://newtab/link-add\" method=\"get\">"
                "<input type=\"text\" name=\"title\" placeholder=\"" + html_escape(kite_tr("Title (optional)")) +
                "\" aria-label=\"" + html_escape(kite_tr("Link title")) + "\" autocomplete=\"off\">"
                "<input type=\"text\" name=\"url\" placeholder=\"https://example.com\" aria-label=\"" +
                html_escape(kite_tr("Link URL")) + "\" autocomplete=\"off\" required>"
                "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Add")) + "</button></form></details>";
    } else {
        html += "<span class=\"quicklinks-note\">" + html_escape(kite_tr("Remove one to add another")) + "</span>";
    }
    html += "</div></div>";

    if (links.empty()) {
        html += "<p class=\"quicklinks-empty\">" +
                html_escape(kite_tr("Add up to twelve custom shortcuts to this start page. Named profiles and sync are not required.")) +
                "</p>";
    } else {
        html += "<div class=\"shortcuts pinned-shortcuts custom-shortcuts\" id=\"kite-custom-shortcuts\">";
        for (const auto &link : links) {
            std::string host = url_host(link.url.c_str());
            std::string label = link.title.empty() ? display_host(host) : link.title;
            if (label.empty())
                label = link.url;
            std::string initial(1, host_initial(host));
            std::string remove_href =
                "kite://newtab/link-remove?url=" + escape_query_value(link.url);
            html += "<div class=\"pin-card\" draggable=\"true\" data-link-url=\"" + html_escape(link.url) +
                    "\"><a class=\"pin-remove\" href=\"" +
                    html_escape(remove_href) + "\" title=\"" + html_escape(kite_tr("Remove link")) +
                    "\" aria-label=\"" + html_escape(kite_tr("Remove")) + " " +
                    html_escape(label) + "\">&times;</a>";
            html += "<a class=\"shortcut\" href=\"" + html_escape(link.url) + "\" title=\"" +
                    html_escape(link.url) + "\"><span class=\"tile\" style=\"" + tile_style(host, dark) + "\">" +
                    html_escape(initial) + "</span><span class=\"name\">" + html_escape(label) +
                    "</span></a></div>";
        }
        html += "</div>"
                "<form id=\"kite-reorder-form\" action=\"kite://newtab/link-reorder\" method=\"get\" hidden>"
                "<input type=\"hidden\" name=\"order\" id=\"kite-reorder-order\"></form>";
    }
    html += "</section>";
    return html;
}

static std::string newtab_clock_widget() {
    return "<div class=\"newtab-clock\"><span class=\"clock-time\" id=\"kite-clock-time\">--:--</span>"
           "<span class=\"clock-date\" id=\"kite-clock-date\"></span></div>";
}

static std::string newtab_weather_widget() {
    if (!settings_newtab_weather() || !*settings_newtab_weather_city())
        return "";
    std::string city = settings_newtab_weather_city();
    std::string units = settings_newtab_weather_units();
    std::string search_url = "https://www.google.com/search?q=weather+" + escape_query_value(city);
    return "<a class=\"weather-widget\" id=\"kite-weather\" href=\"" + html_escape(search_url) +
           "\" data-city=\"" + html_escape(city) + "\" data-units=\"" + html_escape(units) +
           "\" hidden><span class=\"weather-icon\" id=\"kite-weather-icon\">☀</span>"
           "<span class=\"weather-temp\" id=\"kite-weather-temp\">--°</span>"
           "<span class=\"weather-desc\" id=\"kite-weather-desc\"></span>"
           "<span class=\"weather-city\">" +
           html_escape(city) + "</span></a>";
}

static std::string entry_row(const HistoryEntry &entry, bool show_time, const std::string &forget_href, bool dark) {
    std::string title = entry.title.empty() ? entry.url : entry.title;
    std::string host = host_label(entry.url, entry.host);
    std::string meta = html_escape(display_host(host));
    if (show_time && entry.last_visit > 0) {
        std::string when = format_visit_time(entry.last_visit);
        if (!when.empty())
            meta += (meta.empty() ? "" : " &middot; ") + when;
    }

    std::string html = "<li class=\"item\"><a class=\"row\" href=\"" + html_escape(entry.url) + "\">" +
                       favicon(host, dark) + "<span class=\"meta\"><span class=\"title\">" + html_escape(title) +
                       "</span><span class=\"url\">" + meta + "</span></span></a>";
    if (!forget_href.empty())
        html += "<a class=\"remove\" href=\"" + html_escape(forget_href) + "\">" + html_escape(kite_tr("Forget")) + "</a>";
    html += "</li>";
    return html;
}

static std::string newtab_panel(const std::string &title, const std::vector<HistoryEntry> &entries,
                                const char *more_url, bool dark, bool is_recent) {
    std::string html = "<section class=\"panel\"><h2>" + html_escape(title) + "</h2>";
    if (entries.empty()) {
        html += "<p class=\"empty\">" +
                html_escape(is_recent ? kite_tr("Pages you visit will appear here.")
                                      : kite_tr("Press Ctrl+D on a page to save it.")) +
                "</p>";
    } else {
        html += "<ul class=\"list\">";
        size_t limit = std::min<size_t>(entries.size(), 6);
        for (size_t i = 0; i < limit; i++) {
            const auto &entry = entries[i];
            std::string page_title = entry.title.empty() ? entry.url : entry.title;
            std::string host = host_label(entry.url, entry.host);
            html += "<li class=\"item\"><a class=\"row\" href=\"" + html_escape(entry.url) + "\">" +
                    favicon(host, dark) + "<span class=\"meta\"><span class=\"title\">" +
                    html_escape(page_title) + "</span><span class=\"url\">" + html_escape(display_host(host)) +
                    "</span></span></a></li>";
        }
        html += "</ul>";
    }
    if (more_url)
        html += "<a class=\"more\" href=\"" + std::string(more_url) + "\">" + html_escape(kite_tr("View all")) + "</a>";
    html += "</section>";
    return html;
}

static std::string newtab_page(bool incognito, bool container, const std::string &path, const gchar *query) {
    bool dark = incognito || settings_dark_mode();
    std::vector<HistoryEntry> recent;
    std::vector<HistoryEntry> bookmarks;
    bool has_shelf = false;
    bool compact = settings_newtab_compact();
    std::string notice;
    bool acted = path == "/pin" || path == "/unpin" || path == "/link-add" || path == "/link-remove" ||
                 path == "/link-reorder" || path == "/layout";

    if (!incognito) {
        if (path == "/pin") {
            std::string raw_url = query_param(query, "url");
            std::string title = query_param(query, "title");
            if (raw_url.empty()) {
                notice = notice_box(html_escape(kite_tr("Enter a URL to pin.")));
            } else {
                std::string url = normalize_url(raw_url);
                if (pinned_link_exists(url.c_str())) {
                    if (title.empty()) {
                        notice = notice_box(html_escape(kite_tr("That link is already pinned.")));
                    } else if (pinned_link_add(url.c_str(), title.c_str())) {
                        notice = notice_box(html_escape(kite_tr("Pinned link updated.")));
                    }
                } else if (pinned_links_count() >= KITE_MAX_PINNED_LINKS) {
                    notice = notice_box(html_escape(kite_tr("You can pin up to five links. Remove one first.")));
                } else if (pinned_link_add(url.c_str(), title.c_str())) {
                    std::string host = url_host(url.c_str());
                    std::string label = display_host(host);
                    notice = notice_box(html_escape(kite_tr("Pinned")) + " <strong>" +
                                        html_escape(label.empty() ? url : label) + "</strong>.");
                } else {
                    notice = notice_box(html_escape(kite_tr("Could not pin that link.")));
                }
            }
        } else if (path == "/unpin") {
            std::string url = query_param(query, "url");
            if (!url.empty() && pinned_link_remove(url.c_str()))
                notice = notice_box(html_escape(kite_tr("Pinned link removed.")));
        } else if (path == "/link-add") {
            std::string raw_url = query_param(query, "url");
            std::string title = query_param(query, "title");
            if (raw_url.empty()) {
                notice = notice_box(html_escape(kite_tr("Enter a URL for the quick link.")));
            } else {
                std::string url = normalize_url(raw_url);
                if (settings_newtab_link_add(title.c_str(), url.c_str())) {
                    notice = notice_box(html_escape(kite_tr("Added that quick link to the start page.")));
                } else {
                    notice = notice_box(html_escape(kite_tr("That link is already present, or the twelve-link limit has been reached.")));
                }
            }
        } else if (path == "/link-remove") {
            std::string url = query_param(query, "url");
            if (!url.empty() && settings_newtab_link_remove(url.c_str())) {
                save_settings();
                notice = notice_box(html_escape(kite_tr("Quick link removed.")));
            }
        } else if (path == "/link-reorder") {
            std::string order = query_param(query, "order");
            if (!order.empty()) {
                std::vector<std::string> urls;
                gchar **lines = g_strsplit(order.c_str(), "\n", -1);
                for (gchar **p = lines; p && *p; ++p) {
                    if (**p)
                        urls.emplace_back(*p);
                }
                g_strfreev(lines);
                if (settings_newtab_links_reorder(urls))
                    save_settings();
            }
        } else if (path == "/layout") {
            std::string value = query_param(query, "compact");
            settings_set_newtab_compact(value == "1" || value == "on" || value == "true");
            save_settings();
            notice = notice_box(html_escape(
                settings_newtab_compact() ? kite_tr("Switched to compact start-page layout.")
                                          : kite_tr("Switched to expanded start-page layout.")));
        }
        if (path == "/link-add")
            save_settings();

        recent = history_recent(12);
        bookmarks = bookmarks_list();
        has_shelf = !recent.empty() || !bookmarks.empty();
    }

    std::string background = settings_newtab_background();
    bool custom_bg = !background.empty();

    std::string body = topbar(incognito);
    if (custom_bg) {
        int opacity = settings_newtab_bg_opacity();
        int blur = settings_newtab_bg_blur();
        char alpha_buf[16];
        g_snprintf(alpha_buf, sizeof(alpha_buf), "%.2f", opacity / 100.0);
        std::string overlay = (dark ? "rgba(17,24,39," : "rgba(243,246,252,") + std::string(alpha_buf) + ")";
        body += "<style>body.newtab-page.custom-bg::before{background-image:url(\"" + css_url_value(background) +
                "\");" + (blur > 0 ? "filter:blur(" + std::to_string(blur) + "px);transform:scale(1.04);" : "") +
                "}body.newtab-page.custom-bg::after{background:" + overlay + ";}</style>";
    }
    body += std::string("<main id=\"main-content\" tabindex=\"-1\" class=\"hero") +
            (has_shelf || compact ? " compact" : "") + "\">";

    if (incognito) {
        body += INCOGNITO_SVG;
        if (container)
            body += "<div class=\"badge\">" + html_escape(kite_tr("Container")) + "</div><h1 class=\"wordmark\">" +
                    html_escape(kite_tr("Separate sign-in")) + "</h1><p class=\"tagline\">" +
                    html_escape(kite_tr("This tab and its pop-ups share their own temporary cookies. Close them all to clear this container.")) +
                    "</p>";
        else
            body += "<div class=\"badge\">" + html_escape(kite_tr("Incognito")) + "</div><h1 class=\"wordmark\">" +
                    html_escape(kite_tr("You're incognito")) + "</h1><p class=\"tagline\">" +
                    html_escape(kite_tr("Incognito tabs share cookies until you close the last incognito tab.")) +
                    "</p>";
        body += search_form();
        body += "<div class=\"panel privacy-card\"><p><strong>" + html_escape(kite_tr("Private by default.")) +
                "</strong></p><ul class=\"plain\"><li>" +
                html_escape(kite_tr("History, bookmarks and session state are not saved from this tab.")) + "</li><li>" +
                html_escape(kite_tr("Permission decisions and per-site zoom are not remembered.")) + "</li><li>" +
                html_escape(kite_tr("Downloaded files you choose to keep are saved to disk.")) + "</li></ul></div>";
        body += "</main>";
        body += SEARCH_JS;
        return page_shell(container ? kite_tr("New container tab") : kite_tr("New incognito tab"), body,
                          "newtab-page incognito-page", true);
    }

    if (settings_newtab_clock())
        body += newtab_clock_widget();
    body += "<div class=\"start-brand\">" + std::string(KITE_MARK_SVG) +
            "<h1 class=\"wordmark\">" + html_escape(kite_tr("Kite")) + "</h1></div>";
    std::string greeting = settings_newtab_greeting();
    if (!greeting.empty())
        body += "<p class=\"newtab-greeting\">" + html_escape(greeting) + "</p>";
    body += search_form();
    body += recent_searches_bar();
    body += newtab_weather_widget();
    if (!notice.empty())
        body += "<div class=\"newtab-notice\">" + notice + "</div>";
    body += pinned_links_section(dark);
    body += newtab_links_section(dark);
    body += "<div class=\"newtab-tools\"><a href=\"kite://settings\">" +
            html_escape(kite_tr("Customize start page")) + "</a>"
            "<a href=\"kite://newtab/layout?compact=" +
            std::string(compact ? "0" : "1") + "\">" +
            html_escape(compact ? kite_tr("Expanded layout") : kite_tr("Compact layout")) +
            "</a></div>";
    body += "</main>";

    if (has_shelf) {
        body += "<section class=\"shelf\">";
        body += newtab_panel(kite_tr("Recent"), recent, "kite://history", dark, true);
        body += newtab_panel(kite_tr("Bookmarks"), bookmarks, "kite://bookmarks", dark, false);
        body += "</section>";
    }

    if (acted)
        body += "<script>try{history.replaceState(null,'','kite://newtab');}catch(e){}</script>";
    body += SEARCH_JS;
    body += NEWTAB_JS;
    body += R"JS(<script>(function(){
  const grid = document.getElementById('kite-custom-shortcuts');
  const form = document.getElementById('kite-reorder-form');
  const input = document.getElementById('kite-reorder-order');
  if (!grid || !form || !input) return;
  let dragged = null;
  grid.querySelectorAll('.pin-card[draggable="true"]').forEach(card => {
    card.addEventListener('dragstart', e => {
      dragged = card;
      card.classList.add('dragging');
      if (e.dataTransfer) e.dataTransfer.effectAllowed = 'move';
    });
    card.addEventListener('dragend', () => {
      if (dragged) dragged.classList.remove('dragging');
      grid.querySelectorAll('.drag-over').forEach(el => el.classList.remove('drag-over'));
      dragged = null;
    });
    card.addEventListener('dragover', e => {
      if (!dragged || dragged === card) return;
      e.preventDefault();
      card.classList.add('drag-over');
    });
    card.addEventListener('dragleave', () => card.classList.remove('drag-over'));
    card.addEventListener('drop', e => {
      if (!dragged || dragged === card) return;
      e.preventDefault();
      card.classList.remove('drag-over');
      const cards = Array.from(grid.children);
      const from = cards.indexOf(dragged);
      const to = cards.indexOf(card);
      if (from < 0 || to < 0) return;
      if (from < to) card.after(dragged);
      else card.before(dragged);
      const urls = Array.from(grid.querySelectorAll('.pin-card[data-link-url]')).map(c => c.getAttribute('data-link-url'));
      input.value = urls.join('\n');
      form.submit();
    });
  });
})();</script>)JS";
    std::string body_class = "newtab-page";
    if (has_shelf)
        body_class += " has-shelf";
    if (compact)
        body_class += " compact-layout";
    if (custom_bg)
        body_class += " custom-bg";
    return page_shell(kite_tr("New tab"), body, body_class, false);
}

static gint64 parse_date_param(const std::string &ymd, bool end_of_day) {
    if (ymd.size() != 10 || ymd[4] != '-' || ymd[7] != '-')
        return 0;
    int y = static_cast<int>(g_ascii_strtoll(ymd.substr(0, 4).c_str(), nullptr, 10));
    int m = static_cast<int>(g_ascii_strtoll(ymd.substr(5, 2).c_str(), nullptr, 10));
    int d = static_cast<int>(g_ascii_strtoll(ymd.substr(8, 2).c_str(), nullptr, 10));
    if (y < 1970 || y > 2100 || m < 1 || m > 12 || d < 1 || d > 31)
        return 0;
    GDateTime *dt = g_date_time_new_local(y, m, d, end_of_day ? 23 : 0, end_of_day ? 59 : 0, end_of_day ? 59.999999 : 0.0);
    if (!dt)
        return 0;
    gint64 us = g_date_time_to_unix(dt) * G_USEC_PER_SEC + (end_of_day ? 999999 : 0);
    g_date_time_unref(dt);
    return us;
}

static std::vector<std::string> split_lines_param(const std::string &raw) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= raw.size()) {
        size_t nl = raw.find('\n', start);
        std::string item = nl == std::string::npos ? raw.substr(start) : raw.substr(start, nl - start);
        if (!item.empty() && item.back() == '\r')
            item.pop_back();
        if (!item.empty())
            out.push_back(std::move(item));
        if (nl == std::string::npos)
            break;
        start = nl + 1;
    }
    return out;
}

static std::string history_page(bool incognito, const std::string &path, const gchar *query) {
    if (incognito) {
        return page_shell(
            kite_tr("History"),
            topbar(true) +
                "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                html_escape(kite_tr("History")) + "</h1></div>"
                "<div class=\"empty-state\">" +
                html_escape(kite_tr("History is unavailable in incognito tabs.")) + "</div></main>",
            "content-page incognito-page", true);
    }

    bool dark = settings_dark_mode();
    std::string notice;
    if (path == "/clear") {
        history_clear();
        notice = notice_box(html_escape(kite_tr("History cleared.")));
    } else if (path == "/remove") {
        std::string url = query_param(query, "url");
        if (!url.empty()) {
            history_delete_url(url.c_str());
            notice = notice_box(html_escape(kite_tr("Removed that page from history.")));
        }
    } else if (path == "/bulk-delete") {
        auto urls = split_lines_param(query_param(query, "urls"));
        int removed = history_delete_urls(urls);
        notice = notice_box(html_escape(kite_tr("Removed")) + " " + std::to_string(removed) + " " +
                            html_escape(kite_tr("history item(s).")));
    } else if (path == "/dedupe") {
        size_t removed = history_deduplicate();
        notice = notice_box(html_escape(kite_tr("Duplicate cleanup removed")) + " " + std::to_string(removed) + " " +
                            html_escape(kite_tr("duplicate history entry/entries.")));
    }

    std::string q_text = query_param(query, "q");
    std::string from_str = query_param(query, "from");
    std::string to_str = query_param(query, "to");
    gint64 from_us = parse_date_param(from_str, false);
    gint64 to_us = parse_date_param(to_str, true);

    std::vector<HistoryEntry> entries =
        (!q_text.empty() || from_us > 0 || to_us > 0)
            ? history_query(q_text, from_us, to_us, 300)
            : history_recent(300);
    auto dupes = history_preview_duplicates();

    std::string body = topbar(false);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
            html_escape(kite_tr("History"));
    if (!entries.empty())
        body += "<span class=\"count\">" + std::to_string(entries.size()) + " " +
                html_escape(kite_tr("pages")) + "</span>";
    body += "</h1><div class=\"page-actions\">";
    if (dupes.duplicate_entries > 0) {
        body += "<a class=\"btn\" href=\"kite://history/dedupe\">" +
                html_escape(kite_tr("Clean duplicates")) + " (" + std::to_string(dupes.duplicate_entries) + ")</a>";
    }
    if (!entries.empty())
        body += "<a class=\"danger-link\" href=\"kite://history/clear\">" +
                html_escape(kite_tr("Clear all history")) + "</a>";
    body += "</div></div>" + notice;

    body += "<section class=\"settings-card\" style=\"margin-bottom:16px\">"
            "<form class=\"settings-form\" action=\"kite://history\" method=\"get\" style=\"flex-wrap:wrap;gap:8px\">"
            "<input type=\"search\" name=\"q\" value=\"" + html_escape(q_text) +
            "\" placeholder=\"" + html_escape(kite_tr("Search title or URL…")) + "\" style=\"flex:2;min-width:200px\">"
            "<label style=\"font-size:12px;color:var(--muted)\">From <input type=\"date\" name=\"from\" value=\"" +
            html_escape(from_str) + "\"></label>"
            "<label style=\"font-size:12px;color:var(--muted)\">To <input type=\"date\" name=\"to\" value=\"" +
            html_escape(to_str) + "\"></label>"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Filter")) + "</button>";
    if (!q_text.empty() || !from_str.empty() || !to_str.empty())
        body += "<a class=\"btn\" href=\"kite://history\">" + html_escape(kite_tr("Reset")) + "</a>";
    body += "</form></section>";

    if (entries.empty()) {
        body += "<div class=\"empty-state\">" +
                html_escape(kite_tr("No matching history entries.")) + "</div>";
    } else {
        body += "<form id=\"hist-bulk-form\" action=\"kite://history/bulk-delete\" method=\"get\" "
                "style=\"display:flex;align-items:center;gap:10px;margin-bottom:10px;flex-wrap:wrap\">"
                "<input type=\"hidden\" name=\"urls\" id=\"hist-bulk-urls\">"
                "<label class=\"settings-check\"><input type=\"checkbox\" id=\"hist-select-all\"><span>" +
                html_escape(kite_tr("Select all")) + "</span></label>"
                "<button class=\"btn danger\" type=\"submit\" id=\"hist-bulk-del\" disabled>" +
                html_escape(kite_tr("Delete selected")) + "</button>"
                "<span id=\"hist-bulk-count\" class=\"count\"></span></form>";

        body += "<div class=\"panel\"><ul class=\"list\">";
        for (const auto &entry : entries) {
            std::string row_html = entry_row(entry, true, remove_href("history", entry.url), dark);
            size_t pos = row_html.find("<li class=\"row\">");
            if (pos != std::string::npos) {
                std::string cb = "<li class=\"row\"><input type=\"checkbox\" class=\"bulk-item\" value=\"" +
                                 html_escape(entry.url) + "\" style=\"margin-right:8px\" aria-label=\"Select\">";
                row_html.replace(pos, 16, cb);
            }
            body += row_html;
        }
        body += "</ul></div>";
        body += R"JS(<script>
(() => {
  const all = document.getElementById('hist-select-all');
  const boxes = Array.from(document.querySelectorAll('.bulk-item'));
  const btn = document.getElementById('hist-bulk-del');
  const out = document.getElementById('hist-bulk-urls');
  const cnt = document.getElementById('hist-bulk-count');
  function sync() {
    const sel = boxes.filter(b => b.checked).map(b => b.value);
    out.value = sel.join('\n');
    btn.disabled = sel.length === 0;
    cnt.textContent = sel.length ? (sel.length + ' selected') : '';
  }
  boxes.forEach(b => b.addEventListener('change', sync));
  if (all) all.addEventListener('change', () => { boxes.forEach(b => { b.checked = all.checked; }); sync(); });
})();
</script>)JS";
    }
    body += "</main>";
    body += "<footer class=\"page-footer\"><a href=\"kite://newtab\">" + html_escape(kite_tr("Kite start page")) +
            "</a><a href=\"kite://bookmarks\">" + html_escape(kite_tr("Bookmarks")) +
            "</a><a href=\"kite://downloads\">" + html_escape(kite_tr("Downloads")) + "</a><span>" +
            html_escape(kite_tr("Kite Browser")) + "</span></footer>";
    return page_shell(kite_tr("History"), body, "content-page", false);
}

static void append_bookmark_preview(GtkTreeStore *rows, GtkTreeIter *parent,
                                    const std::vector<BookmarkNode> &nodes) {
    for (const auto &node : nodes) {
        GtkTreeIter row;
        gtk_tree_store_append(rows, &row, parent);
        const char *status = node.url.empty() ? "Folder" : (node.duplicate ? "Skip duplicate" : "Import");
        gtk_tree_store_set(rows, &row, 0, node.title.c_str(), 1, node.url.c_str(), 2, status, -1);
        append_bookmark_preview(rows, &row, node.children);
    }
}

static bool confirm_bookmark_import(const BookmarkImport &preview) {
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Preview bookmark import", GTK_WINDOW(browser().main_window),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "_Cancel", GTK_RESPONSE_CANCEL, "_Import", GTK_RESPONSE_ACCEPT, nullptr);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 760, 420);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT,
                                      preview.new_bookmarks > 0 || preview.folders > 0);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(content), 12);
    std::string summary = std::to_string(preview.new_bookmarks) + " new bookmarks · " +
                          std::to_string(preview.duplicates) + " duplicates skipped · " +
                          std::to_string(preview.unsupported) + " unsupported links skipped · " +
                          std::to_string(preview.folders) + " folders";
    GtkWidget *label = gtk_label_new(summary.c_str());
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
    gtk_box_pack_start(GTK_BOX(content), label, FALSE, FALSE, 8);

    GtkTreeStore *rows = gtk_tree_store_new(3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    append_bookmark_preview(rows, nullptr, preview.nodes);
    GtkWidget *tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(rows));
    g_object_unref(rows);
    const char *columns[] = {"Bookmark or folder", "URL", "Status"};
    for (int i = 0; i < 3; ++i) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        g_object_set(cell, "ellipsize", PANGO_ELLIPSIZE_END, nullptr);
        auto *column = gtk_tree_view_column_new_with_attributes(columns[i], cell, "text", i, nullptr);
        gtk_tree_view_column_set_resizable(column, TRUE);
        gtk_tree_view_column_set_expand(column, i < 2);
        gtk_tree_view_column_set_min_width(column, i < 2 ? 200 : 110);
        gtk_tree_view_append_column(GTK_TREE_VIEW(tree), column);
    }
    GtkWidget *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_container_add(GTK_CONTAINER(scroll), tree);
    gtk_box_pack_start(GTK_BOX(content), scroll, TRUE, TRUE, 0);

    gtk_widget_show_all(content);
    bool accepted = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT;
    gtk_widget_destroy(dialog);
    return accepted;
}

static std::string bookmark_transfer(bool importing) {
    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        importing ? "Import bookmarks" : "Export bookmarks", GTK_WINDOW(browser().main_window),
        importing ? GTK_FILE_CHOOSER_ACTION_OPEN : GTK_FILE_CHOOSER_ACTION_SAVE,
        "_Cancel", GTK_RESPONSE_CANCEL, importing ? "_Preview" : "_Save", GTK_RESPONSE_ACCEPT, nullptr);
    if (importing) {
        GtkFileFilter *filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, "Bookmark HTML files");
        gtk_file_filter_add_mime_type(filter, "text/html");
        gtk_file_filter_add_pattern(filter, "*.[hH][tT][mM]");
        gtk_file_filter_add_pattern(filter, "*.[hH][tT][mM][lL]");
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
    } else {
        gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), "bookmarks.html");
        gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    }
    g_autofree gchar *filename = nullptr;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT)
        filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
    gtk_widget_destroy(dialog);

    std::string url = "kite://bookmarks";
    if (filename) {
        std::string error;
        if (importing) {
            BookmarkImport preview;
            size_t added = 0;
            if (bookmark_html_preview(filename, preview, error) && confirm_bookmark_import(preview) &&
                bookmark_html_import(preview, added, error)) {
                url += "?imported=" + std::to_string(added) +
                       "&dupes=" + std::to_string(preview.duplicates) +
                       "&unsupported=" + std::to_string(preview.unsupported) +
                       "&folders=" + std::to_string(preview.folders);
            }
            refresh_bookmark_bars();
        } else {
            BookmarkExportReport report;
            if (bookmark_html_export(filename, report, error)) {
                url += "?exported=" + std::to_string(report.exported_bookmarks) +
                       "&exp_folders=" + std::to_string(report.exported_folders);
            }
        }

        if (!error.empty()) {
            GtkWidget *message = gtk_message_dialog_new(
                GTK_WINDOW(browser().main_window), static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s",
                importing ? "Could not import bookmarks" : "Could not export bookmarks");
            gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(message), "%s", error.c_str());
            gtk_dialog_run(GTK_DIALOG(message));
            gtk_widget_destroy(message);
        }
    }

    return "<!DOCTYPE html><html lang=\"" + html_escape(kite_html_lang()) + "\"><head><meta charset=\"utf-8\">"
           "<meta http-equiv=\"refresh\" content=\"0; url=" +
           url + "\"><title>" + html_escape(kite_tr("Bookmarks")) + "</title><script>window.location.replace('" + url +
           "');</script></head><body></body></html>";
}

static std::string reading_page(bool incognito, const std::string &path, const char *query) {
    std::string body = topbar(incognito) + "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><h1>" +
                       html_escape(kite_tr("Reading list")) + "</h1>";
    if (incognito)
        return page_shell(kite_tr("Reading list"),
                          body + "<p>" + html_escape(kite_tr("Open your reading list in a regular tab.")) + "</p></main>",
                          "content-page incognito-page", true);
    if (path == "/remove" && confirm_destructive_action(kite_tr("Remove from reading list?"),
                                                        kite_tr("This removes the saved notes and highlights too.")))
        reading_remove(query_param(query, "url"));
    auto items = reading_list();
    if (items.empty())
        body += "<p>" + html_escape(kite_tr("Press Ctrl+Alt+R on an article to save it with notes or selected text.")) + "</p>";
    for (const auto &item : items) {
        body += "<section class=\"settings-card\"><h2><a href=\"" + html_escape(item.url) + "\">" +
                html_escape(item.title) + "</a></h2>";
        for (const auto &quote : item.highlights)
            body += "<blockquote style=\"white-space:pre-wrap;overflow-wrap:anywhere;border-left:3px solid #e8ad29;"
                    "padding-left:12px\">" + html_escape(quote) + "</blockquote>";
        body += "<p style=\"white-space:pre-wrap;overflow-wrap:anywhere\">" + html_escape(item.note) +
                "</p><a class=\"btn danger\" href=\"" + html_escape(remove_href("reading", item.url)) +
                "\">" + html_escape(kite_tr("Remove")) + "</a></section>";
    }
    return page_shell(kite_tr("Reading list"), body + "</main>", "content-page", false);
}

static std::string bookmarks_page(bool incognito, const std::string &path, const gchar *query) {
    if (incognito) {
        return page_shell(
            kite_tr("Bookmarks"),
            topbar(true) +
                "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                html_escape(kite_tr("Bookmarks")) + "</h1></div>"
                "<div class=\"empty-state\">" +
                html_escape(kite_tr("Bookmarks are unavailable in incognito tabs.")) + "</div></main>",
            "content-page incognito-page", true);
    }

    if (path == "/import" || path == "/export")
        return bookmark_transfer(path == "/import");

    bool dark = settings_dark_mode();
    std::string notice;
    bool changed_bar = false;

    if (path == "/remove") {
        std::string url = query_param(query, "url");
        if (!url.empty() && bookmark_remove(url.c_str())) {
            notice = notice_box(html_escape(kite_tr("Bookmark removed.")));
            changed_bar = true;
        }
    } else if (path == "/bulk-delete") {
        auto urls = split_lines_param(query_param(query, "urls"));
        int removed = bookmarks_delete_urls(urls);
        notice = notice_box(html_escape(kite_tr("Removed")) + " " + std::to_string(removed) + " " +
                            html_escape(kite_tr("bookmark(s).")));
        changed_bar = true;
    } else if (path == "/bulk-move") {
        auto urls = split_lines_param(query_param(query, "urls"));
        gint64 target = g_ascii_strtoll(query_param(query, "folder_id").c_str(), nullptr, 10);
        int moved = bookmarks_move_urls(urls, target);
        notice = notice_box(html_escape(kite_tr("Moved")) + " " + std::to_string(moved) + " " +
                            html_escape(kite_tr("bookmark(s).")));
        changed_bar = true;
    } else if (path == "/edit") {
        std::string old_url = query_param(query, "old_url");
        std::string new_url = query_param(query, "url");
        std::string new_title = query_param(query, "title");
        gint64 folder_id = g_ascii_strtoll(query_param(query, "folder_id").c_str(), nullptr, 10);
        if (!old_url.empty() && bookmark_update(old_url, new_url, new_title, folder_id)) {
            notice = notice_box(html_escape(kite_tr("Bookmark updated.")));
            changed_bar = true;
        }
    } else if (path == "/dedupe") {
        size_t removed = bookmarks_deduplicate();
        notice = notice_box(html_escape(kite_tr("Duplicate cleanup removed")) + " " + std::to_string(removed) + " " +
                            html_escape(kite_tr("duplicate bookmark(s).")));
        changed_bar = true;
    } else if (path == "/folder-create") {
        std::string name = query_param(query, "name");
        gint64 parent = g_ascii_strtoll(query_param(query, "parent_id").c_str(), nullptr, 10);
        if (bookmark_folder_create(parent >= 0 ? parent : 0, name) > 0) {
            notice = notice_box(html_escape(kite_tr("Created folder")) + " <strong>" + html_escape(name) + "</strong>.");
            changed_bar = true;
        }
    } else if (path == "/folder-rename") {
        gint64 id = g_ascii_strtoll(query_param(query, "id").c_str(), nullptr, 10);
        std::string name = query_param(query, "name");
        if (bookmark_folder_rename(id, name)) {
            notice = notice_box(html_escape(kite_tr("Renamed folder to")) + " <strong>" + html_escape(name) + "</strong>.");
            changed_bar = true;
        }
    } else if (path == "/folder-move") {
        gint64 id = g_ascii_strtoll(query_param(query, "id").c_str(), nullptr, 10);
        gint64 parent = g_ascii_strtoll(query_param(query, "parent_id").c_str(), nullptr, 10);
        if (bookmark_folder_move(id, parent >= 0 ? parent : 0)) {
            notice = notice_box(html_escape(kite_tr("Moved folder.")));
            changed_bar = true;
        } else {
            notice = notice_box(html_escape(kite_tr("Could not move folder (cannot move a folder into itself).")));
        }
    } else if (path == "/folder-delete") {
        gint64 id = g_ascii_strtoll(query_param(query, "id").c_str(), nullptr, 10);
        if (bookmark_folder_delete(id, false)) {
            notice = notice_box(html_escape(kite_tr("Deleted folder and moved its items to the parent folder.")));
            changed_bar = true;
        }
    } else {
        std::string imported = query_param(query, "imported");
        std::string exported = query_param(query, "exported");
        if (!imported.empty() && imported.find_first_not_of("0123456789") == std::string::npos) {
            std::string dupes_s = query_param(query, "dupes");
            std::string unsup_s = query_param(query, "unsupported");
            std::string fld_s = query_param(query, "folders");
            std::string msg = html_escape(kite_tr("Import complete:")) + " <strong>" + imported + "</strong> " +
                              html_escape(kite_tr("imported"));
            if (!fld_s.empty())
                msg += ", " + html_escape(fld_s) + " " + html_escape(kite_tr("folder(s)"));
            if (!dupes_s.empty())
                msg += ", " + html_escape(dupes_s) + " " + html_escape(kite_tr("duplicate(s) skipped"));
            if (!unsup_s.empty() && unsup_s != "0")
                msg += ", " + html_escape(unsup_s) + " " + html_escape(kite_tr("unsupported skipped"));
            notice = notice_box(msg + ".");
        } else if (!exported.empty() && exported.find_first_not_of("0123456789") == std::string::npos) {
            std::string ef = query_param(query, "exp_folders");
            notice = notice_box(html_escape(kite_tr("Export complete:")) + " <strong>" + exported + "</strong> " +
                                html_escape(kite_tr("bookmark(s)")) +
                                (ef.empty() ? "" : " &amp; " + html_escape(ef) + " " + html_escape(kite_tr("folder(s)"))) +
                                ".");
        }
    }

    if (changed_bar)
        refresh_bookmark_bars();

    std::string q_text = query_param(query, "q");
    std::string from_str = query_param(query, "from");
    std::string to_str = query_param(query, "to");
    std::string folder_str = query_param(query, "folder");
    gint64 from_us = parse_date_param(from_str, false);
    gint64 to_us = parse_date_param(to_str, true);
    gint64 filter_folder = folder_str.empty() ? -1 : g_ascii_strtoll(folder_str.c_str(), nullptr, 10);

    auto folders = bookmark_folders_list();
    std::unordered_map<gint64, std::string> folder_names;
    folder_names[0] = kite_tr("Unfiled (Root)");
    for (const auto &f : folders)
        folder_names[f.id] = f.name;

    auto entries = bookmarks_query(q_text, from_us, to_us, filter_folder);
    auto dupes = bookmarks_preview_duplicates();

    auto folder_options = [&](gint64 selected, bool include_all = false) {
        std::string opt;
        if (include_all)
            opt += "<option value=\"\"" + std::string(selected < 0 ? " selected" : "") + ">" +
                   html_escape(kite_tr("All folders")) + "</option>";
        opt += "<option value=\"0\"" + std::string(selected == 0 ? " selected" : "") + ">" +
               html_escape(kite_tr("Unfiled (Root)")) + "</option>";
        for (const auto &f : folders) {
            opt += "<option value=\"" + std::to_string(f.id) + "\"" +
                   (selected == f.id ? " selected" : "") + ">" + html_escape(f.name) + "</option>";
        }
        return opt;
    };

    std::string body = topbar(false);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
            html_escape(kite_tr("Bookmarks"));
    body += "<span class=\"count\">" + std::to_string(entries.size()) + " " + html_escape(kite_tr("saved")) + "</span>";
    body += "</h1><div class=\"page-actions\">";
    if (dupes.duplicate_entries > 0) {
        body += "<a class=\"btn\" href=\"kite://bookmarks/dedupe\">" +
                html_escape(kite_tr("Clean duplicates")) + " (" + std::to_string(dupes.duplicate_entries) + ")</a>";
    }
    body += "<a class=\"btn\" href=\"kite://bookmarks/import\">" + html_escape(kite_tr("Import HTML")) + "</a>"
            "<a class=\"btn\" href=\"kite://bookmarks/export\">" + html_escape(kite_tr("Export HTML")) + "</a>"
            "</div></div>" + notice;

    body += "<section class=\"settings-card\" style=\"margin-bottom:14px\">"
            "<form class=\"settings-form\" action=\"kite://bookmarks\" method=\"get\" style=\"flex-wrap:wrap;gap:8px\">"
            "<input type=\"search\" name=\"q\" value=\"" + html_escape(q_text) +
            "\" placeholder=\"" + html_escape(kite_tr("Search bookmarks by title or URL…")) + "\" style=\"flex:2;min-width:180px\">"
            "<select name=\"folder\">" + folder_options(filter_folder, true) + "</select>"
            "<label style=\"font-size:12px;color:var(--muted)\">From <input type=\"date\" name=\"from\" value=\"" +
            html_escape(from_str) + "\"></label>"
            "<label style=\"font-size:12px;color:var(--muted)\">To <input type=\"date\" name=\"to\" value=\"" +
            html_escape(to_str) + "\"></label>"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Filter")) + "</button>";
    if (!q_text.empty() || !from_str.empty() || !to_str.empty() || filter_folder >= 0)
        body += "<a class=\"btn\" href=\"kite://bookmarks\">" + html_escape(kite_tr("Reset")) + "</a>";
    body += "</form></section>";

    body += "<details class=\"settings-card\" style=\"margin-bottom:14px\"><summary style=\"cursor:pointer;font-weight:600\">" +
            html_escape(kite_tr("Manage folders")) + " (" + std::to_string(folders.size()) + ")</summary>"
            "<div style=\"margin-top:12px;display:flex;flex-direction:column;gap:10px\">"
            "<form class=\"settings-form\" action=\"kite://bookmarks/folder-create\" method=\"get\" style=\"flex-wrap:wrap;gap:8px\">"
            "<input type=\"text\" name=\"name\" placeholder=\"" + html_escape(kite_tr("New folder name")) + "\" required>"
            "<select name=\"parent_id\">" + folder_options(0) + "</select>"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Create folder")) + "</button></form>";
    for (const auto &f : folders) {
        body += "<div style=\"display:flex;flex-wrap:wrap;align-items:center;gap:8px;padding:6px 0;border-top:1px solid var(--border)\">"
                "<form class=\"settings-form\" action=\"kite://bookmarks/folder-rename\" method=\"get\" style=\"gap:6px\">"
                "<input type=\"hidden\" name=\"id\" value=\"" + std::to_string(f.id) + "\">"
                "<input type=\"text\" name=\"name\" value=\"" + html_escape(f.name) + "\" required>"
                "<button class=\"btn\" type=\"submit\">" + html_escape(kite_tr("Rename")) + "</button></form>"
                "<form class=\"settings-form\" action=\"kite://bookmarks/folder-move\" method=\"get\" style=\"gap:6px\">"
                "<input type=\"hidden\" name=\"id\" value=\"" + std::to_string(f.id) + "\">"
                "<select name=\"parent_id\">" + folder_options(f.parent_id) + "</select>"
                "<button class=\"btn\" type=\"submit\">" + html_escape(kite_tr("Move")) + "</button></form>"
                "<a class=\"btn danger\" href=\"kite://bookmarks/folder-delete?id=" + std::to_string(f.id) + "\">" +
                html_escape(kite_tr("Delete")) + "</a></div>";
    }
    body += "</div></details>";

    if (entries.empty()) {
        body += "<div class=\"empty-state\">" +
                html_escape(kite_tr("No matching bookmarks. Press Ctrl+D on a page to save it.")) + "</div>";
    } else {
        body += "<div style=\"display:flex;align-items:center;gap:10px;margin-bottom:10px;flex-wrap:wrap\">"
                "<label class=\"settings-check\"><input type=\"checkbox\" id=\"bm-select-all\"><span>" +
                html_escape(kite_tr("Select all")) + "</span></label>"
                "<form id=\"bm-bulk-move-form\" action=\"kite://bookmarks/bulk-move\" method=\"get\" style=\"display:flex;gap:6px;align-items:center\">"
                "<input type=\"hidden\" name=\"urls\" id=\"bm-move-urls\">"
                "<select name=\"folder_id\">" + folder_options(0) + "</select>"
                "<button class=\"btn\" type=\"submit\" id=\"bm-bulk-move-btn\" disabled>" +
                html_escape(kite_tr("Move selected")) + "</button></form>"
                "<form id=\"bm-bulk-del-form\" action=\"kite://bookmarks/bulk-delete\" method=\"get\">"
                "<input type=\"hidden\" name=\"urls\" id=\"bm-del-urls\">"
                "<button class=\"btn danger\" type=\"submit\" id=\"bm-bulk-del-btn\" disabled>" +
                html_escape(kite_tr("Delete selected")) + "</button></form>"
                "<span id=\"bm-bulk-count\" class=\"count\"></span></div>";

        body += "<div class=\"panel\"><ul class=\"list\">";
        for (const auto &entry : entries) {
            std::string fname = folder_names.count(entry.folder_id) ? folder_names[entry.folder_id] : "Unfiled";
            body += "<li class=\"row\" style=\"flex-wrap:wrap;gap:8px\">"
                    "<input type=\"checkbox\" class=\"bm-item\" value=\"" + html_escape(entry.url) + "\" aria-label=\"Select\">"
                    "<a class=\"entry\" href=\"" + html_escape(entry.url) + "\" style=\"flex:1;min-width:220px\">"
                    "<div class=\"meta\"><div class=\"title\">" +
                    html_escape(entry.title.empty() ? entry.url : entry.title) + "</div>"
                    "<div class=\"url\">" + html_escape(entry.url) + " · <span class=\"badge\">" +
                    html_escape(fname) + "</span>" +
                    (entry.last_visit > 0 ? " · " + html_escape(format_visit_time(entry.last_visit)) : "") +
                    "</div></div></a>"
                    "<details style=\"font-size:12px\"><summary class=\"btn\" style=\"cursor:pointer\">" +
                    html_escape(kite_tr("Edit")) + "</summary>"
                    "<form action=\"kite://bookmarks/edit\" method=\"get\" style=\"display:flex;gap:6px;flex-wrap:wrap;margin-top:6px\">"
                    "<input type=\"hidden\" name=\"old_url\" value=\"" + html_escape(entry.url) + "\">"
                    "<input type=\"text\" name=\"title\" value=\"" + html_escape(entry.title) + "\" placeholder=\"Title\">"
                    "<input type=\"url\" name=\"url\" value=\"" + html_escape(entry.url) + "\" required>"
                    "<select name=\"folder_id\">" + folder_options(entry.folder_id) + "</select>"
                    "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Save")) + "</button></form></details>"
                    "<a class=\"remove\" href=\"" + html_escape(remove_href("bookmarks", entry.url)) +
                    "\" aria-label=\"Remove\">&times;</a></li>";
        }
        body += "</ul></div>";
        body += R"JS(<script>
(() => {
  const all = document.getElementById('bm-select-all');
  const boxes = Array.from(document.querySelectorAll('.bm-item'));
  const delBtn = document.getElementById('bm-bulk-del-btn');
  const movBtn = document.getElementById('bm-bulk-move-btn');
  const delUrls = document.getElementById('bm-del-urls');
  const movUrls = document.getElementById('bm-move-urls');
  const cnt = document.getElementById('bm-bulk-count');
  function sync() {
    const sel = boxes.filter(b => b.checked).map(b => b.value);
    const joined = sel.join('\n');
    delUrls.value = joined;
    movUrls.value = joined;
    delBtn.disabled = sel.length === 0;
    movBtn.disabled = sel.length === 0;
    cnt.textContent = sel.length ? (sel.length + ' selected') : '';
  }
  boxes.forEach(b => b.addEventListener('change', sync));
  if (all) all.addEventListener('change', () => { boxes.forEach(b => { b.checked = all.checked; }); sync(); });
})();
</script>)JS";
        (void)dark;
    }
    body += "</main>";
    body += "<footer class=\"page-footer\"><a href=\"kite://newtab\">" + html_escape(kite_tr("Kite start page")) +
            "</a><a href=\"kite://history\">" + html_escape(kite_tr("History")) +
            "</a><a href=\"kite://downloads\">" + html_escape(kite_tr("Downloads")) + "</a><span>" +
            html_escape(kite_tr("Kite Browser")) + "</span></footer>";
    return page_shell(kite_tr("Bookmarks"), body, "content-page", false);
}

static std::string format_dl_size(gint64 bytes) {
    if (bytes <= 0)
        return "—";
    const char *units[] = {"B", "KB", "MB", "GB"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024.0 && u < 3) {
        v /= 1024.0;
        ++u;
    }
    g_autofree gchar *buf = u == 0 ? g_strdup_printf("%" G_GINT64_FORMAT " B", bytes)
                                   : g_strdup_printf("%.1f %s", v, units[u]);
    return buf ? buf : "";
}

static std::string downloads_page(bool incognito, const std::string &path, const gchar *query) {
    if (incognito) {
        return page_shell(
            kite_tr("Downloads"),
            topbar(true) +
                "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                html_escape(kite_tr("Downloads")) + "</h1></div>"
                "<div class=\"empty-state\">" +
                html_escape(kite_tr("Download history is managed in a regular tab.")) + "</div></main>",
            "content-page incognito-page", true);
    }

    std::string notice;
    gint64 id = g_ascii_strtoll(query_param(query, "id").c_str(), nullptr, 10);
    if (path == "/open" && id > 0) {
        if (!download_open_file(id))
            notice = notice_box(html_escape(kite_tr("Could not open file — it may have been moved or deleted.")));
    } else if (path == "/folder" && id > 0) {
        if (!download_open_folder(id))
            notice = notice_box(html_escape(kite_tr("Containing folder is no longer available.")));
    } else if (path == "/pause" && id > 0) {
        download_pause(id);
        notice = notice_box(html_escape(kite_tr("Download paused.")));
    } else if (path == "/resume" && id > 0) {
        if (download_resume_or_retry(id, true))
            notice = notice_box(html_escape(kite_tr("Resuming download…")));
    } else if (path == "/retry" && id > 0) {
        if (download_resume_or_retry(id, false))
            notice = notice_box(html_escape(kite_tr("Retrying download…")));
    } else if (path == "/remove" && id > 0) {
        download_remove(id);
        notice = notice_box(html_escape(kite_tr("Removed download entry.")));
    } else if (path == "/clear") {
        downloads_clear_finished();
        notice = notice_box(html_escape(kite_tr("Cleared finished downloads.")));
    }

    std::string q = query_param(query, "q");
    auto rows = download_db_list(q, 200);

    std::string body = topbar(false);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
            html_escape(kite_tr("Downloads")) + "<span class=\"count\">" + std::to_string(rows.size()) +
            "</span></h1><div class=\"page-actions\">"
            "<a class=\"btn\" href=\"kite://downloads/clear\">" + html_escape(kite_tr("Clear finished")) + "</a>"
            "</div></div>" + notice;

    body += "<section class=\"settings-card\" style=\"margin-bottom:14px\">"
            "<form class=\"settings-form\" action=\"kite://downloads\" method=\"get\" style=\"gap:8px\">"
            "<input type=\"search\" name=\"q\" value=\"" + html_escape(q) + "\" placeholder=\"" +
            html_escape(kite_tr("Search downloads by filename, URL, or path…")) + "\" style=\"flex:1\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Search")) + "</button>";
    if (!q.empty())
        body += "<a class=\"btn\" href=\"kite://downloads\">" + html_escape(kite_tr("Reset")) + "</a>";
    body += "</form></section>";

    if (rows.empty()) {
        body += "<div class=\"empty-state\">" + html_escape(kite_tr("No downloads recorded yet.")) + "</div>";
    } else {
        for (const auto &r : rows) {
            bool missing = download_file_missing(r.destination, r.state);
            std::string badge_cls = missing ? "warn" : (r.state == "completed" ? "enabled" : "");
            std::string state_label = missing ? kite_tr("Missing file")
                                    : r.state == "completed" ? kite_tr("Completed")
                                    : r.state == "in_progress" ? kite_tr("Downloading")
                                    : r.state == "paused" ? kite_tr("Paused")
                                    : r.state == "cancelled" ? kite_tr("Cancelled")
                                                             : kite_tr("Failed");
            gint64 size = r.total_bytes > 0 ? r.total_bytes : r.received_bytes;
            body += "<article class=\"settings-card\" style=\"margin-bottom:10px\">"
                    "<div style=\"display:flex;justify-content:space-between;align-items:center;gap:10px;flex-wrap:wrap\">"
                    "<div><strong>" + html_escape(r.filename.empty() ? "download" : r.filename) + "</strong> "
                    "<span class=\"ext-state " + badge_cls + "\">" + html_escape(state_label) + "</span></div>"
                    "<span class=\"count\">" + html_escape(format_dl_size(size)) +
                    (r.started_at > 0 ? " · " + html_escape(format_visit_time(r.started_at)) : "") + "</span></div>";
            if (!r.url.empty())
                body += "<p class=\"ext-meta\" style=\"margin:6px 0 2px;word-break:break-all\">" + html_escape(r.url) + "</p>";
            if (!r.destination.empty())
                body += "<p class=\"ext-meta\" style=\"margin:2px 0\"><code>" + html_escape(r.destination) + "</code></p>";
            if (missing)
                body += "<p class=\"ext-meta\" style=\"color:#c93b2b\">" +
                        html_escape(kite_tr("This file was moved or deleted from disk.")) + "</p>";
            else if (!r.error_msg.empty() && r.state != "completed")
                body += "<p class=\"ext-meta\">" + html_escape(r.error_msg) + "</p>";

            body += "<div class=\"profile-actions\" style=\"margin-top:8px\">";
            std::string sid = std::to_string(r.id);
            if (r.state == "in_progress") {
                body += "<a class=\"btn\" href=\"kite://downloads/pause?id=" + sid + "\">" + html_escape(kite_tr("Pause")) + "</a>";
            } else if (r.state == "paused") {
                body += "<a class=\"btn primary\" href=\"kite://downloads/resume?id=" + sid + "\">" + html_escape(kite_tr("Resume")) + "</a>";
            } else if (r.state == "completed" && !missing) {
                body += "<a class=\"btn primary\" href=\"kite://downloads/open?id=" + sid + "\">" + html_escape(kite_tr("Open file")) + "</a>";
            }
            if (!r.destination.empty())
                body += "<a class=\"btn\" href=\"kite://downloads/folder?id=" + sid + "\">" + html_escape(kite_tr("Open folder")) + "</a>";
            if (missing || r.state == "failed" || r.state == "cancelled")
                body += "<a class=\"btn\" href=\"kite://downloads/retry?id=" + sid + "\">" + html_escape(kite_tr("Retry")) + "</a>";
            body += "<a class=\"btn danger\" href=\"kite://downloads/remove?id=" + sid + "\">" + html_escape(kite_tr("Remove")) + "</a>"
                    "</div></article>";
        }
    }
    body += "</main><footer class=\"page-footer\"><a href=\"kite://newtab\">" + html_escape(kite_tr("Kite start page")) +
            "</a><a href=\"kite://history\">" + html_escape(kite_tr("History")) +
            "</a><a href=\"kite://settings\">" + html_escape(kite_tr("Settings")) + "</a><span>" +
            html_escape(kite_tr("Kite Browser")) + "</span></footer>";
    return page_shell(kite_tr("Downloads"), body, "content-page", false);
}

static std::string extension_action_href(const char *action, const std::string &id) {
    return std::string("kite://extensions/") + action + "?id=" + escape_query_value(id);
}

static std::string pending_extension_notice;
static std::string pending_extension_message;

static std::string extensions_redirect_page() {
    return "<!DOCTYPE html><html lang=\"" + html_escape(kite_html_lang()) +
           "\"><head><meta charset=\"utf-8\">"
           "<meta http-equiv=\"refresh\" content=\"0; url=kite://extensions\">"
           "<title>" + html_escape(kite_tr("Extensions")) + "</title>"
           "<script>window.location.replace('kite://extensions');</script>"
           "</head><body></body></html>";
}

static std::string extension_notice_html(const std::string &code, const std::string &message) {
    if (code == "installed")
        return notice_box(html_escape(kite_tr("Extension installed and enabled.")));
    if (code == "install_failed")
        return notice_box(html_escape(kite_tr("Could not install that folder:")) + " " +
                          html_escape(message.empty() ? kite_tr("unknown error") : message));
    if (code == "enabled")
        return notice_box(html_escape(kite_tr("Extension enabled.")));
    if (code == "disabled")
        return notice_box(html_escape(kite_tr("Extension disabled.")));
    if (code == "change_failed")
        return notice_box(html_escape(kite_tr("Could not change that extension.")));
    if (code == "removed")
        return notice_box(html_escape(kite_tr("Extension removed.")));
    if (code == "remove_failed")
        return notice_box(html_escape(kite_tr("Could not remove that extension.")));
    if (code == "reloaded")
        return notice_box(html_escape(kite_tr("Extensions reloaded.")));
    return "";
}

static const char *EXTENSION_EXAMPLE = R"JSON(my-extension/
  manifest.json
  content.js
  style.css

{
  "manifest_version": 3,
  "name": "My extension",
  "version": "1.0",
  "description": "What this extension does",
  "content_scripts": [
    {
      "matches": ["https://example.com/*"],
      "js": ["content.js"],
      "css": ["style.css"],
      "run_at": "document_end"
    }
  ]
})JSON";

static std::string extensions_page(bool incognito, const std::string &path, const gchar *query) {
    if (incognito) {
        return page_shell(
            kite_tr("Extensions"),
            topbar(true) +
                "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                html_escape(kite_tr("Extensions")) + "</h1></div>"
                "<div class=\"empty-state\">" +
                html_escape(kite_tr("Extensions are managed from a normal Kite tab.")) + "</div></main>",
            "content-page incognito-page", true);
    }

    std::string notice;
    if (path == "/install") {
        std::string error;
        bool installed = false;
        bool chose_folder = false;
        GtkWidget *dialog = gtk_file_chooser_dialog_new(
            kite_tr("Choose an extension folder"), browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
            GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, kite_tr("Cancel"), GTK_RESPONSE_CANCEL, kite_tr("Install"),
            GTK_RESPONSE_ACCEPT, nullptr);
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), g_get_home_dir());
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
            chose_folder = true;
            gchar *folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
            installed = folder && extensions_install_from_folder(folder, &error, true);
            g_free(folder);
        }
        gtk_widget_destroy(dialog);

        if (chose_folder) {
            if (installed) {
                pending_extension_notice = "installed";
            } else {
                pending_extension_notice = "install_failed";
                pending_extension_message = error;
            }
        }
        return extensions_redirect_page();
    }

    if (path == "/install-zip") {
        std::string error;
        bool installed = false;
        bool chose_file = false;
        GtkWidget *dialog = gtk_file_chooser_dialog_new(
            kite_tr("Choose a local ZIP or CRX3 package"),
            browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr, GTK_FILE_CHOOSER_ACTION_OPEN,
            kite_tr("Cancel"), GTK_RESPONSE_CANCEL, kite_tr("Install"), GTK_RESPONSE_ACCEPT, nullptr);
        GtkFileFilter *filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, kite_tr("Extension archives (*.zip, *.crx)"));
        gtk_file_filter_add_pattern(filter, "*.zip");
        gtk_file_filter_add_pattern(filter, "*.crx");
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), g_get_home_dir());
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
            chose_file = true;
            gchar *zip_file = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
            installed = zip_file && extensions_install_from_zip(zip_file, &error, true);
            g_free(zip_file);
        }
        gtk_widget_destroy(dialog);

        if (chose_file) {
            if (installed) {
                pending_extension_notice = "installed";
            } else {
                pending_extension_notice = "install_failed";
                pending_extension_message = error;
            }
        }
        return extensions_redirect_page();
    }

    if (path == "/access" || path == "/private") {
        auto site = query_param(query, "site");
        if ((path == "/access" && site.empty()) ||
            !extensions_change_access(query_param(query, "id"), path == "/private" ? "" : site))
            pending_extension_notice = "change_failed";
        return extensions_redirect_page();
    }
    if (path == "/options") {
        std::string id = query_param(query, "id");
        if (!id.empty())
            extensions_open_options(id.c_str());
        return extensions_redirect_page();
    }

    if (path == "/enable" || path == "/disable") {
        std::string id = query_param(query, "id");
        if (!id.empty())
            pending_extension_notice =
                extensions_set_enabled(id.c_str(), path == "/enable") ? (path == "/enable" ? "enabled" : "disabled")
                                                                      : "change_failed";
        return extensions_redirect_page();
    }

    if (path == "/remove") {
        std::string id = query_param(query, "id");
        if (!id.empty())
            pending_extension_notice = extensions_remove(id.c_str()) ? "removed" : "remove_failed";
        return extensions_redirect_page();
    }

    if (path == "/reload") {
        extensions_reload();
        pending_extension_notice = "reloaded";
        return extensions_redirect_page();
    }

    if (!pending_extension_notice.empty()) {
        notice = extension_notice_html(pending_extension_notice, pending_extension_message);
        pending_extension_notice.clear();
        pending_extension_message.clear();
    }

    std::vector<ExtensionInfo> extensions = extensions_list();
    int enabled_count = 0;
    for (const auto &extension : extensions) {
        if (extension.enabled)
            enabled_count++;
    }

    std::string body = topbar(false);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
            html_escape(kite_tr("Extensions"));
    if (!extensions.empty()) {
        body += "<span class=\"count\">" + std::to_string(extensions.size()) + " " +
                html_escape(kite_tr("installed")) + " &middot; " +
                std::to_string(enabled_count) + " " + html_escape(kite_tr("enabled")) + "</span>";
    }
    body += "</h1><div class=\"page-actions\">"
            "<a class=\"btn primary\" href=\"kite://extensions/install\">" +
            html_escape(kite_tr("Install from folder")) + "</a>"
            "<a class=\"btn\" href=\"kite://extensions/install-zip\">" +
            html_escape(kite_tr("Install ZIP / CRX3")) + "</a>"
            "<a class=\"btn\" href=\"kite://extensions/reload\">" +
            html_escape(kite_tr("Reload all")) + "</a></div></div>" +
            notice;

    if (extensions.empty()) {
        body += "<div class=\"empty-state\">" +
                html_escape(kite_tr("No extensions installed yet. Choose a folder that contains a manifest.json to add content scripts or styles to matching pages.")) +
                "</div>";
    } else {
        body += "<div class=\"extensions\">";
        for (const auto &extension : extensions) {
            std::string initial(1, host_initial(extension.name));
            body += "<article class=\"extension-card\"><div class=\"ext-icon\">" + html_escape(initial) +
                    "</div><div class=\"ext-main\"><div class=\"ext-title\"><strong>" +
                    html_escape(extension.name) + "</strong>";
            if (!extension.version.empty())
                body += "<span class=\"ext-version\">v" + html_escape(extension.version) + "</span>";
            if (!extension.valid)
                body += "<span class=\"ext-state error\">" + html_escape(kite_tr("Error")) + "</span>";
            else if (extension.enabled)
                body += "<span class=\"ext-state enabled\">" + html_escape(kite_tr("Enabled")) + "</span>";
            else
                body += "<span class=\"ext-state disabled\">" + html_escape(kite_tr("Disabled")) + "</span>";
            if (extension.signature_verified) {
                std::string badge = "Verified CRX3";
                if (!extension.signature_algorithm.empty())
                    badge += " (" + extension.signature_algorithm + ")";
                body += "<span class=\"ext-state enabled\">" + html_escape(badge) + "</span>";
            } else {
                body += "<span class=\"ext-state\">Unsigned</span>";
            }
            body += "</div>";

            if (!extension.description.empty())
                body += "<p class=\"ext-description\">" + html_escape(extension.description) + "</p>";

            std::string meta;
            if (extension.script_count > 0)
                meta += std::to_string(extension.script_count) +
                        (extension.script_count == 1 ? " script" : " scripts");
            if (extension.style_count > 0) {
                if (!meta.empty())
                    meta += " · ";
                meta += std::to_string(extension.style_count) +
                        (extension.style_count == 1 ? " style" : " styles");
            }
            if (meta.empty())
                meta = "No content scripts";
            if (extension.has_background()) {
                meta += " · background";
                if (!extension.background_page.empty())
                    meta += " page";
                else
                    meta += " script";
            }
            if (!extension.permissions.empty()) {
                meta += " · permissions: ";
                for (size_t i = 0; i < extension.permissions.size(); i++) {
                    if (i)
                        meta += ", ";
                    meta += extension.permissions[i];
                }
            }
            if (!extension.host_permissions.empty()) {
                meta += " · hosts: ";
                for (size_t i = 0; i < extension.host_permissions.size(); i++) {
                    if (i)
                        meta += ", ";
                    meta += extension.host_permissions[i];
                }
            }
            if (extension.dnr_rule_count > 0) {
                meta += " · " + std::to_string(extension.dnr_rule_count) +
                        (extension.dnr_rule_count == 1 ? " DNR rule" : " DNR rules");
            }
            if (!extension.commands.empty()) {
                meta += " · commands: ";
                for (size_t i = 0; i < extension.commands.size(); i++) {
                    if (i)
                        meta += ", ";
                    meta += extension.commands[i].name;
                    if (!extension.commands[i].shortcut.empty())
                        meta += " (" + extension.commands[i].shortcut + ")";
                }
            }
            meta += " · " + extension.path;
            body += "<p class=\"ext-meta\">" + html_escape(meta) + "</p>";

            if (!extension.error.empty())
                body += "<p class=\"ext-error\">" + html_escape(extension.error) + "</p>";

            if (extension.valid) {
                body += "<details><summary>Access and diagnostics</summary><p>Reload open pages after changing access.</p>";
                body += "<a class=\"btn\" href=\"" + html_escape(extension_action_href("private", extension.id)) +
                        "\">" + (extension.incognito ? "Revoke private access" : "Allow in private tabs") + "</a>";
                for (auto &site : extension.sites) {
                    bool withheld = std::find(extension.withheld.begin(), extension.withheld.end(), site) != extension.withheld.end();
                    auto url = extension_action_href("access", extension.id) + "&site=" + escape_query_value(site);
                    body += "<p><a class=\"btn\" href=\"" + html_escape(url) + "\">" +
                            (withheld ? "Allow " : "Withhold ") + html_escape(site) + "</a></p>";
                }
                body += "<p>Site patterns control content injection and scripting. Other matching grants still apply.</p>"
                        "<pre>" + html_escape(extension.diagnostics) + "</pre></details>";
            }
            body += "<div class=\"ext-actions\">";
            if (extension.enabled && extension.has_options())
                body += "<a class=\"btn\" href=\"" + html_escape(extension_action_href("options", extension.id)) +
                        "\">" + html_escape(kite_tr("Options")) + "</a>";
            if (extension.valid) {
                if (extension.enabled)
                    body += "<a class=\"btn\" href=\"" + html_escape(extension_action_href("disable", extension.id)) +
                            "\">" + html_escape(kite_tr("Disable")) + "</a>";
                else
                    body += "<a class=\"btn\" href=\"" + html_escape(extension_action_href("enable", extension.id)) +
                            "\">" + html_escape(kite_tr("Enable")) + "</a>";
            }
            body += "<a class=\"btn danger\" href=\"" + html_escape(extension_action_href("remove", extension.id)) +
                    "\" onclick=\"return confirm('Remove this extension?');\">" + html_escape(kite_tr("Remove")) + "</a>";
            body += "</div></div></article>";
        }
        body += "</div>";
    }

    body += "<section class=\"panel\" style=\"margin-top:18px\"><h2>" +
            html_escape(kite_tr("Build a custom extension")) + "</h2>"
            "<p class=\"ext-note\">" +
            html_escape(kite_tr("Create a folder containing a manifest.json plus the scripts or styles you want to inject, then choose Install from folder. To update, install a folder or ZIP with the same base name and review the replacement.")) +
            " <code>" + html_escape(extensions_directory()) + "</code></p>"
            "<div class=\"code\">" +
            html_escape(EXTENSION_EXAMPLE) +
            "</div>"
            "<p class=\"ext-note\">Supported pieces include content scripts/styles, background pages or scripts, "
            "<code>chrome.runtime</code>, <code>chrome.storage</code>, <code>chrome.tabs</code>, "
            "<code>chrome.notifications</code>, <code>chrome.permissions</code>, and "
            "<code>kite-ext://</code> package resources. Local CRX3 packages are signature-checked "
            "(RSA-SHA256 / ECDSA-SHA256) with publisher-key-derived IDs, while folder and ZIP installs are "
            "unsigned local packages. Store installation and the full "
            "Chrome extension surface are not available in WebKitGTK.</p></section>";

    body += "</main>";
    body += "<footer class=\"page-footer\"><a href=\"kite://newtab\">" + html_escape(kite_tr("Kite start page")) +
            "</a><a href=\"kite://history\">" + html_escape(kite_tr("History")) +
            "</a><a href=\"kite://bookmarks\">" + html_escape(kite_tr("Bookmarks")) +
            "</a><a href=\"kite://profiles\">" + html_escape(kite_tr("Profiles")) + "</a><span>" +
            html_escape(kite_tr("Kite Browser")) + "</span></footer>";
    return page_shell(kite_tr("Extensions"), body, "content-page", false);
}

static std::string sync_redirect_page() {
    return "<!DOCTYPE html><html lang=\"" + html_escape(kite_html_lang()) + "\"><head><meta charset=\"utf-8\">"
           "<meta http-equiv=\"refresh\" content=\"0; url=kite://sync\">"
           "<title>" + html_escape(kite_tr("Sync")) + "</title>"
           "<script>window.location.replace('kite://sync');</script>"
           "</head><body></body></html>";
}

static std::string pending_settings_notice;

static void refresh_all_privacy_buttons() {
    for (auto *window : browser_windows()) {
        WindowScope scope(window->main_window);
        update_privacy_button(get_active_webview());
    }
}

static std::string normalize_host_input(const std::string &raw) {
    g_autofree gchar *copy = g_strdup(raw.c_str());
    std::string input = copy ? g_strstrip(copy) : "";
    if (input.empty())
        return "";
    if (input.rfind("http://", 0) == 0 || input.rfind("https://", 0) == 0)
        return lower_ascii(url_host(input));
    bool ipv6 = g_hostname_is_ip_address(input.c_str()) && input.find(':') != std::string::npos;
    if (ipv6)
        return lower_ascii(input);
    if (input.find_first_of(" /?#@*\\%=") != std::string::npos || input.find(':') != std::string::npos)
        return "";
    return lower_ascii(url_host("http://" + input));
}

static std::string settings_redirect_page(const char *notice = "saved") {
    std::string url = std::string("kite://settings?notice=") + (notice ? notice : "saved");
    return "<!DOCTYPE html><html lang=\"" + html_escape(kite_html_lang()) + "\"><head><meta charset=\"utf-8\">"
           "<meta http-equiv=\"refresh\" content=\"0; url=" +
           url + "\"><title>" + html_escape(kite_tr("Settings")) + "</title><script>window.location.replace('" + url +
           "');</script></head><body></body></html>";
}

static std::string settings_page(bool incognito, const std::string &path, const gchar *query) {
    if (incognito) {
        return page_shell(
            kite_tr("Settings"),
            topbar(true) +
                "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                html_escape(kite_tr("Settings")) + "</h1></div>"
                "<div class=\"empty-state\">" +
                html_escape(kite_tr("Search settings are managed from a normal Kite tab.")) + "</div></main>",
            "content-page incognito-page", true);
    }

    if (path == "/save") {
        settings_set_search_engine(query_param(query, "engine").c_str());
        std::string fallback = query_param(query, "google_fallback");
        settings_set_google_fallback(fallback == "1" || fallback == "on" || fallback == "true");
        save_settings();
        return settings_redirect_page();
    }

    if (path == "/save-newtab") {
        if (query_param(query, "remove_background") == "1")
            settings_set_newtab_background("");
        else
            settings_set_newtab_background(query_param(query, "background").c_str());
        std::string bg_op = query_param(query, "background_opacity");
        if (!bg_op.empty())
            settings_set_newtab_bg_opacity(static_cast<int>(g_ascii_strtoll(bg_op.c_str(), nullptr, 10)));
        std::string bg_blur = query_param(query, "background_blur");
        if (!bg_blur.empty())
            settings_set_newtab_bg_blur(static_cast<int>(g_ascii_strtoll(bg_blur.c_str(), nullptr, 10)));
        settings_set_newtab_greeting(query_param(query, "greeting").c_str());
        settings_set_newtab_clock(query_param(query, "clock") == "1" || query_param(query, "clock") == "on");
        settings_set_newtab_weather(query_param(query, "weather") == "1" ||
                                    query_param(query, "weather") == "on");
        settings_set_newtab_weather_city(query_param(query, "weather_city").c_str());
        settings_set_newtab_weather_units(query_param(query, "weather_units").c_str());
        settings_set_newtab_compact(query_param(query, "compact") == "1" ||
                                    query_param(query, "compact") == "on");
        save_settings();
        return settings_redirect_page("newtab");
    }

    if (path == "/save-appearance") {
        settings_set_accent_color(query_param(query, "accent_color").c_str());
        settings_set_ui_density(query_param(query, "ui_density").c_str());
        settings_set_vertical_tabs(query_param(query, "vertical_tabs") == "1" ||
                                   query_param(query, "vertical_tabs") == "on");
        for (const char *btn_name : {"ai", "split", "reader", "extensions", "downloads", "tools", "dark"}) {
            std::string key = std::string("toolbar_") + btn_name;
            std::string val = query_param(query, key.c_str());
            settings_set_toolbar_button_visible(btn_name, val == "1" || val == "on");
        }
        std::string mode = query_param(query, "theme_mode");
        apply_theme_mode(mode.c_str());
        apply_appearance_settings();
        save_settings();
        return settings_redirect_page("appearance");
    }

    if (path == "/save-ai") {
        settings_set_ai_provider(query_param(query, "provider").c_str());
        settings_set_ai_endpoint(query_param(query, "endpoint").c_str());
        settings_set_ai_model(query_param(query, "model").c_str());
        settings_set_ai_api_key(query_param(query, "api_key").c_str());
        save_settings();
        if (browser().ai_webview && webkit_web_view_get_uri(browser().ai_webview))
            webkit_web_view_reload(browser().ai_webview);
        return settings_redirect_page("ai");
    }

    if (path == "/save-performance") {
        settings_set_lazy_restore(query_param(query, "lazy_restore") == "1" ||
                                  query_param(query, "lazy_restore") == "on");
        std::string sleep_str = query_param(query, "tab_sleep_minutes");
        if (!sleep_str.empty())
            settings_set_tab_sleep_minutes(static_cast<int>(g_ascii_strtoll(sleep_str.c_str(), nullptr, 10)));
        save_settings();
        return settings_redirect_page("performance");
    }

    if (path == "/save-privacy") {
        settings_set_tracking_protection_mode(query_param(query, "tracking_mode").c_str());
        bool block_ads = query_param(query, "block_ads") == "1" || query_param(query, "block_ads") == "on";
        bool strip_params = query_param(query, "strip_tracking_params") == "1" ||
                            query_param(query, "strip_tracking_params") == "on";
        bool https_on = query_param(query, "https_only") == "1" || query_param(query, "https_only") == "on";
        settings_set_block_ads(block_ads);
        settings_set_strip_tracking_params(strip_params);
        set_https_only(https_on);
        save_settings();
        adblock_set_enabled(block_ads);
        adblock_reload_filters();
        tracking_protection_set_enabled(strip_params);
        tracking_protection_reload();
        refresh_all_privacy_buttons();
        return settings_redirect_page("privacy");
    }

    if (path == "/filter-add") {
        std::string name = query_param(query, "name");
        std::string url = query_param(query, "url");
        std::string out_id;
        std::string err;
        if (filter_list_add(name, url, out_id, err)) {
            std::string summary, update_err;
            adblock_update_filters_sync(summary, update_err);
            pending_settings_notice = "Added filter list." + (summary.empty() ? "" : " " + summary);
        } else {
            pending_settings_notice = "Could not add filter list: " + (err.empty() ? "invalid input." : err);
        }
        return settings_redirect_page("custom");
    }

    if (path == "/filter-toggle") {
        std::string id = query_param(query, "id");
        bool en = query_param(query, "enabled") == "1";
        if (filter_list_set_enabled(id, en)) {
            adblock_reload_filters();
            pending_settings_notice = en ? "Filter list enabled." : "Filter list disabled.";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/filter-remove") {
        std::string id = query_param(query, "id");
        if (filter_list_remove(id)) {
            adblock_reload_filters();
            pending_settings_notice = "Filter list removed.";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/filters-update") {
        std::string summary, err;
        bool ok = adblock_update_filters_sync(summary, err);
        if (ok) {
            pending_settings_notice = summary.empty() ? "Filter lists updated and reloaded." : summary;
        } else {
            pending_settings_notice =
                (summary.empty() ? "Filter update encountered an error: " : summary + " — ") + err;
        }
        return settings_redirect_page("custom");
    }

    if (path == "/http-exception-add") {
        std::string host = normalize_host_input(query_param(query, "host"));
        if (host.empty()) {
            pending_settings_notice = "Enter a valid hostname (for example intranet.local) to allow HTTP.";
        } else {
            set_http_allowed(host, true);
            refresh_all_privacy_buttons();
            pending_settings_notice = "Allowed plain HTTP for " + host + ".";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/http-exception-remove") {
        std::string host = normalize_host_input(query_param(query, "host"));
        if (!host.empty()) {
            set_http_allowed(host, false);
            refresh_all_privacy_buttons();
            pending_settings_notice = "Removed HTTP exception for " + host + ".";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/save-permissions-policy") {
        settings_set_permission_preset(query_param(query, "preset").c_str());
        int expiry = static_cast<int>(g_ascii_strtoll(query_param(query, "expiry_hours").c_str(), nullptr, 10));
        settings_set_permission_expiry_hours(expiry);
        settings_prune_expired_permissions(false);
        save_settings();
        return settings_redirect_page("permissions");
    }

    if (path == "/permission-set") {
        std::string type = query_param(query, "type");
        std::string raw_origin = query_param(query, "origin");
        std::string decision = query_param(query, "decision");
        bool exact = query_param(query, "exact") == "1";
        std::string origin = raw_origin;
        if (!exact && !origin.empty()) {
            if (origin.find("://") == std::string::npos)
                origin = "https://" + origin;
            std::string norm = url_origin(origin, true);
            if (!norm.empty())
                origin = norm;
        }
        if (type.empty() || origin.empty() || origin.find("://") == std::string::npos) {
            pending_settings_notice = "Enter a valid site origin (for example https://example.com).";
        } else {
            if (decision == "reset")
                settings_clear_permission_decision(type.c_str(), origin.c_str());
            else if (decision == "allow")
                remember_permission_decision_ex(type.c_str(), origin.c_str(), TRUE, false);
            else if (decision == "session")
                remember_permission_decision_ex(type.c_str(), origin.c_str(), TRUE, true);
            else if (decision == "deny")
                remember_permission_decision_ex(type.c_str(), origin.c_str(), FALSE, false);
            save_settings();
            pending_settings_notice =
                (decision == "reset" ? "Reset " : "Updated ") + type + " permission for " + origin + ".";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/permissions-clear-all") {
        settings_clear_all_permissions();
        save_settings();
        pending_settings_notice = "Reset all stored site permissions.";
        return settings_redirect_page("custom");
    }

    if (path == "/save-clear-exit") {
        bool master = query_param(query, "clear_on_exit") == "1" || query_param(query, "clear_on_exit") == "on";
        settings_set_clear_on_exit(master);
        ClearOnExitConfig cfg;
        cfg.history = query_param(query, "cat_history") == "1" || query_param(query, "cat_history") == "on";
        cfg.cookies = query_param(query, "cat_cookies") == "1" || query_param(query, "cat_cookies") == "on";
        cfg.cache = query_param(query, "cat_cache") == "1" || query_param(query, "cat_cache") == "on";
        cfg.local_storage =
            query_param(query, "cat_local_storage") == "1" || query_param(query, "cat_local_storage") == "on";
        cfg.downloads = query_param(query, "cat_downloads") == "1" || query_param(query, "cat_downloads") == "on";
        cfg.session_tabs =
            query_param(query, "cat_session_tabs") == "1" || query_param(query, "cat_session_tabs") == "on";
        settings_set_clear_on_exit_config(cfg);
        save_settings();
        refresh_all_privacy_buttons();
        return settings_redirect_page("clear_exit");
    }

    if (path == "/clear-exception-add") {
        std::string host = normalize_host_input(query_param(query, "host"));
        if (host.empty()) {
            pending_settings_notice = "Enter a valid hostname (for example example.com) to keep on exit.";
        } else {
            settings_set_clear_exception_host(host, true);
            save_settings();
            pending_settings_notice = "Cookies and site storage for " + host + " will be preserved on exit.";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/clear-exception-remove") {
        std::string host = normalize_host_input(query_param(query, "host"));
        if (!host.empty()) {
            settings_set_clear_exception_host(host, false);
            save_settings();
            pending_settings_notice = "Removed clear-on-exit exception for " + host + ".";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/open-passwords") {
        g_idle_add(
            +[](gpointer) -> gboolean {
                open_password_manager(nullptr);
                return G_SOURCE_REMOVE;
            },
            nullptr);
        return settings_redirect_page("passwords");
    }

    if (path == "/save-backup") {
        bool want_enabled = query_param(query, "backup_enabled") == "1" ||
                            query_param(query, "backup_enabled") == "on";
        std::string raw_folder = query_param(query, "backup_folder");
        std::string raw_interval = query_param(query, "backup_interval");
        std::string raw_retention = query_param(query, "backup_retention");

        int interval = backup_normalize_interval_hours(
            raw_interval.empty() ? settings_backup_interval_hours()
                                 : static_cast<int>(g_ascii_strtoll(raw_interval.c_str(), nullptr, 10)));
        int retention = raw_retention.empty()
                            ? settings_backup_retention()
                            : backup_clamp_retention(static_cast<int>(g_ascii_strtoll(raw_retention.c_str(), nullptr, 10)));

        std::string norm_folder;
        if (want_enabled || !raw_folder.empty()) {
            std::string val_err;
            if (!backup_validate_destination_dir(raw_folder,
                                                 profile_config_dir(),
                                                 profile_data_dir(),
                                                 profile_cache_dir(),
                                                 want_enabled,
                                                 norm_folder,
                                                 val_err)) {
                pending_settings_notice = val_err;
                return settings_redirect_page("custom");
            }
        }

        settings_set_backup_folder(norm_folder.c_str());
        settings_set_backup_interval_hours(interval);
        settings_set_backup_retention(retention);

        if (want_enabled) {
            bool keyring_unavail = false;
            bool has_pw = backup_passphrase_has(&keyring_unavail);
            if (keyring_unavail) {
                settings_set_backup_enabled(false);
                save_settings();
                backup_scheduler_reschedule();
                pending_settings_notice =
                    "Desktop keyring is unavailable. Scheduled backups require keyring storage and cannot run unencrypted.";
                return settings_redirect_page("custom");
            }
            if (!has_pw) {
                std::string pass;
                if (!prompt_scheduled_backup_passphrase(false, pass)) {
                    settings_set_backup_enabled(false);
                    save_settings();
                    backup_scheduler_reschedule();
                    pending_settings_notice =
                        "Scheduled backups were not enabled because no encryption passphrase was set.";
                    return settings_redirect_page("custom");
                }
                std::string store_err;
                bool stored = backup_passphrase_store(pass.c_str(), store_err);
                sodium_memzero(pass.data(), pass.size());
                if (!stored) {
                    settings_set_backup_enabled(false);
                    save_settings();
                    backup_scheduler_reschedule();
                    pending_settings_notice = store_err;
                    return settings_redirect_page("custom");
                }
            }
            settings_set_backup_enabled(true);
            save_settings();
            backup_scheduler_reschedule();
            pending_settings_notice =
                "Scheduled encrypted backups saved. Keep your passphrase in a safe place to restore backups on another machine.";
        } else {
            settings_set_backup_enabled(false);
            save_settings();
            backup_scheduler_reschedule();
            pending_settings_notice = "Scheduled backup settings saved.";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/backup-choose-folder") {
        GtkWidget *dialog = gtk_file_chooser_dialog_new(
            "Choose scheduled backup folder",
            browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
            GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
            "Cancel", GTK_RESPONSE_CANCEL,
            "Use folder", GTK_RESPONSE_ACCEPT, nullptr);
        const char *cur = settings_backup_folder();
        if (cur && *cur && g_file_test(cur, G_FILE_TEST_IS_DIR))
            gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), cur);
        else
            gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), g_get_home_dir());
        g_autofree gchar *selected = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT
                                         ? gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog))
                                         : nullptr;
        gtk_widget_destroy(dialog);
        if (selected) {
            std::string norm_folder, val_err;
            if (!backup_validate_destination_dir(selected,
                                                 profile_config_dir(),
                                                 profile_data_dir(),
                                                 profile_cache_dir(),
                                                 false,
                                                 norm_folder,
                                                 val_err)) {
                pending_settings_notice = val_err;
            } else {
                settings_set_backup_folder(norm_folder.c_str());
                save_settings();
                backup_scheduler_reschedule();
                pending_settings_notice = "Scheduled backup folder updated.";
            }
        }
        return settings_redirect_page("custom");
    }

    if (path == "/backup-set-passphrase") {
        bool keyring_unavail = false;
        bool had_pw = backup_passphrase_has(&keyring_unavail);
        if (keyring_unavail) {
            pending_settings_notice =
                "Desktop keyring is unavailable. Scheduled backups require keyring storage and cannot run unencrypted.";
            return settings_redirect_page("custom");
        }
        std::string pass;
        if (prompt_scheduled_backup_passphrase(had_pw, pass)) {
            std::string store_err;
            bool stored = backup_passphrase_store(pass.c_str(), store_err);
            sodium_memzero(pass.data(), pass.size());
            if (stored) {
                pending_settings_notice =
                    "Scheduled backup passphrase saved in desktop keyring. You still need this passphrase to restore a backup on another machine.";
            } else {
                settings_set_backup_enabled(false);
                save_settings();
                backup_scheduler_reschedule();
                pending_settings_notice = store_err;
            }
        } else {
            pending_settings_notice = "Passphrase update cancelled.";
        }
        return settings_redirect_page("custom");
    }

    if (path == "/backup-forget-passphrase") {
        std::string clear_err;
        bool cleared = backup_passphrase_clear(clear_err);
        settings_set_backup_enabled(false);
        save_settings();
        backup_scheduler_reschedule();
        pending_settings_notice = cleared
            ? "Removed scheduled backup passphrase from desktop keyring and disabled scheduled backups."
            : ("Disabled scheduled backups, but could not clear desktop keyring entry: " + clear_err);
        return settings_redirect_page("custom");
    }

    if (path == "/backup-run-now") {
        std::string run_err;
        if (backup_scheduler_run_now(run_err)) {
            pending_settings_notice = "Encrypted backup started in the background.";
        } else {
            pending_settings_notice = run_err.empty() ? "Could not start scheduled backup." : run_err;
        }
        return settings_redirect_page("custom");
    }

    if (path == "/newtab-bg-choose") {
        GtkWidget *dialog = gtk_file_chooser_dialog_new(
            "Choose a start-page background", browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
            GTK_FILE_CHOOSER_ACTION_OPEN, "Cancel", GTK_RESPONSE_CANCEL, "Use image", GTK_RESPONSE_ACCEPT,
            nullptr);
        GtkFileFilter *filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, "Images");
        gtk_file_filter_add_pixbuf_formats(filter);
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
        const gchar *pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
        if (pictures && *pictures)
            gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), pictures);
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
            gchar *filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
            if (filename) {
                gchar *uri = g_filename_to_uri(filename, nullptr, nullptr);
                if (uri) {
                    settings_set_newtab_background(uri);
                    save_settings();
                    g_free(uri);
                }
                g_free(filename);
            }
        }
        gtk_widget_destroy(dialog);
        return settings_redirect_page("newtab");
    }

    if (path == "/link-add") {
        std::string raw_url = query_param(query, "url");
        std::string title = query_param(query, "title");
        if (!raw_url.empty()) {
            std::string url = normalize_url(raw_url);
            settings_newtab_link_add(title.c_str(), url.c_str());
            save_settings();
        }
        return settings_redirect_page("newtab");
    }

    if (path == "/link-remove") {
        settings_newtab_link_remove(query_param(query, "url").c_str());
        save_settings();
        return settings_redirect_page("newtab");
    }

    if (path == "/default-browser") {
        GError *spawn_error = nullptr;
        gchar *argv[] = {(gchar *)"xdg-settings", (gchar *)"set", (gchar *)"default-web-browser",
                         (gchar *)"kite.desktop", nullptr};
        g_spawn_async(nullptr, argv, nullptr, G_SPAWN_DEFAULT, nullptr, nullptr, nullptr, &spawn_error);
        g_clear_error(&spawn_error);
        return settings_redirect_page("default");
    }

    if (path == "/reset-section") {
        std::string sec = query_param(query, "section");
        if (settings_reset_section(sec.c_str())) {
            save_settings();
            if (sec == "appearance") {
                apply_theme_mode(settings_theme_mode());
                apply_appearance_settings();
            } else if (sec == "ai" && browser().ai_webview && webkit_web_view_get_uri(browser().ai_webview)) {
                webkit_web_view_reload(browser().ai_webview);
            } else if (sec == "privacy") {
                adblock_set_enabled(settings_block_ads());
                adblock_reload_filters();
                adblock_reload_exceptions();
                tracking_protection_set_enabled(settings_strip_tracking_params());
                tracking_protection_reload();
                refresh_all_privacy_buttons();
            }
            return settings_redirect_page(("reset_" + sec).c_str());
        }
        return settings_redirect_page("saved");
    }

    std::string import_notice;
    if (path == "/import-browser") {
        auto detected = detect_installed_browser_profiles();
        gint64 idx = g_ascii_strtoll(query_param(query, "idx").c_str(), nullptr, 10);
        bool do_bm = query_param(query, "bookmarks") == "1" || query_param(query, "bookmarks") == "on";
        bool do_hist = query_param(query, "history") == "1" || query_param(query, "history") == "on";
        if (idx >= 0 && static_cast<size_t>(idx) < detected.size()) {
            BrowserImportReport rep;
            import_from_browser_profile(detected[static_cast<size_t>(idx)], do_bm, do_hist, rep);
            refresh_bookmark_bars();
            std::string msg = html_escape(kite_tr("Imported from")) + " <strong>" +
                              html_escape(detected[static_cast<size_t>(idx)].browser_name) + " (" +
                              html_escape(detected[static_cast<size_t>(idx)].profile_name) + ")</strong>: " +
                              std::to_string(rep.bookmarks_imported) + " bookmark(s), " +
                              std::to_string(rep.history_imported) + " history item(s)";
            if (rep.bookmarks_skipped > 0 || rep.history_skipped > 0)
                msg += " (" + std::to_string(rep.bookmarks_skipped + rep.history_skipped) + " skipped)";
            if (!rep.errors.empty())
                msg += " — " + html_escape(rep.errors.front());
            import_notice = notice_box(msg + ".");
        } else {
            import_notice = notice_box(html_escape(kite_tr("Selected browser profile is no longer available.")));
        }
    }

    std::string notice = import_notice;
    std::string notice_key = query_param(query, "notice");
    if (notice_key == "saved")
        notice = notice_box(html_escape(kite_tr("Search settings saved.")));
    else if (notice_key == "appearance")
        notice = notice_box(html_escape(kite_tr("Appearance & toolbar settings applied.")));
    else if (notice_key == "newtab")
        notice = notice_box(html_escape(kite_tr("Start-page settings saved.")));
    else if (notice_key == "ai")
        notice = notice_box(html_escape(kite_tr("AI chatbot settings saved.")) + " <a href=\"kite://ai\">" +
                            html_escape(kite_tr("Open AI Chat")) + "</a>");
    else if (notice_key == "performance")
        notice = notice_box(html_escape(kite_tr("Performance settings saved.")));
    else if (notice_key == "privacy")
        notice = notice_box(html_escape(kite_tr("Tracking protection & HTTPS-Only settings applied.")));
    else if (notice_key == "permissions")
        notice = notice_box(html_escape(kite_tr("Permissions policy & auto-expiry settings saved.")));
    else if (notice_key == "clear_exit")
        notice = notice_box(html_escape(kite_tr("Clear-on-exit categories saved.")));
    else if (notice_key == "passwords")
        notice = notice_box(html_escape(kite_tr("Opened Password Manager.")));
    else if (notice_key == "custom" && !pending_settings_notice.empty()) {
        notice = notice_box(html_escape(pending_settings_notice));
        pending_settings_notice.clear();
    } else if (notice_key == "default")
        notice = notice_box(html_escape(kite_tr("Asked xdg-settings to make Kite the default browser. The desktop environment may ask you to confirm.")));
    else if (notice_key.rfind("reset_", 0) == 0)
        notice = notice_box(html_escape(kite_tr("Reset section to defaults:")) + " <strong>" +
                            html_escape(notice_key.substr(6)) + "</strong>.");

    std::string current = settings_search_engine() ? settings_search_engine() : "google";
    std::string options = search_engine_options(current);

    std::string body = topbar(false);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
            html_escape(kite_tr("Settings")) + "</h1>"
            "<div class=\"page-actions\"><a class=\"btn\" href=\"kite://welcome\">" +
            html_escape(kite_tr("Feature tour & shortcuts")) + "</a></div></div>" +
            notice;

    // Live search bar across all settings cards and labels.
    body += "<section class=\"settings-card\" data-no-filter=\"1\" style=\"margin-bottom:14px\">"
            "<div style=\"display:flex;align-items:center;gap:10px;flex-wrap:wrap\">"
            "<input id=\"settings-search\" type=\"search\" placeholder=\"" +
            html_escape(kite_tr("Search settings (theme, search engine, AI, sleep, import, privacy…)")) +
            "\" style=\"flex:1;min-width:220px\" autocomplete=\"off\">"
            "<span id=\"settings-search-count\" class=\"count\"></span></div></section>"
            "<div id=\"settings-search-empty\" class=\"empty-state\" hidden>" +
            html_escape(kite_tr("No settings match your search.")) + "</div>";

    std::string cur_mode = settings_theme_mode() ? settings_theme_mode() : KITE_DEFAULT_THEME_MODE;
    std::string cur_accent = settings_accent_color() ? settings_accent_color() : KITE_DEFAULT_ACCENT;
    std::string cur_density = settings_ui_density() ? settings_ui_density() : KITE_DEFAULT_UI_DENSITY;
    std::string swatches;
    for (const auto &preset : theme_accent_presets()) {
        swatches += "<label class=\"accent-swatch\"><input type=\"radio\" name=\"accent_color\" value=\"" +
                    std::string(preset.id) + "\"" + (cur_accent == preset.id ? " checked" : "") +
                    "><span class=\"accent-dot\" style=\"background:" + std::string(preset.light_accent) +
                    "\"></span><span>" + html_escape(preset.label) + "</span></label>";
    }
    auto tb_check = [](const char *id, const char *label) {
        return std::string("<label class=\"settings-check\"><input type=\"checkbox\" name=\"toolbar_") + id +
               "\" value=\"1\"" + (settings_toolbar_button_visible(id) ? " checked" : "") + "><span>" +
               html_escape(label) + "</span></label>";
    };
    body += "<section class=\"settings-card\" id=\"appearance-settings\"><h2>" +
            html_escape(kite_tr("Appearance & layout")) + "</h2><p>" +
            html_escape(kite_tr("Customize Kite's theme, accent color, UI density, vertical tab bar, and visible toolbar buttons. Changes apply immediately.")) +
            "</p>"
            "<form action=\"kite://settings/save-appearance\" method=\"get\">"
            "<div class=\"ai-settings-grid\">"
            "<div class=\"ai-settings-field\"><label for=\"theme-mode\">" + html_escape(kite_tr("Theme")) + "</label>"
            "<select id=\"theme-mode\" name=\"theme_mode\">"
            "<option value=\"light\"" + std::string(cur_mode == "light" ? " selected" : "") + ">" +
            html_escape(kite_tr("Light")) + "</option>"
            "<option value=\"dark\"" + std::string(cur_mode == "dark" ? " selected" : "") + ">" +
            html_escape(kite_tr("Dark")) + "</option>"
            "<option value=\"system\"" + std::string(cur_mode == "system" ? " selected" : "") +
            ">" + html_escape(kite_tr("Follow desktop theme")) + "</option></select></div>"
            "<div class=\"ai-settings-field\"><label>" + html_escape(kite_tr("Accent color")) +
            "</label><div class=\"accent-swatches\">" + swatches + "</div></div>"
            "<div class=\"ai-settings-field\"><label for=\"ui-density\">" + html_escape(kite_tr("UI density")) + "</label>"
            "<select id=\"ui-density\" name=\"ui_density\">"
            "<option value=\"comfortable\"" + std::string(cur_density == "comfortable" ? " selected" : "") +
            ">" + html_escape(kite_tr("Comfortable")) + "</option>"
            "<option value=\"compact\"" + std::string(cur_density == "compact" ? " selected" : "") +
            ">" + html_escape(kite_tr("Compact")) + "</option></select></div>"
            "</div>"
            "<label class=\"settings-check\" style=\"margin-top:12px\"><input type=\"checkbox\" "
            "name=\"vertical_tabs\" value=\"1\"" +
            std::string(settings_vertical_tabs() ? " checked" : "") +
            "><span>" + html_escape(kite_tr("Vertical tab bar on the left side (Ctrl+Shift+B)")) + "</span></label>"
            "<div class=\"ai-settings-field\" style=\"margin-top:12px\"><label>" +
            html_escape(kite_tr("Toolbar buttons")) + "</label>"
            "<div class=\"toolbar-checks\">" +
            tb_check("reader", kite_tr("Reader mode")) + tb_check("ai", kite_tr("AI sidebar")) +
            tb_check("split", kite_tr("Split view")) + tb_check("extensions", kite_tr("Extensions")) +
            tb_check("downloads", kite_tr("Downloads")) + tb_check("tools", kite_tr("Screenshot & print")) +
            tb_check("dark", kite_tr("Dark mode toggle")) +
            "</div></div>"
            "<div class=\"profile-actions\" style=\"margin-top:12px\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Apply appearance")) + "</button>"
            "</div></form></section>";

    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("Search engine")) + "</h2><p>" +
            html_escape(kite_tr("Kite uses this engine when you type a query in the address bar or on the start page.")) +
            "</p><form action=\"kite://settings/save\" method=\"get\">"
            "<div class=\"settings-form\"><select name=\"engine\" aria-label=\"" +
            html_escape(kite_tr("Search engine")) + "\">" + options +
            "</select><button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Save")) + "</button></div>"
            "<label class=\"settings-check\" style=\"margin-top:12px\"><input type=\"checkbox\" "
            "name=\"google_fallback\" value=\"1\"" +
            std::string(settings_google_fallback() ? " checked" : "") +
            "><span>" + html_escape(kite_tr("Automatically retry blocked Google searches with DuckDuckGo.")) +
            "</span></label></form></section>";

    const gchar *background = settings_newtab_background();
    std::vector<NewTabLink> quick_links = settings_newtab_links();
    std::string units = settings_newtab_weather_units() ? settings_newtab_weather_units() : "celsius";
    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("Start page")) + "</h2><p>" +
            html_escape(kite_tr("Personalise kite://newtab with a background image, a live clock, current weather and your own quick links. Pinned shortcuts saved on the start page are separate from these custom links.")) +
            "</p><form action=\"kite://settings/save-newtab\" method=\"get\">"
            "<div class=\"settings-form wide\"><input type=\"text\" name=\"background\" value=\"" +
            html_escape(background ? background : "") +
            "\" placeholder=\"" + html_escape(kite_tr("Image URL or file path (optional)")) + "\" autocomplete=\"off\">"
            "<a class=\"btn\" href=\"kite://settings/newtab-bg-choose\">" + html_escape(kite_tr("Browse…")) + "</a>"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Save start page")) + "</button></div>"
            "<label class=\"settings-check\" style=\"margin-top:12px\"><input type=\"checkbox\" "
            "name=\"remove_background\" value=\"1\"><span>" +
            html_escape(kite_tr("Remove the background image")) + "</span></label>"
            "<div class=\"ai-settings-grid\" style=\"margin-top:10px\">"
            "<div class=\"ai-settings-field\"><label for=\"bg-opacity\">" +
            html_escape(kite_tr("Wallpaper overlay opacity")) + " (" +
            std::to_string(settings_newtab_bg_opacity()) + "%)</label>"
            "<input id=\"bg-opacity\" type=\"range\" min=\"0\" max=\"95\" name=\"background_opacity\" value=\"" +
            std::to_string(settings_newtab_bg_opacity()) + "\"></div>"
            "<div class=\"ai-settings-field\"><label for=\"bg-blur\">" +
            html_escape(kite_tr("Wallpaper blur")) + " (" +
            std::to_string(settings_newtab_bg_blur()) + " px)</label>"
            "<input id=\"bg-blur\" type=\"range\" min=\"0\" max=\"24\" name=\"background_blur\" value=\"" +
            std::to_string(settings_newtab_bg_blur()) + "\"></div>"
            "<div class=\"ai-settings-field\"><label for=\"newtab-greeting\">" +
            html_escape(kite_tr("Custom greeting (optional)")) + "</label>"
            "<input id=\"newtab-greeting\" type=\"text\" name=\"greeting\" value=\"" +
            html_escape(settings_newtab_greeting()) +
            "\" placeholder=\"e.g. Welcome back!\" autocomplete=\"off\"></div></div>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"clock\" value=\"1\"" +
            std::string(settings_newtab_clock() ? " checked" : "") +
            "><span>" + html_escape(kite_tr("Show a clock and today's date")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"compact\" value=\"1\"" +
            std::string(settings_newtab_compact() ? " checked" : "") +
            "><span>" + html_escape(kite_tr("Use the compact layout (mark, search box and links close together)")) +
            "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"weather\" value=\"1\"" +
            std::string(settings_newtab_weather() ? " checked" : "") +
            "><span>" + html_escape(kite_tr("Show current weather from Open-Meteo")) + "</span></label>"
            "<div class=\"settings-form wide\" style=\"margin-top:10px\">"
            "<input type=\"text\" name=\"weather_city\" value=\"" +
            html_escape(settings_newtab_weather_city()) +
            "\" placeholder=\"" + html_escape(kite_tr("City for the weather widget")) + "\" autocomplete=\"off\">"
            "<select name=\"weather_units\"><option value=\"celsius\"" +
            std::string(units == "fahrenheit" ? "" : " selected") +
            ">" + html_escape(kite_tr("Celsius")) + "</option><option value=\"fahrenheit\"" +
            std::string(units == "fahrenheit" ? " selected" : "") +
            ">" + html_escape(kite_tr("Fahrenheit")) + "</option></select><span></span></div>"
            "</form></section>";

    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("Start-page quick links")) + "</h2><p>" +
            html_escape(kite_tr("Custom shortcuts appear below the pinned shortcuts on the start page.")) + "</p>";
    if (quick_links.empty()) {
        body += "<p class=\"ext-meta\">" + html_escape(kite_tr("No custom quick links yet.")) + "</p>";
    } else {
        body += "<div class=\"quicklink-list\">";
        for (const auto &link : quick_links) {
            std::string label = link.title.empty() ? link.url : link.title;
            body += "<div class=\"quicklink-row\"><span class=\"quicklink-name\">" + html_escape(label) +
                    "</span><span class=\"quicklink-url\">" + html_escape(link.url) +
                    "</span><a class=\"btn danger\" href=\"kite://settings/link-remove?url=" +
                    escape_query_value(link.url) + "\">" + html_escape(kite_tr("Remove")) + "</a></div>";
        }
        body += "</div>";
    }
    if ((int)quick_links.size() < KITE_MAX_NEWTAB_LINKS) {
        body += "<form class=\"settings-form wide\" action=\"kite://settings/link-add\" method=\"get\">"
                "<input type=\"text\" name=\"title\" placeholder=\"" + html_escape(kite_tr("Title (optional)")) +
                "\" autocomplete=\"off\">"
                "<input type=\"text\" name=\"url\" placeholder=\"https://example.com\" required "
                "autocomplete=\"off\"><button class=\"btn primary\" type=\"submit\">" +
                html_escape(kite_tr("Add link")) + "</button></form>";
    }
    body += "</section>";

    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("Default browser")) + "</h2>"
            "<p>" + html_escape(kite_tr("Make Kite open links from other applications using xdg-settings.")) + "</p>"
            "<a class=\"btn primary\" href=\"kite://settings/default-browser\">" +
            html_escape(kite_tr("Set Kite as default browser")) + "</a></section>";

    int sleep_mins = settings_tab_sleep_minutes();
    std::string sleep_options;
    const struct { int mins; const char *label; } sleep_choices[] = {
        {0, "Off (never auto-sleep)"},
        {10, "10 minutes"},
        {15, "15 minutes"},
        {30, "30 minutes (recommended)"},
        {60, "60 minutes"},
    };
    bool matched_sleep = false;
    for (const auto &choice : sleep_choices) {
        bool selected = (sleep_mins == choice.mins);
        if (selected)
            matched_sleep = true;
        sleep_options += "<option value=\"" + std::to_string(choice.mins) + "\"" +
                         (selected ? " selected" : "") + ">" + choice.label + "</option>";
    }
    if (!matched_sleep) {
        sleep_options += "<option value=\"" + std::to_string(sleep_mins) + "\" selected>" +
                         std::to_string(sleep_mins) + " minutes</option>";
    }

    body += "<section class=\"settings-card\" id=\"performance-settings\"><h2>" +
            html_escape(kite_tr("Performance")) + "</h2><p>" +
            html_escape(kite_tr("Keep startup fast and memory usage low when browsing with many tabs open. Sleeping tabs release their web process until you click them again; pinned tabs and tabs playing audio are never put to sleep automatically.")) +
            "</p><form action=\"kite://settings/save-performance\" method=\"get\">"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"lazy_restore\" value=\"1\"" +
            std::string(settings_lazy_restore() ? " checked" : "") +
            "><span>" + html_escape(kite_tr("Lazy session restore (load restored background tabs only when clicked)")) +
            "</span></label>"
            "<div class=\"ai-settings-field\" style=\"margin-top:10px\">"
            "<label for=\"tab-sleep-minutes\">" +
            html_escape(kite_tr("Sleep inactive background tabs after")) + "</label>"
            "<div class=\"settings-form\"><select id=\"tab-sleep-minutes\" name=\"tab_sleep_minutes\">" +
            sleep_options +
            "</select><button class=\"btn primary\" type=\"submit\">" +
            html_escape(kite_tr("Save performance")) + "</button></div></div>"
            "</form></section>";

    std::string ai_provider = settings_ai_provider() ? settings_ai_provider() : KITE_DEFAULT_AI_PROVIDER;
    AiProviderPreset active_preset = ai_provider_preset(ai_provider);
    std::string ai_options;
    std::string ai_presets_js = "{";
    bool first_preset = true;
    auto js_quote = [](const std::string &value) {
        std::string out = "\"";
        for (char c : value) {
            if (c == '\\' || c == '"')
                out.push_back('\\');
            if (c == '\n')
                out += "\\n";
            else if (c == '\r')
                out += "\\r";
            else
                out.push_back(c);
        }
        out.push_back('"');
        return out;
    };
    for (const auto &preset : ai_provider_presets()) {
        ai_options += "<option value=\"" + std::string(preset.id) + "\"" +
                      (ai_provider == preset.id ? " selected" : "") + ">" + html_escape(preset.label) + "</option>";
        if (!first_preset)
            ai_presets_js += ",";
        first_preset = false;
        ai_presets_js += js_quote(preset.id) + ":{endpoint:" + js_quote(preset.default_endpoint) +
                         ",model:" + js_quote(preset.default_model) + ",hint:" + js_quote(preset.hint) + "}";
    }
    ai_presets_js += "}";

    body += "<section class=\"settings-card\" id=\"ai-settings\"><h2>" + html_escape(kite_tr("AI chatbot")) + "</h2>"
            "<p>Configure the free OpenAI-compatible AI assistant at <a href=\"kite://ai\">kite://ai</a>. "
            "Defaults to <strong>Groq (Free Tier)</strong> for fast inference (get a free key at "
            "<code>console.groq.com</code>), or switch to local <strong>Ollama</strong> or another provider.</p>"
            "<form action=\"kite://settings/save-ai\" method=\"get\">"
            "<div class=\"ai-settings-grid\">"
            "<div class=\"ai-settings-field\"><label for=\"ai-provider\">" +
            html_escape(kite_tr("Provider preset")) + "</label>"
            "<select id=\"ai-provider\" name=\"provider\">" +
            ai_options +
            "</select><p class=\"ai-hint\" id=\"ai-provider-hint\">" + html_escape(active_preset.hint) +
            "</p></div>"
            "<div class=\"ai-settings-field\"><label for=\"ai-endpoint\">" +
            html_escape(kite_tr("Endpoint URL")) + "</label>"
            "<input id=\"ai-endpoint\" type=\"text\" name=\"endpoint\" value=\"" +
            html_escape(settings_ai_endpoint()) +
            "\" placeholder=\"https://api.groq.com/openai/v1/chat/completions\" autocomplete=\"off\"></div>"
            "<div class=\"ai-settings-field\"><label for=\"ai-model\">" +
            html_escape(kite_tr("Model")) + "</label>"
            "<input id=\"ai-model\" type=\"text\" name=\"model\" value=\"" +
            html_escape(settings_ai_model()) +
            "\" placeholder=\"openai/gpt-oss-20b\" autocomplete=\"off\"></div>"
            "<div class=\"ai-settings-field\"><label for=\"ai-api-key\">" +
            html_escape(kite_tr("API key (optional for Ollama)")) + "</label>"
            "<input id=\"ai-api-key\" type=\"password\" name=\"api_key\" value=\"" +
            html_escape(settings_ai_api_key()) +
            "\" placeholder=\"Paste free API key (or set GROQ_API_KEY; leave empty for Ollama)\" "
            "autocomplete=\"off\"></div>"
            "</div>"
            "<div class=\"profile-actions\" style=\"margin-top:12px\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Save AI settings")) + "</button>"
            "<a class=\"btn\" href=\"kite://ai\">" + html_escape(kite_tr("Open AI Chat")) + "</a>"
            "</div></form>"
            "<script>(function(){var presets=" +
            ai_presets_js +
            ";var sel=document.getElementById('ai-provider');"
            "var ep=document.getElementById('ai-endpoint');"
            "var md=document.getElementById('ai-model');"
            "var hint=document.getElementById('ai-provider-hint');"
            "if(!sel)return;"
            "sel.addEventListener('change',function(){"
            "var p=presets[sel.value];if(!p)return;"
            "ep.value=p.endpoint;md.value=p.model;if(hint)hint.textContent=p.hint;"
            "});})();</script></section>";

    // Privacy, Tracking Protection, Filter Lists & HTTPS-Only Mode
    std::string tp_mode = settings_tracking_protection_mode() ? settings_tracking_protection_mode() : "standard";
    auto custom_lists = filter_lists_load();
    gint64 last_filter_update = filter_lists_last_global_update_us();
    auto http_ex_list = http_exceptions();

    body += "<section class=\"settings-card\" id=\"privacy-settings\"><h2>" +
            html_escape(kite_tr("Tracking protection & HTTPS-Only")) + "</h2><p>" +
            html_escape(kite_tr("Choose how aggressively Kite blocks cross-site trackers, manage custom filter lists with one-click WebKit filter compilation and hot-reload, and control HTTPS-Only exceptions.")) +
            "</p><form action=\"kite://settings/save-privacy\" method=\"get\">"
            "<div class=\"ai-settings-field\"><label for=\"tp-mode\">" +
            html_escape(kite_tr("Tracking protection level")) + "</label>"
            "<select id=\"tp-mode\" name=\"tracking_mode\">"
            "<option value=\"standard\"" + std::string(tp_mode != "strict" ? " selected" : "") + ">" +
            html_escape(kite_tr("Standard (Balanced — blocks ads, 3rd-party trackers & tracking URL params)")) +
            "</option>"
            "<option value=\"strict\"" + std::string(tp_mode == "strict" ? " selected" : "") + ">" +
            html_escape(kite_tr("Strict (Stronger — blocks 1st/3rd-party trackers, sends GPC/DNT, strips <a ping> & cross-site referrers)")) +
            "</option></select></div>"
            "<label class=\"settings-check\" style=\"margin-top:10px\"><input type=\"checkbox\" name=\"block_ads\" value=\"1\"" +
            std::string(settings_block_ads() ? " checked" : "") + "><span>" +
            html_escape(kite_tr("Block ads and known tracking scripts")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"strip_tracking_params\" value=\"1\"" +
            std::string(settings_strip_tracking_params() ? " checked" : "") + "><span>" +
            html_escape(kite_tr("Strip tracking parameters (utm_*, fbclid, gclid…) from links")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"https_only\" value=\"1\"" +
            std::string(https_only() ? " checked" : "") + "><span>" +
            html_escape(kite_tr("HTTPS-Only Mode (upgrade connections to HTTPS and warn before plain HTTP)")) +
            "</span></label>"
            "<div class=\"profile-actions\" style=\"margin-top:12px\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Save privacy settings")) + "</button>"
            "<a class=\"btn\" href=\"kite://sites\">" + html_escape(kite_tr("Site data dashboard")) + "</a>"
            "</div></form>";

    body += "<div style=\"margin-top:16px;padding-top:14px;border-top:1px solid var(--border)\">"
            "<div style=\"display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px\">"
            "<div><strong>" + html_escape(kite_tr("Content filter lists")) + "</strong>"
            "<span class=\"ext-meta\" style=\"margin-left:8px\">" +
            (last_filter_update > 0
                 ? (html_escape(kite_tr("Last updated:")) + " " + html_escape(format_visit_time(last_filter_update)))
                 : html_escape(kite_tr("Built-in filters active"))) +
            "</span></div>"
            "<a class=\"btn\" href=\"kite://settings/filters-update\">" +
            html_escape(kite_tr("Update filters now")) + "</a></div>";

    if (!custom_lists.empty()) {
        body += "<div class=\"quicklink-list\" style=\"margin-top:10px\">";
        for (const auto &fl : custom_lists) {
            body += "<div class=\"quicklink-row\" style=\"flex-wrap:wrap;gap:8px\">"
                    "<span class=\"quicklink-name\"><strong>" + html_escape(fl.name) + "</strong> "
                    "<span class=\"ext-state " + std::string(fl.enabled ? "enabled" : "disabled") + "\">" +
                    html_escape(fl.enabled ? kite_tr("Enabled") : kite_tr("Disabled")) + "</span></span>"
                    "<span class=\"quicklink-url\">" + html_escape(fl.url) + " · " +
                    std::to_string(fl.rule_count) + " rules" +
                    (fl.last_updated_us > 0 ? " · " + html_escape(format_visit_time(fl.last_updated_us)) : "") +
                    "</span>";
            if (!fl.last_error.empty())
                body += "<span class=\"ext-error\" style=\"width:100%\">" + html_escape(fl.last_error) + "</span>";
            body += "<a class=\"btn\" href=\"kite://settings/filter-toggle?id=" + escape_query_value(fl.id) +
                    "&enabled=" + std::string(fl.enabled ? "0" : "1") + "\">" +
                    html_escape(fl.enabled ? kite_tr("Disable") : kite_tr("Enable")) + "</a>"
                    "<a class=\"btn danger\" href=\"kite://settings/filter-remove?id=" + escape_query_value(fl.id) +
                    "\">" + html_escape(kite_tr("Remove")) + "</a></div>";
        }
        body += "</div>";
    }
    body += "<form class=\"settings-form wide\" action=\"kite://settings/filter-add\" method=\"get\" style=\"margin-top:10px\">"
            "<input type=\"text\" name=\"name\" placeholder=\"" + html_escape(kite_tr("List name (e.g. EasyPrivacy)")) +
            "\" autocomplete=\"off\">"
            "<input type=\"text\" name=\"url\" placeholder=\"https://example.com/filters.txt or file:///path/rules.txt\" required autocomplete=\"off\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Add filter list")) + "</button></form></div>";

    body += "<div style=\"margin-top:16px;padding-top:14px;border-top:1px solid var(--border)\">"
            "<strong>" + html_escape(kite_tr("HTTPS-Only HTTP exceptions")) + "</strong>"
            "<p class=\"ext-meta\">" +
            html_escape(kite_tr("Hosts listed below are allowed to load over unencrypted HTTP when HTTPS-Only Mode is enabled.")) +
            "</p>";
    if (http_ex_list.empty()) {
        body += "<p class=\"ext-meta\">" + html_escape(kite_tr("No plain-HTTP exceptions configured.")) + "</p>";
    } else {
        body += "<div class=\"quicklink-list\">";
        for (const auto &h : http_ex_list) {
            body += "<div class=\"quicklink-row\"><span class=\"quicklink-name\"><code>" + html_escape(h) +
                    "</code></span><span></span><a class=\"btn danger\" href=\"kite://settings/http-exception-remove?host=" +
                    escape_query_value(h) + "\">" + html_escape(kite_tr("Remove")) + "</a></div>";
        }
        body += "</div>";
    }
    body += "<form class=\"settings-form\" action=\"kite://settings/http-exception-add\" method=\"get\" style=\"margin-top:8px\">"
            "<input type=\"text\" name=\"host\" placeholder=\"intranet.local\" required autocomplete=\"off\">"
            "<button class=\"btn\" type=\"submit\">" + html_escape(kite_tr("Allow HTTP host")) + "</button></form>"
            "</div></section>";

    // Centralized Permissions Management, Policy Presets & Automatic Expiry
    std::string perm_preset = settings_permission_preset() ? settings_permission_preset() : "balanced";
    int perm_expiry = settings_permission_expiry_hours();
    auto stored_perms = settings_list_permissions();
    const struct { int hrs; const char *label; } expiry_choices[] = {
        {0, "Never expire"},
        {-1, "Expire when Kite closes (session end)"},
        {24, "Expire after 24 hours"},
        {168, "Expire after 7 days"},
        {720, "Expire after 30 days"},
    };
    std::string expiry_opts;
    bool matched_exp = false;
    for (const auto &ec : expiry_choices) {
        bool sel = (perm_expiry == ec.hrs);
        if (sel)
            matched_exp = true;
        expiry_opts += "<option value=\"" + std::to_string(ec.hrs) + "\"" + (sel ? " selected" : "") + ">" +
                       html_escape(ec.label) + "</option>";
    }
    if (!matched_exp) {
        expiry_opts += "<option value=\"" + std::to_string(perm_expiry) + "\" selected>Expire after " +
                       std::to_string(perm_expiry) + " hours</option>";
    }

    body += "<section class=\"settings-card\" id=\"permissions-settings\"><h2>" +
            html_escape(kite_tr("Site permissions & policy presets")) + "</h2><p>" +
            html_escape(kite_tr("Set default permission behavior for camera, microphone, geolocation, notifications, clipboard, DRM, and pointer-lock, and automatically expire old or temporary site grants.")) +
            "</p><form action=\"kite://settings/save-permissions-policy\" method=\"get\">"
            "<div class=\"ai-settings-grid\">"
            "<div class=\"ai-settings-field\"><label for=\"perm-preset\">" +
            html_escape(kite_tr("Default policy preset")) + "</label>"
            "<select id=\"perm-preset\" name=\"preset\">"
            "<option value=\"strict\"" + std::string(perm_preset == "strict" ? " selected" : "") + ">" +
            html_escape(kite_tr("Strict (Block camera, mic, location, notifications & pointer-lock by default)")) +
            "</option>"
            "<option value=\"balanced\"" + std::string(perm_preset == "balanced" ? " selected" : "") + ">" +
            html_escape(kite_tr("Balanced (Prompt per site; allow DRM & clipboard on HTTPS)")) + "</option>"
            "<option value=\"permissive\"" + std::string(perm_preset == "permissive" ? " selected" : "") + ">" +
            html_escape(kite_tr("Permissive (Allow notifications, clipboard & DRM on HTTPS; prompt for camera/mic/location)")) +
            "</option></select></div>"
            "<div class=\"ai-settings-field\"><label for=\"perm-expiry\">" +
            html_escape(kite_tr("Automatic permission expiry")) + "</label>"
            "<select id=\"perm-expiry\" name=\"expiry_hours\">" + expiry_opts + "</select></div></div>"
            "<div class=\"profile-actions\" style=\"margin-top:12px\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Save permission policy")) +
            "</button>";
    if (!stored_perms.empty()) {
        body += "<a class=\"btn danger\" href=\"kite://settings/permissions-clear-all\">" +
                html_escape(kite_tr("Reset all site permissions")) + "</a>";
    }
    body += "</div></form>";

    body += "<div style=\"margin-top:16px;padding-top:14px;border-top:1px solid var(--border)\">"
            "<strong>" + html_escape(kite_tr("Per-site permissions")) + " (" +
            std::to_string(stored_perms.size()) + ")</strong>";
    if (stored_perms.empty()) {
        body += "<p class=\"ext-meta\">" + html_escape(kite_tr("No per-site permission overrides saved yet.")) + "</p>";
    } else {
        body += "<div class=\"quicklink-list\" style=\"margin-top:8px\">";
        for (const auto &sp : stored_perms) {
            std::string state_txt = sp.allow ? (sp.session_only ? "Allowed (Session)" : "Allowed") : "Blocked";
            std::string q_base = "type=" + escape_query_value(sp.type) +
                                 "&origin=" + escape_query_value(sp.origin) + "&exact=1";
            body += "<div class=\"quicklink-row\" style=\"flex-wrap:wrap;gap:8px\">"
                    "<span class=\"quicklink-name\"><strong>" + html_escape(sp.origin) + "</strong> · <code>" +
                    html_escape(sp.type) + "</code></span>"
                    "<span class=\"quicklink-url\"><span class=\"ext-state " +
                    std::string(sp.allow ? "enabled" : "warn") + "\">" + html_escape(state_txt) + "</span>" +
                    (sp.updated_at_us > 0 ? " · " + html_escape(format_visit_time(sp.updated_at_us)) : "") +
                    "</span>"
                    "<div style=\"display:flex;gap:6px\">"
                    "<a class=\"btn\" href=\"kite://settings/permission-set?" + q_base + "&decision=allow\">" +
                    html_escape(kite_tr("Allow")) + "</a>"
                    "<a class=\"btn\" href=\"kite://settings/permission-set?" + q_base + "&decision=deny\">" +
                    html_escape(kite_tr("Block")) + "</a>"
                    "<a class=\"btn danger\" href=\"kite://settings/permission-set?" + q_base + "&decision=reset\">" +
                    html_escape(kite_tr("Reset")) + "</a></div></div>";
        }
        body += "</div>";
    }
    body += "<form class=\"settings-form wide\" action=\"kite://settings/permission-set\" method=\"get\" style=\"margin-top:10px;flex-wrap:wrap;gap:8px\">"
            "<input type=\"text\" name=\"origin\" placeholder=\"https://example.com\" required autocomplete=\"off\">"
            "<select name=\"type\">"
            "<option value=\"media\">Camera &amp; Microphone (media)</option>"
            "<option value=\"geolocation\">Geolocation</option>"
            "<option value=\"notifications\">Notifications</option>"
            "<option value=\"clipboard\">Clipboard</option>"
            "<option value=\"drm\">DRM / Protected Media</option>"
            "<option value=\"device-info\">Media Device Info</option>"
            "<option value=\"pointer-lock\">Pointer Lock</option></select>"
            "<select name=\"decision\">"
            "<option value=\"allow\">Allow</option>"
            "<option value=\"session\">Allow for session</option>"
            "<option value=\"deny\">Block</option></select>"
            "<button class=\"btn\" type=\"submit\">" + html_escape(kite_tr("Set rule")) + "</button></form>"
            "</div></section>";

    // Password Manager & Autofill card
    size_t saved_logins_count = password_vault_list().size();
    body += "<section class=\"settings-card\" id=\"passwords-settings\"><h2>" +
            html_escape(kite_tr("Passwords & autofill")) + "</h2><p>" +
            html_escape(kite_tr("Credentials are stored in your desktop Secret Service keyring with support for multiple accounts per site, a cryptographically secure password generator, and Argon2id + XChaCha20-Poly1305 encrypted import/export. Autofill fills login fields while keeping form submission manual by default.")) +
            "</p><p class=\"ext-meta\"><strong>" + std::to_string(saved_logins_count) + "</strong> " +
            html_escape(saved_logins_count == 1 ? kite_tr("saved credential in this profile.")
                                                : kite_tr("saved credentials in this profile.")) +
            "</p><div class=\"profile-actions\">"
            "<a class=\"btn primary\" href=\"kite://settings/open-passwords\">" +
            html_escape(kite_tr("Open Password Manager…")) + "</a></div></section>";

    // Scheduled encrypted backups card
    {
        bool keyring_unavail = false;
        bool has_passphrase = backup_passphrase_has(&keyring_unavail);
        std::string cur_bkp_folder = settings_backup_folder() ? settings_backup_folder() : "";
        int cur_bkp_interval = settings_backup_interval_hours();
        int cur_bkp_retention = settings_backup_retention();
        gint64 last_ok_us = settings_backup_last_success_us();
        std::string last_ok_str = last_ok_us > 0 ? format_backup_time(last_ok_us) : "Never";
        std::string last_status = settings_backup_last_status() ? settings_backup_last_status() : "";
        if (backup_scheduler_is_running())
            last_status = "Encrypted backup in progress…";

        std::string key_badge;
        if (keyring_unavail)
            key_badge = "<span class=\"ext-state warn\">Desktop keyring unavailable</span>";
        else if (has_passphrase)
            key_badge = "<span class=\"ext-state enabled\">Stored in desktop keyring</span>";
        else
            key_badge = "<span class=\"ext-state\">Not set</span>";

        body += "<section class=\"settings-card\" id=\"scheduled-backups\"><h2>" +
                html_escape(kite_tr("Scheduled backups")) + "</h2><p>" +
                html_escape(kite_tr("Automatically save encrypted KITE-BACKUP-1 (Argon2id + XChaCha20-Poly1305) profile backups while Kite is running. Missed backups catch up once on next launch (no background daemon).")) +
                "</p><form action=\"kite://settings/save-backup\" method=\"get\">"
                "<label class=\"settings-check\"><input type=\"checkbox\" name=\"backup_enabled\" value=\"1\"" +
                std::string(settings_backup_enabled() ? " checked" : "") + "><span><strong>" +
                html_escape(kite_tr("Enable scheduled encrypted backups")) + "</strong></span></label>"
                "<div class=\"ai-settings-grid\" style=\"margin-top:10px\">"
                "<div class=\"ai-settings-field\"><label for=\"bkp-folder\">" +
                html_escape(kite_tr("Backup folder")) + "</label>"
                "<div style=\"display:flex;gap:8px;align-items:center\">"
                "<input id=\"bkp-folder\" type=\"text\" name=\"backup_folder\" value=\"" +
                html_escape(cur_bkp_folder) + "\" placeholder=\"/path/to/kite-backups\" style=\"flex:1\" autocomplete=\"off\">"
                "<a class=\"btn\" href=\"kite://settings/backup-choose-folder\">" +
                html_escape(kite_tr("Choose folder…")) + "</a></div></div>"
                "<div class=\"ai-settings-field\"><label for=\"bkp-interval\">" +
                html_escape(kite_tr("Frequency")) + "</label>"
                "<select id=\"bkp-interval\" name=\"backup_interval\">"
                "<option value=\"24\"" +
                std::string(cur_bkp_interval < KITE_BACKUP_INTERVAL_WEEKLY_HOURS ? " selected" : "") +
                ">Daily</option>"
                "<option value=\"168\"" +
                std::string(cur_bkp_interval >= KITE_BACKUP_INTERVAL_WEEKLY_HOURS ? " selected" : "") +
                ">Weekly</option></select></div>"
                "<div class=\"ai-settings-field\"><label for=\"bkp-retention\">" +
                html_escape(kite_tr("Keep latest backups (1–100)")) + "</label>"
                "<input id=\"bkp-retention\" type=\"number\" name=\"backup_retention\" min=\"1\" max=\"100\" value=\"" +
                std::to_string(cur_bkp_retention) + "\"></div></div>"
                "<div style=\"margin-top:12px;display:flex;align-items:center;gap:10px;flex-wrap:wrap\">"
                "<span><strong>Passphrase:</strong> " + key_badge + "</span>"
                "<a class=\"btn\" href=\"kite://settings/backup-set-passphrase\">" +
                html_escape(has_passphrase ? kite_tr("Change passphrase…") : kite_tr("Set passphrase…")) + "</a>"
                "<a class=\"btn danger\" href=\"kite://settings/backup-forget-passphrase\">" +
                html_escape(kite_tr("Forget passphrase")) + "</a></div>"
                "<p class=\"ext-meta\" style=\"margin-top:8px\">" +
                html_escape(kite_tr("The passphrase is stored in your desktop keyring for automatic runs, but is still required to restore backups on another machine. Scheduled backups are always encrypted and never fall back to plaintext.")) +
                "</p>"
                "<p class=\"ext-meta\" style=\"margin-top:6px\"><strong>Last successful backup:</strong> " +
                html_escape(last_ok_str) +
                (last_status.empty() ? "" : (" &middot; <strong>Status:</strong> " + html_escape(last_status))) +
                "</p>"
                "<div class=\"profile-actions\" style=\"margin-top:12px\">"
                "<button class=\"btn primary\" type=\"submit\">" +
                html_escape(kite_tr("Save backup settings")) + "</button>"
                "<a class=\"btn\" href=\"kite://settings/backup-run-now\">" +
                html_escape(kite_tr("Back up now")) + "</a></div></form></section>";
    }

    // Clear Data on Exit & Site Exceptions card
    ClearOnExitConfig exit_cfg = settings_clear_on_exit_config();
    auto keep_exit_hosts = settings_clear_exception_hosts();
    body += "<section class=\"settings-card\" id=\"clear-exit-settings\"><h2>" +
            html_escape(kite_tr("Clear data on exit")) + "</h2><p>" +
            html_escape(kite_tr("Automatically purge selected browsing data categories every time Kite closes, while keeping cookies and storage for explicitly whitelisted sites.")) +
            "</p><form action=\"kite://settings/save-clear-exit\" method=\"get\">"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"clear_on_exit\" value=\"1\"" +
            std::string(settings_clear_on_exit() ? " checked" : "") + "><span><strong>" +
            html_escape(kite_tr("Clear selected data categories when Kite closes")) + "</strong></span></label>"
            "<div class=\"toolbar-checks\" style=\"margin-top:10px\">"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"cat_history\" value=\"1\"" +
            std::string(exit_cfg.history ? " checked" : "") + "><span>" +
            html_escape(kite_tr("Browsing history")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"cat_cookies\" value=\"1\"" +
            std::string(exit_cfg.cookies ? " checked" : "") + "><span>" +
            html_escape(kite_tr("Cookies")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"cat_cache\" value=\"1\"" +
            std::string(exit_cfg.cache ? " checked" : "") + "><span>" +
            html_escape(kite_tr("Cache")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"cat_local_storage\" value=\"1\"" +
            std::string(exit_cfg.local_storage ? " checked" : "") + "><span>" +
            html_escape(kite_tr("Local storage & IndexedDB")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"cat_downloads\" value=\"1\"" +
            std::string(exit_cfg.downloads ? " checked" : "") + "><span>" +
            html_escape(kite_tr("Downloads history")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"cat_session_tabs\" value=\"1\"" +
            std::string(exit_cfg.session_tabs ? " checked" : "") + "><span>" +
            html_escape(kite_tr("Open tabs & closed-tab session history")) + "</span></label>"
            "</div><div class=\"profile-actions\" style=\"margin-top:12px\">"
            "<button class=\"btn primary\" type=\"submit\">" +
            html_escape(kite_tr("Save clear-on-exit settings")) + "</button>"
            "<a class=\"btn\" href=\"kite://sites\">" + html_escape(kite_tr("Manual clear & site dashboard")) + "</a>"
            "</div></form>"
            "<div style=\"margin-top:16px;padding-top:14px;border-top:1px solid var(--border)\">"
            "<strong>" + html_escape(kite_tr("Whitelisted sites (preserved on exit)")) + "</strong>"
            "<p class=\"ext-meta\">" +
            html_escape(kite_tr("Cookies and local storage for these hosts are kept even when Clear on exit is enabled.")) +
            "</p>";
    if (keep_exit_hosts.empty()) {
        body += "<p class=\"ext-meta\">" + html_escape(kite_tr("No whitelisted sites yet.")) + "</p>";
    } else {
        body += "<div class=\"quicklink-list\">";
        for (const auto &kh : keep_exit_hosts) {
            body += "<div class=\"quicklink-row\"><span class=\"quicklink-name\"><code>" + html_escape(kh) +
                    "</code></span><span></span><a class=\"btn danger\" href=\"kite://settings/clear-exception-remove?host=" +
                    escape_query_value(kh) + "\">" + html_escape(kite_tr("Remove")) + "</a></div>";
        }
        body += "</div>";
    }
    body += "<form class=\"settings-form\" action=\"kite://settings/clear-exception-add\" method=\"get\" style=\"margin-top:8px\">"
            "<input type=\"text\" name=\"host\" placeholder=\"example.com\" required autocomplete=\"off\">"
            "<button class=\"btn\" type=\"submit\">" + html_escape(kite_tr("Keep site on exit")) + "</button></form>"
            "</div></section>";

    // Per-section Reset to defaults panel
    body += "<section class=\"settings-card\" id=\"reset-sections\"><h2>" +
            html_escape(kite_tr("Reset settings by section")) + "</h2><p>" +
            html_escape(kite_tr("Restore defaults for a single section without changing your other preferences.")) +
            "</p><div class=\"profile-actions\" style=\"flex-wrap:wrap;gap:8px\">"
            "<a class=\"btn\" href=\"kite://settings/reset-section?section=appearance\">" + html_escape(kite_tr("Reset Appearance")) + "</a>"
            "<a class=\"btn\" href=\"kite://settings/reset-section?section=search\">" + html_escape(kite_tr("Reset Search")) + "</a>"
            "<a class=\"btn\" href=\"kite://settings/reset-section?section=newtab\">" + html_escape(kite_tr("Reset Start Page")) + "</a>"
            "<a class=\"btn\" href=\"kite://settings/reset-section?section=performance\">" + html_escape(kite_tr("Reset Performance")) + "</a>"
            "<a class=\"btn\" href=\"kite://settings/reset-section?section=ai\">" + html_escape(kite_tr("Reset AI")) + "</a>"
            "<a class=\"btn\" href=\"kite://settings/reset-section?section=privacy\">" + html_escape(kite_tr("Reset Privacy")) + "</a>"
            "</div></section>";

    // First-run / on-demand browser importer
    auto detected_browsers = detect_installed_browser_profiles();
    body += "<section class=\"settings-card\" id=\"browser-import\"><h2>" +
            html_escape(kite_tr("Import from another browser")) + "</h2><p>" +
            html_escape(kite_tr("Import bookmarks and browsing history from detected Firefox, Chrome, Chromium, Brave, or Edge profiles.")) +
            "</p>";
    if (detected_browsers.empty()) {
        body += "<p class=\"ext-meta\">" +
                html_escape(kite_tr("No other browser profiles were detected on this account. You can still import HTML bookmarks from kite://bookmarks.")) +
                "</p>";
    } else {
        for (size_t i = 0; i < detected_browsers.size(); ++i) {
            const auto &bp = detected_browsers[i];
            body += "<form class=\"settings-form\" action=\"kite://settings/import-browser\" method=\"get\" "
                    "style=\"flex-wrap:wrap;gap:10px;padding:8px 0;border-top:1px solid var(--border)\">"
                    "<input type=\"hidden\" name=\"idx\" value=\"" + std::to_string(i) + "\">"
                    "<strong style=\"min-width:180px\">" + html_escape(bp.browser_name) + " · " +
                    html_escape(bp.profile_name) + "</strong>"
                    "<label class=\"settings-check\"><input type=\"checkbox\" name=\"bookmarks\" value=\"1\"" +
                    std::string(bp.has_bookmarks ? " checked" : " disabled") + "><span>Bookmarks</span></label>"
                    "<label class=\"settings-check\"><input type=\"checkbox\" name=\"history\" value=\"1\"" +
                    std::string(bp.has_history ? " checked" : " disabled") + "><span>History</span></label>"
                    "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Import")) + "</button></form>";
        }
    }
    body += "</section>";

    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("About the Google fallback")) + "</h2>"
            "<p>" + html_escape(kite_tr("Google sometimes treats automated WebKit browsers as suspicious and redirects a search to /sorry/. By default Kite asks before sending the blocked query to DuckDuckGo. You can stay on Google, retry once, or enable automatic retries for future blocked searches.")) + "</p></section>";

    body += R"JS(<script>
(() => {
  const input = document.getElementById('settings-search');
  const count = document.getElementById('settings-search-count');
  const empty = document.getElementById('settings-search-empty');
  const cards = Array.from(document.querySelectorAll('section.settings-card:not([data-no-filter])'));
  if (!input) return;
  input.addEventListener('input', () => {
    const q = input.value.trim().toLowerCase();
    let shown = 0;
    for (const card of cards) {
      const match = !q || (card.textContent || '').toLowerCase().includes(q);
      card.hidden = !match;
      if (match) shown++;
    }
    if (count) count.textContent = q ? (shown + ' / ' + cards.length + ' sections') : '';
    if (empty) empty.hidden = shown > 0;
  });
})();
</script>)JS";
    body += "</main>";
    body += "<footer class=\"page-footer\"><a href=\"kite://newtab\">" + html_escape(kite_tr("Kite start page")) +
            "</a><a href=\"kite://history\">" + html_escape(kite_tr("History")) +
            "</a><a href=\"kite://bookmarks\">" + html_escape(kite_tr("Bookmarks")) +
            "</a><a href=\"kite://downloads\">" + html_escape(kite_tr("Downloads")) +
            "</a><a href=\"kite://profiles\">" + html_escape(kite_tr("Profiles")) +
            "</a><a href=\"kite://sync\">" + html_escape(kite_tr("Sync")) + "</a><span>" +
            html_escape(kite_tr("Kite Browser")) + "</span></footer>";
    return page_shell(kite_tr("Settings"), body, "content-page", false);
}

static std::string welcome_page(bool incognito, const std::string &path, const gchar *query) {
    if (path == "/complete") {
        if (!incognito) {
            std::string theme = query_param(query, "theme_mode");
            std::string engine = query_param(query, "engine");
            if (!theme.empty()) {
                apply_theme_mode(theme.c_str());
                apply_appearance_settings();
            }
            if (!engine.empty())
                settings_set_search_engine(engine.c_str());
            if (query_param(query, "configured") == "1") {
                std::string tp = query_param(query, "tracking_mode");
                if (!tp.empty())
                    settings_set_tracking_protection_mode(tp.c_str());
                bool https_on = query_param(query, "https_only") == "1" || query_param(query, "https_only") == "on";
                set_https_only(https_on);
                adblock_reload_filters();
                tracking_protection_reload();
                refresh_all_privacy_buttons();
            }
            settings_set_onboarding_completed(true);
            save_settings();
        }
        return "<!DOCTYPE html><html lang=\"" + html_escape(kite_html_lang()) + "\"><head><meta charset=\"utf-8\">"
               "<meta http-equiv=\"refresh\" content=\"0; url=kite://newtab\">"
               "<script>window.location.replace('kite://newtab');</script></head><body></body></html>";
    }

    std::string notice;
    if (path == "/import" && !incognito) {
        auto detected = detect_installed_browser_profiles();
        gint64 idx = g_ascii_strtoll(query_param(query, "idx").c_str(), nullptr, 10);
        if (idx >= 0 && static_cast<size_t>(idx) < detected.size()) {
            BrowserImportReport rep;
            import_from_browser_profile(detected[static_cast<size_t>(idx)], true, true, rep);
            refresh_bookmark_bars();
            notice = notice_box(html_escape(kite_tr("Imported")) + " " +
                                std::to_string(rep.bookmarks_imported) + " bookmark(s) &amp; " +
                                std::to_string(rep.history_imported) + " history item(s) from " +
                                html_escape(detected[static_cast<size_t>(idx)].browser_name) + ".");
        }
    }

    auto detected = detect_installed_browser_profiles();
    std::string cur_mode = settings_theme_mode() ? settings_theme_mode() : KITE_DEFAULT_THEME_MODE;
    std::string cur_eng = settings_search_engine() ? settings_search_engine() : "google";

    std::string body = topbar(incognito);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\">"
            "<div class=\"page-header\"><h1>" + html_escape(kite_tr("Welcome to Kite Browser")) + "</h1>"
            "<div class=\"page-actions\"><a class=\"btn\" href=\"kite://welcome/complete\">" +
            html_escape(kite_tr("Skip tour")) + "</a></div></div>" + notice;

    body += "<section class=\"settings-card\"><h2>1. " + html_escape(kite_tr("Essential shortcuts & features")) + "</h2>"
            "<div class=\"ai-settings-grid\">"
            "<div><strong>Ctrl+K</strong> — Command Palette &amp; quick search</div>"
            "<div><strong>Ctrl+Shift+A</strong> — Visual Tab Overview with live previews</div>"
            "<div><strong>Ctrl+Shift+U</strong> — Duplicate current tab</div>"
            "<div><strong>Ctrl+Shift+N</strong> — Restore closed window</div>"
            "<div><strong>F8</strong> — Reader Mode (Markdown/PDF export &amp; highlights)</div>"
            "<div><strong>Ctrl+\\</strong> — Side-by-side Split View</div>"
            "<div><strong>Ctrl+J</strong> — Persistent Downloads manager</div>"
            "<div><strong>Ctrl+Shift+M</strong> — Save active page as PDF</div>"
            "<div><strong>Ctrl+Shift+L</strong> — AI Assistant sidebar</div>"
            "<div><strong>F9</strong> — Toggle Dark Mode</div>"
            "</div></section>";

    body += "<section class=\"settings-card\"><h2>2. " + html_escape(kite_tr("Bring your bookmarks & history")) + "</h2>";
    if (detected.empty()) {
        body += "<p>" + html_escape(kite_tr("No Firefox, Chrome, Chromium, Brave, or Edge profiles were found automatically. You can import HTML bookmarks anytime in kite://bookmarks.")) + "</p>";
    } else {
        body += "<p>" + html_escape(kite_tr("One-click import from browsers detected on this machine:")) + "</p><div class=\"profile-actions\" style=\"flex-wrap:wrap;gap:8px\">";
        for (size_t i = 0; i < detected.size(); ++i) {
            body += "<a class=\"btn\" href=\"kite://welcome/import?idx=" + std::to_string(i) + "\">" +
                    html_escape(kite_tr("Import from")) + " " + html_escape(detected[i].browser_name) + " (" +
                    html_escape(detected[i].profile_name) + ")</a>";
        }
        body += "</div>";
    }
    body += "</section>";

    std::string cur_tp = settings_tracking_protection_mode() ? settings_tracking_protection_mode() : "standard";
    body += "<section class=\"settings-card\"><h2>3. " + html_escape(kite_tr("Choose your defaults")) + "</h2>"
            "<form action=\"kite://welcome/complete\" method=\"get\">"
            "<input type=\"hidden\" name=\"configured\" value=\"1\">"
            "<div class=\"ai-settings-grid\">"
            "<div class=\"ai-settings-field\"><label for=\"w-theme\">" + html_escape(kite_tr("Theme")) + "</label>"
            "<select id=\"w-theme\" name=\"theme_mode\">"
            "<option value=\"light\"" + std::string(cur_mode == "light" ? " selected" : "") + ">Light</option>"
            "<option value=\"dark\"" + std::string(cur_mode == "dark" ? " selected" : "") + ">Dark</option>"
            "<option value=\"system\"" + std::string(cur_mode == "system" ? " selected" : "") + ">System</option>"
            "</select></div>"
            "<div class=\"ai-settings-field\"><label for=\"w-engine\">" + html_escape(kite_tr("Search engine")) + "</label>"
            "<select id=\"w-engine\" name=\"engine\">" + search_engine_options(cur_eng) + "</select></div>"
            "<div class=\"ai-settings-field\"><label for=\"w-tp\">" + html_escape(kite_tr("Tracking protection")) + "</label>"
            "<select id=\"w-tp\" name=\"tracking_mode\">"
            "<option value=\"standard\"" + std::string(cur_tp != "strict" ? " selected" : "") + ">Standard (Balanced)</option>"
            "<option value=\"strict\"" + std::string(cur_tp == "strict" ? " selected" : "") + ">Strict (Stronger privacy &amp; GPC)</option>"
            "</select></div>"
            "</div>"
            "<label class=\"settings-check\" style=\"margin-top:12px\"><input type=\"checkbox\" name=\"https_only\" value=\"1\"" +
            std::string(https_only() ? " checked" : "") + "><span>" +
            html_escape(kite_tr("HTTPS-Only Mode (Recommended — upgrade sites to HTTPS and warn before plain HTTP)")) +
            "</span></label>"
            "<div class=\"profile-actions\" style=\"margin-top:14px\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Start browsing")) + "</button>"
            "<a class=\"btn\" href=\"kite://settings\">" + html_escape(kite_tr("All settings")) + "</a>"
            "</div></form></section></main>";

    return page_shell(kite_tr("Welcome to Kite"), body, "content-page", incognito);
}

static std::string profiles_page(bool incognito, const std::string &path, const gchar *query) {
    if (incognito) {
        return page_shell(
            kite_tr("Profiles"),
            topbar(true) +
                "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                html_escape(kite_tr("Profiles")) + "</h1></div>"
                "<div class=\"empty-state\">" +
                html_escape(kite_tr("Profiles are managed from a normal Kite tab.")) + "</div></main>",
            "content-page incognito-page", true);
    }

    std::string notice;
    if (path == "/create") {
        std::string name = query_param(query, "name");
        std::string error;
        std::string new_id;
        if (name.empty()) {
            notice = notice_box(html_escape(kite_tr("Enter a name for the new profile.")));
        } else if (profile_create(name.c_str(), &error, &new_id)) {
            notice = notice_box(html_escape(kite_tr("Created profile")) + " <strong>" + html_escape(name) +
                                "</strong>. " + html_escape(kite_tr("Switch to it when you are ready.")));
        } else {
            notice = notice_box(html_escape(kite_tr("Could not create that profile")) +
                                (error.empty() ? "." : ": " + html_escape(error)));
        }
    } else if (path == "/rename") {
        std::string id = query_param(query, "id");
        std::string name = query_param(query, "name");
        std::string error;
        if (id.empty() || name.empty()) {
            notice = notice_box(html_escape(kite_tr("Choose a profile and enter a new name.")));
        } else if (profile_rename(id.c_str(), name.c_str(), &error)) {
            notice = notice_box(html_escape(kite_tr("Renamed profile to")) + " <strong>" + html_escape(name) +
                                "</strong>.");
        } else {
            notice = notice_box(html_escape(kite_tr("Could not rename that profile")) +
                                (error.empty() ? "." : ": " + html_escape(error)));
        }
    } else if (path == "/delete") {
        std::string id = query_param(query, "id");
        std::string error;
        if (id.empty()) {
            notice = notice_box(html_escape(kite_tr("Choose a profile to delete.")));
        } else if (profile_delete(id.c_str(), &error)) {
            notice = notice_box(html_escape(kite_tr("Deleted that profile and its local data.")));
        } else {
            notice = notice_box(html_escape(kite_tr("Could not delete that profile")) +
                                (error.empty() ? "." : ": " + html_escape(error)));
        }
    } else if (path == "/switch") {
        std::string id = query_param(query, "id");
        if (!id.empty() && id != profile_current_id()) {
            switch_profile_and_restart(id.c_str());
            return page_shell(
                kite_tr("Switching profile"),
                topbar(false) +
                    "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                    html_escape(kite_tr("Switching profile")) + "</h1></div>"
                    "<div class=\"empty-state\">" +
                    html_escape(kite_tr("Kite is restarting with the selected profile.")) + "</div></main>",
                "content-page", false);
        }
        notice = notice_box(html_escape(kite_tr("That profile is already active.")));
    } else if (path == "/guest") {
        if (profile_is_guest()) {
            notice = notice_box(html_escape(kite_tr("You are already browsing as a guest.")));
        } else {
            switch_profile_and_restart("guest");
            return page_shell(
                kite_tr("Switching to Guest"),
                topbar(false) +
                    "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                    html_escape(kite_tr("Switching to Guest")) + "</h1></div>"
                    "<div class=\"empty-state\">" +
                    html_escape(kite_tr("Kite is restarting with a throwaway guest profile.")) + "</div></main>",
                "content-page", false);
        }
    }

    std::vector<ProfileInfo> profiles = profile_list();
    std::string body = topbar(false);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
            html_escape(kite_tr("Profiles")) + "<span class=\"count\">" +
            std::to_string(profiles.size()) + " " + html_escape(kite_tr("available")) + "</span></h1></div>" + notice;

    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("Create a profile")) + "</h2>"
            "<p>" + html_escape(kite_tr("Each named profile keeps its own history, bookmarks, settings, extensions and website data. Switching relaunches Kite.")) +
            "</p>"
            "<form class=\"settings-form\" action=\"kite://profiles/create\" method=\"get\">"
            "<input type=\"text\" name=\"name\" placeholder=\"" + html_escape(kite_tr("Profile name")) +
            "\" required autocomplete=\"off\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Create")) + "</button></form></section>";

    body += "<div class=\"profile-list\">";
    for (const auto &profile : profiles) {
        std::string initial = profile_avatar_text(profile.name);
        body += "<article class=\"profile-card" + std::string(profile.current ? " current" : "") +
                "\"><div class=\"ext-icon " + avatar_css_class(profile.id) + "\">" + html_escape(initial) +
                "</div><div class=\"profile-main\"><div class=\"profile-title\"><strong>" +
                html_escape(profile.name) + "</strong>";
        if (profile.is_default)
            body += "<span class=\"ext-state enabled\">" + html_escape(kite_tr("Default")) + "</span>";
        if (profile.current)
            body += "<span class=\"ext-state enabled\">" + html_escape(kite_tr("Current")) + "</span>";
        body += "</div><p class=\"profile-meta\">id: " + html_escape(profile.id) + "</p>";

        body += "<div class=\"profile-actions\">";
        if (!profile.current) {
            body += "<a class=\"btn primary\" href=\"kite://profiles/switch?id=" + escape_query_value(profile.id) +
                    "\">" + html_escape(kite_tr("Switch")) + "</a>";
        }
        if (!profile.is_default) {
            body += "<form class=\"settings-form\" action=\"kite://profiles/rename\" method=\"get\">"
                    "<input type=\"hidden\" name=\"id\" value=\"" + html_escape(profile.id) + "\">"
                    "<input type=\"text\" name=\"name\" value=\"" + html_escape(profile.name) +
                    "\" required autocomplete=\"off\">"
                    "<button class=\"btn\" type=\"submit\">" + html_escape(kite_tr("Rename")) + "</button></form>";
        }
        if (!profile.is_default && !profile.current) {
            body += "<a class=\"btn danger\" href=\"kite://profiles/delete?id=" + escape_query_value(profile.id) +
                    "\">" + html_escape(kite_tr("Delete")) + "</a>";
        }
        body += "</div></div></article>";
    }

    body += "<article class=\"profile-card guest-card" + std::string(profile_is_guest() ? " current" : "") +
            "\"><div class=\"ext-icon avatar-guest\">" +
            html_escape(profile_avatar_text("Guest")) +
            "</div><div class=\"profile-main\"><div class=\"profile-title\"><strong>" +
            html_escape(kite_tr("Guest")) + "</strong>"
            "<span class=\"ext-state\">" + html_escape(kite_tr("Temporary")) + "</span>" +
            std::string(profile_is_guest() ? "<span class=\"ext-state enabled\">" + html_escape(kite_tr("Current")) + "</span>" : "") +
            "</div><p class=\"profile-meta\">" +
            html_escape(kite_tr("A throwaway profile with no history, cookies or saved settings. Everything is deleted when Kite closes.")) +
            "</p><div class=\"profile-actions\">" +
            (profile_is_guest()
                 ? "<span class=\"ext-meta\">" + html_escape(kite_tr("Guest data is removed on exit.")) + "</span>"
                 : "<a class=\"btn primary\" href=\"kite://profiles/guest\">" +
                   html_escape(kite_tr("Browse as Guest")) + "</a>") +
            "</div></div></article>";
    body += "</div>";

    body += "<section class=\"settings-card\" style=\"margin-top:18px\"><h2>" + html_escape(kite_tr("Paths")) + "</h2>"
            "<p>" + html_escape(kite_tr("Default profile data stays in the legacy Kite folders. Named profiles use isolated subfolders.")) + "</p>"
            "<p class=\"ext-meta\">Data: <code>" +
            html_escape(profile_data_dir()) + "</code></p>"
            "<p class=\"ext-meta\">Config: <code>" +
            html_escape(profile_config_dir()) + "</code></p></section>";

    body += "</main><footer class=\"page-footer\">"
            "<a href=\"kite://sync\">" + html_escape(kite_tr("Sync")) +
            "</a><a href=\"kite://extensions\">" + html_escape(kite_tr("Extensions")) + "</a>"
            "<span>" + html_escape(kite_tr("Kite Browser")) + "</span></footer>";
    return page_shell(kite_tr("Profiles"), body, "content-page", false);
}

static std::string sync_page(bool incognito, const std::string &path, const gchar *query) {
    if (incognito) {
        return page_shell(
            kite_tr("Sync"),
            topbar(true) +
                "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                html_escape(kite_tr("Sync")) + "</h1></div>"
                "<div class=\"empty-state\">" +
                html_escape(kite_tr("Sync is managed from a normal Kite tab.")) + "</div></main>",
            "content-page incognito-page", true);
    }

    std::string notice;
    if (path == "/save") {
        std::string folder = query_param(query, "folder");
        bool on_startup = query_param(query, "on_startup") == "1" || query_param(query, "on_startup") == "on";
        bool include_settings =
            query_param(query, "sync_settings") == "1" || query_param(query, "sync_settings") == "on";
        if (folder.find("://") != std::string::npos) {
            g_autoptr(GUri) location = g_uri_parse(folder.c_str(), G_URI_FLAGS_NONE, nullptr);
            if (!location || folder.rfind("davs://", 0) != 0 || !g_uri_get_host(location) ||
                g_uri_get_userinfo(location) || g_uri_get_query(location) || g_uri_get_fragment(location))
                return page_shell("Sync", topbar(false) + notice_box("Use a folder or davs://host/path without credentials.") +
                                  "<a href='kite://sync'>Back to sync</a>", "content-page", false);
        }
        for (auto name : {"bookmarks", "pins", "history"})
            set_sync_category(name, query_param(query, name) == "1");
        settings_set_sync_folder(folder.c_str());
        settings_set_sync_on_startup(on_startup);
        settings_set_sync_settings(include_settings);
        save_settings();
        notice = notice_box(html_escape(kite_tr("Sync settings saved.")));
    } else if (path == "/choose") {
        GtkWidget *dialog = gtk_file_chooser_dialog_new(
            kite_tr("Choose a sync folder"), browser().main_window ? GTK_WINDOW(browser().main_window) : nullptr,
            GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, kite_tr("Cancel"), GTK_RESPONSE_CANCEL,
            kite_tr("Use folder"), GTK_RESPONSE_ACCEPT, nullptr);
        const gchar *current = settings_sync_folder();
        if (current && *current)
            gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), current);
        else
            gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), g_get_home_dir());
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
            gchar *folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
            if (folder) {
                settings_set_sync_folder(folder);
                save_settings();
                g_free(folder);
            }
        }
        gtk_widget_destroy(dialog);
        return sync_redirect_page();
    } else if (path == "/now" || path == "/encrypt" || path == "/decrypt") {
        const gchar *folder = settings_sync_folder();
        if (!folder || !*folder) {
            notice = notice_box(html_escape(kite_tr("Choose a sync folder first.")));
        } else {
            SyncResult result;
            std::string error;
            int change = path == "/encrypt" ? 1 : path == "/decrypt" ? -1 : 0;
            if (interactive_sync(&result, error, change)) {
                refresh_bookmark_bars();
                notice = notice_box(html_escape(kite_tr("Synced with")) + " <code>" + html_escape(folder) + "</code>: " +
                                    std::to_string(result.bookmarks_added) + " bookmark(s), " +
                                    std::to_string(result.pins_added) + " pin(s), " +
                                    std::to_string(result.history_added) + " history entr" +
                                    (result.history_added == 1 ? "y" : "ies") +
                                    (result.settings_applied ? ", settings applied" : "") + ".");
            } else {
                notice = notice_box(html_escape(kite_tr("Sync failed")) +
                                    (error.empty() ? "." : ": " + html_escape(error)));
            }
        }
    } else if (path == "/export") {
        const gchar *folder = settings_sync_folder();
        if (!folder || !*folder) {
            notice = notice_box(html_escape(kite_tr("Choose a sync folder first.")));
        } else {
            gchar *path_out = g_build_filename(folder, sync_file_name(), nullptr);
            std::string error;
            if (interactive_sync(nullptr, error)) {
                notice = notice_box(html_escape(kite_tr("Exported current profile data to")) + " <code>" +
                                    html_escape(path_out) + "</code>.");
            } else {
                notice = notice_box(html_escape(kite_tr("Export failed")) +
                                    (error.empty() ? "." : ": " + html_escape(error)));
            }
            g_free(path_out);
        }
    }

    std::string folder = settings_sync_folder() ? settings_sync_folder() : "";
    std::string body = topbar(false);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
            html_escape(kite_tr("Sync")) + "</h1>"
            "<div class=\"page-actions\">"
            "<a class=\"btn\" href=\"kite://sync/choose\">" + html_escape(kite_tr("Choose folder")) + "</a>"
            "<a class=\"btn primary\" href=\"kite://sync/now\">" + html_escape(kite_tr("Sync now")) + "</a>"
            "<a class=\"btn\" href=\"kite://sync/export\">" + html_escape(kite_tr("Export only")) + "</a>"
            "</div></div>" +
            notice;

    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("Shared folder")) + "</h2>"
            "<p>Kite writes <code>" +
            html_escape(sync_file_name()) +
            "</code> into a folder you control. Review conflicting titles and deletions before merging. Kite keeps newest history visits "
            "and the five-pin limit.</p><p>For WebDAV or Nextcloud, use an existing folder such as "
            "<code>davs://cloud.example/remote.php/dav/files/user/Kite</code>. GVfs prompts for credentials.</p>"
            "<form action=\"kite://sync/save\" method=\"get\">"
            "<div class=\"settings-form\">"
            "<input aria-label='Sync folder or WebDAV address' type=\"text\" name=\"folder\" value=\"" +
            html_escape(folder) +
            "\" placeholder=\"/path/to/shared/folder\" autocomplete=\"off\">"
            "<button class=\"btn primary\" type=\"submit\">" + html_escape(kite_tr("Save")) + "</button></div>"
            "<fieldset><legend>Sync categories</legend>";
    for (auto name : {"bookmarks", "pins", "history"}) {
        body += "<label class='settings-check'><input type='checkbox' name='" + std::string(name) +
                "' value='1'" + (sync_category(name) ? " checked" : "") + "> " +
                html_escape(kite_tr(g_str_equal(name, "pins") ? "Pinned links" :
                                    g_str_equal(name, "history") ? "History" : "Bookmarks")) + "</label>";
    }
    body += "</fieldset>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"on_startup\" value=\"1\"" +
            std::string(settings_sync_on_startup() ? " checked" : "") +
            "> " + html_escape(kite_tr("Sync on startup")) + "</label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"sync_settings\" value=\"1\"" +
            std::string(settings_sync_settings() ? " checked" : "") +
            "> " + html_escape(kite_tr("Include selected settings")) + "</label>"
            "</form></section>";

    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("Passphrase encryption")) + "</h2>"
            "<p>" + html_escape(kite_tr("Kite asks for the passphrase each time, including on startup. Changes take effect during sync.")) + "</p>";
    if (sync_encryption_enabled())
        body += "<a class=\"btn\" href=\"kite://sync/decrypt\">" +
                html_escape(kite_tr("Turn off encryption and sync")) + "</a>";
    else
        body += "<a class=\"btn\" href=\"kite://sync/encrypt\">" +
                html_escape(kite_tr("Encrypt and sync")) + "</a>";
    body += "</section>";
    body += "<section class=\"settings-card\"><h2>" + html_escape(kite_tr("What syncs")) + "</h2>"
            "<p>" + html_escape(kite_tr("Bookmarks, pinned links, history, homepage, search engine, Google fallback, dark mode, restore-session, ad blocking, tracking-parameter stripping and clear-on-exit. Cookies, passwords and extensions stay local for now.")) + "</p></section>";

    body += "</main><footer class=\"page-footer\">"
            "<a href=\"kite://profiles\">" + html_escape(kite_tr("Profiles")) +
            "</a><a href=\"kite://bookmarks\">" + html_escape(kite_tr("Bookmarks")) + "</a>"
            "<span>" + html_escape(kite_tr("Kite Browser")) + "</span></footer>";
    return page_shell(kite_tr("Sync"), body, "content-page", false);
}

static std::string format_site_bytes(guint64 bytes) {
    if (bytes == 0)
        return "0 B";
    g_autofree gchar *formatted = g_format_size(bytes);
    return formatted ? formatted : "0 B";
}

static std::string sites_page(bool incognito, const std::string &path, const gchar *query) {
    if (incognito) {
        return page_shell(
            kite_tr("Site data & privacy"),
            topbar(true) +
                "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                html_escape(kite_tr("Site data & privacy")) + "</h1></div>"
                "<div class=\"empty-state\">" +
                html_escape(kite_tr("Site data and permissions are not stored or managed in incognito tabs.")) +
                "</div></main>",
            "content-page incognito-page", true);
    }

    std::string notice;
    if (path == "/permission") {
        std::string type = query_param(query, "type");
        std::string origin = query_param(query, "origin");
        std::string decision = query_param(query, "decision");
        if (!type.empty() && !origin.empty()) {
            if (decision == "reset")
                settings_clear_permission_decision(type.c_str(), origin.c_str());
            else if (decision == "allow")
                remember_permission_decision_ex(type.c_str(), origin.c_str(), TRUE, false);
            else if (decision == "deny")
                remember_permission_decision_ex(type.c_str(), origin.c_str(), FALSE, false);
            save_settings();
            notice = notice_box(html_escape((decision == "reset" ? "Reset " : "Updated ") + type +
                                            " permission for ") +
                                "<strong>" + html_escape(origin) + "</strong>.");
        }
    } else if (path == "/toggle-keep") {
        std::string host = normalize_host_input(query_param(query, "host"));
        bool keep = query_param(query, "keep") == "1";
        if (!host.empty()) {
            settings_set_clear_exception_host(host, keep);
            save_settings();
            notice = notice_box(
                keep ? (html_escape(kite_tr("Whitelisted")) + " <strong>" + html_escape(host) + "</strong> — " +
                        html_escape(kite_tr("its cookies and storage will be preserved on exit.")))
                     : (html_escape(kite_tr("Removed clear-on-exit exception for")) + " <strong>" +
                        html_escape(host) + "</strong>."));
        }
    } else if (path == "/clear") {
        SiteClearOptions opts;
        opts.host = query_param(query, "host");
        opts.range = site_clear_range_from_string(query_param(query, "range"));
        bool clear_all = query_param(query, "all") == "1";
        opts.cookies = clear_all || query_param(query, "cookies") == "1";
        opts.storage = clear_all || query_param(query, "storage") == "1";
        opts.permissions = clear_all || query_param(query, "permissions") == "1";
        opts.zoom = clear_all || query_param(query, "zoom") == "1";
        opts.content_exceptions = clear_all || query_param(query, "exceptions") == "1";

        if (!opts.cookies && !opts.storage && !opts.permissions && !opts.zoom && !opts.content_exceptions) {
            notice = notice_box(html_escape(kite_tr("Select at least one category to clear.")));
        } else {
            SiteClearResult res = site_data_clear(opts);
            if (!res.ok) {
                notice = notice_box(html_escape(kite_tr("Could not clear all site data:")) + " " +
                                    html_escape(res.error.empty() ? kite_tr("unknown error") : res.error));
            } else if (!res.summary.empty()) {
                notice = notice_box(html_escape(res.summary));
            } else if (!opts.host.empty()) {
                notice = notice_box(html_escape(kite_tr("Cleared site data for")) + " <strong>" +
                                    html_escape(opts.host) + "</strong>.");
            } else {
                notice = notice_box(html_escape(kite_tr("Selected site data cleared.")));
            }
        }
    }

    std::vector<SiteDataEntry> entries = site_data_collect();
    std::string body = topbar(false);
    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
            html_escape(kite_tr("Site data & privacy")) +
            "<span class=\"count\">" + std::to_string(entries.size()) + " " +
            html_escape(entries.size() == 1 ? kite_tr("site") : kite_tr("sites")) + "</span></h1></div>" +
            notice;

    body += "<section class=\"settings-card\" id=\"clear-site-data\"><h2>" +
            html_escape(kite_tr("Clear site data")) + "</h2><p>" +
            html_escape(kite_tr("Time range applies to cookies, storage, and cache. Selected permissions, zoom levels, and content exceptions are cleared in full.")) +
            "</p><form id=\"site-clear-form\" action=\"kite://sites/clear\" method=\"get\">"
            "<div class=\"settings-form\">"
            "<select id=\"clear-range\" name=\"range\" aria-label=\"" +
            html_escape(kite_tr("Time range")) + "\">"
            "<option value=\"hour\">" + html_escape(kite_tr("Last hour")) + "</option>"
            "<option value=\"day\">" + html_escape(kite_tr("Last 24 hours")) + "</option>"
            "<option value=\"week\">" + html_escape(kite_tr("Last 7 days")) + "</option>"
            "<option value=\"month\">" + html_escape(kite_tr("Last 4 weeks")) + "</option>"
            "<option value=\"all\" selected>" + html_escape(kite_tr("All time")) + "</option>"
            "</select>"
            "<button class=\"btn danger\" id=\"clear-selected-btn\" type=\"submit\">" +
            html_escape(kite_tr("Clear selected data")) + "</button></div>"
            "<div class=\"site-checks\">"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"cookies\" value=\"1\" checked><span>" +
            html_escape(kite_tr("Cookies")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"storage\" value=\"1\" checked><span>" +
            html_escape(kite_tr("Storage & Cache")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"permissions\" value=\"1\"><span>" +
            html_escape(kite_tr("Permissions")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"zoom\" value=\"1\"><span>" +
            html_escape(kite_tr("Zoom levels")) + "</span></label>"
            "<label class=\"settings-check\"><input type=\"checkbox\" name=\"exceptions\" value=\"1\"><span>" +
            html_escape(kite_tr("Content exceptions")) + "</span></label>"
            "</div>"
            "<p class=\"ext-meta\" id=\"clear-summary-preview\" style=\"margin-top:8px\">" +
            html_escape(kite_tr("Will clear: Cookies, Storage & Cache across all sites (All time).")) +
            "</p></form></section>";

    if (entries.empty()) {
        body += "<div class=\"empty-state\">" +
                html_escape(kite_tr("No stored cookies, site storage, permissions, zoom levels, or exceptions yet.")) +
                "</div>";
    } else {
        body += "<div class=\"collection-tools\"><input id=\"site-filter\" type=\"search\" placeholder=\"" +
                html_escape(kite_tr("Filter sites by host or setting…")) +
                "\" autocomplete=\"off\"><output id=\"site-filter-count\">" +
                std::to_string(entries.size()) + " " +
                html_escape(entries.size() == 1 ? kite_tr("site") : kite_tr("sites")) +
                "</output></div>";
        body += "<section class=\"site-list\" id=\"site-list\">";
        for (const auto &entry : entries) {
            body += "<article class=\"settings-card site-card\" data-host=\"" + html_escape(entry.host) + "\">"
                    "<div class=\"site-head\"><div><strong class=\"site-host\">" + html_escape(entry.host) +
                    "</strong>";
            if (!entry.origins.empty()) {
                body += "<div class=\"site-origins\">";
                for (size_t i = 0; i < entry.origins.size(); ++i) {
                    if (i > 0)
                        body += " · ";
                    body += html_escape(entry.origins[i]);
                }
                body += "</div>";
            }
            body += "</div><div style=\"display:flex;gap:8px;align-items:center;flex-wrap:wrap\">"
                    "<a class=\"btn\" href=\"kite://sites/toggle-keep?host=" + escape_query_value(entry.host) +
                    "&keep=" + std::string(entry.keep_on_exit ? "0" : "1") + "\">" +
                    html_escape(entry.keep_on_exit ? kite_tr("Kept on exit ✓") : kite_tr("Keep on exit")) + "</a>"
                    "<form class=\"site-clear-one\" action=\"kite://sites/clear\" method=\"get\">"
                    "<input type=\"hidden\" name=\"host\" value=\"" + html_escape(entry.host) + "\">"
                    "<input type=\"hidden\" name=\"all\" value=\"1\">"
                    "<button class=\"btn danger clear-site-btn\" type=\"submit\">" +
                    html_escape(kite_tr("Clear site")) + "</button></form></div></div>";

            body += "<div class=\"site-meta-grid\">";

            // Cookies
            body += "<div><div class=\"site-metric-label\">" + html_escape(kite_tr("Cookies")) +
                    "</div><div class=\"site-metric-val\">";
            if (entry.cookie_count > 0) {
                body += std::to_string(entry.cookie_count) + " " +
                        html_escape(entry.cookie_count == 1 ? kite_tr("cookie") : kite_tr("cookies"));
                if (entry.cookie_bytes > 0)
                    body += " (" + html_escape(format_site_bytes(entry.cookie_bytes)) + ")";
            } else if (entry.has_webkit_cookies) {
                body += html_escape(kite_tr("Cookies stored"));
                if (entry.cookie_bytes > 0)
                    body += " (" + html_escape(format_site_bytes(entry.cookie_bytes)) + ")";
            } else {
                body += html_escape(kite_tr("None"));
            }
            body += "</div></div>";

            // Storage & Cache
            body += "<div><div class=\"site-metric-label\">" + html_escape(kite_tr("Storage & Cache")) +
                    "</div><div class=\"site-metric-val\">";
            if (entry.storage_bytes > 0 || !entry.data_types.empty()) {
                body += html_escape(format_site_bytes(entry.storage_bytes));
                if (!entry.data_types.empty()) {
                    body += "<div class=\"site-pills\">";
                    for (const auto &dt : entry.data_types)
                        body += "<span class=\"site-pill\">" + html_escape(dt) + "</span>";
                    body += "</div>";
                }
            } else {
                body += html_escape(kite_tr("None"));
            }
            body += "</div></div>";

            // Permissions
            body += "<div><div class=\"site-metric-label\">" + html_escape(kite_tr("Permissions")) +
                    "</div><div class=\"site-metric-val\">";
            if (entry.permissions.empty()) {
                body += html_escape(kite_tr("None"));
            } else {
                body += "<div class=\"site-pills\">";
                for (const auto &perm : entry.permissions) {
                    std::string q_perm = "type=" + escape_query_value(perm.type) +
                                         "&origin=" + escape_query_value(perm.origin);
                    body += "<span class=\"site-pill\">" + html_escape(perm.type) + ": " +
                            html_escape(perm.allow ? kite_tr("allow") : kite_tr("deny")) +
                            (perm.session_only ? " (session)" : "") + " · "
                            "<a href=\"kite://sites/permission?" + q_perm + "&decision=" +
                            std::string(perm.allow ? "deny" : "allow") + "\">" +
                            html_escape(perm.allow ? kite_tr("block") : kite_tr("allow")) + "</a> · "
                            "<a href=\"kite://sites/permission?" + q_perm + "&decision=reset\">" +
                            html_escape(kite_tr("reset")) + "</a></span>";
                }
                body += "</div>";
            }
            body += "</div></div>";

            // Zoom level
            body += "<div><div class=\"site-metric-label\">" + html_escape(kite_tr("Zoom level")) +
                    "</div><div class=\"site-metric-val\">";
            if (entry.zoom_entries.empty()) {
                body += html_escape(kite_tr("Default (100%)"));
            } else {
                body += "<div class=\"site-pills\">";
                for (const auto &[z_origin, level] : entry.zoom_entries) {
                    int pct = static_cast<int>(std::lround(level * 100.0));
                    body += "<span class=\"site-pill\" title=\"" + html_escape(z_origin) + "\">" +
                            std::to_string(pct) + "%</span>";
                }
                body += "</div>";
            }
            body += "</div></div>";

            // Content exceptions
            body += "<div><div class=\"site-metric-label\">" + html_escape(kite_tr("Content exceptions")) +
                    "</div><div class=\"site-metric-val\">";
            std::vector<std::string> ex_labels;
            if (entry.adblock_disabled)
                ex_labels.push_back(kite_tr("Adblock off"));
            if (entry.dark_mode_disabled)
                ex_labels.push_back(kite_tr("Dark mode off"));
            if (entry.http_allowed)
                ex_labels.push_back(kite_tr("HTTP allowed"));
            if (entry.js_disabled)
                ex_labels.push_back(kite_tr("JavaScript off"));
            if (entry.images_disabled)
                ex_labels.push_back(kite_tr("Images off"));
            if (entry.keep_on_exit)
                ex_labels.push_back(kite_tr("Preserved on exit"));
            if (ex_labels.empty()) {
                body += html_escape(kite_tr("None"));
            } else {
                body += "<div class=\"site-pills\">";
                for (const auto &lbl : ex_labels)
                    body += "<span class=\"site-pill warn\">" + html_escape(lbl) + "</span>";
                body += "</div>";
            }
            body += "</div></div>";

            body += "</div></article>";
        }
        body += "</section>";
        body += R"JS(<script>
(() => {
  const input = document.getElementById('site-filter');
  const out = document.getElementById('site-filter-count');
  const cards = Array.from(document.querySelectorAll('.site-card'));
  if (!input || !out) return;
  input.addEventListener('input', () => {
    const q = input.value.trim().toLowerCase();
    let shown = 0;
    for (const card of cards) {
      const match = !q || card.textContent.toLowerCase().includes(q);
      card.hidden = !match;
      if (match) shown++;
    }
    out.textContent = shown + (shown === 1 ? ' site' : ' sites');
  });
})();
</script>)JS";
    }

    body += R"JS(<script>
(() => {
  const form = document.getElementById('site-clear-form');
  const range = document.getElementById('clear-range');
  const preview = document.getElementById('clear-summary-preview');
  if (!form || !range || !preview) return;
  const update = () => {
    const selected = Array.from(form.querySelectorAll('input[type="checkbox"]:checked'))
      .map(cb => (cb.parentElement ? cb.parentElement.textContent.trim() : cb.name));
    const rText = range.options[range.selectedIndex] ? range.options[range.selectedIndex].text : 'All time';
    preview.textContent = selected.length
      ? ('Will clear: ' + selected.join(', ') + ' across all sites (' + rText + ').')
      : 'Select at least one category to clear.';
  };
  form.addEventListener('change', update);
  update();
})();
</script>)JS";

    body += "</main><footer class=\"page-footer\">"
            "<a href=\"kite://settings\">" + html_escape(kite_tr("Settings")) + "</a>"
            "<a href=\"kite://history\">" + html_escape(kite_tr("History")) + "</a>"
            "<span>" + html_escape(kite_tr("Kite Browser")) + "</span></footer>";
    return page_shell(kite_tr("Site data & privacy"), body, "content-page", false);
}

static std::string ai_page(WebKitWebView *web_view, bool incognito, const gchar *query) {
    bool sidebar = query_param(query, "sidebar") == "1";
    std::string token = ai_chat_register_view(web_view);
    std::string provider = settings_ai_provider() ? settings_ai_provider() : KITE_DEFAULT_AI_PROVIDER;
    AiProviderPreset preset = ai_provider_preset(provider);
    std::string model = settings_ai_model() ? settings_ai_model() : preset.default_model;
    std::string endpoint = settings_ai_endpoint() ? settings_ai_endpoint() : preset.default_endpoint;
    std::string cur_persona = settings_ai_persona() ? settings_ai_persona() : KITE_DEFAULT_AI_PERSONA;
    std::string cur_font_size = settings_ai_font_size() ? settings_ai_font_size() : KITE_DEFAULT_AI_FONT_SIZE;
    bool has_key = (settings_ai_api_key() && *settings_ai_api_key()) ||
                   (provider == "groq" && g_getenv("GROQ_API_KEY") && *g_getenv("GROQ_API_KEY"));
    bool missing_key = preset.requires_api_key && !has_key;

    std::string persona_options;
    std::string persona_map_js = "{";
    bool first_persona = true;
    for (const auto &p : ai_persona_presets()) {
        persona_options += "<option value=\"" + std::string(p.id) + "\"" +
                           (cur_persona == p.id ? " selected" : "") + ">" + html_escape(p.label) + "</option>";
        if (!first_persona)
            persona_map_js += ",";
        first_persona = false;
        persona_map_js += "\"" + std::string(p.id) + "\":\"" + html_escape(p.system_prompt) + "\"";
    }
    persona_map_js += "}";

    std::string body;
    if (!sidebar)
        body += topbar(incognito);

    body += "<main id=\"main-content\" tabindex=\"-1\" class=\"ai-shell\">";
    body += "<div class=\"ai-bar\"><div class=\"ai-bar-left\">";
    if (sidebar)
        body += std::string(KITE_MARK_SVG);
    body += "<span class=\"ai-title\">" + html_escape(kite_tr("Kite AI")) + "</span>"
            "<span class=\"ai-pill\" id=\"ai-model-pill\" title=\"" +
            html_escape(std::string(preset.label) + " — " + endpoint) + "\">" + html_escape(preset.id) + " · " +
            html_escape(model) + "</span></div><div class=\"ai-bar-actions\">"
            "<select class=\"ai-select\" id=\"ai-persona\" title=\"" + html_escape(kite_tr("AI persona")) + "\">" +
            persona_options +
            "</select>"
            "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-font-btn\" title=\"" +
            html_escape(kite_tr("Cycle message text size")) + "\">A</button>";
    if (!incognito)
        body += "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-history-btn\" title=\"" +
                html_escape(kite_tr("Saved chats")) + "\">" + html_escape(kite_tr("History")) + "</button>";
    body += "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-clear\">" + html_escape(kite_tr("New")) + "</button>";
    if (sidebar) {
        body += "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-expand\" title=\"" +
                html_escape(kite_tr("Open in full tab")) + "\">" + html_escape(kite_tr("Tab")) + "</button>"
                "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-settings-btn\" title=\"" +
                html_escape(kite_tr("AI settings")) + "\">" + html_escape(kite_tr("Settings")) + "</button>"
                "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-close-sidebar\" title=\"" +
                html_escape(kite_tr("Close sidebar")) + "\">×</button>";
    } else {
        body += "<a class=\"btn ai-btn-sm\" href=\"kite://settings\">" + html_escape(kite_tr("Settings")) + "</a>";
    }
    body += "</div></div>";

    if (!incognito) {
        body += "<div class=\"ai-history-drawer\" id=\"ai-history-drawer\" hidden>"
                "<div class=\"ai-history-head\"><span>" + html_escape(kite_tr("Saved conversations")) + "</span>"
                "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-history-close\">" +
                html_escape(kite_tr("Close")) + "</button></div>"
                "<input id='chat-search' type='search' aria-label='Search saved conversations' placeholder='Search titles and messages'>"
                "<div class=\"ai-history-list\" id=\"ai-history-list\"></div></div>";
    }

    body += "<div class=\"ai-messages\" id=\"ai-messages\" role='log' aria-label='Chat messages' >"
            "<div class=\"ai-empty\" id=\"ai-empty\">"
            "<h2>" + html_escape(kite_tr("Ask Kite AI")) + "</h2>"
            "<p>" +
            (missing_key
                 ? ("Selected provider <strong>" + html_escape(preset.label) +
                    "</strong> needs a free API key" +
                    (provider == "groq" ? " from <code>console.groq.com</code>" : "") +
                    ". Add it in Settings (or switch to local Ollama).")
                 : (provider == "ollama"
                        ? ("Running locally via <strong>Ollama</strong> (<code>" + html_escape(model) +
                           "</code>). 100% free &amp; private — make sure <code>ollama serve</code> is running.")
                        : ("Connected to <strong>" + html_escape(preset.label) + "</strong> using <code>" +
                           html_escape(model) + "</code>."))) +
            "</p>"
            "<div class=\"ai-chips\">"
            "<button type=\"button\" class=\"ai-chip\" data-action=\"summarize\">" +
            html_escape(kite_tr("Summarize current page")) + "</button>"
            "<button type=\"button\" class=\"ai-chip\" data-action=\"ask-page\">" +
            html_escape(kite_tr("Ask about current page")) + "</button>"
            "<button type=\"button\" class=\"ai-chip\" data-prompt=\"Explain how HTTPS works in 5 bullet points.\">" +
            html_escape(kite_tr("Explain a topic")) + "</button>"
            "</div></div></div>";

    body += "<div class=\"ai-context-bar\" id=\"ai-context-bar\" hidden>"
            "<span class=\"ai-context-info\" id=\"ai-context-info\"></span>"
            "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-context-clear\">" +
            html_escape(kite_tr("Remove")) + "</button>"
            "</div>";

    body += R"HTML(
<dialog id="context-preview" aria-labelledby="preview-title" style="max-width:90%;color:inherit;background:var(--bg)">
  <h2 id="preview-title">Review page context</h2>
  <p id="preview-provider"></p>
  <pre tabindex="0" style="max-height:45vh;overflow:auto;white-space:pre-wrap;overflow-wrap:anywhere"></pre>
  <button class="btn" id="preview-cancel" autofocus>Cancel</button>
  <button class="btn primary" id="preview-send">Send with context</button>
</dialog>
<div class="ai-composer-wrap">
  <div class="ai-page-actions" style="flex-wrap:wrap">
    <select aria-label="Prompt templates" id="templates" class="btn ai-btn-sm">
      <option value="">Templates</option>
      <option>Explain this step by step with an example.</option>
      <option>Compare the alternatives and list trade-offs.</option>
      <option>Extract the main claims and supporting evidence.</option>
      <option>Review this code for bugs and suggest tests.</option>
    </select>
    <button class="btn ai-btn-sm" type="button" id="discover">Find models</button>
    <select hidden class="btn ai-btn-sm" id="model-choice" aria-label="Available models"></select>
    <button class="btn ai-btn-sm" type="button" id="export-chat">Export chat</button>
    <span role="status" id="ai-status"></span>
  </div>
)HTML"
            "<div class=\"ai-page-actions\">"
            "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-summarize-btn\">" +
            html_escape(kite_tr("Summarize page")) + "</button>"
            "<button type=\"button\" class=\"btn ai-btn-sm\" id=\"ai-attach-page-btn\">" +
            html_escape(kite_tr("Ask about page")) + "</button>"
            "</div>"
            "<form class=\"ai-composer\" id=\"ai-form\">"
            "<textarea aria-label='Message Kite AI' id=\"ai-input\" rows=\"1\" placeholder=\"" +
            html_escape(kite_tr("Message Kite AI… (Enter to send, Shift+Enter for newline)")) + "\"></textarea>"
            "<button type=\"submit\" class=\"btn primary ai-btn-sm\" id=\"ai-send\">" +
            html_escape(kite_tr("Send")) + "</button>"
            "</form></div></main>";

    body += "<script>(function(){\n"
            "const TOKEN = \"" +
            html_escape(token) +
            "\";\n"
            "const PROVIDER_ID = \"" +
            html_escape(preset.id) +
            "\";\n"
            "const PERSONA_PROMPTS = " +
            persona_map_js +
            ";\n"
            "const INITIAL_FONT_SIZE = \"" +
            html_escape(cur_font_size) +
            "\";\n"
            "const IS_INCOGNITO = " +
            std::string(incognito ? "true" : "false") +
            ";\n"
            "const IS_SIDEBAR = " +
            std::string(sidebar ? "true" : "false") +
            ";\n";
    body += R"JS(
const messagesEl = document.getElementById('ai-messages');
const emptyEl = document.getElementById('ai-empty');
const formEl = document.getElementById('ai-form');
const inputEl = document.getElementById('ai-input');
const sendBtn = document.getElementById('ai-send');
const clearBtn = document.getElementById('ai-clear');
const personaEl = document.getElementById('ai-persona');
const fontBtn = document.getElementById('ai-font-btn');
const historyBtn = document.getElementById('ai-history-btn');
const historyDrawer = document.getElementById('ai-history-drawer');
const historyListEl = document.getElementById('ai-history-list');
const historyCloseBtn = document.getElementById('ai-history-close');
const summarizeBtn = document.getElementById('ai-summarize-btn');
const attachPageBtn = document.getElementById('ai-attach-page-btn');
const ctxBar = document.getElementById('ai-context-bar');
const ctxInfo = document.getElementById('ai-context-info');
const ctxClearBtn = document.getElementById('ai-context-clear');
const modelPillEl = document.getElementById('ai-model-pill');
const expandBtn = document.getElementById('ai-expand');
const settingsBtn = document.getElementById('ai-settings-btn');
const closeSidebarBtn = document.getElementById('ai-close-sidebar');

let history = [];
let currentChatId = '';
let attachedContext = null;
let streaming = false;
let currentRequestId = null;
let currentAssistantBubble = null;
let currentAssistantRaw = '';
let lastUserPrompt = '';
let reqCounter = 0;
let renderFrameId = 0;
let fontSize = INITIAL_FONT_SIZE || 'medium';

function applyFontSize(size) {
  fontSize = size;
  document.body.setAttribute('data-font-size', size);
  if (fontBtn) fontBtn.textContent = size === 'small' ? 'A-' : (size === 'large' ? 'A+' : 'A');
}
applyFontSize(fontSize);

window.__kiteAiSetAccent = function (p) {
  if (!p) return;
  let tag = document.getElementById('kite-dynamic-accent');
  if (!tag) {
    tag = document.createElement('style');
    tag.id = 'kite-dynamic-accent';
    document.head.appendChild(tag);
  }
  tag.textContent = ':root{--accent:' + p.light + ';--accent-strong:' + p.lightStrong +
    ';--accent-soft:' + p.lightSoft + ';--glow:' + p.lightGlow +
    ';}html[data-theme="dark"]{--accent:' + p.dark + ';--accent-strong:' + p.darkStrong +
    ';--accent-soft:' + p.darkSoft + ';--glow:' + p.darkGlow + ';}';
};

function flushAssistantRender() {
  if (renderFrameId) {
    cancelAnimationFrame(renderFrameId);
    renderFrameId = 0;
  }
  if (currentAssistantBubble) {
    currentAssistantBubble.innerHTML = renderMarkdown(currentAssistantRaw);
    scrollToBottom();
  }
}

function scheduleAssistantRender() {
  if (renderFrameId) return;
  renderFrameId = requestAnimationFrame(() => {
    renderFrameId = 0;
    if (currentAssistantBubble) {
      currentAssistantBubble.innerHTML = renderMarkdown(currentAssistantRaw);
      scrollToBottom();
    }
  });
}

function postNative(payload) {
  if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.kiteAi) {
    window.webkit.messageHandlers.kiteAi.postMessage(Object.assign({ token: TOKEN }, payload));
    return true;
  }
  return false;
}

window.__kiteAiSetTheme = function (dark) {
  if (dark) document.documentElement.setAttribute('data-theme', 'dark');
  else document.documentElement.removeAttribute('data-theme');
};

function escapeHtml(str) {
  return String(str)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;');
}

function renderInlineMarkdown(escaped) {
  let s = escaped;
  s = s.replace(/`([^`\n]+)`/g, '<code>$1</code>');
  s = s.replace(/\*\*([^*\n]+)\*\*/g, '<strong>$1</strong>');
  s = s.replace(/(^|[\s(])\*([^*\n]+)\*(?=[\s).,!?:;]|$)/g, '$1<em>$2</em>');
  return s;
}

function renderMarkdown(raw) {
  if (!raw) return '';
  const parts = [];
  const fenceRe = /```([a-zA-Z0-9_+-]*)\n?([\s\S]*?)```/g;
  let last = 0;
  let match;
  while ((match = fenceRe.exec(raw)) !== null) {
    if (match.index > last) {
      parts.push({ type: 'text', value: raw.slice(last, match.index) });
    }
    parts.push({ type: 'code', lang: match[1] || 'code', value: match[2] });
    last = fenceRe.lastIndex;
  }
  if (last < raw.length) {
    parts.push({ type: 'text', value: raw.slice(last) });
  }

  return parts.map(part => {
    if (part.type === 'code') {
      const codeHtml = escapeHtml(part.value.replace(/\n$/, ''));
      return '<div class="ai-code-wrap"><div class="ai-code-head"><span>' +
        escapeHtml(part.lang) +
        '</span><button type="button" class="ai-code-copy">Copy</button></div><pre><code>' +
        codeHtml + '</code></pre></div>';
    }
    const lines = part.value.split('\n');
    let html = '';
    let inUl = false;
    let inOl = false;
    const closeLists = () => {
      if (inUl) { html += '</ul>'; inUl = false; }
      if (inOl) { html += '</ol>'; inOl = false; }
    };
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i];
      const heading = line.match(/^(#{1,3})\s+(.+)$/);
      const ul = line.match(/^\s*[-*]\s+(.+)$/);
      const ol = line.match(/^\s*\d+\.\s+(.+)$/);
      if (heading) {
        closeLists();
        const lvl = heading[1].length;
        html += '<h' + lvl + '>' + renderInlineMarkdown(escapeHtml(heading[2])) + '</h' + lvl + '>';
      } else if (ul) {
        if (inOl) { html += '</ol>'; inOl = false; }
        if (!inUl) { html += '<ul>'; inUl = true; }
        html += '<li>' + renderInlineMarkdown(escapeHtml(ul[1])) + '</li>';
      } else if (ol) {
        if (inUl) { html += '</ul>'; inUl = false; }
        if (!inOl) { html += '<ol>'; inOl = true; }
        html += '<li>' + renderInlineMarkdown(escapeHtml(ol[1])) + '</li>';
      } else if (line.trim() === '') {
        closeLists();
      } else {
        closeLists();
        html += '<p>' + renderInlineMarkdown(escapeHtml(line)) + '</p>';
      }
    }
    closeLists();
    return html;
  }).join('');
}

messagesEl.addEventListener('click', function (e) {
  const copyBtn = e.target.closest('.ai-code-copy');
  if (copyBtn) {
    const code = copyBtn.closest('.ai-code-wrap').querySelector('pre code');
    if (code && navigator.clipboard) {
      navigator.clipboard.writeText(code.textContent).then(() => {
        copyBtn.textContent = 'Copied';
        setTimeout(() => { copyBtn.textContent = 'Copy'; }, 1400);
      }).catch(() => {});
    }
    return;
  }
  const chip = e.target.closest('.ai-chip');
  if (chip) {
    const act = chip.getAttribute('data-action');
    const prompt = chip.getAttribute('data-prompt');
    if (act === 'summarize') requestPageContext(true);
    else if (act === 'ask-page') requestPageContext(false);
    else if (prompt) sendMessage(prompt);
  }
});

function scrollToBottom() {
  messagesEl.scrollTop = messagesEl.scrollHeight;
}

function setStreaming(active) {
  streaming = active;
  sendBtn.textContent = active ? 'Stop' : 'Send';
  sendBtn.classList.toggle('danger', active);
  sendBtn.classList.toggle('primary', !active);
}

function hideEmpty() {
  if (emptyEl) emptyEl.style.display = 'none';
}

function appendMessageEl(role, label, content, isMarkdown) {
  hideEmpty();
  const wrap = document.createElement('div');
  wrap.className = 'ai-msg ' + role;
  const roleEl = document.createElement('div');
  roleEl.className = 'ai-msg-role';
  roleEl.textContent = label;
  const bubble = document.createElement('div');
  bubble.className = 'ai-bubble';
  if (isMarkdown) bubble.innerHTML = renderMarkdown(content);
  else bubble.textContent = content;
  wrap.appendChild(roleEl);
  wrap.appendChild(bubble);
  messagesEl.appendChild(wrap);
  scrollToBottom();
  return bubble;
}

function appendError(message, canRetry, models) {
  hideEmpty();
  const wrap = document.createElement('div');
  wrap.className = 'ai-msg error';
  const roleEl = document.createElement('div');
  roleEl.className = 'ai-msg-role';
  roleEl.textContent = 'Error';
  const bubble = document.createElement('div');
  bubble.className = 'ai-bubble';
  bubble.innerHTML = renderMarkdown(message);

  if (Array.isArray(models) && models.length > 0) {
    const modelsHint = document.createElement('p');
    modelsHint.className = 'ai-hint';
    modelsHint.style.marginTop = '8px';
    modelsHint.textContent = 'Available models on this endpoint (click to switch & retry):';
    bubble.appendChild(modelsHint);

    const modelActions = document.createElement('div');
    modelActions.className = 'ai-error-actions';
    models.forEach(modelId => {
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'btn ai-btn-sm';
      btn.textContent = modelId;
      btn.addEventListener('click', () => {
        postNative({ action: 'set_model', model: modelId });
        if (modelPillEl) modelPillEl.textContent = PROVIDER_ID + ' · ' + modelId;
        wrap.remove();
        if (lastUserPrompt) sendMessage(lastUserPrompt, true);
      });
      modelActions.appendChild(btn);
    });
    bubble.appendChild(modelActions);
  }

  const actions = document.createElement('div');
  actions.className = 'ai-error-actions';
  const openSettings = document.createElement('button');
  openSettings.type = 'button';
  openSettings.className = 'btn ai-btn-sm';
  openSettings.textContent = 'Open AI Settings';
  openSettings.addEventListener('click', () => {
    if (IS_SIDEBAR) postNative({ action: 'open_settings' });
    else window.location.href = 'kite://settings';
  });
  actions.appendChild(openSettings);

  if (canRetry && lastUserPrompt) {
    const retry = document.createElement('button');
    retry.type = 'button';
    retry.className = 'btn primary ai-btn-sm';
    retry.textContent = 'Retry';
    retry.addEventListener('click', () => {
      wrap.remove();
      sendMessage(lastUserPrompt, true);
    });
    actions.appendChild(retry);
  }
  bubble.appendChild(actions);
  wrap.appendChild(roleEl);
  wrap.appendChild(bubble);
  messagesEl.appendChild(wrap);
  scrollToBottom();
}

function updateContextBar() {
  if (!attachedContext) {
    ctxBar.hidden = true;
    ctxInfo.textContent = '';
    return;
  }
  if (attachedContext.selection && !attachedContext.text) {
    ctxInfo.textContent = 'Selected text · ' + attachedContext.selection.length.toLocaleString() + ' chars';
    ctxBar.hidden = false;
    return;
  }
  const count = (attachedContext.text || '').length;
  const selNote = attachedContext.selection ? ' (includes selection)' : '';
  ctxInfo.textContent = 'Page context: ' + attachedContext.title + ' · ' + count.toLocaleString() + ' chars' + selNote;
  ctxBar.hidden = false;
}

function buildPayloadMessages() {
  const personaKey = personaEl ? personaEl.value : 'concise';
  const sysPrompt = PERSONA_PROMPTS[personaKey] || 'You are Kite AI, a concise and helpful assistant built into Kite Browser.';
  const msgs = [
    { role: 'system', content: sysPrompt }
  ];
  if (attachedContext) {
    let ctxMsg = 'Current browser page context:\nTitle: ' + attachedContext.title + '\nURL: ' + attachedContext.url + '\n';
    if (attachedContext.selection) {
      ctxMsg += '\nSelected text:\n' + attachedContext.selection + '\n';
    }
    if (attachedContext.text) {
      ctxMsg += '\nPage text:\n' + attachedContext.text;
    }
    msgs.push({ role: 'system', content: ctxMsg });
  }
  for (const item of history.slice(-20)) {
    msgs.push({ role: item.role, content: item.content });
  }
  return msgs;
}

const preview = document.getElementById('context-preview');
const statusEl = document.getElementById('ai-status');
const modelsEl = document.getElementById('model-choice');
document.getElementById('templates').onchange = e => {
  if (!e.target.value) return;
  inputEl.value = e.target.value + '\n' + inputEl.value;
  e.target.selectedIndex = 0;
  autoResizeInput();
  inputEl.focus();
};
document.getElementById('discover').onclick = () => {
  statusEl.textContent = 'Looking for models…';
  modelsEl.hidden = true;
  postNative({action:'discover'});
};
modelsEl.onchange = () => {
  if (modelsEl.value) postNative({action:'set_model', model:modelsEl.value});
};
document.getElementById('export-chat').onclick = () => {
  if (!history.length) { statusEl.textContent = 'Start a conversation first.'; return; }
  postNative({action:'export_chat', content:JSON.stringify(history, null, 2)});
};
const searchEl = document.getElementById('chat-search');
if (searchEl) searchEl.oninput = () => postNative({action:'history_list', query:searchEl.value});
document.getElementById('preview-cancel').onclick = () => preview.close();
function sendMessage(text, isRetry, approvedContext) {
  const prompt = (text || '').trim();
  if (!prompt) return;
  if (attachedContext && approvedContext !== attachedContext) {
    const snapshot = attachedContext;
    preview.querySelector('pre').textContent = buildPayloadMessages()[1].content;
    document.getElementById('preview-provider').textContent = 'Send to ' + modelPillEl.textContent + '?';
    if (!isRetry) { inputEl.value = prompt; autoResizeInput(); }
    document.getElementById('preview-send').onclick = () => {
      preview.close();
      if (!isRetry) { inputEl.value = ''; autoResizeInput(); }
      sendMessage(prompt, isRetry, snapshot);
    };
    if (!preview.open) preview.showModal();
    return;
  }
  if (streaming) cancelStream();

  lastUserPrompt = prompt;
  if (!isRetry) {
    appendMessageEl('user', 'You', prompt, false);
    history.push({ role: 'user', content: prompt });
  } else if (history.length === 0 || history[history.length - 1].role !== 'user') {
    history.push({ role: 'user', content: prompt });
  }

  currentRequestId = 'req-' + (++reqCounter);
  currentAssistantRaw = '';
  currentAssistantBubble = appendMessageEl('assistant', 'Kite AI', '', true);
  currentAssistantBubble.classList.add('ai-cursor');
  setStreaming(true);

  if (!postNative({ action: 'chat', requestId: currentRequestId, messages: buildPayloadMessages() })) {
    currentAssistantBubble.closest('.ai-msg').remove();
    currentAssistantBubble = null;
    setStreaming(false);
    appendError('The Kite AI bridge is unavailable in this view.', false);
  }
}

function cancelStream() {
  if (!streaming) return;
  postNative({ action: 'cancel' });
  flushAssistantRender();
  if (currentAssistantBubble) {
    currentAssistantBubble.classList.remove('ai-cursor');
    if (currentAssistantRaw) {
      history.push({ role: 'assistant', content: currentAssistantRaw });
    } else {
      currentAssistantBubble.closest('.ai-msg').remove();
    }
  }
  currentAssistantBubble = null;
  currentRequestId = null;
  setStreaming(false);
}

function saveCurrentChat() {
  if (IS_INCOGNITO || history.length === 0) return;
  if (!currentChatId)
    currentChatId = 'chat-' + Date.now() + '-' + Math.random().toString(36).slice(2, 8);
  const firstUser = history.find(m => m.role === 'user');
  const title = firstUser ? firstUser.content.replace(/\s+/g, ' ').trim().slice(0, 64) : 'Chat';
  postNative({
    action: 'history_save',
    id: currentChatId,
    title: title || 'Chat',
    messagesJson: JSON.stringify(history.slice(-40))
  });
}

function renderHistoryDrawer(chats) {
  if (!historyListEl) return;
  historyListEl.innerHTML = '';
  if (!Array.isArray(chats) || chats.length === 0) {
    const empty = document.createElement('p');
    empty.className = 'ai-hint';
    empty.textContent = 'No saved conversations yet.';
    historyListEl.appendChild(empty);
    return;
  }
  chats.forEach(c => {
    const row = document.createElement('div');
    row.className = 'ai-history-row';
    const btn = document.createElement('button');
    btn.type = 'button';
    btn.className = 'ai-history-item' + (c.id === currentChatId ? ' active' : '');
    btn.textContent = c.title || 'Untitled chat';
    btn.title = c.title || '';
    btn.addEventListener('click', () => {
      postNative({ action: 'history_load', id: c.id });
      if (historyDrawer) historyDrawer.hidden = true;
    });
    const del = document.createElement('button');
    del.type = 'button';
    del.className = 'btn ai-btn-sm';
    del.textContent = '×';
    del.title = 'Delete conversation';
    del.addEventListener('click', () => {
      if (c.id === currentChatId) currentChatId = '';
      postNative({ action: 'history_delete', id: c.id });
    });
    row.appendChild(btn);
    row.appendChild(del);
    historyListEl.appendChild(row);
  });
}

function requestPageContext(autoSummarize) {
  postNative({ action: 'page_context', autoSummarize: !!autoSummarize });
}

window.__kiteAiOnEvent = function (ev) {
  if (!ev || !ev.type) return;

  if (ev.type === 'page_context') {
    attachedContext = {
      title: ev.title || ev.url || 'Current page',
      url: ev.url || '',
      text: ev.text || '',
      selection: ev.selection || ''
    };
    updateContextBar();
    if (ev.autoSummarize) {
      sendMessage(ev.selection && !ev.text ? 'Summarize the selected text.' : 'Summarize this page clearly with key bullet points.');
    } else {
      inputEl.focus();
      inputEl.placeholder = 'Ask anything about "' + attachedContext.title.slice(0, 48) + '"…';
    }
    return;
  }

  if (ev.type === 'page_context_error') {
    appendError(ev.message || 'Could not read the active page.', false);
    return;
  }

  if (ev.requestId === 'discover') {
    const models = ev.models || [];
    modelsEl.replaceChildren(new Option('Choose model', ''));
    for (const model of models) modelsEl.add(new Option(model, model));
    modelsEl.hidden = !models.length;
    statusEl.textContent = models.length ? '' : 'No models found. Check the endpoint and API key.';
    return;
  }
  if (ev.type === 'export_result') { statusEl.textContent = ev.message; return; }
  if (ev.type === 'model_updated') {
    if (modelPillEl && ev.model) modelPillEl.textContent = PROVIDER_ID + ' · ' + ev.model;
    return;
  }

  if (ev.type === 'history_list') {
    renderHistoryDrawer(ev.chats || []);
    return;
  }

  if (ev.type === 'history_loaded') {
    if (streaming) cancelStream();
    attachedContext = null;
    updateContextBar();
    currentChatId = ev.id || '';
    history = [];
    Array.from(messagesEl.children).forEach(child => {
      if (child !== emptyEl) child.remove();
    });
    try {
      const loaded = JSON.parse(ev.messagesJson || '[]');
      if (Array.isArray(loaded) && loaded.length > 0) {
        loaded.forEach(m => {
          if (m && (m.role === 'user' || m.role === 'assistant') && typeof m.content === 'string') {
            history.push({ role: m.role, content: m.content });
            appendMessageEl(m.role, m.role === 'user' ? 'You' : 'Kite AI', m.content, m.role === 'assistant');
          }
        });
      } else if (emptyEl) {
        emptyEl.style.display = '';
      }
    } catch (e) {}
    return;
  }

  if (ev.type === 'notice') {
    if (ev.message) {
      const note = document.createElement('div');
      note.className = 'ai-hint';
      note.style.textAlign = 'center';
      note.textContent = ev.message;
      messagesEl.appendChild(note);
      scrollToBottom();
    }
    return;
  }

  if (ev.requestId && ev.requestId !== currentRequestId) return;

  if (ev.type === 'delta') {
    currentAssistantRaw += (ev.text || '');
    scheduleAssistantRender();
    return;
  }

  if (ev.type === 'done') {
    flushAssistantRender();
    if (currentAssistantBubble) {
      currentAssistantBubble.classList.remove('ai-cursor');
      if (currentAssistantRaw) {
        history.push({ role: 'assistant', content: currentAssistantRaw });
        saveCurrentChat();
      } else {
        currentAssistantBubble.closest('.ai-msg').remove();
      }
    }
    currentAssistantBubble = null;
    currentRequestId = null;
    setStreaming(false);
    scrollToBottom();
    return;
  }

  if (ev.type === 'error') {
    flushAssistantRender();
    if (currentAssistantBubble) {
      currentAssistantBubble.classList.remove('ai-cursor');
      if (!currentAssistantRaw) {
        currentAssistantBubble.closest('.ai-msg').remove();
      } else {
        history.push({ role: 'assistant', content: currentAssistantRaw });
      }
    }
    currentAssistantBubble = null;
    currentRequestId = null;
    setStreaming(false);
    appendError(ev.message || 'AI request failed.', true, ev.models);
  }
};

function autoResizeInput() {
  inputEl.style.height = 'auto';
  inputEl.style.height = Math.min(inputEl.scrollHeight, 140) + 'px';
}

inputEl.addEventListener('input', autoResizeInput);
inputEl.addEventListener('keydown', function (e) {
  if (e.key === 'Enter' && !e.shiftKey) {
    e.preventDefault();
    if (streaming) return;
    const text = inputEl.value;
    if (text.trim()) {
      inputEl.value = '';
      autoResizeInput();
      sendMessage(text);
    }
  }
});

formEl.addEventListener('submit', function (e) {
  e.preventDefault();
  if (streaming) {
    cancelStream();
    return;
  }
  const text = inputEl.value;
  if (text.trim()) {
    inputEl.value = '';
    autoResizeInput();
    sendMessage(text);
  }
});

clearBtn.addEventListener('click', function () {
  if (streaming) cancelStream();
  history = [];
  currentChatId = '';
  attachedContext = null;
  lastUserPrompt = '';
  updateContextBar();
  inputEl.placeholder = 'Message Kite AI… (Enter to send, Shift+Enter for newline)';
  Array.from(messagesEl.children).forEach(child => {
    if (child !== emptyEl) child.remove();
  });
  if (emptyEl) emptyEl.style.display = '';
  inputEl.focus();
});

if (personaEl) {
  personaEl.addEventListener('change', () => {
    postNative({ action: 'set_persona', persona: personaEl.value });
  });
}

if (fontBtn) {
  fontBtn.addEventListener('click', () => {
    const next = fontSize === 'small' ? 'medium' : (fontSize === 'medium' ? 'large' : 'small');
    applyFontSize(next);
    postNative({ action: 'set_font_size', fontSize: next });
  });
}

if (historyBtn && historyDrawer) {
  document.addEventListener('keydown', e => {
    if (e.key === 'Escape' && !preview.open && !historyDrawer.hidden) {
      historyDrawer.hidden = true;
      historyBtn.focus();
    }
  });
  historyBtn.addEventListener('click', () => {
    const open = historyDrawer.hidden;
    historyDrawer.hidden = !open;
    if (open) { searchEl.focus(); postNative({action:'history_list', query:searchEl.value}); }
  });
}
if (historyCloseBtn && historyDrawer) {
  historyCloseBtn.addEventListener('click', () => { historyDrawer.hidden = true; });
}

summarizeBtn.addEventListener('click', () => requestPageContext(true));
attachPageBtn.addEventListener('click', () => requestPageContext(false));
ctxClearBtn.addEventListener('click', () => {
  attachedContext = null;
  updateContextBar();
  inputEl.placeholder = 'Message Kite AI… (Enter to send, Shift+Enter for newline)';
});

if (expandBtn) expandBtn.addEventListener('click', () => postNative({ action: 'open_tab' }));
if (settingsBtn) settingsBtn.addEventListener('click', () => postNative({ action: 'open_settings' }));
if (closeSidebarBtn) closeSidebarBtn.addEventListener('click', () => postNative({ action: 'close_sidebar' }));

postNative({ action: 'ready' });
inputEl.focus();
})();</script>
)JS";

    std::string classes = sidebar ? "ai-page ai-sidebar" : "ai-page";
    if (incognito)
        classes += " incognito-page";
    return page_shell(kite_tr("Kite AI"), body, classes, incognito);
}

static std::string not_found_page() {
    return page_shell(kite_tr("Page not found"),
                      topbar(false) +
                          "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                          html_escape(kite_tr("Page not found")) + "</h1></div>"
                          "<div class=\"empty-state\">" +
                          html_escape(kite_tr("This internal page does not exist.")) + "<br><br>"
                          "<a href=\"kite://newtab\">" + html_escape(kite_tr("Open the Kite start page")) +
                          "</a></div></main>",
                      "content-page", false);
}

static void on_kite_request(WebKitURISchemeRequest *request, gpointer user_data) {
    WindowScope scope(GTK_WIDGET(webkit_uri_scheme_request_get_web_view(request)));
    const gchar *uri = webkit_uri_scheme_request_get_uri(request);
    WebKitWebView *web_view = webkit_uri_scheme_request_get_web_view(request);
    gboolean incognito = web_view ? webview_is_incognito(web_view) : FALSE;

    GError *error = nullptr;
    GUri *parsed = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, &error) : nullptr;
    if (!parsed) {
        g_clear_error(&error);
        std::string html = page_shell(kite_tr("Bad request"),
                                      topbar(false) +
                                          "<main id=\"main-content\" tabindex=\"-1\" class=\"content\"><div class=\"page-header\"><h1>" +
                                          html_escape(kite_tr("Bad request")) +
                                          "</h1></div><div class=\"empty-state\">" +
                                          html_escape(kite_tr("This internal URL could not be read.")) +
                                          "</div></main>",
                                      "content-page", false);
        GBytes *bytes = g_bytes_new(html.data(), html.size());
        GInputStream *stream = g_memory_input_stream_new_from_bytes(bytes);
        webkit_uri_scheme_request_finish(request, stream, (gint64)g_bytes_get_size(bytes),
                                         "text/html; charset=utf-8");
        g_object_unref(stream);
        g_bytes_unref(bytes);
        return;
    }

    const gchar *host = g_uri_get_host(parsed);
    const gchar *path = g_uri_get_path(parsed);
    const gchar *query = g_uri_get_query(parsed);
    std::string host_name = host ? host : "";
    std::string path_name = path ? path : "";

    // Paths are actions; only the read-only root page is safe. Without the
    // per-run token, fall back to the plain page so stale or forged URLs can
    // never mutate state.
    if (!path_name.empty() && path_name != "/") {
        bool allowed = kite_action_permitted(path_name, query ? query : "",
                                             kite_action_token ? kite_action_token : "");
        if (allowed && host_name == "history" && path_name == "/clear") {
            allowed = confirm_destructive_action("Clear all history?",
                                                 "Every history entry in this profile will be removed.");
        } else if (allowed && host_name == "profiles" && path_name == "/delete") {
            allowed = confirm_destructive_action("Delete this profile?",
                                                 "The profile and all of its browsing data will be deleted.");
        } else if (allowed && host_name == "extensions" && path_name == "/remove") {
            allowed = confirm_destructive_action("Remove this extension?",
                                                 "The extension and its local data will be deleted.");
        }
        if (!allowed) {
            path_name = "/";
            query = nullptr;
        }
    }

    std::string html;
    if (host_name.empty() || host_name == "newtab")
        html = newtab_page(incognito, web_view && g_object_get_data(G_OBJECT(web_view), "container"), path_name, query);
    else if (host_name == "diagnostics") {
        auto kind = kite_detect_current_install_kind();
        std::string body = topbar(incognito) + "<main id='main-content' tabindex='-1' class='content'>"
            "<h1>Diagnostics</h1><section class='settings-card'><h2>Kite " KITE_VERSION "</h2><p>Package · " +
            html_escape(kite_install_kind_name(kind)) + "</p><p>WebKitGTK " +
            std::to_string(webkit_get_major_version()) + "." + std::to_string(webkit_get_minor_version()) + "." +
            std::to_string(webkit_get_micro_version()) + "</p><p>GTK " + std::to_string(gtk_get_major_version()) +
            "." + std::to_string(gtk_get_minor_version()) + "." + std::to_string(gtk_get_micro_version()) +
            "</p><p>Language · " + html_escape(kite_html_lang()) + "</p><p>Ruffle 0.9.0-nightly.2026.12.23</p>"
            "<p>Mode · " + (incognito ? "Private" : profile_is_guest() ? "Guest" : "Regular") + "</p></section>"
            "<section class='settings-card'><h2>Updates</h2><p>Tools → Check for updates</p><p style='white-space:pre-wrap;overflow-wrap:anywhere'>" +
            html_escape(kite_update_install_guidance(kind, {})) + "</p></section></main>";
        html = page_shell("Diagnostics", body, "content-page", incognito);
    } else if (host_name == "flash") {
        if (!incognito && path_name == "/clear") flash_clear_sites();
        std::string reset = incognito ? "" : "<footer class='page-footer'><a href=\"kite://flash/clear\">Reset Flash site permissions</a></footer>";
        html = page_shell(kite_tr("Flash games"), topbar(incognito) + flash_player_content() + reset, "content-page", incognito);
    }
    else if (host_name == "reading") {
        // Keep escaped separators in the article URL until query_param decodes it.
        const char *raw = g_strstr_len(uri, -1, "?");
        html = reading_page(incognito, path_name, raw ? raw + 1 : "");
    } else if (host_name == "history")
        html = history_page(incognito, path_name, query);
    else if (host_name == "bookmarks")
        html = bookmarks_page(incognito, path_name, query);
    else if (host_name == "downloads")
        html = downloads_page(incognito, path_name, query);
    else if (host_name == "extensions")
        html = extensions_page(incognito, path_name, query);
    else if (host_name == "profiles")
        html = profiles_page(incognito, path_name, query);
    else if (host_name == "sync")
        html = sync_page(incognito, path_name, query);
    else if (host_name == "settings")
        html = settings_page(incognito, path_name, query);
    else if (host_name == "sites")
        html = sites_page(incognito, path_name, query);
    else if (host_name == "welcome")
        html = welcome_page(incognito, path_name, query);
    else if (host_name == "ai")
        html = ai_page(web_view, incognito, query);
    else
        html = not_found_page();

    g_uri_unref(parsed);
    html = seal_internal_html(html);

    GBytes *bytes = g_bytes_new(html.data(), html.size());
    GInputStream *stream = g_memory_input_stream_new_from_bytes(bytes);
    webkit_uri_scheme_request_finish(request, stream, (gint64)g_bytes_get_size(bytes),
                                     "text/html; charset=utf-8");
    g_object_unref(stream);
    g_bytes_unref(bytes);
}

void init_kite_pages(WebKitWebContext *context) {
    if (!context)
        return;
    if (!kite_action_token)
        kite_action_token = g_uuid_string_random();
    flash_register_runtime(context);
    webkit_web_context_register_uri_scheme(context, "kite", on_kite_request, nullptr, nullptr);
}
